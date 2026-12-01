/* sg-compositor: the keyboard's accessibility features, for every program.
 *
 * Windows has Sticky Keys, Filter Keys and Toggle Keys in its input stack,
 * below every program; on Stained Glass the compositor sees every key before
 * any program (Windows' through Xwayland, Linux ones directly), so they are
 * here. The settings are Windows' (SPI_GETSTICKYKEYS / FILTERKEYS /
 * TOGGLEKEYS / MOUSEKEYS flags), which Settings writes to Windows and to
 * input.conf (sg-settingsctl input access ...); seat.c reads that file.
 *
 * STICKY KEYS (SKF_STICKYKEYSON). Shift, Ctrl, Alt, the Windows key and
 * AltGr pressed and released on their own stay down for the next key: their
 * release is held back and sent after the next key's release, so programs see
 * Shift down, A, A up, Shift up -- what Windows sends. The same modifier again
 * locks it (SKF_TRISTATE; without it, lets go), a third time lets go. Wayland
 * programs are told the latched and locked modifiers too. As Windows':
 * SKF_AUDIBLEFEEDBACK sounds a modifier latching, locking and letting go
 * (the command's "sticky-latch", "sticky-lock", "sticky-off");
 * SKF_INDICATOR keeps the latched and locked modifiers in
 * $XDG_RUNTIME_DIR/sg-sticky-state ("latched=MASK locked=MASK", Windows'
 * Shift 1, Ctrl 2, Alt 4, Windows key 8, AltGr 16) for the taskbar's
 * indicator; SKF_TWOKEYSOFF turns Sticky Keys off when a modifier is held
 * down while another key is pressed -- someone pressing two keys at once
 * does not need it (the command's "sticky-twokeys": Settings turns it off).
 *
 * FILTER KEYS (FKF_FILTERKEYSON). Bounce Keys: a key pressed again within
 * iBounceMSec of its release is ignored. Slow Keys: a key counts only once
 * held for iWaitMSec (released sooner, it never happened). Repeat Keys:
 * iDelayMSec / iRepeatMSec are the held key's repeat (delay 0: none).
 *
 * TOGGLE KEYS (TKF_TOGGLEKEYSON). Caps Lock, Num Lock and Scroll Lock sound a
 * high tone turning on and a low one turning off.
 *
 * THE SHORTCUT KEYS, while each feature's HOTKEYACTIVE flag is set: Shift
 * five times (Sticky Keys), the right Shift held for 8 seconds (Filter Keys),
 * Num Lock held for 5 seconds (Toggle Keys), Left Alt + Left Shift + Num Lock
 * (Mouse Keys). The compositor does not ask or decide: it runs
 * SG_ACCESSX_COMMAND with "sticky", "filter", "toggle" or "mouse" (sg-session:
 * the session's prompt, sethc.exe, as Windows' asks "Do you want to turn on
 * Sticky Keys?"); the answer comes back as Settings' new input.conf. Tones:
 * the same command with "tone-high" / "tone-low". Never over a lock or a
 * secure prompt.
 */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE /* closefrom */
#include "config.h"

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/input-event-codes.h>
#include <wlr/types/wlr_seat.h>

#include "accessx.h"
#include "seat.h"
#include "server.h"

#define SKF_STICKYKEYSON 0x001
#define SKF_HOTKEYACTIVE 0x004
#define SKF_INDICATOR 0x020
#define SKF_AUDIBLEFEEDBACK 0x040
#define SKF_TRISTATE 0x080
#define SKF_TWOKEYSOFF 0x100
#define FKF_FILTERKEYSON 0x001
#define FKF_HOTKEYACTIVE 0x004
#define TKF_TOGGLEKEYSON 0x001
#define TKF_HOTKEYACTIVE 0x004
#define MKF_MOUSEKEYSON 0x001
#define MKF_HOTKEYACTIVE 0x004
#define MKF_REPLACENUMBERS 0x080

#define FILTER_HOLD_MS 8000
#define TOGGLE_HOLD_MS 5000
#define SHIFT_GAP_MS 1500 /* the five Shifts: each within this of the last */

