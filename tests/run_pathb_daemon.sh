#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# run_pathb_daemon.sh -- desk bench for pathb_daemon.sh + pathbctl (2026-11-02)
#
# No car, no unit, no injection: the sender, the RSI handover and the kernel port
# check are all replaced by seam scripts that keep a LOG OF WHAT HAPPENED AND IN
# WHAT ORDER.  That order is the thing under test -- the two invariants paid for
# on the car are "park before bind" and "unbind before hand back", and an
# assertion on a state name cannot see either of them.
#
# The session signal is the shim's event feed (pathb_event.lines on the unit,
# written by the pathb_events.py bridge); the bench writes that file directly,
# which is exactly what the bridge produces.
#
#   D0   both scripts are syntactically valid for /bin/sh
#   D1   no events -> nothing is touched (no park, no bind)
#   D2   session_started -> TAKEOVER -> ACTIVE, park BEFORE bind
#   D3   with the car's nav still streaming, bind happens only after park
#   D4   session_finalized -> RELEASE, unbind BEFORE hand back, nav gets the port
#   D5   session_failed while ACTIVE -> RELEASE, unbind BEFORE hand back
#   D6   `pathbctl release` while ACTIVE hands the cluster back
#   D7   park fails after we bound -> we give the port straight back
#   D8   the pause marker stops any takeover; a session_started while paused
#        does nothing, and the daemon survives it
#   D9   a second daemon refuses to run (single instance)
#   D10  restart with a sender that still holds the port -> reconcile releases
#   D11  the sender dying while ACTIVE -> release, then a new sender
#   D12  the state file carries the fields the CLI needs
#   D13  the CLI reports the daemon and its state
#   D14  a hand-back that fails must NOT report IDLE (it degrades, then recovers)
#   D15  a takeover that fails before we bind leaves IDLE with the nav restored
#   D16  session_finalized with nothing held does nothing (the daemon-restart
#        case: it must not unbind or hand back a cluster it never took)
#   D17  STALE EVENT LINES ARE TRUNCATED ON START: a previous run's edges in
#        pathb_event.lines must not be replayed (2026-12-17: a stale
#        session-finalized released a fresh ACTIVE cluster at restart); the
#        current session state comes from the bridge's describe re-ask only
#
# Usage: sh tests/run_pathb_daemon.sh
# ============================================================================
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
KIT="$(cd "$HERE/../src/control" && pwd)"
DAEMON="$KIT/pathb_daemon.sh"
CLI="$KIT/pathbctl"
TMP=$(mktemp -d "${TMPDIR:-/tmp}/pathbd.XXXXXX") || exit 1

P=0; F=0
ok(){ echo "DAEMON $1 exp=$2 got=$2 PASS"; P=$((P+1)); }
no(){ echo "DAEMON $1 exp=$2 got=$3 FAIL"; F=$((F+1)); }
chk(){ if [ "$2" = "1" ]; then ok "$1" "$3"; else no "$1" "$3" "${4:-no}"; fi; }
has(){ grep -q "$2" "$3" 2>/dev/null && echo 1 || echo 0; }
first_line(){ grep -n "$1" "$2" 2>/dev/null | head -n 1 | cut -d: -f1; }

cleanup(){
  sh "$DAEMON" stop >/dev/null 2>&1
  [ -f "$TMP/pathb_sender.pid" ] && kill "$(cat "$TMP/pathb_sender.pid")" 2>/dev/null
  pkill -f "$TMP/fake_sender.sh" 2>/dev/null
  rm -rf "$TMP"
}
trap 'cleanup; exit 1' INT TERM HUP

# ---------------------------------------------------------------- the fakes
cat >"$TMP/fake_sender.sh" <<'FAKE'
#!/bin/sh
RAM=${PATHB_RAM:?PATHB_RAM must be set for the fake sender}
S=$RAM/pathb_conn.state
C=$RAM/pathb_sender.ctl
H=$RAM/port_held
O=$RAM/order.log
SOCK=$RAM/mib3cluster.sock
# Optionally bind a real 0700 Unix socket to verify SOCK_READY reset on restart
if [ "${FAKE_MAKE_SOCK:-0}" = "1" ]; then
  python3 - "$SOCK" <<'PY' &
import os, socket, sys, time
p = sys.argv[1]
try: os.unlink(p)
except OSError: pass
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.bind(p)
os.chmod(p, 0o700)
s.listen(1)
time.sleep(30)
PY
  _sockpid=$!
  trap 'kill $_sockpid 2>/dev/null; exit 0' INT TERM HUP EXIT
fi
conn=1; ready=1; bound=0; last=""
if [ -n "${FAKE_BOUND:-}" ]; then bound=$FAKE_BOUND; echo us >"$H"; fi
trap '[ "${bound:-0}" != "0" ] && [ "$(cat "$H" 2>/dev/null)" = "us" ] && rm -f "$H"; exit 0' TERM INT HUP
while :; do
  _c=""; [ -r "$C" ] && _c=$(cat "$C" 2>/dev/null)
  if [ "$_c" != "$last" ]; then
    last=$_c
    case "$_c" in
      bind*)   _p=${_c#bind }; _p=${_p# }
               if [ "$bound" = "0" ] && [ -n "$_p" ]; then
                 bound=$_p; echo us >"$H"; echo "bind $bound" >>"$O"
               fi ;;
      unbind*) if [ "$bound" != "0" ]; then
                 bound=0; [ "$(cat "$H" 2>/dev/null)" = "us" ] && rm -f "$H"
                 echo unbind >>"$O"
               fi ;;
    esac
  fi
  printf 'conn=%s ready=%s bound=%s au=42 out=42 ms=0 seq=1\n' \
         "$conn" "$ready" "$bound" >"$S.tmp.$$" && mv -f "$S.tmp.$$" "$S"
  sleep 0.1
