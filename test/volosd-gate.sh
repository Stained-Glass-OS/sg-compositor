#!/bin/sh
# The volume indicator (osd.c, GitHub #29): Windows 10 shows the volume at the
# top left of the screen when the volume keys change it. The volume keys run
# sg-settingsctl (a stand-in here, answering VOLUME n / MUTED yes|no); the
# compositor shows the answer: a dark box at 56,60 of every monitor, at the
# monitor's own scale (the compositor's, times the session's 1440 lines =
# 125%, 720 = 100%) -- the level's bar in the accent colour Settings keeps
# (settings.json "look"), grey above it, the thumb on it, the speaker crossed
# out when muted -- gone a few seconds after the last key, and not shown over
# a secure prompt. wtype presses the keys and grim reads the screen, on the
# privileged socket. Starts a compositor: run it in a QA VM, never on a
# desktop host.
#   sh test/volosd-gate.sh            (SG_COMPOSITOR_BIN: another build; ARTIFACTS=DIR: the screens)
# Mutants: -Dc_args=-DSG_MUTANT_NO_VOLUME_OSD, -DSG_MUTANT_OSD_NO_MUTE_CROSS, -DSG_MUTANT_OSD_NO_DPI.
set -u
HERE=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
COMP="${SG_COMPOSITOR_BIN:-$HERE/build/sg-compositor}"
RC=0; T=$(mktemp -d); chmod 755 "$T"; CP=
# shellcheck disable=SC2317  # invoked via trap
cleanup() { set +e; [ -n "$CP" ] && kill "$CP" 2>/dev/null; rm -rf "$T"; }
trap cleanup EXIT INT TERM
pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; RC=1; }
for t in wtype grim convert wlr-randr python3; do command -v "$t" >/dev/null || { echo "SKIP: $t missing"; exit 77; }; done
[ -x "$COMP" ] || { echo "SKIP: no compositor at $COMP"; exit 77; }
unset DISPLAY WAYLAND_DISPLAY
mkdir -m 700 "$T/run"; mkdir -p "$T/bin" "$T/cfg/stained-glass"
export XDG_RUNTIME_DIR="$T/run" XDG_CONFIG_HOME="$T/cfg"
printf '{"look": {"mode": "dark", "accent": "0078d7"}, "other": {"accent": "ff0000"}}\n' > "$T/cfg/stained-glass/settings.json"
cat > "$T/bin/sg-settingsctl" <<EOS
#!/bin/sh
echo "\$*" >> $T/calls
case "\$*" in
"sound step up --chime") echo "VOLUME 45"; echo "MUTED no" ;;
"sound step down --chime") echo "VOLUME 40"; echo "MUTED no" ;;
"sound mute-toggle") echo "MUTED yes"; echo "VOLUME 45" ;;
esac
echo OK
EOS
chmod 755 "$T/bin/sg-settingsctl"
PATH="$T/bin:$PATH" WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=2 WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER=pixman \
    "$COMP" -L "$T/priv.sock" -C "$T/ctl.sock" -U "$(id -u)" -- sh -c "echo up > $T/d; exec sleep 600" >"$T/log" 2>&1 &
