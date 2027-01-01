#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# run_usb_build.sh -- host checks for installer/build_usb.sh direct-to-USB flow.
# ============================================================================
set -u

REPO="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$REPO/installer/build_usb.sh"
T="$(mktemp -d "${TMPDIR:-/tmp}/usbbuild.XXXXXX")"
trap 'rm -rf "$T"' EXIT

P=0; F=0
check() { if [ "$2" = "1" ]; then echo "  ok   $1"; P=$((P+1)); else echo "  FAIL $1"; F=$((F+1)); fi; }
md5of() { if command -v md5sum >/dev/null 2>&1; then md5sum "$1" | awk '{print $1}'; else md5 -q "$1"; fi; }

echo "=== install build ==="
I="$T/install_stick"
mkdir -p "$I"
touch "$I/UNINSTALL" "$I/keep.txt"
mkdir -p "$I/mib3carplay"; echo old >"$I/mib3carplay/old"
if bash "$BUILD" "$I" >"$T/install.out" 2>&1; then check install_build_ok 1; else check install_build_ok 0; cat "$T/install.out"; fi
check install_no_marker "$( [ ! -e "$I/UNINSTALL" ] && echo 1 || echo 0 )"
check install_stale_payload_gone "$( [ ! -e "$I/mib3carplay/old" ] && echo 1 || echo 0 )"
check install_unrelated_kept "$( [ -f "$I/keep.txt" ] && echo 1 || echo 0 )"
check install_mode_baked "$( grep -qx 'INSTALLER_MODE="install"' "$I/fix_hw_partnumber.sh" && echo 1 || echo 0 )"
check install_payload_present "$( [ -f "$I/mib3carplay/kit/mib3_host.py" ] && [ -f "$I/mib3carplay/MANIFEST.md5" ] && echo 1 || echo 0 )"
MAN_OK=1
(
  cd "$I/mib3carplay" || exit 1
  while read -r want rel; do
    case "$want" in ''|\#*) continue ;; esac
    [ -f "$rel" ] || exit 1
    [ "$(md5of "$rel")" = "$want" ] || exit 1
  done < MANIFEST.md5
) && MAN_OK=1 || MAN_OK=0
check install_manifest_valid "$MAN_OK"

echo "=== uninstall build ==="
U="$T/uninstall_stick"
mkdir -p "$U"
touch "$U/UNINSTALL"
if bash "$BUILD" "$U" --uninstall >"$T/uninstall.out" 2>&1; then check uninstall_build_ok 1; else check uninstall_build_ok 0; cat "$T/uninstall.out"; fi
check uninstall_no_marker "$( [ ! -e "$U/UNINSTALL" ] && echo 1 || echo 0 )"
check uninstall_no_payload "$( [ ! -d "$U/mib3carplay" ] && echo 1 || echo 0 )"
check uninstall_mode_baked "$( grep -qx 'INSTALLER_MODE="uninstall"' "$U/fix_hw_partnumber.sh" && echo 1 || echo 0 )"
check uninstall_carrier_present "$( [ -f "$U/Meta/main.mnf.cks" ] && [ -d "$U/Data" ] && echo 1 || echo 0 )"

echo "=== switching back to install on same stick ==="
if bash "$BUILD" "$U" >"$T/reinstall.out" 2>&1; then check reinstall_build_ok 1; else check reinstall_build_ok 0; cat "$T/reinstall.out"; fi
check reinstall_mode_baked "$( grep -qx 'INSTALLER_MODE="install"' "$U/fix_hw_partnumber.sh" && echo 1 || echo 0 )"
check reinstall_payload_present "$( [ -f "$U/mib3carplay/launch.sh" ] && echo 1 || echo 0 )"
check runtime_has_no_marker_check "$( ! grep -q 'STICK/UNINSTALL"' "$REPO/installer/LG/fix_hw_partnumber.sh" && echo 1 || echo 0 )"
check no_carrier_verification "$( ! grep -qiE 'public_swup|openssl|verify_carrier' "$BUILD" && echo 1 || echo 0 )"
check builder_uses_lg_folder "$( grep -q 'LG_DIR="\$HERE/LG"' "$BUILD" && ! grep -qE '\.\./packages|--carrier|\$CARRIER' "$BUILD" && echo 1 || echo 0 )"
check lg_folder_has_all_carrier_files "$( [ -f "$REPO/installer/LG/fix_hw_partnumber.sh" ] && [ -f "$REPO/installer/LG/Data/MIB3OI_POST_SCRIPT.POST_SCRIPT_2023313-1121/21/post-script/post_init_main.sh" ] && [ -f "$REPO/installer/LG/Meta/main.mnf.cks" ] && [ -f "$REPO/installer/LG/Meta/main.mnf_cks_S.sig" ] && echo 1 || echo 0 )"

echo "=== isolated fresh-copy build (no sibling packages/) ==="
FRESH="$T/fresh_repo"
mkdir -p "$FRESH"
cp -R "$REPO/installer" "$FRESH/installer"
rm -rf "$FRESH/installer/dist"
cp -R "$REPO/bin" "$FRESH/bin"
cp -R "$REPO/src" "$FRESH/src"
S="$T/fresh_stick"
mkdir -p "$S"
if bash "$FRESH/installer/build_usb.sh" "$S" >"$T/fresh.out" 2>&1; then check fresh_build_ok 1; else check fresh_build_ok 0; cat "$T/fresh.out"; fi
check fresh_carrier_present "$( [ -f "$S/Meta/main.mnf.cks" ] && [ -f "$S/Meta/main.mnf_cks_S.sig" ] && [ -d "$S/Data" ] && echo 1 || echo 0 )"
check fresh_script_rendered_from_lg "$( grep -qx 'INSTALLER_MODE="install"' "$S/fix_hw_partnumber.sh" && echo 1 || echo 0 )"

echo
echo "USB BUILD BENCH: PASS=$P FAIL=$F"
[ "$F" = "0" ]