done
FAKE
chmod +x "$TMP/fake_sender.sh"

cat >"$TMP/park.sh" <<'PARK'
#!/bin/sh
printf 'sport=%s w=%s h=%s\n' "${MIB3_DLV_SPORT:-}" "${MIB3_DLV_W:-}" "${MIB3_DLV_H:-}" >"$PATHB_RAM/park.env"
sleep "${PARK_MS:-0.2}"
echo park >>"$PATHB_RAM/order.log"
[ "${PARK_KEEP_PORT:-0}" = "1" ] || rm -f "$PATHB_RAM/port_held"
exit "${PARK_RC:-0}"
PARK
chmod +x "$TMP/park.sh"

cat >"$TMP/back.sh" <<'BACK'
#!/bin/sh
printf 'sport=%s w=%s h=%s\n' "${MIB3_DLV_SPORT:-}" "${MIB3_DLV_W:-}" "${MIB3_DLV_H:-}" >"$PATHB_RAM/back.env"
if [ -f "$PATHB_RAM/back_fail" ]; then
  echo "back-failed" >>"$PATHB_RAM/order.log"
  exit 1
fi
echo back >>"$PATHB_RAM/order.log"
echo mss >"$PATHB_RAM/port_held"
exit 0
BACK
chmod +x "$TMP/back.sh"

export PATHB_RAM="$TMP"
export PATHB_BENCH=1
export PATHB_PORT=42989
export PATHB_MUXER="$TMP/fake_sender.sh"
export PATHB_D_SENDER_COMM=sh
export PATHB_D_PARK_CMD="sh $TMP/park.sh"
export PATHB_D_BACK_CMD="sh $TMP/back.sh"
export PATHB_D_PORTFREE_CMD="[ ! -f $TMP/port_held ]"
export PATHB_DELIVER=/nonexistent
export PATHB_POLL_MS=100
export PATHB_TAKEOVER_MS=4000

ev(){ printf '%s\n' "$1" >>"$TMP/pathb_event.lines"; }
reset_all(){
  sh "$DAEMON" stop >/dev/null 2>&1
  [ -f "$TMP/pathb_sender.pid" ] && kill "$(cat "$TMP/pathb_sender.pid")" 2>/dev/null
  pkill -f "$TMP/fake_sender.sh" 2>/dev/null
  sleep 0.2
  rm -rf "$TMP/pathb_daemon.lock" "$TMP/hmilive" "$TMP/state"
  rm -f "$TMP"/pathb_sender.pid "$TMP"/pathb_conn.state "$TMP"/pathb_sender.ctl \
        "$TMP"/pathb_daemon.state "$TMP"/pathb_daemon.log "$TMP"/pathb_daemon.cmd \
        "$TMP"/pathb_daemon.pause "$TMP"/pathb_daemon.pid "$TMP"/order.log \
        "$TMP"/port_held "$TMP"/pathb_event.lines "$TMP"/back_fail \
        "$TMP"/park.env "$TMP"/back.env "$TMP"/pathb_sport "$TMP"/mib3cluster.sock \
        "$TMP"/pathb_sender.log "$TMP"/pathb_deliver.log \
        "$TMP"/wheel.pid "$TMP"/wheel_fake.pid "$TMP"/mib3shim.cfg \
        "$TMP"/carplay_enabled "$TMP"/carplay_mode "$TMP"/carplay_eta \
        "$TMP"/mib3zoom.sock
  pkill -f "$TMP/mib3wheel" 2>/dev/null
}
dstart(){ nohup sh "$DAEMON" run >"$TMP/daemon.stdout" 2>&1 & sleep 0.8; }
dstate(){ sed -n 's/^state=\([A-Z]*\).*/\1/p' "$TMP/pathb_daemon.state" 2>/dev/null; }
dfield(){ sed -n "s/.*$1=\\([^ ]*\\).*/\\1/p" "$TMP/pathb_daemon.state" 2>/dev/null; }
wait_state(){ _n=$(( $2 / 50 )); while [ "$_n" -gt 0 ]; do
    [ "$(dstate)" = "$1" ] && return 0; sleep 0.05; _n=$((_n-1)); done; return 1; }
take_active(){ ev session_started; wait_state ACTIVE 5000; }

echo "############ D0: syntax ############"
sh -n "$DAEMON" 2>/dev/null && chk d0_daemon_syntax 1 "sh -n" || chk d0_daemon_syntax 0 "sh -n failed"
sh -n "$CLI" 2>/dev/null && chk d0_cli_syntax 1 "sh -n" || chk d0_cli_syntax 0 "sh -n failed"

