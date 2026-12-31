#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# start_mod.sh -- bring up the MIB3 CarPlay Cluster mod + Carplay Settings UI
#                 from /data/mib3carplay/ (100% stick-free, zero SSH).
#
# Runs once per boot as /run/systemd/system/mib3carplay.service:
#   1. Stages /data/mib3carplay/kit -> /tmp/kit and verifies all 5 MD5 pins.
#   2. Seeds /dev/shm/carplay_{mode,eta} from /data/mib3carplay/state/.
#   3. Waits (bounded 60 s) for live `carplay`, injects mib3shim.so ONCE per
#      pid, sets MIB3_SHIM_GATE=1 + all knobs matching the user's saved mode/ETA.
#   4. Starts pathbctl (Path B cluster supervisor + sender).
#   5. Launches hmi_menu_up.sh detached (attaches Carplay Settings menu +
#      starts the persistent carplay_mode_watch.sh watcher).
# ============================================================================
set -u
export PATH=/usr/sbin:/sbin:/usr/bin:/bin

SHIM_PIN=055fe6ce292ab6eeb7b5d88602473845
SENDER_PIN=6a8e31412055509ca544847240d9bbac
WHEEL_PIN=9dab52a49e8a757b7dda7720c3ad9ea9
CPS_JAR=cps-agent-202612291945.jar
CPS_JAR_PIN=f1f905813a098a65ac4da54472fcfb40
ATTACH_JAR=attach-client.jar
ATTACH_PIN=5a02778c3059d1897cc5d68ecdf1a9ac

D=/data/mib3carplay
SRC="$D/kit"
STATE="$D/state"
KIT=/tmp/kit
RUN=/dev/shm/mib3carplay
LOG="$RUN/boot.log"

mkdir -p "$RUN" "$KIT/pathb" "$KIT/hmilive" /dev/shm/hmilive 2>/dev/null || exit 1

now() { date -u +%Y-%m-%dT%H:%M:%SZ 2>/dev/null || echo '?'; }
say() { echo "[$(now)] $*" >>"$LOG" 2>/dev/null; }
die() { say "STOP: $*"; cp -f "$LOG" "$D/last_boot.log" 2>/dev/null || true; exit 1; }
md5of() { md5sum "$1" 2>/dev/null | awk '{print $1}'; }

chk() { # chk <path> <pin> <name>
  [ -f "$1" ] || die "missing $1"
  _g=$(md5of "$1")
  [ "$_g" = "$2" ] || die "$3 md5 $_g != $2 -- refusing unidentified build"
  say "pin: $3 ok ($_g)"
}

say "=== mib3carplay start_mod (uid=$(id -u)) ==="
[ -d "$SRC" ] || die "missing $SRC"

