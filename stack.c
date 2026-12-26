/*
 * sg-compositor: elevated programs' windows among the session's, as Windows
 * stacks them (GitHub #36).
 *
 * All the session's Wine windows are children of one X window, Wine's
 * desktop: one surface, one picture (sg-deskcomp's). An elevated program's
 * windows come from an X server of its own. For one of them to be over one
 * Wine window and under another, this file keeps the one order the two X
 * servers cannot know, and draws it:
 *
 *   - The list, from the bottom: the desktop's children in the session X
 *     server's own order, which is never changed here -- followed with
 *     SubstructureNotify on a connection of our own, all of it without
 *     waiting for an answer: a program that holds the X server (XGrabServer)
 *     must not hold up a consent prompt -- with the elevated windows between
 *     them. A child X moves goes directly under the child that is above it
 *     there; an elevated window raised goes above all but the always-on-top
 *     ones (_SG_TOPMOST, set by Wine; the taskbar also without it).
 *   - The picture: elevated windows are drawn over the desktop, and over each
 *     the pieces of the desktop's own picture where a window above it is.
 *     The pieces are part of the elevated window's own scene tree: what
 *     hides it -- a lock, minimizing, its program ending -- hides them.
 *     Changes on the session's side are shown with the desktop's next
 *     picture, so a window never shows what was there before it.
 *   - Input is the picture's: a press on a piece is a press on the desktop,
 *     and the session's X server gives it to the window there.
 *
 * Linux programs' windows are views of their own, above the desktop or behind
 * it (XDESKTOP), and take their turns with the elevated windows in the scene.
 *
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE /* pipe2 */
#include "stack.h"

#include <fcntl.h>
#include <pixman.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>

#include "elevated.h"
#include "lock.h"
#include "output.h"
#include "seat.h"
#include "server.h"
#include "view.h"

#if CAGE_HAS_XWAYLAND
#include <wlr/xwayland.h>
#include <xcb/shape.h>
#include <xcb/xcb.h>
#include <xcb/xcbext.h> /* xcb_poll_for_reply */

#include "xwayland.h"

/* a window drawn from more pieces than this is taken as its bounding box */
#define MAX_PIECES 128
/* the session's changes wait this long for the desktop's next picture */
#define PICTURE_WAIT_MS 60
/* a connection to the session's X server that was closed is made again */
#define RETRY_FIRST_MS 1000
#define RETRY_MAX_MS 30000

enum atom { TOPMOST, OPACITY, FOREGROUND, NATOMS };
static const char *const atom_names[NATOMS] = {"_SG_TOPMOST", "_NET_WM_WINDOW_OPACITY", "_SG_FOREGROUND"};

/* what is asked of X about a window; each answer is taken when it comes */
enum query { Q_ATTR, Q_GEOM, Q_BOUNDS, Q_SHAPED, Q_INPUT, Q_TOPMOST, Q_OPACITY, Q_OWNER, Q_CLASS, NQUERIES };

struct item {
	struct wl_list link; /* stack.items, bottom to top */
	struct cg_view *view; /* an elevated window; else a child of the desktop: */
	xcb_window_t id, owner;
	int x, y, w, h;
	bool mapped, input_only, topmost, explorer, transparent, shaped, no_input;
	pixman_region32_t shape;
	unsigned query[NQUERIES]; /* sequence numbers; 0: nothing asked */
};

struct piece {
	struct wl_list link; /* cg_view's stack_pieces */
	struct wlr_scene_buffer *buffer;
	struct wl_listener frame_done;
	int x, y, w, h; /* in the desktop */
};

/* an elevated view's pieces */
struct cover {
	struct wl_list link; /* stack.covers */
	struct cg_view *view;
	struct wl_list pieces;
	pixman_region32_t region; /* in the desktop */
};

static struct {
	struct cg_server *server;
	xcb_connection_t *c;
	struct wl_event_source *source, *timer, *dialing, *retry;
	unsigned retry_ms;
	int dial_fd;
	uint64_t since;
	xcb_atom_t atoms[NATOMS];
	unsigned atom_query[NATOMS], tree_query, foreground_query;
	uint8_t shape_event; /* 0: no shape extension */
	struct cg_view *desktop;
	xcb_window_t root;
	struct wl_listener commit;
	struct wl_list items, covers;
	bool dirty, waiting, foreground_known;
} stack;

/* ---- the list ------------------------------------------------------------ */
static struct item *
find(xcb_window_t id)
{
	struct item *it;
	wl_list_for_each (it, &stack.items, link) {
		if (!it->view && it->id == id) {
			return it;
		}
	}
	return NULL;
}

static struct item *
find_view(struct cg_view *view)
{
	struct item *it;
	wl_list_for_each (it, &stack.items, link) {
		if (it->view == view) {
			return it;
		}
	}
	return NULL;
}

static struct item *
below(struct item *it)
{
	return it->link.prev == &stack.items ? NULL : wl_container_of(it->link.prev, it, link);
}

static struct item *
above(struct item *it)
{
	return it->link.next == &stack.items ? NULL : wl_container_of(it->link.next, it, link);
}

static bool
desktop_size(int *w, int *h)
{
	if (!stack.desktop || !stack.desktop->wlr_surface) {
		return false;
	}
	*w = stack.desktop->wlr_surface->current.width;
	*h = stack.desktop->wlr_surface->current.height;
	return *w > 0 && *h > 0;
}

/* a session window the person can see and click: not a helper window of a
 * pixel, one kept off the screen (a minimized one), one wholly transparent
 * (cloaked), or one that lets every click through (sg-deskcomp's canvas) */
