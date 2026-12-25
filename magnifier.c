/*
 * sg-compositor: Magnifier, drawn by the compositor.
 *
 * Windows' Magnifier magnifies everything on the screen because the desktop
 * window manager does the scaling. Ours did it in magnify.exe, from what Wine
 * could paint of its own windows, so X and Wayland programs were missing or
 * black. Now the compositor draws each output's frame (the whole scene, every
 * kind of window) into a buffer of its own and puts it on the screen scaled:
 *
 *   full  the whole output at zoom z, its source origin p (1 - 1/z) for the
 *         pointer p -- the point under the pointer stays under it, so input
 *         needs no transform -- or an origin the controller gives
 *         (MagSetFullscreenTransform);
 *   lens  the screen as it is, and a rectangle round the pointer showing what
 *         is round it at zoom z;
 *   dock  the screen as it is, and the docked view's rectangle showing what is
 *         round the pointer (or a centre given: focus, caret).
 *
 * Colours inverted on request. The pointer is drawn into the frame (software
 * cursor) while the whole output is magnified, so it is magnified too.
 *
 * Nothing is magnified while a lock, a secure prompt or the security screen
 * is up; it comes back after. No pixels go to any client: the controller only
 * says what to show. The controller is the MAGNIFY connection on the control
 * socket (anyone in the session, like INHIBIT); when it closes, magnification
 * ends -- a Magnifier that crashed leaves no magnified screen behind.
 *
 * Its lines, each answered "OK" or "ERR":
 *   off | full Z [X Y] | lens Z W H | dock Z X Y W H | centre pointer |
 *   centre X Y | invert 0|1 | smooth 0|1
 * Z is percent. Coordinates are the Wine desktop's -- its top left is 0,0,
 * as for Windows programs the virtual screen's top left is (the controller
 * takes that off) -- so they hold wherever the desktop sits in the layout
 * (displays left of or above the first, a layout not at 0,0); with no Wine
 * desktop they are the layout's. An X pixel is a layout pixel at any scale.
 */

#define _POSIX_C_SOURCE 200809L

#include "magnifier.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_damage_ring.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>
#include <drm_fourcc.h>
#include <pixman.h>

#include "output.h"
#include "seat.h"
#include "server.h"
#include "stack.h"
#include "view.h"
#if CAGE_HAS_XWAYLAND
#include "decor.h"
#include "xwayland.h"
#endif

/* the Wine desktop's view (the shell's), or NULL */
static struct cg_view *
shell_desktop(struct cg_server *server)
{
#if CAGE_HAS_XWAYLAND
	struct cg_view *view;
	wl_list_for_each (view, &server->views, link) {
		if (view->type == CAGE_XWAYLAND_VIEW && xwayland_view_is_shell_desktop(view)) {
			return view;
		}
	}
#endif
	return NULL;
}

/* where the controller's coordinates start in the layout: the Wine desktop's top left */
static void
given_origin(struct cg_server *server, double *x, double *y)
{
	struct cg_view *desktop = shell_desktop(server);
	*x = *y = 0;
#ifdef SG_MUTANT_MAGNIFY_LAYOUT_COORDS
	desktop = NULL;
#endif
	if (desktop) {
		*x = desktop->lx;
		*y = desktop->ly;
	}
}

/* whether scene node A is drawn above B */
static bool
node_above(struct wlr_scene_node *a, struct wlr_scene_node *b)
{
	struct wlr_scene_node *pa[64], *pb[64];
	int na = 0, nb = 0;
	for (struct wlr_scene_node *n = a; n && na < 64; n = n->parent ? &n->parent->node : NULL) {
		pa[na++] = n;
	}
	for (struct wlr_scene_node *n = b; n && nb < 64; n = n->parent ? &n->parent->node : NULL) {
		pb[nb++] = n;
	}
	int i = na - 1, j = nb - 1;
	if (i < 0 || j < 0 || pa[i] != pb[j]) {
		return false;
	}
	while (i > 0 && j > 0 && pa[i - 1] == pb[j - 1]) {
		i--;
		j--;
	}
	if (i == 0 || j == 0) {
		return false; /* one holds the other */
	}
	/* siblings: the later one in their parent's list is drawn above */
	struct wlr_scene_tree *parent = pa[i - 1]->parent;
	for (struct wl_list *l = pa[i - 1]->link.next; l != &parent->children; l = l->next) {
		if (l == &pb[j - 1]->link) {
			return false;
		}
	}
	return true;
}

