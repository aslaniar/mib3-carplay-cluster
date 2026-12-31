#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# push_kit.sh -- stage the Path B kit into the unit's /tmp/kit.
#
#   sh push_kit.sh [ssh-host]        (default host: mib3)
#
# Everything here is RAM-only: /tmp is wiped by every reboot, so re-run this
# after each one.  Nothing staged by this script survives a reboot.
#
# What is staged, and why nothing else:
#   mib3shim.so        the interposer that advertises the cluster and owns the
#                      phone's cluster stream
#   mib3shim2.so       the same build under a second name -- the only way to
#                      swap the shim inside a running carplay (a mapped .so
#                      cannot be replaced in place)
#   inject/            ptrace + dlopen + GOT-slot patching; the shim is loaded
#                      into the LIVE carplay, so there is no restart and no
#                      reboot
#   pathb_daemon.sh    the resident supervisor (takes and returns the cluster)
#   pathbctl           the read-only operator CLI for it
#   pathb_events.py    the event bridge: the shim's session-edge datagrams,
#                      relayed one line each to the file the supervisor reads
#   deliver_ctl.sh     the RSI handover the supervisor drives (park / hand back)
#   pathb/msport.py    reads multi-screen-server's current cluster source port
#   mib3clusterstream  the sender: the phone's H.264 straight onto the cluster
#   wheel_zoom.sh      steering-wheel zoom tap (optional, started if present)
#   mib3wheel          its watcher binary
#
# The four binaries are md5-fenced against the sources in this tree, so a stale
# build cannot reach the car: rebuild with `sh src/shim/build.sh` and
# `sh tools/build.sh` if the pre-flight complains.
# ============================================================================
set -e
HOST="${1:-mib3}"
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
cd "$ROOT" || exit 1

md5of() { if command -v md5sum >/dev/null 2>&1; then md5sum "$1" | awk '{print $1}'; else md5 -q "$1"; fi; }

# Pins.  A pin is a binary that has run on the car and passed the bench, and the
# kit refuses to stage anything else.  The shim pin is the nav-gate build plus
# the PPID profile patch (mib3ppid.c, the Maps cluster canvas at a sustained
# 30); the nav-gate half is field-verified 2026-11-15 (the two bands did not
# appear on guidance start; 8 records dropped, none leaked, no frames lost),
# the PPID half is desk-proven (tests/run_ppid.sh) and awaits its first car
# run.  The pre-gate build dc723befb0cd4c636ca2aa2a8f2c3743 is the fallback.
SHIM_WANT=f9eece53c02ded778490d17e227ac137
SENDER_WANT=6a8e31412055509ca544847240d9bbac
WHEEL_WANT=9dab52a49e8a757b7dda7720c3ad9ea9

checkpin() { # checkpin <path> <want>
  _got=$(md5of "$1" 2>/dev/null || echo missing)
  [ "$_got" = "$2" ] || {
    echo "[!] PRE-FLIGHT: $1 is $_got, want $2"
    echo "    rebuild: sh src/shim/build.sh && sh tools/build.sh"
    exit 1
  }
}
checkpin bin/mib3shim.so             "$SHIM_WANT"
checkpin bin/mib3clusterstream       "$SENDER_WANT"
checkpin bin/mib3wheel               "$WHEEL_WANT"

FILES="bin/mib3shim.so \
  src/inject/inject.py src/inject/inject_shim.py src/inject/target_env.py src/inject/run_inject.sh \
  src/control/pathb_daemon.sh src/control/pathbctl src/control/pathb_events.py \
  src/control/deliver_ctl.sh \
  src/control/wheel_zoom.sh src/control/pathb/msport.py src/control/mib3_env.sh \
  src/control/mib3_host.py \
  bin/mib3clusterstream bin/mib3wheel"

for f in $FILES; do
  [ -f "$f" ] || { echo "[!] missing $f"; exit 1; }
done

ssh "$HOST" 'mkdir -p /tmp/kit'
for f in $FILES; do cat "$f" | ssh "$HOST" "cat > /tmp/kit/$(basename "$f")"; done
# the hot-swap copy of the shim, under a name glibc cannot confuse with the first
cat bin/mib3shim.so | ssh "$HOST" 'cat > /tmp/kit/mib3shim2.so'

ssh "$HOST" 'chmod +x /tmp/kit/*.sh /tmp/kit/*.py /tmp/kit/mib3shim.so /tmp/kit/mib3shim2.so /tmp/kit/mib3clusterstream /tmp/kit/mib3wheel; echo "--- /tmp/kit ---"; ls -l /tmp/kit'

echo
echo "next: one boot, ONE injection."
echo "  ssh $HOST 'sh /tmp/kit/run_inject.sh'      # load the shim into live carplay"
echo "  ssh $HOST 'sh /tmp/kit/pathbctl start'     # start the supervisor"
echo "  ssh $HOST 'sh /tmp/kit/pathbctl status'"
