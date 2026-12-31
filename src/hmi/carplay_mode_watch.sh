#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# carplay_mode_watch.sh -- apply /dev/shm/carplay_{enabled,mode,eta} LIVE to
# the running shim + Path B daemon, and persist user choices to
# /data/mib3carplay/state when that directory exists.
#
# Cluster map toggle:
#   on      = normal operation (MIB3_SHIM_ADD=1, NAVTEXT=filter, daemon active)
#   off     = pause & release cluster immediately back to native map; next
#             CarPlay session does not advertise cluster (MIB3_SHIM_ADD=0,
#             NAVTEXT=off)
#
# Mode mapping (4-way: off / left / center / right; legacy minimal->center, full->left):
#   off    = /map  (map-only: no guidance card; full-info ETA), vi 1
#   center = root + topAligned (centred guidance card at VA1), vi 1
#   left   = root + leftAligned (side-column card at VA3 45,60,1210,365), vi 3
#   right  = root + rightAligned (side-column card at VA5 45,60,1190,365), vi 5
#
# Log: /dev/shm/hmilive/carplay_mode_apply.log
# ============================================================================
export PATH=/usr/sbin:/sbin:/usr/bin:/bin

RAM="${PATHB_RAM:-/dev/shm}"
log="${MIB3_MODE_LOG:-$RAM/hmilive/carplay_mode_apply.log}"
enabled_file="$RAM/carplay_enabled"
mode_file="$RAM/carplay_mode"
eta_file="$RAM/carplay_eta"
pause_file="$RAM/pathb_daemon.pause"
cmd_file="$RAM/pathb_daemon.cmd"
state_dir="${MIB3_STATE_DIR:-/data/mib3carplay/state}"
sock="${MIB3_SHIM_ZOOM_SOCK:-$RAM/mib3zoom.sock}"
target_env="${MIB3_TARGET_ENV:-/tmp/kit/target_env.py}"
PY=/usr/bin/python
[ -x "$PY" ] || PY=python

mkdir -p "$RAM/hmilive" "$(dirname "$log")" 2>/dev/null || true

for _lib in "${MIB3_ENV_SH:-}" "$(dirname "$0")/mib3_env.sh" "$RAM/hmilive/mib3_env.sh" /tmp/kit/hmilive/mib3_env.sh /tmp/kit/mib3_env.sh; do
  [ -n "$_lib" ] && [ -f "$_lib" ] && { . "$_lib"; break; }
done
if ! command -v mib3_write_shim_cfg >/dev/null 2>&1; then
  echo "$(date) FATAL: mib3_env.sh could not be loaded" >>"$log" 2>/dev/null || true
  exit 1
fi
MIB3_ENV_LOG=$log

# Seed RAM files from persisted state (if present and RAM not yet populated)
if [ -d "$state_dir" ]; then
  if [ ! -s "$enabled_file" ] && [ -s "$state_dir/enabled" ]; then
    cp -f "$state_dir/enabled" "$enabled_file" 2>/dev/null || true
    chmod 666 "$enabled_file" 2>/dev/null || true
  fi
  if [ ! -s "$mode_file" ] && [ -s "$state_dir/mode" ]; then
    cp -f "$state_dir/mode" "$mode_file" 2>/dev/null || true
    chmod 666 "$mode_file" 2>/dev/null || true
  fi
  if [ ! -s "$eta_file" ] && [ -s "$state_dir/eta" ]; then
    cp -f "$state_dir/eta" "$eta_file" 2>/dev/null || true
    chmod 666 "$eta_file" 2>/dev/null || true
  fi
fi

persist_choice() {   # $1 enabled  $2 mode  $3 eta
  [ -d "$state_dir" ] || return 0
  cur_en=$(cat "$state_dir/enabled" 2>/dev/null | tr -d ' \r\n')
  cur_m=$(cat "$state_dir/mode" 2>/dev/null | tr -d ' \r\n')
  cur_e=$(cat "$state_dir/eta" 2>/dev/null | tr -d ' \r\n')
  changed=0
  if [ "$cur_en" != "$1" ]; then
    printf '%s\n' "$1" > "$state_dir/enabled.tmp" 2>/dev/null && mv -f "$state_dir/enabled.tmp" "$state_dir/enabled" 2>/dev/null && changed=1
  fi
  if [ "$cur_m" != "$2" ]; then
    printf '%s\n' "$2" > "$state_dir/mode.tmp" 2>/dev/null && mv -f "$state_dir/mode.tmp" "$state_dir/mode" 2>/dev/null && changed=1
  fi
  if [ "$cur_e" != "$3" ]; then
    printf '%s\n' "$3" > "$state_dir/eta.tmp" 2>/dev/null && mv -f "$state_dir/eta.tmp" "$state_dir/eta" 2>/dev/null && changed=1
  fi
  [ "$changed" = 1 ] && sync 2>/dev/null || true
}

smack_setup() {
  for f in /sys/fs/smackfs/load2 /smack/load2; do
    [ -w "$f" ] || continue
    echo "common::lib carplay::app rwx" > "$f" 2>/dev/null
    echo "carplay::app common::lib rwx" > "$f" 2>/dev/null
    echo "carplay::app carplay::app rwx" > "$f" 2>/dev/null
    break
  done
  if [ -S "$sock" ] && command -v chsmack >/dev/null 2>&1; then
    chsmack -a carplay::app "$sock" >/dev/null 2>&1 || true
  fi
}