/* what covers the Wine desktop: the windows drawn above it (Linux programs' X and Wayland windows,
 * elevated programs'), in the controller's coordinates -- a magnifier control under them is not seen
 * there. Wine's own windows are inside the desktop and the controller has left them out already. */
static void
covering(struct cg_server *server, double ox, double oy, pixman_region32_t *out)
{
	struct cg_view *desktop = shell_desktop(server), *view;
	pixman_region32_init(out);
	if (!desktop || !desktop->scene_tree) {
		return;
	}
	wl_list_for_each (view, &server->views, link) {
		int w = 0, h = 0, top = 0;
		if (view == desktop || !view->scene_tree || !view->scene_tree->node.enabled || view->minimized) {
			continue;
		}
		if (!node_above(&view->scene_tree->node, &desktop->scene_tree->node)) {
			continue;
		}
#ifdef SG_MUTANT_MAGNIFY_UNDER_LINUX_WINDOWS
		continue;
#endif
		view->impl->get_geometry(view, &w, &h);
#if CAGE_HAS_XWAYLAND
		if (decor_has(view)) {
			top = decor_title_h(); /* its title bar, the compositor's, above it */
		}
#endif
#if CAGE_HAS_XWAYLAND
		/* an elevated window, less what of the session is over it */
		int cx = 0, cy = 0;
		const pixman_region32_t *over = view->elevated ? stack_cover_region(view, &cx, &cy) : NULL;
		if (over) {
			pixman_region32_t win, under;
			pixman_region32_init_rect(&win, view->lx - cx, view->ly - cy, w, h);
			pixman_region32_init(&under);
			pixman_region32_subtract(&under, &win, over);
			pixman_region32_translate(&under, (int) lround(cx - ox), (int) lround(cy - oy));
			pixman_region32_union(out, out, &under);
			pixman_region32_fini(&win);
			pixman_region32_fini(&under);
			continue;
		}
#endif
		pixman_region32_union_rect(out, out, (int) lround(view->lx - ox), (int) lround(view->ly - top - oy), w, h + top);
	}
}

static void
schedule_all(struct cg_server *server, bool whole)
{
	struct cg_output *output;
	wl_list_for_each (output, &server->outputs, link) {
		if (whole && output->scene_output) {
			wlr_damage_ring_add_whole(&output->scene_output->damage_ring);
		}
		wlr_output_schedule_frame(output->wlr_output);
	}
}

bool
magnifier_active(struct cg_server *server)
{
	const struct cg_magnifier *m = &server->magnifier;
	if (m->mode == CG_MAGNIFIER_OFF && wl_list_empty(&m->windows)) {
		return false;
	}
#ifndef SG_MUTANT_MAGNIFY_WHEN_SECURE
	if (server->lock.locked || server->lock.secure || server->lock.sas) {
		return false;
	}
#endif
	return true;
}

void
magnifier_pointer_moved(struct cg_server *server)
{
	if (magnifier_active(server)) {
		schedule_all(server, false);
	}
}

void
magnifier_state_changed(struct cg_server *server)
{
	if (server->magnifier.mode != CG_MAGNIFIER_OFF || !wl_list_empty(&server->magnifier.windows)) {
		schedule_all(server, true);
	}
}

/* ---- the controller ------------------------------------------------------ */

struct cg_mag_conn {
	struct cg_server *server;
	int fd;
	struct wl_event_source *source;
	char line[1024];
	size_t len;
	struct wl_list link;
};

#define CG_MAG_MAX_CONNS 32
#define CG_MAG_MAX_WINDOWS 64

static void
set_off(struct cg_server *server)
{
	struct cg_magnifier *m = &server->magnifier;
	bool was = m->mode != CG_MAGNIFIER_OFF;
	m->mode = CG_MAGNIFIER_OFF;
	m->origin_given = m->centre_given = false;
	m->invert = false;
	m->owner = NULL;
	if (was) {
		schedule_all(server, true);
	}
}

