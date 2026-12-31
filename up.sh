#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# up.sh -- ONE command that brings the CarPlay cluster lane up.
#
#   REQUIRES ROOT.  Run it from a root shell on the head unit:
#
#       sh up.sh
#
# This script does not obtain root and this repository does not describe how.
# It expects an already-privileged shell; everything below assumes it.
#
# What it does, in order:
#   1. stages the kit from THIS directory into /tmp/kit, checking every file
#   2. verifies the pinned builds (md5) -- an unidentified binary is refused
#   3. injects the shim into the LIVE carplay (ptrace + GOT patch, no restart)
#   4. starts the supervisor, which takes the cluster when a CarPlay session
#      starts (the shim reports the session's own edges)
#
# Safe to run repeatedly.  It never restarts carplay, never reboots, and writes
# nothing outside /tmp and /dev/shm.  If a pin does not match it stops that step
# and says so -- it does not deploy a build it cannot identify.
#
# Undo:  sh /tmp/kit/pathbctl release      (hand the cluster back to the car)
#        sh /tmp/kit/pathbctl stop         (stop the supervisor)
# A reboot also clears everything: nothing here is persistent.
# ============================================================================
set -u

# ---- the pinned builds (field-verified on the car) -------------------------
# The shim is the build with the cluster nav-text gate (the address and
# arrival-time bands), the tuned safe area, and the PPID profile patch
# (mib3ppid.c -- the Maps cluster canvas at a sustained 30).
SHIM_PIN=fcffc6980e045e90886a69850e435f84
SENDER_PIN=6a8e31412055509ca544847240d9bbac
WHEEL_PIN=9dab52a49e8a757b7dda7720c3ad9ea9
CPS_JAR=cps-agent-202612291945.jar
CPS_JAR_PIN=f1f905813a098a65ac4da54472fcfb40
ATTACH_JAR=attach-client.jar
ATTACH_PIN=5a02778c3059d1897cc5d68ecdf1a9ac

KIT=/tmp/kit
LOG="$KIT/up.log"
HERE=$(cd "$(dirname "$0")" 2>/dev/null && pwd) || HERE=""

now() { date -u +%Y-%m-%dT%H:%M:%SZ 2>/dev/null || echo '?'; }
say() { echo "$1" >&2; echo "[$(now)] $1" >>"$LOG" 2>/dev/null; return 0; }
step() { say "$*"; }
warn() { say "WARN: $*"; }
die()  { say "STOP: $*"; exit 1; }

MIB3_ENV_LOG=$LOG
MIB3_HOST_PY="$HERE/src/control/mib3_host.py"
for _lib in "$HERE/src/control/mib3_env.sh" "$HERE/mib3_env.sh" /tmp/kit/mib3_env.sh; do
  [ -f "$_lib" ] && { . "$_lib"; break; }
done
command -v mib3_write_shim_cfg >/dev/null 2>&1 || die "shared helper mib3_env.sh not found"

# ============================ 1. stage the kit =============================
[ "$(id -u)" = 0 ] || { echo "up.sh: must be run as root" >&2; exit 1; }
step "up.sh: root (uid=0), staging from ${HERE:-?}"

[ -n "$HERE" ] || die "cannot resolve my own directory"
mkdir -p "$KIT" || die "cannot create $KIT"

# src path in this tree -> flat name in /tmp/kit (the daemon expects flat)
STAGE="
bin/mib3shim.so:mib3shim.so
bin/mib3clusterstream:mib3clusterstream
bin/mib3wheel:mib3wheel
src/control/pathb_daemon.sh:pathb_daemon.sh
src/control/pathbctl:pathbctl
src/control/pathb_events.py:pathb_events.py
src/control/deliver_ctl.sh:deliver_ctl.sh
src/control/wheel_zoom.sh:wheel_zoom.sh
src/control/pathb/msport.py:msport.py
src/control/mib3_env.sh:mib3_env.sh
src/control/mib3_host.py:mib3_host.py
src/inject/run_inject.sh:run_inject.sh
src/inject/inject.py:inject.py
src/inject/inject_shim.py:inject_shim.py
src/inject/target_env.py:target_env.py
"

