#!/bin/sh
# Elevated programs' windows among the session's, as Windows stacks them
# (stack.c, GitHub #36), on the real compositor: a stand-in for Wine's
# desktop with windows in it (test/stack-fixture.c), a Linux program, and
# elevated programs (another account) on X servers of their own. Pictures are
# read from the screen, clicks made with the pointer, on both sides of every
# edge; the compositor's order (STACK) is held against the X server's.
#
# Needs sudo -n to run as $SG_ELEVATED_USER (default sgsystem); 77 = a
# prerequisite is missing. Starts a compositor: a QA VM only.
# In a user namespace (unshare -r), which has one account and no sudo, only the
# pictures and presses of sections 1 and 5b run: they need no second account.
set -u
unset DISPLAY WAYLAND_DISPLAY XAUTHORITY
HERE=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
COMP="${SG_COMPOSITOR_BIN:-$HERE/build/sg-compositor}"
SG_SESSION="${SG_SESSION:-$HERE/../sg-session}"
RUN="${SG_ELEVATED_RUN:-$SG_SESSION/build/sg-elevated-run}"
VKBD="${SG_VKBD:-$SG_SESSION/build/sg-vkbd}"
ONE=""; [ "$(id -u)" = 0 ] && ! grep -q '4294967295$' /proc/self/uid_map && ONE=1
# there /tmp/.X11-unix is nobody's, and no X server may start in it: one of its own
if [ -n "$ONE" ] && [ -z "${SG_OWN_X11:-}" ]; then
    # shellcheck disable=SC2016
    exec unshare -m sh -c 'mount -t tmpfs -o mode=1777 tmpfs /tmp/.X11-unix && SG_OWN_X11=1 exec sh "$0"' "$0"
fi
if [ -n "$ONE" ]; then EUSER=$(id -un); as_root() { "$@"; }; else EUSER="${SG_ELEVATED_USER:-sgsystem}"; as_root() { sudo -n "$@"; }; fi
RC=0
T=$(mktemp -d); chmod 755 "$T"; mkdir -m 1777 "$T/e"
CPID=""
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
# shellcheck disable=SC2317  # invoked via trap
cleanup() {
    as_root pkill -u "$EUSER" -f "$T/" 2>/dev/null
    [ -n "$CPID" ] && kill -9 "$CPID" 2>/dev/null
    [ -n "${SG_KEEP:-}" ] && { echo "kept $T"; return; }
    as_root rm -rf "$T" 2>/dev/null || rm -rf "$T"
}
trap cleanup EXIT INT TERM
pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; RC=1; }
check() { if [ "$2" = "$3" ]; then pass "$1"; else fail "$1: [$2], expected [$3]"; fi; }

for t in Xwayland xwininfo grim convert cc sudo python3 wayland-scanner; do command -v "$t" >/dev/null || { echo "SKIP: $t missing"; exit 77; }; done
[ -x "$COMP" ] && [ -x "$RUN" ] && [ -x "$VKBD" ] || { echo "SKIP: need the compositor, sg-elevated-run and sg-vkbd"; exit 77; }
[ -n "$ONE" ] || sudo -n -u "$EUSER" true 2>/dev/null || { echo "SKIP: cannot run as $EUSER (sudo -n)"; exit 77; }
cc -O2 -o "$T/fx" "$HERE/test/stack-fixture.c" -lX11 -lXext || { echo "SKIP: cannot build the fixture"; exit 77; }
# shellcheck disable=SC2046
wayland-scanner client-header "$HERE/test/wlr-virtual-pointer-unstable-v1.xml" "$T/wlr-virtual-pointer-unstable-v1-client-protocol.h" &&
    wayland-scanner private-code "$HERE/test/wlr-virtual-pointer-unstable-v1.xml" "$T/vp.c" &&
    cc -O2 -I"$T" -o "$T/vptr" "$HERE/test/vptr.c" "$T/vp.c" $(pkg-config --cflags --libs wayland-client) \
    || { echo "SKIP: cannot build the virtual pointer"; exit 77; }

