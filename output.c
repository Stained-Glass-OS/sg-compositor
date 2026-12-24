/*
 * Cage: A Wayland kiosk.
 *
 * Copyright (C) 2018-2021 Jente Hidskes
 * Copyright (C) 2019 The Sway authors
 *
 * See the LICENSE file accompanying this file.
 */

#define _POSIX_C_SOURCE 200112L

#include "config.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/drm.h>
#include <wlr/backend/session.h>
#include <wlr/backend/wayland.h>
#include <wlr/config.h>
#if WLR_HAS_X11_BACKEND
#include <wlr/backend/x11.h>
#endif
#include <wlr/render/swapchain.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_matrix.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_output_power_management_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>

#include "backdrop.h"
#include "output.h"
#include "mode_memory.h"
#include "syncobj.h"
#include "seat.h"
#include "server.h"
#include "view.h"
#if CAGE_HAS_XWAYLAND
#include "xwayland.h"
#endif

#define OUTPUT_CONFIG_UPDATED                                                                                          \
	(WLR_OUTPUT_STATE_ENABLED | WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_SCALE | WLR_OUTPUT_STATE_TRANSFORM |      \
	 WLR_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED)

static void
update_output_manager_config(struct cg_server *server)
{
	struct wlr_output_configuration_v1 *config = wlr_output_configuration_v1_create();

	struct cg_output *output;
	wl_list_for_each (output, &server->outputs, link) {
		struct wlr_output *wlr_output = output->wlr_output;
		struct wlr_output_configuration_head_v1 *config_head =
			wlr_output_configuration_head_v1_create(config, wlr_output);
		struct wlr_box output_box;

		wlr_output_layout_get_box(server->output_layout, wlr_output, &output_box);
		if (!wlr_box_empty(&output_box)) {
			config_head->state.x = output_box.x;
			config_head->state.y = output_box.y;
		}
		/* off only until its driver takes the mode again: still there */
		if (output->recover.resetting && !output->powered_off) {
			config_head->state.enabled = true;
		}
	}

	wlr_output_manager_v1_set_configuration(server->output_manager_v1, config);
	backdrop_update(server);
}

/* sg-compositor: a display driver that stops completing frames (recover.h):
 * the output is turned off and on again at its mode, as a switch to another
 * virtual terminal and back does, and as Windows resets a display driver. The
 * output stays in the layout the whole time, so no window moves and no
 * program sees a display go; the frame shown with the mode is drawn from the
 * scene as it now is, so a session locked meanwhile shows its lock screen
 * and never the desktop that was on the screen when it froze. */
static int64_t
clock_ms(clockid_t clock)
{
	struct timespec t = {0};
	clock_gettime(clock, &t);
	return (int64_t) t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static bool
session_shown(struct cg_server *server)
{
	return !server->session || server->session->active;
}

static int output_recover_timer(void *data);

/* the timer at the next moment there is something to look at, if any */
static void
output_recover_arm(struct cg_output *output)
{
	int64_t wait = 0;

	if (session_shown(output->server)) {
		wait = sg_recover_wait(&output->recover, clock_ms(CLOCK_MONOTONIC), clock_ms(CLOCK_BOOTTIME));
	}
	if (!output->recover_timer) {
		if (!wait) {
			return;
		}
		output->recover_timer = wl_event_loop_add_timer(wl_display_get_event_loop(output->server->wl_display),
								output_recover_timer, output);
	}
	if (output->recover_timer) {
		wl_event_source_timer_update(output->recover_timer, (int) wait);
	}
}

/* only a real display has a driver to get stuck: a nested or headless output
 * may rightly go without frames (its window hidden) */
static bool
output_recovers(struct cg_output *output)
{
#ifdef SG_MUTANT_NO_RECOVER
	return false;
#endif
	return wlr_output_is_drm(output->wlr_output);
}

static bool
output_connected(struct cg_output *output)
{
	int fd = wlr_backend_get_drm_fd(output->wlr_output->backend);
	drmModeConnector *c =
		fd < 0 ? NULL : drmModeGetConnectorCurrent(fd, wlr_drm_connector_get_id(output->wlr_output));
	bool connected = !c || c->connection != DRM_MODE_DISCONNECTED;

	drmModeFreeConnector(c);
	return connected;
}

/* the stuck picture off the display; the output is still wanted on */
static void
output_turn_off_stuck(struct cg_output *output)
{
	struct wlr_output_state state;

#ifdef SG_MUTANT_RECOVER_SAME_MODE
	return;
#endif
	if (!output->wlr_output->enabled) {
		return;
	}
	output->recover_setting = true;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, false);
	if (!wlr_output_commit_state(output->wlr_output, &state)) {
		wlr_log(WLR_ERROR, "Output %s: its driver does not even turn it off", output->wlr_output->name);
	}
	wlr_output_state_finish(&state);
	output->recover_setting = false;
}