echo
echo "############ D1: no events, no action ############"
reset_all; dstart
sleep 1.2
chk d1_stays_idle "$( [ "$(dstate)" = "IDLE" ] && echo 1 || echo 0 )" "IDLE"
chk d1_no_park "$( [ -z "$(first_line park "$TMP/order.log")" ] && echo 1 || echo 0 )" "no park"
chk d1_no_bind "$( [ -z "$(first_line bind "$TMP/order.log")" ] && echo 1 || echo 0 )" "no bind"

echo
echo "############ D16: session_finalized with nothing held ############"
ev session_finalized
sleep 0.6
chk d16_no_unbind "$( [ -z "$(first_line unbind "$TMP/order.log")" ] && echo 1 || echo 0 )" "no unbind"
chk d16_no_back "$( [ -z "$(first_line back "$TMP/order.log")" ] && echo 1 || echo 0 )" "no hand back"
chk d16_still_idle "$( [ "$(dstate)" = "IDLE" ] && echo 1 || echo 0 )" "IDLE"
reset_all

echo
echo "############ D17: stale event lines are truncated on daemon start ############"
# 2026-12-17: a daemon restart replayed the PREVIOUS run's session edges, and a
# stale session-finalized released a fresh ACTIVE cluster the moment the new
# daemon started.  do_run must empty the file before the bridge re-arms; the
# session's CURRENT edge is re-asked via the bridge's describe, never replayed.
# (reset_all clears the file too, so the stale lines are written AFTER it -- the
# file must pre-exist the daemon, which is exactly the restart situation.)
reset_all
printf 'session_started\nsession_finalized\nsession_finalized\n' >"$TMP/pathb_event.lines"
dstart
sleep 1.2
chk d17_lines_truncated "$( [ ! -s "$TMP/pathb_event.lines" ] && echo 1 || echo 0 )" "lines file emptied"
chk d17_no_back "$( [ -z "$(first_line back "$TMP/order.log")" ] && echo 1 || echo 0 )" "no hand back from stale edges"
chk d17_stays_idle "$( [ "$(dstate)" = "IDLE" ] && echo 1 || echo 0 )" "IDLE"
chk d17_truncation_logged "$( has x 'stale event lines truncated' "$TMP/pathb_daemon.log" )" "logged"
# fresh events still flow after the truncation
printf 'mss\n' >"$TMP/port_held"
ev session_started
if wait_state ACTIVE 5000; then chk d17_live_events_ok 1 "ACTIVE after truncation"; else chk d17_live_events_ok 0 "$(dstate)"; fi
reset_all

echo
echo "############ D2/D3: session_started -> takeover, park BEFORE bind ############"
printf 'mss\n' >"$TMP/port_held"        # the car's nav owns the port
dstart
ev session_started
if wait_state ACTIVE 5000; then chk d2_reaches_active 1 "ACTIVE"; else chk d2_reaches_active 0 "$(dstate)"; fi
_p=$(first_line park "$TMP/order.log"); _b=$(first_line bind "$TMP/order.log")
chk d2_park_happened "$( [ -n "$_p" ] && echo 1 || echo 0 )" "park in the order log"
chk d2_bind_happened "$( [ -n "$_b" ] && echo 1 || echo 0 )" "bind in the order log"
chk d3_park_before_bind "$( [ -n "$_p" ] && [ -n "$_b" ] && [ "$_p" -lt "$_b" ] && echo 1 || echo 0 )" "park ($_p) < bind ($_b)"
chk d2_state_bound "$( [ "$(dfield bound)" = "42989" ] && echo 1 || echo 0 )" "bound=42989"
chk d3_port_ours "$( [ "$(cat "$TMP/port_held" 2>/dev/null)" = "us" ] && echo 1 || echo 0 )" "port held by us"

echo
echo "############ D4: session_finalized -> release, unbind BEFORE hand back ############"
ev session_finalized
sleep 0.3
if wait_state IDLE 6000; then chk d4_back_to_idle 1 "IDLE"; else chk d4_back_to_idle 0 "$(dstate)"; fi
_u=$(first_line unbind "$TMP/order.log"); _k=$(first_line back "$TMP/order.log")
chk d4_unbind_before_back "$( [ -n "$_u" ] && [ -n "$_k" ] && [ "$_u" -lt "$_k" ] && echo 1 || echo 0 )" "unbind ($_u) < back ($_k)"
chk d4_nav_has_the_port "$( [ "$(cat "$TMP/port_held" 2>/dev/null)" = "mss" ] && echo 1 || echo 0 )" "port back to MS-S"
chk d4_reason_logged "$( has x 'session-finalized' "$TMP/pathb_daemon.log" )" "logged as session-finalized"
reset_all

