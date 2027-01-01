#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# build_usb.sh -- write a ready-to-use MIB3 CarPlay Cluster USB stick.
#
# Usage:
#   bash installer/build_usb.sh <usb-path> [--uninstall] [--carrier <dir>]
#
# <usb-path> is the mounted USB root.  The stick is cleaned and populated in
# place; no copy step is required after the build.
#
#   --uninstall   build an uninstall stick instead of an install stick
#   --carrier     signed carrier directory (Meta/ + Data/); defaults to
#                 ../packages/usb_hook_canary/stick when present
# ============================================================================
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"
CARRIER=""
TARGET=""
MODE="install"

usage() {
  echo "usage: bash installer/build_usb.sh <usb-path> [--uninstall] [--carrier <dir>]" >&2
  exit 2
}

while [ $# -gt 0 ]; do
  case "$1" in
    --uninstall) MODE="uninstall"; shift ;;
    --carrier)
      [ $# -ge 2 ] || usage
      CARRIER="$2"; shift 2 ;;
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

if [ -z "$CARRIER" ] && [ -d "$REPO/../packages/usb_hook_canary/stick/Meta" ]; then
  CARRIER="$REPO/../packages/usb_hook_canary/stick"
fi
[ -n "$CARRIER" ] && [ -d "$CARRIER/Meta" ] && [ -d "$CARRIER/Data" ] \
  || { echo "ERROR: carrier directory with Meta/ and Data/ not found" >&2; exit 1; }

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
  echo "=== 1. Copying LG-signed carrier (Meta/ + Data/) ==="
  COPYFILE_DISABLE=1 cp -R "$CARRIER/Meta" "$TARGET/Meta"
  COPYFILE_DISABLE=1 cp -R "$CARRIER/Data" "$TARGET/Data"
}

render_fix_script() {
  local out="$1"
  sed "s/^INSTALLER_MODE=.*/INSTALLER_MODE=\"$MODE\"/" \
    "$HERE/fix_hw_partnumber.sh" > "$out"
  chmod 755 "$out"
  grep -qx "INSTALLER_MODE=\"$MODE\"" "$out" \
    || { echo "FAIL: could not bake INSTALLER_MODE=$MODE into fix_hw_partnumber.sh" >&2; exit 1; }
}

verify_carrier() {
  local root="$1"
  local pubkey="$REPO/R8830L_ROOTFS/lge/app_ro/update/etc/public_swup_key.pem"
  python3 - "$root" "$pubkey" <<'EOF'
import sys, os, re, json, hashlib, subprocess, tempfile
stick, pubkey = sys.argv[1], sys.argv[2]
if os.path.exists(pubkey):
    sig_txt = open(os.path.join(stick, "Meta/main.mnf_cks_S.sig")).read()
    sig_bytes = bytes.fromhex("".join(re.findall(r'signature\d+\s*=\s*"([0-9a-fA-F]+)"', sig_txt)))
    with tempfile.NamedTemporaryFile(delete=False) as tf:
        tf.write(sig_bytes); sp = tf.name
    try:
        r = subprocess.run(["openssl", "dgst", "-sha256", "-verify", pubkey,
            "-sigopt", "rsa_padding_mode:pss", "-sigopt", "rsa_pss_saltlen:32",
            "-signature", sp, os.path.join(stick, "Meta/main.mnf.cks")], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        print("  carrier RSA-PSS:", r.stdout.strip())
    finally:
        os.unlink(sp)
else:
    print("  carrier RSA-PSS: skipped (no local pubkey)")

def strip_redundant(raw: bytes) -> bytes:
    out = bytearray(); in_q = False
    for b in raw:
        if b == 0x22: in_q = not in_q; out.append(b)
        elif not in_q and b in (0x20, 0x0a, 0x0d): continue
        else: out.append(b)
    return bytes(out)

cks = json.load(open(os.path.join(stick, "Meta/main.mnf.cks")))
pmap = {
    "DeviceRelease_940.MAIN": "Meta/main.mnf",
    "MIB3OI_POST_SCRIPT": "Meta/MIB3OI_POST_SCRIPT/1.940.2.mnf",
    "MIB3OI_POST_SCRIPT.POST_SCRIPT.script_installer": "Meta/MIB3OI_POST_SCRIPT/POST_SCRIPT/script_installer/1.940.2.mnf",
}
for e in cks["PackageChecksumList"]:
    rel = pmap[e["PackageName"]]
    got = hashlib.sha256(strip_redundant(open(os.path.join(stick, rel), "rb").read())).hexdigest()
    assert got.lower() == e["CheckSum"][0].lower(), f"CKS mismatch {rel}"
print("  carrier manifest checksums: PASS")
EOF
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
  echo "=== 5. Verifying carrier signatures & checksums ==="
  verify_carrier "$TARGET"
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
