#ifndef CG_STACK_H
#define CG_STACK_H

#include "config.h"

#include <pixman.h>
#include <stdbool.h>
#include <stddef.h>

struct cg_server;
struct cg_view;
struct wlr_scene_buffer;
struct wlr_surface;

/* One stacking order for the session's Wine windows, which live inside
 * Wine's desktop window, and elevated programs' windows: see stack.c. */

/* the session's X server is up / going */
void stack_connect(struct cg_server *server);
void stack_disconnect(void);
/* any view mapped, about to be unmapped, moved or resized */
void stack_view_mapped(struct cg_view *view);
void stack_view_unmapping(struct cg_view *view);
void stack_view_changed(struct cg_view *view);

/* An elevated window comes to the top: above every window of the session but
 * the always-on-top ones. */
void stack_raise(struct cg_view *view);
/* A new elevated window that may not come to the front: over its owner (NULL:
 * none), else right under the window in front. */
void stack_place_new(struct cg_view *view, struct cg_view *owner);
/* The session's window that is in front comes above the elevated windows. */
void stack_session_forward(struct cg_server *server);
/* The person pressed at lx,ly on this view. */
void stack_pressed(struct cg_view *view, double lx, double ly);
/* The window that is in front, for the keyboard when the one that had it is
 * gone; not the one given. */
struct cg_view *stack_next(struct cg_server *server, struct cg_view *not);
/* The shell's desktop below the elevated windows, above Linux programs'. */
void stack_desktop_front(struct cg_view *desktop);

/* A piece of the session's picture over an elevated window: its desktop view
 * and surface with the place in it, or NULL when the buffer is none. */
struct cg_view *stack_piece_at(struct wlr_scene_buffer *buffer, double lx, double ly, struct wlr_surface **surface,
			       double *sx, double *sy);
/* The parts of an elevated window that session windows cover, from x,y; NULL
 * when there are none to know of. */
const pixman_region32_t *stack_cover_region(struct cg_view *view, int *x, int *y);

/* STACK on the control socket: the order, bottom to top, for the gates. */
size_t stack_list(struct cg_server *server, char *buf, size_t len);

#endif