CP=$!
_w=0; while [ ! -s "$T/d" ] && [ $_w -lt 50 ]; do sleep 0.2; _w=$((_w+1)); done
[ -s "$T/d" ] || { echo "FAIL  the compositor did not start"; cat "$T/log"; exit 1; }
randr() { WAYLAND_DISPLAY="$T/priv.sock" wlr-randr "$@"; }
# shellcheck disable=SC2046  # the output names, one word each
set -- $(randr 2>/dev/null | awk '/^[^ ]/ {print $1}')
[ $# -ge 2 ] || { echo "SKIP: not two displays: $(tail -3 "$T/log")"; exit 77; }
A=$1; B=$2
randr --output "$A" --custom-mode 2560x1440 --pos 0,0 --scale 1 --output "$B" --custom-mode 1280x720 --pos 2560,0 --scale 2 ||
    { echo "SKIP: the headless displays take no custom mode"; exit 77; }
sleep 1
key() { WAYLAND_DISPLAY="$T/priv.sock" wtype -k "$1" 2>/dev/null; }
# a pixel of one display, in its own pixels: px OUTPUT X Y
px() { rm -f "$T/c.png"; WAYLAND_DISPLAY="$T/priv.sock" grim -o "$1" "$T/c.png" 2>/dev/null
       [ -f "$T/c.png" ] && convert "$T/c.png" -crop "1x1+$2+$3" txt:- | sed -n 's/.*\(#[0-9A-F]\{6\}\).*/\1/p' | head -1 || echo none; }
BG="#1F1F1F"; ACC="#0078D7"; GREY="#8A8A8A"; WHITE="#FFFFFF"

# (the main display, 1440 lines: the box at 125%, logical x,y as 1.25x,1.25y)
before=$(px "$A" 75 80)
key XF86AudioRaiseVolume; sleep 1
bg=$(px "$A" 75 80); fill=$(px "$A" 100 212); grey=$(px "$A" 100 137); thumb=$(px "$A" 107 182); cross=$(px "$A" 112 258); out=$(px "$A" 134 80)
[ "$before" != "$BG" ] && [ "$bg" = "$BG" ] && pass "Volume Up shows the box at the top left of the main display ($before -> $bg)" ||
    fail "the box on $A: before $before, after $bg (want $BG)"
# 48 logical wide at 125%: 60 pixels from 70, so x 134 is past it
[ "$out" != "$BG" ] && pass "at the main display's 125% (1440 lines): no wider than 60 pixels ($out at 134)" || fail "the box reaches x 134 ($out): not at 125%"
[ "$fill" = "$ACC" ] && [ "$grey" = "$GREY" ] && [ "$thumb" = "$ACC" ] &&
    pass "45%: the bar in the accent Settings keeps below the level, grey above, the thumb on it ($fill $grey $thumb)" ||
    fail "the bar: below $fill (want $ACC), above $grey (want $GREY), thumb $thumb (want $ACC)"
[ "$cross" = "$BG" ] && pass "not muted: no cross by the speaker ($cross)" || fail "a cross by the speaker unmuted: $cross"
nb=$(convert "$T/c.png" -crop "50x22+75+87" -format '%[fx:maxima.r]' info: 2>/dev/null)
python3 -c "import sys; sys.exit(0 if float('${nb:-0}') > 0.8 else 1)" && pass "the level's number above the bar (white in $nb)" ||
    fail "no number above the bar ($nb)"
[ -n "${ARTIFACTS:-}" ] && mkdir -p "$ARTIFACTS" && cp "$T/c.png" "$ARTIFACTS/volosd-main.png"
bbg=$(px "$B" 120 128); bfill=$(px "$B" 160 340)
[ "$bbg" = "$BG" ] && [ "$bfill" = "$ACC" ] && pass "on the second display too, at its scale (200%: $bbg, $bfill)" ||
    fail "the second display ($B at 200%): box $bbg (want $BG), bar $bfill (want $ACC)"
sleep 3.5
gone=$(px "$A" 75 80)
[ "$gone" != "$BG" ] && pass "gone a few seconds after the key ($gone)" || fail "still shown 4.5 s after the key"
key XF86AudioMute; sleep 1
mcross=$(px "$A" 112 258); mfill=$(px "$A" 100 212)
[ -n "${ARTIFACTS:-}" ] && cp "$T/c.png" "$ARTIFACTS/volosd-muted.png"
[ -n "${ARTIFACTS:-}" ] && WAYLAND_DISPLAY="$T/priv.sock" grim -o "$B" "$ARTIFACTS/volosd-second.png" 2>/dev/null
[ "$mcross" = "$WHITE" ] && [ "$mfill" = "$ACC" ] && pass "Mute: the speaker crossed out, the level kept ($mcross, $mfill)" ||
    fail "muted: cross $mcross (want $WHITE), bar $mfill"
sleep 3.5
python3 -c "import socket; s=socket.socket(socket.AF_UNIX); s.connect('$T/ctl.sock'); s.sendall(b'SECURE\n'); print(s.recv(64).decode().strip())" >/dev/null
sleep 1
key XF86AudioLowerVolume; sleep 1
sec=$(px "$A" 75 80)
[ "$sec" != "$BG" ] && pass "not shown over a secure prompt ($sec)" || fail "shown over a secure prompt"
python3 -c "import socket; s=socket.socket(socket.AF_UNIX); s.connect('$T/ctl.sock'); s.sendall(b'RELEASE\n'); print(s.recv(64).decode().strip())" >/dev/null
[ "$(wc -l < "$T/calls")" = 3 ] && pass "sg-settingsctl asked once a key ($(tr '\n' '|' < "$T/calls"))" || fail "calls: $(tr '\n' '|' < "$T/calls")"
[ $RC = 0 ] && echo "RESULT: PASS" || echo "RESULT: FAIL"
exit $RC