static bool
shows(struct item *it)
{
	int w, h;
	return !it->view && it->mapped && !it->input_only && !it->transparent && !it->no_input && it->w > 1 && it->h > 1 &&
	       desktop_size(&w, &h) && it->x < w && it->y < h && it->x + it->w > 0 && it->y + it->h > 0;
}

static bool
on_top(struct item *it)
{
#ifdef SG_MUTANT_STACK_TOPMOST
	return false;
#endif
	/* the taskbar, for a Wine that does not mark it: the shell's long window
	 * along an edge */
	return !it->view && (it->topmost || (it->explorer && it->h > 8 && it->h <= 120 && it->w >= 8 * it->h));
}

static void
insert_below(struct item *it, struct item *above_it)
{
	wl_list_insert(above_it ? above_it->link.prev : stack.items.prev, &it->link);
}

/* where a window brought to the top goes: directly under this one */
static struct item *
top_place(void)
{
	struct item *it, *place = NULL;
	wl_list_for_each_reverse (it, &stack.items, link) {
		if (it->view || (!on_top(it) && shows(it))) {
			break;
		}
		place = it;
	}
	return place;
}

static void
free_item(struct item *it)
{
	for (int q = 0; q < NQUERIES; q++) {
		if (it->query[q] && stack.c) {
			xcb_discard_reply(stack.c, it->query[q]);
		}
	}
	wl_list_remove(&it->link);
	pixman_region32_fini(&it->shape);
	free(it);
}

/* An elevated window has the keyboard, and its Wine says what may come in
 * front of it: a session window that comes up meanwhile, without that Wine
 * having it take the keyboard, goes right under it, as Windows puts one that
 * may not come to the front (its taskbar button flashes). Always-on-top
 * windows and menus are not held; nor is one that belongs over a session
 * window that is over the elevated one already. */
static void
keep_under_front(struct item *it)
{
	struct cg_view *focus = seat_get_focus(stack.server->seat);
	struct item *e, *a;

#ifdef SG_MUTANT_STACK_BACKGROUND_COVERS
	return;
#endif
	if (!focus || !focus->elevated || !focus->elevated->wine_decides || on_top(it) || !(e = find_view(focus))) {
		return;
	}
	for (a = above(e); a && a != it; a = above(a)) {
		if (shows(a) && !on_top(a)) {
			return;
		}
	}
	if (a == it) {
		wl_list_remove(&it->link);
		insert_below(it, e);
	}
}

/* X put this child directly above that sibling (none: at the bottom) */
static void
follow(struct item *it, xcb_window_t sibling)
{
	struct item *p, *s = NULL;

	for (p = below(it); p && p->view; p = below(p)) {
	}
	if ((p ? p->id : XCB_WINDOW_NONE) == sibling) {
		return; /* moved or resized only */
	}
	if (sibling && !(s = find(sibling))) {
		return;
	}
	wl_list_remove(&it->link);
	if (s) {
		p = above(s);
	} else {
		p = wl_list_empty(&stack.items) ? NULL : wl_container_of(stack.items.next, p, link);
	}
	while (p && p->view) {
		p = above(p);
	}
	insert_below(it, p);
	keep_under_front(it);
}

/* a child not seen before comes into view (mapped; restored from off the
 * screen, where Wine keeps a minimized window): as if raised to where it is */
static void
appeared(struct item *it)
{
	struct item *p = above(it);
#ifdef SG_MUTANT_STACK_RESTORE_STAYS
	return;
#endif
	while (p && p->view) {
		p = above(p);
	}
	wl_list_remove(&it->link);
	insert_below(it, p);
	keep_under_front(it);
}

static struct item *
owner_of(struct item *it)
{
	struct item *o;
	for (int n = 0; it->owner && n < 32 && (o = find(it->owner)); n++) {
		it = o;
	}
	return it;
}

/* A session window comes forward that X need not move, being in front of the
 * other session windows already: the elevated ones go under it and its owner.
 * With another window of the session over it, X's own move will say so. */
static void
session_window_forward(struct item *it)
{
	struct item *a, *p, *top = owner_of(it), *next;

	for (a = above(it); a; a = above(a)) {
		if (!a->view && shows(a) && !on_top(a) && owner_of(a) != top) {
			return;
		}
	}
	for (p = below(it), a = it; p; p = below(p)) {
		if (p->view || !shows(p)) {
			continue;
		}
		if (owner_of(p) != top) {
			break;
		}
		a = p;
	}
	for (p = above(a); p; p = next) {
		next = above(p);
		if (p->view) {
			wl_list_remove(&p->link);
			insert_below(p, a);
		}
	}
}

/* ---- the picture --------------------------------------------------------- */
static void
piece_frame_done(struct wl_listener *listener, void *data)
{
	/* the desktop may be drawn by its pieces alone: its program is told
	 * to go on drawing all the same */
	struct timespec *when = data;
	(void) listener;
	if (stack.desktop && stack.desktop->wlr_surface) {
		wlr_surface_send_frame_done(stack.desktop->wlr_surface, when);
	}
}

static void
drop_pieces(struct cover *cover)
{
	struct piece *p, *tmp;
	wl_list_for_each_safe (p, tmp, &cover->pieces, link) {
		wl_list_remove(&p->link);
		wl_list_remove(&p->frame_done.link);
		wlr_scene_node_destroy(&p->buffer->node);
		free(p);
	}
}

static struct cover *
cover_of(struct cg_view *view)
{
	struct cover *cover;
	wl_list_for_each (cover, &stack.covers, link) {
		if (cover->view == view) {
			return cover;
		}
	}
	return NULL;
}

/* the piece's part of the desktop's buffer */
static void
piece_source(struct piece *p)
{
	struct wlr_surface *s = stack.desktop->wlr_surface;
	struct wlr_fbox b;

	wlr_surface_get_buffer_source_box(s, &b);
	double fx = b.width / s->current.width, fy = b.height / s->current.height;
	wlr_scene_buffer_set_source_box(p->buffer,
					&(struct wlr_fbox){b.x + p->x * fx, b.y + p->y * fy, p->w * fx, p->h * fy});
}