/* off, then on at the same mode with the scene as it is now */
static bool
output_set_mode_again(struct cg_output *output)
{
	struct wlr_output *wlr_output = output->wlr_output;
	struct wlr_output_mode *mode = wlr_output->current_mode;
	struct wlr_output_state state;
	bool ok;

	output_turn_off_stuck(output);
	/* also when it could not be turned off: a full mode set by itself */
	output->recover_setting = true;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);
	if (mode) {
		wlr_output_state_set_mode(&state, mode);
	} else {
		wlr_output_state_set_custom_mode(&state, wlr_output->width, wlr_output->height, wlr_output->refresh);
	}
	ok = wlr_scene_output_build_state(output->scene_output, &state, NULL) &&
	     wlr_output_commit_state(wlr_output, &state);
	wlr_output_state_finish(&state);
	output->recover_setting = false;
	return ok;
}

static int
output_recover_timer(void *data)
{
	struct cg_output *output = data;
	struct sg_recover *r = &output->recover;
	const char *name = output->wlr_output->name;
	bool known = r->resetting, flip = r->flip_since >= 0;
	int64_t wait;

	if (!session_shown(output->server) || !output->scene_output) {
		sg_recover_pause(r);
		return 0;
	}
	enum sg_recover_action action =
		sg_recover_poll(r, clock_ms(CLOCK_MONOTONIC), clock_ms(CLOCK_BOOTTIME), &wait);
	if (r->resetting && !known) {
		wlr_log(WLR_ERROR, "Output %s: its display driver is stuck (%s): its mode is set again in %d s", name,
			flip ? "a frame was never completed" : "every frame is refused", (int) ((wait + 500) / 1000));
	}
	if (r->resetting && !known && action != SG_RECOVER_RESET) {
		/* stuck again so soon that the mode is only set later: dark until
		 * then, not the old picture, which a lock would leave showing */
		output_turn_off_stuck(output);
	}
	if (action == SG_RECOVER_FRAME && output->wlr_output->enabled) {
		wlr_output_schedule_frame(output->wlr_output);
	} else if (action == SG_RECOVER_RESET && !output_connected(output)) {
		/* unplugged a moment ago, and the hotplug still to come */
		r->next_reset = clock_ms(CLOCK_MONOTONIC) + 1000;
	} else if (action == SG_RECOVER_RESET) {
		bool ok = output_set_mode_again(output);
		int64_t now = clock_ms(CLOCK_MONOTONIC);
		sg_recover_tried(r, now, ok);
		if (ok) {
			wlr_log(WLR_ERROR, "Output %s: mode set again (try %d), waiting for a frame", name, r->attempts);
		} else {
			wlr_log(WLR_ERROR, "Output %s: its mode could not be set (try %d), again in %d s", name,
				r->attempts, (int) ((r->next_reset - now + 500) / 1000));
		}
	}
	output_recover_arm(output);
	return 0;
}

/* a frame is on the screen */
static void
output_recover_completed(struct cg_output *output)
{
	int tries = sg_recover_completed(&output->recover, clock_ms(CLOCK_MONOTONIC));

	if (tries) {
		wlr_log(WLR_ERROR, "Output %s: showing frames again after %d mode set%s", output->wlr_output->name, tries,
			tries == 1 ? "" : "s");
		update_output_manager_config(output->server);
	}
	output_recover_arm(output);
}

/* the output was turned off, or its stuck driver is no longer anyone's concern */
static void
output_recover_cancel(struct cg_output *output)
{
	sg_recover_cancel(&output->recover);
	output_recover_arm(output);
}

/* Another virtual terminal shown: no frames are expected, and none can be
 * given. Back: wlroots has just set every output's mode (its listener was
 * added first), each with a frame to complete. */
static void
handle_session_active(struct wl_listener *listener, void *data)
{
	struct cg_server *server = wl_container_of(listener, server, session_active);
	struct cg_output *output;

	wl_list_for_each (output, &server->outputs, link) {
		if (!output_recovers(output)) {
			continue;
		}
		sg_recover_pause(&output->recover);
		if (server->session->active && output->wlr_output->enabled) {
			sg_recover_committed(&output->recover, clock_ms(CLOCK_MONOTONIC));
		}
		output_recover_arm(output);
	}
}

void
output_recover_init(struct cg_server *server)
{
	if (server->session) {
		server->session_active.notify = handle_session_active;
		wl_signal_add(&server->session->events.active, &server->session_active);
	}
}

static inline void
output_layout_add_auto(struct cg_output *output)
{
	assert(output->scene_output != NULL);
	struct wlr_output_layout_output *layout_output =
		wlr_output_layout_add_auto(output->server->output_layout, output->wlr_output);
	wlr_scene_output_layout_add_output(output->server->scene_output_layout, layout_output, output->scene_output);
}

static inline void
output_layout_add(struct cg_output *output, int32_t x, int32_t y)
{
	assert(output->scene_output != NULL);
	bool exists = wlr_output_layout_get(output->server->output_layout, output->wlr_output);
	struct wlr_output_layout_output *layout_output =
		wlr_output_layout_add(output->server->output_layout, output->wlr_output, x, y);
	if (exists) {
		return;
	}
	wlr_scene_output_layout_add_output(output->server->scene_output_layout, layout_output, output->scene_output);
}