static struct cg_mag_window *
find_window(struct cg_server *server, struct cg_mag_conn *conn, unsigned int id)
{
	struct cg_mag_window *w;
	wl_list_for_each (w, &server->magnifier.windows, link) {
		if (w->conn == conn && w->id == id) {
			return w;
		}
	}
	return NULL;
}

static void
window_free(struct cg_mag_window *w)
{
	wl_list_remove(&w->link);
	free(w);
}

/* "window ID off" | "window ID SX SY SW SH DX DY DW DH INVERT [X Y W H]..." */
static bool
window_command(struct cg_server *server, struct cg_mag_conn *conn, const char *line)
{
	struct cg_magnifier *m = &server->magnifier;
	unsigned int id;
	int n = 0, inv;
	double sx, sy, sw, sh;
	int dx, dy, dw, dh;
	char word[8];

	if (sscanf(line, "%u%n", &id, &n) != 1) {
		return false;
	}
	line += n;
	struct cg_mag_window *w = find_window(server, conn, id);
	if (sscanf(line, " %7s", word) == 1 && !strcmp(word, "off")) {
		if (w) {
			window_free(w);
			schedule_all(server, true);
		}
		return true;
	}
	if (sscanf(line, "%lf %lf %lf %lf %d %d %d %d %d%n", &sx, &sy, &sw, &sh, &dx, &dy, &dw, &dh, &inv, &n) != 9 ||
	    sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 || dw > 16384 || dh > 16384 || sw > 16384 || sh > 16384) {
		return false;
	}
	line += n;
	if (!w) {
		if (wl_list_length(&m->windows) >= CG_MAG_MAX_WINDOWS || !(w = calloc(1, sizeof(*w)))) {
			return false;
		}
		w->conn = conn;
		w->id = id;
		wl_list_insert(m->windows.prev, &w->link);
	}
	w->sx = sx;
	w->sy = sy;
	w->sw = sw;
	w->sh = sh;
	w->dst = (struct wlr_box){dx, dy, dw, dh};
	w->invert = inv != 0;
	w->n_clip = 0;
	int cx, cy, cw, ch;
	while (w->n_clip < CG_MAG_WINDOW_CLIPS && sscanf(line, "%d %d %d %d%n", &cx, &cy, &cw, &ch, &n) == 4) {
		line += n;
		struct wlr_box c = {cx, cy, cw, ch};
		/* only within the control's own client area */
		if (wlr_box_intersection(&c, &c, &w->dst)) {
			w->clip[w->n_clip++] = c;
		}
	}
	schedule_all(server, true);
	return true;
}

static bool
command(struct cg_server *server, struct cg_mag_conn *conn, const char *line)
{
	struct cg_magnifier *m = &server->magnifier;
	int z, a, b, c, d, n = 0;
	char word[16];

	if (sscanf(line, "%15s%n", word, &n) != 1) {
		return false;
	}
	line += n;

	if (!strcmp(word, "window")) {
		return window_command(server, conn, line);
	} else if (!strcmp(word, "off")) {
		if (!m->owner || m->owner == conn) {
			set_off(server);
		}
		return true;
	} else if (!strcmp(word, "full")) {
		int k = sscanf(line, "%d %d %d", &z, &a, &b);
		if (k != 1 && k != 3) {
			return false;
		}
		m->mode = CG_MAGNIFIER_FULL;
		m->origin_given = k == 3;
		m->origin_x = k == 3 ? a : 0;
		m->origin_y = k == 3 ? b : 0;
	} else if (!strcmp(word, "lens")) {
		if (sscanf(line, "%d %d %d", &z, &a, &b) != 3 || a < 16 || b < 16 || a > 16384 || b > 16384) {
			return false;
		}
		m->mode = CG_MAGNIFIER_LENS;
		m->lens_w = a;
		m->lens_h = b;
	} else if (!strcmp(word, "dock")) {
		if (sscanf(line, "%d %d %d %d %d", &z, &a, &b, &c, &d) != 5 || c < 1 || d < 1 || c > 16384 || d > 16384) {
			return false;
		}
		m->mode = CG_MAGNIFIER_DOCK;
		m->dock = (struct wlr_box){a, b, c, d};
	} else if (!strcmp(word, "centre") || !strcmp(word, "center")) {
		if (sscanf(line, "%d %d", &a, &b) == 2) {
			m->centre_given = true;
			m->centre_x = a;
			m->centre_y = b;
		} else if (sscanf(line, "%15s", word) == 1 && !strcmp(word, "pointer")) {
			m->centre_given = false;
		} else {
			return false;
		}
		schedule_all(server, false);
		return true;
	} else if (!strcmp(word, "invert") || !strcmp(word, "smooth")) {
		if (sscanf(line, "%d", &a) != 1) {
			return false;
		}
		if (word[0] == 'i') {
			m->invert = a != 0;
		} else {
			m->smooth = a != 0;
		}
		schedule_all(server, true);
		return true;
	} else {
		return false;
	}

	/* the screen's view is this connection's now */
	m->owner = conn;
	m->zoom = z < 100 ? 100 : z > 1600 ? 1600 : z;
	schedule_all(server, true);
	return true;
}

