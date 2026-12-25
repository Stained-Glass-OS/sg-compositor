#!/usr/bin/env python3
# Xwayland whose messages to the window manager come SLOWWM_MS late (30): what
# it draws reaches the compositor first, every time, as it does now and then
# by itself (test/mapshown-gate.sh; WLR_XWAYLAND or SG_XWAYLAND names this file).
#
# SPDX-License-Identifier: MIT
import os, select, socket, sys, time

args = sys.argv[1:]
i = args.index('-wm') + 1
wm = int(args[i])                           # the compositor's window manager
ours, xside = socket.socketpair()
if os.fork() == 0:
    # nothing else of Xwayland's is held open here
    keep = {wm, ours.fileno()}
    for fd in range(3, 1024):
        if fd not in keep:
            try: os.close(fd)
            except OSError: pass
    comp, late, x_gone = socket.socket(fileno=wm), [], False
    delay = int(os.environ.get('SLOWWM_MS', '30')) / 1000
    while not (x_gone and not late):
        wait = max(0, late[0][0] - time.monotonic()) if late else None
        ready = select.select([comp] + ([] if x_gone else [ours]), [], [], wait)[0]
        try:
            if comp in ready:
                d = comp.recv(65536)
                if not d: break
                ours.sendall(d)
            if ours in ready:
                d = ours.recv(65536)
                if d: late.append((time.monotonic() + delay, d))
                else: x_gone = True
            while late and late[0][0] <= time.monotonic(): comp.sendall(late.pop(0)[1])
        except OSError: break
    os._exit(0)
ours.close(); os.close(wm)
args[i] = str(xside.fileno()); os.set_inheritable(xside.fileno(), True)
os.execvp('Xwayland', ['Xwayland'] + args)