static inline void
output_layout_remove(struct cg_output *output)
{
	wlr_output_layout_remove(output->server->output_layout, output->wlr_output);
}

static void
output_enable(struct cg_output *output)
{
	struct wlr_output *wlr_output = output->wlr_output;

	/* Outputs get enabled by the backend before firing the new_output event,
	 * so we can't do a check for already enabled outputs here unless we
	 * duplicate the enabled property in cg_output. */
	wlr_log(WLR_DEBUG, "Enabling output %s", wlr_output->name);

	struct wlr_output_state state = {0};
	wlr_output_state_set_enabled(&state, true);

	if (wlr_output_commit_state(wlr_output, &state)) {
		output_layout_add_auto(output);
	}

	update_output_manager_config(output->server);
}

static void
output_disable(struct cg_output *output)
{
	struct wlr_output *wlr_output = output->wlr_output;
	if (!wlr_output->enabled) {
		wlr_log(WLR_DEBUG, "Not disabling already disabled output %s", wlr_output->name);
		if (output->recover.resetting) {
			output_recover_cancel(output);
			output_layout_remove(output);
		}
		return;
	}

	wlr_log(WLR_DEBUG, "Disabling output %s", wlr_output->name);
	struct wlr_output_state state = {0};
	wlr_output_state_set_enabled(&state, false);
	wlr_output_commit_state(wlr_output, &state);
	output_layout_remove(output);
}

static bool
output_apply_config(struct cg_output *output, struct wlr_output_configuration_head_v1 *head, bool test_only)
{
	struct wlr_output_state state = {0};
	wlr_output_head_v1_state_apply(&head->state, &state);

	if (test_only) {
		bool ret = wlr_output_test_state(output->wlr_output, &state);
		return ret;
	}

	/* Apply output configuration */
	if (!wlr_output_commit_state(output->wlr_output, &state)) {
		return false;
	}

	if (head->state.enabled) {
		/* the mode the person chose, back the moment this monitor returns */
		struct sg_mode chosen = {0};
		if (head->state.mode) {
			chosen = (struct sg_mode){head->state.mode->width, head->state.mode->height,
						  head->state.mode->refresh};
		} else if (head->state.custom_mode.width > 0) {
			chosen = (struct sg_mode){head->state.custom_mode.width, head->state.custom_mode.height,
						  head->state.custom_mode.refresh};
		}
		if (chosen.width > 0) {
			char key[256];
			struct wlr_output *o = output->wlr_output;
			sg_mode_key(key, sizeof(key), o->make, o->model, o->serial, o->name);
			sg_mode_remember(key, chosen);
		}
		output_layout_add(output, head->state.x, head->state.y);
	} else {
		output_layout_remove(output);
	}

	return true;
}

static void
handle_output_frame(struct wl_listener *listener, void *data)
{
	struct cg_output *output = wl_container_of(listener, output, frame);

	if (!output->wlr_output->enabled || !output->scene_output) {
		return;
	}

	output_recover_completed(output);
	if (!magnifier_render_output(output) && !wlr_scene_output_commit(output->scene_output, NULL) &&
	    output_recovers(output) && session_shown(output->server)) {
		sg_recover_refused(&output->recover, clock_ms(CLOCK_MONOTONIC));
		output_recover_arm(output);
	}
	/* the previous frame is presented: buffers let go before it are free */
	cg_syncobj_frame();

	struct timespec now = {0};
	clock_gettime(CLOCK_MONOTONIC, &now);
	wlr_scene_output_send_frame_done(output->scene_output, &now);
}

static void
handle_output_commit(struct wl_listener *listener, void *data)
{
	struct cg_output *output = wl_container_of(listener, output, commit);
	struct wlr_output_event_commit *event = data;

	/* Notes:
	 * - output layout change will also be called if needed to position the views
	 * - always update output manager configuration even if the output is now disabled */

	if ((event->state->committed & OUTPUT_CONFIG_UPDATED) && !output->recover_setting) {
		update_output_manager_config(output->server);
	}

	if (!output_recovers(output)) {
		return;
	}
	if (output->wlr_output->enabled) {
		sg_recover_committed(&output->recover, clock_ms(CLOCK_MONOTONIC));
		output_recover_arm(output);
	} else if (!output->recover_setting) {
		output_recover_cancel(output);
	}
}

static void
handle_output_request_state(struct wl_listener *listener, void *data)
{
	struct cg_output *output = wl_container_of(listener, output, request_state);
	struct wlr_output_event_request_state *event = data;

	if (wlr_output_commit_state(output->wlr_output, event->state)) {
		update_output_manager_config(output->server);
	}
}

/* sg-compositor: each set of monitors as it was kept this session
 * (mode_memory.h sg_layout_*). The connected monitors' keys, sorted: the
 * set; outs[] gets the outputs in the same order. */
