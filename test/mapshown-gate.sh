#!/bin/sh
# Every X window that is mapped is shown (i1829). When the first picture came
# before the X server's message naming its window, a window that paints only
# once stayed missing. By itself that is a matter of timing, from none in a
# thousand windows to one in twelve; here the X servers run behind
# test/xwayland-slowwm.py, which makes those messages late, so it is the case
# nearly every time.
#
#   1. ordinary windows, one after another: each is listed (XWINDOWS)
#   2. menus and tooltips (override-redirect): each is on the screen
#   3. an administrator program's, on a display of its own: each is listed
#   4. windows opened while locked: none on the screen, none with the keyboard;
#      under a consent prompt (dimmed, as all windows are): none with the keyboard
#   5. windows withdrawn before, while and after their name comes: none is left
#      behind, the compositor lives
#
# The compositor logs each late case; 1 to 4 pass only if nine windows in ten
# were one. Mutant: SG_MUTANT_MAP_WAITS_FOR_COMMIT. Starts a compositor: a QA VM only.
# 77 = a prerequisite is missing.
set -u
unset DISPLAY WAYLAND_DISPLAY XAUTHORITY
HERE=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
COMP="${SG_COMPOSITOR_BIN:-$HERE/build/sg-compositor}"
RUN="${SG_ELEVATED_RUN:-${SG_SESSION:-$HERE/../sg-session}/build/sg-elevated-run}"
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
for t in Xwayland cc python3 grim convert; do command -v "$t" >/dev/null || { echo "SKIP: $t missing"; exit 77; }; done
[ -x "$COMP" ] && [ -x "$RUN" ] || { echo "SKIP: need the compositor and sg-elevated-run"; exit 77; }
T=$(mktemp -d); CPID=""
# shellcheck disable=SC2317  # invoked via trap
cleanup() { [ -n "$CPID" ] && kill -9 "$CPID" 2>/dev/null; rm -rf "$T"; }
trap cleanup EXIT
trap 'exit 1' INT TERM
cc -O2 -o "$T/client" "$HERE/test/mapshown-client.c" -lX11 || { echo "SKIP: no libX11 headers"; exit 77; }
printf '#!/bin/sh\necho "$DISPLAY" > "%s/dpy.new"; mv "%s/dpy.new" "%s/dpy"\nexec "%s/client" idle 0\n' "$T" "$T" "$T" "$T" > "$T/session.sh"; chmod +x "$T/session.sh"
WLR_XWAYLAND="$HERE/test/xwayland-slowwm.py"; SG_XWAYLAND=$WLR_XWAYLAND; export WLR_XWAYLAND SG_XWAYLAND
SG_COMPOSITOR_LOG=info WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER=pixman \
    "$COMP" -L "$T/priv.sock" -C "$T/ctl.sock" -U "$(id -u)" -- "$T/session.sh" >"$T/log" 2>&1 &
CPID=$!
_w=0; while [ ! -s "$T/dpy" ] && [ $_w -lt 50 ]; do sleep 0.2; _w=$((_w+1)); done
[ -s "$T/dpy" ] || { echo "FAIL  the session never started"; tail -5 "$T/log"; exit 1; }
DISPLAY=$(cat "$T/dpy") python3 - "$T" "$RUN" <<'EOP'
import os, re, socket, subprocess, sys, time
t, run = sys.argv[1:3]
bad, many = 0, int(os.environ.get('SG_MAPSHOWN_N', '60'))   # SG_MAPSHOWN_N: a longer count by hand
def say(ok, text):
    global bad
    bad += not ok; print(('PASS  ' if ok else 'FAIL  ') + text, flush=True)
def ctl(x):
    s = socket.socket(socket.AF_UNIX); s.connect(t + '/ctl.sock'); s.sendall(x + b'\n'); o = b''
    while (b := s.recv(65536)): o += b
    return o.decode()
