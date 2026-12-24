#!/bin/sh
# A display driver that stops completing frames (ledger i1712): the compositor
# sets the output's mode again by itself, as Windows resets a display driver,
# and does nothing of the kind when nothing is wrong. On a real DRM device,
# with a faulty driver played by test/drmfault.c (LD_PRELOAD, in the gate's own
# compositor only; the compositor itself has no switch for it):
#
#   1. nothing wrong: frames, a still screen, the screen turned off, another
#      virtual terminal shown, a driver taking 0.7 s a frame, the compositor
#      stopped for 5 s, the machine asleep (SG_RECOVER_SLEEP): the mode is
#      never set again
#   2. a frame whose completion never arrives: frames again within 4 s
#   3. EINVAL until the output has been off and on (NVIDIA, 2026-12-22): frames
#      again within 4 s; on a still screen too
#   4. EINVAL for everything, for a while: tried again further and further
#      apart, and frames again once the driver takes them
#   5. locked meanwhile (the second time within the time a fault counts as the
#      same one, when the mode is only set again later): nothing of the desktop is given to the display from
#      then on, and the session is still locked afterwards
#   6. a consent prompt up (SECURE): through each fault the display is given
#      only the prompt and the dimmed desktop, and every click on the prompt
#      reaches it, none the programs below, during the fault and after; the
#      same for a prompt that comes while the display is dark
#   7. for good: a few tries, not many; programs and the control socket keep
#      working; "turn off the screen" ends the tries, and on again shows frames
#   and through it all the program never sees its display go
#
# Mutants (compile time): SG_MUTANT_NO_RECOVER fails 2 and 3,
# SG_MUTANT_RECOVER_SAME_MODE fails 3.
#
# It takes the machine's display: a QA VM only, as root, with SG_RECOVER_GATE=vm
# set to say so. 77 = skipped. SG_TEST_BIN: a directory with drmfault.so,
# wlapp and vptr ready built, for a VM with no compiler.
set -u
HERE=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
COMP="${SG_COMPOSITOR_BIN:-$HERE/build/sg-compositor}"
VT="${SG_RECOVER_VT:-9}"
[ "${SG_RECOVER_GATE:-}" = vm ] && [ "$(id -u)" -eq 0 ] && systemd-detect-virt -q --vm 2>/dev/null ||
    { echo "SKIP: takes the machine's display (a QA VM, root, SG_RECOVER_GATE=vm)"; exit 77; }
for t in wlopm python3 systemd-run chvt fgconsole; do command -v "$t" >/dev/null || { echo "SKIP: $t missing"; exit 77; }; done
[ -x "$COMP" ] || { echo "SKIP: no compositor at $COMP"; exit 77; }
ls /dev/dri/card* >/dev/null 2>&1 || { echo "SKIP: no DRM device"; exit 77; }
RC=0; UNIT=sg-recover-gate-$$; T=$(mktemp -d /var/tmp/sg-recover-gate.XXXXXX); chmod 755 "$T"; LP=""; P=""; APP=""
BACK=$(fgconsole)
# shellcheck disable=SC2317  # invoked via trap
cleanup() {
    [ -n "$LP" ] && kill "$LP" 2>/dev/null
    [ -n "$P" ] && kill -CONT "$APP" "$P" 2>/dev/null
    systemctl stop "$UNIT" 2>/dev/null; systemctl reset-failed "$UNIT" 2>/dev/null
    chvt "$BACK" 2>/dev/null
    systemctl unmask --runtime "getty@tty$VT.service" "autovt@tty$VT.service" >/dev/null 2>&1
    [ -n "${KEEP:-}" ] && cp "$T/log" "$T/drm" "$T/app" "$KEEP/" 2>/dev/null
    rm -rf "$T"
}
trap cleanup EXIT INT TERM
pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; RC=1; }
B="${SG_TEST_BIN:-$T}"
if [ -z "${SG_TEST_BIN:-}" ]; then
    X=/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml
    V="$HERE/test/wlr-virtual-pointer-unstable-v1.xml"
    cc -O2 -shared -fPIC -o "$B/drmfault.so" "$HERE/test/drmfault.c" $(pkg-config --cflags libdrm) &&
    wayland-scanner client-header "$X" "$B/xdg-shell-client-protocol.h" && wayland-scanner private-code "$X" "$B/xdg-shell.c" &&
    wayland-scanner client-header "$V" "$B/wlr-virtual-pointer-unstable-v1-client-protocol.h" && wayland-scanner private-code "$V" "$B/vp.c" &&
    cc -O2 -I"$B" -o "$B/vptr" "$HERE/test/vptr.c" "$B/vp.c" $(pkg-config --cflags --libs wayland-client) &&
    cc -O2 -I"$B" -o "$B/wlapp" "$HERE/test/wlapp-client.c" "$B/xdg-shell.c" $(pkg-config --cflags --libs wayland-client) ||
        { echo "SKIP: cannot build the test programs"; exit 77; }