static int
layout_set_of(struct cg_server *server, char *set, size_t size, struct cg_output **outs, char keys[][256])
{
	struct cg_output *output;
	int n = 0;

	wl_list_for_each (output, &server->outputs, link) {
		struct wlr_output *o = output->wlr_output;
		if (n == SG_LAYOUT_OUTPUTS) {
			break;
		}
		outs[n] = output;
		sg_mode_key(keys[n], 256, o->make, o->model, o->serial, o->name);
		n++;
	}
	/* sorted, so the set is the same whatever order they came in */
	for (int i = 1; i < n; i++) {
		for (int j = i; j > 0 && strcmp(keys[j - 1], keys[j]) > 0; j--) {
			char t[256];
			struct cg_output *to = outs[j];
			memcpy(t, keys[j], 256);
			memcpy(keys[j], keys[j - 1], 256);
			memcpy(keys[j - 1], t, 256);
			outs[j] = outs[j - 1];
			outs[j - 1] = to;
		}
	}
	set[0] = 0;
	for (int i = 0; i < n; i++) {
		size_t len = strlen(set);
		snprintf(set + len, size - len, "%s%s", i ? "|" : "", keys[i]);
	}
	return n;
}

static void
layout_remember_now(struct cg_server *server)
{
	struct cg_output *outs[SG_LAYOUT_OUTPUTS];
	char keys[SG_LAYOUT_OUTPUTS][256], set[SG_LAYOUT_OUTPUTS * 257];
	struct sg_layout layout = {0};
	int n = layout_set_of(server, set, sizeof(set), outs, keys);

	if (!n) {
		return;
	}
	for (int i = 0; i < n; i++) {
		struct wlr_output_layout_output *lo = wlr_output_layout_get(server->output_layout, outs[i]->wlr_output);
		memcpy(layout.key[i], keys[i], 256);
		layout.enabled[i] = lo != NULL;
		layout.x[i] = lo ? lo->x : 0;
		layout.y[i] = lo ? lo->y : 0;
	}
	layout.count = n;
	sg_layout_remember(set, &layout);
}

/* The set of monitors changed (one plugged in, unplugged, or back from a
 * DisplayPort drop): the layout kept for this set, at once -- locked or not,
 * as Windows applies a topology's layout itself. A set not seen yet this
 * session starts at the top-left corner, as Windows' displays start at the
 * main one: an output unplugged from the left of the others left them away
 * from 0,0, and the X screen had an empty strip (GitHub #17, #49). And never
 * every monitor off. */
static void
layout_restore(struct cg_server *server)
{
	struct cg_output *outs[SG_LAYOUT_OUTPUTS];
	char keys[SG_LAYOUT_OUTPUTS][256], set[SG_LAYOUT_OUTPUTS * 257];
	struct sg_layout kept;
	int n = layout_set_of(server, set, sizeof(set), outs, keys), on = 0;

	if (!n) {
		return;
	}
	if (sg_layout_recall(set, &kept) && kept.count == n) {
		int any = 0;
		for (int i = 0; i < n; i++) {
			any |= kept.enabled[i];
		}
		for (int i = 0; i < n && any; i++) {
			struct cg_output *output = outs[i];
			if (!kept.enabled[i]) {
				if (wlr_output_layout_get(server->output_layout, output->wlr_output)) {
					wlr_log(WLR_INFO, "Output %s: off, as kept for this set of monitors",
						output->wlr_output->name);
					output_disable(output);
				}
				continue;
			}
			struct wlr_output_layout_output *lo =
				wlr_output_layout_get(server->output_layout, output->wlr_output);
			if (!lo) {
				output_enable(output);
				lo = wlr_output_layout_get(server->output_layout, output->wlr_output);
			}
			if (lo && (lo->x != kept.x[i] || lo->y != kept.y[i])) {
				wlr_log(WLR_INFO, "Output %s: back at %d,%d, as kept for this set of monitors",
					output->wlr_output->name, kept.x[i], kept.y[i]);
				output_layout_add(output, kept.x[i], kept.y[i]);
			}
		}
		if (any) {
			return;
		}
	}
	/* a set not kept: every monitor that is on, from the top-left corner */
	int mx = 0, my = 0;
	for (int i = 0; i < n; i++) {
		struct wlr_output_layout_output *lo = wlr_output_layout_get(server->output_layout, outs[i]->wlr_output);
		if (!lo) {
			continue;
		}
		mx = on ? (lo->x < mx ? lo->x : mx) : lo->x;
		my = on ? (lo->y < my ? lo->y : my) : lo->y;
		on++;
	}
	if (!on) {
		/* none on: the first, as Windows never leaves every display off */
		output_enable(outs[0]);
		return;
	}
	if ((mx || my) && !getenv("SG_MUTANT_LAYOUT_ORIGIN_KEPT")) {
		for (int i = 0; i < n; i++) {
			struct wlr_output_layout_output *lo =
				wlr_output_layout_get(server->output_layout, outs[i]->wlr_output);
			if (lo) {
				output_layout_add(outs[i], lo->x - mx, lo->y - my);
			}
		}
		wlr_log(WLR_INFO, "Outputs moved by %d,%d to start at the top-left corner", -mx, -my);
	}
}

static char layout_last_set[SG_LAYOUT_OUTPUTS * 257];
static struct wl_event_source *layout_idle;
static bool layout_restoring;