def late(): return open(t + '/log').read().count('its picture was here before its name')
def green():   # any of a window's colour on the screen
    subprocess.run(['grim', t + '/s.png'], env=dict(os.environ, WAYLAND_DISPLAY=t + '/priv.sock'), stderr=subprocess.DEVNULL)
    o = subprocess.run(['convert', t + '/s.png', '-fill', 'black', '+opaque', '#00ff00', '-format', '%[fx:mean>0?1:0]', 'info:'], capture_output=True, text=True)
    return o.stdout.strip() == '1'
def listed(w): return re.search(r'^%s .*' % w, ctl(b'XWINDOWS'), re.M)
def admin(w): return re.search(r'^\d+ %s .*' % w, ctl(b'WINDOWS'), re.M)
def windows(cmd, n, seen_by):
    """how many were mapped, how many of them seen, how many came late"""
    before = late(); p = subprocess.Popen(cmd, stdout=subprocess.PIPE); os.set_blocking(p.stdout.fileno(), False)
    buf, cur, seen, total, shown, over = '', None, False, 0, 0, False
    while not over:
        gone = p.poll() is not None
        try: buf += (os.read(p.stdout.fileno(), 4096) or b'').decode()
        except BlockingIOError: pass
        while '\n' in buf:
            line, buf = buf.split('\n', 1)
            if line.startswith('MAP '): cur, seen, total = line[4:], False, total + 1
            elif line.startswith('END '): shown += seen; cur = None
            elif line == 'DONE': over = True
        if cur and not seen and seen_by(cur): seen = True
        over = over or gone; time.sleep(.005)
    p.wait(); time.sleep(.3)
    return total, shown, late() - before
def report(what, r, n):
    total, shown, l = r
    say(total == n and shown == n and l * 10 >= n * 9, '%s: %d mapped of %d, %d never shown; %d had their picture before their name' % (what, total, n, total - shown, l))

report('ordinary windows', windows([t + '/client', 'top', str(many)], many, listed), many)
report('menus and tooltips', windows([t + '/client', 'popup', '40'], 40, lambda w: green()), 40)
report("an administrator program's", windows([run, '--control', t + '/ctl.sock', '--uid', str(os.getuid()), '--', t + '/client', 'top', '40'], 40, admin), 40)
n = sum(windows([run, '--control', t + '/ctl.sock', '--uid', str(os.getuid()), '--', t + '/client', 'top', '1'], 1, admin)[1] for i in range(10))
say(n == 10, 'ten administrator programs that open a window at once: %d shown' % n)
say(ctl(b'LOCK').strip() == 'OK locked', 'locked')
total, shown, l = windows([t + '/client', 'top', '40'], 40, lambda w: green() or ' focused ' in ctl(b'XWINDOWS'))
say(total == 40 and shown == 0 and l >= 36, 'opened while locked: %d mapped, %d seen on the screen or with the keyboard; %d had their picture before their name' % (total, shown, l))
say(ctl(b'UNLOCK').strip() == 'OK unlocked', 'unlocked')
say(ctl(b'SECURE').strip() == 'OK secure', 'a consent prompt up')
total, shown, l = windows([t + '/client', 'top', '40'], 40, lambda w: ' focused ' in ctl(b'XWINDOWS'))
say(total == 40 and shown == 0 and l >= 36, 'opened under it: %d mapped, %d with the keyboard; %d had their picture before their name' % (total, shown, l))
say(ctl(b'RELEASE').strip() == 'OK unlocked', 'answered')
total, _, l = windows([t + '/client', 'gone', '130'], 130, lambda w: False)
time.sleep(1)
say(ctl(b'XWINDOWS').strip() == 'END' and not green() and l > 0, 'withdrawn after 0 to 216 ms, 130: none left behind; %d had their picture before their name' % l)
sys.exit(bad > 0)
EOP
rc=$?
kill -0 "$CPID" 2>/dev/null && echo "PASS  the compositor lives" || { echo "FAIL  the compositor died"; rc=1; }
[ $rc = 0 ] && echo "RESULT: PASS" || echo "RESULT: FAIL"
exit $rc
