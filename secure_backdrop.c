/*
 * sg-compositor: the secure prompt's backdrop (GitHub #37).
 *
 * Windows' User Account Control prompt sits on the secure desktop over a dimmed
 * picture of the person's desktop; ours sat on black. The consent prompt is a
 * program on an X server of its own (sg-session's sg-consent-ui), whose screen is
 * one opaque surface the size of the desktop, black but for the prompt's window.
 *
 * So the compositor itself takes the picture -- every output, rendered from its
 * own scene as the secure prompt engages, before anything of the prompt is up --
 * and, once the prompt says where its window is (SECURERECT on the control
 * socket, from the prompt's account only, while the secure prompt is up), shows
 * it dimmed over the prompt's black screen everywhere but that window. Only the
 * look changes: the picture is a still, so nothing a session program draws
 * meanwhile reaches the secure surface; it is never in any capture a program can
 * make (public_capture.c gives programs black while the prompt is up); it takes
 * no input (no view is under it: a click there reaches nothing); and it goes with
 * the prompt. Without SECURERECT (an older prompt) the screen stays as it was.
 *
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include "secure_backdrop.h"

#include <stdlib.h>
#include <pixman.h>
#include <wayland-server-core.h>
#include <wlr/render/swapchain.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>

#include "output.h"
#include "server.h"

/* Windows' dimming of the secure desktop's picture: about a third of its light */
#define BACKDROP_LIGHT 0.38f

#define MAX_SNAPSHOTS 8

static struct snapshot {
	struct wlr_buffer *buffer;
	struct wlr_box box; /* the output in the layout */
	float scale;
} snapshots[MAX_SNAPSHOTS];
static int n_snapshots;
static struct wlr_scene_tree *backdrop;
static struct wl_event_source *wait_timer;

static void redraw_all(struct cg_server *server);

/* How long the whole picture may stand before the prompt says where its windows are: the prompt
 * (Wine starting on its own X server) usually takes one to three seconds; one that never says
 * (an older prompt) is shown as before once this has passed, never hidden for good. */
#define WAIT_FOR_PROMPT_MS 12000

static int
prompt_wait_expired(void *data)
{
	wlr_log(WLR_INFO, "secure backdrop: no SECURERECT in %d ms: the prompt's own screen", WAIT_FOR_PROMPT_MS);
	if (backdrop) {
		wlr_scene_node_destroy(&backdrop->node);
		backdrop = NULL;
	}
	redraw_all(data);
	return 0;
}

static void
stop_wait(void)
{
	if (wait_timer) {
		wl_event_source_remove(wait_timer);
		wait_timer = NULL;
	}
}

/* every output drawn again, whole: the picture's own rendering (wlr_scene_output_build_state into a
 * swapchain of ours) took the scene's pending damage with it, and the screen stayed as it was until
 * something else changed -- on a real display the dimming and the picture never showed before the
 * prompt did */
static void
redraw_all(struct cg_server *server)
{
	struct cg_output *output;
	wl_list_for_each (output, &server->outputs, link) {
		struct wlr_scene_output *so = wlr_scene_get_scene_output(server->scene, output->wlr_output);
		if (!so) {
			continue;
		}
#ifndef SG_MUTANT_BACKDROP_NO_REDRAW
		wlr_damage_ring_add_whole(&so->damage_ring);
		pixman_region32_union_rect(&so->pending_commit_damage, &so->pending_commit_damage, 0, 0,
					   output->wlr_output->width, output->wlr_output->height);
#endif
		wlr_output_schedule_frame(output->wlr_output);
	}
}

void
secure_backdrop_clear(struct cg_server *server)
{
	(void) server;
	stop_wait();
	if (backdrop) {
		wlr_scene_node_destroy(&backdrop->node);
		backdrop = NULL;
	}
	for (int i = 0; i < n_snapshots; i++) {
		if (snapshots[i].buffer) {
			wlr_buffer_unlock(snapshots[i].buffer);
		}
	}
	n_snapshots = 0;
	redraw_all(server);
}