echo
echo "############ D5: session_failed -> release, unbind BEFORE hand back ############"
printf 'mss\n' >"$TMP/port_held"
dstart
take_active >/dev/null 2>&1
chk d5_was_active "$( [ "$(dstate)" = "ACTIVE" ] && echo 1 || echo 0 )" "ACTIVE first"
ev session_failed
sleep 0.3
if wait_state IDLE 6000; then chk d5_back_to_idle 1 "IDLE"; else chk d5_back_to_idle 0 "$(dstate)"; fi
_u=$(first_line unbind "$TMP/order.log"); _k=$(first_line back "$TMP/order.log")
chk d5_unbind_before_back "$( [ -n "$_u" ] && [ -n "$_k" ] && [ "$_u" -lt "$_k" ] && echo 1 || echo 0 )" "unbind ($_u) < back ($_k)"
chk d5_nav_has_the_port "$( [ "$(cat "$TMP/port_held" 2>/dev/null)" = "mss" ] && echo 1 || echo 0 )" "port back to MS-S"
chk d5_reason_logged "$( has x 'session-failed' "$TMP/pathb_daemon.log" )" "logged as session-failed"
reset_all

echo
echo "############ D6: pathbctl release while ACTIVE ############"
dstart
take_active >/dev/null 2>&1
PATHB_RAM="$TMP" sh "$CLI" release >/dev/null 2>&1
if wait_state IDLE 6000; then chk d6_operator_release 1 "IDLE after release"; else chk d6_operator_release 0 "$(dstate)"; fi
chk d6_back_called "$( [ -n "$(first_line back "$TMP/order.log")" ] && echo 1 || echo 0 )" "hand-back ran"
chk d6_reason_logged "$( has x 'operator' "$TMP/pathb_daemon.log" )" "logged as operator"
reset_all

echo
echo "############ D7: park fails after we bound -> give the port back ############"
export PARK_RC=1
dstart
take_active >/dev/null 2>&1
sleep 2
chk d7_bind_happened "$( [ -n "$(first_line bind "$TMP/order.log")" ] && echo 1 || echo 0 )" "bound first"
chk d7_unbound_again "$( [ -n "$(first_line unbind "$TMP/order.log")" ] && echo 1 || echo 0 )" "released the port"
chk d7_handed_back "$( [ -n "$(first_line back "$TMP/order.log")" ] && echo 1 || echo 0 )" "handed the cluster back"
chk d7_not_active "$( [ "$(dstate)" != "ACTIVE" ] && echo 1 || echo 0 )" "not ACTIVE ($(dstate))"
unset PARK_RC
reset_all

echo
echo "############ D8: the pause marker ############"
: >"$TMP/pathb_daemon.pause"
dstart
ev session_started
sleep 1.2
chk d8_no_takeover "$( [ -z "$(first_line bind "$TMP/order.log")" ] && echo 1 || echo 0 )" "no bind"
chk d8_idle "$( [ "$(dstate)" = "IDLE" ] && echo 1 || echo 0 )" "IDLE"
# THE DAEMON MUST STILL BE ALIVE.  An early version left the tick with `break`,
# which exits the loop this function is called from: pausing would silently kill
# the supervisor, and "stayed IDLE" would still have looked correct.
chk d8_daemon_alive "$( kill -0 "$(cat "$TMP/pathb_daemon.pid" 2>/dev/null)" 2>/dev/null && echo 1 || echo 0 )" "still running"
rm -f "$TMP/pathb_daemon.pause"
ev session_started
if wait_state ACTIVE 5000; then chk d8_resumes 1 "ACTIVE after resume"; else chk d8_resumes 0 "$(dstate)"; fi
reset_all

echo
echo "############ D9: single instance ############"
dstart
sh "$DAEMON" run >"$TMP/second.out" 2>&1 &
_sec=$!
sleep 0.8
kill -9 "$_sec" 2>/dev/null
chk d9_refuses_second "$( has x 'already running' "$TMP/second.out" )" "the second instance refused"
chk d9_first_alive "$( kill -0 "$(cat "$TMP/pathb_daemon.pid" 2>/dev/null)" 2>/dev/null && echo 1 || echo 0 )" "first still running"
reset_all

echo
echo "############ D10: restart with a sender still holding the port ############"
FAKE_BOUND=42989 nohup sh "$TMP/fake_sender.sh" >/dev/null 2>&1 &
_fpid=$!
sleep 0.4
printf '%s\n' "$_fpid" >"$TMP/pathb_sender.pid"
dstart
_i=0
while [ "$_i" -lt 80 ]; do
  grep -q back "$TMP/order.log" 2>/dev/null && break
  sleep 0.05; _i=$((_i+1))
done
# D10 asserts the INVARIANT, not the mechanism.  The supervisor stops the
# orphaned sender first (a restarted daemon must never leave a pre-fix sender
# running), and stopping it frees the port, so there is no live process left to
# receive an "unbind" -- an assertion on that line was asserting a mechanism the
# code no longer uses.  What must be true: the orphan is gone, the cluster is
# handed back, and the decision is logged as a reconcile.
chk d10_orphan_stopped "$( kill -0 "$_fpid" 2>/dev/null && echo 0 || echo 1 )" "stopped the orphaned sender"
chk d10_handed_back "$( [ -n "$(first_line back "$TMP/order.log")" ] && echo 1 || echo 0 )" "handed the cluster back"
chk d10_reconciled "$( has x 'reconcile' "$TMP/pathb_daemon.log" )" "logged as reconcile"
reset_all

