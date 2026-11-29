#!/bin/sh
# Settings > Mouse, Touchpad and Typing reach the devices (sg-settingsctl input -> input.conf):
# a compositor on the headless and libinput backends, with a uinput relative mouse and a
# clickpad touchpad (test/uinput-devices.c), and the machine's keyboard:
#   - nothing chosen: the touchpad taps to click (as Windows' touchpads; libinput's own default
#     is off), pointer speed 10 (libinput 0), keys repeat 25/s after 600 ms
#   - input.conf mouse_speed=15 touchpad_speed=5 tap=0 tap_drag=0 repeat_delay=250 repeat_rate=30:
#     within a second the mouse's acceleration is 0.50, the touchpad's -0.50, tapping and
#     tap-and-drag are off, and every keyboard repeats 30/s after 250 ms
# Runs as root in a QA VM (uinput, libinput on the console), never on a person's desktop.
# SG_PREBUILT names a directory with a prebuilt uinput-devices (a VM without a compiler).
# Mutants (build defines): SG_MUTANT_NO_POINTER_SPEED, SG_MUTANT_LIBINPUT_TAP_DEFAULT,
# SG_MUTANT_FIXED_REPEAT, SG_MUTANT_INPUTCONF_ONCE, SG_MUTANT_NO_LEFT_HANDED.
#   - left_handed=1 (Settings > Mouse, primary button Right): libinput's left-handed mode on the
#     mouse and the touchpad -- every program's buttons swap, Linux ones too
set -u
HERE=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
COMP="${SG_COMPOSITOR_BIN:-$HERE/build/sg-compositor}"
T=$(mktemp -d); RC=0; CP=; UP=
cleanup() { [ -n "$CP" ] && { pkill -P "$CP" 2>/dev/null; kill -9 "$CP" 2>/dev/null; }; [ -n "$UP" ] && kill "$UP" 2>/dev/null; rm -rf "$T"; }
trap cleanup EXIT INT TERM
pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; RC=1; }
[ "$(id -u)" = 0 ] && [ -e /dev/uinput ] || { echo "SKIP: needs root and /dev/uinput (a QA VM)"; exit 77; }
[ -x "$COMP" ] || { echo "SKIP: no compositor at $COMP"; exit 77; }
if [ -n "${SG_PREBUILT:-}" ]; then UD=$SG_PREBUILT/uinput-devices
else cc -O2 -o "$T/ud" "$HERE/test/uinput-devices.c" 2>/dev/null || { echo "SKIP: uinput-devices did not build"; exit 77; }; UD=$T/ud; fi
"$UD" > "$T/ud.out" 2>&1 & UP=$!
i=0; while ! grep -q ready "$T/ud.out" && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
grep -q ready "$T/ud.out" || { fail "uinput devices: $(cat "$T/ud.out")"; exit 1; }
sleep 1
unset DISPLAY WAYLAND_DISPLAY
mkdir -m 700 "$T/run"; mkdir -p "$T/cfg/stained-glass"; export XDG_RUNTIME_DIR="$T/run" XDG_CONFIG_HOME="$T/cfg"
LIBSEAT_BACKEND=noop WLR_BACKENDS=headless,libinput WLR_RENDERER=pixman \
    "$COMP" -L "$T/priv.sock" -C "$T/ctl.sock" -U 0 -- sh -c "exec sleep 120" >"$T/log" 2>&1 &
CP=$!
waitlog() { i=0; while ! grep -q -- "$1" "$T/log" && [ $i -lt 40 ]; do sleep 0.25; i=$((i + 1)); done; grep -q -- "$1" "$T/log"; }
waitlog 'SG Gate Touchpad touchpad tap' || { fail "the compositor did not see the uinput touchpad: $(grep -i 'input\|error' "$T/log" | tail -5)"; exit 1; }
sleep 1.5
grep -q 'SG Gate Touchpad touchpad tap on' "$T/log" && pass "nothing chosen: the touchpad taps to click" \
    || fail "the touchpad's tapping by default: $(grep 'Touchpad touchpad' "$T/log" | tail -1)"
grep -q 'SG Gate Mouse (mouse) pointer speed 10 (accel 0.00)' "$T/log" && pass "nothing chosen: the mouse's speed is the middle (accel 0)" \
    || fail "mouse speed by default: $(grep 'Mouse (mouse) pointer' "$T/log" | tail -1)"
grep -q 'SG Gate Mouse (mouse) left-handed on' "$T/log" && fail "nothing chosen, yet the mouse is left-handed" \
    || pass "nothing chosen: the mouse is right-handed"
printf 'mouse_speed=15\ntouchpad_speed=5\ntap=0\ntap_drag=0\nrepeat_delay=250\nrepeat_rate=30\nleft_handed=1\n' > "$T/cfg/stained-glass/input.conf"
waitlog 'pointer speed 15 (accel 0.50)' && pass "mouse_speed=15: the mouse's acceleration is 0.50" \
    || fail "mouse speed 15: $(grep 'Mouse (mouse) pointer' "$T/log" | tail -1)"
waitlog 'SG Gate Touchpad (touchpad) pointer speed 5 (accel -0.50)' && pass "touchpad_speed=5: the touchpad's acceleration is -0.50" \
    || fail "touchpad speed: $(grep 'Touchpad (touchpad) pointer' "$T/log" | tail -1)"
waitlog 'SG Gate Touchpad touchpad tap off, tap-drag off' && pass "tap=0 tap_drag=0: tapping and tap-and-drag off" \
    || fail "tap off: $(grep 'Touchpad touchpad' "$T/log" | tail -1)"
waitlog 'keyboard repeat delay 250 ms, rate 30 per second' && pass "repeat_delay=250 repeat_rate=30 reach the keyboards" \
    || fail "repeat: $(grep 'keyboard repeat' "$T/log" | tail -1)"
waitlog 'SG Gate Mouse (mouse) left-handed on' && waitlog 'SG Gate Touchpad (touchpad) left-handed on' \
    && pass "left_handed=1: the mouse's and the touchpad's buttons swap (libinput left-handed)" \
    || fail "left-handed: $(grep 'left-handed' "$T/log" | tail -2 | tr '\n' '|')"
[ "${KEEP:-}" ] && cp "$T/log" /var/tmp/inputprefs.log
exit $RC
