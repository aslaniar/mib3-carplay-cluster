#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# build_usb.sh -- build a verified, customer-ready FAT32 USB installer folder
#                 and ZIP archive for MIB3 CarPlay Cluster.
#
# Usage:
#   bash installer/build_usb.sh --carrier /path/to/carrier_root [--out dist]
#
# Where <carrier_root> contains the untouched LG-signed Meta/ + Data/ post-script
# carrier (MOI3_EU_SE_E9400L 1.940.2).  If --carrier is omitted, checks
# ../packages/usb_hook_canary/stick automatically when present.
#
# Verifies:
#   * Carrier RSA-PSS signature (if unit pubkey is available) & all manifest hashes
#   * All 5 binary/JAR MD5 pins (shim, sender, wheel, cps-agent, attach-client)
#   * `sh -n` on every shell script
#   * Zero SSH binaries/keys and zero macOS metadata junk
#   * Writes mib3carplay/MANIFEST.md5 checked on-car before install commits
# ============================================================================
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"
CARRIER=""
OUT="$HERE/dist"

while [ $# -gt 0 ]; do
  case "$1" in
    --carrier) CARRIER="$2"; shift 2 ;;
    --out)     OUT="$2"; shift 2 ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

if [ -z "$CARRIER" ] && [ -d "$REPO/../packages/usb_hook_canary/stick/Meta" ]; then
  CARRIER="$REPO/../packages/usb_hook_canary/stick"
fi
[ -n "$CARRIER" ] && [ -d "$CARRIER/Meta" ] && [ -d "$CARRIER/Data" ] \
  || { echo "ERROR: pass --carrier <dir> containing LG-signed Meta/ and Data/" >&2; exit 1; }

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

STICK="$OUT/stick"
rm -rf "$STICK" "$OUT/mib3-carplay-cluster-usb.zip"
mkdir -p "$STICK/mib3carplay/kit/hmilive"

echo "=== 1. Copying LG-signed carrier (Meta/ + Data/) ==="
COPYFILE_DISABLE=1 cp -R "$CARRIER/Meta" "$STICK/Meta"
COPYFILE_DISABLE=1 cp -R "$CARRIER/Data" "$STICK/Data"

echo "=== 2. Copying customer installer + runtime payload (ZERO SSH) ==="
cp "$HERE/fix_hw_partnumber.sh" "$STICK/fix_hw_partnumber.sh"
cp "$HERE/launch.sh"            "$STICK/mib3carplay/launch.sh"
cp "$HERE/start_mod.sh"         "$STICK/mib3carplay/start_mod.sh"
cp "$HERE/uninstall.sh"         "$STICK/mib3carplay/uninstall.sh"

# Core binaries + control + inject scripts
cp "$REPO/bin/mib3shim.so"               "$STICK/mib3carplay/kit/"
cp "$REPO/bin/mib3clusterstream"         "$STICK/mib3carplay/kit/"
cp "$REPO/bin/mib3wheel"                 "$STICK/mib3carplay/kit/"
cp "$REPO/src/control/pathb_daemon.sh"   "$STICK/mib3carplay/kit/"
cp "$REPO/src/control/pathbctl"          "$STICK/mib3carplay/kit/"
cp "$REPO/src/control/pathb_events.py"   "$STICK/mib3carplay/kit/"
cp "$REPO/src/control/deliver_ctl.sh"    "$STICK/mib3carplay/kit/"
cp "$REPO/src/control/wheel_zoom.sh"     "$STICK/mib3carplay/kit/"
cp "$REPO/src/control/push_kit.sh"       "$STICK/mib3carplay/kit/"
cp "$REPO/src/control/pathb/msport.py"   "$STICK/mib3carplay/kit/"
cp "$REPO/src/control/mib3_env.sh"       "$STICK/mib3carplay/kit/"
cp "$REPO/src/control/mib3_host.py"      "$STICK/mib3carplay/kit/"
cp "$REPO/src/inject/run_inject.sh"      "$STICK/mib3carplay/kit/"
cp "$REPO/src/inject/inject.py"          "$STICK/mib3carplay/kit/"
cp "$REPO/src/inject/inject_shim.py"     "$STICK/mib3carplay/kit/"
cp "$REPO/src/inject/target_env.py"      "$STICK/mib3carplay/kit/"