static void
make_pieces(struct cover *cover)
{
	struct cg_view *view = cover->view;
	struct wlr_surface *s = stack.desktop->wlr_surface;
	int n = 0;
	const pixman_box32_t *r = pixman_region32_rectangles(&cover->region, &n);

	drop_pieces(cover);
	for (int i = 0; i < n; i++) {
		struct piece *p = calloc(1, sizeof(*p));
		if (!p) {
			return;
		}
		p->x = r[i].x1;
		p->y = r[i].y1;
		p->w = r[i].x2 - r[i].x1;
		p->h = r[i].y2 - r[i].y1;
#ifndef SG_MUTANT_STACK_PIECES_LOOSE
		struct wlr_scene_tree *in = view->scene_tree;
#else
		struct wlr_scene_tree *in = stack.server->normal_tree;
#endif
		if (!(p->buffer = wlr_scene_buffer_create(in, &s->buffer->base))) {
			free(p);
			return;
		}
		piece_source(p);
		wlr_scene_buffer_set_dest_size(p->buffer, p->w, p->h);
		wlr_scene_node_set_position(&p->buffer->node,
					    stack.desktop->lx + p->x - (in == view->scene_tree ? view->lx : 0),
					    stack.desktop->ly + p->y - (in == view->scene_tree ? view->ly : 0));
		p->frame_done.notify = piece_frame_done;
		wl_signal_add(&p->buffer->events.frame_done, &p->frame_done);
		wl_list_insert(cover->pieces.prev, &p->link);
	}
}

/* the session's windows above this elevated one, where they are over it */
static void
covered_region(struct item *e, pixman_region32_t *out)
{
	struct cg_view *view = e->view;
	struct wlr_xwayland_surface *xs = xwayland_view_from_view(view)->xwayland_surface;
	int x = view->lx - stack.desktop->lx, y = view->ly - stack.desktop->ly, w = 0, h = 0, n;

	pixman_region32_init(out);
#ifdef SG_MUTANT_STACK_NO_PIECES
	return;
#endif
	if (!view->scene_tree || !desktop_size(&w, &h) || !stack.desktop->wlr_surface->buffer) {
		return;
	}
	for (struct item *it = above(e); it; it = above(it)) {
		pixman_region32_t r;
		if (!shows(it)) {
			continue;
		}
		pixman_region32_init_rect(&r, 0, 0, it->w, it->h);
		if (it->shaped) {
			pixman_region32_intersect(&r, &r, &it->shape);
		}
		pixman_region32_translate(&r, it->x, it->y);
		pixman_region32_union(out, out, &r);
		pixman_region32_fini(&r);
	}
	pixman_region32_intersect_rect(out, out, x, y, xs->width, xs->height);
	pixman_region32_intersect_rect(out, out, 0, 0, w, h);
	pixman_region32_rectangles(out, &n);
	if (n > MAX_PIECES) {
		pixman_box32_t b = *pixman_region32_extents(out);
		pixman_region32_fini(out);
		pixman_region32_init_rect(out, b.x1, b.y1, b.x2 - b.x1, b.y2 - b.y1);
	}
}

static void
update_view(struct item *e, bool moved)
{
	struct cover *cover = cover_of(e->view);
	pixman_region32_t r;

	if (!cover) {
		return;
	}
	covered_region(e, &r);
	if (!pixman_region32_equal(&r, &cover->region) || moved) {
		pixman_region32_copy(&cover->region, &r);
		make_pieces(cover);
	}
	pixman_region32_fini(&r);
}

static void
apply(void)
{
	struct item *it;

	stack.dirty = false;
	if (!stack.desktop) {
		return;
	}
	wl_list_for_each (it, &stack.items, link) {
		if (it->view) {
			update_view(it, false);
		}
	}
#ifndef SG_MUTANT_STACK_POINTER_STALE
	/* what is under a pointer that has not moved may be another window now */
	seat_pointer_refresh(stack.server->seat);
#endif
}

static int
picture_late(void *data)
{
	(void) data;
	stack.waiting = false;
	if (stack.dirty) {
		apply();
	}
	return 0;
}

/* the session's side changed: shown with the desktop's next picture */
static void
changed(void)
{
	stack.dirty = true;
	if (wl_list_empty(&stack.covers)) {
		return;
	}
	if (!stack.waiting && stack.timer) {
		stack.waiting = true;
		wl_event_source_timer_update(stack.timer, PICTURE_WAIT_MS);
	}
}

static void
desktop_commit(struct wl_listener *listener, void *data)
{
	struct wlr_surface *s = stack.desktop->wlr_surface;
	struct cover *cover;
	struct piece *p;
	(void) listener;
	(void) data;

	if (!s->buffer) {
		wl_list_for_each (cover, &stack.covers, link) {
			drop_pieces(cover);
			pixman_region32_clear(&cover->region);
		}
		stack.dirty = true;
		return;
	}
	if (s->current.committed & WLR_SURFACE_STATE_BUFFER) {
		wl_list_for_each (cover, &stack.covers, link) {
			wl_list_for_each (p, &cover->pieces, link) {
				wlr_scene_buffer_set_buffer_with_damage(p->buffer, &s->buffer->base, &s->buffer_damage);
				piece_source(p);
			}
		}
	}
	if (stack.dirty) {
		apply();
	}
}

/* ---- the session's X server ---------------------------------------------- */
static void hang_up(void);
static void retry_later(void);

static uint64_t
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t) ts.tv_sec * 1000 + (uint64_t) ts.tv_nsec / 1000000;
}