echo
echo "############ D11: the sender dying while ACTIVE ############"
dstart
take_active >/dev/null 2>&1
_spid=$(cat "$TMP/pathb_sender.pid" 2>/dev/null)
kill -9 "$_spid" 2>/dev/null
sleep 2
chk d11_not_active "$( [ "$(dstate)" != "ACTIVE" ] && echo 1 || echo 0 )" "left ACTIVE ($(dstate))"
chk d11_handed_back "$( [ -n "$(first_line back "$TMP/order.log")" ] && echo 1 || echo 0 )" "handed the cluster back"
_s2=$(cat "$TMP/pathb_sender.pid" 2>/dev/null)
chk d11_sender_restarted "$( [ -n "$_s2" ] && [ "$_s2" != "$_spid" ] && kill -0 "$_s2" 2>/dev/null && echo 1 || echo 0 )" "a new sender ($_s2)"
reset_all

echo
echo "############ D14: a hand-back that fails must NOT look like IDLE ############"
: >"$TMP/back_fail"
dstart
take_active >/dev/null 2>&1
ev session_finalized
sleep 0.3
_i=0; while [ "$_i" -lt 100 ]; do
  [ "$(dstate)" = "DEGRADED" ] && break; sleep 0.05; _i=$((_i+1)); done
chk d14_degrades "$( [ "$(dstate)" = "DEGRADED" ] && echo 1 || echo 0 )" "DEGRADED ($(dstate))"
chk d14_not_idle "$( [ "$(dstate)" != "IDLE" ] && echo 1 || echo 0 )" "not IDLE while bound"
# and it recovers by itself once the RSI answers again
rm -f "$TMP/back_fail"
_i=0; while [ "$_i" -lt 200 ]; do
  [ "$(dstate)" = "IDLE" ] && break; sleep 0.05; _i=$((_i+1)); done
chk d14_recovers "$( [ "$(dstate)" = "IDLE" ] && echo 1 || echo 0 )" "IDLE after the retry ($(dstate))"
reset_all

echo
echo "############ D15: a takeover that fails BEFORE we bind ############"
# The park fails and the port is still MS-S's.  A busy port is then CORRECT, and
# this must end in IDLE (nav intact), not DEGRADED.
export PARK_RC=1 PARK_KEEP_PORT=1
printf 'mss\n' >"$TMP/port_held"
dstart
ev session_started
_i=0; while [ "$_i" -lt 200 ]; do
  [ "$(dstate)" = "IDLE" ] && [ -n "$(first_line park "$TMP/order.log")" ] && break
  sleep 0.05; _i=$((_i+1))
done
chk d15_never_bound "$( [ -z "$(first_line bind "$TMP/order.log")" ] && echo 1 || echo 0 )" "no bind"
chk d15_stays_idle "$( [ "$(dstate)" = "IDLE" ] && echo 1 || echo 0 )" "IDLE ($(dstate))"
chk d15_handed_back "$( [ -n "$(first_line back "$TMP/order.log")" ] && echo 1 || echo 0 )" "nav restored anyway"
unset PARK_RC PARK_KEEP_PORT
reset_all

echo
echo "############ D12/D13: the state file and the CLI ############"
dstart
take_active >/dev/null 2>&1
_line=$(cat "$TMP/pathb_daemon.state" 2>/dev/null)
chk d12_state_field "$( printf '%s' "$_line" | grep -q '^state=' && echo 1 || echo 0 )" "state="
chk d12_since_field "$( printf '%s' "$_line" | grep -q 'since_ms=' && echo 1 || echo 0 )" "since_ms="
chk d12_port_field "$( printf '%s' "$_line" | grep -q 'port=' && echo 1 || echo 0 )" "port="
chk d12_sender_field "$( printf '%s' "$_line" | grep -q 'sender=' && echo 1 || echo 0 )" "sender="
_out=$(PATHB_RAM="$TMP" sh "$CLI" status 2>&1)
chk d13_cli_runs "$( printf '%s' "$_out" | grep -q 'Path B' && echo 1 || echo 0 )" "CLI printed a report"
chk d13_cli_shows_state "$( printf '%s' "$_out" | grep -q 'ACTIVE' && echo 1 || echo 0 )" "CLI shows ACTIVE"
chk d13_cli_shows_ours "$( printf '%s' "$_out" | grep -q 'OURS' && echo 1 || echo 0 )" "CLI says the cluster is ours"
reset_all

echo
echo "############ D18: dynamic non-42989 MS-S port + cluster dims forwarded ############"
_saved_port=$PATHB_PORT
export PATHB_PORT=43102
printf 'mss\n' >"$TMP/port_held"
dstart
take_active >/dev/null 2>&1
chk d18_active_non42989 "$( [ "$(dstate)" = "ACTIVE" ] && [ "$(dfield bound)" = "43102" ] && echo 1 || echo 0 )" "ACTIVE on udp/43102"
chk d18_park_got_port "$( grep -q 'sport=43102 w=1280 h=480' "$TMP/park.env" 2>/dev/null && echo 1 || echo 0 )" "park received sport=43102 w=1280 h=480"
ev session_finalized
wait_state IDLE 5000 >/dev/null 2>&1
chk d18_back_got_port "$( grep -q 'sport=43102 w=1280 h=480' "$TMP/back.env" 2>/dev/null && echo 1 || echo 0 )" "back received sport=43102 w=1280 h=480"
export PATHB_PORT=$_saved_port
reset_all