send_line() {
  [ -S "$sock" ] || return 1
  "$PY" - "$sock" "$1" <<'PY' >>"$log" 2>&1
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.settimeout(2.0)
s.connect(sys.argv[1])
s.sendall(sys.argv[2] + "\n")
try:
    s.shutdown(socket.SHUT_WR)
except Exception:
    pass
s.close()
PY
}

send_daemon_cmd() {   # atomic command file write (never a truncated command)
  _cmd_tmp="${cmd_file}.tmp.$$"
  printf '%s\n' "$1" >"$_cmd_tmp" 2>/dev/null && mv -f "$_cmd_tmp" "$cmd_file" 2>/dev/null
}

nap() {
  if [ -x /bin/usleep ]; then /bin/usleep 200000 2>/dev/null && return 0; fi
  if command -v usleep >/dev/null 2>&1; then usleep 200000 2>/dev/null && return 0; fi
  if sleep 0.2 2>/dev/null; then return 0; fi
  sleep 1
}

last=""
last_vi=""
last_en=""
last_saved=""
while true; do
  if [ -f "$mode_file" ] || [ -f "$enabled_file" ]; then
    en=$(mib3_norm_enabled "$(cat "$enabled_file" 2>/dev/null | tr -d ' \r\n')")
    m=$(mib3_norm_mode "$(cat "$mode_file" 2>/dev/null | tr -d ' \r\n')")
    eta=$(mib3_norm_eta "$(cat "$eta_file" 2>/dev/null | tr -d ' \r\n')")

    # Persist valid user changes immediately even if carplay isn't running yet
    if [ "$en:$m:$eta" != "$last_saved" ]; then
      persist_choice "$en" "$m" "$eta"
      last_saved="$en:$m:$eta"
    fi

    # Drive Path B daemon pause/release/resume whenever enabled changes.  On
    # watcher startup (last_en empty) an "on" state also sends resume so a
    # restarted watcher self-heals a paused/released daemon.
    if [ "$en" != "$last_en" ]; then
      if [ "$en" = "off" ]; then
        : > "$pause_file" 2>/dev/null || true
        send_daemon_cmd release
        echo "$(date) cluster_map=off -> paused daemon & requested release" >> "$log"
      else
        rm -f "$pause_file" 2>/dev/null || true
        send_daemon_cmd resume
        echo "$(date) cluster_map=on -> unpaused daemon & requested resume" >> "$log"
      fi
      last_en="$en"
    fi

    pid=$(pidof carplay 2>/dev/null | awk '{print $1}')
    key="$pid:$en:$m:$eta"
    if [ "$key" != "$last" ]; then
      u_ov=""
      case "$m" in
        off)    u_ov="${MIB3_WATCH_URL_OFF:-}"; vi="${MIB3_WATCH_VI_OFF:-1}" ;;
        center) u_ov="${MIB3_WATCH_URL_CENTER:-}"; vi="${MIB3_WATCH_VI_CENTER:-}" ;;
        left)   u_ov="${MIB3_WATCH_URL_LEFT:-}"; vi="${MIB3_WATCH_VI_LEFT:-}" ;;
        right)  u_ov="${MIB3_WATCH_URL_RIGHT:-}"; vi="${MIB3_WATCH_VI_RIGHT:-}" ;;
      esac
      [ -n "$u_ov" ] || u_ov=$(mib3_mode_url "$m" "$eta")
      [ -n "$vi" ] || vi=$(mib3_mode_vi "$m")
      if [ "$eta" = "on" ]; then
        url=$(printf '%s' "$u_ov" | sed 's/showETA=no/showETA=yes/')
      else
        url=$u_ov
      fi
      # Keep log bounded
      if [ -f "$log" ] && [ "$(wc -c <"$log" 2>/dev/null || echo 0)" -ge 65536 ]; then
        mv -f "$log" "$log.1" 2>/dev/null || true
      fi
      echo "$(date) apply enabled=$en mode=$m eta=$eta pid=${pid:-none} vi=$vi url=$url" >> "$log"
      mib3_cfg_dims
      mib3_write_shim_cfg "$en" "$m" "$eta" "$MIB3_CFG_W" "$MIB3_CFG_H" "$url" "$vi"
      if [ "$en" = "on" ] && [ -n "$pid" ]; then
        smack_setup
        if [ -S "$sock" ]; then
          if [ "$vi" != "$last_vi" ]; then
            send_line "view $vi" && { echo "$(date) inbox: 'view $vi' sent" >> "$log"; last_vi="$vi"; } \
              || echo "$(date) inbox: 'view $vi' FAILED" >> "$log"
          fi
          send_line "u $url" && echo "$(date) inbox: 'u $url' sent" >> "$log" \
            || echo "$(date) inbox: 'u $url' FAILED" >> "$log"
        else
          echo "$(date) inbox: socket $sock absent -- cfg set for next session" >> "$log"
        fi
      fi
      last="$key"
    fi
  fi
  nap
done