static void
drop_connection(struct cg_mag_conn *conn)
{
	struct cg_server *server = conn->server;
	struct cg_magnifier *m = &server->magnifier;
	struct cg_mag_window *w, *tmp;
	bool had = false;

	wl_list_for_each_safe (w, tmp, &m->windows, link) {
		if (w->conn == conn) {
			window_free(w);
			had = true;
		}
	}
	if (m->owner == conn) {
		set_off(server);
	}
	if (conn->source) {
		wl_event_source_remove(conn->source);
	}
	if (conn->fd >= 0) {
		close(conn->fd);
	}
	wl_list_remove(&conn->link);
	m->n_conns--;
	free(conn);
	if (had) {
		schedule_all(server, true);
	}
}

static int
handle_readable(int fd, uint32_t mask, void *data)
{
	struct cg_mag_conn *conn = data;
	ssize_t n;

	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		drop_connection(conn);
		return 0;
	}
	n = recv(fd, conn->line + conn->len, sizeof(conn->line) - 1 - conn->len, 0);
	if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
		return 0;
	}
	if (n <= 0) {
		drop_connection(conn);
		return 0;
	}
	conn->len += n;
	conn->line[conn->len] = 0;

	char *nl;
	while ((nl = memchr(conn->line, '\n', conn->len))) {
		*nl = 0;
		const char *reply = command(conn->server, conn, conn->line) ? "OK\n" : "ERR\n";
		size_t used = nl + 1 - conn->line;
		memmove(conn->line, nl + 1, conn->len - used);
		conn->len -= used;
		conn->line[conn->len] = 0;
		if (send(fd, reply, strlen(reply), MSG_NOSIGNAL) < 0 && errno != EAGAIN) {
			drop_connection(conn);
			return 0;
		}
	}
	if (conn->len == sizeof(conn->line) - 1) {
		drop_connection(conn); /* a line that never ends */
	}
	return 0;
}

void
magnifier_take_connection(struct cg_server *server, int fd)
{
	struct cg_magnifier *m = &server->magnifier;
	struct cg_mag_conn *conn;

	if (m->n_conns >= CG_MAG_MAX_CONNS || !(conn = calloc(1, sizeof(*conn)))) {
		send(fd, "ERR busy\n", 9, MSG_NOSIGNAL);
		close(fd);
		return;
	}
	conn->server = server;
	conn->fd = fd;
	wl_list_insert(&m->conns, &conn->link);
	m->n_conns++;
	conn->source = wl_event_loop_add_fd(wl_display_get_event_loop(server->wl_display), fd, WL_EVENT_READABLE,
					    handle_readable, conn);
	if (send(fd, "OK magnify\n", 11, MSG_NOSIGNAL) < 0) {
		drop_connection(conn);
	}
}

void
magnifier_init(struct cg_server *server)
{
	struct cg_magnifier *m = &server->magnifier;
	memset(m, 0, sizeof(*m));
	wl_list_init(&m->conns);
	wl_list_init(&m->windows);
	m->zoom = 200;
	m->smooth = true;
	m->lens_w = 400;
	m->lens_h = 250;
}

void
magnifier_fini(struct cg_server *server)
{
	struct cg_magnifier *m = &server->magnifier;
	struct cg_mag_conn *conn, *tmp;
	wl_list_for_each_safe (conn, tmp, &m->conns, link) {
		drop_connection(conn);
	}
}

