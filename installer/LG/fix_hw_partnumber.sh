#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# fix_hw_partnumber.sh -- USB REM installer / upgrader / uninstaller for
#                         MIB3 CarPlay Cluster + Carplay Settings UI
#
# ACTIVATION MECHANISM:
#   Hooks /lge/app_rw/smartlink/carplay/carplay.sh (ExecStartPre=+ as root in
#   carplay.service) with ONE synchronous, `|| true`-guarded line that launches
#   /data/mib3carplay/launch.sh -> /run/systemd/system/mib3carplay.service.
#   Runs automatically on EVERY boot for both wired and wireless CarPlay (zero
#   Wi-Fi toggle required).
#
# GUARDRAILS:
#   1. Truncate-in-place (`cat cand > carplay.sh`, NEVER `sed -i` or `mv`) so
#      the inode and its stock `security.SMACK64` xattr are preserved intact.
#   2. Untouched stock backup saved at /data/mib3carplay/carplay.sh.stock for
#      byte-exact uninstall across any MIB3 firmware train; single marker
#      verified before writing (idempotent upgrades).
#   3. Synchronous call (no `&`, required on systemd 232 ExecStartPre) with
#      `|| true` so carplay.sh always runs its stock chmods and exits 0.
#   4. Clean coexistence with dev SSH on /data/lge/wlan/dhcpd.conf: never
#      disturbs an existing MIB3_DHCPD_SSH hook, and automatically migrates
#      any legacy MIB3_CARPLAY_BEGIN block in dhcpd.conf cleanly.
#
# Strictly BusyBox v1.24.1-safe. Always exits 0 so swup Summary stays clean.
# ============================================================================

export PATH=/usr/sbin:/sbin:/usr/bin:/bin

# Set by installer/build_usb.sh for the copy written to the USB stick.
INSTALLER_MODE="install"

STICK=""
case "$0" in
  /*) STICK="$(dirname "$0")" ;;
esac
if [ -z "$STICK" ] || [ ! -d "$STICK" ]; then
  if [ -f /tmp/USB/PORT1/PART1/fix_hw_partnumber.sh ]; then
    STICK=/tmp/USB/PORT1/PART1
  elif [ -f /tmp/USB/PORT2/PART1/fix_hw_partnumber.sh ]; then
    STICK=/tmp/USB/PORT2/PART1
  else
    STICK=/tmp
  fi
fi

SRC="$STICK/mib3carplay"
D=/data/mib3carplay
CARPLAY_SH=/lge/app_rw/smartlink/carplay/carplay.sh
CARPLAY_BAK="$D/carplay.sh.stock"
HOOK_MARK="MIB3CARPLAY"
HOOK_LINE='[ -x /data/mib3carplay/launch.sh ] && /data/mib3carplay/launch.sh >/dev/null 2>&1 || true # MIB3CARPLAY'

CONF=/data/lge/wlan/dhcpd.conf
CONF_BAK="$D/dhcpd.conf.bak"
REPORT="$STICK/INSTALL_REPORT.txt"
NOW="$(date -u +%Y-%m-%dT%H:%M:%SZ 2>/dev/null || echo 'unknown-time')"

fail() {
  echo "FAIL: $*"
  echo "INSTALL_FAIL $NOW reason=$*" > "$STICK/INSTALL_FAIL.txt" 2>/dev/null
  sync
  exit 0
}

inode_of() {
  stat -c %i "$1" 2>/dev/null || ls -i "$1" 2>/dev/null | awk '{print $1}'
}

# Migrate / clean any legacy MIB3_CARPLAY_BEGIN block from dhcpd.conf without
# touching dev SSH (/data/mib3keep/launch.sh stays on dhcpd.conf if present).
migrate_legacy_dhcpd() {
  [ -f "$CONF" ] || return 0
  grep -q 'MIB3_CARPLAY_BEGIN' "$CONF" 2>/dev/null || return 0

  echo "Legacy MIB3_CARPLAY_BEGIN detected in $CONF -- migrating off dhcpd.conf"
  /bin/chattr -i "$CONF" 2>/dev/null || true

  _base="/tmp/dhcpd.base.$$"
  _cand="/tmp/dhcpd.cand.$$"
  if [ -s "$CONF_BAK" ]; then
    cp "$CONF_BAK" "$_base"
  elif [ -s /data/mib3keep/dhcpd.conf.bak ]; then
    cp /data/mib3keep/dhcpd.conf.bak "$_base"
  else
    sed -e '/# MIB3_CARPLAY_BEGIN/,/# MIB3_CARPLAY_END/d' "$CONF" > "$_base"
  fi

  _lbl="$(chsmack "$CONF" 2>/dev/null | sed -n 's/.*access="\([^"]*\)".*/\1/p')"
  [ -n "$_lbl" ] || _lbl="wlan::app"

  if [ -x /data/mib3keep/launch.sh ]; then
    # Dev unit: keep SSH on dhcpd.conf cleanly!
    cat "$_base" > "$_cand"
    cat >> "$_cand" <<'SSHHOOK'