static struct accessx_conf conf = {.sticky = 510, .filter = 126, .toggle = 62, .mouse = 62};
static struct cg_seat *conf_seat;

const struct accessx_conf *
accessx_get_conf(void)
{
	return &conf;
}

/* ---- the command (the prompt, the tones) ------------------------------------------------------- */
static void
run_command(struct cg_seat *seat, const char *what)
{
	const char *cmd = getenv("SG_ACCESSX_COMMAND");
	pid_t pid;

	if (!cmd || !*cmd || seat->server->lock.locked || seat->server->lock.secure || seat->server->lock.sas) {
		return;
	}
	fprintf(stderr, "sg-compositor: accessx: %s\n", what);
	if ((pid = fork()) < 0) {
		return;
	}
	if (pid == 0) {
		if (fork() == 0) {
			setsid();
			closefrom(3);
			execl("/bin/sh", "sh", "-c", "exec $SG_ACCESSX_COMMAND \"$1\"", "sh", what, (char *) NULL);
			_exit(127);
		}
		_exit(0);
	}
	waitpid(pid, NULL, 0);
}

/* ---- Sticky Keys --------------------------------------------------------------------------------- */
enum { M_NONE, M_LATCHED, M_LOCKED };
static const struct {
	xkb_keysym_t a, b;
	uint32_t mask;
} mods[] = {
	{XKB_KEY_Shift_L, XKB_KEY_Shift_R, WLR_MODIFIER_SHIFT},
	{XKB_KEY_Control_L, XKB_KEY_Control_R, WLR_MODIFIER_CTRL},
	{XKB_KEY_Alt_L, XKB_KEY_Alt_R, WLR_MODIFIER_ALT},
	{XKB_KEY_Super_L, XKB_KEY_Super_R, WLR_MODIFIER_LOGO},
	{XKB_KEY_ISO_Level3_Shift, XKB_KEY_ISO_Level3_Shift, WLR_MODIFIER_MOD5},
};
#define NMODS (sizeof(mods) / sizeof(mods[0]))
static struct {
	int state;
	uint32_t keycode;     /* its key, whose release is held back */
	bool held;            /* physically down now, passed through as ever */
	bool alone;           /* pressed, and nothing else since */
	bool swallow_release; /* its press was taken: so is the release */
	bool unlock;          /* on that release, let go */
} mstate[NMODS];

static int
modifier_of(const xkb_keysym_t *syms, int nsyms)
{
	for (int i = 0; i < nsyms; i++) {
		for (size_t m = 0; m < NMODS; m++) {
			if (syms[i] == mods[m].a || syms[i] == mods[m].b) {
				return (int) m;
			}
		}
	}
	return -1;
}

static uint32_t
sticky_mask(void)
{
	uint32_t mask = 0;
	for (size_t m = 0; m < NMODS; m++) {
		if (mstate[m].state != M_NONE) {
			mask |= mods[m].mask;
		}
	}
	return mask;
}

/* SKF_INDICATOR: what is latched and locked, for the taskbar's indicator */
static void
sticky_publish(void)
{
	static int last = -1;
	const char *dir = getenv("XDG_RUNTIME_DIR");
	char path[512], tmp[520];
	unsigned latched = 0, locked = 0;
	FILE *f;

	if (!(conf.sticky & SKF_INDICATOR) || !dir || !*dir) {
		return;
	}
	for (size_t m = 0; m < NMODS; m++) {
		if (mstate[m].state == M_LATCHED) {
			latched |= 1u << m;
		} else if (mstate[m].state == M_LOCKED) {
			locked |= 1u << m;
		}
	}
	int now = (int) (latched | locked << 8 | ((conf.sticky & SKF_STICKYKEYSON) ? 1u << 16 : 0));
	if (now == last) {
		return;
	}
	last = now;
	snprintf(path, sizeof(path), "%s/sg-sticky-state", dir);
	snprintf(tmp, sizeof(tmp), "%s.new", path);
	if ((f = fopen(tmp, "w"))) {
		fprintf(f, "latched=%u locked=%u on=%d\n", latched, locked, (conf.sticky & SKF_STICKYKEYSON) ? 1 : 0);
		if (fclose(f) == 0) {
			rename(tmp, path);
		}
	}
}

