#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# run_events_bridge.sh -- desk bench for pathb_events.py (2026-12-17).
#
# The bridge is pure plumbing, but the 2026-12-17 drive proved plumbing can take
# the whole lane down: on the unit's python 2.7 `socket.error` is an IOError,
# NOT an OSError, so `except OSError:` around the describe sendto let ENOENT
# escape -- the bridge crash-looped 6051 times (1.5 MB of tracebacks) while
# /dev/shm/pathb_ask.sock was missing, and with the bridge down there was NO
# event socket, so every session edge was lost.
#
#   E0   the script compiles under this python
#   E1   the source names socket.error in EVERY socket/file except (the py2
#        fix; the desk cannot run 2.7, so the py2 semantics are asserted on
#        the source and the behaviour on py3)
#   E2   a MISSING ask socket is tolerated: the bridge stays up, no traceback
#        (this is exactly the 6051-restart failure)
#   E3   an event datagram is relayed, one line each, in order
#   E4   the describe re-ask works when the shim IS there: the shim's answer
#        arrives as an ordinary line (the daemon-restart recovery path)
#   E5   if a python2 exists on this machine, the missing-ask case is re-run
#        under it (the actual 2.7 exception semantics)
#
# Usage: sh tests/run_events_bridge.sh
# ============================================================================
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
BRIDGE="${PATHB_EVENTS_TEST:-$HERE/../src/control/pathb_events.py}"
TMP=$(mktemp -d "${TMPDIR:-/tmp}/pathbev.XXXXXX") || exit 1

P=0; F=0
ok(){ echo "EVENT $1 exp=$2 got=$2 PASS"; P=$((P+1)); }
no(){ echo "EVENT $1 exp=$2 got=$3 FAIL"; F=$((F+1)); }
chk(){ if [ "$2" = "1" ]; then ok "$1" "$3"; else no "$1" "$3" "${4:-no}"; fi; }

cleanup(){
  [ -n "${BPID:-}" ] && kill "$BPID" 2>/dev/null
  [ -n "${SPID:-}" ] && kill "$SPID" 2>/dev/null
  rm -rf "$TMP"
}
trap 'cleanup; exit 1' INT TERM HUP

PY=python3
command -v "$PY" >/dev/null 2>&1 || PY=python

EVSOCK="$TMP/event.sock"
LINES="$TMP/event.lines"
ASK="$TMP/ask.sock"
LOG="$TMP/bridge.log"

# a FAKE SHIM for E4: answers `describe` with one datagram, like the real one
cat >"$TMP/fake_shim.py" <<'PYEOF'
import os
import socket
import sys
import time

path = sys.argv[1]
reply = sys.argv[2].encode()
try:
    os.unlink(path)
except OSError:
    pass
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.bind(path)
s.settimeout(10)
deadline = time.time() + 10
while time.time() < deadline:
    try:
        data, addr = s.recvfrom(256)
    except socket.timeout:
        break
    except OSError:
        continue
    if data == b"describe":
        try:
            s.sendto(reply, addr)
        except OSError:
            pass
PYEOF

bstop(){ [ -n "${BPID:-}" ] && kill "$BPID" 2>/dev/null && wait "$BPID" 2>/dev/null; BPID=""; }
bwait(){ _i=0; while [ "$_i" -lt 40 ]; do [ -S "$EVSOCK" ] && return 0; sleep 0.05; _i=$((_i+1)); done; return 1; }
send(){ python3 - "$EVSOCK" "$1" <<'PYEOF'
import socket
import sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.sendto(sys.argv[2].encode(), sys.argv[1])
PYEOF
}

echo "############ E0: the bridge compiles ############"
"$PY" -c "import ast,sys; ast.parse(open(sys.argv[1]).read())" "$BRIDGE" 2>/dev/null \
  && chk e0_compiles 1 "ast ok" || chk e0_compiles 0 "ast parse failed"