# 1. Stage runtime kit into RAM (/tmp/kit)
cp -f "$SRC"/* "$KIT/" 2>/dev/null || true
cp -f "$SRC"/hmilive/* "$KIT/hmilive/" 2>/dev/null || true
[ -f "$KIT/msport.py" ] && cp -f "$KIT/msport.py" "$KIT/pathb/msport.py"
chmod 755 "$KIT"/*.sh "$KIT/pathbctl" "$KIT/mib3shim.so" "$KIT/mib3clusterstream" \
          "$KIT/mib3wheel" "$KIT/hmilive"/*.sh 2>/dev/null || true
chmod 644 "$KIT"/*.py "$KIT/pathb"/*.py "$KIT/hmilive"/*.jar 2>/dev/null || true

# 2. Verify all 5 pinned binaries/JARs
chk "$KIT/mib3shim.so"          "$SHIM_PIN"    shim
chk "$KIT/mib3clusterstream"    "$SENDER_PIN"  sender
chk "$KIT/mib3wheel"            "$WHEEL_PIN"   wheel
chk "$KIT/hmilive/$CPS_JAR"     "$CPS_JAR_PIN" menu-agent
chk "$KIT/hmilive/$ATTACH_JAR"  "$ATTACH_PIN"  menu-attach

# 3. Restore persisted user settings (Cluster map + Guidance cards + Show ETA) into /dev/shm
mkdir -p "$STATE" 2>/dev/null || true
ENABLED=$(cat "$STATE/enabled" 2>/dev/null | tr -d ' \r\n')
MODE=$(cat "$STATE/mode" 2>/dev/null | tr -d ' \r\n')
ETA=$(cat "$STATE/eta"  2>/dev/null | tr -d ' \r\n')
case "$ENABLED" in on|off)         ;; *) ENABLED=on ;; esac
case "$MODE" in minimal) MODE=center ;; full) MODE=left ;; esac
case "$MODE"    in off|center|left|right) ;; *) MODE=off ;; esac
case "$ETA"     in on|off)         ;; *) ETA=off  ;; esac
printf '%s\n' "$ENABLED" > /dev/shm/carplay_enabled
printf '%s\n' "$MODE"    > /dev/shm/carplay_mode
printf '%s\n' "$ETA"     > /dev/shm/carplay_eta
chmod 666 /dev/shm/carplay_enabled /dev/shm/carplay_mode /dev/shm/carplay_eta 2>/dev/null || true
if [ "$ENABLED" = "off" ]; then
  : > /dev/shm/pathb_daemon.pause 2>/dev/null || true
  SHIM_ADD=0; SHIM_NT=off
else
  rm -f /dev/shm/pathb_daemon.pause 2>/dev/null || true
  SHIM_ADD=1; SHIM_NT=filter
fi
say "state: restored enabled=$ENABLED mode=$MODE eta=$ETA from $STATE"

# 3b. Query displaymanagement RSI for real cluster dimensions (1280x480 fallback)
#     and write /dev/shm/mib3shim.cfg BEFORE dlopen (ZERO target_env ptrace!)
CLUSTER_W=1280; CLUSTER_H=480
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
  _w=$(printf '%s' "$_wh" | awk '{print $1}')
  _h=$(printf '%s' "$_wh" | awk '{print $2}')
  case "$_w:$_h" in
    *[!0-9:]*) ;;
    *:*)
      if [ -n "$_w" ] && [ -n "$_h" ] && [ "$_w" -ge 320 ] && [ "$_w" -le 4096 ] \
         && [ "$_h" -ge 200 ] && [ "$_h" -le 2160 ]; then
        CLUSTER_W="$_w"; CLUSTER_H="$_h"
        break
      fi ;;
  esac
done

[ "$ETA" = "on" ] && ETA_Q="yes" || ETA_Q="no"
case "$MODE" in
  center) VA_INIT=1; URL="maps:/car/instrumentcluster?showETA=${ETA_Q}&maneuverLayout=topAligned&showSpeedLimit=no" ;;
  left)   VA_INIT=3; URL="maps:/car/instrumentcluster?showETA=${ETA_Q}&maneuverLayout=leftAligned&showSpeedLimit=no" ;;
  right)  VA_INIT=5; URL="maps:/car/instrumentcluster?showETA=${ETA_Q}&maneuverLayout=rightAligned&showSpeedLimit=no" ;;
  *)      VA_INIT=2; URL="maps:/car/instrumentcluster/map?showETA=${ETA_Q}&maneuverLayout=topAligned&showSpeedLimit=no" ;;
esac
_cfg_tmp="/dev/shm/.mib3shim.cfg.$$"
cat > "$_cfg_tmp" <<EOF
MIB3_SHIM_GATE=1
MIB3_SHIM_ADD=$SHIM_ADD
MIB3_SHIM_SINK=helper
MIB3_SHIM_FPS=60
MIB3_SHIM_W=$CLUSTER_W
MIB3_SHIM_H=$CLUSTER_H
MIB3_SHIM_NAVTEXT=$SHIM_NT
MIB3_SHIM_PPID=on
MIB3_SHIM_VIEWAREAS=1
MIB3_SHIM_VA_COUNT=6
MIB3_SHIM_VA_VISIBLE=0
MIB3_SHIM_VA_NOOUTSIDE=1
MIB3_SHIM_VA_INITIAL=$VA_INIT
MIB3_SHIM_URL=$URL
MIB3_SHIM_CMDACK=1
EOF
if [ "$CLUSTER_W" = "1280" ] && [ "$CLUSTER_H" = "480" ]; then
  cat >> "$_cfg_tmp" <<'EOF'
MIB3_SHIM_VA0=0,0,1280,480,0,0,1280,480
MIB3_SHIM_VA1=0,0,1280,480,462,60,350,365
MIB3_SHIM_VA2=0,0,1280,480,0,10,1280,400
MIB3_SHIM_VA3=0,0,1280,480,45,60,1210,365
MIB3_SHIM_VA4=0,0,1280,480,0,0,1280,440
MIB3_SHIM_VA5=0,0,1280,480,45,60,1190,365
EOF
fi
chmod 644 "$_cfg_tmp" 2>/dev/null || true
chsmack -a common::lib "$_cfg_tmp" >/dev/null 2>&1 || true
mv -f "$_cfg_tmp" /dev/shm/mib3shim.cfg
say "cfg: wrote /dev/shm/mib3shim.cfg (zero ptrace; ${CLUSTER_W}x${CLUSTER_H} gate=1 enabled=$ENABLED add=$SHIM_ADD mode=$MODE eta=$ETA vi=$VA_INIT)"

# 4. Wait (bounded 60 s) for carplay process, inject ONCE per pid
CP=""
i=0
while [ "$i" -lt 30 ]; do
  CP=$(pidof carplay 2>/dev/null | awk '{print $1}')
  [ -n "$CP" ] && break
  sleep 2
  i=$((i + 1))
done

if [ -z "$CP" ]; then
  say "WARN: carplay not running after 60 s -- skipping injection (daemon + menu will still start)"
else
  say "inject: carplay pid $CP"
  if grep -q mib3shim "/proc/$CP/maps" 2>/dev/null; then
    say "inject: shim already mapped in pid $CP -- skipping duplicate dlopen"
  else
    if sh "$KIT/run_inject.sh" </dev/null >>"$LOG" 2>&1; then
      say "inject: seams installed"
    else
      say "WARN: run_inject.sh failed -- see $LOG"
    fi
  fi
fi

# 5. Start Path B cluster supervisor
if sh "$KIT/pathbctl" start </dev/null >>"$LOG" 2>&1; then
  say "supervisor: started"
else
  say "WARN: pathbctl start returned non-zero -- see $LOG"
fi

# 6. Start Carplay Settings HMI menu + persistent mode watcher (detached)
/bin/busybox start-stop-daemon --start --background --make-pidfile \
  --pidfile /dev/shm/hmilive/menu_up.pid --exec /bin/sh -- \
  "$KIT/hmilive/hmi_menu_up.sh" "$KIT/hmilive" </dev/null
say "menu: hmi_menu_up.sh launched"

# Save bounded last-boot summary to /data (overwrite, never grows)
cp -f "$LOG" "$D/last_boot.log" 2>/dev/null || true
sync 2>/dev/null || true
say "=== mib3carplay start_mod DONE ==="
exit 0