static void
sticky_sound(struct cg_seat *seat, const char *what)
{
#ifndef SG_MUTANT_STICKY_SILENT
	if (conf.sticky & SKF_AUDIBLEFEEDBACK) {
		run_command(seat, what);
	}
#else
	(void)seat;
	(void)what;
#endif
}

void
accessx_notify_modifiers(struct cg_seat *seat, struct wlr_keyboard *keyboard)
{
	struct wlr_keyboard_modifiers m = keyboard->modifiers;
#ifndef SG_MUTANT_STICKY_NO_MODS
	m.depressed |= sticky_mask();
#else
	(void)sticky_mask;
#endif
	sticky_publish();
	wlr_seat_set_keyboard(seat->seat, keyboard);
	wlr_seat_keyboard_notify_modifiers(seat->seat, &m);
}

static void
send_key(struct cg_seat *seat, struct wlr_keyboard *keyboard, uint32_t time, uint32_t keycode, uint32_t state)
{
	wlr_seat_set_keyboard(seat->seat, keyboard);
	wlr_seat_keyboard_notify_key(seat->seat, time, keycode, state);
}

/* every latched (and with ALL, locked) modifier let go */
static void
sticky_release(struct cg_seat *seat, struct wlr_keyboard *keyboard, uint32_t time, bool all)
{
	bool any = false;
	for (size_t m = 0; m < NMODS; m++) {
		if (mstate[m].state == M_LATCHED || (all && mstate[m].state == M_LOCKED)) {
			mstate[m].state = M_NONE;
			mstate[m].unlock = false;
			if (keyboard) {
				send_key(seat, keyboard, time, mstate[m].keycode, WL_KEYBOARD_KEY_STATE_RELEASED);
			}
			any = true;
		}
	}
	if (any && keyboard) {
		accessx_notify_modifiers(seat, keyboard);
	}
}

static bool
sticky_key(struct cg_seat *seat, struct wlr_keyboard *keyboard, uint32_t time, uint32_t keycode, uint32_t state,
	   int mod)
{
	bool pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED;

	if (mod < 0) {
		/* two keys at once -- a modifier held down while this one is pressed: Sticky Keys
		 * off (SKF_TWOKEYSOFF), as Windows; Settings writes it everywhere */
		if (pressed && (conf.sticky & SKF_TWOKEYSOFF)) {
			for (size_t m = 0; m < NMODS; m++) {
#ifndef SG_MUTANT_NO_TWOKEYSOFF
				if (mstate[m].held && mstate[m].state == M_NONE) {
					conf.sticky &= ~SKF_STICKYKEYSON;
					sticky_release(seat, keyboard, time, true);
					for (size_t k = 0; k < NMODS; k++) {
						mstate[k].held = mstate[k].alone = false;
					}
					sticky_publish();
					run_command(seat, "sticky-twokeys");
					send_key(seat, keyboard, time, keycode, state);
					return true;
				}
#endif
			}
		}
		/* any other key: the modifiers held for it go after its release */
		for (size_t m = 0; m < NMODS; m++) {
			mstate[m].alone = false;
		}
		send_key(seat, keyboard, time, keycode, state);
		if (!pressed) {
			sticky_release(seat, keyboard, time, false);
		}
		return true;
	}
	if (pressed) {
		for (size_t m = 0; m < NMODS; m++) {
			if ((int) m != mod) {
				mstate[m].alone = false;
			}
		}
		switch (mstate[mod].state) {
		case M_NONE:
			mstate[mod].keycode = keycode;
			mstate[mod].alone = true;
			mstate[mod].held = true;
			return false; /* down as ever */
		case M_LATCHED:
			mstate[mod].swallow_release = true;
			if (conf.sticky & SKF_TRISTATE) {
				mstate[mod].state = M_LOCKED;
				sticky_sound(seat, "sticky-lock");
			} else {
				mstate[mod].unlock = true;
			}
			return true;
		case M_LOCKED:
			mstate[mod].swallow_release = true;
			mstate[mod].unlock = true;
			return true;
		}
		return false;
	}
	if (mstate[mod].keycode == keycode) {
		mstate[mod].held = false;
	}
	if (mstate[mod].swallow_release) {
		mstate[mod].swallow_release = false;
		if (mstate[mod].unlock) {
			mstate[mod].unlock = false;
			mstate[mod].state = M_NONE;
			send_key(seat, keyboard, time, mstate[mod].keycode, WL_KEYBOARD_KEY_STATE_RELEASED);
			sticky_sound(seat, "sticky-off");
		}
		accessx_notify_modifiers(seat, keyboard);
		return true;
	}
	if (mstate[mod].alone && mstate[mod].keycode == keycode) {
		/* pressed and released on its own: it stays down for the next key */
		mstate[mod].alone = false;
		mstate[mod].state = M_LATCHED;
		sticky_sound(seat, "sticky-latch");
		accessx_notify_modifiers(seat, keyboard);
		return true;
	}
	return false;
}