W=1280 H=720
as_e() { if [ -n "$ONE" ]; then env "$@"; else sudo -n -u "$EUSER" env "$@"; fi; }
sock() { python3 -c "
import socket,sys; s=socket.socket(socket.AF_UNIX); s.settimeout(5); s.connect('$T/ctl.sock'); s.sendall(sys.argv[1].encode()+b'\n')
d=b''
while True:
    c=s.recv(65536)
    if not c: break
    d+=c
print(d.decode().strip())" "$1"; }
esock() { as_e python3 -c "
import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect('$T/ctl.sock'); s.sendall(sys.argv[1].encode()+b'\n'); print(s.recv(4096).decode().strip())" "$1"; }
ptr() { as_e WAYLAND_DISPLAY="$T/priv.sock" "$T/vptr" $W $H "$@"; sleep 0.4; }
keys() { as_e WAYLAND_DISPLAY="$T/priv.sock" "$VKBD" "$@"; sleep 0.4; }
# a command to the desktop (s), an elevated program (a, b) or the Linux one (l), carried out
do_() { _l="$T/$1.log"; [ -f "$_l" ] || _l="$T/e/$1.log"; _n=$(grep -c '^DONE' "$_l"); echo "$2" > "$T/e/$1.fifo"
    _w=0; while [ "$(grep -c '^DONE' "$_l")" -le "$_n" ] && [ $_w -lt 40 ]; do sleep 0.05; _w=$((_w+1)); done; sleep 0.35; }
shot() { as_e WAYLAND_DISPLAY="$T/priv.sock" grim "$T/e/s.png" 2>/dev/null; }
# the colour's letter at X,Y of the last picture
at() { case "$(convert "$T/e/s.png" -format "%[hex:p{$1,$2}]" info: | cut -c1-6)" in
    FF0000) echo S1 ;; 00FF00) echo S2 ;; 0000FF) echo S3 ;; FFFF00) echo bar ;; 00FFFF) echo dlg ;; FF00FF) echo A ;; FF8000) echo B ;; FFFFFF) echo L ;; 808080) echo desk ;; 000000) echo black ;; *) echo other ;; esac; }
see() { shot; check "$1" "$(at "$2" "$3")" "$4"; }
# who got the press at X,Y
click() { for f in "$T/s.log" "$T/l.log" "$T/e/a.log" "$T/e/b.log"; do [ -f "$f" ] && grep -c '^PRESS' "$f"; done > "$T/before"
    ptr m "$1" "$2" d u; sleep 0.3; got=""; i=0
    for f in "$T/s.log" "$T/l.log" "$T/e/a.log" "$T/e/b.log"; do [ -f "$f" ] || continue; i=$((i+1)); b=$(sed -n ${i}p "$T/before")
        got="$got$(grep '^PRESS' "$f" | tail -n +$((b+1)) | cut -d' ' -f2 | tr '\n' ' ')"; done; got=${got% }; }
