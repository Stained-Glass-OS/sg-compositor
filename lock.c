/*
 * sg-compositor: lock mode and privileged clients.
 *
 * While the machine is locked, exactly one class of client may be seen or
 * receive input: those that connected on the privileged socket, which is
 * where the lock screen lives (ADR 0009). Everything else -- in particular
 * the user session's XWayland -- is hidden and gets no keyboard or pointer
 * focus, so it is sent no input events at all.
 *
 * That is the load-bearing property. The adversarial gate showed that freezing
 * the user session is not enough on its own: a frozen program polling
 * GetAsyncKeyState recovers the keys pressed while it was frozen, because the
 * press bits accumulate in the X server's state. So the events must never
 * reach the user's X server. Keyboard focus decides where they go, and only
 * the compositor decides keyboard focus.
 *
 * Authority comes from SO_PEERCRED, the kernel's statement of who is on the
 * other end of a socket. The compositor runs as the logged-in user, so file
 * permissions cannot keep that user's own programs away from its sockets; the
 * peer uid can. Anyone in the session may LOCK. Only the machine session's
 * account or root may UNLOCK, or connect as a privileged client.
 *
 * Copyright (C) 2026 David Hamner and the Stained Glass OS contributors
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include "lock.h"
#include "idle_inhibit_v1.h"
#include "session_x11.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend/headless.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/box.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/log.h>

#include "elevated.h"
#include "stack.h"
#include "secure_backdrop.h"
#include "output.h"
#include "seat.h"
#include "server.h"
#include "view.h"

/* Security events are logged at ERROR so they appear in a release build,
 * which logs nothing below it: a refused unlock or a refused privileged
 * client is exactly what an administrator needs to see. */
#define AUDIT(...) wlr_log(WLR_ERROR, "audit: " __VA_ARGS__)

struct cg_watcher {
	struct wl_list link;
	int fd;
	struct wl_event_source *source;
};

static void
watcher_free(struct cg_watcher *w)
{
	wl_list_remove(&w->link);
	wl_event_source_remove(w->source);
	close(w->fd);
	free(w);
}

/* An INHIBIT connection: idle is held off until it closes. */
struct cg_inhibit {
	struct cg_server *server;
	int fd;
	struct wl_event_source *source;
};

static int
handle_inhibit_event(int fd, uint32_t mask, void *data)
{
	struct cg_inhibit *inh = data;
	struct cg_server *server = inh->server;

	(void) fd;
	(void) mask;
	/* hung up (or wrote something, which it should not): released */
	wl_event_source_remove(inh->source);
	close(inh->fd);
	free(inh);
	server->control_inhibitors--;
	idle_inhibit_v1_check_active(server);
	return 0;
}

/* A watcher's only traffic is what we send; anything readable means it hung
 * up or misbehaved, and either way it is done. */
static int
handle_watcher_event(int fd, uint32_t mask, void *data)
{
	(void) fd;
	(void) mask;
	watcher_free(data);
	return 0;
}

static void
send_watchers(struct wl_list *list, const char *event)
{
	struct cg_watcher *w, *tmp;
	wl_list_for_each_safe (w, tmp, list, link) {
		if (send(w->fd, event, strlen(event), MSG_NOSIGNAL) < 0) {
			watcher_free(w);
		}
	}
}

/* The session as its programs see it: locked by the user (a secure prompt
 * or the security screen is not a lock to them), taken by Remote Desktop,
 * viewed remotely. */
static bool
session_locked(struct cg_lock *lock)
{
	return lock->locked && !lock->secure && !lock->sas;
}

void
lock_session_update(struct cg_lock *lock)
{
	struct cg_server *server = lock->server;
	bool locked = session_locked(lock), remote = server->remote, shadow = server->shadow_client != NULL;

	/* Remote Desktop's coming and going first: the session moves, then it
	 * is locked or unlocked where it now is. */
	if (remote != lock->told_remote) {
		lock->told_remote = remote;
		send_watchers(&lock->session_watchers, remote ? "remote-connect\n" : "remote-disconnect\n");
	}
#ifdef SG_MUTANT_SESSION_NO_LOCK
	locked = lock->told_locked;
#endif
	if (locked != lock->told_locked) {
		lock->told_locked = locked;
		send_watchers(&lock->session_watchers, locked ? "lock\n" : "unlock\n");
	}
	if (shadow != lock->told_shadow) {
		lock->told_shadow = shadow;
		send_watchers(&lock->session_watchers, shadow ? "shadow-start\n" : "shadow-end\n");
	}
}

static void
notify_watchers(struct cg_lock *lock, const char *event)
{
	send_watchers(&lock->watchers, event);
	lock_session_update(lock);
}

struct cg_privileged_client {
	struct wl_list link;
	struct wl_client *client;
	struct wl_listener destroy;
	struct cg_lock *lock;
	/* may bind screen capture and input injection: root, and remote support
	 * (-R); not the lock screen, a consent prompt or an elevated program */
	bool may_capture;
	/* remote support (a machine-account client admitted by -R): a capture
	 * shows the frame round the screen for a while */
	bool notice;
	struct wl_listener resource_created;
};

/* How long the frame stays after a remote-support client's last capture: a
 * VNC server polls the screen several times a second while someone views it,
 * and not at all when nobody does. */
#define CAPTURE_NOTICE_MS 3000

static void notice_frame_update(struct cg_server *server);

#ifndef SO_PEERPIDFD
#define SO_PEERPIDFD 77
#endif

/* The control group of the process at the other end of fd (its "0::/..."
 * line), which peer_in_cgroups matches against a comma-separated list (full
 * cgroup v2 paths, a group or below it). The kernel's word again: the cgroup of the process that connected, read through
 * /proc while its pidfd shows it has not exited -- so a pid reused since
 * cannot answer for it. Only root can move a process into a system
 * service's cgroup, so a machine-account program started anywhere else (an
 * elevated program, under sg-brokerd) cannot place itself there. Anything
 * that cannot be established: no. */
static bool
peer_cgroup(int fd, char *line, size_t size)
{
	struct ucred cred;
	socklen_t len = sizeof(cred), plen = sizeof(int);
	int pidfd = -1;
	char path[64];
	bool found = false;
	FILE *f;

	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) < 0 || cred.pid <= 0) {
		return false;
	}
	if (getsockopt(fd, SOL_SOCKET, SO_PEERPIDFD, &pidfd, &plen) < 0 || pidfd < 0) {
		return false;
	}
	snprintf(path, sizeof(path), "/proc/%d/cgroup", (int) cred.pid);
	if ((f = fopen(path, "re"))) {
		while (fgets(line, (int) size, f)) {
			if (!strncmp(line, "0::/", 4)) {
				line[strcspn(line, "\n")] = 0;
				found = true;
				break;
			}
		}
		fclose(f);
	}
	{
		/* a pidfd is readable once its process has exited */
		struct pollfd pfd = {.fd = pidfd, .events = POLLIN};
		if (poll(&pfd, 1, 0) != 0) {
			found = false;
		}
	}
	close(pidfd);
	return found;
}

/* line: a "0::/..." line of /proc/PID/cgroup */
static bool
cgroup_in_list(const char *line, const char *list)
{
	const char *cg = line + 3;
	for (const char *e = list; *e;) {
		size_t n = strcspn(e, ",");
		if (n > 1 && e[0] == '/' && !strncmp(cg, e, n) && (cg[n] == 0 || cg[n] == '/')) {
			return true;
		}
		e += n;
		if (*e == ',') {
			e++;
		}
	}
	return false;
}