static unsigned
ask_property(xcb_window_t w, xcb_atom_t atom, uint32_t len)
{
	return atom ? xcb_get_property(stack.c, 0, w, atom, XCB_GET_PROPERTY_TYPE_ANY, 0, len).sequence : 0;
}

static void
ask(struct item *it, enum query q)
{
	if (it->query[q]) {
		xcb_discard_reply(stack.c, it->query[q]);
	}
	switch (q) {
	case Q_ATTR: it->query[q] = xcb_get_window_attributes(stack.c, it->id).sequence; break;
	case Q_GEOM: it->query[q] = xcb_get_geometry(stack.c, it->id).sequence; break;
	case Q_BOUNDS:
	case Q_INPUT:
		it->query[q] = stack.shape_event ? xcb_shape_get_rectangles(stack.c, it->id,
									     q == Q_INPUT ? XCB_SHAPE_SK_INPUT
											  : XCB_SHAPE_SK_BOUNDING)
							   .sequence
						 : 0;
		break;
	case Q_SHAPED: it->query[q] = stack.shape_event ? xcb_shape_query_extents(stack.c, it->id).sequence : 0; break;
	case Q_TOPMOST: it->query[q] = ask_property(it->id, stack.atoms[TOPMOST], 1); break;
	case Q_OPACITY: it->query[q] = ask_property(it->id, stack.atoms[OPACITY], 1); break;
	case Q_OWNER: it->query[q] = ask_property(it->id, XCB_ATOM_WM_TRANSIENT_FOR, 1); break;
	case Q_CLASS: it->query[q] = ask_property(it->id, XCB_ATOM_WM_CLASS, 64); break;
	case NQUERIES: break;
	}
}

static struct item *
add(xcb_window_t id)
{
	struct item *it = calloc(1, sizeof(*it));
	if (!it) {
		return NULL;
	}
	it->id = id;
	pixman_region32_init(&it->shape);
	wl_list_insert(stack.items.prev, &it->link);
	xcb_change_window_attributes(stack.c, id, XCB_CW_EVENT_MASK, &(uint32_t){XCB_EVENT_MASK_PROPERTY_CHANGE});
	if (stack.shape_event) {
		xcb_shape_select_input(stack.c, id, 1);
	}
	for (int q = 0; q < NQUERIES; q++) {
		ask(it, q);
	}
	return it;
}

static void
take_shape(struct item *it, enum query q, xcb_shape_get_rectangles_reply_t *r)
{
	xcb_rectangle_t *x = xcb_shape_get_rectangles_rectangles(r);
	int n = xcb_shape_get_rectangles_rectangles_length(r);
	pixman_region32_t shape;

	pixman_region32_init(&shape);
	for (int i = 0; i < n; i++) {
		pixman_region32_union_rect(&shape, &shape, x[i].x, x[i].y, x[i].width, x[i].height);
	}
	if (q == Q_INPUT) {
		it->no_input = !pixman_region32_not_empty(&shape);
	} else {
		/* of a window without a shape these are its bounds as they are
		 * now, and nothing tells of them again: Q_SHAPED says which */
#ifdef SG_MUTANT_STACK_BOUNDS_ARE_SHAPE
		it->shaped = true;
#endif
		pixman_region32_copy(&it->shape, &shape);
	}
	pixman_region32_fini(&shape);
}

static void
take(struct item *it, enum query q, void *reply)
{
	switch (q) {
	case Q_ATTR: {
		xcb_get_window_attributes_reply_t *r = reply;
		it->mapped = r->map_state != XCB_MAP_STATE_UNMAPPED;
		it->input_only = r->_class == XCB_WINDOW_CLASS_INPUT_ONLY;
		break;
	}
	case Q_GEOM: {
		xcb_get_geometry_reply_t *r = reply;
		it->x = r->x;
		it->y = r->y;
		it->w = r->width + 2 * r->border_width;
		it->h = r->height + 2 * r->border_width;
		break;
	}
	case Q_BOUNDS:
	case Q_INPUT: take_shape(it, q, reply); break;
	case Q_SHAPED:
#ifndef SG_MUTANT_STACK_BOUNDS_ARE_SHAPE
		it->shaped = ((xcb_shape_query_extents_reply_t *) reply)->bounding_shaped;
#endif
		break;
	default: {
		xcb_get_property_reply_t *r = reply;
		int n = xcb_get_property_value_length(r);
		uint32_t v = r->format == 32 && n >= 4 ? *(uint32_t *) xcb_get_property_value(r) : 0;
		if (q == Q_TOPMOST) {
			bool was = it->topmost;
			it->topmost = v != 0;
			if (it->topmost && !was) {
				appeared(it); /* it may have been held under the front window */
			}
		} else if (q == Q_OPACITY) {
			it->transparent = r->format == 32 && n >= 4 && !v;
		} else if (q == Q_OWNER) {
			it->owner = v == it->id ? XCB_WINDOW_NONE : v;
		} else {
			it->explorer = n >= 12 && !memcmp(xcb_get_property_value(r), "explorer.exe", 12);
		}
	}
	}
}

static void
take_tree(xcb_query_tree_reply_t *r)
{
	xcb_window_t *w = xcb_query_tree_children(r);
	int n = xcb_query_tree_children_length(r);

	/* bottom to top; those created since are in the list already, on top */
	for (int i = 0; i < n; i++) {
		struct item *it = find(w[i]);
		if (!it) {
			it = add(w[i]);
		}
		if (it) {
			wl_list_remove(&it->link);
			wl_list_insert(stack.items.prev, &it->link);
		}
	}
	/* the elevated windows there already stay on top of what was there */
	struct item *it, *tmp, *place;
	struct wl_list views;
	wl_list_init(&views);
	wl_list_for_each_safe (it, tmp, &stack.items, link) {
		if (it->view) {
			wl_list_remove(&it->link);
			wl_list_insert(views.prev, &it->link);
		}
	}
	place = top_place();
	wl_list_for_each_safe (it, tmp, &views, link) {
		wl_list_remove(&it->link);
		insert_below(it, place);
	}
}