focus() { _f=$(sock WINDOWS | grep ' focused ' | head -1); if [ -n "$_f" ]; then echo "$_f" | sed 's/.* focused //'; else echo session; fi; }
order() { # STACK's session windows are the X server's, in its order
    XID=$(DISPLAY="$UD" xwininfo -root -tree | sed -n 's/^ *\(0x[0-9a-f]*\) "gate - Wine Desktop.*/\1/p' | head -1)
    x=$(DISPLAY="$UD" xwininfo -id "$XID" -children | sed -n 's/^ *\(0x[0-9a-f]*\) .*/\1/p' | tail -n +1 | while read -r i; do printf '%d ' "$i"; done)
    c=$(sock STACK | awk '$1=="session"{s=$2" "s} END{printf "%s", s}')
    check "$1: the compositor's order is the session X server's" "$c" "$(printf '%s' "$x" | sed "s/^$(printf '%d' "$XID") //")"; }

mkfifo -m 666 "$T/e/s.fifo" "$T/e/a.fifo" "$T/e/b.fifo" "$T/e/l.fifo" "$T/e/c.fifo"
cat > "$T/session.sh" <<EOS
#!/bin/sh
echo "\$DISPLAY" > "$T/userdisplay"
exec "$T/fx" desktop "$T/s.log" "$T/e/s.fifo" $W $H
EOS
chmod +x "$T/session.sh"
WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER=pixman \
    "$COMP" -L "$T/priv.sock" -C "$T/ctl.sock" -U "$(id -u "$EUSER")" -- "$T/session.sh" >"$T/comp.log" 2>&1 &
CPID=$!
_w=0; while ! grep -q READY "$T/s.log" 2>/dev/null && [ $_w -lt 60 ]; do sleep 0.5; _w=$((_w+1)); done
grep -q READY "$T/s.log" 2>/dev/null || { fail "the session never started"; tail -5 "$T/comp.log"; exit 1; }
UD=$(cat "$T/userdisplay"); [ "$UD" != ":0" ] || { fail "the session display is :0"; exit 1; }
elevated() { # NAME: a program of its own
    printf '#!/bin/sh\necho "${DISPLAY#:}" > "%s/e/%s.dpy"\nexec "%s/fx" top "%s/e/%s.log" "%s/e/%s.fifo"\n' "$T" "$1" "$T" "$T" "$1" "$T" "$1" > "$T/e/$1.sh"
    chmod 755 "$T/e/$1.sh"
    as_e DISPLAY="$UD" "$RUN" --control "$T/ctl.sock" --uid "$(id -u)" -- "$T/e/$1.sh" >"$T/run-$1.log" 2>&1 &
    _w=0; while ! grep -q READY "$T/e/$1.log" 2>/dev/null && [ $_w -lt 60 ]; do sleep 0.5; _w=$((_w+1)); done
    grep -q READY "$T/e/$1.log" 2>/dev/null || { fail "elevated program $1 never started"; cat "$T/run-$1.log"; exit 1; }; }
elevated a; elevated b
# a session window raised by its program, also when X has it in front already
raise() { do_ s "raise aux"; do_ s "raise $1"; }
none() { case "$2" in *S[123]*|*A*|*B*|*dlg*|*bar*|*desk*) fail "$1: [$2]" ;; *) pass "$1" ;; esac; }
wid() { sed -n "s/^WINDOW $2 //p" "$T/e/$1.log"; }
activate() { esock "ACTIVATE $(cat "$T/e/$1.dpy") $(wid "$1" "$2")" >/dev/null; sleep 0.4; }

if [ -n "${SG_LOAD:-}" ]; then # stack-load.sh
    ticks() { awk '{print $14+$15}' "/proc/$CPID/stat"; }
    hz=$(getconf CLK_TCK)
    do_ a "new A 300 200 400 300 #ff00ff"
    for i in $(seq "$SG_LOAD"); do echo "new w$i $((i*7%900)) $((i*13%500)) 200 150 #$(printf '%06x' $((i*7919%16777215)))"; done > "$T/e/s.fifo"
    sleep 4; do_ s "new S1 100 100 400 300 #ff0000"
    for where in "over it:200:150" "beside it:900:400"; do
        IFS=: read -r name x y <<EOL
$where
EOL
        t0=$(ticks); w0=$(date +%s%N); n=$(grep -c ^DONE "$T/s.log"); echo "drag S1 $x $y 600 8" > "$T/e/s.fifo"
        while [ "$(grep -c ^DONE "$T/s.log")" -le "$n" ]; do sleep 0.1; done
        w=$(( ($(date +%s%N) - w0) / 1000000 )); echo "LOAD  $SG_LOAD windows, dragged $name: compositor $(( ($(ticks) - t0) * 1000 / hz )) ms of processor in $w ms"
    done
    exit 0
fi

# --- 5b. Sized, moved and shaped after it was created: Wine makes a window small and sizes it then. What is seen at a
#         point is what gets the press there; FRONT is brought forward again after each press.
both() { # TEXT X Y WHO
    see "$1" "$2" "$3" "$4"; click "$2" "$3"; check "  and the press there" "$got" "$4"
    if [ "$FRONT" = A ]; then activate a A; else do_ s "raise aux"; do_ s "raise S1"; fi; }
