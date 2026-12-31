#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# deliver_ctl.sh -- the ONE deterministic, idempotent, reversible controller for
#                   Path-A cluster delivery.  Runs ON THE UNIT only.
#
#   *** LIVE-ONLY. RAM-only. It NEVER touches a service (carplay / multi-display /
#       rsi-display-management / displaymgr); it only POSTs/DELETEs RSI elements
#       and starts/stops OUR OWN processes.  A reboot is the full undo. ***
#
# MECHANISM (do not re-derive):
#   multi-screen-server (MS-S) streams whatever ivi surface id is written on a
#   `displaymanagement.renderingSurfaces` element's `internalIdentifier`, and that
#   id is assigned at CREATE from a table COMPILED INTO rsi-display-management:
#       navi -> 19   test -> 3000   navi-kombi-renderingsurface -> 33
#   19 and 33 are held by the nav engine for its lifetime; 3000 is FREE, so we own
#   ivi 3000 (with our presenter) and register an element named "test".
#   THREATS HANDLED: rsi-display-management holds elements in RAM (a restart wipes
#   ours -- we re-check, never assume); a FAILED stream start is NEVER retried, so
#   the only retry is `{"resync":true}`; the ECU re-acquires on a stream restart.
#
# ORDER IS LOAD-BEARING: the presenter must own ivi 3000 with a committed buffer
# BEFORE the "test" element is created, or MS-S's grab fails and will not retry.
#
# USAGE (on the unit):
#   sh deliver_ctl.sh status            # read-only: ids, helper, presenter, MS-S fds
#   sh deliver_ctl.sh apply             # park nav -> register ours -> resync   (idempotent)
#   sh deliver_ctl.sh verify            # assert the post-conditions, PASS/FAIL
#   sh deliver_ctl.sh restore           # put the car's nav back               (idempotent)
#   sh deliver_ctl.sh handover ...      # the event-gated path (see the HANDOVER block)
#   sh deliver_ctl.sh watch [secs]      # live table while you start a route
#   sh deliver_ctl.sh portstate         # read-only: who owns udp/$SPORT right now
#   sh deliver_ctl.sh oracle start      # start the MS-S live-log capture (DIAGNOSTICS)
#   sh deliver_ctl.sh oracle stop|tail  # stop it / show the last decisions
# (start_mss_log.sh is a thin wrapper for the same thing, for the day-of card.)
#
# THE GATE CONTRACT (2026-12-17, LANE_ORACLELESS_GATES -- do not re-derive):
#   NO gate decides pass/fail from a LOG any more.  The observables, in order:
#     1. THE KERNEL: a live MS-S TransportStream is a UDP socket bound to
#        $SPORT (decompiled TransportStream ctor: socket, SO_REUSEPORT,
#        SO_PRIORITY, bind(streamParameters source port); ~TransportStream
#        close()s it).  /proc/net/udp{,6} says who holds it: uid 961
#        (sint_sec_display) = MS-S, the sender pidfile's fd = ours, nobody =
#        free.  park waits for MS-S's socket to CLOSE; back waits for MS-S to
#        own it AGAIN -- discriminating the NEW socket by its inode, because
#        "mss" alone cannot tell the nav's old stream from a rebuilt one.
#     2. THE RSI: element list read-backs are the truth about what can stream.
#     3. MS-S's fd count (~6 parked / ~11 streaming) confirms an ENCODER --
#        advisory in `back`, required in arm/switch when the view exists.
#     4. THE ORACLE (the trace-daemon log stream on :54321 -- it was never an
#        MS-S interface; MS-S has no runtime API at all) is DIAGNOSTICS ONLY:
#        it names a failure early ("Failed to create transportStream",
#        "startShareInternal status =", "Specified surface ... does not exist")
#        and its absence costs nothing but the names.  Success NEVER reads it.
#   Why the change was forced: on the 2026-12-17 drive the log reached 478 MB,
#   every `wc -c` mark cost ~5 s, curl's --max-time 3600 killed the capture
#   mid-handover (a 61 s rescue), and park+back ate 11-12 s per switch while
#   the kernel could have answered in ~0.1 s.
#
# SAFETY: on every mutating step a one-line breadcrumb (write + sync) lands on the
#   STICK at <stick>/PART1/deliver.bc -- a fault here can reset the unit and wipe
#   /dev/shm, so the stick is the only surviving record.  (We do NOT touch the
#   shim's own mib3shim.bc -- a root-created file carries the wrong SMACK label:
#   THE LABEL TRAP.)
# ============================================================================
set -u
_HERE=$(cd "$(dirname "$0")" 2>/dev/null && pwd || echo /tmp/kit)
for _lib in "${MIB3_ENV_SH:-}" "$_HERE/mib3_env.sh" /tmp/kit/mib3_env.sh; do
  [ -n "$_lib" ] && [ -f "$_lib" ] && { . "$_lib"; break; }
done
# All of these are overridable so the controller can be exercised against a MOCK RSI
# on the desk (harness/run_delivery.sh).  On the unit they are discovered.
RSI="${MIB3_DLV_RSI:-127.0.0.1}"
DMP="${MIB3_DLV_DMP:-}"           # displaymanagement (discovered if unset)
LOGPORT="${MIB3_DLV_LOGPORT:-54321}"  # trace-daemon merged log (DIAGNOSTICS only)
SPNAME=navi-kombi-streamparameters
NAVNAME=navi-kombi-renderingsurface
OURNAME=test
OURID=3000
NAVID=33          # the car nav engine's own ivi surface (name navi-kombi-renderingsurface)

# --- THE KERNEL PORT VIEW (the primary gate since 2026-12-17) ----------------
# A live MS-S TransportStream == a UDP socket bound to $SPORT.  All three paths
# are overridable so the desk bench can point them at a MOCKED /proc (macOS has
# none), exactly like MIB3_DLV_RSI points the RSI at a mock.
SPORT="${MIB3_DLV_SPORT:-}"                 # MS-S's cluster UDP SOURCE port (required)
CLW="${MIB3_DLV_W:-1280}"                   # cluster surface width (passed by daemon)
CLH="${MIB3_DLV_H:-480}"                    # cluster surface height (passed by daemon)
UDP6F="${MIB3_DLV_UDP6:-/proc/net/udp6}"    # kernel UDP tables (mock on the desk)
UDPF="${MIB3_DLV_UDP:-/proc/net/udp}"
MSSUID="${MIB3_DLV_MSS_UID:-}"              # resolved dynamically from /proc if unset
if [ -z "$MSSUID" ]; then
  _mp0=$(mib3_mss_pids 2>/dev/null | head -n 1)
  if [ -n "${_mp0:-}" ] && [ -r "/proc/$_mp0/status" ]; then
    MSSUID=$(awk '/^Uid:/{print $2; exit}' "/proc/$_mp0/status" 2>/dev/null)
  fi
fi
SENDPIDF="${MIB3_DLV_SENDER_PIDF:-/dev/shm/pathb_sender.pid}"  # our sender (uid 0)
OURSUID="${MIB3_DLV_OURS_UID:-}"            # bench convenience: uid -> ours
FDSMIN="${MIB3_DLV_FDS_MIN:-10}"            # MS-S fd count >= this = streaming

stick_path() {
  [ -n "${MIB3_DLV_STICK:-}" ] && { printf '%s' "$MIB3_DLV_STICK"; return 0; }
  for d in /tmp/USB/PORT1 /tmp/USB/PORT2 /tmp/USB/PORT3 /tmp/USB/PORT4; do
    [ -d "$d/PART1" ] && { printf '%s/PART1' "$d"; return 0; }
  done
  return 1
}
if STICK="$(stick_path)"; then
  mkdir -p "$STICK" 2>/dev/null
  BCF="$STICK/deliver.bc"; SAVE="$STICK/deliver_nav.json"; LOCK="$STICK/deliver.lock"; OPID="$STICK/oracle.pid"
else
  BCF="${MIB3_DLV_RAM:-/dev/shm}/deliver.bc"; SAVE="${MIB3_DLV_RAM:-/dev/shm}/deliver_nav.json"; LOCK="${MIB3_DLV_RAM:-/dev/shm}/deliver.lock"; OPID="${MIB3_DLV_RAM:-/dev/shm}/oracle.pid"
fi
# THE ORACLE LOG IS ALWAYS TMPFS (2026-12-17): it grows ~8 MB/min and reached
# 478 MB on the drive -- on the stick that is flash wear plus a sync on every
# breadcrumb; the daemon's MIB3_DLV_STICK=/dev/shm used to arrange it by
# accident, but a manual run without that override must not regress to the
# stick.  Breadcrumbs (BCF) stay on the stick: they are one line per step.
MSSLOG="${MIB3_DLV_RAM:-/dev/shm}/mss.log"
# the oracle's own liveness record (size + timestamp of the previous invocation);
# see oracle_ensure.  Kept next to the pid so a rotation/restart resets both.
OSTATE="$OPID.state"

bc() { printf '[%s] %s\n' "$(date -u +%Y%m%dT%H%M%SZ)" "$*" >> "$BCF" 2>/dev/null; sync 2>/dev/null; \
       printf '[bc] %s\n' "$*"; }
say() { printf '[%s] %s\n' "$(date -u +%H:%M:%S)" "$*"; }

if [ -z "$DMP" ]; then DMP=$(mib3_dmp_port) || DMP=""; fi
if [ -z "$DMP" ]; then
  say "FAIL: displaymanagement RSI endpoint not found (set MIB3_DLV_DMP to override)"
  exit 1
fi

