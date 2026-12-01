#!/bin/sh
# The keyboard's accessibility features in the compositor (accessx.c), as an
# X program (test/accessx-probe.c) is sent the keys:
#
#   1. off (no input.conf): Shift up before the next key, as ever
#   2. Sticky Keys on (input.conf sticky=511): Shift tapped, then A: Shift
#      stays down for A and goes up after it (the press of A carries Shift)
#   3. Shift twice locks it (SKF_TRISTATE): A and B both shifted; a third
#      Shift lets go
#   4. Shift five times runs SG_ACCESSX_COMMAND sticky (the prompt)
#   5. Filter Keys' Bounce Keys (filter=1,0,0,0,500): A again within 0.5 s of
#      its release is not sent; Slow Keys (filter=1,600,...): A tapped is not
#      sent, A held 0.9 s is
#   6. the right Shift held 8 s: "filter"; Num Lock held 5 s: "toggle";
#      Left Alt+Left Shift+Num Lock: "mouse"; Toggle Keys on (toggle=63):
#      Caps Lock sounds "tone-high", again "tone-low"
#   7. Mouse Keys (mousekeys=63): the keypad's 6 held moves the pointer, 5
#      clicks, - then 5 the right button; off, 5 types again
#   8. Sticky Keys' extras: the indicator's state file ($XDG_RUNTIME_DIR/
#      sg-sticky-state: latched, locked); SKF_AUDIBLEFEEDBACK's sounds
#      (sticky-latch/lock/off), none without it; SKF_TWOKEYSOFF: a modifier held
#      while another key is pressed turns Sticky Keys off ("sticky-twokeys")
#
# A compositor built with -Dtest-tablet=true has a keyboard fed from the test
# FIFO ("kplug", "key CODE 1|0"). Headless, its own XDG_RUNTIME_DIR and
# XDG_CONFIG_HOME. RUN IT IN A QA VM ONLY: it starts a compositor (never on the
# host beside the person's session; it refuses when one is there).
#   --mutant NAME: built with SG_MUTANT_NAME; must fail (NO_ACCESSX, NO_SHIFT5, STICKY_NO_MODS, NO_MOUSEKEYS,
#   STICKY_SILENT, NO_TWOKEYSOFF).
set -u
HERE=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
B=${SG_ACCESSX_BUILD:-$HERE/build-pen}
T=$(mktemp -d); RC=0; CP=
cleanup() { [ -n "$CP" ] && kill -9 "$CP" 2>/dev/null; rm -rf "$T"; }
trap cleanup EXIT INT TERM
pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; RC=1; }
for s in /run/user/*/wayland-0; do
    [ -S "$s" ] && [ "${SG_ACCESSX_ANYWHERE:-}" != 1 ] && { echo "SKIP: a desktop session runs here ($s): run this in a QA VM"; exit 77; }
done
for t in Xwayland python3; do command -v "$t" >/dev/null || { echo "SKIP: $t missing"; exit 77; }; done
[ -n "${SG_ACCESSX_PROBE:-}" ] || command -v cc >/dev/null || { echo "SKIP: cc missing (or SG_ACCESSX_PROBE)"; exit 77; }
if [ ! -x "$B/sg-compositor" ] || [ "${1:-}" = --mutant ]; then
    command -v meson >/dev/null && command -v ninja >/dev/null || { echo "SKIP: no test build in $B and no meson"; exit 77; }
    args="-Dtest-tablet=true -Dman-pages=disabled --buildtype=release"
    if [ "${1:-}" = --mutant ]; then B="$B-mutant-$2"; args="$args -Dc_args=-DSG_MUTANT_$2"; fi
    # shellcheck disable=SC2086  # meson's options
    [ -f "$B/build.ninja" ] || meson setup "$B" "$HERE" $args >"$T/meson.log" 2>&1 || { cat "$T/meson.log"; echo "SKIP: cannot configure"; exit 77; }
    ninja -C "$B" >"$T/ninja.log" 2>&1 || { cat "$T/ninja.log"; fail "the test build failed"; exit 1; }
fi
COMP="$B/sg-compositor"
PROBE=${SG_ACCESSX_PROBE:-}
[ -n "$PROBE" ] || { PROBE="$T/probe"; cc -O -o "$PROBE" "$HERE/test/accessx-probe.c" -lX11 || { echo "SKIP: cannot build the X probe"; exit 77; }; }
unset DISPLAY WAYLAND_DISPLAY
XDG_RUNTIME_DIR="$T/run"; mkdir -m 700 "$XDG_RUNTIME_DIR"; export XDG_RUNTIME_DIR
XDG_CONFIG_HOME="$T/cfg"; mkdir -p "$XDG_CONFIG_HOME/stained-glass"; export XDG_CONFIG_HOME
CONF="$XDG_CONFIG_HOME/stained-glass/input.conf"
cat > "$T/cmd" <<EOF
#!/bin/sh
echo "\$1" >> "$T/cmd.log"
EOF
chmod 755 "$T/cmd"
mkfifo "$T/in"

( printf 'kplug\n' > "$T/in" ) &
SG_ACCESSX_COMMAND="$T/cmd" SG_TEST_TABLET_FIFO="$T/in" WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER=pixman \
    "$COMP" -L "$T/priv.sock" -C "$T/ctl.sock" -U "$(id -u)" -- \
    sh -c "sleep 1; exec $PROBE $T/keys $T/up $T/motion" >"$T/log" 2>&1 &
CP=$!
_w=0; while [ ! -s "$T/up" ] && [ $_w -lt 75 ]; do sleep 0.2; _w=$((_w+1)); done
[ -s "$T/up" ] || { fail "the compositor or its X server did not start"; cat "$T/log"; exit 1; }
sleep 1

keys() { for l in "$@"; do printf '%s\n' "$l" > "$T/in"; sleep 0.12; done; sleep 0.4; }
conf() { printf '%s\n' "$@" > "$CONF.new"; mv "$CONF.new" "$CONF"; sleep 1.6; }   # read within a second
got() { tr '\n' ' ' < "$T/keys" 2>/dev/null | sed 's/ $//'; }
clear() { : > "$T/keys"; : > "$T/cmd.log"; }
expect() { if [ "$2" = "$3" ]; then pass "$1"; else fail "$1: got '$2', want '$3'"; fi; }
# X keycodes: Shift_L 50, A 38, B 56, Shift_R 62, Num_Lock 77, Caps_Lock 66, Alt_L 64; the state's Shift bit 1
SH="key 42 1"; SHU="key 42 0"; A="key 30 1"; AU="key 30 0"

# --- 1. ---
clear; keys "$SH" "$SHU" "$A" "$AU"
expect "off: Shift goes up before A, which is not shifted" "$(got)" "press 50 0 release 50 1 press 38 0 release 38 0"

# --- 2. ---
conf sticky=511
clear; keys "$SH" "$SHU" "$A" "$AU"
expect "Sticky Keys: Shift tapped stays down for A, and goes after it" "$(got)" "press 50 0 press 38 1 release 38 1 release 50 1"
clear; keys "$A" "$AU"
expect "... and only for that key" "$(got)" "press 38 0 release 38 0"

# --- 3. ---
clear; keys "$SH" "$SHU" "$SH" "$SHU" "$A" "$AU" "key 48 1" "key 48 0" "$SH" "$SHU" "$A" "$AU"
expect "Shift twice locks it for A and B; a third time lets go" "$(got)" \
    "press 50 0 press 38 1 release 38 1 press 56 1 release 56 1 release 50 1 press 38 0 release 38 0"

# --- 4. ---
conf sticky=510
clear; keys "$SH" "$SHU" "$SH" "$SHU" "$SH" "$SHU" "$SH" "$SHU" "$SH" "$SHU"; sleep 0.5
expect "Shift five times: the Sticky Keys prompt" "$(cat "$T/cmd.log")" "sticky"
clear; keys "$SH" "$SHU" "$SH" "$SHU" "$A" "$AU" "$SH" "$SHU" "$SH" "$SHU" "$SH" "$SHU"; sleep 0.5
expect "... five in a row: another key between counts again" "$(cat "$T/cmd.log")" ""

# --- 5. ---
conf "filter=1,0,0,0,500"
clear; keys "$A" "$AU" "$A" "$AU"
expect "Bounce Keys: A again within 0.5 s is not sent" "$(got)" "press 38 0 release 38 0"
sleep 0.6; clear; keys "$A" "$AU"
expect "... later it is" "$(got)" "press 38 0 release 38 0"
conf "filter=1,600,0,0,0"
clear; keys "$A" "$AU"
expect "Slow Keys: A tapped is not sent" "$(got)" ""
clear; printf '%s\n' "$A" > "$T/in"; sleep 0.9; keys "$AU"
expect "... A held 0.9 s is" "$(got)" "press 38 0 release 38 0"

# --- 6. ---
conf "filter=126,1000,1000,500,0" "toggle=63" "mousekeys=62"
clear; printf 'key 54 1\n' > "$T/in"; sleep 8.6; keys "key 54 0"
expect "the right Shift held 8 s: the Filter Keys prompt" "$(cat "$T/cmd.log")" "filter"
clear; printf 'key 69 1\n' > "$T/in"; sleep 5.6; keys "key 69 0" "key 69 1" "key 69 0"
expect "Num Lock held 5 s: the Toggle Keys prompt (and its tones)" "$(tr '\n' ' ' < "$T/cmd.log" | sed 's/ $//')" \
    "tone-high toggle tone-low"
clear; keys "key 58 1" "key 58 0" "key 58 1" "key 58 0"
expect "Toggle Keys: Caps Lock on a high tone, off a low one" "$(tr '\n' ' ' < "$T/cmd.log" | sed 's/ $//')" "tone-high tone-low"
conf "toggle=62"
clear; keys "key 56 1" "$SH" "key 69 1" "key 69 0" "$SHU" "key 56 0"
expect "Left Alt+Left Shift+Num Lock: the Mouse Keys prompt" "$(cat "$T/cmd.log")" "mouse"

# --- 7. Mouse Keys ---
# Num Lock off (the shortcut test above left it on): Mouse Keys act while it is off
clear; keys "key 76 1" "key 76 0"
case "$(got)" in "press 84 10"*) keys "key 69 1" "key 69 0" ;; esac
conf "mousekeys=63,360,1000"
clear; rm -f "$T/motion"
keys "key 75 1" "key 75 0"; sleep 0.3     # KP_4: the pointer into the window first
x0=$(cut -d' ' -f1 "$T/motion" 2>/dev/null)
printf 'key 77 1\n' > "$T/in"; sleep 0.8; keys "key 77 0"     # KP_6 held
x1=$(cut -d' ' -f1 "$T/motion" 2>/dev/null)
if [ -n "$x0" ] && [ -n "$x1" ] && [ "$x1" -gt $((x0 + 40)) ]; then pass "Mouse Keys: 6 held moves the pointer right ($x0 -> $x1)"
else fail "Mouse Keys: 6 held did not move the pointer right ('$x0' -> '$x1')"; fi
clear; keys "key 76 1" "key 76 0"
expect "Mouse Keys: 5 clicks (the left button), the key itself not typed" "$(got)" "button 1 press button 1 release"
clear; keys "key 74 1" "key 74 0" "key 76 1" "key 76 0"
expect "Mouse Keys: - then 5 clicks the right button" "$(got)" "button 3 press button 3 release"
conf "mousekeys=62"
clear; keys "key 76 1" "key 76 0"
expect "Mouse Keys off: 5 is the keypad's key again" "$(got)" "press 84 0 release 84 0"

# --- 8. Sticky Keys' extras ---
conf sticky=511
clear; keys "$SH" "$SHU"; sleep 0.3
expect "the indicator's state: Shift latched" "$(cat "$XDG_RUNTIME_DIR/sg-sticky-state" 2>/dev/null)" "latched=1 locked=0 on=1"
keys "$SH" "$SHU"; sleep 0.3
expect "... locked" "$(cat "$XDG_RUNTIME_DIR/sg-sticky-state" 2>/dev/null)" "latched=0 locked=1 on=1"
keys "$SH" "$SHU"; sleep 0.5
expect "SKF_AUDIBLEFEEDBACK: latching, locking and letting go sound" "$(tr '\n' ' ' < "$T/cmd.log" | sed 's/ $//')" \
    "sticky-latch sticky-lock sticky-off"
conf sticky=415
clear; keys "$SH" "$SHU" "$A" "$AU"; sleep 0.5
expect "... and are silent without it" "$(cat "$T/cmd.log")" ""
conf sticky=511
clear; keys "$SH" "$A" "$AU" "$SHU"; sleep 0.5
expect "SKF_TWOKEYSOFF: Shift held while A is pressed -- Sticky Keys off (Settings told)" "$(grep -c '^sticky-twokeys$' "$T/cmd.log")" "1"
expect "... the chord typed as it was" "$(got)" "press 50 0 press 38 1 release 38 1 release 50 1"
clear; keys "$SH" "$SHU" "$A" "$AU"
expect "... and Shift no longer stays down" "$(got)" "press 50 0 release 50 1 press 38 0 release 38 0"
expect "... the indicator told it is off" "$(cat "$XDG_RUNTIME_DIR/sg-sticky-state" 2>/dev/null)" "latched=0 locked=0 on=0"

[ $RC = 0 ] && echo "accessx-gate: all passed" || { echo "accessx-gate: FAILED"; tail -20 "$T/log"; }
exit $RC