fi
: > "$T/fault"; : > "$T/drm"; 
export XDG_RUNTIME_DIR="$T"
# the desktop: a full-screen window, two greens in turn
cat > "$T/session.sh" <<EOS
#!/bin/sh
echo "\$\$ \$PPID" > "$T/pids"
echo "\$XDG_RUNTIME_DIR/\$WAYLAND_DISPLAY" > "$T/d"
exec "$B/wlapp" -f -c 00c000 -b 00a000 > "$T/app" 2>&1
EOS
chmod +x "$T/session.sh"
# no login prompt of logind's on it: its start hangs the terminal up under the compositor
systemctl mask --runtime --now "getty@tty$VT.service" "autovt@tty$VT.service" >/dev/null 2>&1
chvt "$VT"
systemd-run -q --unit="$UNIT" -p PAMName=login -p TTYPath="/dev/tty$VT" -p StandardInput=tty-force -p TTYReset=yes \
    -p StandardOutput="append:$T/log" -p StandardError="append:$T/log" -p KillMode=control-group \
    -E WLR_BACKENDS=drm -E WLR_LIBINPUT_NO_DEVICES=1 -E WLR_RENDERER=pixman -E SG_COMPOSITOR_LOG=info \
    -E LD_PRELOAD="$B/drmfault.so" -E SG_DRMFAULT="$T/fault" -E SG_DRMFAULT_LOG="$T/drm" \
    "$COMP" -L "$T/priv.sock" -C "$T/ctl.sock" -U 0 -- env -u LD_PRELOAD "$T/session.sh" || { echo "FAIL  could not start"; exit 1; }

