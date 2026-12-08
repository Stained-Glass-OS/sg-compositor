/*
 * sg-compositor: the volume indicator.
 *
 * Windows 10 shows the volume when the volume keys change it: a small dark
 * box at the top left of the screen -- the level as a number, a vertical bar
 * in the accent colour with its thumb, the speaker (crossed out when muted)
 * -- for a moment after the last key, on every monitor, at its scale. The volume keys are
 * the compositor's (seat.c runs sg-settingsctl for them), so the indicator is
 * drawn here: over every window, full-screen ones too, Windows' and Linux
 * programs' alike; under a lock screen or secure prompt, and not shown while
 * one is up (GitHub #29).
 *
 * The accent is the one Settings keeps for Linux programs (sg-settingsctl
 * look: ~/.config/stained-glass/settings.json, "look": {"accent": "rrggbb"}),
 * else Stained Glass purple.
 *
 * Copyright (C) 2026 David Hamner and the Stained Glass OS contributors
 * SPDX-License-Identifier: MIT
 */
#define _POSIX_C_SOURCE 200809L
#include "osd.h"

#include <drm_fourcc.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>

#include "output.h"
#include "server.h"

/* the box, in the layout's (logical) pixels, as Windows 10's at 100% */
#define OSD_W 48
#define OSD_H 164
#define OSD_X 56 /* from the monitor's left */
#define OSD_Y 60 /* and top */
#define OSD_MS 2500 /* shown this long after the last change */

#define BG 0xff1f1f1fu
#define TEXT 0xffffffffu
#define TRACK 0xff8a8a8au
#define DEFAULT_ACCENT 0x7030c0u

struct pixels {
	struct wlr_buffer base;
	uint32_t *data;
	size_t stride;
	int w, h;
};

static struct cg_server *g_server;
static struct wlr_scene_tree *g_tree;
static struct wl_event_source *g_timer;

/* ---- the buffer ----------------------------------------------------------- */

static void
pixels_destroy(struct wlr_buffer *buffer)
{
	struct pixels *p = wl_container_of(buffer, p, base);
	free(p->data);
	free(p);
}

static bool
pixels_begin(struct wlr_buffer *buffer, uint32_t flags, void **data, uint32_t *format, size_t *stride)
{
	struct pixels *p = wl_container_of(buffer, p, base);
	if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE) {
		return false;
	}
	*data = p->data;
	*format = DRM_FORMAT_ARGB8888;
	*stride = p->stride;
	return true;
}

static void
pixels_end(struct wlr_buffer *buffer)
{
	(void) buffer;
}

static const struct wlr_buffer_impl pixels_impl = {
	.destroy = pixels_destroy,
	.begin_data_ptr_access = pixels_begin,
	.end_data_ptr_access = pixels_end,
};

/* color over what is there, by coverage 0..255 (all opaque) */
static void
blend(struct pixels *p, int x, int y, uint32_t color, unsigned cover)
{
	if (x < 0 || x >= p->w || y < 0 || y >= p->h || !cover) {
		return;
	}
	if (cover > 255) {
		cover = 255;
	}
	uint32_t bg = p->data[y * p->w + x], out = 0xff000000u;
	for (int s = 0; s < 24; s += 8) {
		unsigned a = (color >> s) & 0xff, b = (bg >> s) & 0xff;
		out |= ((a * cover + b * (255 - cover)) / 255) << s;
	}
	p->data[y * p->w + x] = out;
}

/* ---- shapes, in logical pixels, smoothed (4x4 samples a pixel) ------------- */

enum shape_kind { SH_RECT, SH_PILL, SH_CONE, SH_ARC, SH_CROSS };

struct shape {
	enum shape_kind kind;
	double x0, y0, x1, y1; /* its box */
	double r, w;           /* a pill's radius; an arc's radius and width */
};

static bool
inside(const struct shape *sh, double x, double y)
{
	if (x < sh->x0 || x > sh->x1 || y < sh->y0 || y > sh->y1) {
		return false;
	}
	switch (sh->kind) {
	case SH_RECT:
		return true;
	case SH_PILL: {
		double cx = x < sh->x0 + sh->r ? sh->x0 + sh->r : x > sh->x1 - sh->r ? sh->x1 - sh->r : x;
		double cy = y < sh->y0 + sh->r ? sh->y0 + sh->r : y > sh->y1 - sh->r ? sh->y1 - sh->r : y;
		return (x - cx) * (x - cx) + (y - cy) * (y - cy) <= sh->r * sh->r;
	}
	case SH_CONE: {
		/* the speaker's cone: narrow at its left (a third of its height), full at its right */
		double h = sh->y1 - sh->y0, t = (x - sh->x0) / (sh->x1 - sh->x0);
		double half = h / 6 + t * (h / 2 - h / 6), mid = (sh->y0 + sh->y1) / 2;
		return y >= mid - half && y <= mid + half;
	}
	case SH_ARC: {
		/* a sound wave: a ring's right part, about the box's left middle */
		double cx = sh->x0, cy = (sh->y0 + sh->y1) / 2, dx = x - cx, dy = y - cy;
		double d = sqrt(dx * dx + dy * dy);
		return dx > 0 && fabs(d - sh->r) <= sh->w / 2 && fabs(dy) <= dx * 1.3;
	}
	case SH_CROSS: {
		double cx = (sh->x0 + sh->x1) / 2, cy = (sh->y0 + sh->y1) / 2;
		double dx = x - cx, dy = y - cy;
		return fabs(dx - dy) <= sh->w * 0.7071 || fabs(dx + dy) <= sh->w * 0.7071;
	}
	}
	return false;
}