sizes() {
    do_ s "new S1 350 250 152 34 #ff0000"; sleep 0.5; FRONT=S1; raise S1
    both "a session window as it was created" 400 260 S1
    both "beside it the elevated one" 500 350 A
    do_ s "move S1 350 250 300 200"
    both "grown: over the elevated window, in its middle" 500 350 S1
    both "grown: at its far corner" 648 448 S1
    both "grown: beside it" 320 450 A
    do_ s "move S1 350 250 100 100"
    both "shrunk: where it was" 500 400 A
    both "shrunk: where it is" 440 340 S1
    do_ s "move S1 550 350 100 100"
    both "moved: where it was" 400 300 A
    both "moved: where it is" 600 400 S1
    do_ s "shape S1 40"
    both "given a shape: in it" 570 400 S1
    both "given a shape: beside it" 620 400 A
    do_ s "move S1 350 250 300 200"
    both "grown with the shape: in it" 370 400 S1
    both "grown with the shape: beside it" 500 350 A
    do_ s "shape S1 none"
    both "its shape taken away" 500 350 S1
    do_ s "move S1 330 230 340 240"
    both "and grown again" 660 460 S1
    do_ s "move S1 350 250 300 200"
    # the elevated one, over and under it
    FRONT=A; activate a A; do_ a "move A 300 200 100 100"
    both "the elevated window shrunk: where it was" 500 350 S1
    both "the elevated window shrunk: where it is" 380 280 A
    do_ a "move A 300 200 400 300"
    both "the elevated window grown: over the session's" 500 350 A
    do_ a "move A 200 200 400 300"
    both "the elevated window moved: where it was" 640 400 S1
    both "the elevated window moved: where it is" 250 400 A
    do_ a "shape A 250"
    both "the elevated window given a shape: in it" 400 350 A
    do_ a "shape A none"
    both "its shape taken away" 500 350 A
    do_ a "move A 300 200 400 300"
    SEC=$(esock SECURE); sleep 0.4; do_ s "raise S1"; do_ s "move S1 350 250 310 210"; do_ s "move S1 350 250 300 200"; shot
    none "a consent prompt stays over a window that is sized under it" "$(at 500 350) $(at 320 450)"
    click 500 350; check "  and no press goes through it" "$got" ""; esock RELEASE >/dev/null; sleep 0.4
    FRONT=S1; activate a A; raise S1; both "answered: as it was" 500 350 S1
    do_ s "destroy S1"; activate a A
}

# --- 1. The picture: over one session window, under another ------------------
do_ s "new bar 0 680 1280 40 #ffff00 explorer"
do_ s "new aux 1200 10 20 20 #123456"
do_ s "new S1 100 100 400 300 #ff0000"
do_ a "new A 300 200 400 300 #ff00ff"
see "an elevated window that opens is over the session's" 400 300 A
do_ s "new S2 500 300 400 300 #00ff00"
see "a session window opened after it is over it" 600 400 S2
see "and it is still over the one before" 400 300 A
see "both are partly covered: the elevated one shows beside" 350 450 A
see "and the desktop where no window is" 1100 600 desk
order "three windows"
if [ -n "$ONE" ]; then
    keys w; do_ s "destroy S1"; do_ s "destroy S2"; sizes
    kill -0 $CPID 2>/dev/null && pass "the compositor lives" || fail "the compositor died"
    [ $RC = 0 ] && echo "stack-gate: PASS (one account: pictures and presses only)" || echo "stack-gate: FAIL"; exit $RC
fi

# --- 2. Clicks, both sides of the edge (S2's left edge is x=500) --------------
keys w   # the first key of a new keyboard may go with its keymap
click 501 401; check "a press one pixel inside the covering window is that window's" "$got" S2
click 499 401; check "a press on the visible part of the elevated window is delivered to it" "$got" A
see "and brings it to the top" 600 400 A
check "with the keyboard" "$(focus)" A
keys x; check "keys go to it" "$(grep -c '^KEY A x' "$T/e/a.log")" 1
click 150 150; check "a press on a session window under it is that window's" "$got" S1
see "and brings that window over it" 400 300 S1
check "and the keyboard to the session" "$(focus)" session
see "the other session window, not raised, stays under it" 600 400 A
keys y; check "keys go to the session" "$(grep -c '^KEY session y' "$T/s.log")" 1
check "and none to the elevated one" "$(grep -c '^KEY A y' "$T/e/a.log")" 0