# ---------------------------------------------------------------------------
# TIME, and the SUB-SECOND WAIT.
#
# The gates used to poll once a second, so a decision MS-S had already taken was
# noticed up to 1000 ms late.  MS-S samples at ~1 Hz but its LOG is a stream, so
# the waits poll at OPOLL (100 ms) and return the moment the line appears, each
# one reporting how long it actually took.  (MIB3_DLV_OPOLL=1 restores the old
# cadence.)
#
# *** BASE 10, ALWAYS. ***  /proc/uptime prints e.g. `2289.08`; truncating the
# fraction and adding it with $(( )) makes `08`/`09` invalid OCTAL, so the whole
# arithmetic aborts ("value too great for base") and now_ms returned the EMPTY
# STRING for ~20 % of seconds.  `10#` is a bashism busybox ash lacks, so the
# portable cure is to STRIP the leading zeros -- the value is then a plain decimal
# literal in ash, dash and bash.  Three strips suffice because the fraction is
# truncated to three digits first.  MIB3_DLV_UPTIME exists so the desk bench can
# assert the 08/09 cases.
now_ms() {
  _uf="${MIB3_DLV_UPTIME:-/proc/uptime}"
  if [ -r "$_uf" ]; then
    _u=""; _rest=""
    read -r _u _rest <"$_uf" 2>/dev/null || _u=""
    _s="${_u%%.*}"; case "$_s" in ''|*[!0-9]*) _s=0 ;; esac
    case "$_u" in *.*) _f="${_u#*.}" ;; *) _f="" ;; esac
    _f="${_f}000"; _f="${_f%"${_f#???}"}"      # exactly the first three digits
    _f="${_f#0}"; _f="${_f#0}"; _f="${_f#0}"   # 08/09 -> 8/9, 000 -> empty
    printf '%s' "$(( _s * 1000 + ${_f:-0} ))"
    return 0
  fi
  _n="$(date +%s%N 2>/dev/null)"
  case "$_n" in
    ''|*[!0-9]*) printf '%s' "$(( $(date +%s) * 1000 ))" ;;
    *) if [ ${#_n} -ge 13 ]; then printf '%s' "$(( _n / 1000000 ))"; else printf '%s' "$(( _n * 1000 ))"; fi ;;
  esac
}
# nap <seconds>, fractional when the platform's sleep supports it (the unit's is
# busybox; the probe costs at most a second, once, and its verdict is printed).
NAP_F=""
nap_probe() {
  [ -n "$NAP_F" ] && return 0
  # 4 x 0.25 s = 1.0 s nominal, judged in MILLISECONDS: comparing whole seconds
  # made the verdict a coin flip (a 0.5 s probe only crosses a second boundary half
  # the time), and a wrong verdict costs exactly the second this exists to save.
  _a="$(now_ms)"; _i=0
  while [ "$_i" -lt 4 ]; do sleep 0.25 2>/dev/null; _i=$((_i+1)); done
  _b="$(now_ms)"
  if [ $(( _b - _a )) -ge 900 ]; then NAP_F=f; else NAP_F=i; fi
  say "wait cadence: sleep is $([ "$NAP_F" = f ] && echo 'fractional (poll 100 ms)' || echo 'INTEGER-ONLY (poll 1 s)')"
  return 0
}
nap() {
  _sec="${1:-0}"
  nap_probe
  if [ "$NAP_F" = "f" ]; then sleep "$_sec" 2>/dev/null; return 0; fi
  case "$_sec" in
    ''|0|0.0*) sleep 1 ;;
    0.*)       # busybox `sleep` is INTEGER-ONLY on this unit, so `nap 0.1` used to
               # burn a full second -- every gate poll, every retry, the fps join.
               # busybox HAS a usleep applet and it is accurate (measured 110 ms for
               # 100 ms).  That is the difference between a 1 s and a 100 ms poll.
               _us="$(awk -v s="$_sec" 'BEGIN{printf "%d", s*1000000}' 2>/dev/null)"
               if [ -n "$_us" ]; then busybox usleep "$_us" 2>/dev/null || sleep 1
               else sleep 1; fi ;;
    *)         sleep "$_sec" ;;
  esac
}
OPOLL="${MIB3_DLV_OPOLL:-0.1}"        # oracle poll interval (s)
# wait until the wall clock is in a NEW second: the streamParameters resync verb
# is timestamp-latched at 1 s resolution, so a flip inside one second can be a
# silent no-op (session 6 hit exactly that).  Waiting for the second to turn is
# what makes the 0->1 transition a real one -- and it costs at most 1 s.
nap_next_second() {
  _s="$(date +%s)"
  _i=0
  while [ "$(date +%s)" = "$_s" ] && [ "$_i" -lt 40 ]; do nap 0.05; _i=$((_i+1)); done
}
# per-step timing.  Each step measures from the END of the previous one (tmark),
# so the printed parts ADD UP to the total -- chasing a stopwatch across three
# shared variables got this wrong once already, and a breakdown that does not sum
# is worse than no breakdown.
TIMING=""; T_MARK=0; T_SUM=0; T_LAST=0
tmark() { T_MARK="$(now_ms)"; }
tstep() {
  _now2="$(now_ms)"
  _d=$(( _now2 - ${T_MARK:-_now2} )); [ "$_d" -lt 0 ] && _d=0
  TIMING="$TIMING $1=${_d}ms"; T_SUM=$(( T_SUM + _d )); T_LAST="$_d"
  say "  timing: $1=${_d}ms"
  T_MARK="$_now2"
}

# ---------------------------------------------------------------------------
# PHASE 0 SUB-TIMERS -- PASSIVE: they only add log fields.
#
# `tstep mutations` reported ~3 s in the field for a DELETE and a POST that each
# cost 20-30 ms.  That span also carried a `wc -c` over a
# file reaching hundreds of MB, TWO breadcrumbs that each do a `sync`, three list
# GETs and, in `back`, a 2 MB `tail | grep`; so each is timed on its own and the
# printed parts SUM to the step:
#     del get post sync mark grep lists   (+ other = precisely the remainder)
# Nothing here reads a value, changes an order, a budget or a wire call: every timer
# is a pair of now_ms() calls around a call that was already there.  `other` is
# COMPUTED, never estimated, so the sum stays exact when a future edit adds an
# untimed statement -- a previous version exceeded its own total unnoticed.
# COST: two now_ms() per timed call; now_ms is a fork on the unit (~1-3 ms at load
# 50), so this adds a few tens of ms to a 12 s switch.  Stated because it is the one
# way Phase 0 is not free.
# ---------------------------------------------------------------------------
SUBL=0; SUBM=0; SUBS=0; SUBD=0; SUBG=0; SUBP=0; SUBR=0; SUB_T0=0
sub_reset() { SUBL=0; SUBM=0; SUBS=0; SUBD=0; SUBG=0; SUBP=0; SUBR=0; SUB_T0=0; }
sub0() { SUB_T0="$(now_ms)"; }
sub_add() {   # sub_add <lists|mark|sync|del|get|post|grep>
  _sd=$(( $(now_ms) - ${SUB_T0:-0} )); [ "$_sd" -lt 0 ] && _sd=0
  case "$1" in
    lists) SUBL=$(( SUBL + _sd )) ;;
    mark)  SUBM=$(( SUBM + _sd )) ;;
    sync)  SUBS=$(( SUBS + _sd )) ;;
    del)   SUBD=$(( SUBD + _sd )) ;;
    get)   SUBG=$(( SUBG + _sd )) ;;
    post)  SUBP=$(( SUBP + _sd )) ;;
    grep)  SUBR=$(( SUBR + _sd )) ;;
  esac
}
sub_str() {   # sub_str <step-total-ms> -> " mut_del=..ms ... mut_other=..ms"
  _st=$(( SUBL + SUBM + SUBS + SUBD + SUBG + SUBP + SUBR ))
  _so=$(( ${1:-0} - _st )); [ "$_so" -lt 0 ] && _so=0
  printf ' mut_del=%sms mut_get=%sms mut_post=%sms mut_sync=%sms mut_mark=%sms mut_grep=%sms mut_lists=%sms mut_other=%sms' \
         "$SUBD" "$SUBG" "$SUBP" "$SUBS" "$SUBM" "$SUBR" "$SUBL" "$_so"
}
# tline <stage> <total-ms> [suffix] -- ONE printer for the breakdown, so every
# exit path prints the same field set (and a field session greps ONE shape):
#   stage=.. total=.. sum=.. <steps..> mut_*=.. flush=.. reqs=METHOD:ms/rc,..
MUTSUB=""; EXTRA=""
tline() {
  _r="${REQ%,}"
  say "HANDOVER TIMING stage=$1 total=$2ms sum=${T_SUM}ms$TIMING$MUTSUB$EXTRA${_r:+ reqs=$_r}${3:-}"
}
# the same per-request record for the verbs that print no breakdown
rsi_report() { [ -n "${REQ:-}" ] && say "  rsi: ${REQ%,}"; return 0; }


# --- lockfile (busybox has no flock; mkdir is atomic) --------------------------
acquire() {
  if mkdir "$LOCK" 2>/dev/null; then echo "$$" > "$LOCK/pid"; trap 'release' EXIT INT TERM; return 0; fi
  _p="$(cat "$LOCK/pid" 2>/dev/null)"
  # A pid is NOT proof of a live deliver_ctl: pids are recycled, so a dead holder's
  # number can belong to an unrelated process and the lock then looks held FOREVER
  # (measured 2026-10-20: pid 12008, absent from `ps`, blocked every switch and froze
  # the cluster on the previous surface).  Check the cmdline too.  A ZOMBIE answers
  # kill -0 with an EMPTY cmdline (2026-10-26) and is a dead holder as well.  With NO
  # /proc (the desk bench) kill -0 is all there is: a live pid counts as held.
  if [ -n "$_p" ] && kill -0 "$_p" 2>/dev/null; then
    if [ -r "/proc/$_p/cmdline" ]; then
      _cmd="$(tr "\0" " " < /proc/$_p/cmdline 2>/dev/null)"
      case "$_cmd" in
        *deliver_ctl*)
          say "ABORT: another deliver_ctl is running (pid $_p, cmd: $(printf '%s' "$_cmd" | cut -c1-100)). Refusing to double-apply."
          return 1 ;;
        "")
          say "stale lock: pid $_p is a zombie (alive to kill -0, cmdline empty) -- reclaiming" ;;
        *)
          say "stale lock: pid $_p is alive but is NOT a deliver_ctl -- reclaiming" ;;
      esac
    else
      say "ABORT: another deliver_ctl is running (pid $_p; /proc unreadable -- kill -0 only). Refusing to double-apply."
      return 1
    fi
  fi
  say "stale lock (pid '${_p:-?}' gone) -- reclaiming"
  rm -rf "$LOCK"; mkdir "$LOCK" 2>/dev/null && { echo "$$" > "$LOCK/pid"; trap 'release' EXIT INT TERM; return 0; }
  say "ABORT: cannot take the lock"; return 1
}
release() { [ -n "${LOCK:-}" ] && [ -f "$LOCK/pid" ] && [ "$(cat "$LOCK/pid" 2>/dev/null)" = "$$" ] && rm -rf "$LOCK" 2>/dev/null; }

# --- oracle lookups are bounded (DIAGNOSTICS) -----------------------------------
# The capture grows ~8 MB/min, so a FULL grep costs seconds (`status` measured
# 17.3 s once).  Every lookup here only wants RECENT history:
# MIB3_DLV_ORACLE_TAIL bytes (default 2 MB) is minutes of it.  Nothing on a
# pass/fail path calls these any more -- they serve oracle_tail and status.
otail() { tail -c "${MIB3_DLV_ORACLE_TAIL:-2000000}" "$MSSLOG" 2>/dev/null; }

# --- tiny RSI helpers ----------------------------------------------------------
have() { command -v "$1" >/dev/null 2>&1; }
pids_of() { if have pidof; then pidof "$1" 2>/dev/null; elif have pgrep; then pgrep -x "$1" 2>/dev/null; fi; }
mss_pids() { mib3_mss_pids 2>/dev/null; }

