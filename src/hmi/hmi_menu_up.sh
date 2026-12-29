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

# ---- find the HMI JVM (de.vw.mib.MIBMain) ----------------------------------
HMI_PID=""
i=0
while [ "$i" -lt 120 ]; do   # up to ~10 minutes after boot
  for d in /proc/[0-9]*; do
    [ -r "$d/cmdline" ] || continue
    c=$(tr "\0" " " < "$d/cmdline" 2>/dev/null)
    case "$c" in
      "$JAVA "*)
        case "$c" in *MIBMain*) HMI_PID=${d#/proc/} ;; esac ;;
    esac
  done
  [ -n "$HMI_PID" ] && break
  sleep 5 2>/dev/null || sleep 1
  i=$((i + 1))
done
[ -n "$HMI_PID" ] || { mlog "menu: HMI JVM not found after ~10 min"; exit 1; }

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

# ---- start the persistent mode watcher (once) ------------------------------
W=carplay_mode_watch.sh
RUN=0
for d in /proc/[0-9]*; do
  [ -r "$d/cmdline" ] || continue
  c=$(tr "\0" " " < "$d/cmdline" 2>/dev/null)
  case "$c" in "/bin/sh /dev/shm/hmilive/$W"*) RUN=1 ;; esac
done
if [ "$RUN" = 0 ]; then
  cp -f "$SRC/$W" "$HL/$W" 2>/dev/null
  chmod 755 "$HL/$W" 2>/dev/null
  /bin/busybox start-stop-daemon --start --background --make-pidfile \
    --pidfile "$HL/carplay_mode_watch.pid" --exec /bin/sh -- "$HL/$W" >/dev/null 2>&1
  mlog "menu: watcher started"
else
  mlog "menu: watcher already running"
fi
mlog "menu: up"
exit 0