MISSING=""
for pair in $STAGE; do
  _src=${pair%%:*}; _dst=${pair##*:}
  if [ -f "$HERE/$_src" ]; then
    cp -f "$HERE/$_src" "$KIT/$_dst" || MISSING="$MISSING $_src"
  else
    MISSING="$MISSING $_src"
  fi
done
# the daemon looks for msport.py beside itself; keep a pathb/ copy too
[ -d "$KIT/pathb" ] || mkdir -p "$KIT/pathb" 2>/dev/null
[ -f "$KIT/msport.py" ] && cp -f "$KIT/msport.py" "$KIT/pathb/msport.py" 2>/dev/null

chmod 755 "$KIT"/*.sh "$KIT"/mib3shim.so "$KIT"/mib3clusterstream "$KIT"/mib3wheel 2>/dev/null
chmod 644 "$KIT"/*.py 2>/dev/null

[ -z "$MISSING" ] || die "not found in $HERE:$MISSING"
step "kit: staged into $KIT (nothing missing)"

# ============================ 2. verify the pins ===========================
md5of() { if command -v md5sum >/dev/null 2>&1; then md5sum "$1" | awk '{print $1}'; else md5 -q "$1"; fi; }
chk() { # chk <file-in-kit> <pin> <name>
  [ -f "$KIT/$1" ] || die "missing $1"
  _g=$(md5of "$KIT/$1" 2>/dev/null)
  [ "$_g" = "$2" ] || die "$3 md5 $_g != $2 -- refusing to deploy an unidentified build"
  step "pin: $3 ok ($_g)"
}
chk mib3shim.so       "$SHIM_PIN"   shim
chk mib3clusterstream "$SENDER_PIN" sender
chk mib3wheel         "$WHEEL_PIN"  wheel

# ============== 3. write config BEFORE dlopen (zero ptrace setenv!) =========
knobs() {
  mib3_detect_cluster_dims
  mib3_read_state
  mib3_write_shim_cfg "$MIB3_STATE_ENABLED" "$MIB3_STATE_MODE" "$MIB3_STATE_ETA" \
    "$MIB3_CLUSTER_W" "$MIB3_CLUSTER_H"
  step "knobs: wrote /dev/shm/mib3shim.cfg (zero ptrace; ${MIB3_CLUSTER_W}x${MIB3_CLUSTER_H} gate=1 enabled=$MIB3_STATE_ENABLED add=$MIB3_CFG_ADD mode=$MIB3_STATE_MODE eta=$MIB3_STATE_ETA MIB3_SHIM_VA_INITIAL=$MIB3_CFG_VI)"
}
knobs

# ================= 3b. inject the shim into the LIVE carplay ================
CP=$(pidof carplay 2>/dev/null)
if [ -z "$CP" ]; then
  warn "carplay is not running -- skipping injection (start CarPlay, then re-run)"
else
  step "inject: carplay pid $CP"
  grep -q mib3shim "/proc/$CP/maps" 2>/dev/null && \
    step "inject: shim already mapped -- re-running the seam install anyway"
  if sh "$KIT/run_inject.sh" </dev/null >>"$LOG" 2>&1; then
    step "inject: seams installed"
  else
    warn "inject: run_inject.sh failed -- see $LOG"
  fi
fi

# ============================ 4. start the supervisor =======================
step "supervisor: starting (it takes the cluster when the phone streams)"
sh "$KIT/pathbctl" start </dev/null >>"$LOG" 2>&1 || warn "supervisor did not start -- see $LOG"

# ======================== 4b. Carplay Settings HMI menu =====================
MENU_KIT="$KIT/hmilive"
mkdir -p "$MENU_KIT" /dev/shm/hmilive 2>/dev/null
if [ -f "$HERE/bin/$CPS_JAR" ] && [ -f "$HERE/bin/$ATTACH_JAR" ] \
   && [ -f "$HERE/src/hmi/hmi_menu_up.sh" ] && [ -f "$HERE/src/hmi/carplay_mode_watch.sh" ]; then
  cp -f "$HERE/bin/$CPS_JAR" "$MENU_KIT/$CPS_JAR"
  cp -f "$HERE/bin/$ATTACH_JAR" "$MENU_KIT/$ATTACH_JAR"
  cp -f "$HERE/src/hmi/hmi_menu_up.sh" "$MENU_KIT/hmi_menu_up.sh"
  cp -f "$HERE/src/hmi/carplay_mode_watch.sh" "$MENU_KIT/carplay_mode_watch.sh"
  cp -f "$HERE/src/control/mib3_env.sh" "$MENU_KIT/mib3_env.sh"
  cp -f "$HERE/src/control/mib3_host.py" "$MENU_KIT/mib3_host.py"
  chmod 755 "$MENU_KIT"/*.sh 2>/dev/null
  chk "hmilive/$CPS_JAR"    "$CPS_JAR_PIN" "menu agent"
  chk "hmilive/$ATTACH_JAR" "$ATTACH_PIN"  "menu attach-client"
  /bin/busybox start-stop-daemon --start --background --make-pidfile \
    --pidfile /dev/shm/hmilive/menu_up.pid --exec /bin/sh -- \
    "$MENU_KIT/hmi_menu_up.sh" "$MENU_KIT" </dev/null
  step "menu: Carplay Settings helper launched"
fi

step "status:"
sh "$KIT/pathbctl" status </dev/null 2>&1 | while IFS= read -r l; do say "    $l"; done

step "done. Next: connect the phone and start a route."
step "watch:  tail -f /tmp/mib3shim.log   /   sh /tmp/kit/pathbctl status"
step "hand back any time:  sh /tmp/kit/pathbctl release"
exit 0