# --- THE KERNEL PORT VIEW ------------------------------------------------------
# /proc/net/udp{,6} line: sl local_address rem_address st tx:rx tr tm->when
#   retrnsmt uid timeout inode ref pointer drops -- local port is hex ($8=uid,
#   $10=inode).  MS-S (uid $MSSUID) binds $SPORT while any TransportStream is
#   alive and close()s it on destroy; our sender (root, pidfile) holds it while
#   Path B is live.  port_probe classifies the CURRENT holder:
#     free  no socket on the port               -- a bind can happen
#     mss   MS-S (uid, or an inode MS-S owns)   -- a TransportStream is alive
#     ours  the sender pidfile's inode (or OURS_UID) -- Path B owns the cluster
#     held  somebody else (unidentified)        -- not bindable, not MS-S
#   and reports the socket's INODE, because "mss" alone cannot tell the nav's
#   old stream from a freshly built one: every TransportStream is a NEW socket,
#   so the gates discriminate on inode change.
port_view() { [ -r "$UDP6F" ] || [ -r "$UDPF" ]; }
pid_holds_inode() {   # pid_holds_inode <pid> <inode> -> 0 when pid owns socket:[inode]
  [ -n "${2:-}" ] || return 1
  [ -d "/proc/$1/fd" ] || return 1
  ls -l "/proc/$1/fd" 2>/dev/null | grep -q "socket:\[$2\]"
}
port_probe() {   # sets PP_CLS PP_INO PP_UID PP_SRC; always returns 0
  PP_CLS=free; PP_INO=""; PP_UID=""; PP_SRC=""
  case "${SPORT:-}" in
    ''|*[!0-9]*) PP_CLS=unknown; return 0 ;;
  esac
  _hex="$(printf '%04X' "$SPORT" 2>/dev/null)"
  case "$_hex" in ''|*[!0-9A-Fa-f]*) return 0 ;; esac
  _hit=""
  for _f in "$UDP6F" "$UDPF"; do
    [ -r "$_f" ] || continue
    _hit="$(awk -v want=":$_hex" 'NR>1 { n=split($2,a,":"); if (":" a[n]==want) { printf "%s %s\n", $8, $10; exit } }' "$_f" 2>/dev/null)"
    if [ -n "$_hit" ]; then
      [ "$_f" = "$UDP6F" ] && PP_SRC=v6 || PP_SRC=v4
      break
    fi
  done
  [ -n "$_hit" ] || return 0
  PP_UID="${_hit%% *}"; PP_INO="${_hit#* }"
  case "$PP_UID" in ''|*[!0-9]*) PP_UID="" ;; esac
  case "$PP_INO" in ''|*[!0-9]*) PP_INO="" ;; esac
  if [ -n "$PP_UID" ] && [ "$PP_UID" = "$MSSUID" ]; then PP_CLS=mss; return 0; fi
  # uid is primary; the fd scan catches a train where MS-S runs as another uid
  if [ -n "$PP_INO" ]; then
    for _mp in $(mss_pids); do
      if pid_holds_inode "$_mp" "$PP_INO"; then PP_CLS=mss; return 0; fi
    done
    _sp="$(cat "$SENDPIDF" 2>/dev/null)"
    case "${_sp:-}" in
      ''|*[!0-9]*) ;;
      *) if pid_holds_inode "$_sp" "$PP_INO"; then PP_CLS=ours; return 0; fi ;;
    esac
  fi
  if [ -n "$OURSUID" ] && [ -n "$PP_UID" ] && [ "$PP_UID" = "$OURSUID" ]; then PP_CLS=ours; return 0; fi
  PP_CLS=held
  return 0
}
port_state() { port_probe; printf '%s' "$PP_CLS"; }
# port_is_new <pre-ino>: does the kernel show an MS-S socket on the port that
# is NOT the one this step started with?  (no pre-socket -> any mss is new)
port_is_new() {
  [ "$PP_CLS" = "mss" ] || return 1
  [ -z "${1:-}" ] && return 0
  [ "$PP_INO" != "${1:-}" ]
}
# h <method> <url> [body] -- ONE RSI request.
# It records how long the request took and what curl returned.  Every request
# carries `--max-time 8`, so an expiry (curl rc 28) was indistinguishable from a
# success and H3 ("the 11 s run was one curl expiry") was unanswerable without the
# status; the cost and rc are reported as `reqs=` on the HANDOVER TIMING line.
# Nothing else changes: same timeout, one attempt, no retries, body to stdout, and
# the function still returns curl's own status.
H_RC=0; H_MS=0; REQ=""
h() { _hm="$1"; _hu="$2"; _hb="${3:-}"
  _h0="$(now_ms)"
  if [ -n "$_hb" ]; then curl -sS --max-time 8 -X "$_hm" -H 'Content-Type: application/json' --data "$_hb" "$_hu"
  else curl -sS --max-time 8 -X "$_hm" "$_hu"; fi
  H_RC=$?
  H_MS=$(( $(now_ms) - _h0 )); [ "$H_MS" -lt 0 ] && H_MS=0
  REQ="$REQ$_hm:${H_MS}ms/rc${H_RC},"
  return $H_RC; }
