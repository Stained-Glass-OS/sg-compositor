# shellcheck shell=sh
# For lock-gate.sh and secure-gate.sh, in their session: whose the keyboard is
# after a lock or a consent prompt with administrators' windows open. It went
# to one of those, whatever window the person had been typing in.
#
#   keyboard_back WHAT UP DOWN    UP and DOWN: the control commands (LOCK
#                                 UNLOCK), several joined by "+"
#
# Uses the gate's $T, $HERE, $SG_SESSION, ctl, inject, pass and fail.

kb_run="${SG_ELEVATED_RUN:-$SG_SESSION/build/sg-elevated-run}"
kb_all() { python3 -c "
import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect('$T/ctl.sock'); s.sendall(sys.argv[1].encode()+b'\\n')
d=b''
while True:
    c=s.recv(4096)
    if not c: break
    d+=c
print(d.decode().strip())" "$1"; }
kb_do() { _ifs=$IFS; IFS=+; for _c in $1; do IFS=$_ifs; ctl "$_c" >/dev/null; sleep 0.5; done; IFS=$_ifs; sleep 0.5; }
kb_has() { if kb_all WINDOWS | grep -q "^$1 .* focused "; then echo admin; elif kb_all WINDOWS | grep -q ' focused '; then echo other; else echo session; fi; }
kb_shown() { WAYLAND_DISPLAY="$T/priv.sock" grim -g "220,170 260x160" "$T/kb.png" 2>/dev/null
    [ "$(convert "$T/kb.png" -fill black +opaque '#ff00ff' -format '%[fx:mean*w*h>5000]' info: 2>/dev/null)" = 1 ] && echo front || echo behind; }
kb_is() { if [ "$2" = "$3" ]; then pass "$1"; else fail "$1: [$2], expected [$3]"; fi; }
kb_start() { # N: an administrator's program, its display in $T/kbN.dpy
    printf '#!/bin/sh\necho "${DISPLAY#:}" > "%s/kb%s.dpy"\nsleep 1   # a window made before the compositor manages the new display is never shown\nexec "%s/kbfx" target "%s/kb%s.log"\n' "$T" "$1" "$T" "$T" "$1" > "$T/kb$1.sh"; chmod 755 "$T/kb$1.sh"
    DISPLAY="$(cat "$T/userdisplay")" "$kb_run" --control "$T/ctl.sock" --uid "$(id -u)" -- "$T/kb$1.sh" >"$T/kbrun$1.log" 2>&1 &
    _w=0; while ! grep -q '^WINDOW ' "$T/kb$1.log" 2>/dev/null && [ $_w -lt 60 ]; do sleep 0.5; _w=$((_w+1)); done
    # shown, with the keyboard as any new window
    _w=0; while [ "$(kb_has "$(cat "$T/kb$1.dpy")")" != admin ] && [ $_w -lt 60 ]; do sleep 0.5; _w=$((_w+1)); done; [ $_w -lt 60 ]; }
kb_front() { ctl "ACTIVATE $(cat "$T/kb$1.dpy") $(sed -n 's/^WINDOW //p' "$T/kb$1.log" | head -1)" >/dev/null; sleep 0.7; }

keyboard_back() {
    for _t in grim convert cc; do command -v "$_t" >/dev/null || { echo "SKIP  $1, administrator windows open: $_t missing"; return; }; done
    [ -x "$kb_run" ] || { echo "SKIP  $1, administrator windows open: no sg-elevated-run"; return; }
    if [ ! -x "$T/kbfx" ]; then
        # the lock screen's own window, which covers the screen
        [ -n "$LPID" ] && kill "$LPID" 2>/dev/null && LPID="" && sleep 1
        cc -O2 -o "$T/kbfx" "$HERE/test/elevated-fixture.c" -lX11 -lXtst || { echo "SKIP  cannot build the fixture"; return; }
        kb_start 1 || { fail "an administrator's window never came up"; cat "$T/kbrun1.log"; return; }
    fi
    _d=$(cat "$T/kb1.dpy")
    # the session has it, the administrator's window is open behind
    kb_front 1; WAYLAND_DISPLAY="$T/priv.sock" wtype -M alt -k Tab -m alt; sleep 1
    kb_is "$1: before it the session has the keyboard, in front" "$(kb_has "$_d") $(kb_shown)" "session behind"
    kb_do "$2"; kb_do "$3"
    kb_is "$1: after it the session has the keyboard, in front of an open administrator window" "$(kb_has "$_d") $(kb_shown)" "session behind"
    # typed next, seen at the window that has X's focus in the session
    _f=$(DISPLAY="$(cat "$T/userdisplay")" xdotool getwindowfocus 2>/dev/null)
    DISPLAY="$(cat "$T/userdisplay")" xev -id "${_f:-0}" -event keyboard >"$T/kbkeys.txt" 2>&1 & _x=$!
    sleep 1; _a=$(grep -c '^KEY' "$T/kb1.log"); inject "typedon"; sleep 1.5; kill "$_x" 2>/dev/null
    kb_is "$1: what is typed next goes to the session, none of it to the administrator window" \
        "$(($(grep -c '^KEY' "$T/kb1.log") - _a)) $(grep -c '^KeyPress' "$T/kbkeys.txt")" "0 7"
    # the administrator's window has it
    kb_front 1; kb_do "$2"; kb_do "$3"
    kb_is "$1: an administrator window that had the keyboard has it again, in front" "$(kb_has "$_d") $(kb_shown)" "admin front"
    # the window that had it goes meanwhile, another administrator's is open
    kb_start 2 || { fail "a second administrator's window never came up"; return; }
    kb_do "$2"; pkill -f "$T/kb2.log"; sleep 1; kb_do "$3"
    kb_is "$1: its window gone meanwhile, the keyboard is the session's, not another administrator window's" "$(kb_has "$_d") $(kb_shown)" "session behind"
    rm -f "$T/kb2.log" "$T/kb2.dpy"
    # one that ends in the background, the session having the keyboard
    kb_start 2 || { fail "a second administrator's window never came up"; return; }
    kb_front 1; WAYLAND_DISPLAY="$T/priv.sock" wtype -M alt -k Tab -m alt; sleep 1
    pkill -f "$T/kb2.log"; sleep 1.5
    kb_is "$1: an administrator's window that ends in the background gives the keyboard to no other" "$(kb_has "$_d") $(kb_shown)" "session behind"
    rm -f "$T/kb2.log" "$T/kb2.dpy"
}