/* ---- drawing --------------------------------------------------------------- */

static double
clampd(double v, double lo, double hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

/* Inverting a rectangle of the finished frame: in its memory when the CPU
 * can reach it (pixman, shared memory), else with GL. */
static GLuint invert_program;
static EGLContext invert_program_ctx;

static bool
invert_cpu(struct wlr_buffer *buffer, const struct wlr_box *r)
{
	void *data;
	uint32_t format;
	size_t stride;

	if (!wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ | WLR_BUFFER_DATA_PTR_ACCESS_WRITE,
					      &data, &format, &stride)) {
		return false;
	}
	bool ok = format == DRM_FORMAT_XRGB8888 || format == DRM_FORMAT_ARGB8888 || format == DRM_FORMAT_XBGR8888 ||
		  format == DRM_FORMAT_ABGR8888;
	if (ok) {
		for (int y = r->y; y < r->y + r->height; y++) {
			uint32_t *row = (uint32_t *) ((uint8_t *) data + (size_t) y * stride);
			for (int x = r->x; x < r->x + r->width; x++) {
				row[x] ^= 0x00ffffffu;
			}
		}
	}
	wlr_buffer_end_data_ptr_access(buffer);
	return ok;
}

static GLuint
compile(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	GLint ok = 0;
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		glDeleteShader(s);
		return 0;
	}
	return s;
}

static bool
invert_gl(struct wlr_renderer *renderer, struct wlr_buffer *buffer, const struct wlr_box *r)
{
	if (!wlr_renderer_is_gles2(renderer)) {
		return false;
	}
	struct wlr_egl *egl = wlr_gles2_renderer_get_egl(renderer);
	EGLDisplay dpy = wlr_egl_get_display(egl);
	EGLContext ctx = wlr_egl_get_context(egl);
	EGLDisplay prev_dpy = eglGetCurrentDisplay();
	EGLContext prev_ctx = eglGetCurrentContext();
	EGLSurface prev_draw = eglGetCurrentSurface(EGL_DRAW), prev_read = eglGetCurrentSurface(EGL_READ);

	if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
		return false;
	}
	GLuint fbo = wlr_gles2_renderer_get_buffer_fbo(renderer, buffer);
	bool ok = fbo != 0;

	if (ok && (!invert_program || invert_program_ctx != ctx)) {
		GLuint vs = compile(GL_VERTEX_SHADER, "attribute vec2 pos;\n"
						      "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n");
		GLuint fs = compile(GL_FRAGMENT_SHADER, "precision mediump float;\n"
							"void main() { gl_FragColor = vec4(1.0); }\n");
		GLint linked = 0;
		invert_program = vs && fs ? glCreateProgram() : 0;
		if (invert_program) {
			glAttachShader(invert_program, vs);
			glAttachShader(invert_program, fs);
			glBindAttribLocation(invert_program, 0, "pos");
			glLinkProgram(invert_program);
			glGetProgramiv(invert_program, GL_LINK_STATUS, &linked);
			if (!linked) {
				glDeleteProgram(invert_program);
				invert_program = 0;
			}
		}
		if (vs) {
			glDeleteShader(vs);
		}
		if (fs) {
			glDeleteShader(fs);
		}
		invert_program_ctx = ctx;
		ok = invert_program != 0;
	}

	if (ok) {
		static const GLfloat quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
		glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glViewport(0, 0, buffer->width, buffer->height);
		/* wlroots' frames are top row first in their framebuffers */
		glEnable(GL_SCISSOR_TEST);
		glScissor(r->x, r->y, r->width, r->height);
		glEnable(GL_BLEND);
		/* white, blended as 1 - destination: the colours inverted, alpha kept */
		glBlendFuncSeparate(GL_ONE_MINUS_DST_COLOR, GL_ZERO, GL_ZERO, GL_ONE);
		glUseProgram(invert_program);
		glBindBuffer(GL_ARRAY_BUFFER, 0);
		glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
		glEnableVertexAttribArray(0);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		glDisableVertexAttribArray(0);
		glUseProgram(0);
		glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		glDisable(GL_BLEND);
		glDisable(GL_SCISSOR_TEST);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		/* done before the frame is shown, whatever sync the commit uses */
		glFinish();
	}

	if (prev_ctx != EGL_NO_CONTEXT) {
		eglMakeCurrent(prev_dpy, prev_draw, prev_read, prev_ctx);
	} else {
		eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	}
	return ok;
}