static struct wlr_buffer *
render_output(struct cg_server *server, struct wlr_output *output)
{
	struct wlr_scene_output *scene_output = wlr_scene_get_scene_output(server->scene, output);
	struct wlr_swapchain *swapchain;
	struct wlr_output_state state;
	struct wlr_buffer *buffer = NULL;

	if (!scene_output || !output->swapchain || !output->allocator) {
		return NULL;
	}
	if (!(swapchain = wlr_swapchain_create(output->allocator, output->width, output->height,
					       &output->swapchain->format))) {
		return NULL;
	}
	wlr_output_state_init(&state);
	if (wlr_scene_output_build_state(scene_output, &state,
					 &(struct wlr_scene_output_state_options){.swapchain = swapchain}) &&
	    (state.committed & WLR_OUTPUT_STATE_BUFFER) && state.buffer) {
		buffer = wlr_buffer_lock(state.buffer);
	}
	wlr_output_state_finish(&state);
	wlr_swapchain_destroy(swapchain); /* the locked picture outlives it */
	return buffer;
}

void
secure_backdrop_snapshot(struct cg_server *server)
{
	struct cg_output *output;
	bool privileged, border, dim;

	secure_backdrop_clear(server);
	/* the desktop as the person sees it, without what is not theirs */
	privileged = server->privileged_tree->node.enabled;
	border = server->capture_border_tree && server->capture_border_tree->node.enabled;
	dim = server->dim_rect && server->dim_rect->node.enabled;
	wlr_scene_node_set_enabled(&server->privileged_tree->node, false);
	if (server->capture_border_tree) {
		wlr_scene_node_set_enabled(&server->capture_border_tree->node, false);
	}
	if (server->dim_rect) {
		wlr_scene_node_set_enabled(&server->dim_rect->node, false);
	}
	wl_list_for_each (output, &server->outputs, link) {
		struct snapshot *s;
		if (n_snapshots >= MAX_SNAPSHOTS || !output->wlr_output->enabled) {
			continue;
		}
		s = &snapshots[n_snapshots];
		wlr_output_layout_get_box(server->output_layout, output->wlr_output, &s->box);
		s->scale = output->wlr_output->scale > 0 ? output->wlr_output->scale : 1;
		if (wlr_box_empty(&s->box) || !(s->buffer = render_output(server, output->wlr_output))) {
			continue;
		}
		n_snapshots++;
	}
	wlr_scene_node_set_enabled(&server->privileged_tree->node, privileged);
	if (server->capture_border_tree) {
		wlr_scene_node_set_enabled(&server->capture_border_tree->node, border);
	}
	if (server->dim_rect) {
		wlr_scene_node_set_enabled(&server->dim_rect->node, dim);
	}
	wlr_log(WLR_INFO, "secure backdrop: %d output pictures taken", n_snapshots);
	redraw_all(server);
}

/* a piece of one output's picture, dimmed, at PIECE (layout coordinates).
 *
 * The dimming is a translucent black rectangle over the picture, not the picture drawn translucent
 * over black (i1671): wlroots 0.18 leaves a black opaque rectangle out of the frame and scans a
 * buffer that covers a whole output out directly, its opacity ignored -- an output with none of the
 * prompt's windows, whose one piece is all of it, showed its picture undimmed and never changed for
 * as long as the prompt was up (the clock stood still). Picture and dimming are two things to draw:
 * never one buffer to scan out. */