de() { tr -d '\\'; }
line_of() { printf '%s' "$1" | sed 's/},{/}\
{/g' | grep "\"name\":\"$2\"" | head -n1; }
uri_of()  { line_of "$1" "$2" | sed -n 's/.*"uri":"\([^"]*\)".*/\1/p' | de | head -n1; }
id_of()   { line_of "$1" "$2" | sed -n 's/.*"internalIdentifier":"\([^"]*\)".*/\1/p' | head -n1; }
uris() { curl -sS --max-time 8 "http://$RSI:$DMP/displaymanagement/renderingSurfaces"; }
disps(){ curl -sS --max-time 8 "http://$RSI:$DMP/displaymanagement/displays"; }
sps()  { curl -sS --max-time 8 "http://$RSI:$DMP/displaymanagement/streamParameters"; }
valid_uri() { case "$1" in /displaymanagement/renderingSurfaces/*|/displaymanagement/streamParameters/*|/displaymanagement/displays/*) return 0;; *) return 1;; esac; }

# THE ORACLE (DIAGNOSTICS ONLY).  Port 54321 is the trace-daemon's merged
# system-log stream -- it is NOT an MS-S interface; MS-S has no runtime
# CLI/IPC/status API at all (only startup args, see
# corpus/multi-screen-server).  The capture is worth keeping because a live
# log names each failure the moment MS-S logs it, and `oracle_tail` prints the
# last decisions for the operator -- but NO GATE READS IT TO DECIDE (see THE
# GATE CONTRACT at the top).
#
# HYGIENE (all paid for on the 2026-12-17 drive): the capture is ONE
# `curl -sN` writing to tmpfs at ~8 MB/min.  Three things that are NOT proof
# used to be trusted, and one thing that was never maintained:
#   * curl dies (trace-daemon restart, socket reset, a --max-time cap, OOM)
#     -> the file stays non-empty and the old gates waited out their budgets
#     reporting failures that never happened (observed: pid 4430 died at
#     22:31:04 mid-hand-over -> "no share_surface_id = 33" -> a 61 s rescue);
#   * the pid is RECYCLED -> `oracle_off` would kill an innocent process;
#   * the log reached 478 MB because rotation ran ONLY when the capture was
#     dead -- never while it was alive and growing;
#   * every mark was a `wc -c` over that whole file (O(size), ~5 s at 478 MB),
#     which is what made park cost 5-6 s while the kernel view costs ~10 ms.
# So: the pid must match OUR curl's cmdline; liveness is GROWTH (measured
# against the previous invocation's record); the mark is stat(1) (O(1));
# rotation runs whenever the file is over the cap, ALIVE OR NOT -- around a
# live capture that means kill + rotate + restart, because curl's append fd
# follows the unlinked inode and a bare rename would strand the capture.
ORACLE_KEEP="${MIB3_DLV_ORACLE_KEEP:-4194304}"     # bytes kept when rotating (minutes of log)
ORACLE_MAX="${MIB3_DLV_ORACLE_MAX:-67108864}"      # rotate above this (64 MB ~ 8 min at 8 MB/min)
ORACLE_STALE_MS="${MIB3_DLV_ORACLE_STALE_MS:-8000}" # no growth for this long = dead capture
ORACLE_MAXTIME="${MIB3_DLV_ORACLE_MAXTIME:-86400}" # curl --max-time: a DAY, not the 3600 s
                                                   # that killed the capture mid-hand-over

cmdline_of() {   # /proc on the unit, ps on the desk (macOS has no /proc)
  if [ -r "/proc/$1/cmdline" ]; then tr '\0' ' ' < "/proc/$1/cmdline" 2>/dev/null
  else ps -o command= -p "$1" 2>/dev/null; fi
}
# A MARK IS A BYTE OFFSET, read O(1).  It used to be `wc -c` over the whole
# file: O(size), ~5 s once the log reached 478 MB (2026-12-17), and every gate
# poll paid it.  stat(1) reports the size without reading; wc stays only as
# the fallback (macOS stat is BSD: -f %z, not -c %s -- hence the probe order).
filesize() {
  _z="$(stat -c %s "$1" 2>/dev/null)"
  case "$_z" in ''|*[!0-9]*) _z="$(stat -f %z "$1" 2>/dev/null)" ;; esac
  case "$_z" in ''|*[!0-9]*) _z="$(wc -c <"$1" 2>/dev/null | tr -d ' ')" ;; esac
  printf '%s' "${_z:-0}"
}
oracle_mark() { if [ -f "$MSSLOG" ]; then filesize "$MSSLOG"; else echo 0; fi }
oracle_pid() {
  [ -f "$OPID" ] || return 1
  _p="$(cat "$OPID" 2>/dev/null)"
  case "$_p" in ''|*[!0-9]*) return 1 ;; esac
  kill -0 "$_p" 2>/dev/null || return 1
  # alive is not enough -- it must be OUR curl, on OUR log port
  case "$(cmdline_of "$_p")" in
    *curl*"$RSI:$LOGPORT"*) printf '%s' "$_p"; return 0 ;;
  esac
  return 1
}
# rotate at the cap.  ATOMIC: the kept tail is written to a sibling and renamed over
# the log, so a reader (oracle_diag / otail) sees the old file or the new one, never
# a half-written one.  A rotation only makes sense around a RESTART: curl keeps
# appending to the renamed-away inode (it holds the fd), so a bare rotate under a
# live capture strands it -- every caller restarts the capture right after.
# Callers: oracle_on (dead), oracle_ensure (dead, or alive-but-over-cap).
oracle_rotate() {
  _sz="$(oracle_mark)"
  [ "${_sz:-0}" -ge "$ORACLE_MAX" ] || return 0
  say "oracle: ${_sz} B is over the cap -- rotating (keep the last ${ORACLE_KEEP} B)"
  tail -c "$ORACLE_KEEP" "$MSSLOG" > "$MSSLOG.rot" 2>/dev/null || { rm -f "$MSSLOG.rot"; return 0; }
  mv -f "$MSSLOG.rot" "$MSSLOG" 2>/dev/null || { rm -f "$MSSLOG.rot"; return 0; }
  say "oracle: rotated, now $(oracle_mark) B"
  return 0
}
oracle_start() {
  mkdir -p "$(dirname "$MSSLOG")" 2>/dev/null
  _s0="$(oracle_mark)"
  # curl writes the file itself, so $! is the curl pid (killable).  The cap is a
  # DAY, not 3600 s: on 2026-12-17 the hour cap killed the capture mid-handover
  # and the gates starved; oracle_ensure is the auto-restart if it dies anyway.
  nohup curl -sN --max-time "$ORACLE_MAXTIME" "http://$RSI:$LOGPORT/" >> "$MSSLOG" 2>/dev/null &
  echo $! > "$OPID" 2>/dev/null
  # readiness is an EVENT (a line ARRIVING), not a fixed 2 s sleep -- and it is
  # growth, not size: after a rotation the file is non-empty before curl starts.
  _i=0
  while [ "$_i" -lt 20 ]; do
    [ "$(oracle_mark)" -gt "${_s0:-0}" ] && break
    nap 0.1; _i=$((_i+1))
  done
  if [ "$(oracle_mark)" -gt "${_s0:-0}" ]; then say "oracle live (pid $(cat "$OPID" 2>/dev/null)) -> $MSSLOG (diagnostics)"
  else say "WARN: oracle produced nothing yet (port $LOGPORT closed?)"; fi
  return 0
}
oracle_on() {
  P="$(oracle_pid)"
  if [ -n "$P" ]; then say "oracle already live (pid $P) -> $MSSLOG (diagnostics)"; return 0; fi
  oracle_rotate
  oracle_start
  return 0
}
# oracle_ensure -- the start-of-run check: restart a capture that is dead, keep
# one that is delivering, and ROTATE one that is alive and over the cap (the
# 2026-12-17 bug: rotation ran only on the dead path, so a healthy capture grew
# to 478 MB and every mark paid for it).
oracle_ensure() {
  if ! P="$(oracle_pid)"; then
    _old="$(cat "$OPID" 2>/dev/null)"
    [ -n "${_old:-}" ] && say "oracle: pid '$_old' is gone or is not our curl -- starting a fresh capture"
    rm -f "$OPID" 2>/dev/null
    oracle_rotate
    oracle_start
    return 0
  fi
  _sz="$(oracle_mark)"
  if [ "$_sz" -ge "$ORACLE_MAX" ]; then
    say "oracle: ${_sz} B is over the cap while live -- restarting the capture around a rotation"
    oracle_off
    oracle_rotate
    oracle_start
    return 0
  fi
  _psz=""; _pt=""
  if [ -f "$OSTATE" ]; then
    read -r _psz _pt < "$OSTATE" 2>/dev/null || { _psz=""; _pt=""; }
  fi
  case "$_psz" in ''|*[!0-9]*) _psz="" ;; esac
  case "$_pt"  in ''|*[!0-9]*) _pt="" ;; esac
  if [ -n "$_psz" ] && [ -n "$_pt" ] && [ "$_sz" = "$_psz" ] \
     && [ $(( $(now_ms) - _pt )) -ge "$ORACLE_STALE_MS" ]; then
    say "oracle: capture pid $P has NOT grown in $(( $(now_ms) - _pt ))ms -- restarting it"
    oracle_off
    oracle_rotate
    oracle_start
    return 0
  fi
  printf '%s %s\n' "$_sz" "$(now_ms)" > "$OSTATE" 2>/dev/null
  return 0
}
oracle_off() {
  P="$(oracle_pid)"
  if [ -n "$P" ]; then kill "$P" 2>/dev/null && say "oracle stopped (pid $P)"; else say "oracle not running"; fi
  rm -f "$OPID" "$OSTATE" 2>/dev/null
  return 0
}
oracle_tail() {
  echo "--- MS-S log (share/stream decisions) ---"
  otail | grep -aiE "STREAMING|RESYNC|startShare|stopShare|configure|input_caps|surface_state|surfaceId|does not exist|framerate" 2>/dev/null \
    | sed 's/^.*\]//' | grep -avE "avg time" | tail -n 24
  echo "--- (end) ---"
}
# MS-S's fd count: ~6 parked, ~11 streaming (the encoder owns video/ion/dri
# fds).  MIB3_DLV_FDS_CMD is the DESK SEAM: the mock RSI answers with the
# count its state implies, because the bench's fake multi-screen-server
# process owns no /proc/<pid>/fd worth reading.
msf_fds() {
  if [ -n "${MIB3_DLV_FDS_CMD:-}" ]; then sh -c "$MIB3_DLV_FDS_CMD" 2>/dev/null; return 0; fi
  ls -l /proc/"$(mss_pids)"/fd 2>/dev/null | grep -cE 'video|ion|dri'
}
# is the fd view USABLE at all?  (no /proc and no seam -> the count is "0"
# because the ls failed, which must read as "unknown", not "parked")
fds_view() {
  [ -n "${MIB3_DLV_FDS_CMD:-}" ] && return 0
  _mp="$(mss_pids)"
  [ -n "$_mp" ] && [ -d "/proc/$_mp/fd" ]
}

presenter_ok() {
  P="$(pids_of mib3egl2)"; [ -n "$P" ] || P="$(pids_of mib3egl)"
  [ -n "$P" ] || P="$(pids_of mib3surface)"
  [ -n "$P" ] || P="$(pids_of mib3clusterhelper)"
  if [ -n "$P" ]; then say "presenter/helper pid=$P"; return 0; fi
  say "WARN: no presenter (mib3egl/mib3egl2/mib3surface/mib3clusterhelper) is running."
  say "      Start the PERSISTENT presenter FIRST, e.g.:"
  say "        XDG_RUNTIME_DIR=/run/platform/weston WAYLAND_DISPLAY=wayland-0 \\"
  say "          nohup /tmp/kit/mib3egl $OURID 1280 480 --persist >/dev/null 2>&1 &"
  say "      (mib3egl owns ivi $OURID and never exits; for a bounded diagnostic run use"
  say "       mib3egl2 $OURID 1280 480 3600 00ff00 --fps 10 instead.)"
  return 1
}
surface_has_buffer() {   # read-only check: does ivi 3000 carry a buffer?
  _lc="${MIB3_DLV_LC:-LayerManagerControl}"     # overridable for the desk harness
  if command -v "$_lc" >/dev/null 2>&1; then
    XDG_RUNTIME_DIR=/run/platform/weston WAYLAND_DISPLAY=wayland-0 \
      "$_lc" get surface "$OURID" 2>/dev/null | grep -E "original size|source region"
  fi
}

status() {
  R="$(uris)"; D="$(disps)"; S="$(sps)"
  echo "== stick / lock =="; echo "  stick    : ${STICK:-<none - RAM fallback>}"; echo "  lock     : $LOCK $([ -d "$LOCK" ] && echo '(HELD pid'"$(cat "$LOCK/pid" 2>/dev/null)"')')"
  echo "== elements =="; printf '%s' "$R" | sed 's/},{/}\
{/g' | grep -o '"internalIdentifier":"[^"]*","name":"[^"]*"'
  echo "== wanted uris =="
  echo "  display          : $(uri_of "$D" navi-kombi-display)"
  echo "  streamParameters : $(uri_of "$S" $SPNAME)"
  echo "  nav element      : $(uri_of "$R" $NAVNAME)  (internalIdentifier $(id_of "$R" $NAVNAME))"
  echo "  our element      : $(uri_of "$R" $OURNAME)  (internalIdentifier $(id_of "$R" $OURNAME))"
  echo "== presenter / helper =="; presenter_ok || true
  echo "== our ivi surface buffer (want original size 1280x480) =="; surface_has_buffer || echo "  (LayerManagerControl unavailable -- check the ILM scene another way)"
  echo "== cluster port (kernel: who owns MS-S's source port) =="
  if port_view; then
    port_probe
    echo "  udp/$SPORT : $PP_CLS${PP_INO:+ inode=$PP_INO}${PP_UID:+ uid=$PP_UID}${PP_SRC:+ src=$PP_SRC}   (free=bindable, mss=MS-S, ours=our sender)"
  else
    echo "  udp/$SPORT : (no /proc port view)"
  fi
  echo "== MS-S encoder fds (want 11 when streaming, 6 parked) =="; echo "  fds=$(msf_fds)$( fds_view || printf ' (no fd view)')"
  echo "== last MS-S decision (diagnostics) =="; grep -aE "STREAMING|surfaceId: [0-9]+|startShare \[id" "$MSSLOG" 2>/dev/null | sed 's/^.*\[//' | tail -n2
}

do_apply() {
  bc "apply:start (helper/presenter, stick=${STICK:-RAM})"
  oracle_on
  presenter_ok || { bc "apply:abort:no-presenter"; return 1; }
  R="$(uris)"; D="$(disps)"; S="$(sps)"
  DISP="$(uri_of "$D" navi-kombi-display)"
  SP="$(uri_of "$S" $SPNAME)"
  NAVU="$(uri_of "$R" $NAVNAME)"
  # validate BEFORE any POST (the old race produced {"code":400,"Invalid JSON"})
  [ -n "$DISP" ] || { bc "apply:abort:no-display-uri"; return 1; }
  [ -n "$SP" ]   || { bc "apply:abort:no-sp-uri"; return 1; }
  valid_uri "$DISP" || { bc "apply:abort:bad-display-uri:$DISP"; return 1; }
  valid_uri "$SP"   || { bc "apply:abort:bad-sp-uri:$SP"; return 1; }
  printf '{"nav":"%s","sp":"%s"}\n' "$NAVU" "$SP" > "$SAVE"
  say "saved nav state -> $SAVE (nav=$NAVU sp=$SP)"
  bc "apply:preflight-ok disp=$DISP sp=$SP"

  # [1] PARK: delete the nav element (idempotent -- absent is fine)
  if [ -n "$NAVU" ]; then
    bc "apply:park-nav $NAVU"
    h DELETE "http://$RSI:$DMP$NAVU" >/dev/null; echo
  else
    say "nav element already absent (already parked)"
  fi
  sleep 2

  # [2] REGISTER ours (idempotent -- skip if it already exists with the right id)
  R="$(uris)"; EXIST="$(id_of "$R" $OURNAME)"
  if [ "$EXIST" = "$OURID" ]; then
    say "our element already registered (internalIdentifier=$OURID)"
  else
    bc "apply:create-our-element"
    h POST "http://$RSI:$DMP/displaymanagement/renderingSurfaces" \
      "{\"name\":\"$OURNAME\",\"display\":\"$DISP\",\"streamParameters\":\"$SP\",\"topLeftX\":0,\"topLeftY\":0,\"width\":$CLW,\"height\":$CLH}"; echo
    sleep 1
    GOT="$(id_of "$(uris)" "$OURNAME")"
    say "our internalIdentifier='$GOT' (want $OURID)"
    [ "$GOT" = "$OURID" ] || { bc "apply:abort:elem-not-3000"; oracle_tail; return 1; }
    bc "apply:element-ok id=$GOT"
  fi

  # [3] RESYNC: STOP -> RESYNC -> START (the only retry, and the ECU re-acquire)
  bc "apply:resync"
  h POST "http://$RSI:$DMP$SP" '{"resync":true}' >/dev/null; echo
  sleep 4
  oracle_tail
  bc "apply:done"
  do_verify
}

do_restore() {
  bc "restore:start"
  R="$(uris)"; D="$(disps)"; S="$(sps)"
  DISP="$(uri_of "$D" navi-kombi-display)"; SP="$(uri_of "$S" $SPNAME)"
  U="$(uri_of "$R" $OURNAME)"
  if [ -n "$U" ]; then bc "restore:delete-ours $U"; h DELETE "http://$RSI:$DMP$U" >/dev/null; echo; else say "our element already absent"; fi
  R="$(uris)"
  if [ -z "$(uri_of "$R" "$NAVNAME")" ]; then
    [ -n "$DISP" ] && [ -n "$SP" ] || { bc "restore:abort:no-uris"; return 1; }
    bc "restore:recreate-nav"
    h POST "http://$RSI:$DMP/displaymanagement/renderingSurfaces" \
      "{\"name\":\"$NAVNAME\",\"display\":\"$DISP\",\"streamParameters\":\"$SP\",\"topLeftX\":0,\"topLeftY\":0,\"width\":$CLW,\"height\":$CLH}"; echo
    sleep 1
  else
    say "nav element already present (internalIdentifier $(id_of "$R" $NAVNAME))"
  fi
  [ -n "$SP" ] && { bc "restore:resync"; h POST "http://$RSI:$DMP$SP" '{"resync":true}' >/dev/null; echo; sleep 3; }
  oracle_tail
  bc "restore:done (helper/presenter still running: kill \$(pidof mib3egl2) if you want)"
  say "if the cluster is still blank, the ECU may be latched -- an ignition cycle clears it"
}

do_verify() {
  _ok=1
  R="$(uris)"; GOT="$(id_of "$R" $OURNAME)"; [ "$GOT" = "$OURID" ] || { say "VERIFY FAIL: our element id='$GOT' (want $OURID)"; _ok=0; }
  [ -n "$(mss_pids)" ] || { say "VERIFY FAIL: multi-screen-server not running/found"; _ok=0; }
  # the kernel view (Path A expects MS-S streaming OUR element, so MS-S owns
  # the port; Path B holders see 'ours' and that is also correct -- the verb
  # runs only from the Path A flows)
  port_probe
  [ "$PP_CLS" = "mss" ] && say "VERIFY OK: MS-S owns udp/$SPORT (inode $PP_INO)" \
                           || { say "VERIFY FAIL: udp/$SPORT is '$PP_CLS' -- MS-S is not streaming"; _ok=0; }
  if fds_view; then
    _f="$(msf_fds)"; [ "${_f:-0}" -ge "$FDSMIN" ] && say "VERIFY OK: MS-S fds=$_f (streaming)" \
                                                 || say "VERIFY ?: MS-S fds=$_f (6=parked, 11=streaming) -- stream without an encoder?"
  fi
  [ "$_ok" = "1" ] && say "verify: PASS (element owned + MS-S streaming)" || { say "verify: FAIL"; oracle_tail; }
  [ "$_ok" = "1" ]
}

# ============================================================================
# HANDOVER -- the event-driven replacement for `apply`.
#
# `apply` (park -> sleep 2 -> register -> resync) ASSUMES MS-S has observed the
# park by the time we register ours, and never verifies it.  A park MS-S did not
# process (the nav engine re-created its element; a missed 1 Hz check) leaves the
# nav's TransportStream holding (ip,port) and our start dies SILENTLY with
# `Failed to create transportStream` (startShareInternal @0x1175d0).
#
# HANDOVER gates on OBSERVABLES, one at a time -- the kernel first:
#   check   our presenter owns ivi $OURID with a committed buffer
#   park    delete the nav element, then WAIT for MS-S's socket on udp/$SPORT
#           to CLOSE (the TransportStream was destroyed -> (ip,port) is free)
#   attach  register our element (RSI read-back), refuse while the nav element
#           is still present (the re-created-nav trap, caught in the ELEMENT
#           LIST now -- the RSI is the truth, the log was only its echo), then
#           WAIT for MS-S to own udp/$SPORT with a NEW inode (a stream for
#           ours was built: every TransportStream is a fresh socket)
#   arm     resync (STOP->START), then WAIT for the same new-inode signal plus
#           the fd count crossing $FDSMIN (the ENCODER is built -- the stream
#           alone is not pixels: MS-S binds BEFORE it configures the encoder)
# Stages are idempotent and separately runnable (one step at a time, safety).
#
# The trace-daemon capture (the "oracle") is DIAGNOSTICS in every one of them:
# when it is live, a failure line names the wedge early and oracle_tail prints
# the last decisions after a failure; when it is absent, no gate waits for it.
# ============================================================================

# oracle_since <byte-offset>: the bytes AFTER the offset (rotation-safe).
oracle_since() {
  _off="${1:-0}"
  _sz="$(oracle_mark)"
  [ "${_sz:-0}" -lt "${_off:-0}" ] && _off=0     # rotated/re-created: start over
  tail -c "+$(( _off + 1 ))" "$MSSLOG" 2>/dev/null
}
# DIAGNOSTIC SCAN, ROLLING: oracle_diag <ERE> reads only the bytes that arrived
# since the LAST call (OD_MARK is the caller's step-start mark), so a ~1 Hz
# cadence costs ~130 KB of tmpfs reads at the capture's 8 MB/min -- where a
# per-pass `tail -c +mark | grep` re-read everything since the step began and,
# before the 2026-12-17 rotation fix, up to 478 MB of it.  A rotation (size
# shrinks below the mark) reads nothing this pass: diagnostics must never fire
# on the retained tail's STALE lines.  Nothing that decides pass/fail calls
# this -- it only NAMES a failure early when the capture happens to be live.
oracle_diag() {
  [ -f "$MSSLOG" ] || return 1
  _dz="$(oracle_mark)"
  [ "$_dz" -gt "${OD_MARK:-0}" ] || return 1
  if oracle_since "$OD_MARK" | grep -aqE "$1"; then OD_MARK="$_dz"; return 0; fi
  OD_MARK="$_dz"
  return 1
}

# the last surface id MS-S built an encoder for -- a one-line DIAGNOSTIC for
# the operator (`status`/`watch`), never a gate.  Empty when the capture has
# said nothing yet.
oracle_last_share() {
  otail | grep -ao "share_surface_id = [0-9]*" 2>/dev/null | tail -n 1 | sed 's/.*= *//'
}
oracle_live() { [ -s "$MSSLOG" ] 2>/dev/null; }

