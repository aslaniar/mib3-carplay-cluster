#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# pathb_daemon.sh -- Path B's resident supervisor.
#
# WHAT IT IS.  One process, one loop, four states (IDLE / TAKEOVER / ACTIVE /
# DEGRADED). It owns the lease on the cluster's video feed: either the car's
# own nav produces it, or we do. It decides strictly from session-edge events
# and kernel UDP table truth -- never from clocks or log parsing.
#
# THE CONTRACT (all paths under <ram>, default /dev/shm):
#   IN   pathb_event.lines   from pathb_events.py: one line per session edge
#                            (session_started / session_finalized / session_failed)
#   IN   pathb_conn.state    from mib3clusterstream: conn ready bound au out ms seq
#   IN   pathb_daemon.cmd    one-shot operator command ("release" | "resume")
#   IN   pathb_daemon.pause  present = never take over
#   IN   /proc/net/udp{,6}   kernel truth for port ownership
#   OUT  pathb_sender.ctl    "bind <port>" | "unbind" (written atomically)
#   OUT  pathb_daemon.state  what pathbctl reads (written atomically on change)
#   OUT  pathb_daemon.log    bounded decision log, monotonic ms
#
# THE INVARIANTS:
#   1. Never ACTIVE without a bound port.
#   2. Never hand the cluster back while we still hold the port.
#   3. Never leave the nav element deleted: every failure path runs RELEASE.
#   4. Every wait is CONDITION or DEADLINE.
#   5. Zero hardcoded MS-S port, cluster resolution, or uncapped RAM logs.
#
# USAGE:  sh pathb_daemon.sh run|once|status|stop
# ============================================================================
set -u

HERE=$(cd "$(dirname "$0")" 2>/dev/null && pwd || echo /tmp/kit)
RAM=${PATHB_RAM:-/dev/shm}
SOCK=${PATHB_SOCK:-$RAM/mib3cluster.sock}
STATE=$RAM/pathb_daemon.state
LOG=$RAM/pathb_daemon.log
PIDF=$RAM/pathb_daemon.pid
LOCKD=$RAM/pathb_daemon.lock
CMDF=$RAM/pathb_daemon.cmd
PAUSEF=$RAM/pathb_daemon.pause
SSTATE=${PATHB_SENDER_STATE:-$RAM/pathb_conn.state}
SCTL=${PATHB_SENDER_CTL:-$RAM/pathb_sender.ctl}
SPIDF=$RAM/pathb_sender.pid
SLOG=$RAM/pathb_sender.log
EVSOCK=${PATHB_EVENT_SOCK:-$RAM/pathb_event.sock}
EVLINES=$RAM/pathb_event.lines
EVPIDF=$RAM/pathb_events.pid
EVLOG=$RAM/pathb_events.log
MUXER=${PATHB_MUXER:-/tmp/kit/mib3clusterstream}
DELIVER=${PATHB_DELIVER:-$HERE/deliver_ctl.sh}
DELAYLOG=$RAM/pathb_deliver.log
DST=${PATHB_DST:-ff14::2:4%eth0.5}
GPORT=${PATHB_GROUP_PORT:-42800}
BENCH=${PATHB_BENCH:-0}
ORACLE_ENABLE=${PATHB_ORACLE:-0}    # diagnostics-only 8 MB/min log hose: opt-in!

POLL=${PATHB_POLL_MS:-200}
TAKEOVER_MS=${PATHB_TAKEOVER_MS:-25000}
DISC_MS=${PATHB_DISC_MS:-5000}
LOG_MAX=${PATHB_LOG_MAX:-65536}
SUBLOG_MAX=${PATHB_SUBLOG_MAX:-131072}

PARK_CMD=${PATHB_D_PARK_CMD:-}
BACK_CMD=${PATHB_D_BACK_CMD:-}
FREE_CMD=${PATHB_D_PORTFREE_CMD:-}

# Pre-compute sender comm name ONCE (zero forks per tick).
if [ -n "${PATHB_D_SENDER_COMM:-}" ]; then
  MUXER_COMM=$PATHB_D_SENDER_COMM
else
  _mb=${MUXER##*/}
  MUXER_COMM=${_mb%"${_mb#???????????????}"}
fi

# Always keep deliver_ctl breadcrumbs/locks in RAM and honor opt-in oracle flag
# BEFORE reconcile() or any handover runs.
MIB3_DLV_STICK=$RAM; export MIB3_DLV_STICK
MIB3_DLV_ORACLE=$ORACLE_ENABLE; export MIB3_DLV_ORACLE

# Runtime state (single instance, mutated only by the main loop)
ST=IDLE
ST_SINCE=0
ST_REASON=-
PORT=""
CLUSTER_W=1280
CLUSTER_H=480
DIMS_DONE=0
STARTED=0
SENDER_PID=""
BRIDGE_PID=""
KNOBS_PID=""
ORACLE_DONE=0
WHEEL_DONE=0
PREPARED=0
SOCK_READY=0
EV_READY=0
DISC_AT=0
EV_AT=0
S_ALIVE=0
S_CONN=0; S_READY=0; S_BOUND=0; S_AU=0; S_OUT=0; S_MS=0
SESSION_ACTIVE=0
NEED_TAKEOVER=0
WAS_PAUSED=0
RETRY_AT=0
TICK_N=0
LAST_STATE_LINE=""

# ------------------------------------------------------------------ plumbing
# Zero-fork monotonic milliseconds on Linux via shell builtin `read`.
now_ms(){
  _uf=${MIB3_DLV_UPTIME:-/proc/uptime}
  if [ -r "$_uf" ]; then
    _u=""; _rest=""
    read -r _u _rest <"$_uf" 2>/dev/null || _u=""
    _s=${_u%%.*}; case "$_s" in ''|*[!0-9]*) _s=0 ;; esac
    case "$_u" in *.*) _f=${_u#*.} ;; *) _f="" ;; esac
    _f=${_f}000; _f=${_f%"${_f#???}"}
    _f=${_f#0}; _f=${_f#0}; _f=${_f#0}
    printf '%s' "$(( _s * 1000 + ${_f:-0} ))"
    return 0
  fi
  if command -v perl >/dev/null 2>&1; then
    _p=$(perl -MTime::HiRes=time -e 'printf "%d", time()*1000' 2>/dev/null)
    case "${_p:-}" in ''|*[!0-9]*) ;; *) printf '%s' "$_p"; return 0 ;; esac
  fi
  _n=$(date +%s 2>/dev/null); case "${_n:-}" in ''|*[!0-9]*) _n=0 ;; esac
  printf '%s' "$(( _n * 1000 ))"
}