echo
echo "############ E1: the py2 exception classes are named ############"
# on 2.7 socket.error is NOT an OSError (it is an IOError subclass); every
# SOCKET call must be wrapped in an except naming socket.error, or the bridge
# crash-loops on the unit while the desk stays green.  (The os.* calls are
# plain OSError on both pythons and keep their simple handler.)
_s=$(grep -cE "sendto\(|recv\(" "$BRIDGE")
_n=$(grep -c "except (OSError, IOError, socket.error)" "$BRIDGE")
[ "$_n" -eq "$_s" ] && [ "$_s" -gt 0 ] \
  && chk e1_py2_socket_guards 1 "$_s/$_s socket sites guarded" \
  || chk e1_py2_socket_guards 0 "$_n guards for $_s socket sites"
grep -q "except (IOError, OSError)" "$BRIDGE" \
  && chk e1_py2_file_guard 1 "the file-write except names IOError" \
  || chk e1_py2_file_guard 0 "file-write except lost IOError"

echo
echo "############ E2: a missing ask socket is tolerated (the 6051-restart bug) ############"
rm -f "$ASK"                       # the ask socket does NOT exist
: >"$LOG"
"$PY" "$BRIDGE" "$EVSOCK" "$LINES" "$ASK" >>"$LOG" 2>&1 &
BPID=$!
bwait || { chk e2_socket_bound 0 "no event socket"; }
[ -S "$EVSOCK" ] && chk e2_socket_bound 1 "event socket bound"
sleep 1.0
kill -0 "$BPID" 2>/dev/null && chk e2_bridge_alive 1 "alive after the failed describe" || chk e2_bridge_alive 0 "the bridge died"
! grep -q "Traceback" "$LOG" && chk e2_no_traceback 1 "no traceback" || chk e2_no_traceback 0 "$(head -2 "$LOG")"

echo
echo "############ E3: datagrams are relayed one line each ############"
send "session_started"
sleep 0.4
send "session_finalized"
sleep 0.4
[ "$(cat "$LINES" 2>/dev/null)" = "session_started
session_finalized" ] \
  && chk e3_relay_in_order 1 "two lines, in order" || chk e3_relay_in_order 0 "$(cat "$LINES" 2>/dev/null | tr '\n' '|')"
bstop

echo
echo "############ E4: the describe re-ask is answered and relayed ############"
rm -f "$LINES" "$EVSOCK"
python3 "$TMP/fake_shim.py" "$ASK" "session_started" >>"$LOG" 2>&1 &
SPID=$!
sleep 0.3
"$PY" "$BRIDGE" "$EVSOCK" "$LINES" "$ASK" >>"$LOG" 2>&1 &
BPID=$!
bwait || { chk e4_socket_bound 0 "no event socket"; }
_i=0; while [ "$_i" -lt 40 ] && [ ! -s "$LINES" ]; do sleep 0.05; _i=$((_i+1)); done
[ "$(cat "$LINES" 2>/dev/null)" = "session_started" ] \
  && chk e4_describe_answer_relayed 1 "the shim's answer arrived as a line" \
  || chk e4_describe_answer_relayed 0 "$(cat "$LINES" 2>/dev/null | tr '\n' '|')"
kill "$SPID" 2>/dev/null; SPID=""
bstop

echo
echo "############ E5: under python2, if this machine has one ############"
if command -v python2 >/dev/null 2>&1; then
  rm -f "$LINES" "$EVSOCK" "$ASK"
  : >"$LOG"
  python2 "$BRIDGE" "$EVSOCK" "$LINES" "$ASK" >>"$LOG" 2>&1 &
  BPID=$!
  bwait || { chk e5_socket_bound 0 "no event socket"; }
  [ -S "$EVSOCK" ] && chk e5_socket_bound 1 "event socket bound"
  sleep 1.0
  kill -0 "$BPID" 2>/dev/null && chk e5_py2_alive 1 "alive under 2.7 semantics" || chk e5_py2_alive 0 "the bridge died under py2"
  ! grep -q "Traceback" "$LOG" && chk e5_no_traceback 1 "no traceback under py2" || chk e5_no_traceback 0 "$(head -2 "$LOG")"
  bstop
else
  echo "EVENT e5_py2_alive SKIP (no python2 on this desk -- the source assertions in E1 carry the py2 contract)"
fi

echo
echo "============================================================"
echo "events bridge bench: PASS=$P FAIL=$F   (temp: $TMP)"
echo "============================================================"
[ "$F" = "0" ] && { cleanup; trap - INT TERM HUP; exit 0; }
exit 1