static void
add_piece(struct snapshot *s, const struct wlr_box *piece)
{
	struct wlr_scene_rect *black, *dim;
	struct wlr_scene_buffer *picture;

	if (wlr_box_empty(piece)) {
		return;
	}
	black = wlr_scene_rect_create(backdrop, piece->width, piece->height, (float[4]) {0, 0, 0, 1});
	if (black) {
		wlr_scene_node_set_position(&black->node, piece->x, piece->y);
	}
#ifndef SG_MUTANT_BACKDROP_BLACK
	picture = wlr_scene_buffer_create(backdrop, s->buffer);
	if (!picture) {
		return;
	}
	wlr_scene_buffer_set_source_box(picture, &(struct wlr_fbox){
							 .x = (piece->x - s->box.x) * s->scale,
							 .y = (piece->y - s->box.y) * s->scale,
							 .width = piece->width * s->scale,
							 .height = piece->height * s->scale,
						 });
	wlr_scene_buffer_set_dest_size(picture, piece->width, piece->height);
	wlr_scene_node_set_position(&picture->node, piece->x, piece->y);
#ifndef SG_MUTANT_BACKDROP_SCANOUT
	/* premultiplied: black at 1 - BACKDROP_LIGHT leaves BACKDROP_LIGHT of the picture's light */
	dim = wlr_scene_rect_create(backdrop, piece->width, piece->height, (float[4]) {0, 0, 0, 1.0f - BACKDROP_LIGHT});
	if (dim) {
		wlr_scene_node_set_position(&dim->node, piece->x, piece->y);
	}
#else
	/* the old way: the picture itself translucent over black, scanned out whole */
	(void) dim;
	wlr_scene_buffer_set_opacity(picture, BACKDROP_LIGHT);
#endif
#else
	(void) picture;
	(void) dim;
#endif
}

bool
secure_backdrop_show(struct cg_server *server, const struct wlr_box *holes, int n_holes)
{
	if (!n_snapshots) {
		return false;
	}
	stop_wait();
	if (backdrop) {
		wlr_scene_node_destroy(&backdrop->node);
	}
	/* over the prompt's screen, under nothing else that is secure */
	if (!(backdrop = wlr_scene_tree_create(&server->scene->tree))) {
		return false;
	}
	wlr_scene_node_place_above(&backdrop->node, &server->privileged_tree->node);
	for (int i = 0; i < n_snapshots; i++) {
		struct snapshot *s = &snapshots[i];
		pixman_region32_t region;
		pixman_box32_t *rects;
		int n;

		/* the output less the prompt's windows */
		pixman_region32_init_rect(&region, s->box.x, s->box.y, s->box.width, s->box.height);
		for (int k = 0; k < n_holes; k++) {
			pixman_region32_t hole;
			pixman_region32_init_rect(&hole, holes[k].x, holes[k].y, holes[k].width, holes[k].height);
			pixman_region32_subtract(&region, &region, &hole);
			pixman_region32_fini(&hole);
		}
		rects = pixman_region32_rectangles(&region, &n);
		for (int k = 0; k < n; k++) {
			add_piece(s, &(struct wlr_box){rects[k].x1, rects[k].y1, rects[k].x2 - rects[k].x1,
						       rects[k].y2 - rects[k].y1});
		}
		pixman_region32_fini(&region);
	}
	redraw_all(server);
	return true;
}

/* The secure prompt engages: the picture, dimmed and whole, at once -- the prompt's X server shows
 * its black screen a moment before the prompt is drawn on it (one to three seconds: the screen went
 * black, GitHub #37) -- until the prompt says where its windows are, or WAIT_FOR_PROMPT_MS. */
void
secure_backdrop_engage(struct cg_server *server)
{
	secure_backdrop_snapshot(server);
#ifndef SG_MUTANT_BACKDROP_LATE
	if (secure_backdrop_show(server, NULL, 0)) {
		wait_timer = wl_event_loop_add_timer(wl_display_get_event_loop(server->wl_display), prompt_wait_expired, server);
		if (wait_timer) {
			wl_event_source_timer_update(wait_timer, WAIT_FOR_PROMPT_MS);
		}
	}
#else
	(void) prompt_wait_expired;
#endif
}