NAP_FRAC=1
sleep 0.05 2>/dev/null || {
  NAP_FRAC=0
  usleep 50000 2>/dev/null || NAP_MODE=none
}
NAP_MODE=${NAP_MODE:-}
nap_ms(){
  if [ "$NAP_FRAC" = "1" ]; then
    sleep "$(( $1 / 1000 )).$(printf '%03d' "$(( $1 % 1000 ))")" 2>/dev/null || sleep 1
  elif [ "$NAP_MODE" != "none" ]; then
    usleep "$(( $1 * 1000 ))" 2>/dev/null || sleep 1
  else
    sleep 1
  fi
}

filesize(){
  [ -f "$1" ] || { printf '0'; return 0; }
  _z=$(stat -c %s "$1" 2>/dev/null)
  case "${_z:-}" in ''|*[!0-9]*) _z=$(stat -f %z "$1" 2>/dev/null) ;; esac
  case "${_z:-}" in ''|*[!0-9]*) _z=$(wc -c <"$1" 2>/dev/null); _z=${_z##* } ;; esac
  case "${_z:-}" in ''|*[!0-9]*) _z=0 ;; esac
  printf '%s' "$_z"
}

trim_log(){   # trim_log <path> <max_bytes> -- newline-aligned rotation in place
  [ -f "$1" ] || return 0
  _sz=$(filesize "$1")
  [ "$_sz" -gt "$2" ] || return 0
  _keep=$(( $2 / 2 ))
  # Drop the possibly partial first line after tail -c so log stays clean.
  tail -c "$_keep" "$1" 2>/dev/null | sed '1d' >"$1.tmp.$$" 2>/dev/null \
    && mv -f "$1.tmp.$$" "$1" 2>/dev/null \
    || rm -f "$1.tmp.$$" 2>/dev/null
}

log(){
  _l="$(now_ms) state=$ST $*"
  printf '%s\n' "$_l" >>"$LOG" 2>/dev/null
  [ "${PATHB_D_VERBOSE:-0}" = "1" ] && printf '%s\n' "$_l"
  trim_log "$LOG" "$LOG_MAX"
}

paused(){ [ -f "$PAUSEF" ]; }

# Atomic write, only when a field actually changed (avoids 5 writes/s while idle).
state_write(){
  _pstr="no"; paused && _pstr="yes"
  _line="state=$ST since_ms=$ST_SINCE started_ms=$STARTED reason=$ST_REASON port=${PORT:--} bound=$S_BOUND conn=$S_CONN ready=$S_READY au=$S_AU out=$S_OUT paused=$_pstr sender=${SENDER_PID:--}"
  [ "$_line" = "$LAST_STATE_LINE" ] && [ -r "$STATE" ] && return 0
  LAST_STATE_LINE=$_line
  printf '%s\n' "$_line" >"$STATE.tmp.$$" 2>/dev/null \
    && mv -f "$STATE.tmp.$$" "$STATE" 2>/dev/null
}

set_state(){  # set_state <state> <reason>
  [ "$1" = "$ST" ] || { ST=$1; ST_SINCE=$(now_ms); }
  ST_REASON=${2:--}
  log "-> $ST ($ST_REASON)"
  state_write
}

me(){
  [ -r "$PIDF" ] || return 0
  _mp=""; read -r _mp <"$PIDF" 2>/dev/null || true
  printf '%s' "$_mp"
}

daemon_pid_is_live(){  # verify pid is alive AND actually a pathb_daemon process
  _dp=${1:-}
  case "$_dp" in ''|*[!0-9]*) return 1 ;; esac
  kill -0 "$_dp" 2>/dev/null || return 1
  if [ -r "/proc/$_dp/cmdline" ]; then
    _dc=$(tr '\0' ' ' <"/proc/$_dp/cmdline" 2>/dev/null)
    case "$_dc" in *pathb_daemon*) return 0 ;; *) return 1 ;; esac
  fi
  return 0
}

# Atomic single-instance lock using mkdir (POSIX-atomic on tmpfs & busybox).
lock_acquire(){
  if mkdir "$LOCKD" 2>/dev/null; then
    printf '%s\n' "$$" >"$LOCKD/pid" 2>/dev/null
    return 0
  fi
  _hp=""; [ -r "$LOCKD/pid" ] && read -r _hp <"$LOCKD/pid" 2>/dev/null || true
  if [ -n "${_hp:-}" ] && [ "$_hp" != "$$" ] && daemon_pid_is_live "$_hp"; then
    echo "pathb_daemon: already running (pid $_hp)"
    return 1
  fi
  # Stale lock (crashed daemon or recycled PID) -> reclaim once
  rm -rf "$LOCKD" 2>/dev/null
  if mkdir "$LOCKD" 2>/dev/null; then
    printf '%s\n' "$$" >"$LOCKD/pid" 2>/dev/null
    return 0
  fi
  _hp=""; [ -r "$LOCKD/pid" ] && read -r _hp <"$LOCKD/pid" 2>/dev/null || true
  echo "pathb_daemon: already running (pid ${_hp:-?})"
  return 1
}

lock_release(){
  [ -r "$LOCKD/pid" ] || return 0
  _hp=""; read -r _hp <"$LOCKD/pid" 2>/dev/null || true
  [ "$_hp" = "$$" ] && rm -rf "$LOCKD" 2>/dev/null
}

# --------------------------------------------------------------- the sender
proc_comm(){  # zero-fork on Linux (/proc/<pid>/comm via shell builtin read)
  if [ -r "/proc/$1/comm" ]; then
    _c=""; read -r _c <"/proc/$1/comm" 2>/dev/null || _c=""
    printf '%s' "$_c"
  else
    ps -o comm= -p "$1" 2>/dev/null | sed 's|.*/||' | cut -c1-15
  fi
}