static bool
peer_in_cgroups(int fd, const char *list)
{
	char line[4096];
	if (!peer_cgroup(fd, line, sizeof(line))) {
		return false;
	}
#ifdef SG_MUTANT_SUPPORT_ANY_CGROUP
	return true;
#endif
	return cgroup_in_list(line, list);
}

static bool
peer_uid(int fd, uid_t *uid)
{
	struct ucred cred;
	socklen_t len = sizeof(cred);
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) < 0) {
		return false;
	}
	*uid = cred.uid;
	return true;
}

/* -E: is the (non-root) process at the other end of fd an elevated program?
 * The kernel's word on its control group (peer_in_cgroups). Only root moves
 * a process out of sg-brokerd's elevated group, so an elevated program
 * cannot leave it; one that cannot be placed counts as elevated. */
static bool
peer_is_elevated(struct cg_lock *lock, int fd, uid_t uid)
{
#ifdef SG_MUTANT_ELEVATED_ANY_CGROUP
	return false;
#endif
	char line[4096];
	if (uid == 0 || !lock->elevated_cgroups) {
		return false;
	}
	if (!peer_cgroup(fd, line, sizeof(line))) {
		return true;
	}
	return cgroup_in_list(line, lock->elevated_cgroups);
}

/* The machine session's account, or root. */
static bool
uid_may_unlock(struct cg_lock *lock, uid_t uid)
{
	return uid == 0 || (lock->have_lock_uid && uid == lock->lock_uid);
}

/* Anyone in this session may lock: the session's own user, the machine
 * session, root. */
static bool
uid_may_lock(struct cg_lock *lock, uid_t uid)
{
	return uid == getuid() || uid_may_unlock(lock, uid);
}

/* KEYMAP's names: XKB's characters only (what xkbcommon's rules take), at
 * most four layouts; "-" is "none" for the variants and options */
static bool
keymap_names_ok(const char *s, bool layouts)
{
	int commas = 0;
	if (!layouts && !strcmp(s, "-")) {
		return true;
	}
	if (!*s) {
		return false;
	}
	for (const char *c = s; *c; c++) {
		if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
		      strchr("_,:()+-", *c))) {
			return false;
		}
		commas += *c == ',';
	}
	return !layouts || commas < 4;
}

static int
listen_on(const char *path)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	int fd;

	if (strlen(path) >= sizeof(addr.sun_path)) {
		wlr_log(WLR_ERROR, "socket path too long: %s", path);
		return -1;
	}
	strcpy(addr.sun_path, path);
	/* A socket someone still answers on belongs to a running compositor:
	 * never take it over. Unlinking it would leave that session's lock screen
	 * unable to reach its compositor -- unlockable never again (2026-11-22: a
	 * test compositor started with the live session's paths replaced David's
	 * sockets, and his locked desktop could not be unlocked). Only a stale
	 * socket (nobody listening) is removed. Mutant SG_MUTANT_STEAL_SOCKET. */
	if (!getenv("SG_MUTANT_STEAL_SOCKET")) {
		int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (probe >= 0) {
			int alive = connect(probe, (struct sockaddr *) &addr, sizeof(addr)) == 0;
			close(probe);
			if (alive) {
				wlr_log(WLR_ERROR, "%s is in use by a running compositor; not taking it over", path);
				return -1;
			}
		}
	}
	unlink(path);
	if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)) < 0) {
		return -1;
	}
	if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) < 0 || listen(fd, 8) < 0) {
		wlr_log_errno(WLR_ERROR, "cannot listen on %s", path);
		close(fd);
		return -1;
	}
	/* Reachable by anyone who can reach the path: the peer-uid checks below
	 * are the authority, not this mode. */
	chmod(path, 0666);
	return fd;
}

static void
privileged_destroy(struct wl_listener *listener, void *data)
{
	struct cg_privileged_client *pc = wl_container_of(listener, pc, destroy);
	(void) data;
	wl_list_remove(&pc->link);
	wl_list_remove(&pc->destroy.link);
	if (pc->notice) {
		wl_list_remove(&pc->resource_created.link);
	}
	free(pc);
}

static int
capture_notice_expire(void *data)
{
	struct cg_lock *lock = data;
	if (lock->support_capturing) {
		lock->support_capturing = false;
		AUDIT("remote support stopped capturing the screen");
		notice_frame_update(lock->server);
	}
	return 0;
}

/* Every object a remote-support client makes: a screencopy (or dmabuf
 * export) frame is a capture. */
static void
privileged_resource_created(struct wl_listener *listener, void *data)
{
	struct cg_privileged_client *pc = wl_container_of(listener, pc, resource_created);
	const char *cls = wl_resource_get_class(data);

	if (!cls || (strcmp(cls, "zwlr_screencopy_frame_v1") && strcmp(cls, "zwlr_export_dmabuf_frame_v1"))) {
		return;
	}
	struct cg_lock *lock = pc->lock;
#ifndef SG_MUTANT_SUPPORT_NO_NOTICE
	if (!lock->support_capturing) {
		lock->support_capturing = true;
		AUDIT("remote support is capturing the screen: the frame shows");
		notice_frame_update(lock->server);
	}
#endif
	if (!lock->support_notice_timer) {
		lock->support_notice_timer = wl_event_loop_add_timer(
			wl_display_get_event_loop(lock->server->wl_display), capture_notice_expire, lock);
	}
	if (lock->support_notice_timer) {
		wl_event_source_timer_update(lock->support_notice_timer, CAPTURE_NOTICE_MS);
	}
}

/* A new privileged client: on the privileged socket, or a connection root's
 * RDP monitor handed over (REMOTE, SHADOW). */
static struct cg_privileged_client *
privileged_add(struct cg_lock *lock, struct wl_client *client, bool may_capture, bool notice)
{
	struct cg_privileged_client *pc = calloc(1, sizeof(*pc));
	if (!pc) {
		return NULL;
	}
	pc->client = client;
	pc->lock = lock;
	pc->may_capture = may_capture;
	pc->destroy.notify = privileged_destroy;
	wl_client_add_destroy_listener(client, &pc->destroy);
	if (notice) {
		pc->notice = true;
		pc->resource_created.notify = privileged_resource_created;
		wl_client_add_resource_created_listener(client, &pc->resource_created);
	}
	wl_list_insert(&lock->privileged, &pc->link);
	return pc;
}

static int
handle_lock_connection(int fd, uint32_t mask, void *data)
{
	struct cg_lock *lock = data;
	int client_fd;
	uid_t uid = (uid_t) -1; /* reported as -1 if the kernel cannot say */

	(void) fd;
	(void) mask;
	if ((client_fd = accept4(lock->lock_fd, NULL, NULL, SOCK_CLOEXEC)) < 0) {
		return 0;
	}
	if (!peer_uid(client_fd, &uid) || !uid_may_unlock(lock, uid)) {
		AUDIT("privileged socket refused uid %d", (int) uid);
		close(client_fd);
		return 0;
	}
	if (peer_is_elevated(lock, client_fd, uid)) {
		AUDIT("privileged socket refused uid %d: an elevated program", (int) uid);
		close(client_fd);
		return 0;
	}

	/* Capture and injection (remote support, ADR 0010 pattern A): root, or
	 * -- when -R names where remote support runs -- the machine account's
	 * processes there only. Decided now, from the connecting process. */
	bool support = uid != 0 && lock->support_cgroups;
	bool may_capture = uid == 0 || !lock->support_cgroups || peer_in_cgroups(client_fd, lock->support_cgroups);

	struct wl_client *client = wl_client_create(lock->server->wl_display, client_fd);
	if (!client) {
		close(client_fd);
		return 0;
	}
	if (!privileged_add(lock, client, may_capture, support && may_capture)) {
		wl_client_destroy(client);
		return 0;
	}
	if (support && may_capture) {
		AUDIT("privileged socket accepted uid %d: remote support (capture and input)", (int) uid);
	} else if (!may_capture) {
		AUDIT("privileged socket accepted uid %d, without capture or input injection", (int) uid);
	} else {
		AUDIT("privileged socket accepted uid %d", (int) uid);
	}
	return 0;
}

