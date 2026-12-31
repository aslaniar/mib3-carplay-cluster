#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# hmi_menu_up.sh -- bring up the "Carplay Settings" HMI menu + mode watcher.
#
# Stick-free: stages agent + attach-client from SRC (default /tmp/kit/hmilive)
# into /dev/shm/hmilive, waits for the HMI JVM (de.vw.mib.MIBMain), attaches
# ONE agent per JVM, and launches the persistent mode watcher.
#
# Usage: hmi_menu_up.sh [SRC_DIR]
# Logs:  /dev/shm/hmilive/menu_up.log ; /dev/shm/hmilive/cps.log
# ============================================================================
set -u
export PATH=/usr/sbin:/sbin:/usr/bin:/bin

SRC="${1:-/tmp/kit/hmilive}"
HL=/dev/shm/hmilive
LOG="$HL/menu_up.log"
MARK="$HL/menu_attached"
JAVA=/lge/hmi/jvm/bin/java
JLIB=/lge/hmi/jvm/lib/aarch64
TJAR=/lge/hmi/jvm/lib/tools.jar

mkdir -p "$HL" 2>/dev/null || exit 1
chmod 777 "$HL" 2>/dev/null || true

mlog() {
  if [ -f "$LOG" ] && [ "$(wc -c <"$LOG" 2>/dev/null || echo 0)" -ge 65536 ]; then
    mv -f "$LOG" "$LOG.1" 2>/dev/null || true
  fi
  echo "[$(date -u +%Y-%m-%dT%H:%M:%SZ 2>/dev/null || echo '?')] $1" >>"$LOG" 2>/dev/null
  return 0
}

# ---- start the persistent mode watcher FIRST --------------------------------
# It has no dependency on the HMI agent or the JVM.  Starting it before the
# attach loop means a slow/unavailable HMI can never leave the Cluster-map
# toggle inert.
W=carplay_mode_watch.sh
start_watcher() {
  for f in mib3_env.sh mib3_host.py "$W"; do
    if [ ! -f "$SRC/$f" ]; then mlog "menu: watcher helper missing: $SRC/$f"; return 1; fi
    cp -f "$SRC/$f" "$HL/$f" 2>/dev/null || { mlog "menu: cannot copy $SRC/$f"; return 1; }
  done
  chmod 644 "$HL/mib3_env.sh" "$HL/mib3_host.py" 2>/dev/null || true
  chmod 755 "$HL/$W" 2>/dev/null || true
  RUN=0
  for d in /proc/[0-9]*; do
    [ -r "$d/cmdline" ] || continue
    c=$(tr "\0" " " < "$d/cmdline" 2>/dev/null)
    case "$c" in *"/dev/shm/hmilive/$W"*) RUN=1 ;; esac
  done
  if [ "$RUN" = 1 ]; then mlog "menu: watcher already running"; return 0; fi
  /bin/busybox start-stop-daemon --start --background --make-pidfile \
    --pidfile "$HL/carplay_mode_watch.pid" --exec /bin/sh -- "$HL/$W" >/dev/null 2>&1
  _i=0; _wpid=""
  while [ "$_i" -lt 10 ]; do
    _wpid=""; [ -r "$HL/carplay_mode_watch.pid" ] && read -r _wpid <"$HL/carplay_mode_watch.pid" 2>/dev/null || _wpid=""
    if [ -n "$_wpid" ] && kill -0 "$_wpid" 2>/dev/null; then
      mlog "menu: watcher started (pid $_wpid)"
      return 0
    fi
    usleep 50000 2>/dev/null || sleep 0.05 2>/dev/null || break
    _i=$(( _i + 1 ))
  done
  mlog "menu: watcher FAILED to start -- see $HL/carplay_mode_apply.log"
  return 1
}
start_watcher || true

