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
#   left   = root + leftAligned (side-column card at VA3 45,60,1210,370), vi 3
#   right  = root + rightAligned (side-column card at VA5 45,60,1190,370), vi 5
#
# Log: /dev/shm/hmilive/carplay_mode_apply.log
# ============================================================================
export PATH=/usr/sbin:/sbin:/usr/bin:/bin

log=/dev/shm/hmilive/carplay_mode_apply.log
enabled_file=/dev/shm/carplay_enabled
mode_file=/dev/shm/carplay_mode
eta_file=/dev/shm/carplay_eta
pause_file=/dev/shm/pathb_daemon.pause
cmd_file=/dev/shm/pathb_daemon.cmd
state_dir="${MIB3_STATE_DIR:-/data/mib3carplay/state}"
sock="${MIB3_SHIM_ZOOM_SOCK:-/dev/shm/mib3zoom.sock}"
target_env="${MIB3_TARGET_ENV:-/tmp/kit/target_env.py}"
PY=/usr/bin/python
[ -x "$PY" ] || PY=python

mkdir -p /dev/shm/hmilive 2>/dev/null || true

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

write_shim_cfg() {   # $1 url  $2 vi  $3 enabled(on|off) -- atomic plain-text config, ZERO ptrace!
  if [ "$3" = "off" ]; then
    _add=0; _nt=off
  else
    _add=1; _nt=filter
  fi
  # Preserve detected cluster W/H from existing cfg if present, else default 1280x480
  _cw=$(sed -n 's/^MIB3_SHIM_W=//p' /dev/shm/mib3shim.cfg 2>/dev/null | head -n1)
  _ch=$(sed -n 's/^MIB3_SHIM_H=//p' /dev/shm/mib3shim.cfg 2>/dev/null | head -n1)
  case "${_cw:-}" in ''|*[!0-9]*) _cw=1280 ;; esac
  case "${_ch:-}" in ''|*[!0-9]*) _ch=480 ;; esac
  _tmp="/dev/shm/.mib3shim.cfg.$$"
  cat > "$_tmp" <<EOF
MIB3_SHIM_GATE=1
MIB3_SHIM_ADD=$_add
MIB3_SHIM_SINK=helper
MIB3_SHIM_FPS=60
MIB3_SHIM_W=$_cw
MIB3_SHIM_H=$_ch
MIB3_SHIM_PPID=on
MIB3_SHIM_VIEWAREAS=1
MIB3_SHIM_VA_COUNT=6
MIB3_SHIM_VA_VISIBLE=0
MIB3_SHIM_VA_NOOUTSIDE=1
MIB3_SHIM_VA_INITIAL=$2
MIB3_SHIM_URL=$1
MIB3_SHIM_CMDACK=1
MIB3_SHIM_NAVTEXT=$_nt
EOF
  if [ "$_cw" = "1280" ] && [ "$_ch" = "480" ]; then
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
  mv -f "$_tmp" /dev/shm/mib3shim.cfg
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
    en=$(cat "$enabled_file" 2>/dev/null | tr -d ' \r\n')
    [ "$en" = "off" ] || en=on
    m=$(cat "$mode_file" 2>/dev/null | tr -d ' \r\n')
    eta=$(cat "$eta_file" 2>/dev/null | tr -d ' \r\n')
    [ "$eta" = "on" ] || eta=off
    case "$m" in
      minimal) m=center ;;
      full)    m=left ;;
    esac
    case "$m" in
      off|center|left|right) ;;
      *) m=off ;;
    esac

    # Persist valid user changes immediately even if carplay isn't running yet
    if [ "$en:$m:$eta" != "$last_saved" ]; then
      persist_choice "$en" "$m" "$eta"
      last_saved="$en:$m:$eta"
    fi

    # Drive Path B daemon pause/release/resume whenever enabled toggles
    if [ "$en" != "$last_en" ]; then
      if [ "$en" = "off" ]; then
        : > "$pause_file" 2>/dev/null || true
        printf 'release\n' > "$cmd_file" 2>/dev/null || true
        echo "$(date) cluster_map=off -> paused daemon & requested release" >> "$log"
      else
        rm -f "$pause_file" 2>/dev/null || true
        [ -n "$last_en" ] && printf 'resume\n' > "$cmd_file" 2>/dev/null || true
        echo "$(date) cluster_map=on -> unpaused daemon & requested resume" >> "$log"
      fi
      last_en="$en"
    fi

    pid=$(pidof carplay 2>/dev/null | awk '{print $1}')
    key="$pid:$en:$m:$eta"
    if [ "$key" != "$last" ]; then
      base_root='maps:/car/instrumentcluster?showETA=no&maneuverLayout=topAligned&showSpeedLimit=no'
      case "$m" in
        off)    url="${MIB3_WATCH_URL_OFF:-maps:/car/instrumentcluster/map?showETA=no&maneuverLayout=topAligned&showSpeedLimit=no}"; vi="${MIB3_WATCH_VI_OFF:-1}" ;;
        center) url="${MIB3_WATCH_URL_CENTER:-maps:/car/instrumentcluster?showETA=no&maneuverLayout=topAligned&showSpeedLimit=no}"; vi="${MIB3_WATCH_VI_CENTER:-1}" ;;
        left)
          url="${MIB3_WATCH_URL_LEFT:-maps:/car/instrumentcluster?showETA=no&maneuverLayout=leftAligned&showSpeedLimit=no}"
          vi="${MIB3_WATCH_VI_LEFT:-3}"
          ;;
        right)
          url="${MIB3_WATCH_URL_RIGHT:-maps:/car/instrumentcluster?showETA=no&maneuverLayout=rightAligned&showSpeedLimit=no}"
          vi="${MIB3_WATCH_VI_RIGHT:-5}"
          ;;
      esac
      if [ "$eta" = "on" ]; then
        url=$(printf '%s' "$url" | sed 's/showETA=no/showETA=yes/')
      fi
      # Keep log bounded
      if [ -f "$log" ] && [ "$(wc -c <"$log" 2>/dev/null || echo 0)" -ge 65536 ]; then
        mv -f "$log" "$log.1" 2>/dev/null || true
      fi
      echo "$(date) apply enabled=$en mode=$m eta=$eta pid=${pid:-none} vi=$vi url=$url" >> "$log"
      write_shim_cfg "$url" "$vi" "$en"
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
