/*
 * drmfault -- a display driver that goes wrong, for recover-gate.sh.
 *
 *   LD_PRELOAD=drmfault.so SG_DRMFAULT=FILE SG_DRMFAULT_LOG=LOG sg-compositor ...
 *
 * It stands between wlroots and libdrm in the gate's own compositor. It is
 * built by the gate, is in no package, and the compositor has no switch for
 * any of this. FILE holds what the driver does from now on (read at every
 * commit; each change starts it afresh):
 *
 *   (empty)   nothing wrong
 *   lose      the next frame is taken, but its completion never arrives
 *   lose-all  every one from now on
 *   modeset   EINVAL for everything until the output has been turned off and
 *             on again: NVIDIA's driver after a "Flip event timeout"
 *   refuse    EINVAL for everything
 *   slow MS   every commit takes MS longer
 *
 * LOG gets a line per real commit: the time (ms, monotonic), taken, refused
 * or lost, whether the output is on, whether a mode may be set, and the
 * colours in the middle of the picture given to the display and near its top
 * left corner.
 *
 * Copyright (C) 2026 Stained Glass OS contributors
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

static char what[64];
static int lost, been_off, cured;
static int active = -1; /* of the request being built; -1: not in it */

static struct {
	uint32_t id;
	char name[DRM_PROP_NAME_LEN];
} props[256];
static int n_props, drm_fd = -1;
static uint32_t fb_ids[32];
static int n_fb_ids;

static void *
real(const char *name)
{
	void *p = dlsym(RTLD_NEXT, name);
	if (!p) {
		abort();
	}
	return p;
}

static const char *
prop_name(uint32_t id)
{
	for (int i = 0; i < n_props; i++) {
		if (props[i].id == id) {
			return props[i].name;
		}
	}
	drmModePropertyRes *p = drm_fd >= 0 ? drmModeGetProperty(drm_fd, id) : NULL;
	if (!p || n_props == 256) {
		return "";
	}
	props[n_props].id = id;
	memcpy(props[n_props].name, p->name, DRM_PROP_NAME_LEN);
	drmModeFreeProperty(p);
	return props[n_props++].name;
}

int
drmSetClientCap(int fd, uint64_t cap, uint64_t value)
{
	drm_fd = fd;
	return ((int (*)(int, uint64_t, uint64_t)) real("drmSetClientCap"))(fd, cap, value);
}

drmModeAtomicReqPtr
drmModeAtomicAlloc(void)
{
	active = -1;

	n_fb_ids = 0;
	return ((drmModeAtomicReqPtr(*)(void)) real("drmModeAtomicAlloc"))();
}

int
drmModeAtomicAddProperty(drmModeAtomicReqPtr req, uint32_t object, uint32_t prop, uint64_t value)
{
	const char *name = prop_name(prop);
	if (!strcmp(name, "ACTIVE")) {
		active = value != 0;
	} else if (!strcmp(name, "FB_ID") && value && n_fb_ids < 32) {
		fb_ids[n_fb_ids++] = (uint32_t) value;
	}
	return ((int (*)(drmModeAtomicReqPtr, uint32_t, uint32_t, uint64_t)) real("drmModeAtomicAddProperty"))(
		req, object, prop, value);
}

/* the middle of the picture (not the pointer's) and a tenth in from its top left; a dumb buffer: WLR_RENDERER=pixman */
static void
colours(int fd, char *out, char *corner, size_t size)
{
	snprintf(out, size, "-");
	snprintf(corner, size, "-");
	for (int i = 0; i < n_fb_ids; i++) {
		drmModeFB2 *f = drmModeGetFB2(fd, fb_ids[i]);
		if (!f) {
			continue;
		}
		if (f->width >= 640 && f->handles[0]) {
			struct drm_mode_map_dumb map = {.handle = f->handles[0]};
			size_t len = (size_t) f->pitches[0] * f->height;
			if (!drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map)) {
				uint8_t *p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, (off_t) map.offset);
				if (p != MAP_FAILED) {
					uint32_t px;
					memcpy(&px, p + (size_t) f->pitches[0] * (f->height / 2) + 4 * (f->width / 2), 4);
					snprintf(out, size, "%06x", px & 0xffffff);
					memcpy(&px, p + (size_t) f->pitches[0] * (f->height / 10) + 4 * (f->width / 10), 4);
					snprintf(corner, size, "%06x", px & 0xffffff);
					munmap(p, len);
				}
			}
		}
		for (int h = 0; h < 4; h++) {
			if (f->handles[h] && (h == 0 || f->handles[h] != f->handles[h - 1])) {
				drmCloseBufferHandle(fd, f->handles[h]);
			}
		}
		drmModeFreeFB2(f);
	}
}

int
drmModeAtomicCommit(int fd, drmModeAtomicReqPtr req, uint32_t flags, void *user_data)
{
	int (*commit)(int, drmModeAtomicReqPtr, uint32_t, void *) = real("drmModeAtomicCommit");
	bool test = flags & DRM_MODE_ATOMIC_TEST_ONLY, lose = false;
	const char *path = getenv("SG_DRMFAULT"), *log = getenv("SG_DRMFAULT_LOG");
	char now[64] = "", px[16], corner[16];
	int ret;

	FILE *f = path ? fopen(path, "r") : NULL;
	if (f) {
		if (!fgets(now, sizeof(now), f)) {
			now[0] = 0;
		}
		fclose(f);
		now[strcspn(now, "\n")] = 0;
	}
	if (strcmp(now, what)) {
		strcpy(what, now);
		lost = been_off = cured = 0;
	}

	bool refuse = !strcmp(what, "refuse");
	if (!strcmp(what, "modeset") && !cured) {
		if (active == 0 && (flags & DRM_MODE_ATOMIC_ALLOW_MODESET)) {
			been_off |= !test;
		} else if (active == 1 && been_off && (flags & DRM_MODE_ATOMIC_ALLOW_MODESET)) {
			cured = !test;
		} else {
			refuse = true;
		}
	}
	if (!test && (flags & DRM_MODE_PAGE_FLIP_EVENT) &&
	    ((!strcmp(what, "lose") && !lost) || !strcmp(what, "lose-all"))) {
		lose = true;
		lost = 1;
	}
	if (!test && !strncmp(what, "slow ", 5)) {
		usleep((useconds_t) atoi(what + 5) * 1000);
	}
	if (refuse) {
		ret = -EINVAL;
		errno = EINVAL;
	} else {
		ret = commit(fd, req, lose ? flags & ~DRM_MODE_PAGE_FLIP_EVENT : flags, user_data);
	}
	if (!test && log) {
		int err = errno;
		struct timespec t;
		clock_gettime(CLOCK_MONOTONIC, &t);
		colours(fd, px, corner, sizeof(px));
		if ((f = fopen(log, "a"))) {
			fprintf(f, "%lld %s active=%d modeset=%d colour=%s corner=%s\n",
				(long long) t.tv_sec * 1000 + t.tv_nsec / 1000000, ret ? "refused" : lose ? "lost" : "taken",
				active, !!(flags & DRM_MODE_ATOMIC_ALLOW_MODESET), px, corner);
			fclose(f);
		}
		errno = err;
	}
	return ret;
}