static void
layout_restore_idle(void *data)
{
	struct cg_server *server = data;

	layout_idle = NULL;
	layout_restoring = true;
	layout_restore(server);
	layout_restoring = false;
	layout_remember_now(server);
	view_position_all(server);
	update_output_manager_config(server);
}

/* Each change of the layout: a new set of monitors gets its kept layout (once
 * the change is over: not from inside wlroots' own signal), and the layout of
 * a set that stays the same is kept -- however it was made (Settings, another
 * tool, the session putting its saved one back at sign-in). */
static void
layout_follow(struct cg_server *server)
{
	struct cg_output *outs[SG_LAYOUT_OUTPUTS];
	char keys[SG_LAYOUT_OUTPUTS][256], set[SG_LAYOUT_OUTPUTS * 257];

	if (layout_restoring) {
		return;
	}
	layout_set_of(server, set, sizeof(set), outs, keys);
	if (strcmp(set, layout_last_set)) {
		snprintf(layout_last_set, sizeof(layout_last_set), "%s", set);
		if (!layout_idle && !getenv("SG_MUTANT_LAYOUT_NOT_RESTORED")) {
			layout_idle = wl_event_loop_add_idle(wl_display_get_event_loop(server->wl_display),
							     layout_restore_idle, server);
		}
		return;
	}
	if (!layout_idle) {
		layout_remember_now(server);
	}
}

void
handle_output_layout_change(struct wl_listener *listener, void *data)
{
	struct cg_server *server = wl_container_of(listener, server, output_layout_change);

	layout_follow(server);
	view_position_all(server);
	update_output_manager_config(server);
	/* sg-compositor: the pen and touch screen on the built-in screen,
	 * wherever it now is (a monitor plugged in or out) */
	seat_map_builtin_inputs(server->seat);
}

static bool
is_nested_output(struct cg_output *output)
{
	if (wlr_output_is_wl(output->wlr_output)) {
		return true;
	}
#if WLR_HAS_X11_BACKEND
	if (wlr_output_is_x11(output->wlr_output)) {
		return true;
	}
#endif
	return false;
}

/* A monitor that wakes from standby, or comes back, is still settling when
 * the output is turned on, and the link the GPU trains with it then can be
 * bad: horizontal lines through the picture, as with a cable half out, at any
 * refresh rate, until the next mode change (David's Optix AG32C on NVIDIA,
 * 2026-11-18: every wake; any later mode change cleared it). So, as a driver
 * retrains a link that went bad, the output's mode is set once more a few
 * seconds later, when the monitor is awake: one short blank, then a good
 * link. SG_RELINK_MS sets the delay (0: never); mutant SG_MUTANT_NO_RELINK. */
#define SG_RELINK_DEFAULT_MS 3000

static int
output_relink(void *data)
{
	struct cg_output *output = data;
	struct wlr_output *wlr_output = output->wlr_output;

	if (!wlr_output->enabled || output->powered_off || output->recover.resetting || getenv("SG_MUTANT_NO_RELINK")) {
		return 0;
	}
	/* Setting the same mode again does not retrain the link: the kernel sees
	 * no mode change and keeps the bad link (2026-11-22: the sign-in screen
	 * stayed striped after a "relink" at boot; only a different refresh rate
	 * cleared it). Turning the output off and on again does retrain it, and
	 * the scene repaints the whole screen when it comes back. Mutant
	 * SG_MUTANT_RELINK_SAME_MODE: the same-mode commit that did nothing. */
	struct wlr_output_mode *mode = wlr_output->current_mode;
	int w = wlr_output->width, h = wlr_output->height, refresh = wlr_output->refresh;
	bool cycle = !getenv("SG_MUTANT_RELINK_SAME_MODE");
	struct wlr_output_state state;
	if (cycle) {
		wlr_output_state_init(&state);
		wlr_output_state_set_enabled(&state, false);
		if (!wlr_output_commit_state(wlr_output, &state)) {
			wlr_log(WLR_ERROR, "Could not turn output %s off to relink it", wlr_output->name);
			wlr_output_state_finish(&state);
			return 0;
		}
		wlr_output_state_finish(&state);
	}
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, true);
	if (mode) {
		wlr_output_state_set_mode(&state, mode);
	} else {
		wlr_output_state_set_custom_mode(&state, w, h, refresh);
	}
	if (wlr_output_commit_state(wlr_output, &state)) {
		wlr_log(WLR_INFO, "Output %s relinked at %dx%d@%d mHz after coming on%s", wlr_output->name,
			wlr_output->width, wlr_output->height, wlr_output->refresh, cycle ? " (off and on)" : "");
		wlr_output_schedule_frame(wlr_output);
	} else {
		wlr_log(WLR_ERROR, "Could not relink output %s", wlr_output->name);
		if (output_recovers(output)) {
			/* it is off now: on again as soon as its driver lets it */
			sg_recover_lost(&output->recover, clock_ms(CLOCK_MONOTONIC));
			output_recover_arm(output);
		}
	}
	wlr_output_state_finish(&state);
	return 0;
}