echo
echo "############ D19: session_started while paused -> pathbctl resume takes over ############"
: >"$TMP/pathb_daemon.pause"
dstart
ev session_started
sleep 0.6
chk d19_stays_idle_paused "$( [ "$(dstate)" = "IDLE" ] && echo 1 || echo 0 )" "IDLE while paused"
PATHB_RAM="$TMP" sh "$CLI" resume >/dev/null 2>&1
if wait_state ACTIVE 5000; then chk d19_resumes_without_new_event 1 "ACTIVE on pathbctl resume alone"; else chk d19_resumes_without_new_event 0 "$(dstate)"; fi
reset_all

echo
echo "############ D20: cold-boot session_started BEFORE port discovery ############"
unset PATHB_PORT
export PATHB_DISC_MS=250
dstart
ev session_started
sleep 0.5
chk d20_waits_for_port "$( [ "$(dstate)" = "IDLE" ] && echo 1 || echo 0 )" "stays IDLE while port unknown"
printf '43210\n' >"$TMP/pathb_sport"
if wait_state ACTIVE 5000; then chk d20_arms_when_port_arrives 1 "ACTIVE on udp/43210 once discovered"; else chk d20_arms_when_port_arrives 0 "$(dstate)"; fi
chk d20_bound_43210 "$( [ "$(dfield bound)" = "43210" ] && echo 1 || echo 0 )" "bound=43210"
export PATHB_PORT=$_saved_port
unset PATHB_DISC_MS
reset_all

echo
echo "############ D21: sender restart re-chmods recreated Unix socket (SOCK_READY=0) ############"
export FAKE_MAKE_SOCK=1
dstart
_i=0; while [ "$_i" -lt 40 ] && [ ! -S "$TMP/mib3cluster.sock" ]; do sleep 0.05; _i=$((_i+1)); done
sleep 0.3
_m1=$(stat -f '%Lp' "$TMP/mib3cluster.sock" 2>/dev/null || stat -c '%a' "$TMP/mib3cluster.sock" 2>/dev/null)
chk d21_initial_sock_777 "$( [ "$_m1" = "777" ] && echo 1 || echo 0 )" "initial socket chmod 777 (got $_m1)"
_sp1=$(cat "$TMP/pathb_sender.pid" 2>/dev/null)
kill -9 "$_sp1" 2>/dev/null
rm -f "$TMP/mib3cluster.sock"
_i=0; while [ "$_i" -lt 60 ]; do
  _sp2=$(cat "$TMP/pathb_sender.pid" 2>/dev/null)
  [ -n "${_sp2:-}" ] && [ "$_sp2" != "$_sp1" ] && [ -S "$TMP/mib3cluster.sock" ] && break
  sleep 0.05; _i=$((_i+1))
done
sleep 0.4
_m2=$(stat -f '%Lp' "$TMP/mib3cluster.sock" 2>/dev/null || stat -c '%a' "$TMP/mib3cluster.sock" 2>/dev/null)
chk d21_restarted_sock_777 "$( [ "$_m2" = "777" ] && echo 1 || echo 0 )" "restarted sender socket chmod 777 (got $_m2)"
unset FAKE_MAKE_SOCK
reset_all

echo
echo "############ D22: simultaneous started+finalized in one batch is a clean no-op ############"
dstart
printf 'session_started\nsession_finalized\n' >>"$TMP/pathb_event.lines"
sleep 0.8
chk d22_no_park "$( [ -z "$(first_line park "$TMP/order.log")" ] && echo 1 || echo 0 )" "no wasted park"
chk d22_no_bind "$( [ -z "$(first_line bind "$TMP/order.log")" ] && echo 1 || echo 0 )" "no wasted bind"
chk d22_stays_idle "$( [ "$(dstate)" = "IDLE" ] && echo 1 || echo 0 )" "IDLE"
reset_all

echo
echo "############ D23: hung park subshell is killed on takeover deadline ############"
export PARK_MS=20 PARK_KEEP_PORT=1 PATHB_TAKEOVER_MS=700
printf 'mss\n' >"$TMP/port_held"
dstart
_t0=$(date +%s)
ev session_started
sleep 1.6
_t1=$(date +%s)
chk d23_bounded_fail "$( [ $(( _t1 - _t0 )) -lt 8 ] && [ "$(dstate)" = "IDLE" ] && echo 1 || echo 0 )" "returned to IDLE without hanging 20s"
unset PARK_MS PARK_KEEP_PORT
export PATHB_TAKEOVER_MS=4000
reset_all

echo
echo "############ D24: supporting scripts syntax + opt-in oracle default ############"
sh -n "$KIT/deliver_ctl.sh" 2>/dev/null && chk d24_deliver_syntax 1 "deliver_ctl.sh sh -n" || chk d24_deliver_syntax 0 "syntax error"
sh -n "$KIT/wheel_zoom.sh" 2>/dev/null && chk d24_wheel_syntax 1 "wheel_zoom.sh sh -n" || chk d24_wheel_syntax 0 "syntax error"
dstart
chk d24_oracle_off_default "$( has x 'oracle=0' "$TMP/pathb_daemon.log" )" "oracle=0 by default (no 8 MB/min log hose)"
reset_all