# --- 3. The window in front in the session, covered by the elevated one only:
#        X has nothing to change, and it comes over it all the same ------------
activate a A; see "the taskbar's button brings it to the top" 400 300 A
click 150 150; see "a press on the session's front window brings it over it" 400 300 S1
click 400 450; see "a press on the elevated one, whose keyboard went, brings it back" 400 300 A
raise S1; check "a session window raised by its program leaves the keyboard alone" "$(focus)" A
see "but shows" 400 300 S1
click 400 450; see "and a press on the elevated window that has the keyboard brings it to the top" 400 300 A

# --- 4. Always on top, owned windows, menus ----------------------------------
do_ a "move A 300 450 400 250"
see "the taskbar stays over an elevated window" 400 695 bar
click 400 695; check "and gets its own clicks" "$got" bar
do_ s "new top 320 460 60 60 #0000ff topmost"; activate a A
see "an always-on-top window stays over an elevated one brought forward" 350 490 S3
do_ s "destroy top"
do_ a "move A 300 200 400 300"
do_ s "new dlg 450 250 100 100 #00ffff owner=S1"
see "a session program's dialog opens over it" 480 300 dlg
activate a A; click 150 150
see "a press on a window whose dialog is in front brings both over it" 400 300 S1
see "the dialog over all" 480 300 dlg
do_ s "destroy dlg"

# --- 5. Placed under another; minimized; restored; moved; shaped; see-through --
activate a A; raise S1; do_ s "raise S2"; do_ s "under S1 S2"
see "a window placed right under the front one goes there, over the elevated one" 400 300 S1
do_ s "move S1 -32000 -32000 400 300"
see "minimized (off the screen), it covers nothing" 400 300 A
do_ s "move S1 100 100 400 300"
see "restored, it is where it was" 400 300 S1
do_ s "unmap S1"; see "hidden: nothing" 400 300 A
do_ s "map S1"; see "shown again" 400 300 S1
do_ s "raise S1"; activate a A; do_ s "move S1 -32000 -32000 400 300"; do_ s "move S1 100 100 400 300"
see "restored from under it, it is over it" 400 300 S1
do_ s "shape S1 250"
see "a shaped window covers with its shape only" 400 300 A
see "and there it does" 320 300 S1
click 400 300; check "a press beside the shape is the elevated window's" "$got" A
do_ s "destroy S1"

sizes
do_ s "new glass 0 0 1280 680 #0000ff clicks-through"
see "a window that lets clicks through does not put the desktop over it" 400 300 A
do_ s "destroy glass"
do_ s "new S1 100 100 400 300 #ff0000"
do_ a "move A 340 240 400 300"
see "the elevated window moved under another: covered there" 450 300 S1
see "and not beside it" 600 520 A
order "after all that"

# --- 6. Two elevated programs with a session window between them ---------------
do_ a "move A 300 200 400 300"; activate a A; raise S1
do_ b "new B 200 150 200 200 #ff8000"
see "a second elevated window over the session's" 350 300 B
see "which is over the first" 450 300 S1
see "which shows beside" 600 220 A
click 600 220; see "the first brought forward is over both" 350 300 A
click 220 170; check "the second gets its press" "$got" B
do_ b "destroy B"

# --- 7. A Linux program's window -----------------------------------------------
DISPLAY="$UD" "$T/fx" top "$T/l.log" "$T/e/l.fifo" & sleep 1
do_ l "new L 0 0 500 260 #ffffff"
shot; LX=640 LY=350; check "a Linux window that opens while an administrator window has the keyboard opens under it" "$(at $LX $LY)" A
LID=$(sed -n 's/^WINDOW L //p' "$T/l.log"); click 850 450; check "a press on it is its own" "$got" L
see "and brings it over them" $LX $LY L
activate a A; see "the elevated window over it" $LX $LY A
LID=$(sed -n 's/^WINDOW L //p' "$T/l.log")
esock "XACTIVATE $LID" >/dev/null; see "and under it, brought forward" $LX $LY L
activate a A; click 850 450; check "a press on its visible part is its own" "$got" L
see "and brings it over the elevated one" $LX $LY L
esock XDESKTOP >/dev/null; sleep 0.4; shot
c=$(at $LX $LY); case "$c" in A|S1|S2) pass "the desktop before Linux windows: the elevated one is still there ($c)" ;; *) fail "after XDESKTOP: [$c]" ;; esac
do_ l "destroy L"