/* Whether this monitor's GPU driver is one whose links have gone bad on
 * waking. Windows sets no mode when the mode is already the one wanted, and
 * the relink's off and on is a second or so of black screen: on every other
 * driver it was only that, shortly after the first picture at start-up and
 * at every sign-in (GitHub #17: an Intel laptop's HDMI monitor and a desktop
 * PC; it also dropped the X screen's main display, which Xwayland loses when
 * its output goes). The bad link was only ever seen on NVIDIA's driver
 * (David's Optix AG32C, 2026-11-18 and 11-22), so only its outputs are
 * relinked. SG_RELINK_DRIVERS lists the drivers (comma separated, default
 * nvidia-drm); mutant SG_MUTANT_RELINK_ALL_DRIVERS: every real monitor. */
static bool
output_driver_relinks(struct cg_output *output)
{
	if (getenv("SG_MUTANT_RELINK_ALL_DRIVERS")) {
		return true;
	}
	int fd = wlr_backend_get_drm_fd(output->wlr_output->backend);
	if (fd < 0) {
		return false;
	}
	drmVersion *v = drmGetVersion(fd);
	if (!v) {
		return false;
	}
	const char *list = getenv("SG_RELINK_DRIVERS");
	char buf[256];
	snprintf(buf, sizeof(buf), "%s", list ? list : "nvidia-drm");
	bool match = false;
	for (char *save = NULL, *tok = strtok_r(buf, ", ", &save); tok && v->name; tok = strtok_r(NULL, ", ", &save)) {
		if (!strcmp(tok, v->name)) {
			match = true;
			break;
		}
	}
	if (!match) {
		wlr_log(WLR_INFO, "Output %s (%s): no relink, its mode stays as set", output->wlr_output->name,
			v->name ? v->name : "?");
	}
	drmFreeVersion(v);
	return match;
}

static void
output_arm_relink(struct cg_output *output)
{
	const char *v = getenv("SG_RELINK_MS");
	int ms = v ? atoi(v) : SG_RELINK_DEFAULT_MS;

	/* Only a real monitor's link can go bad; a virtual output (headless, a
	 * remote session's) is left alone unless SG_RELINK_MS asks (the power
	 * gate): its brief off and on would only drop a click or a capture. */
	if (!v && !wlr_output_is_drm(output->wlr_output)) {
		return;
	}
	if (!v && !output_driver_relinks(output)) {
		return;
	}

	if (ms <= 0 || is_nested_output(output)) {
		return;
	}
	if (!output->relink_timer) {
		output->relink_timer = wl_event_loop_add_timer(wl_display_get_event_loop(output->server->wl_display),
							       output_relink, output);
	}
	if (output->relink_timer) {
		wl_event_source_timer_update(output->relink_timer, ms);
	}
}

static void
output_destroy(struct cg_output *output)
{
	struct cg_server *server = output->server;
	bool was_nested_output = is_nested_output(output);

	output->wlr_output->data = NULL;

	wl_list_remove(&output->destroy.link);
	wl_list_remove(&output->commit.link);
	wl_list_remove(&output->request_state.link);
	wl_list_remove(&output->frame.link);
	wl_list_remove(&output->link);
	if (output->relink_timer) {
		wl_event_source_remove(output->relink_timer);
	}
	if (output->recover_timer) {
		wl_event_source_remove(output->recover_timer);
	}

	output_layout_remove(output);
	magnifier_output_destroy(output);

	free(output);

	if (wl_list_empty(&server->outputs) && was_nested_output) {
		server_terminate(server);
	} else if (server->output_mode == CAGE_MULTI_OUTPUT_MODE_LAST && !wl_list_empty(&server->outputs)) {
		struct cg_output *prev = wl_container_of(server->outputs.next, prev, link);
		output_enable(prev);
		view_position_all(server);
	}
}

static void
handle_output_destroy(struct wl_listener *listener, void *data)
{
	struct cg_output *output = wl_container_of(listener, output, destroy);
	output_destroy(output);
}