echo
echo "############ D25: operator resume from DEGRADED recovers ############"
reset_all
: >"$TMP/back_fail"
printf 'mss\n' >"$TMP/port_held"
dstart
take_active >/dev/null 2>&1
ev session_finalized
_i=0; while [ "$_i" -lt 100 ]; do
  [ "$(dstate)" = "DEGRADED" ] && break; sleep 0.05; _i=$((_i+1)); done
chk d25_degraded "$( [ "$(dstate)" = "DEGRADED" ] && echo 1 || echo 0 )" "DEGRADED ($(dstate))"
rm -f "$TMP/back_fail"
PATHB_RAM="$TMP" sh "$CLI" resume >/dev/null 2>&1
if wait_state ACTIVE 7000; then chk d25_resume_from_degraded 1 "ACTIVE after resume from DEGRADED"; else chk d25_resume_from_degraded 0 "$(dstate)"; fi
chk d25_logged_recover "$( has x 'clearing DEGRADED' "$TMP/pathb_daemon.log" )" "recovery path logged"
reset_all

echo
echo "############ D26: repark tick while ACTIVE sees a re-created nav element ############"
reset_all
export PATHB_D_REPARK_CMD="printf 'REPARK: nav element appeared while active -- deleting nav\\n'"
export PATHB_REPARK_MS=100
printf 'mss\n' >"$TMP/port_held"
dstart
take_active >/dev/null 2>&1
sleep 0.8
chk d26_repark_logged "$( has x 'ACTIVE: nav element was re-created -- re-parked' "$TMP/pathb_daemon.log" )" "repark event logged"
chk d26_repark_output "$( has x 'REPARK: nav element appeared' "$TMP/pathb_deliver.log" )" "deliver output archived"
chk d26_still_active "$( [ "$(dstate)" = "ACTIVE" ] && echo 1 || echo 0 )" "still ACTIVE"
unset PATHB_D_REPARK_CMD PATHB_REPARK_MS
reset_all

echo
echo "############ D27: wheel watcher failure is visible and retried ############"
reset_all
cat >"$TMP/fake_wheel.sh" <<'WHEEL'
#!/bin/sh
R="$PATHB_RAM"
case "${1:-}" in
  labels) exit 0 ;;
  start)
    n=$(cat "$R/wheel_fail_count" 2>/dev/null || echo 0)
    if [ "$n" -gt 0 ]; then
      echo $((n-1)) >"$R/wheel_fail_count"
      echo "[wheel] maprenderer RSI endpoint not found"
      exit 1
    fi
    if [ -r "$MIB3_WHEEL_PIDFILE" ]; then
      _p=$(cat "$MIB3_WHEEL_PIDFILE" 2>/dev/null)
      if [ -n "$_p" ] && kill -0 "$_p" 2>/dev/null; then
        echo "already running (pid $_p)"; exit 0
      fi
    fi
    printf '#!/bin/sh\nexec /bin/sleep 300\n' >"$R/mib3wheel"
    chmod +x "$R/mib3wheel"
    "$R/mib3wheel" >/dev/null 2>&1 &
    _p=$!
    echo "$_p" >"$MIB3_WHEEL_PIDFILE"
    echo "running (pid $_p)"
    exit 0 ;;
  stop)
    if [ -r "$MIB3_WHEEL_PIDFILE" ]; then
      kill "$(cat "$MIB3_WHEEL_PIDFILE" 2>/dev/null)" 2>/dev/null || true
      rm -f "$MIB3_WHEEL_PIDFILE"
    fi
    exit 0 ;;
esac
exit 0
WHEEL
chmod +x "$TMP/fake_wheel.sh"
printf '2\n' >"$TMP/wheel_fail_count"
export PATHB_WHEEL_SH="$TMP/fake_wheel.sh"
export PATHB_WHEEL_RETRY_MS=200 PATHB_WHEEL_CHECK_MS=200
export MIB3_WHEEL_PIDFILE="$TMP/wheel.pid"
dstart
_i=0; while [ "$_i" -lt 100 ]; do
  grep -q 'wheel: watcher ready' "$TMP/pathb_daemon.log" 2>/dev/null && break
  sleep 0.05; _i=$((_i+1)); done
chk d27_failure_logged "$( has x 'wheel: start failed' "$TMP/pathb_daemon.log" )" "start failure logged"
chk d27_retry_became_ready "$( has x 'wheel: watcher ready' "$TMP/pathb_daemon.log" )" "retry succeeded"
_i=0; while [ "$_i" -lt 100 ]; do
  grep -q 'wheel=ready' "$TMP/pathb_daemon.state" 2>/dev/null && break
  sleep 0.05; _i=$((_i+1)); done
chk d27_state_wheel_ready "$( has x 'wheel=ready' "$TMP/pathb_daemon.state" )" "state reports wheel=ready"
# kill the watcher: the daemon must notice and restart it
kill "$(cat "$MIB3_WHEEL_PIDFILE" 2>/dev/null)" 2>/dev/null
rm -f "$MIB3_WHEEL_PIDFILE"
_i=0; while [ "$_i" -lt 100 ]; do
  grep -q 'watcher is no longer running' "$TMP/pathb_daemon.log" 2>/dev/null && break
  sleep 0.05; _i=$((_i+1)); done