/* Remote Desktop takes over the console session, as on Windows: the user's
 * windows move to an output of their own, at the console's size so the
 * desktop keeps its size, which the RDP daemon captures and feeds its
 * virtual keyboard and pointer to; the console shows nothing and takes no
 * input but Ctrl+Alt+Del, which gives the session back to the console
 * (remote_detach), locked. Only the lock account or root may ask: it
 * unlocks the session, so the RDP daemon's root monitor asks after PAM
 * accepted that user's password. */
bool
remote_attach(struct cg_server *server, char *reply, size_t len)
{
	struct cg_output *output;
	struct wlr_box box = {0};

	if (!server->remote_backend || server->lock.secure) {
		return false;
	}
	if (!server->remote) {
		wl_list_for_each (output, &server->outputs, link) {
			if (!output->wlr_output->enabled) {
				continue;
			}
			wlr_output_layout_get_box(server->output_layout, output->wlr_output, &box);
			if (!wlr_box_empty(&box)) {
				break;
			}
		}
		if (wlr_box_empty(&box)) {
			box.width = 1280;
			box.height = 720;
		}
		struct wlr_output *wlr_output = wlr_headless_add_output(server->remote_backend, box.width, box.height);
		if (!wlr_output) {
			return false;
		}
		server->remote_output = wlr_output;
		server->remote = true;
		AUDIT("remote desktop took the session (%s, %dx%d)", wlr_output->name, box.width, box.height);
		lock_release(&server->lock);
		lock_session_update(&server->lock);
		view_position_all(server);
		wlr_seat_pointer_notify_clear_focus(server->seat->seat);
	}
	snprintf(reply, len, "OK remote %s %dx%d\n", server->remote_output->name, server->remote_output->width,
		 server->remote_output->height);
	return true;
}

void
remote_detach(struct cg_server *server, const char *why)
{
	struct wlr_output *wlr_output = server->remote_output;
	struct wl_client *client = server->remote_client;

	if (!server->remote) {
		return;
	}
	server->remote = false;
	server->remote_output = NULL;
	if (client) {
		wl_list_remove(&server->remote_client_destroy.link);
		server->remote_client = NULL;
	}
	AUDIT("remote desktop gave the session back (%s)", why);
	/* Locked before the windows come back to the console. */
	lock_session_update(&server->lock);
	lock_engage(&server->lock);
	if (wlr_output) {
		wlr_output_destroy(wlr_output);
	}
	view_position_all(server);
	/* Taken back at the console: the remote connection loses the session,
	 * its capture and its input, at once. */
	if (client) {
		wl_client_destroy(client);
	}
}

static void
handle_remote_client_destroy(struct wl_listener *listener, void *data)
{
	struct cg_server *server = wl_container_of(listener, server, remote_client_destroy);
	(void) data;
	wl_list_remove(&server->remote_client_destroy.link);
	server->remote_client = NULL;
	remote_detach(server, "remote desktop disconnected");
}

/* The RDP daemon's end of a socketpair, passed with REMOTE: a privileged
 * client like one on the privileged socket, whose going away ends the
 * remote session. */
static bool
adopt_remote_client(struct cg_lock *lock, int fd)
{
	struct cg_server *server = lock->server;
	struct cg_privileged_client *pc;
	struct wl_client *client;

	if (server->remote_client) {
		close(fd);
		return false; /* one remote connection at a time */
	}
	if (!(client = wl_client_create(server->wl_display, fd))) {
		close(fd);
		return false;
	}
	if (!(pc = privileged_add(lock, client, true, false))) {
		wl_client_destroy(client);
		return false;
	}
	server->remote_client = client;
	server->remote_client_destroy.notify = handle_remote_client_destroy;
	wl_client_add_destroy_listener(client, &server->remote_client_destroy);
	return true;
}

/* Console shadow (E1 pattern A, the Windows "shadow" / remote assistance
 * way): Remote Desktop views -- or, with control, views and drives -- this
 * session where it is. Unlike REMOTE nothing moves: the console keeps its
 * screen and its input, the session stays as unlocked or locked as it was,
 * and the remote side captures the console's own output. What the RDP
 * daemon's root monitor hands over with SHADOW is its end of a socketpair,
 * adopted as a privileged client; whether the person at the console agreed
 * (another user's request) the monitor settled before asking, through the
 * broker's prompt on the secure surface.
 *
 * View only is enforced here, not by the daemon: the shadow's connection is
 * not even offered the virtual keyboard and pointer (global_filter). While
 * it lasts, a frame round the screen -- over everything, a lock screen too
 * -- tells whoever is at the console. When the connection closes, the frame
 * goes and nothing else changes. Ctrl+Alt+Del at the console ends it
 * (seat.c). */
static void
shadow_frame_show(struct cg_server *server, bool on)
{
	struct wlr_box box = {0};
	const int t = 5; /* thickness */

	if (!server->shadow_frame_tree) {
		return;
	}
	if (on) {
		wlr_output_layout_get_box(server->output_layout, NULL, &box);
		if (wlr_box_empty(&box)) {
			box.width = box.height = 2 * t + 1;
		}
		wlr_scene_node_set_position(&server->shadow_frame[0]->node, box.x, box.y);
		wlr_scene_rect_set_size(server->shadow_frame[0], box.width, t);
		wlr_scene_node_set_position(&server->shadow_frame[1]->node, box.x, box.y + box.height - t);
		wlr_scene_rect_set_size(server->shadow_frame[1], box.width, t);
		wlr_scene_node_set_position(&server->shadow_frame[2]->node, box.x, box.y + t);
		wlr_scene_rect_set_size(server->shadow_frame[2], t, box.height - 2 * t);
		wlr_scene_node_set_position(&server->shadow_frame[3]->node, box.x + box.width - t, box.y + t);
		wlr_scene_rect_set_size(server->shadow_frame[3], t, box.height - 2 * t);
		wlr_scene_node_raise_to_top(&server->shadow_frame_tree->node);
	}
	wlr_scene_node_set_enabled(&server->shadow_frame_tree->node, on);
}

/* The frame shows while a console shadow lasts, and while remote support
 * captures the screen. */
static void
notice_frame_update(struct cg_server *server)
{
	shadow_frame_show(server, server->shadow_client || server->lock.support_capturing);
}

static void
handle_shadow_client_destroy(struct wl_listener *listener, void *data)
{
	struct cg_server *server = wl_container_of(listener, server, shadow_client_destroy);
	(void) data;
	wl_list_remove(&server->shadow_client_destroy.link);
	server->shadow_client = NULL;
	server->shadow_control = false;
	notice_frame_update(server);
	AUDIT("remote view ended");
	lock_session_update(&server->lock);
}

void
shadow_end(struct cg_server *server, const char *why)
{
	if (!server->shadow_client) {
		return;
	}
	AUDIT("remote view ended by %s", why);
	wl_client_destroy(server->shadow_client); /* the destroy listener does the rest */
}

