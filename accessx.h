/* sg-compositor: the keyboard's accessibility features (Sticky Keys, Filter
 * Keys, Toggle Keys' shortcut and tones, the features' shortcut keys), for
 * every program -- Windows' are in its input stack, below the programs; here
 * the compositor is. See accessx.c. */
#ifndef CG_ACCESSX_H
#define CG_ACCESSX_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_keyboard.h>
#include <xkbcommon/xkbcommon.h>

struct cg_seat;

/* Windows' settings, as SPI_GETSTICKYKEYS & co. have them (input.conf) */
struct accessx_conf {
	unsigned sticky;                                   /* STICKYKEYS.dwFlags */
	unsigned filter, filter_wait, filter_delay, filter_repeat, filter_bounce; /* FILTERKEYS */
	unsigned toggle;                                   /* TOGGLEKEYS.dwFlags */
	unsigned mouse, mouse_max, mouse_time;             /* MOUSEKEYS: dwFlags, iMaxSpeed, iTimeToMaxSpeed */
};

void accessx_set_conf(struct cg_seat *seat, const struct accessx_conf *conf);
const struct accessx_conf *accessx_get_conf(void);

/* A key on its way to the focused client: true when accessx took it (sent,
 * held, dropped or sent with more), false for the normal path. */
bool accessx_key(struct cg_seat *seat, struct wlr_keyboard *keyboard, uint32_t time_msec, uint32_t keycode,
		 uint32_t state, const xkb_keysym_t *syms, int nsyms);

/* the modifiers the client is told: the keyboard's, with the latched and locked ones */
void accessx_notify_modifiers(struct cg_seat *seat, struct wlr_keyboard *keyboard);

/* the repeat a held key gets: Filter Keys' own while it is on (delay 0: none) */
bool accessx_repeat(int *rate, int *delay);

/* seat.c: Mouse Keys move the pointer and press its buttons as a mouse would */
void seat_accessx_move(struct cg_seat *seat, uint32_t time_msec, double dx, double dy);
void seat_accessx_button(struct cg_seat *seat, uint32_t time_msec, uint32_t button, uint32_t state);

#endif
