#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# wheel_zoom.sh -- the STEERING-WHEEL zoom lane's one-stop driver.
#
# Starts/stops the mib3wheel watcher that taps navsd's relativeSteps on the
# unit's maprenderer interface and relays zoom commands to the shim's control
# inbox (/dev/shm/mib3zoom.sock).
#
# SAFETY: read-only RSI (GET + WebSocket subscribe). RAM-only; never uses
# pkill; validates pidfile against /proc/<pid>/comm before acting.
# ============================================================================
set -u
KIT="${MIB3_KIT:-/tmp/kit}"
WHEEL="$KIT/mib3wheel"
STICK="${MIB3_DLV_STICK:-/dev/shm}"
LOG="$STICK/wheel.log"
PIDFILE="${MIB3_WHEEL_PIDFILE:-/dev/shm/wheel.pid}"
SOCK="${MIB3_SHIM_ZOOM_SOCK:-/dev/shm/mib3zoom.sock}"
SHIMLOG="${MIB3_SHIM_LOG:-/tmp/mib3shim.log}"
PORT="${MIB3_MR_PORT:-${MIB3_DLV_MRP:-}}"

for _lib in "${MIB3_ENV_SH:-}" "$KIT/mib3_env.sh" "$(dirname "$0")/mib3_env.sh" /tmp/kit/mib3_env.sh; do
  [ -n "$_lib" ] && [ -f "$_lib" ] && { . "$_lib"; break; }
done
MIB3_ENV_LOG=$LOG

say(){ echo "[wheel] $*"; }
say_log(){ say "$*"; printf '[wheel] %s\n' "$*" >>"$LOG" 2>/dev/null || true; }

ensure_port(){
  [ -n "${PORT:-}" ] && return 0
  if ! command -v mib3_mrp_port >/dev/null 2>&1; then
    say_log "[!] mib3_env.sh not loaded -- maprenderer RSI discovery unavailable"
    return 1
  fi
  PORT=$(mib3_mrp_port) || PORT=""
  if [ -z "$PORT" ]; then
    say_log "[!] maprenderer RSI endpoint not found (set MIB3_MR_PORT to override) -- refusing"
    return 1
  fi
  return 0
}

wheel_alive(){
  [ -r "$PIDFILE" ] || return 1
  _p=""; read -r _p <"$PIDFILE" 2>/dev/null || return 1
  case "${_p:-}" in ''|*[!0-9]*) return 1 ;; esac
  kill -0 "$_p" 2>/dev/null || return 1
  if [ -r "/proc/$_p/comm" ]; then
    _c=""; read -r _c <"/proc/$_p/comm" 2>/dev/null || _c=""
    [ "$_c" = "mib3wheel" ] || return 1
  fi
  printf '%s' "$_p"
  return 0
}

labels(){
  say "SMACK: both directions + socket label"
  _smack=""
  for _f in /smack/load2 /sys/fs/smackfs/load2; do
    [ -w "$_f" ] && { _smack="$_f"; break; }
  done
  if [ -n "$_smack" ]; then
    echo "common::lib carplay::app rwx" > "$_smack" 2>/dev/null && say "  rule common::lib -> carplay::app ok" || say "  [!] rule 1 failed"
    echo "carplay::app common::lib rwx" > "$_smack" 2>/dev/null && say "  rule carplay::app -> common::lib ok" || say "  [!] rule 2 failed"
  else
    say "  [!] no writable smack load2 node"
  fi
  if [ -S "$SOCK" ]; then
    chsmack -a carplay::app "$SOCK" 2>/dev/null && say "  socket labelled carplay::app" || say "  [!] chsmack failed (socket exists)"
  else
    say "  socket $SOCK does not exist yet -- it appears when the shim sees the cluster stream"
  fi
}

probe(){
  [ -x "$WHEEL" ] || { say "missing $WHEEL -- run push_kit.sh"; exit 1; }
  ensure_port || exit 1
  say "=== probe (read-only) ==="
  "$WHEEL" --probe --probe-all --port "$PORT" 2>&1
}

start(){
  [ -x "$WHEEL" ] || { say "missing $WHEEL -- run push_kit.sh"; exit 1; }
  ensure_port || exit 1
  if _p=$(wheel_alive); then
    say "already running (pid $_p)"; return 0
  fi
  say "starting watcher -> $LOG"
  : > "$LOG"
  if [ "${MIB3_WHEEL_DUMP:-0}" = "1" ]; then
    nohup "$WHEEL" --port "$PORT" --socket "$SOCK" --dump >> "$LOG" 2>&1 &
  else
    nohup "$WHEEL" --port "$PORT" --socket "$SOCK" >> "$LOG" 2>&1 &
  fi
  _wp=$!
  printf '%s\n' "$_wp" > "$PIDFILE"
  _i=0
  while [ "$_i" -lt 10 ]; do
    kill -0 "$_wp" 2>/dev/null || break
    usleep 50000 2>/dev/null || sleep 0.05 2>/dev/null || break
    _i=$((_i + 1))
  done
  if kill -0 "$_wp" 2>/dev/null; then
    say "running (pid $_wp)"
    return 0
  else
    say "[!] it died immediately; log:"; sed -n 1,20p "$LOG" 2>/dev/null | sed 's/^/    /'
    rm -f "$PIDFILE"
    return 1
  fi
}

stop(){
  if _p=$(wheel_alive); then
    kill "$_p" 2>/dev/null && say "stopped pid $_p" || true
  else
    say "not running"
  fi
  rm -f "$PIDFILE"
}

status(){
  if _p=$(wheel_alive); then
    say "watcher: running pid $_p"
  else
    say "watcher: not running"
  fi
  say "inbox socket: $(if [ -S "$SOCK" ]; then echo "present $SOCK"; else echo "absent"; fi)"
  say "shim zoom lines: $(grep -c 'zoom' "$SHIMLOG" 2>/dev/null || echo 0)"
  say "last events:"; tail -6 "$LOG" 2>/dev/null | sed 's/^/    /'
}

check(){
  say "=== did the phone get the zoom command? ==="
  N=$(grep -c 'zoom' "$SHIMLOG" 2>/dev/null || echo 0)
  say "zoom lines in $SHIMLOG: $N"
  grep 'zoom' "$SHIMLOG" 2>/dev/null | tail -12 | sed 's/^/    /'
}

CMD="${1:-status}"
case "$CMD" in
  labels|probe|start|stop|status|check) "$CMD" ;;
  *) cat <<EOF
usage: sh wheel_zoom.sh {labels|probe|start|stop|status|check}
EOF
  exit 2 ;;
esac