/* SHADOW view|control with the connection's fd. Returns false, having closed
 * fd, when it cannot: one remote viewer at a time, and not while Remote
 * Desktop has taken the session over. */
static bool
shadow_attach(struct cg_lock *lock, int fd, bool control, char *reply, size_t len)
{
	struct cg_server *server = lock->server;
	struct cg_privileged_client *pc;
	struct wl_client *client;
	struct cg_output *output;
	struct wlr_output *shown = NULL;

	if (server->shadow_client || server->remote_client || server->remote) {
		close(fd);
		return false;
	}
	if (!(client = wl_client_create(server->wl_display, fd))) {
		close(fd);
		return false;
	}
	if (!(pc = privileged_add(lock, client, true, false))) {
		wl_client_destroy(client);
		return false;
	}
	server->shadow_client = client;
	server->shadow_control = control;
	server->shadow_client_destroy.notify = handle_shadow_client_destroy;
	wl_client_add_destroy_listener(client, &server->shadow_client_destroy);
	shadow_frame_show(server, true);
	AUDIT("remote view started (%s)", control ? "view and control" : "view only");
	lock_session_update(&lock->server->lock);

	wl_list_for_each (output, &server->outputs, link) {
		if (output->wlr_output->enabled) {
			shown = output->wlr_output;
			break;
		}
	}
	snprintf(reply, len, "OK shadow %s %dx%d %s\n", shown ? shown->name : "-", shown ? shown->width : 0,
		 shown ? shown->height : 0, control ? "control" : "view");
	return true;
}

/* One command per connection: LOCK, UNLOCK, SECURE, RELEASE, SAS <action>, WATCH, SESSION, INHIBIT, MAGNIFY, IDLE, STATUS,
 * REMOTE (optionally with the remote connection's fd), LOCAL, or SHADOW view|control
 * (with the shadow connection's fd). */
