#!/bin/sh
# What following the session's windows costs (stack.c): N session windows, one
# of them dragged over an elevated window, 600 moves at 125 a second; the
# compositor's processor time, and how long the drag took. Not a gate: run by
# hand in a QA VM, SG_COMPOSITOR_BIN to compare builds.
#   stack-load.sh [N]
set -u
SG_LOAD="${1:-200}"; export SG_LOAD
exec sh "$(dirname "$0")/stack-gate.sh"