/* ---- Filter Keys ---------------------------------------------------------------------------------- */
#define NBOUNCE 16
static struct {
	uint32_t keycode, released;
} bounce[NBOUNCE];
static uint32_t bounce_swallow; /* the bounced press's key: its release goes too */

static struct {
	struct wl_event_source *timer;
	struct wlr_keyboard *keyboard;
	uint32_t keycode; /* waiting to count (0: none) */
	bool accepted;
} slow;

static int
slow_expired(void *data)
{
	struct cg_seat *seat = data;
	struct timespec now;

	if (!slow.keycode || !slow.keyboard) {
		return 0;
	}
	clock_gettime(CLOCK_MONOTONIC, &now);
	slow.accepted = true;
	send_key(seat, slow.keyboard, now.tv_sec * 1000 + now.tv_nsec / 1000000, slow.keycode, WL_KEYBOARD_KEY_STATE_PRESSED);
	return 0;
}

/* true: the event is the filter's (dropped or held) */
static bool
filter_key(struct cg_seat *seat, struct wlr_keyboard *keyboard, uint32_t time, uint32_t keycode, uint32_t state)
{
	bool pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED;

	if (conf.filter_bounce) {
		if (!pressed && bounce_swallow == keycode) {
			bounce_swallow = 0;
			return true;
		}
		for (int i = 0; i < NBOUNCE; i++) {
			if (pressed && bounce[i].keycode == keycode && time - bounce[i].released < conf.filter_bounce) {
				bounce_swallow = keycode;
				return true;
			}
		}
		if (!pressed) {
			int slot = 0;
			for (int i = 0; i < NBOUNCE; i++) {
				if (bounce[i].keycode == keycode || bounce[i].released < bounce[slot].released) {
					slot = i;
					if (bounce[i].keycode == keycode) {
						break;
					}
				}
			}
			bounce[slot].keycode = keycode;
			bounce[slot].released = time;
		}
	}
	if (conf.filter_wait) {
		if (pressed) {
			if (!slow.timer) {
				slow.timer = wl_event_loop_add_timer(wl_display_get_event_loop(seat->server->wl_display),
								     slow_expired, seat);
			}
			slow.keycode = keycode;
			slow.keyboard = keyboard;
			slow.accepted = false;
			wl_event_source_timer_update(slow.timer, conf.filter_wait);
			return true;
		}
		if (slow.keycode == keycode) {
			bool accepted = slow.accepted;
			slow.keycode = 0;
			wl_event_source_timer_update(slow.timer, 0);
			return !accepted; /* released before it counted: it never happened */
		}
	}
	return false;
}

bool
accessx_repeat(int *rate, int *delay)
{
	if (!(conf.filter & FKF_FILTERKEYSON) || (!conf.filter_delay && !conf.filter_repeat)) {
		return false;
	}
	if (!conf.filter_delay || !conf.filter_repeat) {
		*rate = 0; /* no repeat */
		*delay = 0;
		return true;
	}
	*delay = (int) conf.filter_delay;
	*rate = (int) (1000 / conf.filter_repeat);
	if (*rate < 1) {
		*rate = 1;
	}
	return true;
}

/* ---- the shortcut keys ---------------------------------------------------------------------------- */
static int shift_count;
static uint32_t shift_last;
static struct wl_event_source *hold_timer;
static uint32_t hold_keycode;
static const char *hold_what;

