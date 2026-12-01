#!/bin/sh
# No second modeset after the first picture (GitHub #17, i1330). The login
# screen's compositor starts on the real displays (DRM); a few seconds later
# the screen went black and came back: output_relink turned every monitor off
# and on 3 s after it came on, at start-up and again at every sign-in. Windows
# sets no mode when the mode is already the one wanted; the relink is kept only
# for the driver it was needed on (NVIDIA's, David's monitor that wakes with a
# bad link). The kernel's own record is the judge: with DRM debugging on, a
# CRTC the compositor turns off is "disabling [CRTC:...]" in the kernel log.
#   1. the login screen's compositor came up on DRM (a new one, restarted)
#   2. from 1.5 s after it started until 9 s: no CRTC turned off (no blank)
#   3. its log says why: "no relink" for this driver; never "relinked at"
# QA VM only (SG_QA_VM=1, root): it restarts greetd -- the login screen and
# any session on it. SG_COMPOSITOR_BIN installs that compositor for the run
# (put back after). SG_GATE_ENV="VAR=value ..." runs it with that environment
# (mutant: SG_GATE_ENV=SG_MUTANT_RELINK_ALL_DRIVERS=1 must fail 2 and 3).
set -u
[ "${SG_QA_VM:-}" = 1 ] || { echo "SKIP: QA VM only (SG_QA_VM=1): restarts the login screen"; exit 77; }
[ "$(id -u)" = 0 ] || { echo "SKIP: needs root"; exit 77; }
DBG=/sys/module/drm/parameters/debug
[ -w "$DBG" ] || { echo "SKIP: no $DBG"; exit 77; }
systemctl cat greetd >/dev/null 2>&1 || { echo "SKIP: no greetd"; exit 77; }
RC=0
pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; RC=1; }
REAL=$(command -v sg-compositor) || { echo "SKIP: no sg-compositor"; exit 77; }
SAVED=""
# shellcheck disable=SC2317  # invoked via trap
restore() {
    echo 0 > "$DBG"
    if [ -e /etc/stained-glass/compositor-log.startblank-saved ]; then
        mv -f /etc/stained-glass/compositor-log.startblank-saved /etc/stained-glass/compositor-log
    else
        rm -f /etc/stained-glass/compositor-log
    fi
    if [ -n "$SAVED" ]; then mv -f "$SAVED" "$REAL"; SAVED=""; fi
    rm -f "$REAL.startblank-bin"
}
trap restore EXIT INT TERM
if [ -n "${SG_COMPOSITOR_BIN:-}" ] || [ -n "${SG_GATE_ENV:-}" ]; then
    SAVED="$REAL.startblank-saved"
    cp -a "$REAL" "$SAVED"
    BIN=${SG_COMPOSITOR_BIN:-$SAVED}
    [ "$BIN" = "$SAVED" ] || { cp "$BIN" "$REAL.startblank-bin"; chmod 755 "$REAL.startblank-bin"; BIN=$REAL.startblank-bin; }
    if [ -n "${SG_GATE_ENV:-}" ]; then
        printf '#!/bin/sh\nexec env %s %s "$@"\n' "$SG_GATE_ENV" "$BIN" > "$REAL.new"
        chmod 755 "$REAL.new"; mv -f "$REAL.new" "$REAL"
    elif [ "$BIN" != "$SAVED" ]; then
        mv -f "$BIN" "$REAL"
    fi
fi

old=$(pgrep -f 'sg-compositor[^ ]* .*-- /usr/libexec/stained-glass/sg-greet-bridge' | head -1)
LOGCONF=/etc/stained-glass/compositor-log
[ -e "$LOGCONF" ] && cp -a "$LOGCONF" "$LOGCONF.startblank-saved"
echo info > "$LOGCONF"
echo 0x10 > "$DBG"
dmesg -C
systemctl restart greetd
pid=""; t0=""
i=0
while [ $i -lt 300 ]; do
    p=$(pgrep -f 'sg-compositor[^ ]* .*-- /usr/libexec/stained-glass/sg-greet-bridge' | head -1)
    if [ -n "$p" ] && [ "$p" != "$old" ]; then pid=$p; t0=$(cut -d' ' -f1 /proc/uptime); break; fi
    sleep 0.1; i=$((i+1))
done
if [ -z "$pid" ]; then fail "1. no new login-screen compositor after restarting greetd"; exit 1; fi
pass "1. the login screen's compositor started again (pid $pid, at ${t0}s)"
sleep 9
echo 0 > "$DBG"
offs=$(dmesg | sed -n 's/^\[ *\([0-9.]*\)\].*disabling \[CRTC:\([^]]*\)\].*/\1 \2/p' |
    awk -v t0="$t0" '$1 + 0 > t0 + 1.5')
if [ -z "$offs" ]; then
    pass "2. from 1.5 s to 9 s after it started no display was turned off (no second modeset, no black screen)"
else
    fail "2. a display was turned off after the first picture: $(echo "$offs" | tr '\n' ' ')"
fi
since=$(date -d "@$(( $(date +%s) - 12 ))" '+%Y-%m-%d %H:%M:%S')
log=$(journalctl --since "$since" --no-pager -o cat 2>/dev/null | grep -E "relink" )
if echo "$log" | grep -q "relinked at"; then
    fail "3. the compositor relinked: $(echo "$log" | grep 'relinked at' | head -2 | tr '\n' ' ')"
elif echo "$log" | grep -q "no relink"; then
    pass "3. its log: $(echo "$log" | grep 'no relink' | head -1)"
else
    fail "3. no 'no relink' line (is /etc/stained-glass/compositor-log 'info'?)"
fi
[ $RC -eq 0 ] && echo "RESULT: PASS" || echo "RESULT: FAIL"
exit $RC