# --- 8. A held button; a pointer that does not move ----------------------------
do_ s "destroy S2"; activate a A; raise S1
n=$(grep -c '^MOTION S1' "$T/s.log")
ptr m 600 450 d s 200 m 550 400 s 100 m 450 300 s 100 m 200 200 s 200 u
check "a button held in the elevated window keeps the pointer there" "$(grep -B1 '^RELEASE A' "$T/e/a.log" | tail -2 | cut -d' ' -f1-4 | tr '\n' ' ')" "MOTION A -100 0 RELEASE A -100 0 "
check "the window it passes over sees nothing" "$(($(grep -c '^MOTION S1' "$T/s.log") - n))" 0
activate a A; for f in "$T/s.log" "$T/e/a.log"; do grep -c '^PRESS' "$f"; done > "$T/before"
ptr m 400 300 s 2500 d u & _p=$!; sleep 1; raise S1; wait $_p; sleep 0.3
check "a window that came under a resting pointer gets the press" \
    "$(($(grep -c '^PRESS' "$T/s.log") - $(sed -n 1p "$T/before"))) $(($(grep -c '^PRESS' "$T/e/a.log") - $(sed -n 2p "$T/before")))" "1 0"

# --- 9. Closing: the keyboard goes to the window in front -----------------------
raise S1; do_ b "new B 700 100 200 200 #ff8000"; check "the new one has the keyboard" "$(focus)" B
do_ b "destroy B"; check "closed, the session's window in front of the first has it" "$(focus)" session
see "and is still in front" 400 300 S1
activate a A; do_ s "new S2 900 100 100 100 #00ff00"; do_ s "destroy S2"; check "a session window that comes and goes takes nothing" "$(focus)" A

# --- 10. Wine names the window it made the foreground one ------------------------
do_ s "fg S1"; see "naming one while an elevated window has the keyboard changes nothing" 400 300 A
keys -M alt -k Tab -m alt; do_ s "fg S1"
see "with the session in front, the window Wine names comes over it" 400 300 S1

# --- 11. A program that holds the X server holds up nothing; it goes on after ----
echo grab > "$T/e/s.fifo"; sleep 0.5
_t=$(date +%s%N); activate a A; check "the X server held: the compositor answers" "$(focus) $(( ($(date +%s%N) - _t) / 1000000000 < 3 ))" "A 1"
see "and the elevated window comes forward" 400 300 A
echo ungrab > "$T/e/s.fifo"; sleep 0.5; raise S1; see "let go, the session's order is followed again" 400 300 S1

# --- 11b. The compositor's own connection to the X server closed ----------------
python3 -c "
import ctypes, os, socket, sys
libc = ctypes.CDLL(None, use_errno=True); pid = int(sys.argv[1]); p = os.pidfd_open(pid); n = 0
for fd in map(int, os.listdir('/proc/%d/fd' % pid)):
    try: sock = os.readlink('/proc/%d/fd/%d' % (pid, fd)).startswith('socket:')
    except OSError: continue   # closed meanwhile
    if not sock: continue
    g = libc.syscall(438, p, fd, 0)   # pidfd_getfd
    if g < 0: continue
    s = socket.socket(fileno=g)
    try: peer = s.getpeername()
    except OSError: continue
    if isinstance(peer, bytes): peer = peer.decode()
    if isinstance(peer, str) and '.X11-unix/X' in peer: s.shutdown(socket.SHUT_RDWR); n += 1; print(fd, s.getsockname(), peer, file=sys.stderr)
print(n)" "$CPID" > "$T/cut" 2>"$T/cut.err"
if [ "$(cat "$T/cut")" -ge 1 ] 2>/dev/null; then pass "the connection is there, and cut"; else fail "no connection found to cut: $(cat "$T/cut" "$T/cut.err")"; fi
activate a A; sleep 2.5; raise S1
see "cut, it is made again: the order is followed" 400 300 S1
order "connected again"