void
handle_new_output(struct wl_listener *listener, void *data)
{
	struct cg_server *server = wl_container_of(listener, server, new_output);
	struct wlr_output *wlr_output = data;

	if (!wlr_output_init_render(wlr_output, server->allocator, server->renderer)) {
		wlr_log(WLR_ERROR, "Failed to initialize output rendering");
		return;
	}

	struct cg_output *output = calloc(1, sizeof(struct cg_output));
	if (!output) {
		wlr_log(WLR_ERROR, "Failed to allocate output");
		return;
	}

	output->wlr_output = wlr_output;
	wlr_output->data = output;
	output->server = server;
	sg_recover_init(&output->recover);

	wl_list_insert(&server->outputs, &output->link);

	output->commit.notify = handle_output_commit;
	wl_signal_add(&wlr_output->events.commit, &output->commit);
	output->request_state.notify = handle_output_request_state;
	wl_signal_add(&wlr_output->events.request_state, &output->request_state);
	output->destroy.notify = handle_output_destroy;
	wl_signal_add(&wlr_output->events.destroy, &output->destroy);
	output->frame.notify = handle_output_frame;
	wl_signal_add(&wlr_output->events.frame, &output->frame);

	output->scene_output = wlr_scene_output_create(server->scene, wlr_output);
	if (!output->scene_output) {
		wlr_log(WLR_ERROR, "Failed to allocate scene output");
		return;
	}

	struct wlr_output_state state = {0};
	wlr_output_state_set_enabled(&state, true);
	if (!wl_list_empty(&wlr_output->modes)) {
		struct wlr_output_mode *preferred_mode = wlr_output_preferred_mode(wlr_output);
		if (preferred_mode) {
			wlr_output_state_set_mode(&state, preferred_mode);
		}
		/* sg-compositor: the monitor's own resolution at the fastest refresh
		 * rate it offers there, as Windows 11 picks it -- a 144 Hz monitor
		 * whose preferred mode is 60 Hz ran at 60 (David 2026-11-12: mixed
		 * refresh rates). Each monitor has its own: one at 60 beside one at
		 * 144 each draw at their own pace (frames are per output). Settings
		 * keeps another (sg-settingsctl display restore). */
		if (preferred_mode) {
			struct wlr_output_mode *mode, *fastest = preferred_mode;
			wl_list_for_each (mode, &wlr_output->modes, link) {
				if (mode->width != preferred_mode->width || mode->height != preferred_mode->height ||
					mode->refresh <= fastest->refresh) {
					continue;
				}
				wlr_output_state_set_mode(&state, mode);
				if (wlr_output_test_state(wlr_output, &state)) {
					fastest = mode;
				}
			}
			wlr_output_state_set_mode(&state, fastest);
			if (fastest != preferred_mode) {
				wlr_log(WLR_INFO, "Output %s: %dx%d at %d.%03d Hz, its fastest", wlr_output->name, fastest->width,
					fastest->height, fastest->refresh / 1000, fastest->refresh % 1000);
			}
			/* a monitor coming back (it powered down) at the mode the person
			 * set for it this session, from its first frame (mode_memory.h) */
			char key[256];
			struct sg_mode want;
			sg_mode_key(key, sizeof(key), wlr_output->make, wlr_output->model, wlr_output->serial,
				    wlr_output->name);
			if (sg_mode_recall(key, &want)) {
				struct sg_mode list[64];
				struct wlr_output_mode *ptrs[64];
				int n = 0;
				wl_list_for_each (mode, &wlr_output->modes, link) {
					if (n == 64) {
						break;
					}
					list[n] = (struct sg_mode){mode->width, mode->height, mode->refresh};
					ptrs[n++] = mode;
				}
				int i = sg_mode_pick(list, n, want);
				if (i >= 0) {
					wlr_output_state_set_mode(&state, ptrs[i]);
					if (wlr_output_test_state(wlr_output, &state)) {
						wlr_log(WLR_INFO, "Output %s: back at its kept %dx%d at %d.%03d Hz",
							wlr_output->name, ptrs[i]->width, ptrs[i]->height,
							ptrs[i]->refresh / 1000, ptrs[i]->refresh % 1000);
					} else {
						wlr_output_state_set_mode(&state, fastest);
					}
				}
			}
		}
		if (!wlr_output_test_state(wlr_output, &state)) {
			struct wlr_output_mode *mode;
			wl_list_for_each (mode, &wlr_output->modes, link) {
				if (mode == preferred_mode) {
					continue;
				}

				wlr_output_state_set_mode(&state, mode);
				if (wlr_output_test_state(wlr_output, &state)) {
					break;
				}
			}
		}
	}

	/* An output with no modes of its own (headless: a remote session) takes
	 * its size from SG_OUTPUT_SIZE=WxH -- the RDP client's desktop size --
	 * instead of wlroots' fixed 1280x720. */
	const char *size = getenv("SG_OUTPUT_SIZE");
	int w, h;
	if (wl_list_empty(&wlr_output->modes) && size && sscanf(size, "%dx%d", &w, &h) == 2 && w >= 200 &&
		w <= 8192 && h >= 200 && h <= 8192) {
		wlr_output_state_set_custom_mode(&state, w, h, 0);
	}

	if (server->output_mode == CAGE_MULTI_OUTPUT_MODE_LAST && wl_list_length(&server->outputs) > 1) {
		struct cg_output *next = wl_container_of(output->link.next, next, link);
		output_disable(next);
	}

	if (!wlr_xcursor_manager_load(server->seat->xcursor_manager, wlr_output->scale)) {
		wlr_log(WLR_ERROR, "Cannot load XCursor theme for output '%s' with scale %f", wlr_output->name,
			wlr_output->scale);
	}

	wlr_log(WLR_DEBUG, "Enabling new output %s", wlr_output->name);
	if (wlr_output_commit_state(wlr_output, &state)) {
		output_layout_add_auto(output);
		output_arm_relink(output); /* a monitor that came back may still be waking */
	}
	/* the pointer at the new screen's scale (seat.c) */
	if (server->seat) {
		seat_update_cursor_size(server->seat, true);
	}

	view_position_all(output->server);
	update_output_manager_config(output->server);
}

