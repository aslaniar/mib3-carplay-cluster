#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# launch.sh -- triggered synchronously by carplay.service's ExecStartPre=+
#              hook in /lge/app_rw/smartlink/carplay/carplay.sh (as root).
#
# Must return fast (<100 ms, always exit 0) so carplay.service starts cleanly.
# Writes /run/systemd/system/mib3carplay.service (RAM-only unit, own cgroup,
# DefaultDependencies=no, KillMode=process) and triggers `systemctl start
# --no-block` synchronously before returning so systemd 232 never kills it
# when ExecStartPre exits.
# ============================================================================
export PATH=/usr/sbin:/sbin:/usr/bin:/bin

D=/data/mib3carplay
U=mib3carplay.service
UNIT=/run/systemd/system/$U
MARK=/dev/shm/mib3carplay/launched

[ -d "$D" ] || exit 0
[ -f "$D/disabled" ] && exit 0

# Fast path (<10 ms) once already started this boot
if [ -f "$MARK" ] && systemctl is-active --quiet "$U" 2>/dev/null; then
  exit 0
fi

(
  mkdir -p /dev/shm/mib3carplay 2>/dev/null || true
  LOG=/dev/shm/mib3carplay/launch.log
  exec >>"$LOG" 2>&1
  echo "--- launch $(date -u +%Y-%m-%dT%H:%M:%SZ 2>/dev/null || echo '?') uid=$(id -u) smack=$(cat /proc/self/attr/current 2>/dev/null) ---"

  if systemctl is-active --quiet "$U" 2>/dev/null; then
    echo "unit already active"
    exit 0
  fi
  systemctl reset-failed "$U" 2>/dev/null || true

  if mkdir -p /run/systemd/system 2>/dev/null && cat > "$UNIT" <<EOF
[Unit]
Description=MIB3 CarPlay Cluster + Carplay Settings UI (RAM-only unit)
DefaultDependencies=no

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh $D/start_mod.sh
KillMode=process
TimeoutStartSec=0
EOF
  then
    systemctl daemon-reload 2>/dev/null
    if systemctl start --no-block "$U" 2>/dev/null; then
      : > "$MARK"
      echo "started $UNIT"
      exit 0
    fi
    echo "ERROR: unit written but systemctl start failed"
    rm -f "$UNIT"
    systemctl daemon-reload 2>/dev/null || true
  else
    echo "ERROR: cannot write $UNIT"
  fi
) </dev/null >/dev/null 2>&1

exit 0