sender_alive(){
  _p=${SENDER_PID:-}
  if [ -z "$_p" ] && [ -r "$SPIDF" ]; then
    read -r _p <"$SPIDF" 2>/dev/null || _p=""
  fi
  case "${_p:-}" in ''|*[!0-9]*) SENDER_PID=""; return 1 ;; esac
  kill -0 "$_p" 2>/dev/null || { SENDER_PID=""; return 1; }
  _got=$(proc_comm "$_p")
  [ "$_got" = "$MUXER_COMM" ] || { SENDER_PID=""; return 1; }
  SENDER_PID=$_p
  return 0
}

sender_start(){
  sender_alive && return 0
  [ -x "$MUXER" ] || { log "sender: not executable ($MUXER)"; return 1; }
  rm -f "$SCTL" "$SCTL.tmp."* "$SSTATE"
  : >"$SLOG"
  # CRITICAL: a fresh sender unlinks and recreates $SOCK with root's ownership
  # and label, so SOCK_READY MUST reset to 0 so prepare_tick() re-applies
  # chmod 0777 + chsmack -a carplay::app!
  SOCK_READY=0
  if [ -n "${PORT:-}" ]; then
    nohup "$MUXER" --in "unix:$SOCK" --dst "$DST" --port "$GPORT" --sport "$PORT" \
          --conn-state "$SSTATE" --ctl "$SCTL" --monitor >>"$SLOG" 2>&1 &
  else
    nohup "$MUXER" --in "unix:$SOCK" --dst "$DST" --port "$GPORT" \
          --conn-state "$SSTATE" --ctl "$SCTL" --monitor >>"$SLOG" 2>&1 &
  fi
  SENDER_PID=$!
  printf '%s\n' "$SENDER_PID" >"$SPIDF"
  # Condition-or-deadline: return as soon as $SOCK exists (or 500 ms ceiling).
  _t=$(now_ms)
  while [ $(( $(now_ms) - _t )) -lt 500 ]; do
    kill -0 "$SENDER_PID" 2>/dev/null || { log "sender: exited during start"; SENDER_PID=""; return 1; }
    [ -S "$SOCK" ] && break
    nap_ms 25
  done
  kill -0 "$SENDER_PID" 2>/dev/null || { log "sender: exited during start"; SENDER_PID=""; return 1; }
  return 0
}

sender_stop(){  # bounded ladder: TERM (1 s), then KILL only if still alive (2 s)
  _p=${SENDER_PID:-}
  if [ -z "$_p" ] && [ -r "$SPIDF" ]; then read -r _p <"$SPIDF" 2>/dev/null || _p=""; fi
  case "${_p:-}" in ''|*[!0-9]*) rm -f "$SPIDF"; SENDER_PID=""; return 0 ;; esac
  kill "$_p" 2>/dev/null
  _i=0
  while [ "$_i" -lt 10 ]; do
    kill -0 "$_p" 2>/dev/null || break
    nap_ms 100; _i=$((_i+1))
  done
  if kill -0 "$_p" 2>/dev/null; then
    kill -9 "$_p" 2>/dev/null
    _i=0
    while [ "$_i" -lt 20 ]; do
      kill -0 "$_p" 2>/dev/null || break
      nap_ms 100; _i=$((_i+1))
    done
  fi
  rm -f "$SPIDF"
  SENDER_PID=""
  SOCK_READY=0
  return 0
}

read_sender(){
  S_CONN=0; S_READY=0; S_BOUND=0; S_AU=0; S_OUT=0; S_MS=0
  [ -r "$SSTATE" ] || return 0
  _l=""; read -r _l <"$SSTATE" 2>/dev/null || true
  for _kv in $_l; do
    case "$_kv" in
      conn=*)  S_CONN=${_kv#conn=} ;;
      ready=*) S_READY=${_kv#ready=} ;;
      bound=*) S_BOUND=${_kv#bound=} ;;
      au=*)    S_AU=${_kv#au=} ;;
      out=*)   S_OUT=${_kv#out=} ;;
      ms=*)    S_MS=${_kv#ms=} ;;
    esac
  done
  case "$S_CONN"  in ''|*[!0-9]*) S_CONN=0 ;; esac
  case "$S_READY" in ''|*[!0-9]*) S_READY=0 ;; esac
  case "$S_BOUND" in ''|*[!0-9]*) S_BOUND=0 ;; esac
  case "$S_AU"    in ''|*[!0-9]*) S_AU=0 ;; esac
  case "$S_OUT"   in ''|*[!0-9]*) S_OUT=0 ;; esac
  return 0
}

# Atomic control write so sender's control_poll() never sees a truncated line.
ctl(){
  printf '%s\n' "$1" >"$SCTL.tmp.$$" 2>/dev/null \
    && mv -f "$SCTL.tmp.$$" "$SCTL" 2>/dev/null
}

# ------------------------------------------------------------ the event feed
bridge_script(){
  for c in "${PATHB_EVENTS:-}" "$HERE/pathb_events.py" /tmp/kit/pathb_events.py; do
    [ -n "$c" ] && [ -f "$c" ] && { printf '%s' "$c"; return 0; }
  done
  return 1
}

bridge_alive(){
  _p=${BRIDGE_PID:-}
  if [ -z "$_p" ] && [ -r "$EVPIDF" ]; then
    read -r _p <"$EVPIDF" 2>/dev/null || _p=""
  fi
  case "${_p:-}" in ''|*[!0-9]*) BRIDGE_PID=""; return 1 ;; esac
  kill -0 "$_p" 2>/dev/null || { BRIDGE_PID=""; return 1; }
  case "$(proc_comm "$_p")" in python*) ;; *) BRIDGE_PID=""; return 1 ;; esac
  BRIDGE_PID=$_p
  return 0
}

bridge_start(){
  bridge_alive && return 0
  _m=$(bridge_script) || { log "bridge: pathb_events.py not found"; return 1; }
  nohup ${PATHB_MPY:-python} "$_m" "$EVSOCK" "$EVLINES" >>"$EVLOG" 2>&1 &
  BRIDGE_PID=$!
  printf '%s\n' "$BRIDGE_PID" >"$EVPIDF"
  EV_READY=0
  return 0
}