static int
handle_control_connection(int fd, uint32_t mask, void *data)
{
	struct cg_lock *lock = data;
	char buf[512] = {0}, remote_reply[128], kbd_reply[640];
	const char *reply;
	int passed_fd = -1;
	int fds[3] = {-1, -1, -1}, n_fds = 0;
	int client_fd;
	uid_t uid = (uid_t) -1; /* reported as -1 if the kernel cannot say */
	ssize_t n;

	(void) fd;
	(void) mask;
	if ((client_fd = accept4(lock->control_fd, NULL, NULL, SOCK_CLOEXEC)) < 0) {
		return 0;
	}
	/* The request is tiny and sent at once; a client that dawdles gets
	 * nothing rather than stalling the compositor. */
	struct timeval tv = {.tv_sec = 1};
	setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	if (!peer_uid(client_fd, &uid)) {
		close(client_fd);
		return 0;
	}
	/* -E: an elevated program, though it runs as the machine account, is
	 * refused the lock's own commands -- it is not the lock screen, the
	 * consent prompt or Remote Desktop's monitor */
	bool elevated = peer_is_elevated(lock, client_fd, uid);
	{
		/* REMOTE may come with a descriptor, ELEVATED with three
		 * (SCM_RIGHTS). */
		char cbuf[CMSG_SPACE(3 * sizeof(int))];
		struct iovec iov = {.iov_base = buf, .iov_len = sizeof(buf) - 1};
		struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf)};
		struct cmsghdr *cm;
		n = recvmsg(client_fd, &mh, MSG_CMSG_CLOEXEC);
		for (cm = n > 0 ? CMSG_FIRSTHDR(&mh) : NULL; cm; cm = CMSG_NXTHDR(&mh, cm)) {
			if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
				size_t k = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
				for (size_t j = 0; j < k; j++) {
					int f;
					memcpy(&f, CMSG_DATA(cm) + j * sizeof(int), sizeof(int));
					if (n_fds < 3) {
						fds[n_fds++] = f;
					} else {
						close(f);
					}
				}
			}
		}
	}
	if (n > 0 && buf[n - 1] == '\n') {
		buf[n - 1] = 0;
	}
	/* One descriptor is REMOTE's; three are ELEVATED's, taken below. */
	if (n_fds == 1) {
		passed_fd = fds[0];
		fds[0] = -1;
		n_fds = 0;
	}

	if (!strcmp(buf, "LOCK")) {
		if (uid_may_lock(lock, uid)) {
			lock_engage(lock);
			reply = "OK locked\n";
		} else {
			AUDIT("refused LOCK from uid %d", (int) uid);
			reply = "ERR not permitted\n";
		}
	} else if (!strcmp(buf, "UNLOCK")) {
		if (uid_may_unlock(lock, uid) && !elevated) {
			lock_release(lock);
			reply = "OK unlocked\n";
		} else {
			AUDIT("refused UNLOCK from uid %d", (int) uid);
			reply = "ERR not permitted\n";
		}
	} else if (!strcmp(buf, "WATCH")) {
		struct cg_watcher *w;
		if (!(uid_may_unlock(lock, uid) && !elevated) || !(w = calloc(1, sizeof(*w)))) {
			reply = "ERR not permitted\n";
		} else {
			fcntl(client_fd, F_SETFL, fcntl(client_fd, F_GETFL) | O_NONBLOCK);
			w->fd = client_fd;
			w->source = wl_event_loop_add_fd(wl_display_get_event_loop(lock->server->wl_display), client_fd,
							 WL_EVENT_READABLE, handle_watcher_event, w);
			wl_list_insert(&lock->watchers, &w->link);
			reply = lock->locked ? "OK locked\n" : "OK unlocked\n";
			if (send(client_fd, reply, strlen(reply), MSG_NOSIGNAL) < 0) {
				watcher_free(w);
			}
			return 0; /* the connection stays open */
		}
	} else if (!strcmp(buf, "SESSION")) {
		/* Anyone in the session may follow its state, as any Windows
		 * program may register for session notifications; nothing is
		 * said of secure prompts or the security screen. */
		struct cg_watcher *w;
		char state[96];
		if (!uid_may_lock(lock, uid) || !(w = calloc(1, sizeof(*w)))) {
			reply = "ERR not permitted\n";
		} else {
			fcntl(client_fd, F_SETFL, fcntl(client_fd, F_GETFL) | O_NONBLOCK);
			w->fd = client_fd;
			w->source = wl_event_loop_add_fd(wl_display_get_event_loop(lock->server->wl_display), client_fd,
							 WL_EVENT_READABLE, handle_watcher_event, w);
			wl_list_insert(&lock->session_watchers, &w->link);
			snprintf(state, sizeof(state), "OK session locked=%d remote=%d shadow=%d\n", lock->told_locked,
				 lock->told_remote, lock->told_shadow);
			if (send(client_fd, state, strlen(state), MSG_NOSIGNAL) < 0) {
				watcher_free(w);
			}
			return 0; /* the connection stays open */
		}
	} else if (!strcmp(buf, "INHIBIT")) {
		/* Anyone in the session may keep the screen on, as any Wayland
		 * client may with an idle inhibitor; the hold lasts as long as the
		 * connection does. */
		struct cg_inhibit *inh;
		if (!uid_may_lock(lock, uid) || !(inh = calloc(1, sizeof(*inh)))) {
			reply = "ERR not permitted\n";
		} else {
			fcntl(client_fd, F_SETFL, fcntl(client_fd, F_GETFL) | O_NONBLOCK);
			inh->server = lock->server;
			inh->fd = client_fd;
			inh->source = wl_event_loop_add_fd(wl_display_get_event_loop(lock->server->wl_display), client_fd,
							   WL_EVENT_READABLE, handle_inhibit_event, inh);
			lock->server->control_inhibitors++;
#ifndef SG_MUTANT_INHIBIT_IGNORED
			idle_inhibit_v1_check_active(lock->server);
#endif
			if (send(client_fd, "OK inhibited\n", 13, MSG_NOSIGNAL) < 0) {
				handle_inhibit_event(client_fd, 0, inh);
			}
			return 0; /* the connection stays open */
		}
	} else if (!strcmp(buf, "MAGNIFY")) {
		/* Anyone in the session may magnify the screen, as any Windows
		 * program may (MagSetFullscreenTransform): it says only what to
		 * show, nothing is sent back but OK; nothing secure is magnified
		 * (magnifier.c). It lasts as long as the connection does. */
		if (!uid_may_lock(lock, uid)) {
			reply = "ERR not permitted\n";
		} else {
			fcntl(client_fd, F_SETFL, fcntl(client_fd, F_GETFL) | O_NONBLOCK);
			magnifier_take_connection(lock->server, client_fd);
			return 0; /* the connection stays open */
		}
	} else if (!strcmp(buf, "CAPTUREBORDER")) {
		/* Anyone in the session may frame what it captures, as any
		 * Windows program's Windows.Graphics.Capture session is framed:
		 * it only shows a border, nothing is sent back but OK; it lasts
		 * as long as the connection does (capture_border.c). */
		if (!uid_may_lock(lock, uid)) {
			reply = "ERR not permitted\n";
		} else {
			fcntl(client_fd, F_SETFL, fcntl(client_fd, F_GETFL) | O_NONBLOCK);
			capture_border_take_connection(lock->server, client_fd);
			return 0; /* the connection stays open */
		}
	} else if (!strcmp(buf, "IDLE")) {
		reply = lock->server->control_inhibitors > 0 || !wl_list_empty(&lock->server->inhibitors)
				? "OK inhibited\n" : "OK not inhibited\n";
	} else if (!strcmp(buf, "SECURE")) {
		if (!(uid_may_unlock(lock, uid) && !elevated)) {
			AUDIT("refused SECURE from uid %d", (int) uid);
			reply = "ERR not permitted\n";
		} else if (lock_secure_engage(lock)) {
			reply = "OK secure\n";
		} else {
			reply = "ERR locked\n";
		}
	} else if (!strncmp(buf, "SECURERECT ", 11)) {
		/* The consent prompt's windows (at most 8), in its own screen's
		 * coordinates: the dimmed picture of the desktop goes round them
		 * (secure_backdrop.c). The prompt's account only, and only while the
		 * prompt is up. */
		struct wlr_box holes[8];
		int n = 0, used = 0, x, y, w, h;
		const char *p = buf + 11;
		bool bad = false;
		struct cg_view *view, *prompt = NULL;
		while (*p && n < 8) {
			if (sscanf(p, "%d %d %d %d%n", &x, &y, &w, &h, &used) != 4 || w <= 0 || h <= 0) {
				bad = true;
				break;
			}
			holes[n++] = (struct wlr_box){x, y, w, h};
			p += used;
			while (*p == ' ') {
				p++;
			}
		}
		if (!(uid_may_unlock(lock, uid) && !elevated)) {
			AUDIT("refused SECURERECT from uid %d", (int) uid);
			reply = "ERR not permitted\n";
		} else if (!lock->locked || !lock->secure) {
			reply = "ERR not secure\n";
		} else if (bad || !n || *p) {
			reply = "ERR bad rectangle\n";
		} else {
			/* the prompt's screen: the privileged view it is on; its pixels in
			 * layout units (a scaled output: the X server's buffer is larger) */
			double f = 1.0;
			wl_list_for_each (view, &lock->server->views, link) {
				if (lock_view_is_privileged(lock, view) && view->wlr_surface) {
					prompt = view;
					break;
				}
			}
			if (prompt && prompt->wlr_surface->current.buffer_width > 0 && prompt->wlr_surface->current.width > 0) {
				f = (double) prompt->wlr_surface->current.width / prompt->wlr_surface->current.buffer_width;
			}
			for (int i = 0; i < n; i++) {
				holes[i] = (struct wlr_box){(int) (holes[i].x * f) + (prompt ? prompt->lx : 0),
							    (int) (holes[i].y * f) + (prompt ? prompt->ly : 0),
							    (int) (holes[i].width * f + 0.999), (int) (holes[i].height * f + 0.999)};
			}
			reply = secure_backdrop_show(lock->server, holes, n) ? "OK\n" : "ERR no picture\n";
		}
	} else if (!strncmp(buf, "SAS ", 4)) {
		if (!(uid_may_unlock(lock, uid) && !elevated)) {
			AUDIT("refused SAS from uid %d", (int) uid);
			reply = "ERR not permitted\n";
		} else if (lock_sas_action(lock, buf + 4)) {
			reply = "OK unlocked\n";
		} else {
			reply = "ERR not on the security screen\n";
		}
	} else if (!strcmp(buf, "RELEASE")) {
		if (!(uid_may_unlock(lock, uid) && !elevated)) {
			AUDIT("refused RELEASE from uid %d", (int) uid);
			reply = "ERR not permitted\n";
		} else {
			lock_secure_release(lock);
			reply = lock->locked ? "OK locked\n" : "OK unlocked\n";
		}
	} else if (!strcmp(buf, "SHADOW view") || !strcmp(buf, "SHADOW control")) {
		if (!(uid_may_unlock(lock, uid) && !elevated)) {
			AUDIT("refused SHADOW from uid %d", (int) uid);
			reply = "ERR not permitted\n";
		} else if (passed_fd < 0) {
			reply = "ERR need a descriptor\n";
		} else {
			bool ok = shadow_attach(lock, passed_fd, !strcmp(buf + 7, "control"), remote_reply,
						sizeof(remote_reply));
			passed_fd = -1; /* the compositor's now, or closed */
			reply = ok ? remote_reply : "ERR busy\n";
		}
	} else if (!strcmp(buf, "REMOTE")) {
		if (!(uid_may_unlock(lock, uid) && !elevated)) {
			AUDIT("refused REMOTE from uid %d", (int) uid);
			reply = "ERR not permitted\n";
		} else if (lock->server->shadow_client) {
			reply = "ERR busy\n"; /* being viewed: not taken over as well */
		} else if (passed_fd >= 0 && !adopt_remote_client(lock, passed_fd)) {
			passed_fd = -1;
			reply = "ERR busy\n";
		} else if (remote_attach(lock->server, remote_reply, sizeof(remote_reply))) {
			passed_fd = -1; /* the compositor's now */
			reply = remote_reply;
		} else {
			reply = "ERR cannot\n";
		}
	} else if (!strcmp(buf, "LOCAL")) {
		if (!(uid_may_unlock(lock, uid) && !elevated)) {
			AUDIT("refused LOCAL from uid %d", (int) uid);
			reply = "ERR not permitted\n";
		} else {
			remote_detach(lock->server, "remote desktop disconnected");
			reply = lock->locked ? "OK locked\n" : "OK unlocked\n";
		}
	} else if (!strcmp(buf, "ELEVATED")) {
		/* An elevated program's own X server (ADR 0012, elevated.c): only
		 * the SYSTEM account (the broker) or root may hand one over. */
		if (!uid_may_unlock(lock, uid)) {
			AUDIT("refused ELEVATED from uid %d", (int) uid);
			reply = "ERR not permitted\n";
		} else if (n_fds != 3) {
			reply = "ERR need three descriptors\n";
		} else {
			bool ok = elevated_adopt(lock->server, uid, fds[0], fds[1], fds[2]);
			n_fds = 0; /* the compositor's now, or closed */
			reply = ok ? "OK elevated\n" : "ERR cannot\n";
		}
	} else if (!strncmp(buf, "ACTIVATE ", 9)) {
		/* The taskbar or the switcher brings an elevated window forward.
		 * Anyone in the session may while the program's Wine is an older one,
		 * which has no other way; else only the SYSTEM account. */
		int id = -1;
		unsigned long window = 0;
		if (!uid_may_lock(lock, uid)) {
			AUDIT("refused ACTIVATE from uid %d", (int) uid);
			reply = "ERR not permitted\n";
		} else if (sscanf(buf + 9, "%d %lu", &id, &window) == 2 && elevated_refuses(lock->server, id) && !uid_may_unlock(lock, uid)) {
			/* the person's programs do not bring an administrator window
			 * forward, nor take the keyboard from one: Wine decides, by
			 * Windows' foreground rules (GitHub #36) */
			AUDIT("refused ACTIVATE from uid %d: an administrator window", (int) uid);
			reply = "ERR refused\n";
		} else if (sscanf(buf + 9, "%d %lu", &id, &window) == 2 && elevated_activate(lock->server, id, window)) {
			reply = "OK\n";
		} else {
			reply = "ERR no such window\n";
		}
	} else if (!strcmp(buf, "XWINDOWS")) {
		/* the session's own X11 programs' windows, for the taskbar */
		static char list[8192];
		if (!uid_may_lock(lock, uid)) {
			reply = "ERR not permitted\n";
		} else {
			session_x11_list(lock->server, list, sizeof(list));
			reply = list;
		}
	} else if (!strncmp(buf, "XKILL ", 6)) {
		/* End task on a program that did not close: the asking user's own
		 * program's process, killed */
		unsigned long window = 0;
		if (!uid_may_lock(lock, uid)) {
			AUDIT("refused XKILL from uid %d", (int) uid);
			reply = "ERR not permitted\n";
		} else if (sscanf(buf + 6, "%lu", &window) == 1 && session_x11_kill(lock->server, window, uid)) {
			reply = "OK\n";
		} else {
			reply = "ERR no such window\n";
		}
	} else if (!strncmp(buf, "XACTIVATE ", 10) || !strncmp(buf, "XMINIMIZE ", 10) || !strncmp(buf, "XCLOSE ", 7)) {
		unsigned long window = 0;
		bool ok = false;
		if (!uid_may_lock(lock, uid)) {
			AUDIT("refused %.9s from uid %d", buf, (int) uid);
			reply = "ERR not permitted\n";
		} else if (buf[1] == 'A' && elevated_keeps_keyboard(seat_get_focus(lock->server->seat)) &&
			   !uid_may_unlock(lock, uid)) {
			AUDIT("refused XACTIVATE from uid %d: an administrator window has the keyboard", (int) uid);
			reply = "ERR refused\n";
		} else {
			if (buf[1] == 'A' && sscanf(buf + 10, "%lu", &window) == 1) {
				ok = session_x11_activate(lock->server, window);
			} else if (buf[1] == 'M' && sscanf(buf + 10, "%lu", &window) == 1) {
				ok = session_x11_minimize(lock->server, window);
			} else if (buf[1] == 'C' && sscanf(buf + 7, "%lu", &window) == 1) {
				ok = session_x11_close(lock->server, window);
			}
			reply = ok ? "OK\n" : "ERR no such window\n";
		}
	} else if (!strcmp(buf, "XDESKTOP")) {
		/* the taskbar: a Wine window came forward -- the shell's desktop in
		 * front of the session's Linux programs' windows */
		if (!uid_may_lock(lock, uid)) {
			AUDIT("refused XDESKTOP from uid %d", (int) uid);
			reply = "ERR not permitted\n";
		} else if (elevated_keeps_keyboard(seat_get_focus(lock->server->seat)) && !uid_may_unlock(lock, uid)) {
			/* the person's programs do not bring an administrator window
			 * forward, nor take the keyboard from one: Wine decides, by
			 * Windows' foreground rules (GitHub #36) */
			AUDIT("refused XDESKTOP from uid %d: an administrator window has the keyboard", (int) uid);
			reply = "ERR refused\n";
		} else {
			reply = session_x11_desktop_front(lock->server) ? "OK\n" : "ERR no desktop\n";
		}
	} else if (!strncmp(buf, "MINIMIZE ", 9)) {
		/* the taskbar minimizes an elevated window: focus, not input */
		int id = -1;
		unsigned long window = 0;
		if (!uid_may_lock(lock, uid)) {
			AUDIT("refused MINIMIZE from uid %d", (int) uid);
			reply = "ERR not permitted\n";
		} else if (sscanf(buf + 9, "%d %lu", &id, &window) == 2 && elevated_refuses(lock->server, id) && !uid_may_unlock(lock, uid)) {
			/* the person's programs do not bring an administrator window
			 * forward, nor take the keyboard from one: Wine decides, by
			 * Windows' foreground rules (GitHub #36) */
			AUDIT("refused MINIMIZE from uid %d: an administrator window", (int) uid);
			reply = "ERR refused\n";
		} else if (sscanf(buf + 9, "%d %lu", &id, &window) == 2 && elevated_minimize(lock->server, id, window)) {
			reply = "OK\n";
		} else {
			reply = "ERR no such window\n";
		}
	} else if (!strcmp(buf, "STACK")) {
		/* the windows' one order, bottom to top (stack.c), for the gates */
		static char order[16384];
		if (!uid_may_lock(lock, uid)) {
			reply = "ERR not permitted\n";
		} else {
			stack_list(lock->server, order, sizeof(order));
			reply = order;
		}
	} else if (!strcmp(buf, "WINDOWS")) {
		static char list[8192];
		if (!uid_may_lock(lock, uid)) {
			reply = "ERR not permitted\n";
		} else {
			elevated_list(lock->server, list, sizeof(list));
			reply = list;
		}
	} else if (!strcmp(buf, "KEYBOARD") || !strncmp(buf, "KEYMAP ", 7) || !strncmp(buf, "LAYOUT ", 7)) {
		/* The session's keyboard layouts: Settings changes them (KEYMAP
		 * layouts variants|- options|-), a program's ActivateKeyboardLayout
		 * switches to one (LAYOUT index, wine-sg), and KEYBOARD says what
		 * they are. Anyone in the session, as any Windows program may load
		 * and activate layouts; never during a lock or a secure prompt,
		 * whose screens are typed into with the layout they came up in. */
		char layout[128], variant[128], options[256];
		unsigned index;
		int got;
		if (!uid_may_lock(lock, uid)) {
			AUDIT("refused %.8s from uid %d", buf, (int) uid);
			reply = "ERR not permitted\n";
		} else if (!strcmp(buf, "KEYBOARD")) {
			seat_keyboard_status(lock->server->seat, kbd_reply + 3, sizeof(kbd_reply) - 4);
			memcpy(kbd_reply, "OK ", 3);
			strcat(kbd_reply, "\n");
			reply = kbd_reply;
		} else if (lock->locked || lock->secure || lock->sas) {
			reply = "ERR locked\n";
		} else if (buf[0] == 'L') {
			char extra;
			if (sscanf(buf + 7, "%u %c", &index, &extra) == 1 && seat_lock_layout(lock->server->seat, index)) {
				reply = "OK\n";
			} else {
				reply = "ERR no such layout\n";
			}
		} else if ((got = sscanf(buf + 7, "%127s %127s %255s", layout, variant, options)) < 1 ||
			   !keymap_names_ok(layout, true) || (got > 1 && !keymap_names_ok(variant, false)) ||
			   (got > 2 && !keymap_names_ok(options, false))) {
			reply = "ERR bad keymap\n";
		} else if (!seat_set_keymap(lock->server->seat, layout, got > 1 && strcmp(variant, "-") ? variant : NULL,
					    got > 2 && strcmp(options, "-") ? options : NULL)) {
			reply = "ERR no such layout\n";
		} else {
			reply = "OK\n";
		}
	} else if (!strcmp(buf, "STATUS")) {
		reply = lock->secure ? "OK secure\n" : lock->locked ? "OK locked\n" : "OK unlocked\n";
	} else if (!strcmp(buf, "SHADOWSTATUS")) {
		/* is someone viewing: for the gate and for a status display */
		reply = !lock->server->shadow_client ? "OK none\n"
			: lock->server->shadow_control ? "OK control\n"
						       : "OK view\n";
	} else {
		reply = "ERR unknown command\n";
	}
	if (passed_fd >= 0 && lock->server->remote_client && !lock->server->remote) {
		/* adopted, but the session could not be moved: let it go */
		wl_client_destroy(lock->server->remote_client);
	} else if (passed_fd >= 0 && !lock->server->remote_client) {
		close(passed_fd);
	}
	for (int i = 0; i < n_fds; i++) {
		close(fds[i]);
	}
	if (send(client_fd, reply, strlen(reply), MSG_NOSIGNAL) < 0) {
		/* nothing useful to do */
	}
	close(client_fd);
	return 0;
}