static int
hold_expired(void *data)
{
	struct cg_seat *seat = data;
	if (hold_keycode && hold_what) {
		run_command(seat, hold_what);
	}
	hold_keycode = 0;
	return 0;
}

static void
hold_start(struct cg_seat *seat, uint32_t keycode, const char *what, int ms)
{
	if (!hold_timer) {
		hold_timer = wl_event_loop_add_timer(wl_display_get_event_loop(seat->server->wl_display), hold_expired, seat);
	}
	hold_keycode = keycode;
	hold_what = what;
	wl_event_source_timer_update(hold_timer, ms);
}

static bool
syms_have(const xkb_keysym_t *syms, int nsyms, xkb_keysym_t sym)
{
	for (int i = 0; i < nsyms; i++) {
		if (syms[i] == sym) {
			return true;
		}
	}
	return false;
}

static void
shortcuts(struct cg_seat *seat, struct wlr_keyboard *keyboard, uint32_t time, uint32_t keycode, uint32_t state,
	  const xkb_keysym_t *syms, int nsyms)
{
	bool pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED;
	bool shift = syms_have(syms, nsyms, XKB_KEY_Shift_L) || syms_have(syms, nsyms, XKB_KEY_Shift_R);
	uint32_t mods = wlr_keyboard_get_modifiers(keyboard);

	if (!pressed) {
		if (keycode == hold_keycode) {
			hold_keycode = 0;
			if (hold_timer) {
				wl_event_source_timer_update(hold_timer, 0);
			}
		}
		return;
	}
	/* Toggle Keys' tones. The keyboard's state is still the one before this key
	 * (XKB applies it after we see it): a light that was off is turning on */
	if ((conf.toggle & TKF_TOGGLEKEYSON) && keyboard->xkb_state) {
		const char *led = syms_have(syms, nsyms, XKB_KEY_Caps_Lock)	? XKB_LED_NAME_CAPS
				  : syms_have(syms, nsyms, XKB_KEY_Num_Lock)	? XKB_LED_NAME_NUM
				  : syms_have(syms, nsyms, XKB_KEY_Scroll_Lock) ? XKB_LED_NAME_SCROLL
										: NULL;
		if (led) {
			run_command(seat, xkb_state_led_name_is_active(keyboard->xkb_state, led) > 0 ? "tone-low" : "tone-high");
		}
	}
	/* Shift five times, nothing between */
	if (shift) {
		shift_count = shift_count && time - shift_last <= SHIFT_GAP_MS ? shift_count + 1 : 1;
		shift_last = time;
#ifndef SG_MUTANT_NO_SHIFT5
		if (shift_count >= 5) {
			shift_count = 0;
			if (conf.sticky & SKF_HOTKEYACTIVE) {
				run_command(seat, "sticky");
			}
		}
#endif
	} else {
		shift_count = 0;
	}
	if (syms_have(syms, nsyms, XKB_KEY_Shift_R) && (conf.filter & FKF_HOTKEYACTIVE)) {
		hold_start(seat, keycode, "filter", FILTER_HOLD_MS);
	}
	if (syms_have(syms, nsyms, XKB_KEY_Num_Lock)) {
		/* Left Alt + Left Shift + Num Lock: Mouse Keys; Num Lock held: Toggle Keys */
		if ((mods & WLR_MODIFIER_ALT) && (mods & WLR_MODIFIER_SHIFT)) {
			if (conf.mouse & MKF_HOTKEYACTIVE) {
				run_command(seat, "mouse");
			}
		} else if (conf.toggle & TKF_HOTKEYACTIVE) {
			hold_start(seat, keycode, "toggle", TOGGLE_HOLD_MS);
		}
	}
}

/* ---- Mouse Keys (MKF_MOUSEKEYSON) ------------------------------------------------------------------
 * The numeric keypad moves and clicks the pointer, as Windows' Mouse Keys: the
 * arrows' keys (1-4, 6-9) move it, faster the longer they are held (to
 * iMaxSpeed pixels a second in iTimeToMaxSpeed); 5 clicks, + double-clicks, 0
 * holds the button down, . lets it go; / chooses the left button, - the right,
 * * both. While Num Lock is off (MKF_REPLACENUMBERS: on), as Windows'
 * default. */