bridge_stop(){
  _p=${BRIDGE_PID:-}
  if [ -z "$_p" ] && [ -r "$EVPIDF" ]; then read -r _p <"$EVPIDF" 2>/dev/null || _p=""; fi
  case "${_p:-}" in ''|*[!0-9]*) rm -f "$EVPIDF"; BRIDGE_PID=""; return 0 ;; esac
  kill "$_p" 2>/dev/null
  _i=0
  while [ "$_i" -lt 10 ]; do
    kill -0 "$_p" 2>/dev/null || break
    nap_ms 100; _i=$((_i+1))
  done
  if kill -0 "$_p" 2>/dev/null; then
    kill -9 "$_p" 2>/dev/null
  fi
  rm -f "$EVPIDF"
  BRIDGE_PID=""
  EV_READY=0
  return 0
}

# Byte-exact event drain: reads strictly [_EV_AT .. _sz), so lines appended
# concurrently after filesize() are never duplicated and never lost. Collapses
# a rapid started+finalized pair in the same batch without a pointless takeover.
drain_events(){
  [ -r "$EVLINES" ] || return 0
  _sz=$(filesize "$EVLINES")
  [ "$_sz" -lt "$EV_AT" ] && EV_AT=0
  [ "$_sz" -eq "$EV_AT" ] && return 0
  _delta=$(( _sz - EV_AT ))
  _new=$(dd if="$EVLINES" bs=1 skip="$EV_AT" count="$_delta" 2>/dev/null)
  EV_AT=$_sz

  _end_reason=""
  for _ev in $_new; do
    case "$_ev" in
      session_started)
        SESSION_ACTIVE=1
        NEED_TAKEOVER=1
        _end_reason=""
        ;;
      session_finalized)
        SESSION_ACTIVE=0
        NEED_TAKEOVER=0
        _end_reason="session-finalized"
        ;;
      session_failed)
        SESSION_ACTIVE=0
        NEED_TAKEOVER=0
        _end_reason="session-failed"
        ;;
      *)
        log "event: unknown '$_ev' -- ignored"
        ;;
    esac
  done

  if [ -n "$_end_reason" ]; then
    event_ended "$_end_reason"
  fi
  return 0
}

event_started(){
  case "$ST" in
    IDLE) ;;
    *)  log "event: session_started ignored in $ST"; return 0 ;;
  esac
  if paused; then
    log "event: session_started while paused -- deferred until resume"
    return 0
  fi
  if [ -z "${PORT:-}" ]; then
    # Immediate discovery attempt on cold-boot session_started; if MS-S still
    # has no socket yet, keep NEED_TAKEOVER=1 so we arm the instant it appears!
    if [ "$BENCH" != "1" ]; then
      discover_port || true
    fi
    if [ -z "${PORT:-}" ]; then
      log "event: session_started with no port yet -- waiting for port discovery"
      return 0
    fi
  fi
  NEED_TAKEOVER=0
  set_state TAKEOVER "session-started"
  if takeover; then
    set_state ACTIVE "lease-taken"
  else
    release "takeover-failed"; _r=$?
    settle "takeover-failed" "$_r"
  fi
}

event_ended(){   # <reason>: hand the cluster back, if we hold it
  case "$ST" in
    ACTIVE|TAKEOVER) ;;
    *)  log "event: $1 ignored in $ST"; return 0 ;;
  esac
  release "$1"; _r=$?
  settle "$1" "$_r"
}

# ------------------------------------------------------------------- the port
port_free(){
  if [ -n "$FREE_CMD" ]; then sh -c "$FREE_CMD" >/dev/null 2>&1; return $?; fi
  case "${PORT:-}" in ''|*[!0-9]*) return 1 ;; esac
  _hex=$(printf '%04X' "$PORT" 2>/dev/null) || return 1
  for _f in /proc/net/udp6 /proc/net/udp; do
    [ -r "$_f" ] || continue
    if awk -v want=":$_hex" 'NR>1 { n=split($2,a,":"); if (":" a[n] == want) { found=1 } }
                            END { exit(found?0:1) }' "$_f" 2>/dev/null; then
      return 1                      # held
    fi
  done
  return 0                          # the kernel does not have it
}

discover_port(){
  _m=""
  for c in "$HERE/pathb/msport.py" "$HERE/msport.py" /tmp/kit/msport.py; do
    [ -f "$c" ] && { _m=$c; break; }
  done
  [ -n "$_m" ] || { log "port: msport.py not found"; return 1; }
  _o=$(${PATHB_MPY:-python} "$_m" 2>/dev/null)
  case "${_o:-}" in
    ''|*[!0-9]*)
      _r=""; [ -r "$RAM/pathb_sport" ] && read -r _r <"$RAM/pathb_sport" 2>/dev/null || _r=""
      case "${_r:-}" in
        ''|*[!0-9]*) log "port: discovery gave nothing ($_o)"; return 1 ;;
        *) PORT=$_r; log "port: $PORT (recorded; MS-S owns no socket right now)"; return 0 ;;
      esac ;;
    *) PORT=$_o
       printf '%s\n' "$PORT" >"$RAM/pathb_sport.tmp.$$" 2>/dev/null \
         && mv -f "$RAM/pathb_sport.tmp.$$" "$RAM/pathb_sport" 2>/dev/null
       log "port: MS-S source port $PORT"
       return 0 ;;
  esac
}

# ------------------------------------------------------------------ RSI calls
# Always pass the discovered port, cluster dimensions, RAM stick path, and
# opt-in oracle flag so deliver_ctl.sh never falls back to hardcoded 42989 /
# 1280x480 or spawns an unwanted 8 MB/min log hose.
park(){
  if [ -n "$PARK_CMD" ]; then
    MIB3_DLV_SPORT="${PORT:-}" MIB3_DLV_W="$CLUSTER_W" MIB3_DLV_H="$CLUSTER_H" \
      sh -c "$PARK_CMD"
    return $?
  fi
  MIB3_DLV_SPORT="${PORT:-42989}" MIB3_DLV_W="$CLUSTER_W" MIB3_DLV_H="$CLUSTER_H" \
    MIB3_DLV_STICK="$RAM" MIB3_DLV_ORACLE="$ORACLE_ENABLE" \
    sh "$DELIVER" handover park >>"$DELAYLOG" 2>&1
}

back(){
  if [ -n "$BACK_CMD" ]; then
    MIB3_DLV_SPORT="${PORT:-}" MIB3_DLV_W="$CLUSTER_W" MIB3_DLV_H="$CLUSTER_H" \
      sh -c "$BACK_CMD"
    return $?
  fi
  MIB3_DLV_SPORT="${PORT:-42989}" MIB3_DLV_W="$CLUSTER_W" MIB3_DLV_H="$CLUSTER_H" \
    MIB3_DLV_STICK="$RAM" MIB3_DLV_ORACLE="$ORACLE_ENABLE" \
    sh "$DELIVER" handover back >>"$DELAYLOG" 2>&1
}

