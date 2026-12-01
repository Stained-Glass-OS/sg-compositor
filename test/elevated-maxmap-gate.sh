#!/bin/sh
# An elevated window that opens maximised (apps13, ledger i0715).
#
# Wine maps a window the program remembers maximised (Revo Uninstaller) with
# _NET_WM_STATE already MAXIMIZED_VERT+HORZ, and lays the program out for the
# work area. The elevated display's window manager (elevated.c) took no
# notice: the X window kept its restored size, so the program was cut off at
# the right and bottom (no caption buttons, no description panel, no status
# bar). Windows gives a maximised window the work area: the screen less the
# taskbar.
#
#   1. a window mapped maximised on an elevated display is sized to the work
#      area (headless output 1280x720, taskbar 40: 1280x680 at 0,0), and the
#      program is told so (ConfigureNotify)
#
# Mutant: build with -DSG_MUTANT_ELEVATED_MAP_UNMAXIMIZED (elevated.c) -> FAIL.
# Runs a nested headless compositor and a second account's Xwayland: in a QA VM
# only, never on a desktop someone uses. Needs sudo -n to run as
# $SG_ELEVATED_USER (default sgsystem); 77 = a prerequisite is missing.
set -u
unset DISPLAY WAYLAND_DISPLAY XAUTHORITY
HERE=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
COMP="${SG_COMPOSITOR_BIN:-$HERE/build/sg-compositor}"
SG_SESSION="${SG_SESSION:-$HERE/../sg-session}"
SG_SESSION=$(CDPATH='' cd -- "$SG_SESSION" 2>/dev/null && pwd || printf '%s' "$SG_SESSION")
RUN="${SG_ELEVATED_RUN:-$SG_SESSION/build/sg-elevated-run}"
EUSER="${SG_ELEVATED_USER:-sgsystem}"
RC=0
T=$(mktemp -d)
chmod 755 "$T"
CPID=""; EPID=""
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"

# shellcheck disable=SC2317  # invoked via trap
cleanup() {
    [ -n "$EPID" ] && sudo -n pkill -u "$EUSER" -f "$T/" 2>/dev/null
    [ -n "$CPID" ] && kill -9 "$CPID" 2>/dev/null
    [ -n "${SG_KEEP:-}" ] && { echo "kept $T"; return; }
    sudo -n rm -rf "$T" 2>/dev/null || rm -rf "$T"
}
trap cleanup EXIT INT TERM
pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; RC=1; }

for t in Xwayland sudo python3; do command -v "$t" >/dev/null || { echo "SKIP: $t missing"; exit 77; }; done
[ -x "$COMP" ] && [ -x "$RUN" ] || { echo "SKIP: need the compositor and sg-elevated-run"; exit 77; }
id "$EUSER" >/dev/null 2>&1 && [ "$(id -u "$EUSER")" != "$(id -u)" ] || { echo "SKIP: no account $EUSER"; exit 77; }
sudo -n -u "$EUSER" true 2>/dev/null || { echo "SKIP: cannot run as $EUSER (sudo -n)"; exit 77; }
EUID_=$(id -u "$EUSER")
if [ -n "${SG_FIXTURE_BIN:-}" ]; then cp "$SG_FIXTURE_BIN" "$T/fx"   # built elsewhere (a QA VM without headers)
else cc -O2 -o "$T/fx" "$HERE/test/elevated-fixture.c" -lX11 -lXtst || { echo "SKIP: cannot build the fixture"; exit 77; }; fi
mkdir -m 1777 "$T/e"

as_e() { sudo -n -u "$EUSER" env "$@"; }
ctl() { python3 -c "
import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect('$T/ctl.sock'); s.sendall(sys.argv[1].encode()+b'\n')
d=b''
while True:
    c=s.recv(4096)
    if not c: break
    d+=c
print(d.decode().strip())" "$1"; }

cat > "$T/session.sh" <<EOS
#!/bin/sh
echo "\$DISPLAY" > "$T/userdisplay"
exec "$T/fx" target "$T/session.log" sg-session-window '#ffffff'
EOS
chmod +x "$T/session.sh"

WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER=pixman \
    "$COMP" -L "$T/priv.sock" -C "$T/ctl.sock" -U "$EUID_" -- "$T/session.sh" >"$T/comp.log" 2>&1 &
CPID=$!
_w=0; while ! grep -q '^WINDOW' "$T/session.log" 2>/dev/null && [ $_w -lt 60 ]; do sleep 0.5; _w=$((_w+1)); done
grep -q '^WINDOW' "$T/session.log" 2>/dev/null || { fail "the session never started"; exit 1; }
sleep 1
UD=$(cat "$T/userdisplay")
case "$UD" in :[0-9]*) ;; *) fail "no session display"; exit 1 ;; esac
[ "$UD" = ":0" ] && { fail "the session display is :0 -- refusing to touch it"; exit 1; }

cat > "$T/e/elevated.sh" <<EOS
#!/bin/sh
exec "$T/fx" maxtarget "$T/e/max.log"
EOS
chmod 755 "$T/e/elevated.sh"
as_e DISPLAY="$UD" "$RUN" --control "$T/ctl.sock" --uid "$(id -u)" -- "$T/e/elevated.sh" >"$T/run.log" 2>&1 &
EPID=$!
_w=0; while ! grep -q '^WINDOW ' "$T/e/max.log" 2>/dev/null && [ $_w -lt 60 ]; do sleep 0.5; _w=$((_w+1)); done
sleep 2
WIN=$(sed -n 's/^WINDOW //p' "$T/e/max.log" 2>/dev/null | head -1)
[ -n "$WIN" ] || { fail "the elevated program never showed a window"; cat "$T/run.log"; tail -5 "$T/comp.log"; exit 1; }

# --- 1. sized to the work area ----------------------------------------------
r=$(ctl WINDOWS | grep " $WIN ")
case "$r" in
    *" 0 0 1280 680 shown "*) pass "a window that opens maximised fills the work area (1280x680 at 0,0) [$r]" ;;
    *) fail "a window that opens maximised is not sized to the work area: [$r]"; tail -3 "$T/comp.log" ;;
esac
last=$(sed -n 's/^SIZE //p' "$T/e/max.log" | tail -1)
[ "$last" = "1280 680" ] && pass "and the program is told its new size (ConfigureNotify $last)" \
    || fail "the program was told [$last], not 1280 680"
exit $RC