bool
lock_client_is_privileged(struct cg_lock *lock, const struct wl_client *client)
{
	struct cg_privileged_client *pc;
	wl_list_for_each (pc, &lock->privileged, link) {
		if (pc->client == client) {
			return true;
		}
	}
	return false;
}

bool
lock_client_may_capture(struct cg_lock *lock, const struct wl_client *client)
{
	struct cg_privileged_client *pc;
	wl_list_for_each (pc, &lock->privileged, link) {
		if (pc->client == client) {
#ifdef SG_MUTANT_SUPPORT_ALL_PRIVILEGED
			return true;
#endif
			return pc->may_capture;
		}
	}
	return false;
}

bool
lock_view_is_privileged(struct cg_lock *lock, struct cg_view *view)
{
	if (!view || !view->wlr_surface || !view->wlr_surface->resource) {
		return false;
	}
	return lock_client_is_privileged(lock, wl_resource_get_client(view->wlr_surface->resource));
}

bool
lock_view_allowed(struct cg_lock *lock, struct cg_view *view)
{
	return !lock->locked || lock_view_is_privileged(lock, view);
}

static void
view_set_visible(struct cg_view *view, bool visible)
{
	if (view->scene_tree) {
		wlr_scene_node_set_enabled(&view->scene_tree->node, visible);
	}
}