static bool
answered(unsigned *query, void **reply)
{
	xcb_generic_error_t *err = NULL;

	*reply = NULL;
	if (!*query || !xcb_poll_for_reply(stack.c, *query, reply, &err)) {
		return false;
	}
	*query = 0;
	free(err); /* the window is gone: DestroyNotify says so */
	return *reply != NULL;
}

static void
take_answers(void)
{
	struct item *it, *tmp;
	void *r;

	for (int i = 0; i < NATOMS; i++) {
		if (answered(&stack.atom_query[i], &r)) {
			stack.atoms[i] = ((xcb_intern_atom_reply_t *) r)->atom;
			free(r);
			wl_list_for_each (it, &stack.items, link) {
				if (!it->view && i != FOREGROUND) {
					ask(it, i == TOPMOST ? Q_TOPMOST : Q_OPACITY);
				}
			}
			if (i == FOREGROUND && stack.root) {
				stack.foreground_query = ask_property(stack.root, stack.atoms[i], 1);
			}
		}
	}
	if (answered(&stack.tree_query, &r)) {
		take_tree(r);
		free(r);
		changed();
	}
	if (answered(&stack.foreground_query, &r)) {
		/* the window Wine made the foreground one, named again each time
		 * even when it was that already */
		xcb_get_property_reply_t *p = r;
		if (p->format == 32 && xcb_get_property_value_length(p) >= 4) {
			struct cg_view *focus = seat_get_focus(stack.server->seat);
			stack.foreground_known = true;
			if ((it = find(*(uint32_t *) xcb_get_property_value(p))) && focus == stack.desktop) {
				session_window_forward(it);
				changed();
			}
		}
		free(r);
	}
	wl_list_for_each_safe (it, tmp, &stack.items, link) {
		for (int q = 0; q < NQUERIES && !it->view; q++) {
			if (answered(&it->query[q], &r)) {
				take(it, q, r);
				free(r);
				changed();
			}
		}
	}
}

static void
handle_event(xcb_generic_event_t *ev)
{
	struct item *it;
	int type = ev->response_type & 0x7f;

	if (stack.shape_event && type == stack.shape_event) {
		xcb_shape_notify_event_t *e = (void *) ev;
		if ((it = find(e->affected_window))) {
			if (e->shape_kind == XCB_SHAPE_SK_BOUNDING) {
				ask(it, Q_BOUNDS);
				ask(it, Q_SHAPED);
			}
			ask(it, Q_INPUT);
		}
		return;
	}
	switch (type) {
	case XCB_CREATE_NOTIFY: {
		xcb_create_notify_event_t *e = (void *) ev;
		if (e->parent == stack.root && !find(e->window)) {
			add(e->window);
		}
		break;
	}
	case XCB_REPARENT_NOTIFY: {
		xcb_reparent_notify_event_t *e = (void *) ev;
		it = find(e->window);
		if (e->parent == stack.root && !it) {
			add(e->window);
		} else if (e->parent != stack.root && it) {
			free_item(it);
			changed();
		}
		break;
	}
	case XCB_DESTROY_NOTIFY:
		if ((it = find(((xcb_destroy_notify_event_t *) ev)->window))) {
			free_item(it);
			changed();
		}
		break;
	case XCB_MAP_NOTIFY:
		if ((it = find(((xcb_map_notify_event_t *) ev)->window))) {
			it->mapped = true;
			appeared(it);
			changed();
		}
		break;
	case XCB_UNMAP_NOTIFY:
		if ((it = find(((xcb_unmap_notify_event_t *) ev)->window))) {
			it->mapped = false;
			changed();
		}
		break;
	case XCB_CONFIGURE_NOTIFY: {
		xcb_configure_notify_event_t *e = (void *) ev;
		if (!(it = find(e->window))) {
			break;
		}
		bool shown = shows(it);
		if (it->query[Q_GEOM]) { /* an older answer than this */
			xcb_discard_reply(stack.c, it->query[Q_GEOM]);
			it->query[Q_GEOM] = 0;
		}
		it->x = e->x;
		it->y = e->y;
		it->w = e->width + 2 * e->border_width;
		it->h = e->height + 2 * e->border_width;
		if (!stack.tree_query) {
			follow(it, e->above_sibling);
		}
		if (!shown && shows(it)) {
			appeared(it);
		}
		changed();
		break;
	}
	case XCB_CIRCULATE_NOTIFY: {
		xcb_circulate_notify_event_t *e = (void *) ev;
		if ((it = find(e->window))) {
			wl_list_remove(&it->link);
			if (e->place == XCB_PLACE_ON_TOP) {
				wl_list_insert(stack.items.prev, &it->link);
			} else {
				wl_list_insert(&stack.items, &it->link);
			}
			changed();
		}
		break;
	}
	case XCB_PROPERTY_NOTIFY: {
		xcb_property_notify_event_t *e = (void *) ev;
		if (e->window == stack.root) {
			if (e->atom == stack.atoms[FOREGROUND] && e->atom) {
				if (stack.foreground_query) {
					xcb_discard_reply(stack.c, stack.foreground_query);
				}
				stack.foreground_query = ask_property(stack.root, e->atom, 1);
			}
		} else if ((it = find(e->window))) {
			if (e->atom == XCB_ATOM_WM_TRANSIENT_FOR) {
				ask(it, Q_OWNER);
			} else if (e->atom == XCB_ATOM_WM_CLASS) {
				ask(it, Q_CLASS);
			} else if (e->atom && e->atom == stack.atoms[TOPMOST]) {
				ask(it, Q_TOPMOST);
			} else if (e->atom && e->atom == stack.atoms[OPACITY]) {
				ask(it, Q_OPACITY);
			}
		}
		break;
	}
	default: break; /* errors: windows gone before they were asked about */
	}
}