# --- 12. A lock and a consent prompt ----------------------------------------------
[ "$(sock LOCK)" = "OK locked" ] || fail "LOCK refused"; sleep 0.5; shot
none "locked: no piece of any window on the screen" "$(at 400 300) $(at 600 450) $(at 150 150)"
click 400 300; check "locked: no press reaches any" "$got" ""
do_ s "move S1 110 100 400 300"; shot; none "locked: nor with the session's windows moving" "$(at 400 300)"
do_ s "move S1 100 100 400 300"
[ "$(esock UNLOCK)" = "OK unlocked" ] || fail "UNLOCK refused"; sleep 0.5
see "unlocked: as it was" 400 300 S1; see "the elevated one too" 600 450 A
check "and the keyboard where it was" "$(focus)" A
SEC=$(esock SECURE)
case "$SEC" in OK*)
    sleep 0.5; click 400 300; check "a consent prompt up: no press reaches the session's window" "$got" ""
    click 600 450; check "nor the elevated one" "$got" ""
    esock RELEASE >/dev/null; sleep 0.5; see "answered: as it was" 400 300 S1
    click 150 150; esock SECURE >/dev/null; sleep 0.3; esock RELEASE >/dev/null; sleep 0.4
    check "a prompt over the session: the keyboard comes back to the session" "$(focus)" session ;;
*) fail "SECURE: $SEC" ;; esac

# --- 13. Who may bring an administrator window forward, and take its keyboard -------
# The fixture is not a Wine program: sg-elevated-run said so at its start.
cmdrow() { check "$1" "$(sock "$2")" "ERR refused"; }
do_ s "raise S1"; click 150 150; A_="$(cat "$T/e/a.dpy") $(wid a A)"
cmdrow "an administrator program that is not Wine's: the person's programs may not bring it forward" "ACTIVATE $A_"
check "and it did not come" "$(focus)" session
activate a A; cmdrow "nor minimize it" "MINIMIZE $A_"; cmdrow "nor take its keyboard for the desktop" XDESKTOP
DISPLAY="$UD" "$T/fx" top "$T/m.log" "$T/e/l.fifo" & sleep 1; n=$(grep -c . "$T/m.log")
echo "new M 0 0 300 200 #ffffff" > "$T/e/l.fifo"; sleep 1; MID=$(sed -n 's/^WINDOW M //p' "$T/m.log")
check "nor does a Linux window by opening" "$(focus)" A
cmdrow "nor by XACTIVATE" "XACTIVATE $MID"; check "the keyboard stayed" "$(focus)" A
echo "destroy M" > "$T/e/l.fifo"; sleep 0.5
do_ a "new A2 700 500 200 100 #ff8000"; check "its own new window has the keyboard, as before" "$(focus)" A2
do_ a "destroy A2"

# A marked display (Wine 12): Wine asks for what may come forward.
elevated c; do_ c mark; do_ c "new C 320 220 300 200 #ff8000"
check "marked, its first window comes with the keyboard: its Wine does not hold it back" "$(focus)" C
see "in front" 400 300 B
cmdrow "the person's programs may not bring it forward" "ACTIVATE $(cat "$T/e/c.dpy") $(wid c C)"
raise S1; see "a session window raised by its program goes under it, which has the keyboard" 400 300 B
do_ s "new top 390 290 40 40 #0000ff topmost"; see "an always-on-top one comes over it" 400 300 S3; do_ s "destroy top"
click 150 150; see "the session in front" 400 300 S1
do_ c "new C2 350 250 200 100 #ff00ff held"; check "a new window of it that Wine holds back gets no keyboard" "$(focus)" session
see "and is under the session's window in front" 400 300 S1
do_ c "ask C2"; check "asked for, it has it" "$(focus)" C2; see "and is in front" 400 300 A
do_ c yield; check "it yields: the keyboard is the session's" "$(focus)" session
do_ a yield; click 150 150; activate a A; do_ c yield; check "a yield of a program without the keyboard changes nothing" "$(focus)" A
do_ c "destroy C2"; do_ c "destroy C"

# --- 14. The compositor lives ---------------------------------------------------------
# -------------------------------------------
kill -0 $CPID 2>/dev/null && pass "the compositor lives" || fail "the compositor died"
grep -iE 'assert|segfault' "$T/comp.log" && fail "its log complains"
[ $RC = 0 ] && echo "stack-gate: PASS" || echo "stack-gate: FAIL"
exit $RC