void
lock_view_mapped(struct cg_lock *lock, struct cg_view *view)
{
	/* under a secure prompt's dimming, a window may show; under a lock, not */
	view_set_visible(view, (lock_view_allowed(lock, view) || lock->secure) && !view->minimized);
}

/* A secure prompt dims the desktop rather than blanking it: its windows stay
 * to be seen, darkened and out of reach of the pointer and keyboard (input
 * goes to privileged views only, as for a lock), until the prompt, which
 * takes a few seconds to start, covers them -- the screen used to go black
 * for all of that time (QA: "the window goes black for 10 sec or so"). A
 * lock, and the security screen, still hide everything. */
static void
set_dimmed(struct cg_server *server, bool on)
{
	struct wlr_box box = {0};

	if (!server->dim_rect) {
		return;
	}
	if (on) {
		wlr_output_layout_get_box(server->output_layout, NULL, &box);
		wlr_scene_node_set_position(&server->dim_rect->node, box.x, box.y);
		wlr_scene_rect_set_size(server->dim_rect, box.width > 0 ? box.width : 1, box.height > 0 ? box.height : 1);
	}
	wlr_scene_node_set_enabled(&server->dim_rect->node, on);
}

static void
hide_unprivileged(struct cg_lock *lock)
{
	struct cg_view *view;

	wl_list_for_each (view, &lock->server->views, link) {
		if (!lock_view_is_privileged(lock, view)) {
			view_set_visible(view, false);
		}
	}
	set_dimmed(lock->server, false);
}

static void
isolate(struct cg_lock *lock, const char *event)
{
	struct cg_server *server = lock->server;
	struct wlr_seat *wlr_seat = server->seat->seat;
	struct cg_view *view, *lock_view = NULL;

	lock->before = seat_get_focus(server->seat);
	lock->locked = true;
	notify_watchers(lock, event);

	wl_list_for_each (view, &server->views, link) {
		bool privileged = lock_view_is_privileged(lock, view);
		if (!lock->secure) {
			view_set_visible(view, privileged);
		}
		if (privileged && !lock_view) {
			lock_view = view;
		}
	}
	set_dimmed(server, lock->secure);

	/* Take focus away from everything first. Clearing keyboard focus sends
	 * the client a leave event, so it releases any keys it thinks are held
	 * and receives nothing further. */
	wlr_seat_keyboard_notify_clear_focus(wlr_seat);
	wlr_seat_pointer_notify_clear_focus(wlr_seat);
	if (lock_view) {
		seat_set_focus(server->seat, lock_view);
	}
	/* nothing secure is ever magnified */
	magnifier_state_changed(server);
	capture_border_update_visibility(server);
}

void
lock_engage(struct cg_lock *lock)
{
	if (lock->locked && lock->sas) {
		/* Lock, chosen on the security screen (or Win+L over it). */
		lock->sas = false;
		AUDIT("locked (from the security screen)");
		notify_watchers(lock, "locked\n");
		return;
	}
	if (lock->locked && lock->secure) {
		/* Locked during a secure prompt: it becomes a real lock. The
		 * prompt's own view stays visible (it is privileged); the lock
		 * service now puts its screen up alongside. */
		lock->secure = false;
		AUDIT("locked (during a secure prompt)");
		secure_backdrop_clear(lock->server);
		hide_unprivileged(lock);
		notify_watchers(lock, "locked\n");
		return;
	}
	if (lock->locked) {
		return;
	}
	AUDIT("locked");
	isolate(lock, "locked\n");
}

bool
lock_secure_engage(struct cg_lock *lock)
{
	if (lock->locked) {
		return false; /* no consent prompt over a locked machine */
	}
	lock->secure = true;
	AUDIT("secure prompt engaged");
	isolate(lock, "secure\n");
	/* the desktop's picture (GitHub #37), taken before anything of the prompt is up and shown
	 * whole at once; the prompt's windows are cut out when it says where they are */
	secure_backdrop_engage(lock->server);
	return true;
}