# read-only preconditions; echoes the reason on failure
handover_check() {
  presenter_ok || { say "HANDOVER NO-GO: no presenter (start mib3egl $OURID first)"; return 1; }
  _buf="$(surface_has_buffer)"
  echo "$_buf" | grep -qE "original size:[^0-9]*x=[1-9][0-9]*" \
    || { say "HANDOVER NO-GO: ivi $OURID has NO committed buffer (${_buf:-no LayerManagerControl})"; return 1; }
  [ "$(id_of "$(uris)" "$OURNAME")" = "$OURID" ] && say "HANDOVER: our element already attached" || true
  say "HANDOVER CHECK OK: presenter owns ivi $OURID with a committed buffer"
  return 0
}

handover_park() {
  R="$(uris)"; NAVU="$(uri_of "$R" $NAVNAME)"
  if [ -z "$NAVU" ]; then
    say "nav element already absent (parked)"
    say "HANDOVER PARK: nav was already absent; no stop expected"
    return 0
  fi
  port_probe; _pre="$PP_CLS"
  say "park: udp/$SPORT is '$_pre' before the delete"
  bc "handover:park $NAVU"; h DELETE "http://$RSI:$DMP$NAVU" >/dev/null; echo
  if ! port_view; then
    sleep 3; say "HANDOVER PARK: DEGRADED (no /proc port view) -- slept 3s instead of watching MS-S's udp/$SPORT socket close"
    return 0
  fi
  # WAIT for MS-S's own socket to close: the TransportStream's dtor is the
  # (ip,port) being freed, and the kernel says so directly.  (The log's
  # `STOP STREAMING` line was only MS-S's echo of this event, and reading it
  # cost 5-6 s per poll on the 2026-12-17 drive.)
  _park_t="${MIB3_DLV_PARK_T:-8}"
  _t0="$(now_ms)"
  while :; do
    port_probe
    case "$PP_CLS" in
      free)
        say "HANDOVER PARK OK: MS-S's udp/$SPORT socket closed (${_pre} -> free) after $(( $(now_ms) - _t0 ))ms"
        return 0 ;;
      ours)
        say "HANDOVER PARK OK: MS-S's udp/$SPORT socket is gone (the port is OURS -- unbind before a fresh bind) after $(( $(now_ms) - _t0 ))ms"
        return 0 ;;
    esac
    [ $(( $(now_ms) - _t0 )) -ge $(( _park_t * 1000 )) ] && break
    nap "$OPOLL"
  done
  say "HANDOVER PARK WARN: udp/$SPORT is still '$PP_CLS' after ${_park_t}s -- MS-S has not dropped its stream"
  say "  (this is exactly the state that makes our start fail silently with"
  say "   'Failed to create transportStream'; do NOT attach yet)"
  [ "${NOOR:-0}" != "1" ] && oracle_tail
  return 1
}

handover_attach() {
  R="$(uris)"; D="$(disps)"; S="$(sps)"
  DISP="$(uri_of "$D" navi-kombi-display)"; SP="$(uri_of "$S" $SPNAME)"
  valid_uri "$DISP" || { say "HANDOVER NO-GO: bad display uri '$DISP'"; return 1; }
  valid_uri "$SP"   || { say "HANDOVER NO-GO: bad sp uri '$SP'"; return 1; }
  _mk="$(oracle_mark)"           # marked BEFORE any POST (h() clobbers _m, not _mk)
  OD_MARK="$_mk"                 # the diagnostic scanner starts from the same mark
  EXIST="$(id_of "$R" $OURNAME)"
  if [ "$EXIST" = "$OURID" ]; then
    say "our element already registered (internalIdentifier=$OURID)"
    port_probe
    if [ "$PP_CLS" = "mss" ] && [ -z "$(uri_of "$(uris)" "$NAVNAME")" ]; then
      say "HANDOVER ATTACH OK: already attached (MS-S owns udp/$SPORT and the nav element is absent)"
      return 0
    fi
    # not streaming ours (or the nav element came back): let resync re-arm it
    say "HANDOVER ATTACH: element present but MS-S is not streaming it (udp/$SPORT '$PP_CLS') -> run: $0 handover arm"
    return 0
  fi
  # THE RE-CREATED-NAV TRAP, caught in the ELEMENT LIST (RSI truth).  While the
  # nav element exists its TransportStream keeps (ip,port) and ours can never
  # start: the old code waited for the log to name this, the list says it now.
  _navstill="$(uri_of "$(uris)" "$NAVNAME")"
  if [ -n "$_navstill" ]; then
    say "HANDOVER ATTACH REFUSED: the nav element is still present -- its stream"
    say "  keeps (ip,port) and ours can never start.  Park first:  $0 handover park"
    return 2
  fi
  port_probe; _pre="$PP_CLS"; _pre_ino="$PP_INO"
  bc "handover:attach"
  h POST "http://$RSI:$DMP/displaymanagement/renderingSurfaces" \
    "{\"name\":\"$OURNAME\",\"display\":\"$DISP\",\"streamParameters\":\"$SP\",\"topLeftX\":0,\"topLeftY\":0,\"width\":$CLW,\"height\":$CLH}" >/dev/null; echo
  # wait for the ELEMENT to appear (an event), not a blind `sleep 1`: the id is
  # assigned by the server at create, so the read-back is the only honest gate.
  _i=0
  while [ "$_i" -lt 30 ]; do
    GOT="$(id_of "$(uris)" "$OURNAME")"
    [ "$GOT" = "$OURID" ] && break
    nap 0.1; _i=$((_i+1))
  done
  [ "$GOT" = "$OURID" ] || { say "HANDOVER NO-GO: element id='$GOT' (want $OURID)"; oracle_tail; return 1; }
  if ! port_view; then
    sleep 2; say "HANDOVER ATTACH: DEGRADED (no /proc port view) -- element created; cannot watch MS-S take it"
    return 0
  fi
  # WAIT for MS-S to build a stream for ours: MS-S owning udp/$SPORT with an
  # inode this step has not seen.  (MS-S creates the TransportStream BEFORE it
  # configures the encoder, so the fd count is deliberately NOT required here.)
  _t0="$(now_ms)"; _deadline=$(( _t0 + ${MIB3_DLV_ATTACH_T:-20} * 1000 )); _pass=0
  while :; do
    port_probe
    if port_is_new "$_pre_ino"; then
      say "HANDOVER ATTACH OK: MS-S built a stream for ours (udp/$SPORT ${_pre:-?} -> mss, inode $PP_INO) after $(( $(now_ms) - _t0 ))ms"
      return 0
    fi
    # diagnostics at ~1 Hz: name the two silent wedges the moment MS-S logs them
    if [ "${NOOR:-0}" != "1" ] && [ $(( _pass % 7 )) -eq 6 ] && oracle_live; then
      if oracle_diag "Failed to create transportStream"; then
        say "HANDOVER FAIL: 'Failed to create transportStream' -- an (ip,port) stream still exists"
        oracle_tail; return 2
      fi
      if oracle_diag "startShareInternal status = "; then
        say "HANDOVER FAIL: holder status wedged ('startShareInternal status = N') -- run: $0 handover arm (resync clears it)"
        oracle_tail; return 2
      fi
    fi
    [ "$(now_ms)" -ge "$_deadline" ] && break
    nap "$OPOLL"; _pass=$((_pass+1))
  done
  say "HANDOVER ATTACH FAIL: MS-S did not take udp/$SPORT within ${MIB3_DLV_ATTACH_T:-20}s (state '$PP_CLS')"
  oracle_tail
  return 1
}

