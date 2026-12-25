# sg-compositor — see CLAUDE.md.
BUILD ?= build
SG_SESSION ?= ../sg-session

.PHONY: all build test test-session test-lock test-privileged test-sas test-power test-elevated test-mapshown test-elevmaxmap test-popup test-backdrop clean deb install

all: build

$(BUILD)/build.ninja:
	meson setup $(BUILD) --buildtype=release -Dman-pages=disabled

build: $(BUILD)/build.ninja
	ninja -C $(BUILD)

install: build
	DESTDIR=$(DESTDIR) meson install -C $(BUILD) --no-rebuild

# The gate is sg-session's own session gate, run with this compositor hosting
# the session instead of cage. Milestone 1 of ADR 0011 is exactly "that still
# passes", so the gate is the same one, not a new one.
test: test-modememory test-recover test-socketguard test-session test-lock test-secure test-secure-dim test-xwindows test-privileged test-sas test-power test-elevated test-stack test-mapshown test-elevmaxmap test-popup test-backdrop test-xfloat test-decor test-decorlook test-decorsmooth test-capture test-capborder test-wmreq test-jumpclick test-bigwindow test-desktopfront test-selfmove test-deskcomp test-bgpart test-glassframe test-animbg test-embedfocus test-pen test-keymap test-touchcursor test-unmapcfg test-wlapp test-wtsevents test-sessionend test-onedisplay test-inputconf test-inputprefs test-accessx test-xfsmap test-wlfsout test-shelldesk test-dialogpos test-startblank

test-session: build
	@[ -d "$(SG_SESSION)" ] || { echo "sg-session checkout not found at $(SG_SESSION)"; exit 2; }
	$(MAKE) -C $(SG_SESSION) test SG_COMPOSITOR=$(CURDIR)/$(BUILD)/sg-compositor

# Lock-mode input isolation (milestone 2). Needs sg-session's adversary fixture,
# built on demand; 77 means a prerequisite is missing and is not a failure.
test-lock: build
	@$(MAKE) -C $(SG_SESSION) security >/dev/null
	@SG_SESSION=$(SG_SESSION) sh test/lock-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

deb:
	dpkg-buildpackage -us -uc -b

clean:
	rm -rf $(BUILD)

# Secure prompt (elevation consent, ADR 0012): isolation without a lock screen.
test-secure: build
	@$(MAKE) -C $(SG_SESSION) security >/dev/null
	@SG_SESSION=$(SG_SESSION) sh test/secure-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# A secure prompt dims the desktop, not black, until the prompt covers it.
.PHONY: test-secure-dim
test-secure-dim: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/secure-dim-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# The session's own X11 programs' windows, for Wine's taskbar.
.PHONY: test-wlapp
test-sessionend: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/sessionend-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

test-wlapp: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/wlapp-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

.PHONY: test-xwindows
test-xwindows: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/xwindows-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# A window taken into another (wine-sg's embedding) leaves the keyboard with the one in front.
.PHONY: test-embedfocus
test-embedfocus: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/embedfocus-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# Session-scoped privileged protocols (milestone 3).
test-privileged: build
	@sh test/privileged-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# Remote support (ADR 0010 pattern A): capture and injection on the privileged
# socket for root and the -R control groups only, and the frame while it
# captures. Root + systemd: the QA VM only (77 elsewhere).
.PHONY: test-support
test-support: build
	@sh test/support-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# Elevated programs (sg-brokerd's elevated control group, -E): no privileged
# socket, no lock commands (i0635). Root + systemd: QA VM only.
.PHONY: test-elevated-cgroup
test-elevated-cgroup: build
	@sh test/elevated-cgroup-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# The volume keys: sg-settingsctl steps the volume (with the chime) or mutes.
.PHONY: test-volkeys
test-volkeys: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/volkeys-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# The volume indicator (osd.c, GitHub #29): the box at the top left of every
# monitor when the volume keys change the volume. Starts a compositor: a QA VM.
.PHONY: test-volosd
test-volosd: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/volosd-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# Reserved keys: Win+L and Ctrl+Alt+Del.
test-sas: build
	@sh test/sas-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# Display power and idle (wlopm, swayidle): Settings' "Turn off the screen after".
test-power: build
	@sh test/power-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# A compositor never takes over the lock/control sockets of a running one (a
# test compositor once left a live session unlockable); mutant
# SG_MUTANT_STEAL_SOCKET must fail.
.PHONY: test-socketguard
test-socketguard: build
	@sh test/socketguard-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc
	@if SG_MUTANT_STEAL_SOCKET=1 sh test/socketguard-gate.sh >/dev/null 2>&1; then echo "socketguard: the mutant was not caught"; exit 1; fi

# Session state for the session's programs (SESSION, Wine's
# WTSRegisterSessionNotification).
test-wtsevents: build
	@sh test/wtsevents-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# Elevated programs' displays (ADR 0012, bug B56): an elevated program's own X
