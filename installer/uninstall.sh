#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# uninstall.sh -- cleanly remove MIB3 CarPlay Cluster and restore stock
#                 /lge/app_rw/smartlink/carplay/carplay.sh in place (preserving
#                 inode & SMACK label; leaves dev SSH on dhcpd.conf untouched).
# ============================================================================
export PATH=/usr/sbin:/sbin:/usr/bin:/bin

D=/data/mib3carplay
CARPLAY_SH=/lge/app_rw/smartlink/carplay/carplay.sh
CARPLAY_BAK="$D/carplay.sh.stock"
HOOK_MARK="MIB3CARPLAY"

[ "$(id -u)" = "0" ] || { echo "must run as root" >&2; exit 1; }

# Stop running supervisor + watcher + systemd unit
[ -x /tmp/kit/pathbctl ] && sh /tmp/kit/pathbctl stop >/dev/null 2>&1 || true
systemctl stop mib3carplay.service 2>/dev/null || true
systemctl reset-failed mib3carplay.service 2>/dev/null || true
rm -f /run/systemd/system/mib3carplay.service
systemctl daemon-reload 2>/dev/null || true

# Restore stock carplay.sh IN PLACE (never mv/sed -i: preserves SMACK xattr)
if [ -f "$CARPLAY_SH" ]; then
  if [ -s "$CARPLAY_BAK" ]; then
    cat "$CARPLAY_BAK" > "$CARPLAY_SH"
    echo "restored stock $CARPLAY_SH in place from $CARPLAY_BAK"
  elif grep -q "$HOOK_MARK" "$CARPLAY_SH" 2>/dev/null; then
    _tmp="/tmp/carplay.sh.un.$$"
    grep -v "$HOOK_MARK" "$CARPLAY_SH" > "$_tmp"
    cat "$_tmp" > "$CARPLAY_SH"
    rm -f "$_tmp"
    echo "stripped hook from $CARPLAY_SH in place"
  fi
fi

rm -rf "$D"
sync
echo "UNINSTALL_OK -- reboot the head unit for a clean stock state."