# MIB3_DHCPD_SSH_BEGIN
on commit {
    execute("/data/mib3keep/launch.sh");
}
# MIB3_DHCPD_SSH_END
SSHHOOK
    if [ -x /usr/sbin/dhcpd ] && /usr/sbin/dhcpd -t -cf "$_cand" >/dev/null 2>&1; then
      cat "$_cand" > "$CONF"
      chmod 644 "$CONF" 2>/dev/null || true
      chsmack -a "$_lbl" "$CONF" 2>/dev/null || true
      sync
      /bin/chattr +i "$CONF" 2>/dev/null || true
      echo "Preserved dev SSH on $CONF (MIB3_DHCPD_SSH_BEGIN, chattr +i)"
    else
      echo "WARN: dhcpd -t failed for dev SSH migration -- leaving $CONF unlocked"
    fi
  else
    # Pure customer unit: restore stock dhcpd.conf (CarPlay now runs from carplay.sh)
    cat "$_base" > "$CONF"
    chmod 644 "$CONF" 2>/dev/null || true
    chsmack -a "$_lbl" "$CONF" 2>/dev/null || true
    sync
    echo "Restored stock $CONF (unlocked; CarPlay now boots via carplay.sh)"
  fi
  rm -f "$_base" "$_cand"
}

rm -f "$STICK/INSTALL_OK.txt" "$STICK/INSTALL_FAIL.txt" "$STICK/UNINSTALL_OK.txt"

