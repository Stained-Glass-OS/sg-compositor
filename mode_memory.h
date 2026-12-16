#ifndef SG_MODE_MEMORY_H
#define SG_MODE_MEMORY_H

/* sg-compositor: each monitor's mode as the person last set it, kept for the
 * session and put back the moment that monitor returns -- as Windows keeps a
 * monitor's mode and applies it on reconnect. A monitor that powers down
 * (DPMS, its own power button) comes back as a new output; it used to start
 * at its fastest mode and only later went back to the kept one, so a monitor
 * whose fastest mode does not hold on its link (David's 165 Hz Optix AG32C
 * on NVIDIA, 2026-11-18) flickered every morning. */

#include <stdbool.h>

struct sg_mode {
	int width, height;
	int refresh; /* mHz; 0 = any */
};

/* the monitor, not its port: make/model/serial, else the output's name */
void sg_mode_key(char *key, int size, const char *make, const char *model, const char *serial, const char *name);

void sg_mode_remember(const char *key, struct sg_mode mode);
bool sg_mode_recall(const char *key, struct sg_mode *mode);
void sg_mode_forget_all(void);

/* index in modes[] of the one that matches want (same size, refresh within
 * 0.5 Hz, or any refresh when want.refresh is 0), the closest refresh
 * winning; -1 when none does */
int sg_mode_pick(const struct sg_mode *modes, int count, struct sg_mode want);

/* sg-compositor: where each monitor of a set of them was, as the person (or
 * Settings) last had that set this session -- Windows keeps a layout per set
 * of displays (its "topology") and puts it back the moment that set is
 * connected again, whatever is on the screen. A monitor that went away and
 * came back (DisplayPort drops on sleep, GitHub #49) was placed beside the
 * others by wlroots; the session put the kept layout back by asking the
 * compositor, which refuses everyone but the lock screen while locked, and
 * nothing asked again. SET is the sorted keys of the connected monitors. */
#define SG_LAYOUT_OUTPUTS 8
struct sg_layout {
	int count;
	char key[SG_LAYOUT_OUTPUTS][256];
	int x[SG_LAYOUT_OUTPUTS], y[SG_LAYOUT_OUTPUTS];
	bool enabled[SG_LAYOUT_OUTPUTS];
};

void sg_layout_remember(const char *set, const struct sg_layout *layout);
bool sg_layout_recall(const char *set, struct sg_layout *layout);

#endif