# server, managed by this compositor; a session program can neither drive nor
# read it. Needs sg-session's sg-elevated-run and sg-vkbd, and sudo -n to run
# as another account (SG_ELEVATED_USER, default sgsystem); 77 = skipped.
test-elevated: build
	@$(MAKE) -C $(SG_SESSION) procagent vkbd >/dev/null
	@SG_SESSION=$(SG_SESSION) sh test/elevated-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# Every X window that is mapped is shown, also one that paints only once
# (i1829). A QA VM only.
.PHONY: test-mapshown
test-mapshown: build
	@$(MAKE) -C $(SG_SESSION) procagent >/dev/null
	@SG_SESSION=$(SG_SESSION) SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/mapshown-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc
# Elevated programs' windows among the session's, partly covered as on Windows
# (stack.c, GitHub #36): the picture, clicks on both sides of every edge, the
# order held against the X server's, lock and consent prompt. A QA VM only.
.PHONY: test-stack
test-stack: build
	@$(MAKE) -C $(SG_SESSION) procagent vkbd >/dev/null
	@SG_SESSION=$(SG_SESSION) sh test/stack-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# an elevated window that opens maximised gets the work area (apps13, i0715)
test-elevmaxmap: build
	@SG_SESSION=$(SG_SESSION) sh test/elevated-maxmap-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# Override-redirect windows: Setup's combo-box lists open, stay open, and a
# click after one closes does not crash the compositor. Needs wine-sg and
# mingw; 77 = skipped.
test-popup: build
	@sh test/popup-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# The backdrop: where no window is, colour and picture, not black.
test-backdrop: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/backdrop-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# An X11 window of a Linux program keeps the size it asks for, centred.
# The shell's desktop in front of Linux programs' windows (XDESKTOP), and
# a Linux program bringing its own window forward (_NET_ACTIVE_WINDOW).
.PHONY: test-desktopfront
test-desktopfront: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/desktopfront-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# A Linux program dragged by its own title bar (_NET_WM_MOVERESIZE) moves,
# and stays where it was put.
.PHONY: test-selfmove
test-selfmove: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/selfmove-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

.PHONY: test-unmapcfg
test-unmapcfg: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/unmapcfg-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

.PHONY: test-wmreq
test-wmreq: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/wmreq-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

.PHONY: test-capture
test-capture: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/capture-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# The capture border round what Windows.Graphics.Capture captures: on the
# screen, never in a capture, gone with its connection (capture_border.c).
test-capborder: build
	sh test/capborder-gate.sh

# A monitor that comes back (it powered down) at the mode the person set,
# not its fastest (mode_memory.c). Mutant: SG_MUTANT_MODE_NO_RECALL.
.PHONY: test-modememory
test-modememory:
	@mkdir -p $(BUILD) && cc -Wall -Werror -o $(BUILD)/modememory-test test/modememory-test.c mode_memory.c && $(BUILD)/modememory-test

# A display driver that stops completing frames: when it counts as stuck, and
# when not (recover.c), in simulated time; the mutants must fail it.
.PHONY: test-recover
test-recover:
	@mkdir -p $(BUILD) && cc -Wall -Wextra -Werror -o $(BUILD)/recover-test test/recover-test.c recover.c && $(BUILD)/recover-test
	@for m in SG_MUTANT_RECOVER_COUNT_SLEEP SG_MUTANT_RECOVER_NO_BACKOFF; do \
	    cc -D$$m -o $(BUILD)/recover-mutant test/recover-test.c recover.c || exit 1; \
	    if $(BUILD)/recover-mutant >/dev/null; then echo "recover: mutant $$m was not caught"; exit 1; fi; done

# The same on a real DRM device with a faulty driver (test/drmfault.c). It takes
# the machine's display: a QA VM only, as root, with SG_RECOVER_GATE=vm.
.PHONY: test-recover-drm
test-recover-drm: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/recover-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

.PHONY: test-decor
test-decor: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/decor-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

.PHONY: test-jumpclick
test-jumpclick: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/jumpclick-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

.PHONY: test-bigwindow
test-bigwindow: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/bigwindow-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# Settings > Mouse, Touchpad and Typing on uinput devices (QA VM, as root; skips elsewhere)
.PHONY: test-inputprefs
test-inputprefs: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/inputprefs-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# Sticky Keys, Filter Keys, Toggle Keys' tones and the shortcut keys (accessx.c): QA VM only
.PHONY: test-accessx
test-accessx: build
	@sh test/accessx-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

.PHONY: test-inputconf
test-inputconf: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/inputconf-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