chk d27_death_detected "$( has x 'watcher is no longer running' "$TMP/pathb_daemon.log" )" "watcher death detected"
_i=0; while [ "$_i" -lt 100 ]; do
  _rn=$(grep -c 'wheel: watcher ready' "$TMP/pathb_daemon.log" 2>/dev/null); [ -n "$_rn" ] || _rn=0
  [ "$_rn" -ge 2 ] && break
  sleep 0.05; _i=$((_i+1)); done
_rcnt=$(grep -c 'wheel: watcher ready' "$TMP/pathb_daemon.log" 2>/dev/null); [ -n "$_rcnt" ] || _rcnt=0
chk d27_restarted "$( [ "$_rcnt" -ge 2 ] && echo 1 || echo 0 )" "watcher restarted"
unset PATHB_WHEEL_SH PATHB_WHEEL_RETRY_MS PATHB_WHEEL_CHECK_MS MIB3_WHEEL_PIDFILE
reset_all

echo
echo "############ D28: watcher + daemon toggle off/on end to end ############"
reset_all
export MIB3_ENV_SH="$KIT/mib3_env.sh"
export MIB3_HOST_PY="$(cd "$HERE/.." && pwd)/src/control/mib3_host.py"
export MIB3_SHIM_CFG="$TMP/mib3shim.cfg"
export MIB3_STATE_DIR="$TMP/state"
mkdir -p "$TMP/state"
printf 'on\n' >"$TMP/carplay_enabled"
printf 'center\n' >"$TMP/carplay_mode"
printf 'off\n' >"$TMP/carplay_eta"
printf 'on\n' >"$TMP/state/enabled"
printf 'center\n' >"$TMP/state/mode"
printf 'off\n' >"$TMP/state/eta"
printf 'mss\n' >"$TMP/port_held"
dstart
take_active >/dev/null 2>&1
nohup sh "$HERE/../src/hmi/carplay_mode_watch.sh" >"$TMP/watcher.out" 2>&1 &
_WPID=$!
_i=0; while [ "$_i" -lt 100 ]; do
  [ -s "$TMP/hmilive/carplay_mode_apply.log" ] && break
  sleep 0.05; _i=$((_i+1)); done
sleep 0.5
chk d28_started_active "$( [ "$(dstate)" = "ACTIVE" ] && echo 1 || echo 0 )" "ACTIVE before toggle"
printf 'off\n' >"$TMP/carplay_enabled"
if wait_state IDLE 7000; then chk d28_toggle_off_releases 1 "IDLE after toggle off"; else chk d28_toggle_off_releases 0 "$(dstate)"; fi
chk d28_pause_marker "$( [ -f "$TMP/pathb_daemon.pause" ] && echo 1 || echo 0 )" "pause marker present"
chk d28_persisted_off "$( [ "$(cat "$TMP/state/enabled" 2>/dev/null | tr -d ' \r\n')" = "off" ] && echo 1 || echo 0 )" "state persisted off"
printf 'on\n' >"$TMP/carplay_enabled"
if wait_state ACTIVE 7000; then chk d28_toggle_on_retakes 1 "ACTIVE after toggle on"; else chk d28_toggle_on_retakes 0 "$(dstate)"; fi
chk d28_pause_removed "$( [ ! -f "$TMP/pathb_daemon.pause" ] && echo 1 || echo 0 )" "pause marker removed"
chk d28_persisted_on "$( [ "$(cat "$TMP/state/enabled" 2>/dev/null | tr -d ' \r\n')" = "on" ] && echo 1 || echo 0 )" "state persisted on"
chk d28_watcher_logged "$( has x 'cluster_map=off' "$TMP/hmilive/carplay_mode_apply.log" )" "watcher logged off"
chk d28_watcher_resume_logged "$( has x 'cluster_map=on' "$TMP/hmilive/carplay_mode_apply.log" )" "watcher logged on"
kill "$_WPID" 2>/dev/null
unset MIB3_ENV_SH MIB3_HOST_PY MIB3_SHIM_CFG MIB3_STATE_DIR
reset_all

echo
echo "############ D29: watcher startup fails loudly without mib3_env.sh ############"
_TW="$TMP/watch_isolated"
mkdir -p "$_TW"
cp "$HERE/../src/hmi/carplay_mode_watch.sh" "$_TW/watch.sh"
PATHB_RAM="$_TW/ram" MIB3_MODE_LOG="$_TW/apply.log" MIB3_ENV_SH="/nonexistent/mib3_env.sh" \
  sh "$_TW/watch.sh" >/dev/null 2>&1
_wrc=$?
chk d29_missing_env_exits_nonzero "$( [ "$_wrc" != "0" ] && echo 1 || echo 0 )" "watcher exited non-zero (rc=$_wrc)"
chk d29_missing_env_logged "$( has x 'FATAL: mib3_env.sh could not be loaded' "$_TW/apply.log" )" "FATAL logged"
rm -rf "$_TW"

echo
echo "============================================================"
echo "Path B daemon bench: PASS=$P FAIL=$F   (temp: $TMP)"
echo "============================================================"
[ "$F" = "0" ] && { rm -rf "$TMP"; trap - INT TERM HUP; exit 0; }
exit 1