static void
invert_rect(struct wlr_renderer *renderer, struct wlr_buffer *buffer, const struct wlr_box *r)
{
	static bool warned;
	if (r->width <= 0 || r->height <= 0) {
		return;
	}
	if (!invert_cpu(buffer, r) && !invert_gl(renderer, buffer, r) && !warned) {
		warned = true;
		wlr_log(WLR_ERROR, "magnifier: this renderer cannot invert colours");
	}
}

static void
draw_scaled(struct wlr_render_pass *pass, struct wlr_texture *tex, double sx, double sy, double sw, double sh,
	    const struct wlr_box *dst, bool smooth)
{
	wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
						  .texture = tex,
						  .src_box = {sx, sy, sw, sh},
						  .dst_box = *dst,
						  .filter_mode = smooth ? WLR_SCALE_FILTER_BILINEAR : WLR_SCALE_FILTER_NEAREST,
						  .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
					  });
}

static void
draw_border(struct wlr_render_pass *pass, const struct wlr_box *b, int t)
{
	const struct wlr_render_color c = {0.0f, 0.47f, 0.84f, 1.0f}; /* the accent's blue */
	struct wlr_box edges[4] = {
		{b->x - t, b->y - t, b->width + 2 * t, t},
		{b->x - t, b->y + b->height, b->width + 2 * t, t},
		{b->x - t, b->y, t, b->height},
		{b->x + b->width, b->y, t, b->height},
	};
	for (int i = 0; i < 4; i++) {
		wlr_render_pass_add_rect(pass, &(struct wlr_render_rect_options){.box = edges[i], .color = c});
	}
}

static void
cursor_lock(struct cg_output *output, bool want)
{
	if (output->mag_cursor_locked != want) {
		wlr_output_lock_software_cursors(output->wlr_output, want);
		output->mag_cursor_locked = want;
	}
}

void
magnifier_output_destroy(struct cg_output *output)
{
	cursor_lock(output, false);
	if (output->mag_swapchain) {
		wlr_swapchain_destroy(output->mag_swapchain);
		output->mag_swapchain = NULL;
	}
}