handover_arm() {
  S="$(sps)"; SP="$(uri_of "$S" $SPNAME)"
  valid_uri "$SP" || { say "HANDOVER NO-GO: bad sp uri '$SP'"; return 1; }
  _mk="$(oracle_mark)"
  OD_MARK="$_mk"
  port_probe; _pre="$PP_CLS"; _pre_ino="$PP_INO"
  tmark
  bc "handover:arm (resync 0->1)"
  # resync is TIMESTAMP-GATED in updateStreamParametersElement @0x131a30: it fires only
  # on resync==true AND a changed timestamp.  Re-POSTing true after it was latched true
  # is a NO-OP (session 6 hit exactly this), so drive a real 0 -> 1 transition.  The
  # timestamp resolves to ONE SECOND, so the `true` must land in a later second than the
  # `false` -- waiting for the second to turn is what makes it a real transition (and it
  # costs at most 1 s, instead of a flat `sleep 1` that is only *usually* enough).
  if [ "${MIB3_DLV_RESYNC_FLIP:-1}" = "1" ]; then
    h POST "http://$RSI:$DMP$SP" '{"resync":false}' >/dev/null 2>&1; echo
    nap_next_second
  fi
  h POST "http://$RSI:$DMP$SP" '{"resync":true}' >/dev/null; echo
  if ! port_view; then
    sleep 4; say "HANDOVER ARM: DEGRADED (no /proc port view) -- resync sent; cannot watch the encoder"
    return 0
  fi
  # The resync destroys and re-creates the TransportStream, so the kernel proof
  # is a NEW MS-S inode on udp/$SPORT -- and, because the stream alone is not
  # pixels (MS-S binds BEFORE it configures the encoder), the fd count crossing
  # $FDSMIN when the fd view exists.  The old proof was the log's
  # `share_surface_id = $OURID` line.
  _t0="$(now_ms)"; _deadline=$(( _t0 + ${MIB3_DLV_ARM_T:-8} * 1000 )); _pass=0; _f=""
  while :; do
    port_probe
    if port_is_new "$_pre_ino"; then
      _f=""; fds_view && _f="$(msf_fds)"
      if ! fds_view || [ "${_f:-0}" -ge "$FDSMIN" ]; then
        tstep arm
        say "HANDOVER ARM OK: stream + encoder rebuilt for $OURID (udp/$SPORT mss inode $PP_INO, fds=${_f:-n/a}) after $(( $(now_ms) - _t0 ))ms"
        return 0
      fi
      # a stream with no encoder yet: keep waiting inside the same budget
    fi
    # diagnostics at ~1 Hz: the absent-surface wedge is the one case the kernel
    # cannot name (the stream IS built, the encoder is not)
    if [ "${NOOR:-0}" != "1" ] && [ $(( _pass % 7 )) -eq 6 ] && oracle_live; then
      if oracle_diag "Specified surface \(ID:$OURID\) does not exist"; then
        say "HANDOVER ARM FAIL: Weston says ivi $OURID does not exist -- the presenter is not committing"
        tstep arm
        return 1
      fi
    fi
    [ "$(now_ms)" -ge "$_deadline" ] && break
    nap "$OPOLL"; _pass=$((_pass+1))
  done
  say "HANDOVER ARM FAIL: no encoder for $OURID within ${MIB3_DLV_ARM_T:-8}s (udp/$SPORT '$PP_CLS', fds=${_f:-n/a})"
  oracle_tail; return 1
}

