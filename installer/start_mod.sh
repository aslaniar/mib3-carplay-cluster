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

SHIM_PIN=f9eece53c02ded778490d17e227ac137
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

MIB3_HOST_PY="$KIT/mib3_host.py"
for _lib in "$KIT/mib3_env.sh" "$SRC/mib3_env.sh" /tmp/kit/mib3_env.sh; do
  [ -f "$_lib" ] && { . "$_lib"; break; }
done
command -v mib3_write_shim_cfg >/dev/null 2>&1 || die "shared helper mib3_env.sh not found"
MIB3_ENV_LOG=$LOG

# 2. Verify all 5 pinned binaries/JARs
chk "$KIT/mib3shim.so"          "$SHIM_PIN"    shim
chk "$KIT/mib3clusterstream"    "$SENDER_PIN"  sender
chk "$KIT/mib3wheel"            "$WHEEL_PIN"   wheel
chk "$KIT/hmilive/$CPS_JAR"     "$CPS_JAR_PIN" menu-agent
chk "$KIT/hmilive/$ATTACH_JAR"  "$ATTACH_PIN"  menu-attach

# 3. Restore persisted user settings (Cluster map + Guidance cards + Show ETA) into /dev/shm
mkdir -p "$STATE" 2>/dev/null || true
ENABLED=$(mib3_norm_enabled "$(cat "$STATE/enabled" 2>/dev/null | tr -d ' \r\n')")
MODE=$(mib3_norm_mode "$(cat "$STATE/mode" 2>/dev/null | tr -d ' \r\n')")
ETA=$(mib3_norm_eta "$(cat "$STATE/eta"  2>/dev/null | tr -d ' \r\n')")
printf '%s\n' "$ENABLED" > /dev/shm/carplay_enabled
printf '%s\n' "$MODE"    > /dev/shm/carplay_mode
printf '%s\n' "$ETA"     > /dev/shm/carplay_eta
chmod 666 /dev/shm/carplay_enabled /dev/shm/carplay_mode /dev/shm/carplay_eta 2>/dev/null || true
if [ "$ENABLED" = "off" ]; then
  : > /dev/shm/pathb_daemon.pause 2>/dev/null || true
else
  rm -f /dev/shm/pathb_daemon.pause 2>/dev/null || true
fi
say "state: restored enabled=$ENABLED mode=$MODE eta=$ETA from $STATE"

# 3b. Discover cluster dimensions from displaymanagement RSI (1280x480 fallback)
#     and write /dev/shm/mib3shim.cfg BEFORE dlopen (ZERO target_env ptrace!)
mib3_detect_cluster_dims
mib3_write_shim_cfg "$ENABLED" "$MODE" "$ETA" "$MIB3_CLUSTER_W" "$MIB3_CLUSTER_H"
say "cfg: wrote /dev/shm/mib3shim.cfg (zero ptrace; ${MIB3_CLUSTER_W}x${MIB3_CLUSTER_H} gate=1 enabled=$ENABLED add=$MIB3_CFG_ADD mode=$MODE eta=$ETA vi=$MIB3_CFG_VI)"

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
