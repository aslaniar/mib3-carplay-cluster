#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# build_usb.sh -- write a ready-to-use MIB3 CarPlay Cluster USB stick.
#
# Usage:
#   bash installer/build_usb.sh <usb-path> [--uninstall]
#
# <usb-path> is the mounted USB root.  The stick is cleaned and populated in
# place; no copy step is required after the build.
#
#   --uninstall   build an uninstall stick instead of an install stick
# ============================================================================
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"
LG_DIR="$HERE/LG"
TARGET=""
MODE="install"

usage() {
  echo "usage: bash installer/build_usb.sh <usb-path> [--uninstall]" >&2
  exit 2
}

while [ $# -gt 0 ]; do
  case "$1" in
    --uninstall) MODE="uninstall"; shift ;;
    -*) usage ;;
    *)
      [ -z "$TARGET" ] || usage
      TARGET="$1"; shift ;;
  esac
done

[ -n "$TARGET" ] || usage
[ -d "$TARGET" ] || { echo "ERROR: USB path is not a directory: $TARGET" >&2; exit 1; }
[ -w "$TARGET" ] || { echo "ERROR: USB path is not writable: $TARGET" >&2; exit 1; }
[ "$TARGET" != "/" ] || { echo "ERROR: refusing to build into /" >&2; exit 1; }
[ ! -d "$TARGET/.git" ] || { echo "ERROR: refusing to build into a git worktree: $TARGET" >&2; exit 1; }

[ -d "$LG_DIR/Meta" ] && [ -d "$LG_DIR/Data" ] \
  || { echo "ERROR: installer/LG carrier is missing Data/ or Meta/" >&2; exit 1; }

# Pinned field-verified builds
SHIM_PIN=fcffc6980e045e90886a69850e435f84
SENDER_PIN=6a8e31412055509ca544847240d9bbac
WHEEL_PIN=9dab52a49e8a757b7dda7720c3ad9ea9
CPS_JAR=cps-agent-202612291945.jar
CPS_JAR_PIN=f1f905813a098a65ac4da54472fcfb40
ATTACH_JAR=attach-client.jar
ATTACH_PIN=5a02778c3059d1897cc5d68ecdf1a9ac

md5of() { if command -v md5sum >/dev/null 2>&1; then md5sum "$1" | awk '{print $1}'; else md5 -q "$1"; fi; }
chk_pin() {
  local f="$1" want="$2" name="$3"
  [ -f "$f" ] || { echo "FAIL: missing $f" >&2; exit 1; }
  local got; got="$(md5of "$f")"
  [ "$got" = "$want" ] || { echo "FAIL: $name md5 $got != $want" >&2; exit 1; }
  echo "  pin OK: $name ($got)"
}

copy_carrier() {
  echo "=== 1. Copying LG carrier (Meta/ + Data/) ==="
  COPYFILE_DISABLE=1 cp -R "$LG_DIR/Meta" "$TARGET/Meta"
  COPYFILE_DISABLE=1 cp -R "$LG_DIR/Data" "$TARGET/Data"
}

render_fix_script() {
  local out="$1"
  sed "s/^INSTALLER_MODE=.*/INSTALLER_MODE=\"$MODE\"/" \
    "$LG_DIR/fix_hw_partnumber.sh" > "$out"
  chmod 755 "$out"
  grep -qx "INSTALLER_MODE=\"$MODE\"" "$out" \
    || { echo "FAIL: could not bake INSTALLER_MODE=$MODE into fix_hw_partnumber.sh" >&2; exit 1; }
}