#define MK_TICK_MS 20
static struct {
	struct wl_event_source *timer;
	struct wlr_keyboard *keyboard;
	uint32_t keycode; /* the moving key held (0: none) */
	int dx, dy;
	uint32_t started;
	double carry_x, carry_y;
	int button; /* 0 left, 1 right, 2 both */
} mk;

static uint32_t
now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int
mk_tick(void *data)
{
	struct cg_seat *seat = data;
	uint32_t now = now_ms(), held;
	double speed, step, max = conf.mouse_max ? conf.mouse_max : 360, ramp = conf.mouse_time ? conf.mouse_time : 1000;

	if (!mk.keycode) {
		return 0;
	}
	held = now - mk.started;
	speed = 20 + (max - 20) * (held >= ramp ? 1.0 : held / ramp); /* pixels a second */
	step = speed * MK_TICK_MS / 1000.0;
	mk.carry_x += mk.dx * step;
	mk.carry_y += mk.dy * step;
	if ((int) mk.carry_x || (int) mk.carry_y) {
		seat_accessx_move(seat, now, (int) mk.carry_x, (int) mk.carry_y);
		mk.carry_x -= (int) mk.carry_x;
		mk.carry_y -= (int) mk.carry_y;
	}
	wl_event_source_timer_update(mk.timer, MK_TICK_MS);
	return 0;
}

static void
mk_buttons(struct cg_seat *seat, uint32_t state)
{
	uint32_t t = now_ms();
	if (mk.button == 0 || mk.button == 2) {
		seat_accessx_button(seat, t, BTN_LEFT, state);
	}
	if (mk.button == 1 || mk.button == 2) {
		seat_accessx_button(seat, t, BTN_RIGHT, state);
	}
}

static bool
mouse_key(struct cg_seat *seat, struct wlr_keyboard *keyboard, uint32_t keycode, uint32_t state, const xkb_keysym_t *syms,
	  int nsyms)
{
	static const struct {
		xkb_keysym_t off, on;
		int dx, dy;
	} moves[] = {
		{XKB_KEY_KP_Home, XKB_KEY_KP_7, -1, -1}, {XKB_KEY_KP_Up, XKB_KEY_KP_8, 0, -1},
		{XKB_KEY_KP_Prior, XKB_KEY_KP_9, 1, -1}, {XKB_KEY_KP_Left, XKB_KEY_KP_4, -1, 0},
		{XKB_KEY_KP_Right, XKB_KEY_KP_6, 1, 0},	 {XKB_KEY_KP_End, XKB_KEY_KP_1, -1, 1},
		{XKB_KEY_KP_Down, XKB_KEY_KP_2, 0, 1},	 {XKB_KEY_KP_Next, XKB_KEY_KP_3, 1, 1},
	};
	bool pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED, numlock;
	bool replace = (conf.mouse & MKF_REPLACENUMBERS) != 0;

	if (!(conf.mouse & MKF_MOUSEKEYSON) || !keyboard->xkb_state) {
		return false;
	}
	numlock = xkb_state_led_name_is_active(keyboard->xkb_state, XKB_LED_NAME_NUM) > 0;
	if (numlock != replace) {
		return false; /* the keypad types */
	}
	for (size_t i = 0; i < sizeof(moves) / sizeof(moves[0]); i++) {
		if (!syms_have(syms, nsyms, moves[i].off) && !syms_have(syms, nsyms, moves[i].on)) {
			continue;
		}
		if (pressed) {
			if (!mk.timer) {
				mk.timer = wl_event_loop_add_timer(wl_display_get_event_loop(seat->server->wl_display), mk_tick, seat);
			}
			if (mk.keycode != keycode) {
				mk.started = now_ms();
				mk.carry_x = mk.carry_y = 0;
			}
			mk.keycode = keycode;
			mk.dx = moves[i].dx;
			mk.dy = moves[i].dy;
			mk_tick(seat);
		} else if (mk.keycode == keycode) {
			mk.keycode = 0;
			wl_event_source_timer_update(mk.timer, 0);
		}
		return true;
	}
	if (syms_have(syms, nsyms, XKB_KEY_KP_Begin) || syms_have(syms, nsyms, XKB_KEY_KP_5)) {
		if (pressed) {
			mk_buttons(seat, WL_POINTER_BUTTON_STATE_PRESSED);
			mk_buttons(seat, WL_POINTER_BUTTON_STATE_RELEASED);
		}
		return true;
	}
	if (syms_have(syms, nsyms, XKB_KEY_KP_Add)) {
		for (int n = 0; pressed && n < 2; n++) {
			mk_buttons(seat, WL_POINTER_BUTTON_STATE_PRESSED);
			mk_buttons(seat, WL_POINTER_BUTTON_STATE_RELEASED);
		}
		return true;
	}
	if (syms_have(syms, nsyms, XKB_KEY_KP_Insert) || syms_have(syms, nsyms, XKB_KEY_KP_0)) {
		if (pressed) {
			mk_buttons(seat, WL_POINTER_BUTTON_STATE_PRESSED);
		}
		return true;
	}
	if (syms_have(syms, nsyms, XKB_KEY_KP_Delete) || syms_have(syms, nsyms, XKB_KEY_KP_Decimal)) {
		if (pressed) {
			mk_buttons(seat, WL_POINTER_BUTTON_STATE_RELEASED);
		}
		return true;
	}
	if (syms_have(syms, nsyms, XKB_KEY_KP_Divide) || syms_have(syms, nsyms, XKB_KEY_KP_Subtract) ||
	    syms_have(syms, nsyms, XKB_KEY_KP_Multiply)) {
		if (pressed) {
			mk.button = syms_have(syms, nsyms, XKB_KEY_KP_Divide) ? 0 : syms_have(syms, nsyms, XKB_KEY_KP_Subtract) ? 1 : 2;
		}
		return true;
	}
	return false;
}