# ---- find the HMI JVM (de.vw.mib.MIBMain) ----------------------------------
HMI_PID=""
i=0
while [ "$i" -lt 120 ]; do   # up to ~10 minutes after boot
  for d in /proc/[0-9]*; do
    [ -r "$d/cmdline" ] || continue
    c=$(tr "\0" " " < "$d/cmdline" 2>/dev/null)
    case "$c" in
      *MIBMain*) HMI_PID=${d#/proc/}; break ;;
    esac
  done
  [ -n "$HMI_PID" ] && break
  sleep 5 2>/dev/null || sleep 1
  i=$((i + 1))
done
[ -n "$HMI_PID" ] || { mlog "menu: HMI JVM not found after ~10 min"; exit 1; }

# ---- discover java / lib dir / tools.jar from the live JVM (fallbacks kept) -
_cand_java=""
_cand_root=""
if [ -e "/proc/$HMI_PID/exe" ]; then
  _exe=$(readlink "/proc/$HMI_PID/exe" 2>/dev/null)
  case "$_exe" in
    */bin/java)
      _cand_java=$_exe
      _cand_root=${_exe%/bin/java} ;;
  esac
fi
if [ -z "$_cand_root" ] && [ -r "/proc/$HMI_PID/maps" ]; then
  _libjvm=$(sed -n 's/.*[[:space:]]\(\/[^ ]*libjvm\.so\).*/\1/p' "/proc/$HMI_PID/maps" 2>/dev/null | head -n 1)
  case "$_libjvm" in
    */server/libjvm.so)
      _cand_root=${_libjvm%/jre/lib/*/server/libjvm.so}
      [ "$_cand_root" = "$_libjvm" ] && _cand_root=${_libjvm%/lib/*/server/libjvm.so}
      [ "$_cand_root" = "$_libjvm" ] && _cand_root="" ;;
  esac
fi
if [ -n "$_cand_java" ] && [ -x "$_cand_java" ]; then JAVA=$_cand_java; fi
_roots="$_cand_root"
case "$_cand_root" in */jre) _roots="$_roots ${_cand_root%/jre}" ;; esac
_roots="$_roots /lge/hmi/jvm ${JAVA%/bin/java}"
for _r in $_roots; do
  [ -n "$_r" ] || continue
  for _d in "$_r/lib/aarch64" "$_r/jre/lib/aarch64" "$_r/lib/arm64" "$_r/jre/lib/arm64" "$_r/lib" "$_r/jre/lib"; do
    if [ -f "$_d/libattach.so" ]; then JLIB=$_d; break; fi
  done
  for _f in "$_r/lib/tools.jar" "$_r/../lib/tools.jar" "$_r/tools.jar"; do
    if [ -f "$_f" ]; then TJAR=$_f; break; fi
  done
done
mlog "menu: paths java=$JAVA lib=$JLIB tools=$TJAR (HMI pid $HMI_PID)"

# ---- attach ONE agent per JVM ----------------------------------------------
if [ -f "$MARK" ] && [ "$(cat "$MARK" 2>/dev/null)" = "$HMI_PID" ]; then
  mlog "menu: already attached this boot (HMI pid $HMI_PID)"
else
  cp -f "$SRC"/cps-agent-*.jar "$HL/" 2>/dev/null
  cp -f "$SRC/attach-client.jar" "$HL/" 2>/dev/null
  chmod 644 "$HL"/*.jar 2>/dev/null
  JAR=$(ls "$HL"/cps-agent-*.jar 2>/dev/null | tail -n 1)
  [ -n "$JAR" ] || { mlog "menu: no agent jar staged from $SRC"; exit 1; }
  if "$JAVA" -Djava.library.path="$JLIB" -cp "$HL/attach-client.jar:$TJAR" \
       hmilive.AttachClient "$HMI_PID" "$JAR" \
       --log "$HL/cps.log" </dev/null >>"$LOG" 2>&1; then
    echo "$HMI_PID" > "$MARK"
    mlog "menu: agent attached to HMI pid $HMI_PID ($(basename "$JAR"))"
  else
    mlog "menu: attach FAILED for HMI pid $HMI_PID"
    exit 1
  fi
fi

mlog "menu: up"
exit 0