bool
magnifier_render_output(struct cg_output *output)
{
	struct cg_server *server = output->server;
	const struct cg_magnifier *m = &server->magnifier;
	struct wlr_output *wo = output->wlr_output;

	if (!magnifier_active(server) || !output->scene_output) {
		if (output->mag_was_active) {
			/* the frames it drew are not the scene's: all of it again */
			output->mag_was_active = false;
			cursor_lock(output, false);
			wlr_damage_ring_add_whole(&output->scene_output->damage_ring);
		}
		return false;
	}

	struct wlr_box ob;
	wlr_output_layout_get_box(server->output_layout, wo, &ob);
	if (wlr_box_empty(&ob) || wo->width <= 0 || wo->height <= 0) {
		return false;
	}

	/* the whole output under a magnified pointer: drawn into the frame, scaled with it */
	cursor_lock(output, m->mode == CG_MAGNIFIER_FULL || m->mode == CG_MAGNIFIER_LENS);
	output->mag_was_active = true;

	struct wlr_output_state state;
	wlr_output_state_init(&state);
	if (!wlr_output_configure_primary_swapchain(wo, &state, &wo->swapchain)) {
		wlr_output_state_finish(&state);
		return false;
	}
	if (output->mag_swapchain &&
	    (output->mag_swapchain->width != wo->swapchain->width ||
	     output->mag_swapchain->height != wo->swapchain->height)) {
		wlr_swapchain_destroy(output->mag_swapchain);
		output->mag_swapchain = NULL;
	}
	if (!output->mag_swapchain) {
		output->mag_swapchain = wlr_swapchain_create(server->allocator, wo->swapchain->width,
							     wo->swapchain->height, &wo->swapchain->format);
		if (!output->mag_swapchain) {
			wlr_output_state_finish(&state);
			return false;
		}
	}

	/* the scene, all of it, into a buffer of our own */
	wlr_damage_ring_add_whole(&output->scene_output->damage_ring);
	struct wlr_scene_output_state_options opts = {.swapchain = output->mag_swapchain};
	if (!wlr_scene_output_build_state(output->scene_output, &state, &opts) ||
	    !(state.committed & WLR_OUTPUT_STATE_BUFFER) || !state.buffer) {
		wlr_output_state_finish(&state);
		return false;
	}

	struct wlr_buffer *scene_buf = wlr_buffer_lock(state.buffer);
	struct wlr_texture *tex = wlr_texture_from_buffer(server->renderer, scene_buf);
	struct wlr_buffer *dst = tex ? wlr_swapchain_acquire(wo->swapchain, NULL) : NULL;
	struct wlr_render_pass *pass = dst ? wlr_renderer_begin_buffer_pass(server->renderer, dst, NULL) : NULL;
	if (!pass) {
		if (dst) {
			wlr_buffer_unlock(dst);
		}
		if (tex) {
			wlr_texture_destroy(tex);
		}
		wlr_buffer_unlock(scene_buf);
		wlr_output_state_finish(&state);
		return false;
	}

	double W = dst->width, H = dst->height, z = m->zoom / 100.0;
	double scale = wo->scale > 0 ? wo->scale : 1.0;
	struct wlr_cursor *cursor = server->seat->cursor;
	double px = clampd((cursor->x - ob.x) * scale, 0, W), py = clampd((cursor->y - ob.y) * scale, 0, H);
	/* the output's top left in the controller's coordinates */
	double dx, dy;
	given_origin(server, &dx, &dy);
	double gx = ob.x - dx, gy = ob.y - dy;
	struct wlr_box whole = {0, 0, (int) W, (int) H};
	struct wlr_box inverted[1 + CG_MAG_MAX_WINDOWS * CG_MAG_WINDOW_CLIPS];
	int n_inverted = 0;

	if (m->mode == CG_MAGNIFIER_FULL) {
		double sw = W / z, sh = H / z, sx, sy;
		if (m->origin_given) {
			sx = (m->origin_x - gx) * scale;
			sy = (m->origin_y - gy) * scale;
		} else {
			/* the point under the pointer stays under the pointer */
			sx = px - px / z;
			sy = py - py / z;
#ifdef SG_MUTANT_MAGNIFY_NO_FOLLOW
			sx = sy = 0;
#endif
		}
		sx = clampd(sx, 0, W - sw);
		sy = clampd(sy, 0, H - sh);
		draw_scaled(pass, tex, sx, sy, sw, sh, &whole, m->smooth);
		if (m->invert) {
			inverted[n_inverted++] = whole;
		}
	} else if (m->mode == CG_MAGNIFIER_OFF) {
		draw_scaled(pass, tex, 0, 0, W, H, &whole, false);
	} else {
		draw_scaled(pass, tex, 0, 0, W, H, &whole, false);

		struct wlr_box view;
		double cx = px, cy = py;
		if (m->mode == CG_MAGNIFIER_LENS) {
			int lw = (int) fmin(m->lens_w * scale, W), lh = (int) fmin(m->lens_h * scale, H);
			view = (struct wlr_box){(int) clampd(px - lw / 2.0, 0, W - lw), (int) clampd(py - lh / 2.0, 0, H - lh),
						lw, lh};
		} else {
			struct wlr_box dock = {(int) lround((m->dock.x - gx) * scale), (int) lround((m->dock.y - gy) * scale),
					       (int) lround(m->dock.width * scale), (int) lround(m->dock.height * scale)};
			if (!wlr_box_intersection(&view, &dock, &whole)) {
				view = (struct wlr_box){0};
			}
			if (m->centre_given) {
				cx = clampd((m->centre_x - gx) * scale, 0, W);
				cy = clampd((m->centre_y - gy) * scale, 0, H);
			}
		}
		if (!wlr_box_empty(&view)) {
			double sw = view.width / z, sh = view.height / z;
			double sx = clampd(cx - sw / 2, 0, W - sw), sy = clampd(cy - sh / 2, 0, H - sh);
			draw_scaled(pass, tex, sx, sy, sw, sh, &view, m->smooth);
			if (m->mode == CG_MAGNIFIER_LENS) {
				draw_border(pass, &view, (int) fmax(1, lround(2 * scale)));
			}
		}
		if (m->invert && !wlr_box_empty(&view)) {
			inverted[n_inverted++] = view;
		}
	}

	/* magnifier controls (MagSetWindowSource): over everything else, each
	 * through the parts of its client area nothing covers */
	struct cg_mag_window *mw;
	pixman_region32_t covered;
	covering(server, dx, dy, &covered);
	wl_list_for_each (mw, &m->windows, link) {
		double ddx = (mw->dst.x - gx) * scale, ddy = (mw->dst.y - gy) * scale;
		double ddw = mw->dst.width * scale, ddh = mw->dst.height * scale;
		double fx = mw->sw / ddw, fy = mw->sh / ddh; /* source pixels per output pixel */
		/* its uncovered parts: the controller's clip (Wine's windows) less what is above the desktop */
		pixman_region32_t seen;
		pixman_region32_init(&seen);
		for (int i = 0; i < mw->n_clip; i++) {
			const struct wlr_box *c = &mw->clip[i];
#ifdef SG_MUTANT_MAGNIFY_NO_CLIP
			c = &mw->dst;
#endif
			pixman_region32_union_rect(&seen, &seen, c->x, c->y, c->width, c->height);
		}
		pixman_region32_subtract(&seen, &seen, &covered);
		int n_rects = 0;
		const pixman_box32_t *rects = pixman_region32_rectangles(&seen, &n_rects);
		for (int i = 0; i < n_rects; i++) {
			const struct wlr_box cbox = {rects[i].x1, rects[i].y1, rects[i].x2 - rects[i].x1, rects[i].y2 - rects[i].y1};
			const struct wlr_box *c = &cbox;
			struct wlr_box piece = {(int) lround((c->x - gx) * scale), (int) lround((c->y - gy) * scale),
						(int) lround(c->width * scale), (int) lround(c->height * scale)};
			if (!wlr_box_intersection(&piece, &piece, &whole)) {
				continue;
			}
			double psx = (mw->sx - gx) * scale + (piece.x - ddx) * fx * scale;
			double psy = (mw->sy - gy) * scale + (piece.y - ddy) * fy * scale;
			double psw = piece.width * fx * scale, psh = piece.height * fy * scale;
			/* what of it is off this output's picture is not drawn here */
			if (psx < 0 || psy < 0 || psx + psw > W + 0.01 || psy + psh > H + 0.01) {
				double cx0 = fmax(psx, 0), cy0 = fmax(psy, 0), cx1 = fmin(psx + psw, W), cy1 = fmin(psy + psh, H);
				if (cx1 <= cx0 || cy1 <= cy0) {
					continue;
				}
				struct wlr_box sub = {piece.x + (int) lround((cx0 - psx) / (fx * scale)),
						      piece.y + (int) lround((cy0 - psy) / (fy * scale)),
						      (int) lround((cx1 - cx0) / (fx * scale)), (int) lround((cy1 - cy0) / (fy * scale))};
				piece = sub;
				psx = cx0;
				psy = cy0;
				psw = cx1 - cx0;
				psh = cy1 - cy0;
				if (wlr_box_empty(&piece)) {
					continue;
				}
			}
			draw_scaled(pass, tex, psx, psy, psw, psh, &piece, m->smooth);
			if (mw->invert && n_inverted < (int) (sizeof(inverted) / sizeof(inverted[0]))) {
				inverted[n_inverted++] = piece;
			}
		}
		pixman_region32_fini(&seen);
	}
	pixman_region32_fini(&covered);

	bool ok = wlr_render_pass_submit(pass);
#ifdef SG_MUTANT_MAGNIFY_NO_INVERT
	n_inverted = 0; /* the colours left as they are */
#endif
	for (int i = 0; ok && i < n_inverted; i++) {
		invert_rect(server->renderer, dst, &inverted[i]);
	}

	wlr_texture_destroy(tex);
	wlr_buffer_unlock(scene_buf);
	if (ok) {
		wlr_output_state_set_buffer(&state, dst);
		/* the whole frame is new */
		state.committed &= ~WLR_OUTPUT_STATE_DAMAGE;
		ok = wlr_output_commit_state(wo, &state);
	}
	wlr_buffer_unlock(dst);
	wlr_output_state_finish(&state);
	return ok;
}