static int
readable(int fd, uint32_t mask, void *data)
{
	xcb_generic_event_t *ev;
	(void) fd;
	(void) mask;
	(void) data;

	if (!stack.c) {
		return 0;
	}
	/* events first: an answer is newer than the events read before it */
	for (;;) {
		bool any = false;
		while ((ev = xcb_poll_for_event(stack.c))) {
			handle_event(ev);
			free(ev);
			any = true;
		}
		take_answers();
		if (!any) {
			break;
		}
	}
	if (xcb_connection_has_error(stack.c)) {
		wlr_log(WLR_ERROR, "stacking: the session's X server hung up; connecting again");
		if (now_ms() - stack.since > RETRY_MAX_MS) {
			stack.retry_ms = 0; /* it had held for a while */
		}
		hang_up();
#ifndef SG_MUTANT_STACK_NO_RECONNECT
		retry_later();
#endif
		return 0;
	}
	xcb_flush(stack.c);
	return 0;
}

static void
forget_children(void)
{
	struct item *it, *tmp;
	wl_list_for_each_safe (it, tmp, &stack.items, link) {
		if (!it->view) {
			free_item(it);
		}
	}
}

static void
watch(void)
{
	stack.root = xwayland_view_from_view(stack.desktop)->xwayland_surface->window_id;
	xcb_change_window_attributes(
		stack.c, stack.root, XCB_CW_EVENT_MASK,
		&(uint32_t){XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE});
	stack.tree_query = xcb_query_tree(stack.c, stack.root).sequence;
	xcb_flush(stack.c);
	stack.commit.notify = desktop_commit;
	wl_signal_add(&stack.desktop->wlr_surface->events.commit, &stack.commit);
	readable(0, 0, NULL); /* answers may be in already */
}

static void
unwatch(void)
{
	struct cover *cover;

	if (!stack.desktop) {
		return;
	}
	wl_list_for_each (cover, &stack.covers, link) {
		drop_pieces(cover);
		pixman_region32_clear(&cover->region);
	}
	if (stack.commit.link.next) {
		wl_list_remove(&stack.commit.link);
		stack.commit.link.next = NULL;
	}
	if (stack.c) {
		if (stack.root) {
			xcb_change_window_attributes(stack.c, stack.root, XCB_CW_EVENT_MASK, &(uint32_t){0});
		}
		if (stack.tree_query) {
			xcb_discard_reply(stack.c, stack.tree_query);
		}
		if (stack.foreground_query) {
			xcb_discard_reply(stack.c, stack.foreground_query);
		}
	}
	forget_children();
	if (stack.c) {
		xcb_flush(stack.c);
	}
	stack.tree_query = stack.foreground_query = 0;
	stack.foreground_known = false;
	stack.root = XCB_WINDOW_NONE;
	stack.desktop = NULL;
}

static int retry(void *data);

static void
init(struct cg_server *server)
{
	if (!stack.server) {
		stack.server = server;
		wl_list_init(&stack.items);
		wl_list_init(&stack.covers);
		stack.timer = wl_event_loop_add_timer(wl_display_get_event_loop(server->wl_display), picture_late, NULL);
		stack.retry = wl_event_loop_add_timer(wl_display_get_event_loop(server->wl_display), retry, NULL);
	}
}

/* The connection is made on a thread of its own: connecting waits for the X
 * server, which a program may hold (XGrabServer), and the compositor must not
 * wait with it. It may be needed at any time -- a program of the session can
 * have the X server close a connection (XKillClient): it is made again after
 * a second, then less and less often. Until then the elevated windows are
 * above the session's. */
struct dial {
	char display[64];
	int fd;
};

static void *
dial(void *data)
{
	struct dial *d = data;
	xcb_connection_t *c = xcb_connect(d->display, NULL);

	if (xcb_connection_has_error(c)) {
		xcb_disconnect(c);
		c = NULL;
	} else {
		xcb_get_extension_data(c, &xcb_shape_id); /* waits here; kept for later */
	}
	if (write(d->fd, &c, sizeof(c)) != sizeof(c) && c) {
		xcb_disconnect(c); /* nobody there any more */
	}
	close(d->fd);
	free(d);
	return NULL;
}

static void
retry_later(void)
{
	stack.retry_ms = !stack.retry_ms ? RETRY_FIRST_MS
			 : stack.retry_ms * 2 > RETRY_MAX_MS ? RETRY_MAX_MS
							     : stack.retry_ms * 2;
	wl_event_source_timer_update(stack.retry, (int) stack.retry_ms);
}