diagnose(){
  mkdir -p "$RAM/pathb_diag" 2>/dev/null
  tail -n 12 "$SLOG" >"$RAM/pathb_diag/sender.log" 2>/dev/null
  tail -n 12 "$DELAYLOG" >"$RAM/pathb_diag/deliver.log" 2>/dev/null
  state_write
  cp "$STATE" "$RAM/pathb_diag/state" 2>/dev/null
  log "diagnostics archived in $RAM/pathb_diag"
}

kill_bounded(){   # kill_bounded <pid>: terminate a stuck helper subshell safely
  _kp=${1:-}
  [ -n "$_kp" ] || return 0
  kill -0 "$_kp" 2>/dev/null || { wait "$_kp" 2>/dev/null; return 0; }
  kill "$_kp" 2>/dev/null
  _ki=0
  while [ "$_ki" -lt 10 ]; do
    kill -0 "$_kp" 2>/dev/null || break
    nap_ms 100; _ki=$((_ki+1))
  done
  if kill -0 "$_kp" 2>/dev/null; then
    kill -9 "$_kp" 2>/dev/null
  fi
  wait "$_kp" 2>/dev/null
}

# ------------------------------------------------------------------ the lease
takeover(){  # -> 0 on success; caller sets ACTIVE
  _t0=$(now_ms)
  if [ -z "${PORT:-}" ]; then
    discover_port || { log "TAKEOVER: MS-S has no stream yet, so there is no port to take -- not arming"; return 1; }
  fi
  log "TAKEOVER: session started; park + bind (udp/$PORT)"
  park & _parkpid=$!
  _bound=0; _tk_done=0; _tk_done_at=0
  while :; do
    [ $(( $(now_ms) - _t0 )) -lt "$TAKEOVER_MS" ] || break
    if ! kill -0 "$_parkpid" 2>/dev/null; then
      if [ "$_tk_done" = "0" ]; then _tk_done=1; _tk_done_at=$(now_ms); fi
      [ $(( $(now_ms) - _tk_done_at )) -gt 1500 ] && break
    fi
    if port_free; then
      ctl "bind $PORT"
      _w=$(now_ms)
      while [ $(( $(now_ms) - _w )) -lt 800 ]; do
        read_sender
        [ "$S_BOUND" = "$PORT" ] && { _bound=1; break; }
        nap_ms 50
      done
      [ "$_bound" = "1" ] && break
      ctl "unbind"
    fi
    nap_ms 100
  done
  if [ "$_bound" != "1" ]; then
    log "TAKEOVER FAIL: the port never became ours within ${TAKEOVER_MS}ms"
    kill_bounded "$_parkpid"
    return 1
  fi
  log "TAKEOVER: port $PORT is ours after $(( $(now_ms) - _t0 ))ms"

  # Wait boundedly for park to finish; if it hung, terminate and fail safely.
  _pw=$(now_ms)
  while kill -0 "$_parkpid" 2>/dev/null; do
    if [ $(( $(now_ms) - _pw )) -ge 10000 ]; then
      log "TAKEOVER FAIL: park subshell hung after bind -- killing it and giving port back"
      kill_bounded "$_parkpid"
      return 1
    fi
    nap_ms 50
  done
  wait "$_parkpid" 2>/dev/null; _prc=$?
  if [ "$_prc" != "0" ]; then
    log "TAKEOVER FAIL: park rc=$_prc -- giving the port back"
    return 1
  fi

  log "TAKEOVER OK: park + bind complete after $(( $(now_ms) - _t0 ))ms"
  return 0
}

release(){  # <reason> -> 0 only when the cluster is genuinely back with the nav
  _why=${1:-release}
  _t0=$(now_ms)
  read_sender
  _had=${S_BOUND:-0}
  log "RELEASE ($_why): unbind, prove the port, hand back (we held: $_had)"
  ctl "unbind"
  _w=$(now_ms)
  while [ $(( $(now_ms) - _w )) -lt 2500 ]; do
    read_sender
    [ "$S_BOUND" = "0" ] && break
    nap_ms 50
  done
  if [ "$_had" != "0" ] && ! port_free; then
    log "RELEASE WARN: udp/$PORT still bound after unbind -- not handing back yet"
    diagnose
    return 1
  fi
  _i=0; _rc=1
  while [ "$_i" -lt 2 ]; do
    if back; then _rc=0; break; fi
    _i=$((_i+1)); nap_ms 500
  done
  if [ "$_rc" != "0" ]; then
    log "RELEASE FAIL: hand-back refused after $(( $(now_ms) - _t0 ))ms"
    diagnose
    return 1
  fi
  log "RELEASE OK: the car's map owns the cluster again ($(( $(now_ms) - _t0 ))ms)"
  return 0
}

settle(){  # <reason-if-fine> <release-rc>
  read_sender
  if [ "${2:-1}" != "0" ]; then
    set_state DEGRADED "hand-back-failed"
    return 1
  fi
  if [ "${S_BOUND:-0}" != "0" ]; then
    set_state DEGRADED "still-hold-port"
    return 1
  fi
  set_state IDLE "${1:-idle}"
  return 0
}

# ------------------------------------------------------------------- prepare
smack_open(){
  _smack=""
  for _f in /smack/load2 /sys/fs/smackfs/load2; do
    [ -w "$_f" ] && { _smack="$_f"; break; }
  done
  [ -n "$_smack" ] || return 1
  for _r in "carplay::app carplay::app rwx" \
            "carplay::app common::lib rwx" \
            "common::lib carplay::app rwx"; do
    echo "$_r" >"$_smack" 2>/dev/null || true
  done
  return 0
}