/* sg-compositor: display power (wlr-output-power-management-unstable-v1).
 *
 * "Turn off the screen after" is swayidle running `wlopm --off '*'`; a screen
 * that is off is an output disabled in place -- it stays in the layout, so no
 * window moves and XWayland's screen keeps its size, and nothing is rendered
 * or scanned out. Any input turns it back on (see seat.c), as a monitor wakes
 * on Windows, so a dead idle daemon can never leave the screen black. The
 * output a Remote Desktop session is captured from is never turned off: the
 * remote user is looking at it. */
static void
output_set_power(struct cg_output *output, bool on)
{
	struct wlr_output *wlr_output = output->wlr_output;
	struct cg_server *server = output->server;

	if (!on && !wlr_output->enabled && output->recover.resetting) {
		/* off while its driver was stuck: it stays off until it is wanted */
		output->powered_off = true;
		output_recover_cancel(output);
		wlr_log(WLR_INFO, "Output %s powered off while its driver was stuck", wlr_output->name);
		return;
	}
	if (on ? !output->powered_off : !wlr_output->enabled) {
		return;
	}
	if (!on && server->remote && wlr_output == server->remote_output) {
		wlr_log(WLR_INFO, "Not turning off %s: a remote session shows it", wlr_output->name);
		return;
	}

	struct wlr_output_state state;
	wlr_output_state_init(&state);
	wlr_output_state_set_enabled(&state, on);
	if (wlr_output_commit_state(wlr_output, &state)) {
		output->powered_off = !on;
		wlr_log(WLR_INFO, "Output %s powered %s (%dx%d@%d mHz)", wlr_output->name, on ? "on" : "off",
			wlr_output->width, wlr_output->height, wlr_output->refresh);
		if (on) {
			wlr_output_schedule_frame(wlr_output);
			output_arm_relink(output);
		}
	} else {
		wlr_log(WLR_ERROR, "Could not power %s output %s", on ? "on" : "off", wlr_output->name);
	}
	wlr_output_state_finish(&state);
}

void
handle_output_power_set_mode(struct wl_listener *listener, void *data)
{
	struct wlr_output_power_v1_set_mode_event *event = data;
	struct cg_output *output = event->output->data;

	if (output) {
		output_set_power(output, event->mode == ZWLR_OUTPUT_POWER_V1_MODE_ON);
	}
}

void
output_power_wake(struct cg_server *server)
{
	struct cg_output *output;
	wl_list_for_each (output, &server->outputs, link) {
		if (output->powered_off) {
			output_set_power(output, true);
		}
	}
}

void
output_set_window_title(struct cg_output *output, const char *title)
{
	struct wlr_output *wlr_output = output->wlr_output;

	if (!wlr_output->enabled) {
		wlr_log(WLR_DEBUG, "Not setting window title for disabled output %s", wlr_output->name);
		return;
	}

	if (wlr_output_is_wl(wlr_output)) {
		wlr_wl_output_set_title(wlr_output, title);
#if WLR_HAS_X11_BACKEND
	} else if (wlr_output_is_x11(wlr_output)) {
		wlr_x11_output_set_title(wlr_output, title);
#endif
	}
}

static bool
output_config_apply(struct cg_server *server, struct wlr_output_configuration_v1 *config, bool test_only)
{
	struct wlr_output_configuration_head_v1 *head;
	bool any_enabled = false;

	/* Every program in the session may set the resolution, as
	 * ChangeDisplaySettings lets any program elsewhere -- that is what the
	 * Display settings page does. But not while the machine is locked, unless
	 * it is the lock screen asking, and never a layout with every display
	 * off: an ordinary program must not be able to blank the lock screen. */
	if (server->lock.locked) {
		struct wl_client *client = config->resource ? wl_resource_get_client(config->resource) : NULL;
		if (!client || !lock_client_is_privileged(&server->lock, client)) {
			return false;
		}
	}
	wl_list_for_each (head, &config->heads, link) {
		any_enabled |= head->state.enabled;
	}
	if (!any_enabled) {
		return false;
	}

	wl_list_for_each (head, &config->heads, link) {
		struct cg_output *output = head->state.output->data;

		if (!output_apply_config(output, head, test_only)) {
			return false;
		}
	}

	return true;
}

void
handle_output_manager_apply(struct wl_listener *listener, void *data)
{
	struct cg_server *server = wl_container_of(listener, server, output_manager_apply);
	struct wlr_output_configuration_v1 *config = data;

	if (output_config_apply(server, config, false)) {
		wlr_output_configuration_v1_send_succeeded(config);
	} else {
		wlr_output_configuration_v1_send_failed(config);
	}

	wlr_output_configuration_v1_destroy(config);
}

void
handle_output_manager_test(struct wl_listener *listener, void *data)
{
	struct cg_server *server = wl_container_of(listener, server, output_manager_test);
	struct wlr_output_configuration_v1 *config = data;

	if (output_config_apply(server, config, true)) {
		wlr_output_configuration_v1_send_succeeded(config);
	} else {
		wlr_output_configuration_v1_send_failed(config);
	}

	wlr_output_configuration_v1_destroy(config);
}