{
  echo "================================================================"
  echo "MIB3 CARPLAY CLUSTER -- USB INSTALLER (carplay.sh boot hook)"
  echo "================================================================"
  echo "TIMESTAMP : $NOW"
  echo "STICK     : $STICK"
  echo "ID        : $(id 2>/dev/null)"
  echo "SMACK     : $(cat /proc/self/attr/current 2>/dev/null)"
  echo ""

  # ============================ UNINSTALL MODE ==============================
  if [ "$INSTALLER_MODE" = "uninstall" ]; then
    echo "MODE: UNINSTALL"
    if [ -f "$CARPLAY_SH" ]; then
      _ino_before="$(inode_of "$CARPLAY_SH")"
      if [ -s "$CARPLAY_BAK" ]; then
        cat "$CARPLAY_BAK" > "$CARPLAY_SH" || fail "cannot restore $CARPLAY_SH from $CARPLAY_BAK"
        echo "Restored stock $CARPLAY_SH in place from $CARPLAY_BAK (md5=$(md5sum "$CARPLAY_SH" | cut -d' ' -f1))"
      elif grep -q "$HOOK_MARK" "$CARPLAY_SH" 2>/dev/null; then
        _tmp="/tmp/carplay.sh.un.$$"
        grep -v "$HOOK_MARK" "$CARPLAY_SH" > "$_tmp"
        cat "$_tmp" > "$CARPLAY_SH" || fail "cannot strip hook from $CARPLAY_SH"
        rm -f "$_tmp"
        echo "Stripped hook line from $CARPLAY_SH in place (md5=$(md5sum "$CARPLAY_SH" | cut -d' ' -f1))"
      else
        echo "$CARPLAY_SH already stock"
      fi
      _ino_after="$(inode_of "$CARPLAY_SH")"
      echo "Inode preserved: $_ino_before -> $_ino_after   SMACK: $(chsmack "$CARPLAY_SH" 2>/dev/null || echo n/a)"
    fi
    # Clean any legacy MIB3_CARPLAY block from dhcpd.conf (never breaks dev SSH)
    migrate_legacy_dhcpd
    rm -rf "$D"
    sync
    echo "UNINSTALL_OK $NOW stick=$STICK" > "$STICK/UNINSTALL_OK.txt"
    echo "=== UNINSTALL COMPLETE ==="
    sync
    exit 0
  fi

  # ============================= INSTALL MODE ===============================
  echo "MODE: INSTALL"

  # 0. Capture prior boot diagnostics onto stick
  {
    echo "=== PREV_CRASH_INFO ($NOW) ==="
    echo "--- /var/lib/nav/coredump (newest 15) ---"
    ls -lt /var/lib/nav/coredump 2>&1 | head -n 16
    echo "--- /data/tar_coredump ---"
    ls -la /data/tar_coredump 2>&1
    echo "--- /data/mib3carplay/last_boot.log ---"
    cat /data/mib3carplay/last_boot.log 2>&1 || true
    echo "--- /data/mib3keep/launch.log (tail) ---"
    tail -n 20 /data/mib3keep/launch.log 2>&1 || true
  } > "$STICK/PREV_CRASH_INFO.txt" 2>&1

  # 1. Pre-flight verification BEFORE writing anything
  [ -d "$SRC" ] || fail "missing $SRC on USB stick"
  [ -s "$SRC/MANIFEST.md5" ] || fail "missing $SRC/MANIFEST.md5"
  [ -f "$CARPLAY_SH" ] || fail "missing $CARPLAY_SH"
  [ -w "$CARPLAY_SH" ] || fail "$CARPLAY_SH is not writable"

  echo "Verifying USB payload integrity (MANIFEST.md5)..."
  (
    cd "$SRC" || exit 1
    while read -r want rel; do
      case "$want" in ''|\#*) continue ;; esac
      [ -f "$rel" ] || { echo "MISSING: $rel"; exit 1; }
      got=$(md5sum "$rel" 2>/dev/null | awk '{print $1}')
      [ "$got" = "$want" ] || { echo "MD5 MISMATCH $rel: got=$got want=$want"; exit 1; }
    done < MANIFEST.md5
  ) || fail "USB payload integrity check failed"
  echo "Preflight + integrity: PASS"

  # 2. Stage payload into /data/mib3carplay (preserve existing user state/)
  mkdir -p "$D" "$D/state" "$D/kit.new/hmilive" "$D/kit.new/pathb" || fail "cannot mkdir $D"
  chmod 755 "$D" "$D/state"

  for f in launch.sh start_mod.sh uninstall.sh MANIFEST.md5; do
    cp -f "$SRC/$f" "$D/$f.tmp" || fail "copy $f failed"
    case "$f" in *.sh) chmod 755 "$D/$f.tmp" ;; *) chmod 644 "$D/$f.tmp" ;; esac
    mv -f "$D/$f.tmp" "$D/$f"
  done

  cp -f "$SRC"/kit/* "$D/kit.new/" 2>/dev/null || true
  cp -f "$SRC"/kit/hmilive/* "$D/kit.new/hmilive/" || fail "copy hmilive failed"
  [ -f "$D/kit.new/msport.py" ] && cp -f "$D/kit.new/msport.py" "$D/kit.new/pathb/msport.py"
  chmod 755 "$D/kit.new"/*.sh "$D/kit.new/pathbctl" "$D/kit.new/mib3shim.so" \
            "$D/kit.new/mib3clusterstream" "$D/kit.new/mib3wheel" \
            "$D/kit.new/hmilive"/*.sh 2>/dev/null || true
  chmod 644 "$D/kit.new"/*.py "$D/kit.new/pathb"/*.py "$D/kit.new/hmilive"/*.jar 2>/dev/null || true

  rm -rf "$D/kit.old"
  [ -d "$D/kit" ] && mv "$D/kit" "$D/kit.old"
  mv "$D/kit.new" "$D/kit" || fail "activate $D/kit failed"
  rm -rf "$D/kit.old"

  # Seed default user settings ONLY if not already present (preserve across upgrades)
  [ -s "$D/state/enabled" ] || printf 'on\n'  > "$D/state/enabled"
  [ -s "$D/state/mode" ]    || printf 'off\n' > "$D/state/mode"
  [ -s "$D/state/eta" ]     || printf 'off\n' > "$D/state/eta"
  chmod 666 "$D/state/enabled" "$D/state/mode" "$D/state/eta" 2>/dev/null || true
  rm -f "$D/disabled"

  chsmack -r -a common::lib "$D" 2>/dev/null || true
  echo "Staged $D (user state preserved: enabled=$(cat "$D/state/enabled"), mode=$(cat "$D/state/mode"), eta=$(cat "$D/state/eta")): PASS"

  # 3. Save stock backup of carplay.sh (once) & build candidate with 1 hook line
  BASE_SH="/tmp/carplay.sh.base.$$"
  CAND_SH="/tmp/carplay.sh.cand.$$"
  if [ -s "$CARPLAY_BAK" ]; then
    cp "$CARPLAY_BAK" "$BASE_SH"
    echo "Using existing stock backup $CARPLAY_BAK (md5=$(md5sum "$CARPLAY_BAK" | cut -d' ' -f1))"
  elif grep -q "$HOOK_MARK" "$CARPLAY_SH" 2>/dev/null; then
    grep -v "$HOOK_MARK" "$CARPLAY_SH" > "$BASE_SH"
    cp "$BASE_SH" "$CARPLAY_BAK"
    echo "Recovered stock $CARPLAY_BAK by stripping prior hook"
  else
    cp "$CARPLAY_SH" "$CARPLAY_BAK" || fail "cannot save backup $CARPLAY_BAK"
    cp "$CARPLAY_BAK" "$BASE_SH"
    echo "Backed up stock $CARPLAY_SH to $CARPLAY_BAK (md5=$(md5sum "$CARPLAY_BAK" | cut -d' ' -f1))"
  fi

  {
    printf '%s\n' "$HOOK_LINE"
    cat "$BASE_SH"
  } > "$CAND_SH"

  MARK_COUNT="$(grep -c "$HOOK_MARK" "$CAND_SH" 2>/dev/null || echo 0)"
  [ "$MARK_COUNT" = "1" ] || { rm -f "$BASE_SH" "$CAND_SH"; fail "expected 1 hook marker, got $MARK_COUNT"; }

  # 4. Write IN PLACE (Guardrail #1: preserves inode + security.SMACK64!)
  INO_BEFORE="$(inode_of "$CARPLAY_SH")"
  LBL_BEFORE="$(chsmack "$CARPLAY_SH" 2>/dev/null || echo n/a)"
  cat "$CAND_SH" > "$CARPLAY_SH" || { rm -f "$BASE_SH" "$CAND_SH"; fail "in-place write to $CARPLAY_SH failed"; }
  sync
  rm -f "$BASE_SH" "$CAND_SH"

  INO_AFTER="$(inode_of "$CARPLAY_SH")"
  LBL_AFTER="$(chsmack "$CARPLAY_SH" 2>/dev/null || echo n/a)"
  [ "$INO_BEFORE" = "$INO_AFTER" ] || fail "inode changed ($INO_BEFORE -> $INO_AFTER)"
  echo "Hooked $CARPLAY_SH in place (inode=$INO_AFTER preserved)"
  echo "SMACK before : $LBL_BEFORE"
  echo "SMACK after  : $LBL_AFTER"
  echo "--- Final $CARPLAY_SH ---"
  cat "$CARPLAY_SH"

  # 5. If upgrading from legacy dhcpd.conf hook, cleanly migrate dhcpd.conf
  #    (keeps dev SSH on dhcpd.conf if /data/mib3keep/launch.sh exists!)
  migrate_legacy_dhcpd

  echo "INSTALL_OK $NOW stick=$STICK carplay_sh_md5=$(md5sum "$CARPLAY_SH" | cut -d' ' -f1)" > "$STICK/INSTALL_OK.txt"
  echo "=== INSTALL COMPLETE (carplay.sh in-place hook, ZERO /vw WRITES) ==="
  sync
} > "$REPORT" 2>&1

sync
exit 0