# ----------------------------------------------------------------------------
# handover switch [fps] -- THE UP DIRECTION, event driven.
#
# The field measured 65 s and 71 s from the phone's cluster stream starting to our
# map appearing: the old flow was park -> attach -> arm as three separate LOCKED
# invocations, each with its own gate, so MS-S needed three of its ~1 Hz samples --
# and `park` alone waited up to 20 s for `STOP STREAMING` before it would even try
# to attach.  Three facts make ONE pass enough:
#
#   * MS-S applies a DIFF of the element list, REMOVALS FIRST, so a nav delete and
#     our create in the same sample window are applied in one pass: stopShare(nav)
#     frees (ip,port) and startShare(3000) takes it.  The two mutations go out back
#     to back and the two waits collapse into one.
#   * MS-S names each failure the moment it happens, and when the capture is
#     live that name ends the gate early instead of sitting out a timeout:
#     `Failed to create transportStream` (the (ip,port) dedup = the
#     re-created-nav trap) and `startShareInternal status = N` (holder wedged)
#     both mean "resync", while `Specified surface (ID:3000) does not exist`
#     means the presenter is not committing -- hopeless, stop now.  Without the
#     capture the SAME decisions come from the kernel, just at timeout speed:
#     the gate only passes on MS-S owning udp/$SPORT with a NEW inode plus the
#     fd count, and everything else falls through to the resync rescue.
#   * a resync is the only thing that clears either wedge, so it is the rescue, run
#     at most ONCE and gated the same way.
#
# ON TOTAL FAILURE IT ROLLS BACK: the nav element is re-created and a resync issued,
# so the car's map is streaming again and "the nav is still up; nothing of ours is on
# screen" is TRUE rather than assumed.
#
# ORDER THAT REMAINS LOAD-BEARING: the framerate is written AFTER the element churn
# (which resets the field) and BEFORE the resync/arm (when MS-S builds the stream),
# never on a live stream -- MS-S would treat the share as a new stream identity and
# the ECU ends up with two encoders interleaved.  The write runs in the BACKGROUND
# during the gate wait and is joined before the resync, so the order is unchanged and
# most of its cost is hidden.
# ----------------------------------------------------------------------------
# ----------------------------------------------------------------------------
# switch_gate <byte-mark> <budget-ms> -> 0 ok | 1 wedge | 2 absent | 3 timeout
#
# PASS needs the KERNEL: MS-S owns udp/$SPORT with an inode the switch has not
# already seen (SW_PRE_INO, captured before the mutations), plus the fd count
# when the fd view exists -- the diff applied stopShare(nav)+startShare(3000)
# in one sample, so a NEW socket means OURS is the only element left to stream.
# The oracle lines are the ACCELERATOR: they name the wedge early when the
# capture is live, and without it the same cases resolve at timeout speed
# through the resync rescue.
# ----------------------------------------------------------------------------
switch_gate() {
  sg_mark="$1"; sg_budget="$2"
  sg_deadline=$(( $(now_ms) + sg_budget ))
  SG_T0="$(now_ms)"; OD_MARK="$sg_mark"; sg_pass=0; sg_f=""
  while :; do
    port_probe
    if port_is_new "$SW_PRE_INO"; then
      sg_f=""; fds_view && sg_f="$(msf_fds)"
      if ! fds_view || [ "${sg_f:-0}" -ge "$FDSMIN" ]; then
        GATE_WAIT=$(( $(now_ms) - SG_T0 ))
        [ -z "$sg_f" ] && sg_f="n/a"
        return 0
      fi
    fi
    if [ "${NOOR:-0}" != "1" ] && [ $(( sg_pass % 7 )) -eq 6 ] && oracle_live; then
      if oracle_diag "Specified surface \(ID:$OURID\) does not exist"; then
        GATE_WAIT=$(( $(now_ms) - SG_T0 )); return 2
      fi
      if oracle_diag "Failed to create transportStream|startShareInternal status = "; then
        GATE_WAIT=$(( $(now_ms) - SG_T0 )); return 1
      fi
    fi
    [ "$(now_ms)" -ge "$sg_deadline" ] && { GATE_WAIT=$(( $(now_ms) - sg_deadline + sg_budget )); return 3; }
    nap 0.12; sg_pass=$((sg_pass+1))
  done
}
fps_helper() {
  for f in "${MIB3_DLV_FPSH:-}" "$(dirname "$0")/stream_fps.sh" /tmp/kit/stream_fps.sh; do
    [ -n "$f" ] && [ -f "$f" ] && { printf '%s' "$f"; return 0; }
  done
  return 1
}
handover_switch() {
  _fps="${1:-}"
  hs_all="$(now_ms)"; TIMING=""; T_SUM=0; tmark
  MUTSUB=""; EXTRA=""; REQ=""; FLUSH=""
  handover_check || { say "HANDOVER SWITCH: NO-GO (see above)"; return 1; }
  tstep precheck
  sub_reset
  sub0; R="$(uris)"; D="$(disps)"; S="$(sps)"; sub_add lists
  DISP="$(uri_of "$D" navi-kombi-display)"; SP="$(uri_of "$S" $SPNAME)"
  NAVU="$(uri_of "$R" $NAVNAME)"
  valid_uri "$DISP" || { say "HANDOVER SWITCH NO-GO: bad display uri '$DISP'"; return 1; }
  valid_uri "$SP"   || { say "HANDOVER SWITCH NO-GO: bad sp uri '$SP'"; return 1; }
  [ -n "$SP" ] || { say "HANDOVER SWITCH NO-GO: no streamParameters uri"; return 1; }
  sub0; _mk="$(oracle_mark)"; sub_add mark
  # the pre-state the gate discriminates on: which socket owns udp/$SPORT right
  # now (untimed -- it lands in mut_other, one awk over a kernel file)
  port_probe; SW_PRE_CLS="$PP_CLS"; SW_PRE_INO="${PP_INO:--}"

  # ---- [1] the two list mutations, back to back: ONE MS-S sample window ------
  if [ -n "$NAVU" ]; then
    sub0; bc "switch:park $NAVU"; sub_add sync      # bc does a write+sync
    sub0; h DELETE "http://$RSI:$DMP$NAVU" >/dev/null; sub_add del; echo
  else
    say "HANDOVER SWITCH: nav element already absent (parked)"
  fi
  # The element list is re-read HERE, deliberately: the park above has already
  # been issued, so a cached list could take the other branch -- reusing the
  # precheck's list would be a BEHAVIOUR change, and Phase 0 may not make one.
  # Hoisting the GET into a variable keeps the request count identical (one) and
  # makes it timeable.
  sub0; _elu="$(uris)"; sub_add get
  if [ "$OURID" != "$(id_of "$_elu" $OURNAME)" ]; then
    sub0; bc "switch:attach"; sub_add sync
    sub0; h POST "http://$RSI:$DMP/displaymanagement/renderingSurfaces" \
      "{\"name\":\"$OURNAME\",\"display\":\"$DISP\",\"streamParameters\":\"$SP\",\"topLeftX\":0,\"topLeftY\":0,\"width\":$CLW,\"height\":$CLH}" >/dev/null; sub_add post; echo
  else
    say "HANDOVER SWITCH: our element already registered (internalIdentifier=$OURID)"
  fi
  tstep mutations
  MUTSUB="$(sub_str "$T_LAST")"
  _t_last_mut="$T_MARK"     # the moment the last mutation returned (step end)

  # ---- the optional framerate write: right place in the order, off the path --
  _fpslog="$(dirname "$BCF")/switch_fps.log"   # /dev/shm on the unit, the state dir on the desk
  _fpsbg=""
  if [ -n "$_fps" ] && [ "$_fps" != "0" ]; then
    # cheap read first: the element is usually already at the wanted value
    # (bring_up.sh sets it once), and a write that changes nothing still costs a
    # read-back verify -- i.e. ~1.3 s on the critical path, for nothing.
    _cur="$(curl -sS --max-time 8 "http://$RSI:$DMP/displaymanagement/streamParameters" 2>/dev/null \
            | sed -n 's/.*"framerate":\([0-9][0-9]*\).*/\1/p' | head -n1)"
    if [ "$_cur" = "$_fps" ]; then
      say "HANDOVER SWITCH: framerate already $_fps -- no write, no delay"
    elif FPSH="$(fps_helper)"; then
      ( sh "$FPSH" set "$_fps" ) > "$_fpslog" 2>&1 & _fpsbg=$!
      say "HANDOVER SWITCH: framerate ${_cur:-?} -> $_fps being set (background, joined before the resync)"
    else
      say "HANDOVER SWITCH: stream_fps.sh not found -- framerate left at the shipped value"
    fi
  fi

  # ---- [2] ONE gate, whichever of MS-S's answers comes first -----------------
  _win=$(( ${MIB3_DLV_SWITCH_T:-6} * 1000 ))
  switch_gate "$_mk" "$_win"; _g="$?"
  tstep gate
  # H5 (is the gate mostly log-stream flush?): the number that decides it is the
  # gap between "the last mutation returned" and "MS-S's matching line appeared".
  # Both are already known -- the first from the end of the mutations step, the
  # second from the moment the gate returned -- so this costs one now_ms().
  [ "$_g" = "0" ] && {
    FLUSH=$(( $(now_ms) - _t_last_mut )); [ "$FLUSH" -lt 0 ] && FLUSH=0
    EXTRA="$EXTRA flush=${FLUSH}ms"
  }
  case "$_g" in
    0) say "HANDOVER SWITCH OK: MS-S is streaming ours (udp/$SPORT new inode, fds=${sg_f:-n/a}) in ${GATE_WAIT}ms (single pass, no resync yet)" ;;
    2) say "HANDOVER SWITCH FAIL: Weston says ivi $OURID does not exist -- the presenter is not committing"
       hand_back_to_nav_rollback "$DISP" "$SP" || true; return 1 ;;
    1) say "HANDOVER SWITCH: MS-S refused the share (dedup/holder) -> resync rescue" ;;
    *) say "HANDOVER SWITCH: no new stream on udp/$SPORT within ${MIB3_DLV_SWITCH_T:-6}s -> resync rescue" ;;
  esac

  # join the framerate write BEFORE the resync (the order is load-bearing)
  if [ -n "$_fpsbg" ]; then
    _i=0; while [ "$_i" -lt 80 ] && kill -0 "$_fpsbg" 2>/dev/null; do nap 0.1; _i=$((_i+1)); done
    kill -9 "$_fpsbg" 2>/dev/null
    if [ -f "$_fpslog" ]; then grep -aE "VERIFIED|already|NOT VERIFIED" "$_fpslog" 2>/dev/null | sed 's/^/  /'; fi
    tstep fps
  fi

  # ---- [3] the resync: the trigger the ECU re-acquires on --------------------
  # It is also the rescue for the two wedges above, so it runs when the gate did
  # not already prove a built encoder.
  tmark
  if [ "$_g" != "0" ]; then
    # the trap needs the nav element GONE before the resync, or the resync hands
    # (ip,port) straight back to it (removals-then-additions, element list order)
    _nu="$(uri_of "$(uris)" $NAVNAME)"
    if [ -n "$_nu" ]; then
      say "HANDOVER SWITCH: re-created nav element found during the rescue -- deleting it first"
      bc "switch:rescue-park $_nu"; h DELETE "http://$RSI:$DMP$_nu" >/dev/null; echo
    fi
  fi
  # the second gate discriminates against the socket MS-S holds RIGHT NOW --
  # captured BEFORE the resync posts, because the resync itself destroys and
  # rebuilds that socket, and the gate must see the REBUILD as the new one.
  # (Capturing it after the posts is a self-defeating gate: it would demand an
  # inode newer than the one the resync just produced -- the bench caught this.)
  port_probe; SW_PRE_CLS="$PP_CLS"; SW_PRE_INO="${PP_INO:--}"
  _mk2="$(oracle_mark)"
  bc "switch:arm (resync 0->1)"
  if [ "${MIB3_DLV_RESYNC_FLIP:-1}" = "1" ]; then
    h POST "http://$RSI:$DMP$SP" '{"resync":false}' >/dev/null 2>&1; echo
    nap_next_second
  fi
  h POST "http://$RSI:$DMP$SP" '{"resync":true}' >/dev/null; echo
  _t_resync="$(now_ms)"        # the last wire call of this switch returned here
  if ! port_view; then
    say "HANDOVER SWITCH: DEGRADED (no /proc port view) -- mutations sent, resync sent, cannot verify"
    hs_all=$(( $(now_ms) - hs_all ))
    tline switch "$hs_all" " (DEGRADED: no port view, no flush)"
    return 0
  fi
  switch_gate "$_mk2" "$_win"; _g2="$?"
  tstep resync
  [ "$_g2" = "0" ] && {
    FLUSH2=$(( $(now_ms) - _t_resync )); [ "$FLUSH2" -lt 0 ] && FLUSH2=0
    EXTRA="$EXTRA flush2=${FLUSH2}ms"
  }
  if [ "$_g2" = "0" ]; then
    say "HANDOVER SWITCH OK: MS-S rebuilt the stream for ours after the resync (udp/$SPORT, fds=${sg_f:-n/a}, ${GATE_WAIT}ms)"
    hs_all=$(( $(now_ms) - hs_all ))
    tline switch "$hs_all"
    do_verify
    return 0
  fi
  say "HANDOVER SWITCH FAIL: no stream for $OURID after the resync (udp/$SPORT '$PP_CLS', gate=$_g2)"
  oracle_tail
  hand_back_to_nav_rollback "$DISP" "$SP" || true
  return 2
}
# put the car's map back after a failed switch.  Not a "back" (nothing of ours was
# ever on screen): just make sure a TransportStream exists and belongs to the nav,
# so the cluster is not left with no stream at all while we report failure.
hand_back_to_nav_rollback() {
  _disp="$1"; _sp="$2"
  say "HANDOVER SWITCH: ROLLBACK -- restoring the car's nav element so the cluster keeps its own map"
  bc "switch:rollback"
  # OUR element must go FIRST: while it is registered it keeps asking for ivi 3000,
  # and MS-S would grab it (and fail) instead of the nav on the resync -- that is
  # the same (ip,port) dedup that created this situation.
  _ou="$(uri_of "$(uris)" $OURNAME)"
  if [ -n "$_ou" ]; then
    bc "switch:rollback:delete-ours $_ou"
    h DELETE "http://$RSI:$DMP$_ou" >/dev/null; echo
  fi
  if [ -z "$(uri_of "$(uris)" $NAVNAME)" ]; then
    h POST "http://$RSI:$DMP/displaymanagement/renderingSurfaces" \
      "{\"name\":\"$NAVNAME\",\"display\":\"$_disp\",\"streamParameters\":\"$_sp\",\"topLeftX\":0,\"topLeftY\":0,\"width\":$CLW,\"height\":$CLH}" >/dev/null; echo
  fi
  if ! port_view; then
    nap 3; say "HANDOVER SWITCH: rollback DEGRADED (no /proc port view) -- nav re-created + resync sent"
    return 0
  fi
  port_probe; _rino="$PP_INO"
  h POST "http://$RSI:$DMP$_sp" '{"resync":false}' >/dev/null 2>&1; echo; nap_next_second
  h POST "http://$RSI:$DMP$_sp" '{"resync":true}' >/dev/null 2>&1; echo
  _t0="$(now_ms)"
  while :; do
    port_probe
    if port_is_new "$_rino"; then
      say "HANDOVER SWITCH: rollback OK -- the car's map is streaming again (MS-S rebuilt udp/$SPORT, inode $PP_INO)"
      return 0
    fi
    [ $(( $(now_ms) - _t0 )) -ge $(( ${MIB3_DLV_ROLLBACK_T:-6} * 1000 )) ] && break
    nap "$OPOLL"
  done
  say "HANDOVER SWITCH: rollback FAILED -- the car's map is not streaming (udp/$SPORT '$PP_CLS'); the cluster keeps its last frame"
  return 1
}


# Re-assert the Path B park while we already own the cluster UDP source port.
# The nav engine is documented to re-create its renderingSurface element during
# a session (steering-wheel zoom is the common trigger).  We already hold the
# source port, so deleting the element needs no port wait; the caller just
# needs the element gone so MS-S cannot attach a competing stream.
handover_repark() {
  R="$(uris)"; NAVU="$(uri_of "$R" $NAVNAME)"
  if [ -z "$NAVU" ]; then
    say "HANDOVER REPARK: nav element absent"
    return 0
  fi
  bc "handover:repark $NAVU"
  say "REPARK: nav element appeared while active -- deleting $NAVU"
  h DELETE "http://$RSI:$DMP$NAVU" >/dev/null; echo
  _i=0
  while [ "$_i" -lt 10 ]; do
    R="$(uris)"
    if [ -z "$(uri_of "$R" $NAVNAME)" ]; then
      say "HANDOVER REPARK OK: nav element removed"
      return 0
    fi
    nap 0.1; _i=$((_i+1))
  done
  say "HANDOVER REPARK FAIL: nav element still present"
  return 1
}