detect_cluster_dims(){
  [ "$DIMS_DONE" = "1" ] && return 0
  _cw=1280; _ch=480
  _rsi="${MIB3_DLV_RSI:-127.0.0.1}:${MIB3_DLV_DMP:-49600}"
  for _ep in renderingSurfaces displays; do
    _json=$(curl -sS --max-time 2 "http://$_rsi/displaymanagement/$_ep" 2>/dev/null || true)
    [ -n "$_json" ] || continue
    _wh=$(printf '%s' "$_json" | awk '
    {
      n = split($0, parts, "},{")
      for (i = 1; i <= n; i++) {
        p = parts[i]
        if (p ~ /"name"[[:space:]]*:[[:space:]]*"navi-kombi-(renderingsurface|display)"/) {
          w = ""; h = ""
          if (match(p, /"width"[[:space:]]*:[[:space:]]*[0-9]+/)) {
            s = substr(p, RSTART, RLENGTH); sub(/.*:/, "", s); gsub(/[^0-9]/, "", s); w = s
          }
          if (match(p, /"height"[[:space:]]*:[[:space:]]*[0-9]+/)) {
            s = substr(p, RSTART, RLENGTH); sub(/.*:/, "", s); gsub(/[^0-9]/, "", s); h = s
          }
          if (w != "" && h != "") { print w, h; exit }
        }
      }
    }' 2>/dev/null)
    _w=${_wh%% *}; _h=${_wh#* }
    [ "$_wh" != "$_w" ] || _h=""
    case "$_w:$_h" in
      *[!0-9:]*) ;;
      *:*)
        if [ -n "$_w" ] && [ -n "$_h" ] && [ "$_w" -ge 320 ] && [ "$_w" -le 4096 ] \
           && [ "$_h" -ge 200 ] && [ "$_h" -le 2160 ]; then
          _cw="$_w"; _ch="$_h"
          DIMS_DONE=1
          break
        fi ;;
    esac
  done
  CLUSTER_W="$_cw"
  CLUSTER_H="$_ch"
}

knobs_once(){   # once per carplay process -- writes /dev/shm/mib3shim.cfg (ZERO ptrace!)
  [ "$BENCH" = "1" ] && return 0
  _cp=$(pidof carplay 2>/dev/null | awk '{print $1}')
  [ -n "${_cp:-}" ] || return 0
  [ "$KNOBS_PID" = "$_cp" ] && return 0
  detect_cluster_dims
  _cfg="/dev/shm/mib3shim.cfg"
  # Do not stomp a valid config already written by start_mod.sh / carplay_mode_watch.sh
  # (which may carry live user mode toggles or debug overrides).
  if [ "${PATHB_FORCE_CFG:-0}" != "1" ] && [ -s "$_cfg" ] \
     && grep -q '^MIB3_SHIM_GATE=1$' "$_cfg" 2>/dev/null; then
    KNOBS_PID=$_cp
    log "prepare: keeping existing $_cfg for carplay pid $_cp (${CLUSTER_W}x${CLUSTER_H})"
    return 0
  fi
  _en=""; _mode=""; _eta=""
  for _d in /dev/shm /data/mib3carplay/state; do
    [ -z "$_en" ]   && [ -s "$_d/carplay_enabled" ] && _en=$(cat "$_d/carplay_enabled" 2>/dev/null | tr -d ' \r\n')
    [ -z "$_en" ]   && [ -s "$_d/enabled" ]         && _en=$(cat "$_d/enabled" 2>/dev/null | tr -d ' \r\n')
    [ -z "$_mode" ] && [ -s "$_d/carplay_mode" ]    && _mode=$(cat "$_d/carplay_mode" 2>/dev/null | tr -d ' \r\n')
    [ -z "$_mode" ] && [ -s "$_d/mode" ]            && _mode=$(cat "$_d/mode" 2>/dev/null | tr -d ' \r\n')
    [ -z "$_eta" ]  && [ -s "$_d/carplay_eta" ]     && _eta=$(cat "$_d/carplay_eta" 2>/dev/null | tr -d ' \r\n')
    [ -z "$_eta" ]  && [ -s "$_d/eta" ]             && _eta=$(cat "$_d/eta" 2>/dev/null | tr -d ' \r\n')
  done
  [ "$_en" = "off" ] && { _add=0; _nt_kv="MIB3_SHIM_NAVTEXT=off"; } || { _add=1; _nt_kv="MIB3_SHIM_NAVTEXT=filter"; _en=on; }
  [ "$_eta" = "on" ] && _eta_q="yes" || _eta_q="no"
  case "$_mode" in
    minimal) _mode=center ;;
    full)    _mode=left ;;
  esac
  case "$_mode" in
    center)
      _va_init_kv="MIB3_SHIM_VA_INITIAL=1"
      _url="maps:/car/instrumentcluster?showETA=${_eta_q}&maneuverLayout=topAligned&showSpeedLimit=no"
      ;;
    left)
      _va_init_kv="MIB3_SHIM_VA_INITIAL=3"
      _url="maps:/car/instrumentcluster?showETA=${_eta_q}&maneuverLayout=leftAligned&showSpeedLimit=no"
      ;;
    right)
      _va_init_kv="MIB3_SHIM_VA_INITIAL=5"
      _url="maps:/car/instrumentcluster?showETA=${_eta_q}&maneuverLayout=rightAligned&showSpeedLimit=no"
      ;;
    *)
      _va_init_kv="MIB3_SHIM_VA_INITIAL=2"
      _url="maps:/car/instrumentcluster/map?showETA=${_eta_q}&maneuverLayout=topAligned&showSpeedLimit=no"
      ;;
  esac
  _tmp="/dev/shm/.mib3shim.cfg.$$"
  cat > "$_tmp" <<EOF
MIB3_SHIM_GATE=1
MIB3_SHIM_ADD=$_add
MIB3_SHIM_SINK=helper
MIB3_SHIM_FPS=60
MIB3_SHIM_W=$CLUSTER_W
MIB3_SHIM_H=$CLUSTER_H
MIB3_SHIM_PPID=on
MIB3_SHIM_VIEWAREAS=1
MIB3_SHIM_VA_COUNT=6
MIB3_SHIM_VA_VISIBLE=0
MIB3_SHIM_VA_NOOUTSIDE=1
$_va_init_kv
MIB3_SHIM_URL=$_url
MIB3_SHIM_CMDACK=1
$_nt_kv
EOF
  if [ "$CLUSTER_W" = "1280" ] && [ "$CLUSTER_H" = "480" ]; then
    cat >> "$_tmp" <<'EOF'