install_payload() {
  echo "=== 2. Copying customer installer + runtime payload (ZERO SSH) ==="
  mkdir -p "$TARGET/mib3carplay/kit/hmilive"
  cp "$HERE/launch.sh"    "$TARGET/mib3carplay/launch.sh"
  cp "$HERE/start_mod.sh" "$TARGET/mib3carplay/start_mod.sh"
  cp "$HERE/uninstall.sh" "$TARGET/mib3carplay/uninstall.sh"

  cp "$REPO/bin/mib3shim.so"               "$TARGET/mib3carplay/kit/"
  cp "$REPO/bin/mib3clusterstream"         "$TARGET/mib3carplay/kit/"
  cp "$REPO/bin/mib3wheel"                 "$TARGET/mib3carplay/kit/"
  cp "$REPO/src/control/pathb_daemon.sh"   "$TARGET/mib3carplay/kit/"
  cp "$REPO/src/control/pathbctl"          "$TARGET/mib3carplay/kit/"
  cp "$REPO/src/control/pathb_events.py"   "$TARGET/mib3carplay/kit/"
  cp "$REPO/src/control/deliver_ctl.sh"    "$TARGET/mib3carplay/kit/"
  cp "$REPO/src/control/wheel_zoom.sh"     "$TARGET/mib3carplay/kit/"
  cp "$REPO/src/control/push_kit.sh"       "$TARGET/mib3carplay/kit/"
  cp "$REPO/src/control/pathb/msport.py"   "$TARGET/mib3carplay/kit/"
  cp "$REPO/src/control/mib3_env.sh"       "$TARGET/mib3carplay/kit/"
  cp "$REPO/src/control/mib3_host.py"      "$TARGET/mib3carplay/kit/"
  cp "$REPO/src/inject/run_inject.sh"      "$TARGET/mib3carplay/kit/"
  cp "$REPO/src/inject/inject.py"          "$TARGET/mib3carplay/kit/"
  cp "$REPO/src/inject/inject_shim.py"     "$TARGET/mib3carplay/kit/"
  cp "$REPO/src/inject/target_env.py"      "$TARGET/mib3carplay/kit/"

  cp "$REPO/bin/$CPS_JAR"                  "$TARGET/mib3carplay/kit/hmilive/"
  cp "$REPO/bin/$ATTACH_JAR"               "$TARGET/mib3carplay/kit/hmilive/"
  cp "$REPO/src/hmi/hmi_menu_up.sh"        "$TARGET/mib3carplay/kit/hmilive/"
  cp "$REPO/src/hmi/carplay_mode_watch.sh" "$TARGET/mib3carplay/kit/hmilive/"
  cp "$REPO/src/control/mib3_env.sh"       "$TARGET/mib3carplay/kit/hmilive/"
  cp "$REPO/src/control/mib3_host.py"      "$TARGET/mib3carplay/kit/hmilive/"

  chmod 755 "$TARGET/mib3carplay"/*.sh \
            "$TARGET/mib3carplay/kit"/*.sh \
            "$TARGET/mib3carplay/kit/pathbctl" \
            "$TARGET/mib3carplay/kit/mib3shim.so" \
            "$TARGET/mib3carplay/kit/mib3clusterstream" \
            "$TARGET/mib3carplay/kit/mib3wheel" \
            "$TARGET/mib3carplay/kit/hmilive"/*.sh
  chmod 644 "$TARGET/mib3carplay/kit"/*.py \
            "$TARGET/mib3carplay/kit/hmilive"/*.py \
            "$TARGET/mib3carplay/kit/hmilive"/*.jar
}

verify_install() {
  echo "=== 3. Verifying pins + scripts + zero SSH ==="
  chk_pin "$TARGET/mib3carplay/kit/mib3shim.so"         "$SHIM_PIN"    shim
  chk_pin "$TARGET/mib3carplay/kit/mib3clusterstream"   "$SENDER_PIN"  sender
  chk_pin "$TARGET/mib3carplay/kit/mib3wheel"           "$WHEEL_PIN"   wheel
  chk_pin "$TARGET/mib3carplay/kit/hmilive/$CPS_JAR"    "$CPS_JAR_PIN" menu-agent
  chk_pin "$TARGET/mib3carplay/kit/hmilive/$ATTACH_JAR" "$ATTACH_PIN"  menu-attach

  for s in $(find "$TARGET" -name "*.sh" -o -name "pathbctl"); do
    sh -n "$s" || { echo "FAIL: sh -n $s" >&2; exit 1; }
  done
  echo "  sh -n on all scripts: PASS"

  if find "$TARGET" \( -name "go.sh" -o -name "authorized_keys" -o -name "*.pub" -o -name "*host_rsa*" \) | grep -q .; then
    echo "FAIL: dev SSH artifacts found in customer package!" >&2; exit 1
  fi
  echo "  zero SSH/key artifacts: PASS"

  echo "=== 4. Generating mib3carplay/MANIFEST.md5 ==="
  (
    cd "$TARGET/mib3carplay"
    find . -type f ! -name "MANIFEST.md5" | sed 's|^\./||' | sort | while read -r rel; do
      printf '%s  %s\n' "$(md5of "$rel")" "$rel"
    done > MANIFEST.md5
  )
  echo "  MANIFEST.md5: $(wc -l < "$TARGET/mib3carplay/MANIFEST.md5" | tr -d ' ') files"
}

clean_target() {
  rm -rf "$TARGET/Data" "$TARGET/Meta" "$TARGET/mib3carplay" \
         "$TARGET/fix_hw_partnumber.sh" \
         "$TARGET/INSTALL_OK.txt" "$TARGET/INSTALL_FAIL.txt" \
         "$TARGET/UNINSTALL_OK.txt" "$TARGET/PREV_CRASH_INFO.txt" \
         "$TARGET/UNINSTALL"
  find "$TARGET" -maxdepth 1 \( -name ".DS_Store" -o -name "._*" \) -exec rm -rf {} + 2>/dev/null || true
}

verify_stick() {
  local fix="$TARGET/fix_hw_partnumber.sh"
  [ -f "$fix" ] || { echo "FAIL: missing $fix" >&2; exit 1; }
  grep -qx "INSTALLER_MODE=\"$MODE\"" "$fix" \
    || { echo "FAIL: target fix_hw_partnumber.sh is not baked as $MODE" >&2; exit 1; }
  [ ! -e "$TARGET/UNINSTALL" ] \
    || { echo "FAIL: stale UNINSTALL marker present on target" >&2; exit 1; }
  if [ "$MODE" = "install" ]; then
    [ -f "$TARGET/mib3carplay/MANIFEST.md5" ] || { echo "FAIL: missing target manifest" >&2; exit 1; }
    (
      cd "$TARGET/mib3carplay"
      while read -r want rel; do
        case "$want" in ''|\#*) continue ;; esac
        [ -f "$rel" ] || { echo "MISSING: $rel"; exit 1; }
        got=$(md5of "$rel")
        [ "$got" = "$want" ] || { echo "MD5 MISMATCH $rel: got=$got want=$want"; exit 1; }
      done < MANIFEST.md5
    ) || { echo "FAIL: target manifest verification failed" >&2; exit 1; }
    echo "  target manifest: PASS"
  else
    [ ! -d "$TARGET/mib3carplay" ] \
      || { echo "FAIL: uninstall stick unexpectedly contains mib3carplay/" >&2; exit 1; }
  fi
}

echo "=== Writing ready stick to $TARGET ==="
clean_target
copy_carrier
render_fix_script "$TARGET/fix_hw_partnumber.sh"
if [ "$MODE" = "install" ]; then
  install_payload
  verify_install
else
  echo "=== 2. Uninstall build: no payload staged ==="
  sh -n "$TARGET/fix_hw_partnumber.sh"
  echo "  sh -n fix_hw_partnumber.sh: PASS"
fi
verify_stick
sync

echo "=== READY ==="
echo "  stick : $TARGET"
echo "  mode  : $MODE"