static int
connected(int fd, uint32_t mask, void *data)
{
	const xcb_query_extension_reply_t *ext;
	struct cg_view *view;
	xcb_connection_t *c = NULL;
	(void) mask;
	(void) data;

	if (read(fd, &c, sizeof(c)) != sizeof(c)) {
		c = NULL;
	}
	wl_event_source_remove(stack.dialing);
	stack.dialing = NULL;
	close(fd);
	if (!c) {
		wlr_log(WLR_ERROR, "stacking: no connection to the session's X server");
		retry_later();
		return 0;
	}
	stack.c = c;
	stack.since = now_ms();
	ext = xcb_get_extension_data(stack.c, &xcb_shape_id);
	stack.shape_event = ext && ext->present ? ext->first_event + XCB_SHAPE_NOTIFY : 0;
	if (stack.shape_event) {
		/* input shapes: version 1.1, which must be asked for */
		xcb_discard_reply(stack.c, xcb_shape_query_version(stack.c).sequence);
	}
	for (int i = 0; i < NATOMS; i++) {
		stack.atoms[i] = XCB_ATOM_NONE;
		stack.atom_query[i] =
			xcb_intern_atom(stack.c, 0, (uint16_t) strlen(atom_names[i]), atom_names[i]).sequence;
	}
	xcb_flush(stack.c);
	stack.source = wl_event_loop_add_fd(wl_display_get_event_loop(stack.server->wl_display),
					    xcb_get_file_descriptor(stack.c), WL_EVENT_READABLE, readable, NULL);
	wlr_log(WLR_INFO, "stacking: following the session's X server");
	wl_list_for_each (view, &stack.server->views, link) {
		if (view->type == CAGE_XWAYLAND_VIEW && view->wlr_surface && xwayland_view_is_shell_desktop(view)) {
			stack.desktop = view;
			watch();
			break;
		}
	}
	return 0;
}

static int
retry(void *data)
{
	(void) data;
	stack_connect(stack.server);
	return 0;
}

void
stack_connect(struct cg_server *server)
{
	struct dial *d;
	pthread_attr_t attr;
	pthread_t thread;
	sigset_t all, old;
	int fds[2], err;

	init(server);
	if (stack.c || stack.dialing || !server->xwayland) {
		return;
	}
	if (!(d = calloc(1, sizeof(*d))) || pipe2(fds, O_CLOEXEC) < 0) {
		free(d);
		retry_later();
		return;
	}
	snprintf(d->display, sizeof(d->display), "%s", server->xwayland->display_name);
	d->fd = fds[1];
	stack.dial_fd = fds[0];
	stack.dialing = wl_event_loop_add_fd(wl_display_get_event_loop(server->wl_display), fds[0], WL_EVENT_READABLE,
					     connected, NULL);
	/* the compositor's signals are its event loop's (signalfd) */
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	err = pthread_create(&thread, &attr, dial, d);
	pthread_attr_destroy(&attr);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (err) {
		close(fds[1]); /* read as no connection: tried again */
		free(d);
	}
}

static void
hang_up(void)
{
	unwatch();
	if (stack.source) {
		wl_event_source_remove(stack.source);
		stack.source = NULL;
	}
	if (stack.c) {
		xcb_disconnect(stack.c);
		stack.c = NULL;
	}
	memset(stack.atom_query, 0, sizeof(stack.atom_query));
}

void
stack_disconnect(void)
{
	hang_up();
	if (stack.dialing) {
		/* one under way finds nobody and closes its connection itself */
		wl_event_source_remove(stack.dialing);
		stack.dialing = NULL;
		close(stack.dial_fd);
	}
	if (stack.server) {
		wl_event_source_timer_update(stack.retry, 0);
	}
}

/* ---- what the compositor tells ------------------------------------------- */
void
stack_view_mapped(struct cg_view *view)
{
	struct cover *cover;
	struct item *it;

	init(view->server);
	if (view->elevated) {
		if (!(cover = calloc(1, sizeof(*cover))) || !(it = calloc(1, sizeof(*it)))) {
			free(cover);
			return;
		}
		cover->view = view;
		wl_list_init(&cover->pieces);
		pixman_region32_init(&cover->region);
		wl_list_insert(&stack.covers, &cover->link);
		it->view = view;
		pixman_region32_init(&it->shape);
		insert_below(it, top_place());
		return;
	}
	if (view->type == CAGE_XWAYLAND_VIEW && xwayland_view_is_shell_desktop(view)) {
		if (stack.c && !stack.desktop) {
			stack.desktop = view;
			watch();
		}
		stack_desktop_front(view);
	}
}

void
stack_view_unmapping(struct cg_view *view)
{
	struct cover *cover = stack.server ? cover_of(view) : NULL;
	struct item *it = stack.server ? find_view(view) : NULL;

	if (it) {
		free_item(it);
	}
	if (cover) {
		drop_pieces(cover);
		pixman_region32_fini(&cover->region);
		wl_list_remove(&cover->link);
		free(cover);
	}
	if (stack.desktop == view) {
		unwatch();
	}
}

void
stack_view_changed(struct cg_view *view)
{
	struct item *it;

	if (!stack.server || !stack.desktop) {
		return;
	}
	if (view == stack.desktop) {
		wl_list_for_each (it, &stack.items, link) {
			if (it->view) {
				update_view(it, true);
			}
		}
	} else if ((it = find_view(view))) {
		update_view(it, true);
	}
}

void
stack_raise(struct cg_view *view)
{
	struct item *it = stack.server ? find_view(view) : NULL;

	if (!it) {
		return;
	}
	wl_list_remove(&it->link);
	insert_below(it, top_place());
	if (stack.desktop) {
		update_view(it, false);
	}
}

/* the elevated window's place in the scene, from its place in the list: right
 * under the next elevated one above it */
static void
scene_from_list(struct item *it)
{
	for (struct item *a = above(it); a; a = above(a)) {
		if (a->view && a->view->scene_tree) {
			wlr_scene_node_place_below(&it->view->scene_tree->node, &a->view->scene_tree->node);
			return;
		}
	}
}