MIB3_SHIM_VA0=0,0,1280,480,0,0,1280,480
MIB3_SHIM_VA1=0,0,1280,480,462,60,350,365
MIB3_SHIM_VA2=0,0,1280,480,0,10,1280,400
MIB3_SHIM_VA3=0,0,1280,480,45,60,1210,365
MIB3_SHIM_VA4=0,0,1280,480,0,0,1280,440
MIB3_SHIM_VA5=0,0,1280,480,45,60,1190,365
EOF
  fi
  chmod 644 "$_tmp" 2>/dev/null || true
  chsmack -a common::lib "$_tmp" >/dev/null 2>&1 || true
  mv -f "$_tmp" "$_cfg"
  KNOBS_PID=$_cp
  log "prepare: wrote $_cfg for carplay pid $_cp (zero ptrace; ${CLUSTER_W}x${CLUSTER_H} gate=1 enabled=$_en add=$_add $_nt_kv ppid=on mode=${_mode:-off} eta=${_eta:-off} $_va_init_kv)"
}

prepare_tick(){   # idempotent, cheap; SMACK runs BEFORE starting bridge/sender
  if [ "$PREPARED" = "0" ]; then
    if [ "$BENCH" = "1" ] || smack_open; then PREPARED=1; fi
  fi
  if [ -z "${PORT:-}" ] && [ -n "${PATHB_PORT:-}" ]; then
    PORT=$PATHB_PORT; log "port: $PORT (PATHB_PORT override)"
  fi
  if sender_start; then S_ALIVE=1; else S_ALIVE=0; return 1; fi
  if [ "$BENCH" != "1" ]; then
    bridge_start || return 1
  fi
  if [ -z "${PORT:-}" ]; then
    if [ $(( $(now_ms) - ${DISC_AT:-0} )) -ge "$DISC_MS" ]; then
      DISC_AT=$(now_ms)
      discover_port || log "prepare: no MS-S port yet -- will keep looking"
    fi
  fi
  if [ "$BENCH" != "1" ]; then
    knobs_once
    # Diagnostics oracle is OPT-IN (PATHB_ORACLE=1) so long drives never dump
    # 8 MB/min into RAM tmpfs when nobody is debugging MS-S.
    if [ "$ORACLE_ENABLE" = "1" ] && [ "$ORACLE_DONE" = "0" ] && [ -f "$DELIVER" ]; then
      if sh "$DELIVER" oracle start >/dev/null 2>&1; then
        ORACLE_DONE=1; log "prepare: oracle up (PATHB_ORACLE=1 diagnostics)"
      fi
    fi
    if [ "$WHEEL_DONE" = "0" ]; then
      _wz=$HERE/wheel_zoom.sh
      [ -f "$_wz" ] || _wz=/tmp/kit/wheel_zoom.sh
      if [ -f "$_wz" ]; then
        sh "$_wz" labels >/dev/null 2>&1
        sh "$_wz" start >/dev/null 2>&1
        WHEEL_DONE=1
      fi
    fi
  fi
  # Label + chmod $SOCK once per newly created sender socket (SOCK_READY resets
  # in sender_start whenever the sender restarts!).
  if [ -S "$SOCK" ] && [ "$SOCK_READY" = "0" ]; then
    chmod 0777 "$SOCK" 2>/dev/null
    if [ "$BENCH" != "1" ] && command -v chsmack >/dev/null 2>&1; then
      chsmack -a carplay::app "$SOCK" >/dev/null 2>&1 || true
    fi
    SOCK_READY=1
  fi
  if [ -S "$EVSOCK" ] && [ "$EV_READY" = "0" ]; then
    chmod 0777 "$EVSOCK" 2>/dev/null
    if [ "$BENCH" != "1" ] && command -v chsmack >/dev/null 2>&1; then
      chsmack -a carplay::app "$EVSOCK" >/dev/null 2>&1 || true
    fi
    EV_READY=1
  fi
  return 0
}

reconcile(){   # run once at startup: never inherit a half-taken cluster
  read_sender
  if [ "${S_BOUND:-0}" != "0" ]; then
    [ -z "${PORT:-}" ] && PORT=$S_BOUND
    log "reconcile: a previous sender still holds udp/$S_BOUND -- releasing"
    release "reconcile"; _r=$?
    settle "reconcile" "$_r"
  fi
  rm -f "$CMDF" "$CMDF.cur"
}

housekeep_logs(){  # periodic (every ~60 ticks = ~12 s), keeps all tmpfs logs capped
  trim_log "$SLOG" "$SUBLOG_MAX"
  trim_log "$DELAYLOG" "$SUBLOG_MAX"
  trim_log "$EVLOG" "$SUBLOG_MAX"
  [ -f "$RAM/wheel.log" ] && trim_log "$RAM/wheel.log" "$SUBLOG_MAX"
}

# ---------------------------------------------------------------------- loop
do_tick(){
  _now=$(now_ms)
  TICK_N=$(( TICK_N + 1 ))
  if [ $(( TICK_N % 60 )) -eq 0 ]; then housekeep_logs; fi

  read_sender
  # Check sender liveness once per tick (if called standalone via `tick`, check now).
  if [ "$S_ALIVE" != "1" ] || ! sender_alive; then
    S_ALIVE=0
    S_CONN=0; S_READY=0; S_BOUND=0; S_AU=0; S_OUT=0
  fi

  # Consume operator command atomically so a concurrent command is never lost.
  if [ -f "$CMDF" ]; then
    if mv -f "$CMDF" "$CMDF.cur" 2>/dev/null; then
      _cmd=""; read -r _cmd <"$CMDF.cur" 2>/dev/null || true
      rm -f "$CMDF.cur"
      case "$_cmd" in
        release*)
          log "cmd: operator release"
          NEED_TAKEOVER=0
          release "operator"; _r=$?
          settle "operator-release" "$_r"
          ;;
        resume*)
          if [ "$ST" = "IDLE" ] && ! paused \
             && { [ "$SESSION_ACTIVE" = "1" ] || [ "${S_CONN:-0}" != "0" ]; }; then
            log "cmd: operator resume (active session present -- taking cluster)"
            NEED_TAKEOVER=1
          else
            log "cmd: operator resume (st=$ST session=$SESSION_ACTIVE conn=${S_CONN:-0} -- waiting for session)"
          fi
          ;;
        *) log "cmd: unknown '$_cmd' -- ignored" ;;
      esac
    fi
  fi

  # Detect pause -> unpause transition (handles bare `rm pathb_daemon.pause`
  # and `pathbctl resume` seamlessly when a session connected while paused).
  if paused; then
    WAS_PAUSED=1
  else
    if [ "$WAS_PAUSED" = "1" ]; then
      WAS_PAUSED=0
      if [ "$ST" = "IDLE" ] && [ "$SESSION_ACTIVE" = "1" ]; then
        NEED_TAKEOVER=1
      fi
    fi
  fi

  drain_events

  case "$ST" in
    IDLE)
      if [ "${S_BOUND:-0}" != "0" ]; then
        set_state DEGRADED "holding-port-in-idle"
      elif [ "$NEED_TAKEOVER" = "1" ]; then
        event_started
      fi ;;
    ACTIVE)
      if [ "$S_ALIVE" != "1" ]; then
        log "the sender died while we owned the cluster"
        NEED_TAKEOVER=0
        release "sender-lost"; _r=$?
        settle "sender-lost" "$_r"
      elif [ "${S_BOUND:-0}" = "0" ]; then
        if [ -n "${PORT:-}" ] && ! port_free; then
          log "ACTIVE: sender reported bound=0 but the kernel still holds udp/$PORT -- bad read, ignoring"
        else
          log "the sender released the port (the kernel agrees it is free)"
          NEED_TAKEOVER=0
          release "port-lost"; _r=$?
          settle "port-lost" "$_r"
        fi
      fi ;;
    DEGRADED)
      if [ $(( _now - ${RETRY_AT:-0} )) -ge 5000 ]; then
        RETRY_AT=$_now
        log "DEGRADED: retrying the release (${ST_REASON:-?})"
        release "retry"; _r=$?
        settle "recovered" "$_r"
      fi ;;
  esac
  state_write
}