static void
unisolate(struct cg_lock *lock, const char *event)
{
	struct cg_server *server = lock->server;
	struct cg_view *view;

	lock->locked = false;
	lock->secure = false;
	lock->sas = false;
	secure_backdrop_clear(lock->server);
	set_dimmed(lock->server, false);
	notify_watchers(lock, event);

	wlr_seat_keyboard_notify_clear_focus(server->seat->seat);
	wl_list_for_each (view, &server->views, link) {
		view_set_visible(view, !view->minimized);
	}
	/* The keyboard goes back to the window that had it; to the session when
	 * that is gone. It went to the most recent view, and an elevated one,
	 * open, was always that: after a lock or a consent prompt what the person
	 * went on typing went into an administrator's window. */
	view = lock->before;
	lock->before = NULL;
#ifdef SG_MUTANT_UNLOCK_TAKES_FOCUS
	view = NULL;
	wl_list_for_each (view, &server->views, link) {
		if (!lock_view_is_privileged(lock, view) && !view->minimized) {
			break;
		}
	}
#endif
	if (view && !view->minimized && !lock_view_is_privileged(lock, view)) {
		/* the windows' order stays: it may not be the one in front */
		lock->restoring = true;
		seat_set_focus(server->seat, view);
		lock->restoring = false;
	} else {
		elevated_focus_session(server);
#if CAGE_HAS_XWAYLAND
		stack_session_forward(server);
#endif
	}
	magnifier_state_changed(server);
	capture_border_update_visibility(server);
}

void
lock_release(struct cg_lock *lock)
{
	if (!lock->locked) {
		return;
	}
	AUDIT("unlocked");
	unisolate(lock, "unlocked\n");
}

/* Ctrl+Alt+Del: the security screen. With no lock service watching there is
 * no one to draw it, so it locks, as it always did. */
bool
lock_sas_engage(struct cg_lock *lock)
{
	if (lock->locked) {
		return false;
	}
	if (wl_list_empty(&lock->watchers)) {
		lock_engage(lock);
		return true;
	}
	lock->sas = true;
	AUDIT("security screen");
	isolate(lock, "sas\n");
	return true;
}

/* Runs a security-screen choice in the session: this process is the session
 * user's, with its display and environment. Double fork: the helper is not
 * this compositor's child, whose exit status belongs to the session. */
static void
run_sas_helper(const char *action)
{
	const char *helper = getenv("SG_SAS_ACTION");
	pid_t pid;

	if (!helper || helper[0] != '/') {
		helper = "/usr/lib/stained-glass/sg-sas-action";
	}
	if ((pid = fork()) < 0) {
		return;
	}
	if (pid == 0) {
		if (fork() == 0) {
			setsid();
			closefrom(3); /* none of the compositor's descriptors */
			execl(helper, helper, action, (char *) NULL);
			_exit(127);
		}
		_exit(0);
	}
	waitpid(pid, NULL, 0);
}

/* SAS <action>, from the lock service: cancel, taskmgr or signout end the
 * security screen (the last two then run in the session). Lock goes through
 * LOCK. */
bool
lock_sas_action(struct cg_lock *lock, const char *action)
{
	if (!lock->locked || !lock->sas) {
		return false;
	}
	if (strcmp(action, "cancel") && strcmp(action, "taskmgr") && strcmp(action, "signout")) {
		return false;
	}
	AUDIT("security screen: %s", action);
	unisolate(lock, "unlocked\n");
	if (strcmp(action, "cancel")) {
		run_sas_helper(action);
	}
	return true;
}

void
lock_secure_release(struct cg_lock *lock)
{
	if (!lock->locked || !lock->secure) {
		return; /* not ours to end: unlocked already, or turned into a lock */
	}
	AUDIT("secure prompt released");
	unisolate(lock, "released\n");
}

void
lock_restrict_global(struct cg_lock *lock, const struct wl_global *global)
{
	if (global && lock->n_restricted < (int) (sizeof(lock->restricted) / sizeof(lock->restricted[0]))) {
		lock->restricted[lock->n_restricted++] = global;
	}
}

void
lock_restrict_input_global(struct cg_lock *lock, const struct wl_global *global)
{
	lock_restrict_global(lock, global);
	for (int i = 0; i < 2; i++) {
		if (!lock->input_globals[i]) {
			lock->input_globals[i] = global;
			break;
		}
	}
}

/* Decides which globals a client can even see. cage offered screen capture
 * (screencopy, export-dmabuf) and input injection (virtual keyboard and
 * pointer) to every client, so any program in the session could photograph
 * the lock screen or type into it. Those, plus output and gamma control, are
 * now invisible to everyone but privileged clients. */
static bool
global_filter(const struct wl_client *client, const struct wl_global *global, void *data)
{
	struct cg_lock *lock = data;
	int elevated = elevated_filter_global(lock->server, client, global);
	if (elevated >= 0) {
		return elevated;
	}
#ifndef SG_MUTANT_SHADOW_VIEW_INPUT
	/* a view-only console shadow sees the screen and nothing to type with */
	if (client == lock->server->shadow_client && !lock->server->shadow_control && global &&
	    (global == lock->input_globals[0] || global == lock->input_globals[1])) {
		return false;
	}
#endif
	for (int i = 0; i < lock->n_restricted; i++) {
		if (lock->restricted[i] == global) {
			return lock_client_may_capture(lock, client);
		}
	}
	/* everyone else's capture -- the lock and consent screens black --
	 * privileged clients without the real one included */
	if (global == lock->public_capture) {
		return !lock_client_may_capture(lock, client);
	}
	return true;
}

static bool
parse_uid(const char *s, uid_t *out)
{
	char *end;
	long v;

	errno = 0;
	v = strtol(s, &end, 10);
	if (errno || *end || v < 0) {
		return false;
	}
	*out = (uid_t) v;
	return true;
}

bool
lock_init(struct cg_lock *lock, struct cg_server *server, const char *lock_socket, const char *control_socket,
	  const char *lock_uid, const char *support_cgroups, const char *elevated_cgroups)
{
	struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);

	memset(lock, 0, sizeof(*lock));
	lock->server = server;
	lock->lock_fd = lock->control_fd = -1;
	wl_list_init(&lock->privileged);
	wl_list_init(&lock->watchers);
	wl_list_init(&lock->session_watchers);
	wl_display_set_global_filter(server->wl_display, global_filter, lock);
	lock->support_cgroups = support_cgroups && *support_cgroups ? support_cgroups : NULL;
	lock->elevated_cgroups = elevated_cgroups && *elevated_cgroups ? elevated_cgroups : NULL;

	if (lock_uid) {
		if (!parse_uid(lock_uid, &lock->lock_uid)) {
			wlr_log(WLR_ERROR, "bad lock uid: %s", lock_uid);
			return false;
		}
		lock->have_lock_uid = true;
	}
	if (lock_socket) {
		if ((lock->lock_fd = listen_on(lock_socket)) < 0) {
			return false;
		}
		lock->lock_source =
			wl_event_loop_add_fd(loop, lock->lock_fd, WL_EVENT_READABLE, handle_lock_connection, lock);
	}
	if (control_socket) {
		if ((lock->control_fd = listen_on(control_socket)) < 0) {
			return false;
		}
		lock->control_source =
			wl_event_loop_add_fd(loop, lock->control_fd, WL_EVENT_READABLE, handle_control_connection, lock);
	}
	return true;
}

void
lock_fini(struct cg_lock *lock)
{
	if (lock->support_notice_timer) {
		wl_event_source_remove(lock->support_notice_timer);
		lock->support_notice_timer = NULL;
	}
	if (lock->lock_source) {
		wl_event_source_remove(lock->lock_source);
	}
	if (lock->control_source) {
		wl_event_source_remove(lock->control_source);
	}
	if (lock->lock_fd >= 0) {
		close(lock->lock_fd);
	}
	if (lock->control_fd >= 0) {
		close(lock->control_fd);
	}
}