.PHONY: test-onedisplay
test-onedisplay: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/onedisplay-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# The session's desktop (Wine's, full screen) covers every display, at once when they are
# rearranged (GitHub #12). Mutant: SG_MUTANT_SHELL_DESKTOP_ONE_DISPLAY (build define).
.PHONY: test-shelldesk
test-shelldesk: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/shelldesk-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# A display left of the main one: a Wayland window opens on the pointer's display,
# an X dialog over its window (GitHub #17, #19). QA VM only.
.PHONY: test-dialogpos
test-dialogpos: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/dialogpos-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# No second modeset after the first picture (GitHub #17, i1330): the login screen's
# compositor on the real displays turns none off after it starts (kernel DRM log).
# QA VM only, as root (restarts greetd). Mutant: SG_GATE_ENV=SG_MUTANT_RELINK_ALL_DRIVERS=1.
.PHONY: test-startblank
test-startblank: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/startblank-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# An X window full screen from its start fills the display it asked to be on.
.PHONY: test-xfsmap
test-xfsmap: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/xfsmap-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# A Wayland window full screen on the output it names (sdl-freerdp3 /multimon).
.PHONY: test-wlfsout
test-wlfsout: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/wlfsout-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

.PHONY: test-hidpi
test-hidpi: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/hidpi-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

.PHONY: test-xfloat
test-xfloat: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/xfloat-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# Magnifier drawn by the compositor (magnifier.c): full screen, lens, docked,
# inverted, never over a lock or a secure prompt, for X, Wayland and (with
# WINE=) Windows programs' windows; and its mutants.
.PHONY: test-magnify
test-magnify: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/magnify-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc
	@sh test/magnify-gate.sh --mutants; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# sg-deskcomp: the Wine desktop's compositor -- shadows, real alpha, window
# effects (needs wine-sg with 0744; 77 = a prerequisite missing). And its
# mutants: the gate must fail with each.
test-deskcomp: build
	@sh test/deskcomp-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc
	@sh test/deskcomp-gate.sh --mutants; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# sg-deskcomp shows a part of the desktop's picture drawn again in place (a
# rubber band, a lit icon: wine-sg 1260), and its mutant.
.PHONY: test-bgpart
test-bgpart: build
	@sh test/bgpart-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc
	@sh test/bgpart-gate.sh --mutants; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# The Linux programs' title bars in the Wine frames' look and sizes
# (effects.conf), and a new one held back while the taskbar frames them.
.PHONY: test-decorlook
test-decorlook: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/decorlook-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# The Horizon and Glass caption buttons' cross and rounded corners drawn smooth.
.PHONY: test-decorsmooth
test-decorsmooth: build
	@SG_COMPOSITOR_BIN=$(CURDIR)/$(BUILD)/sg-compositor sh test/decorsmooth-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# The Glass look's window frames see-through (needs wine-sg with 0801), and
# the animated background (needs wine-sg with 0804); with their mutants.
test-glassframe: build
	@sh test/glassframe-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc
	@sh test/glassframe-gate.sh --mutants; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

test-animbg: build
	@sh test/animbg-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc
	@sh test/animbg-gate.sh --mutants; rc=$$?; [ $$rc -eq 77 ] && exit 0 || exit $$rc

# A pen drives the pointer (a Surface's pen, a drawing tablet), its pressure
# and tilt reach X programs (Xwayland's tablet devices, GTK), touches reach
# GTK, and pen and touch stay on the built-in screen: a test build
# (-Dtest-tablet=true, build-pen/) feeds them from a FIFO; each mutant build
# (build-pen-mutant-NAME/) must fail.
.PHONY: test-touchcursor
test-touchcursor:
	@sh test/touchcursor-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || [ $$rc -eq 0 ] || exit $$rc; \
	 sh test/touchcursor-gate.sh --mutant TOUCH_KEEPS_CURSOR >/dev/null 2>&1; rc=$$?; \
	 [ $$rc -eq 1 ] || { echo "touchcursor-gate: the mutant TOUCH_KEEPS_CURSOR was not caught ($$rc)"; exit 1; }; \
	 echo "touchcursor-gate: mutant TOUCH_KEEPS_CURSOR caught"

# The session's keyboard layouts: KEYBOARD, KEYMAP and LAYOUT on the control socket.
.PHONY: test-keymap
test-keymap:
	@sh test/keymap-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || [ $$rc -eq 0 ] || exit $$rc; \
	 for m in LAYOUT_GROUP_ONLY KEYMAP_FIRST_LAYOUT; do \
	   sh test/keymap-gate.sh --mutant $$m >/dev/null 2>&1; rc=$$?; [ $$rc -eq 1 ] || { echo "keymap-gate: the mutant $$m was not caught ($$rc)"; exit 1; }; \
	   echo "keymap-gate: mutant $$m caught"; \
	 done

.PHONY: test-pen
test-pen:
	@sh test/pen-gate.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0 || [ $$rc -eq 0 ] || exit $$rc; \
	 for m in TABLET TABLET_AS_MOUSE NO_BUILTIN_MAP NO_PEN_RANGE UNPLUG_KEEPS_PEN; do \
	   sh test/pen-gate.sh --mutant $$m >/dev/null 2>&1; rc=$$?; [ $$rc -eq 1 ] || { echo "pen-gate: the mutant $$m was not caught ($$rc)"; exit 1; }; \
	   echo "pen-gate: mutant $$m caught"; \
	 done