shutdown_clean(){
  log "daemon stop (signal)"
  read_sender
  [ "${S_BOUND:-0}" != "0" ] && release "daemon-stop"
  sender_stop
  bridge_stop
  if [ "$BENCH" != "1" ]; then
    if [ "$WHEEL_DONE" = "1" ]; then
      _wz=$HERE/wheel_zoom.sh; [ -f "$_wz" ] || _wz=/tmp/kit/wheel_zoom.sh
      [ -f "$_wz" ] && sh "$_wz" stop >/dev/null 2>&1 || true
    fi
    if [ "$ORACLE_DONE" = "1" ] && [ -f "$DELIVER" ]; then
      sh "$DELIVER" oracle stop >/dev/null 2>&1 || true
    fi
  fi
  rm -f "$PIDF"
  lock_release
  exit 0
}

do_run(){
  lock_acquire || return 0
  _me=$$
  printf '%s\n' "$_me" >"$PIDF.tmp.$$" 2>/dev/null \
    && mv -f "$PIDF.tmp.$$" "$PIDF" 2>/dev/null
  STARTED=$(now_ms); ST_SINCE=$STARTED
  : >"$LOG" 2>/dev/null
  log "daemon start pid=$_me poll=${POLL}ms events=$EVLINES oracle=$ORACLE_ENABLE"
  if [ "$NAP_FRAC" = "1" ]; then log "clock: fractional sleep"
  elif [ "$NAP_MODE" != "none" ]; then log "clock: usleep (${POLL}ms tick)"
  else log "WARN no fractional sleep and no usleep -- every wait degrades to 1s"; fi

  if [ "$BENCH" != "1" ]; then
    trap 'shutdown_clean' INT TERM HUP
  else
    trap 'rm -f "$PIDF"; lock_release; exit 0' INT TERM HUP
  fi

  # Truncate stale event lines before starting the bridge so a previous run's
  # edges are never replayed; the bridge's `describe` re-ask rebuilds truth.
  if [ -f "$EVLINES" ]; then
    _stale=$(filesize "$EVLINES")
    : >"$EVLINES" 2>/dev/null
    EV_AT=0
    [ "${_stale:-0}" != "0" ] && \
      log "start: stale event lines truncated (${_stale} B dropped; describe will re-ask the shim)"
  fi

  # Stop any orphaned sender / bridge from a previous daemon run.
  if sender_alive; then
    log "start: stopping a previous daemon's sender (pid $SENDER_PID)"
    sender_stop
  fi
  if [ "$BENCH" != "1" ] && bridge_alive; then
    log "start: stopping a previous daemon's event bridge (pid $BRIDGE_PID)"
    bridge_stop
  fi

  reconcile
  prepare_tick || log "prepare: not ready yet -- will retry"
  [ "$ST_REASON" = "-" ] && set_state IDLE "boot"
  while :; do
    nap_ms "$POLL"
    S_ALIVE=0
    prepare_tick >/dev/null 2>&1 || true
    do_tick
  done
}

do_status(){
  _p=$(me)
  if [ -n "${_p:-}" ] && daemon_pid_is_live "$_p"; then
    echo "daemon:   RUNNING pid $_p"
  else
    echo "daemon:   not running"
  fi
  if [ -r "$STATE" ]; then
    echo "state:    $(cat "$STATE")"
  else
    echo "state:    (no state file)"
  fi
  echo "now_ms:   $(now_ms)"
  echo "log:      $LOG"
  tail -n 6 "$LOG" 2>/dev/null | sed 's/^/  /'
}

do_stop(){
  _p=$(me)
  if [ -z "${_p:-}" ] || ! daemon_pid_is_live "$_p"; then
    echo "pathb_daemon: not running"
    rm -f "$PIDF"
    rm -rf "$LOCKD" 2>/dev/null
    return 0
  fi
  kill "$_p" 2>/dev/null
  _i=0
  while [ "$_i" -lt 40 ]; do
    kill -0 "$_p" 2>/dev/null || break
    nap_ms 100; _i=$((_i+1))
  done
  if kill -0 "$_p" 2>/dev/null; then
    kill -9 "$_p" 2>/dev/null
  fi
  rm -f "$PIDF"
  rm -rf "$LOCKD" 2>/dev/null
  echo "pathb_daemon: stopped"
}

case "${1:-}" in
  run)    do_run ;;
  once)   STARTED=$(now_ms); ST_SINCE=$STARTED; prepare_tick || true; do_tick ;;
  status) do_status ;;
  stop)   do_stop ;;
  tick)   S_ALIVE=1; do_tick ;;
  *) echo "usage: $0 {run|once|status|stop}"; exit 2 ;;
esac
