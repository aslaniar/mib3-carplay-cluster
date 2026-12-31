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
SHIM_PIN=792a0d278eb82a58c50689acf9d95658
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
    _w=$(printf '%s' "$_wh" | awk '{print $1}')
    _h=$(printf '%s' "$_wh" | awk '{print $2}')
    case "$_w:$_h" in
      *[!0-9:]*) ;;
      *:*)
        if [ -n "$_w" ] && [ -n "$_h" ] && [ "$_w" -ge 320 ] && [ "$_w" -le 4096 ] \
           && [ "$_h" -ge 200 ] && [ "$_h" -le 2160 ]; then
          _cw="$_w"; _ch="$_h"
          break
        fi ;;
    esac
  done
  _en=""; _mode=""; _eta=""
  for _d in /dev/shm /data/mib3carplay/state; do
    [ -z "$_en" ]   && [ -s "$_d/carplay_enabled" ] && _en=$(cat "$_d/carplay_enabled" 2>/dev/null | tr -d ' \r\n')
    [ -z "$_en" ]   && [ -s "$_d/enabled" ]         && _en=$(cat "$_d/enabled" 2>/dev/null | tr -d ' \r\n')
    [ -z "$_mode" ] && [ -s "$_d/carplay_mode" ]    && _mode=$(cat "$_d/carplay_mode" 2>/dev/null | tr -d ' \r\n')
    [ -z "$_mode" ] && [ -s "$_d/mode" ]            && _mode=$(cat "$_d/mode" 2>/dev/null | tr -d ' \r\n')
    [ -z "$_eta" ]  && [ -s "$_d/carplay_eta" ]     && _eta=$(cat "$_d/carplay_eta" 2>/dev/null | tr -d ' \r\n')
    [ -z "$_eta" ]  && [ -s "$_d/eta" ]             && _eta=$(cat "$_d/eta" 2>/dev/null | tr -d ' \r\n')
  done
  [ "$_en" = "off" ] && { _add=0; _nt=off; } || { _add=1; _nt=filter; _en=on; }
  [ "$_eta" = "on" ] && _eta_q="yes" || _eta_q="no"
  case "$_mode" in
    minimal) _mode=center ;;
    full)    _mode=left ;;
  esac
  case "$_mode" in
    center) _va_init_kv="MIB3_SHIM_VA_INITIAL=1"; _url="maps:/car/instrumentcluster?showETA=${_eta_q}&maneuverLayout=topAligned&showSpeedLimit=no" ;;
    left)   _va_init_kv="MIB3_SHIM_VA_INITIAL=3"; _url="maps:/car/instrumentcluster?showETA=${_eta_q}&maneuverLayout=leftAligned&showSpeedLimit=no" ;;
    right)  _va_init_kv="MIB3_SHIM_VA_INITIAL=5"; _url="maps:/car/instrumentcluster?showETA=${_eta_q}&maneuverLayout=rightAligned&showSpeedLimit=no" ;;
    *)      _va_init_kv="MIB3_SHIM_VA_INITIAL=2"; _url="maps:/car/instrumentcluster/map?showETA=${_eta_q}&maneuverLayout=topAligned&showSpeedLimit=no" ;;
  esac
  _tmp="/dev/shm/.mib3shim.cfg.$$"
  cat > "$_tmp" <<EOF
MIB3_SHIM_GATE=1
MIB3_SHIM_ADD=$_add
MIB3_SHIM_SINK=helper
MIB3_SHIM_FPS=60
MIB3_SHIM_W=$_cw
MIB3_SHIM_H=$_ch
MIB3_SHIM_NAVTEXT=$_nt
MIB3_SHIM_PPID=on
MIB3_SHIM_VIEWAREAS=1
MIB3_SHIM_VA_COUNT=6
MIB3_SHIM_VA_VISIBLE=0
MIB3_SHIM_VA_NOOUTSIDE=1
$_va_init_kv
MIB3_SHIM_URL=$_url
MIB3_SHIM_CMDACK=1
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
  step "knobs: wrote /dev/shm/mib3shim.cfg (zero ptrace; ${_cw}x${_ch} gate=1 enabled=$_en add=$_add mode=${_mode:-off} eta=${_eta:-off} $_va_init_kv)"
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