void
stack_place_new(struct cg_view *view, struct cg_view *owner)
{
	struct item *it = stack.server ? find_view(view) : NULL, *at = NULL, *o = owner ? find_view(owner) : NULL;
	struct cg_view *front;

	if (!it || !view->scene_tree) {
		return;
	}
	front = stack_next(stack.server, view);
	wl_list_remove(&it->link);
	if (o) {
		wl_list_insert(&o->link, &it->link);
		wlr_scene_node_place_above(&view->scene_tree->node, &owner->scene_tree->node);
	} else if (front && front->elevated && (at = find_view(front))) {
		insert_below(it, at);
		wlr_scene_node_place_below(&view->scene_tree->node, &front->scene_tree->node);
	} else if (front && front != stack.desktop) {
		/* a Linux program's window in front of them all */
		insert_below(it, top_place());
		wlr_scene_node_place_below(&view->scene_tree->node, &front->scene_tree->node);
	} else {
		/* under the session's window in front; on top when it shows none */
		for (at = wl_list_empty(&stack.items) ? NULL : wl_container_of(stack.items.prev, at, link); at; at = below(at)) {
			if (shows(at) && !on_top(at)) {
				break;
			}
		}
		insert_below(it, at ? at : top_place());
		scene_from_list(it);
	}
	if (stack.desktop) {
		update_view(it, false);
	}
}

void
stack_session_forward(struct cg_server *server)
{
	struct item *it;
	(void) server;

	/* Wine says itself which window it is (_SG_FOREGROUND) */
	if (!stack.desktop || stack.foreground_known) {
		return;
	}
	wl_list_for_each_reverse (it, &stack.items, link) {
		if (shows(it) && !on_top(it)) {
			session_window_forward(it);
			apply();
			return;
		}
	}
}

void
stack_pressed(struct cg_view *view, double lx, double ly)
{
	struct item *it;
	int x, y;

	if (!stack.server) {
		return;
	}
	if (view->elevated) {
		if (!xwayland_view_from_view(view)->xwayland_surface->override_redirect) {
			elevated_view_focused(view);
		}
		return;
	}
	if (!stack.desktop || view != stack.desktop) {
		return;
	}
	x = (int) (lx - view->lx);
	y = (int) (ly - view->ly);
	wl_list_for_each_reverse (it, &stack.items, link) {
		if (!shows(it) || x < it->x || y < it->y || x >= it->x + it->w || y >= it->y + it->h ||
		    (it->shaped && !pixman_region32_contains_point(&it->shape, x - it->x, y - it->y, NULL))) {
			continue;
		}
#ifndef SG_MUTANT_STACK_CLICK_STAYS
		if (!on_top(it)) {
			session_window_forward(it);
			changed();
		}
#endif
		return;
	}
}

struct cg_view *
stack_next(struct cg_server *server, struct cg_view *not)
{
	struct wlr_scene_node *node;

	wl_list_for_each_reverse (node, &server->normal_tree->children, link) {
		struct cg_view *view = node->data;
		if (!view || view == not || !node->enabled || view->minimized || !view->wlr_surface ||
		    (view->type == CAGE_XWAYLAND_VIEW && !xwayland_view_should_manage(view))) {
			continue;
		}
		if (view->elevated && stack.desktop && stack.desktop != not) {
			struct item *it = find_view(view);
			for (it = it ? above(it) : NULL; it; it = above(it)) {
				if (shows(it) && !on_top(it)) {
					return stack.desktop;
				}
			}
		}
		return view;
	}
	return NULL;
}

/* The desktop over the session's Linux windows. The elevated windows are drawn
 * over the desktop always: what of the session is over them are the pieces. */
void
stack_desktop_front(struct cg_view *desktop)
{
	struct wlr_scene_node *node, *tmp, *last;
	struct wl_list *children;

	if (!desktop->scene_tree) {
		return;
	}
	node = &desktop->scene_tree->node;
	children = &node->parent->children;
	wlr_scene_node_raise_to_top(node);
	/* each elevated one in turn to the top, until the desktop is the first again */
	last = node;
	wl_list_for_each_safe (node, tmp, children, link) {
		struct cg_view *view = node->data;
		if (node == last) {
			break;
		}
		if (view && view->elevated) {
			wlr_scene_node_raise_to_top(node);
		}
	}
}

struct cg_view *
stack_piece_at(struct wlr_scene_buffer *buffer, double lx, double ly, struct wlr_surface **surface, double *sx,
	       double *sy)
{
	struct cover *cover;
	struct piece *p;

	if (!stack.desktop) {
		return NULL;
	}
	wl_list_for_each (cover, &stack.covers, link) {
		wl_list_for_each (p, &cover->pieces, link) {
			if (p->buffer == buffer) {
				*surface = stack.desktop->wlr_surface;
				*sx = lx - stack.desktop->lx;
				*sy = ly - stack.desktop->ly;
				return stack.desktop;
			}
		}
	}
	return NULL;
}

const pixman_region32_t *
stack_cover_region(struct cg_view *view, int *x, int *y)
{
	struct cover *cover = stack.server && stack.desktop ? cover_of(view) : NULL;
	if (!cover) {
		return NULL;
	}
	*x = stack.desktop->lx;
	*y = stack.desktop->ly;
	return &cover->region;
}

size_t
stack_list(struct cg_server *server, char *buf, size_t len)
{
	struct item *it;
	size_t off = 0;
	(void) server;

	if (stack.server) {
		wl_list_for_each (it, &stack.items, link) {
			int n;
			if (it->view) {
				n = snprintf(buf + off, len - off, "elevated %d %u\n", it->view->elevated->id,
					     (unsigned) xwayland_view_from_view(it->view)->xwayland_surface->window_id);
			} else {
				n = snprintf(buf + off, len - off, "session %u %d %d %d %d %s%s\n", (unsigned) it->id, it->x,
					     it->y, it->w, it->h, shows(it) ? "shown" : "-", on_top(it) ? " topmost" : "");
			}
			if (n < 0 || (size_t) n >= len - off - 5) {
				break;
			}
			off += (size_t) n;
		}
	}
	off += (size_t) snprintf(buf + off, len - off, "END\n");
	return off;
}
#endif