static void
paint(struct pixels *p, double s, const struct shape *sh, uint32_t color)
{
	int px0 = (int) floor(sh->x0 * s), py0 = (int) floor(sh->y0 * s);
	int px1 = (int) ceil(sh->x1 * s), py1 = (int) ceil(sh->y1 * s);
	for (int y = py0; y < py1; y++) {
		for (int x = px0; x < px1; x++) {
			unsigned n = 0;
			for (int j = 0; j < 4; j++) {
				for (int i = 0; i < 4; i++) {
					n += inside(sh, (x + (i + 0.5) / 4) / s, (y + (j + 0.5) / 4) / s);
				}
			}
			blend(p, x, y, color, n * 255 / 16);
		}
	}
}

/* ---- the number ------------------------------------------------------------ */

static FT_Library ft;
static FT_Face face;
static bool ft_tried;

static bool
font_ready(void)
{
	static const char *fonts[] = {
		"/usr/share/fonts/opentype/inter/Inter-Regular.otf",
		"/usr/share/fonts/truetype/inter/Inter-Regular.ttf",
		"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
		NULL,
	};
	if (face || ft_tried) {
		return face != NULL;
	}
	ft_tried = true;
	if (FT_Init_FreeType(&ft)) {
		return false;
	}
	for (int i = 0; fonts[i]; i++) {
		if (!FT_New_Face(ft, fonts[i], 0, &face)) {
			return true;
		}
	}
	face = NULL;
	return false;
}

/* digits only: centred on cx, on the baseline */
static void
draw_number(struct pixels *p, int cx, int baseline, int px, const char *s)
{
	int w = 0, x;
	if (!font_ready()) {
		return;
	}
	FT_Set_Pixel_Sizes(face, 0, px);
	for (const char *c = s; *c; c++) {
		if (!FT_Load_Char(face, (unsigned char) *c, FT_LOAD_DEFAULT)) {
			w += face->glyph->advance.x >> 6;
		}
	}
	x = cx - w / 2;
	for (const char *c = s; *c; c++) {
		if (FT_Load_Char(face, (unsigned char) *c, FT_LOAD_RENDER)) {
			continue;
		}
		FT_GlyphSlot g = face->glyph;
		for (unsigned r = 0; r < g->bitmap.rows; r++) {
			for (unsigned k = 0; k < g->bitmap.width; k++) {
				blend(p, x + g->bitmap_left + (int) k, baseline - g->bitmap_top + (int) r, TEXT,
				      g->bitmap.buffer[r * g->bitmap.pitch + k]);
			}
		}
		x += g->advance.x >> 6;
	}
}

/* ---- the accent ------------------------------------------------------------- */

static uint32_t
accent(void)
{
	char path[512], buf[8192];
	const char *cfg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
	uint32_t color = DEFAULT_ACCENT;
	size_t n;
	FILE *f;

	if (cfg && *cfg) {
		snprintf(path, sizeof(path), "%s/stained-glass/settings.json", cfg);
	} else if (home) {
		snprintf(path, sizeof(path), "%s/.config/stained-glass/settings.json", home);
	} else {
		return 0xff000000u | color;
	}
	if ((f = fopen(path, "r"))) {
		n = fread(buf, 1, sizeof(buf) - 1, f);
		buf[n] = 0;
		fclose(f);
		/* "look": {"mode": "dark", "accent": "rrggbb"} -- the accent inside "look" */
		char *look = strstr(buf, "\"look\""), *a = look ? strstr(look, "\"accent\"") : NULL, *end;
		char *close = look ? strchr(look, '}') : NULL;
		if (a && (!close || a < close) && (a = strchr(a + 8, '"'))) {
			unsigned long v = strtoul(a + 1, &end, 16);
			if (end == a + 7 && *end == '"') {
				color = (uint32_t) v;
			}
		}
	}
	return 0xff000000u | color;
}

/* ---- the box ---------------------------------------------------------------- */