# ----------------------------------------------------------------------------
# handover back [secs] -- THE DOWN DIRECTION: put the cluster back on the car's own
# map (ivi 33).  Used by transition_ctl.sh's SHUTDOWN/FALLBACK path.
#
# Not just `restore`: it is gated on OBSERVABLES (the kernel's port table and
# the RSI's element list), and it knows the trap that makes a plain "delete
# ours, create the nav" leave the cluster on our stale frame:
#
#   THE RE-CREATED-NAV TRAP.  If the nav engine re-created its element during our
#   session (the documented behaviour), MS-S's diff identity (surfaceId, ip, port)
#   says the nav is "already present" -- so deleting OUR element runs
#   stopShare(ours) but NEVER startShare for the nav (no identity changed).
#   Result: no TransportStream at all, the cluster retains our last frame, and every
#   gate looks "fine".  Only a resync (stop+recreate) forces a start, so step 3
#   retries through one.  [STATIC]+[EXEC]
# ----------------------------------------------------------------------------
handover_back() {
  _to="${1:-20}"                       # the SLOW budget (rescue path)
  _fast=$(( ${MIB3_DLV_BACK_T:-3} * 1000 ))   # the FAST budget: one sample + encoder
  hb_t0="$(now_ms)"; TIMING=""; T_SUM=0; tmark
  MUTSUB=""; EXTRA=""; REQ=""; FLUSH=""
  sub_reset
  sub0; R="$(uris)"; D="$(disps)"; S="$(sps)"; sub_add lists
  DISP="$(uri_of "$D" navi-kombi-display)"; SP="$(uri_of "$S" $SPNAME)"
  OURU="$(uri_of "$R" $OURNAME)"; NAVU="$(uri_of "$R" $NAVNAME)"
  valid_uri "$DISP" || { say "HANDOVER BACK NO-GO: bad display uri '$DISP'"; return 1; }
  sub0; _mk="$(oracle_mark)"; sub_add mark
  OD_MARK="$_mk"

  # ---- TRAP PREDICTION (cheap, and it saves the whole fast gate) -------------
  # If the nav engine re-created its element during our session, MS-S already
  # sampled identity (33, ip, port): it tried startShare, the (ip,port) dedup
  # refused and it will NOT retry while that identity stays in its stream
  # list.  The tell is RSI TRUTH now -- the nav element EXISTS while our
  # session is live -- because reading it costs one GET, where the old second
  # tell (grep the capture for `Failed to create transportStream`) cost a 2 MB
  # tail+grep on every back.  Neither is required: the fast gate below still
  # catches the trap, it just pays its budget first.
  _trap=0
  [ -n "$NAVU" ] && _trap=1
  # the pre-state the gates discriminate on (untimed: one awk over a kernel file)
  port_probe; _pre="$PP_CLS"; _pre_ino="$PP_INO"

  # [1] BOTH mutations in one sample window.  MS-S applies removals first, so a
  #     single pass does stopShare(ours) -> (ip,port) freed -> startShare(33).
  #     Waiting for `STOP STREAMING` first (the old step 2) cost a whole extra
  #     MS-S sample for no gain: nothing here depends on it.
  if [ -n "$OURU" ]; then
    sub0; bc "handover:back:delete-ours $OURU"; sub_add sync
    sub0; h DELETE "http://$RSI:$DMP$OURU" >/dev/null; sub_add del; echo
  else
    # NOTHING OF OURS IS ATTACHED, so there is nothing to take down -- but
    # that does NOT mean the car's map is streaming.  The cheap exit is gated
    # on the KERNEL: MS-S owning udp/$SPORT while the nav element is present
    # means a nav TransportStream is live (the old gate read the capture's
    # last share_surface_id line to say the same thing).
    if [ "$_pre" = "mss" ] && [ -n "$NAVU" ]; then
      say "HANDOVER BACK OK: nothing of ours was attached and MS-S already owns udp/$SPORT (the car's map is streaming)"
      return 0
    fi
    say "HANDOVER BACK: nothing of ours was attached (udp/$SPORT '$_pre')"
  fi
  if [ -z "$NAVU" ]; then
    [ -n "$SP" ] || { say "HANDOVER BACK NO-GO: no streamParameters uri"; return 1; }
    sub0; bc "handover:back:create-nav"; sub_add sync
    sub0; h POST "http://$RSI:$DMP/displaymanagement/renderingSurfaces" \
      "{\"name\":\"$NAVNAME\",\"display\":\"$DISP\",\"streamParameters\":\"$SP\",\"topLeftX\":0,\"topLeftY\":0,\"width\":$CLW,\"height\":$CLH}" >/dev/null; sub_add post; echo
  else
    say "HANDOVER BACK: the nav element is already present (trap predicted: no startShare will come without a resync)"
  fi
  if ! port_view; then
    say "HANDOVER BACK: DEGRADED (no /proc port view) -- mutations sent; cannot watch MS-S rebuild"
    nap 3
    return 0
  fi
  tstep mutations
  MUTSUB="$(sub_str "$T_LAST")"
  _t_last_mut="$T_MARK"     # the moment the last mutation returned (step end)

  # [2] FAST gate: MS-S owns udp/$SPORT AGAIN, with an inode this step has not
  #     seen (the old gate was `share_surface_id = 33` in the capture).  The
  #     inode is the discrimination: right after the mutations the port may
  #     STILL be the old mss socket for up to one MS-S sample, and "mss" alone
  #     would call that a success.  The fd count is advisory here -- the task's
  #     own contract -- printed at the moment of the pass, never a blocker.
  if [ "$_trap" = "0" ]; then
    _t0="$(now_ms)"
    while :; do
      port_probe
      if port_is_new "$_pre_ino"; then
        tstep gate
        FLUSH=$(( $(now_ms) - _t_last_mut )); [ "$FLUSH" -lt 0 ] && FLUSH=0
        EXTRA="$EXTRA flush=${FLUSH}ms"
        _f=""; fds_view && _f="$(msf_fds)"
        say "HANDOVER BACK OK: MS-S owns udp/$SPORT again (nav stream rebuilt, inode $PP_INO${_f:+, fds=$_f}) after $(( $(now_ms) - _t0 ))ms"
        tline back "$(( $(now_ms) - hb_t0 ))"
        return 0
      fi
      [ $(( $(now_ms) - _t0 )) -ge "$_fast" ] && break
      nap "$OPOLL"
    done
    say "HANDOVER BACK: MS-S does not own udp/$SPORT within ${MIB3_DLV_BACK_T:-3}s ('$(port_state)')"
  fi

  # [3] THE RESCUE -- forced (predicted) or earned (the fast gate timed out).
  say "HANDOVER BACK: no nav share yet -- forcing a resync (re-created-nav trap)"
  bc "handover:back:resync"
  port_probe; _ino2="$PP_INO"
  if [ "${MIB3_DLV_RESYNC_FLIP:-1}" = "1" ]; then
    h POST "http://$RSI:$DMP$SP" '{"resync":false}' >/dev/null 2>&1; echo; nap_next_second
  fi
  h POST "http://$RSI:$DMP$SP" '{"resync":true}' >/dev/null 2>&1; echo
  _t_resync="$(now_ms)"
  _t1="$(now_ms)"
  while :; do
    port_probe
    if port_is_new "$_ino2"; then
      tstep rescue
      FLUSH2=$(( $(now_ms) - _t_resync )); [ "$FLUSH2" -lt 0 ] && FLUSH2=0
      EXTRA="$EXTRA flush2=${FLUSH2}ms"
      say "HANDOVER BACK OK (after resync): MS-S rebuilt the nav stream (udp/$SPORT inode ${_ino2:-none} -> $PP_INO)"
      tline back "$(( $(now_ms) - hb_t0 ))"
      return 0
    fi
    [ $(( $(now_ms) - _t1 )) -ge $(( _to * 1000 )) ] && break
    nap "$OPOLL"
  done
  if [ "$PP_CLS" = "ours" ]; then
    say "HANDOVER BACK FAIL: udp/$SPORT is still OURS -- the sender must unbind before the car's map can return"
  else
    say "HANDOVER BACK FAIL: the car's map is not streaming again (udp/$SPORT '$PP_CLS' after ${_to}s)"
  fi
  oracle_tail
  return 2
}

do_handover() {
  _st="${1:-full}"
  _to="${2:-}"
  case "${SPORT:-}" in
    ''|*[!0-9]*)
      say "HANDOVER NO-GO: multi-screen-server source port is unknown (set MIB3_DLV_SPORT to override)"
      return 1 ;;
  esac
  [ -n "$(mss_pids)" ] || { say "HANDOVER NO-GO: multi-screen-server process not found"; return 1; }
  bc "handover:start stage=$_st"
  # The capture is DIAGNOSTICS ONLY (opt-out via MIB3_DLV_ORACLE=0 from
  # pathb_daemon.sh so long drives don't write 8 MB/min to tmpfs).
  if [ "${MIB3_DLV_ORACLE:-1}" = "1" ]; then
    oracle_ensure
  fi
  if oracle_live; then NOOR=0; else
    NOOR=1
    [ "${MIB3_DLV_ORACLE:-1}" = "1" ] && {
      say "HANDOVER NOTE: the MS-S log capture is silent (port $LOGPORT closed?) -- the named-failure"
      say "  diagnostics are off; the gates run on the kernel + the RSI alone."
    }
  fi
  # The port view is the OPPOSITE: the primary gate.  Losing it is the only
  # thing that still degrades park/back to fixed waits.
  if port_view; then
    NOPT=0; port_probe
    say "port view: udp/$SPORT -> $PP_CLS${PP_INO:+ (inode $PP_INO, uid $PP_UID)}"
  else
    NOPT=1
    say "HANDOVER WARN: no /proc port view ($UDP6F / $UDPF unreadable) -- park/back DEGRADE to fixed waits."
  fi
  export NOOR NOPT
  # Every verb reports what its RSI requests cost and what curl returned.  The
  # switch/back verbs already put this on their HANDOVER TIMING line; the single
  # steps (park/attach/arm/full) print it here, so a `--max-time 8` expiry is
  # visible in EVERY path and not only in the timed ones.
  case "$_st" in
    check)  handover_check;  _rc=$?; rsi_report; return $_rc ;;
    park)   handover_park;   _rc=$?; rsi_report; return $_rc ;;
    attach) handover_attach; _rc=$?; rsi_report; return $_rc ;;
    arm)    handover_arm;    _rc=$?; rsi_report; return $_rc ;;
    back)   handover_back "${_to:-20}"; return $? ;;
    switch) handover_switch "${_to:-}"; return $? ;;
    repark) handover_repark; _rc=$?; rsi_report; return $_rc ;;
  esac
  handover_check || return 1
  handover_park  || { say "STOP: park not observed -- not attaching (run again when the kernel says udp/$SPORT is free)"; return 1; }
  handover_attach || return $?
  handover_arm    || return $?
  rsi_report
  do_verify
  bc "handover:done stage=$_st"
  say "HANDOVER COMPLETE: look at the cluster. If blank, the ECU may be latched -- an ignition cycle clears it"
}


do_portstate() {   # read-only operator/test verb: who owns udp/$SPORT right now
  case "${SPORT:-}" in
    ''|*[!0-9]*) say "portstate: multi-screen-server source port is unknown (set MIB3_DLV_SPORT)"; return 1 ;;
  esac
  if ! port_view; then
    say "portstate: no /proc port view ($UDP6F / $UDPF unreadable)"
    return 1
  fi
  port_probe
  say "udp/$SPORT state=$PP_CLS${PP_INO:+ inode=$PP_INO}${PP_UID:+ uid=$PP_UID}${PP_SRC:+ src=$PP_SRC}"
  return 0
}

watch_live() {
  _n="${1:-60}"; _i=0
  echo "[i] watch ${_n}s -- plug the iPhone and START A ROUTE IN APPLE MAPS (CarPlay nav)"
  printf "  %-6s %-10s %-9s %s\n" t frames msf_fds mss_last
  while [ "$_i" -lt "$_n" ]; do
    _f="$(grep -ao 'frames=[0-9x]*' /dev/shm/mib3helper.log 2>/dev/null | tail -n1)"
    _s="$(msf_fds)"
    _m="$(grep -aE 'STREAMING|surfaceId: [0-9]+|configure|add_listener' "$MSSLOG" 2>/dev/null | sed 's/^.*\[//' | tail -n1 | cut -c1-44)"
    printf "  %-6s %-10s %-9s %s\n" "${_i}s" "${_f:-?}" "${_s:-?}" "${_m:-<none>}"
    _i=$((_i+5)); sleep 5
  done
}

case "${1:-}" in
  status)  status ;;
  apply)   acquire || exit 1; do_apply ;;
  handover) shift; acquire || exit 1; do_handover "${1:-full}" "${2:-}"; exit $? ;;
  restore) acquire || exit 1; do_restore ;;
  verify)  do_verify ;;
  portstate) do_portstate ;;
  watch)   shift; watch_live "$@" ;;
  oracle)  shift; case "${1:-start}" in
             start) oracle_on ;;
             stop)  oracle_off ;;
             tail)  oracle_tail ;;
             *) echo "usage: $0 oracle {start|stop|tail}"; exit 2 ;;
           esac ;;
  *) echo "usage: $0 {status|apply|handover [check|park|attach|arm|switch [fps]|back [secs]|full]|verify|restore|portstate|watch [secs]|oracle {start|stop|tail}}"; exit 2 ;;
esac