/* ---- the way in ------------------------------------------------------------------------------------ */
void
accessx_set_conf(struct cg_seat *seat, const struct accessx_conf *c)
{
	bool sticky_was = conf.sticky & SKF_STICKYKEYSON;
	conf = *c;
	conf_seat = seat;
	if (!(conf.filter & FKF_FILTERKEYSON)) {
		conf.filter_wait = conf.filter_bounce = 0;
	}
	if (sticky_was && !(conf.sticky & SKF_STICKYKEYSON)) {
		/* turned off: whatever it held goes */
		struct wlr_keyboard *kb = seat->seat->keyboard_state.keyboard;
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		sticky_release(seat, kb, now.tv_sec * 1000 + now.tv_nsec / 1000000, true);
	}
	if (!sticky_was && (conf.sticky & SKF_STICKYKEYSON)) {
		for (size_t m = 0; m < NMODS; m++) {
			mstate[m].held = mstate[m].alone = false;
		}
	}
	sticky_publish();
	fprintf(stderr, "sg-compositor: accessx: sticky=%u filter=%u wait=%u delay=%u repeat=%u bounce=%u toggle=%u mouse=%u\n",
		conf.sticky, conf.filter, conf.filter_wait, conf.filter_delay, conf.filter_repeat, conf.filter_bounce,
		conf.toggle, conf.mouse);
}

bool
accessx_key(struct cg_seat *seat, struct wlr_keyboard *keyboard, uint32_t time, uint32_t keycode, uint32_t state,
	    const xkb_keysym_t *syms, int nsyms)
{
#ifdef SG_MUTANT_NO_ACCESSX
	return false;
#endif
	shortcuts(seat, keyboard, time, keycode, state, syms, nsyms);
	if ((conf.filter & FKF_FILTERKEYSON) && filter_key(seat, keyboard, time, keycode, state)) {
		return true;
	}
#ifndef SG_MUTANT_NO_MOUSEKEYS
	if (mouse_key(seat, keyboard, keycode, state, syms, nsyms)) {
		return true;
	}
#else
	(void)mouse_key;
#endif
	if (conf.sticky & SKF_STICKYKEYSON) {
		return sticky_key(seat, keyboard, time, keycode, state, modifier_of(syms, nsyms));
	}
	return false;
}