static struct pixels *
render(double s, int percent, bool muted, uint32_t acc)
{
	struct pixels *p = calloc(1, sizeof(*p));
	if (!p) {
		return NULL;
	}
	p->w = (int) ceil(OSD_W * s);
	p->h = (int) ceil(OSD_H * s);
	p->stride = (size_t) p->w * 4;
	if (!(p->data = malloc(p->stride * p->h))) {
		free(p);
		return NULL;
	}
	for (int i = 0; i < p->w * p->h; i++) {
		p->data[i] = BG;
	}
	wlr_buffer_init(&p->base, &pixels_impl, p->w, p->h);

	char num[8];
	snprintf(num, sizeof(num), "%d", percent);
	draw_number(p, p->w / 2, (int) lround(28 * s), (int) lround(15 * s), num);

	/* the bar: grey above the level, the accent below it, the thumb on it */
	const double cx = OSD_W / 2.0, top = 42, bottom = 122;
	double level = bottom - (bottom - top) * percent / 100.0;
	paint(p, s, &(struct shape) {SH_RECT, cx - 1, top, cx + 1, level, 0, 0}, TRACK);
	paint(p, s, &(struct shape) {SH_RECT, cx - 1, level, cx + 1, bottom, 0, 0}, acc);
	paint(p, s, &(struct shape) {SH_PILL, cx - 8, level - 4, cx + 8, level + 4, 4, 0}, acc);

	/* the speaker, its waves for the level (one to three), or a cross when muted */
	const double sy = 144;
	paint(p, s, &(struct shape) {SH_RECT, 14, sy - 3, 18, sy + 3, 0, 0}, TEXT);
	paint(p, s, &(struct shape) {SH_CONE, 18, sy - 8, 24, sy + 8, 0, 0}, TEXT);
#ifndef SG_MUTANT_OSD_NO_MUTE_CROSS
	if (muted || percent == 0) {
		paint(p, s, &(struct shape) {SH_CROSS, 27, sy - 4, 35, sy + 4, 0, 1.4}, TEXT);
	} else
#endif
	{
		int waves = percent > 66 ? 3 : percent > 33 ? 2 : 1;
		for (int i = 0; i < waves; i++) {
			double r = 4.5 + 3.5 * i;
			paint(p, s, &(struct shape) {SH_ARC, 24, sy - r, 24 + r + 1, sy + r, r, 1.4}, TEXT);
		}
	}
	return p;
}

static void
clear(void)
{
	struct wlr_scene_node *node, *tmp;
	wl_list_for_each_safe (node, tmp, &g_tree->children, link) {
		wlr_scene_node_destroy(node);
	}
}

static int
hide(void *data)
{
	(void) data;
	if (g_tree) {
		clear();
		wlr_scene_node_set_enabled(&g_tree->node, false);
	}
	return 0;
}

static double
dpi_scale(int width, int height)
{
	int side = width < height ? width : height, q;
#ifdef SG_MUTANT_OSD_NO_DPI
	return 1;
#endif
	if (side <= 0) {
		return 1;
	}
	q = (side * 4 + 540) / 1080;
	q = q < 4 ? 4 : q > 16 ? 16 : q;
	return q * 25 / 100.0;
}

void
osd_volume(int percent, bool muted)
{
	struct cg_server *server = g_server;
	struct cg_output *output;

#ifdef SG_MUTANT_NO_VOLUME_OSD
	return;
#endif
	if (!server || !g_tree) {
		return;
	}
	if (server->lock.locked || server->lock.secure || server->lock.sas) {
		hide(NULL);
		return;
	}
	percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	uint32_t acc = accent();
	clear();
	/* on every monitor, at its own scale */
	wl_list_for_each (output, &server->outputs, link) {
		struct wlr_box box;
		if (!output->wlr_output->enabled) {
			continue;
		}
		wlr_output_layout_get_box(server->output_layout, output->wlr_output, &box);
		if (wlr_box_empty(&box)) {
			continue;
		}
		/* the monitor's own scale (the compositor's) and the Windows side's for it: the
		 * session's rule, the screen's shorter side over 1080 lines to the nearest 25%
		 * (sg-session sg_scale_for, win32u recommended_scale_for_size), as Windows
		 * draws its indicator at the monitor's DPI */
		double k = dpi_scale(output->wlr_output->width, output->wlr_output->height);
		double s = output->wlr_output->scale > 0 ? output->wlr_output->scale : 1;
		struct pixels *p = render(s * k, percent, muted, acc);
		if (!p) {
			continue;
		}
		struct wlr_scene_buffer *sb = wlr_scene_buffer_create(g_tree, &p->base);
		if (sb) {
			wlr_scene_buffer_set_dest_size(sb, (int) lround(OSD_W * k), (int) lround(OSD_H * k));
			wlr_scene_node_set_position(&sb->node, box.x + (int) lround(OSD_X * k), box.y + (int) lround(OSD_Y * k));
		}
		wlr_buffer_drop(&p->base);
	}
	wlr_scene_node_set_enabled(&g_tree->node, true);
	if (g_timer) {
		wl_event_source_timer_update(g_timer, OSD_MS);
	}
}

void
osd_init(struct cg_server *server)
{
	g_server = server;
	g_tree = wlr_scene_tree_create(&server->scene->tree);
	if (g_tree) {
		wlr_scene_node_set_enabled(&g_tree->node, false);
	}
	g_timer = wl_event_loop_add_timer(wl_display_get_event_loop(server->wl_display), hide, NULL);
}