# Carplay Settings HMI menu
cp "$REPO/bin/$CPS_JAR"                  "$STICK/mib3carplay/kit/hmilive/"
cp "$REPO/bin/$ATTACH_JAR"               "$STICK/mib3carplay/kit/hmilive/"
cp "$REPO/src/hmi/hmi_menu_up.sh"        "$STICK/mib3carplay/kit/hmilive/"
cp "$REPO/src/hmi/carplay_mode_watch.sh" "$STICK/mib3carplay/kit/hmilive/"
cp "$REPO/src/control/mib3_env.sh"       "$STICK/mib3carplay/kit/hmilive/"
cp "$REPO/src/control/mib3_host.py"      "$STICK/mib3carplay/kit/hmilive/"

chmod 755 "$STICK/fix_hw_partnumber.sh" \
          "$STICK/mib3carplay"/*.sh \
          "$STICK/mib3carplay/kit"/*.sh \
          "$STICK/mib3carplay/kit/pathbctl" \
          "$STICK/mib3carplay/kit/mib3shim.so" \
          "$STICK/mib3carplay/kit/mib3clusterstream" \
          "$STICK/mib3carplay/kit/mib3wheel" \
          "$STICK/mib3carplay/kit/hmilive"/*.sh
chmod 644 "$STICK/mib3carplay/kit"/*.py \
          "$STICK/mib3carplay/kit/hmilive"/*.py \
          "$STICK/mib3carplay/kit/hmilive"/*.jar

# Remove any macOS junk
find "$STICK" \( -name ".DS_Store" -o -name "._*" \) -delete

echo "=== 3. Verifying pins + sh -n + zero SSH ==="
chk_pin "$STICK/mib3carplay/kit/mib3shim.so"         "$SHIM_PIN"    shim
chk_pin "$STICK/mib3carplay/kit/mib3clusterstream"   "$SENDER_PIN"  sender
chk_pin "$STICK/mib3carplay/kit/mib3wheel"           "$WHEEL_PIN"   wheel
chk_pin "$STICK/mib3carplay/kit/hmilive/$CPS_JAR"    "$CPS_JAR_PIN" menu-agent
chk_pin "$STICK/mib3carplay/kit/hmilive/$ATTACH_JAR" "$ATTACH_PIN"  menu-attach

for s in $(find "$STICK" -name "*.sh" -o -name "pathbctl"); do
  sh -n "$s" || { echo "FAIL: sh -n $s" >&2; exit 1; }
done
echo "  sh -n on all scripts: PASS"

# Hard guard: zero SSH / authorized_keys / dropbear in customer package
if find "$STICK" \( -name "go.sh" -o -name "authorized_keys" -o -name "*.pub" -o -name "*host_rsa*" \) | grep -q .; then
  echo "FAIL: dev SSH artifacts found in customer package!" >&2
  exit 1
fi
echo "  zero SSH/key artifacts: PASS"

echo "=== 4. Verifying carrier signatures & checksums ==="
PUBKEY="$REPO/R8830L_ROOTFS/lge/app_ro/update/etc/public_swup_key.pem"
python3 - "$STICK" "$PUBKEY" <<'EOF'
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

echo "=== 5. Generating mib3carplay/MANIFEST.md5 + release ZIP ==="
(
  cd "$STICK/mib3carplay"
  find . -type f ! -name "MANIFEST.md5" | sed 's|^\./||' | sort | while read -r rel; do
    printf '%s  %s\n' "$(md5of "$rel")" "$rel"
  done > MANIFEST.md5
)

(cd "$STICK" && zip -rq "$OUT/mib3-carplay-cluster-usb.zip" Data Meta fix_hw_partnumber.sh mib3carplay)

echo "=== BUILT ==="
echo "  stick folder : $STICK ($(du -sh "$STICK" | awk '{print $1}'))"
echo "  release zip  : $OUT/mib3-carplay-cluster-usb.zip ($(du -sh "$OUT/mib3-carplay-cluster-usb.zip" | awk '{print $1}'))"
echo "  MANIFEST.md5 : $(wc -l < "$STICK/mib3carplay/MANIFEST.md5" | tr -d ' ') files"