up() { python3 -c 'import time; print(time.clock_gettime_ns(time.CLOCK_BOOTTIME) // 1000000)'; }
mono() { python3 -c 'import time; print(time.monotonic_ns() // 1000000)'; }
fault() { echo "$1" > "$T/fault.n"; mv "$T/fault.n" "$T/fault"; }
stucks() { grep -c 'display driver is stuck' "$T/log"; }
tries() { grep -cE 'mode set again \(try|mode could not be set \(try' "$T/log"; }
taken() { grep -c ' taken ' "$T/drm"; }
waitfor() { _n=0; while [ $_n -lt "$2" ]; do eval "$1" && return 0; sleep 0.1; _n=$((_n+1)); done; eval "$1"; }
frames() { _f=$(taken); sleep 1; [ $(($(taken) - _f)) -ge 5 ]; }   # it moves
beats() { grep -c '^beat' "$T/app"; }
ctl() { python3 -c 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.settimeout(8); s.connect(sys.argv[1]); s.sendall((sys.argv[2]+"\n").encode()); print(s.recv(256).decode().strip())' "$T/ctl.sock" "$1" 2>/dev/null; }
power() { WAYLAND_DISPLAY="$(cat "$T/d")" wlopm "--$1" '*' 2>&1; }
none() { [ "$(stucks)" -eq "$S0" ] && [ "$(tries)" -eq "$T0" ]; }
begin() { S0=$(stucks); T0=$(tries); }
result() { [ $RC -eq 0 ] && echo "RESULT: PASS" || { echo "RESULT: FAIL"; grep -v 'Atomic commit failed' "$T/log" | tail -30; }; exit $RC; }

waitfor '[ -s "$T/d" ] && grep -q "colour=00[ac]000" "$T/drm"' 150 || { fail "no desktop on the display"; tail -3 "$T/drm"; result; }

# the program and its compositor (PAM moved them into a login session's own scope)
read -r APP P < "$T/pids"
[ "$(cat "/proc/$P/comm")" = "$(basename "$COMP" | cut -c1-15)" ] || { fail "the program's parent is not the compositor"; result; }

# 1. nothing wrong
begin
frames && pass "the desktop moves" || fail "the desktop does not move"
sleep 5
none && pass "frames for 5 s: the mode is not set again" || fail "frames for 5 s: found stuck"
power off; sleep 5; grep -q 'powered off' "$T/log" || fail "the screen was not turned off"; n=$(taken); sleep 1
[ "$(taken)" -eq "$n" ] || fail "frames while the screen is off"
power on; waitfor frames 5 && none && pass "the screen off for 6 s and on again: frames, and no more than that" || fail "after the screen was off: $(tail -2 "$T/log")"
chvt "$BACK"; sleep 6
grep -q 'DRM FD paused' "$T/log" || fail "the switch to another virtual terminal did not pause the display"
chvt "$VT"; waitfor frames 5 && none && pass "another virtual terminal for 6 s and back: frames, and no more than that" || fail "after a VT switch: $(tail -2 "$T/log")"
i=0; while [ $i -lt 5 ]; do chvt "$BACK"; sleep 0.4; chvt "$VT"; sleep 0.4; i=$((i+1)); done; sleep 4
waitfor frames 5 && none && pass "five quick switches there and back: the same" || fail "after five VT switches: $(tail -2 "$T/log")"
fault "slow 700"; sleep 12
none && pass "a driver taking 0.7 s for every frame: the mode is not set again" || fail "a slow driver: found stuck"
fault ""; sleep 1
kill -STOP "$P"; sleep 5; kill -CONT "$P"; sleep 4
waitfor frames 5 && none && pass "the compositor stopped for 5 s: the same" || fail "after a stop: $(tail -2 "$T/log")"
kill -STOP "$APP"; sleep 8  # a still screen
n=$(taken); sleep 4
[ "$(taken)" -eq "$n" ] && none && pass "a still screen for 12 s: no frames, and the mode is not set again" || fail "a still screen: $(($(taken) - n)) frames"
kill -CONT "$APP"; sleep 1
# asleep, only when asked: virtio-gpu's own queue does not always survive a suspend (6.12: later commits
# hang in the kernel), so start the machine again afterwards. SG_RECOVER_SLEEP=devices: every device
# suspended for 5 s (pm_test); =freeze: a real one, for someone outside to end with the ACPI power button
if [ -n "${SG_RECOVER_SLEEP:-}" ]; then
    [ "$SG_RECOVER_SLEEP" = devices ] && echo devices > /sys/power/pm_test
    a=$(up); m=$(mono)
    echo freeze > /sys/power/state; r=$?
    echo none > /sys/power/pm_test
    d=$(($(up) - a)); m=$(($(mono) - m)); sleep 4
    [ $r -eq 0 ] || fail "the machine did not go to sleep"
    waitfor frames 5 && none && pass "the machine asleep ($d ms, $((d - m)) of them not on the clock): the same" || fail "after sleep: $(tail -2 "$T/log")"
fi

# 2. - 3.
recovers() { # FAULT WHAT
    begin; a=$(taken); fault "$1"; t=$(mono)
    # the first thing to go wrong, then the frame after the mode was set again
    waitfor '[ "$(grep -c "showing frames again" "$T/log")" -gt "$R0" ]' 60
    R1=$(grep -c "showing frames again" "$T/log"); d=$(($(mono) - t))
    if [ "$R1" -gt "$R0" ] && [ $d -le 4000 ] && [ "$(tries)" -eq $((T0 + 1)) ]; then pass "$2: the mode set again once, frames after $d ms"
    else fail "$2: $((R1 - R0)) recoveries, $(($(tries) - T0)) tries, $d ms"; fi
    R0=$R1
}
R0=0
recovers lose "a frame's completion lost"
waitfor frames 5 && pass "...and the desktop moves" || fail "...the desktop does not move"
fault ""; sleep 16  # the last fault is over (SG_RECOVER_STABLE_MS): this one is a new one
recovers modeset "EINVAL until the output was off and on"
waitfor frames 5 && pass "...and the desktop moves" || fail "...the desktop does not move"
fault ""; sleep 1
[ $RC -eq 0 ] || result

# 4.
sleep 16; begin; fault refuse; sleep 9
n=$(($(tries) - T0))
[ $n -ge 3 ] && [ $n -le 5 ] && pass "EINVAL for everything for 9 s: $n tries" || fail "EINVAL for everything for 9 s: $n tries"
fault ""
waitfor '[ "$(grep -c "showing frames again" "$T/log")" -gt "$R0" ]' 180 && waitfor frames 5 && pass "...and frames again once the driver takes them" || fail "...no frames after it"
R0=$(grep -c "showing frames again" "$T/log")

# 5. stuck with the desktop on the display, locked before anything is done about it
for f in refuse lose; do
    sleep 1; fault "$f"; sleep 0.3
    ctl LOCK | grep -q OK || fail "LOCK: $(ctl STATUS)"
    n=$(wc -l < "$T/drm"); t=$(mono)
    WAYLAND_DISPLAY="$T/priv.sock" "$B/wlapp" -f -c c00000 >"$T/lock" 2>&1 & LP=$!
    sleep 6; fault ""
    waitfor '[ "$(grep -c "showing frames again" "$T/log")" -gt "$R0" ]' 180 || fail "locked ($f): no frames again"
    R0=$(grep -c "showing frames again" "$T/log")
    waitfor 'tail -n +$((n+1)) "$T/drm" | grep -q "taken.*colour=c00000"' 50 && pass "locked ($f): the lock screen is on the display" || fail "locked ($f): no lock screen: $(tail -3 "$T/drm")"
    sleep 1
    # what the display was given from LOCK's answer on
    g=$(tail -n +$((n+1)) "$T/drm" | grep -v refused | grep -c 'colour=00[ac]000')
    [ "$g" -eq 0 ] && pass "...and never the desktop after the lock ($(tail -n +$((n+1)) "$T/drm" | grep -vc refused) frames given)" || fail "...the desktop was given to the display $g times after the lock"
    if [ $f = lose ]; then
        d=$(tail -n +$((n+1)) "$T/drm" | awk -v t="$t" '/ taken active=0/ {print $1 - t; exit}')
        [ -n "$d" ] && [ "$d" -le 3000 ] && pass "...the frozen desktop was off the display $d ms after the lock" || fail "...the frozen desktop stayed on the display (off after '$d' ms)"
    fi
    ctl STATUS | grep -qi '^OK locked\|^locked' && pass "...and the session is still locked" || fail "...STATUS says '$(ctl STATUS)'"
    kill "$LP" 2>/dev/null; wait "$LP" 2>/dev/null; LP=""
    ctl UNLOCK >/dev/null; waitfor frames 10 || fail "unlocked: the desktop does not move"
done

# 6. a consent prompt, as the broker's: the secure screen, the prompt's own screen (red here) over all of
# it from the privileged socket, and SECURERECT for its window; round that, the dimmed picture of the desktop.
# "late": the prompt comes while the display is dark, waiting for its mode to be set again.
ptr() { WAYLAND_DISPLAY="$T/priv.sock" "$B/vptr" "$W" "$H" "$@" >/dev/null 2>&1; }
pressed() { grep -c '^pressed' "$1"; }
clicks() { ptr m $((W / 10)) $((H / 10)) s 50 d s 50 u s 50 m $((W / 2)) $((H / 2)) s 50 d s 50 u; }  # beside it, on it
read -r W H <<EOS
$(awk '/^configure/ {print $2, $3; exit}' "$T/app")
EOS
for f in lose late modeset refuse; do
    [ $f = late ] || sleep 16
    OVER='colour=[ac]00000 corner=00[34][0-9a-f]00'; a0=$(pressed "$T/app")
    if [ $f = late ]; then
        # no picture of a dark display can be taken: round its window the prompt's own screen
        OVER='colour=[ac]00000 corner=\([ac]00000\|00[34][0-9a-f]00\)'
        fault lose; waitfor '[ "$(grep -c "driver is stuck.*set again in [1-9]" "$T/log")" -gt 0 ] && tail -1 "$T/drm" | grep -q "taken active=0"' 60 || fail "prompt (late): the display did not go dark: $(tail -1 "$T/drm")"
        n=$(wc -l < "$T/drm")
    fi
    [ "$(ctl SECURE)" = "OK secure" ] || fail "SECURE: $(ctl STATUS)"
    WAYLAND_DISPLAY="$T/priv.sock" "$B/wlapp" -f -p -c c00000 -b a00000 >"$T/prompt" 2>&1 & LP=$!
    waitfor 'grep -q ^beat "$T/prompt"' 50; r=$(ctl "SECURERECT $((W / 4)) $((H / 4)) $((W / 2)) $((H / 2))")
    if [ $f != late ]; then
        [ "$r" = OK ] || fail "SECURERECT: $r"
        waitfor 'tail -1 "$T/drm" | grep -q "$OVER"' 50 || fail "prompt ($f): not over the dimmed desktop: $(tail -1 "$T/drm")"
        n=$(wc -l < "$T/drm"); fault "$f"
    fi
    i=0; p0=$(pressed "$T/prompt")
    while [ $i -lt 6 ]; do clicks; sleep 0.7; i=$((i+1)); done   # while nothing is shown, and as it comes back
    p1=$(pressed "$T/prompt"); fault ""
    waitfor '[ "$(grep -c "showing frames again" "$T/log")" -gt "$R0" ]' 180 || fail "prompt ($f): no frames again"
    R0=$(grep -c "showing frames again" "$T/log"); sleep 1; clicks; sleep 1
    p2=$(pressed "$T/prompt")
    tail -n +$((n+1)) "$T/drm" | grep -v refused | grep 'active=1' > "$T/given"
    if [ $f = late ]; then   # the prompt's own screen takes a moment: the dimmed desktop until then
        g=$(grep -c 'colour=00[ac]000\|corner=00[ac]000' "$T/given")
    else g=$(grep -cv "$OVER" "$T/given"); fi
    [ "$(wc -l < "$T/given")" -ge 5 ] && [ "$g" -eq 0 ] && pass "prompt ($f): the display was given only it and the dimmed desktop ($(wc -l < "$T/given") frames)" ||
        fail "prompt ($f): $g of $(wc -l < "$T/given") frames with something else: $(grep -v "$OVER" "$T/given" | head -2)"
    tail -1 "$T/given" | grep -q "$OVER" || fail "prompt ($f): not on the display at the end: $(tail -1 "$T/given")"
    [ "$(pressed "$T/app")" -eq "$a0" ] && pass "...no click reached the program below" || fail "...$(($(pressed "$T/app") - a0)) clicks reached the program below"
    # the picture takes the clicks beside the window; with none, the prompt's own screen does
    e=1; [ $f = late ] && e=2
    [ $((p1 - p0)) -eq $((6 * e)) ] && [ $((p2 - p1)) -eq $e ] && pass "...every click on the prompt reached it, during the fault and after" || fail "...$((p1 - p0)) clicks reached the prompt during the fault (not $((6 * e))), $((p2 - p1)) after (not $e)"
    [ "$(ctl STATUS)" = "OK secure" ] && pass "...and it is still the secure screen" || fail "...STATUS says '$(ctl STATUS)'"
    kill "$LP" 2>/dev/null; wait "$LP" 2>/dev/null; LP=""
    [ "$(ctl RELEASE)" = "OK unlocked" ] || fail "RELEASE: $(ctl STATUS)"; waitfor frames 10 || fail "released: the desktop does not move"
done

# 7. for good
sleep 16; begin; fault refuse; b=$(beats); sleep 40
n=$(($(tries) - T0))
[ $n -ge 5 ] && [ $n -le 7 ] && pass "EINVAL for 40 s: $n tries" || fail "EINVAL for 40 s: $n tries"
[ $(($(beats) - b)) -ge 25 ] && pass "...the program ran all the time ($(($(beats) - b)) s)" || fail "...the program stood still ($(($(beats) - b)) beats in 40 s)"
ctl IDLE | grep -q '^OK' && pass "...and the control socket answers" || fail "...the control socket does not answer"
power off; sleep 1; n=$(tries); fault ""; sleep 36
[ "$(tries)" -eq "$n" ] && pass "the screen turned off meanwhile stays off: no more tries" || fail "the screen turned off: $(($(tries) - n)) more tries"
power on; waitfor frames 10 && pass "...and on again it shows frames" || fail "...on again: no frames: $(tail -2 "$T/log")"
grep -q 'gone\|closed' "$T/app" && fail "the program lost its display: $(grep 'gone\|closed' "$T/app")" || pass "through all of it the program never lost its display"
[ "$(grep '^configure' "$T/app" | sort -u | wc -l)" -eq 1 ] && pass "...and its window kept its size" || fail "...its window was resized: $(grep '^configure' "$T/app" | tr '\n' ' ')"
[ "$(cat "/proc/$P/comm" 2>/dev/null)" = "$(basename "$COMP" | cut -c1-15)" ] || fail "the compositor restarted"
result
