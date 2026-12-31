#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# run_ppid.sh -- the bench for the PPID profile patch.
#
# The patch: the head unit bakes Apple "Product Plan ID" strings (and the
# default branch's 12-char transmit length) into its own carplay binary.
# The phone matches that PPID against its vehicle capability profile, which
# is what decides the Maps cluster canvas rate -- and every value the stock
# unit can send leaves it at the base 15.  The shim overwrites all three
# strings plus the length instruction in the live process's private COW
# pages with the target that selects the 30-fps row
# (src/shim/mib3ppid.c; MIB3_RE/FINDINGS_VM_PPID_2026-12-14.md section 3.5).
#
# Each assertion fails if the mechanism breaks or becomes vacuous:
#
#   P1  the proof (needs the firmware dump): the pinned carplay binary is
#       the analyzed build, the four sites hold the stored originals,
#       vaddr == file offset in the carrying LOADs, a LOAD sits at offset
#       0 / vaddr 0, and the segment protections are the R|X the shim
#       restores.  Skipped, and reported as skipped, without a dump.
#   P2  the host build of the shipping source compiles -Wall -Wextra clean
#   P3-P6 the shipping verify/patch/revert routine, driven against a
#       PRIVATE mapping of the pinned binary (61 checks in the C test):
#       content-verify accepts stock, apply writes all four sites, the FILE
#       is unchanged after patch and after revert (COW), re-targeting needs
#       no revert, reconcile is idempotent, a tampered copy is REFUSED with
#       expected-versus-found in both directions, the knob grammar holds
#   P7  the binary's md5 is unchanged by the whole host run
#   P8  the aarch64 shim builds, reproducibly, with the icache flush inline
#       (no __clear_cache libcall) and nothing newer than GLIBC_2.23
#   P9  the kit carries the knob and pins this build (up.sh,
#       run_inject.sh, push_kit.sh, pathb_daemon.sh)
#   P10 the control inbox matches the "ppid" PREFIX, not the whole line
#       ("ppid off" is 8 characters; a whole-line match would drop it)
#
# Bench only.  No car and no unit.  Usage: bash tests/run_ppid.sh
# ============================================================================
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"
SHIMDIR="$REPO/src/shim"
KIT="$REPO/src/control"
BIN="$REPO/bin"
ROOT="$REPO/R8830L_ROOTFS"
CARPLAY="$ROOT/lge/app_rw/smartlink/carplay/carplay"
OUT="${PPID_OUT:-$REPO/tests/build}"
CC=${CC:-cc}
READELF=/opt/homebrew/opt/llvm/bin/llvm-readelf
OBJDUMP=/opt/homebrew/opt/llvm/bin/llvm-objdump
PY=python3
mkdir -p "$OUT"

P=0; F=0
ok(){ echo "PPID $1 exp=$2 got=$2 PASS"; P=$((P+1)); }
no(){ echo "PPID $1 exp=$2 got=$3 FAIL"; F=$((F+1)); }
chk(){ if [ "$2" = "1" ]; then ok "$1" "$3"; else no "$1" "$3" "${4:-no}"; fi; }
md5of(){ if command -v md5sum >/dev/null 2>&1; then md5sum "$1" | awk '{print $1}'; else md5 -q "$1"; fi; }

echo "############ P1: the proof (the shipped binary) ############"
if [ ! -d "$ROOT" ]; then
  echo "PPID P1_proof SKIPPED -- no R8830L_ROOTFS beside the repo."
  echo "        (This check reads the patch sites and the segment layout out of"
  echo "        the firmware. It is optional: maintainers who have the dump get it.)"
else
  if $PY "$REPO/tools/ppid_proof.py" "$ROOT" >"$OUT/proof.log" 2>&1; then
    ok P1_proof "sites + segments + md5"
    sed -n '1,9p' "$OUT/proof.log" | sed 's/^/    /'
  else
    no P1_proof "sites + segments + md5" "see $OUT/proof.log"
    cat "$OUT/proof.log" | sed 's/^/    /'
  fi
fi

echo
echo "############ P2: host build of the shipping source ############"
HOSTBIN="$OUT/test_ppid"
if $CC -O1 -g -Wall -Wextra -Wno-unused-parameter -o "$HOSTBIN" "$HERE/test_ppid.c" \
      2>"$OUT/ppid_build.log"; then
  if [ -s "$OUT/ppid_build.log" ]; then
    no P2_host_build_clean "no warnings" "$(head -3 "$OUT/ppid_build.log" | tr '\n' ' ')"
  else ok P2_host_build_clean "no warnings"; fi
else
  no P2_host_build_clean "builds" "$(head -5 "$OUT/ppid_build.log" | tr '\n' ' ')"
fi

echo
echo "############ P3-P7: the routine against the pinned binary ############"
if [ -x "$HOSTBIN" ] && [ -f "$CARPLAY" ]; then
  MD5_BEFORE=$(md5of "$CARPLAY")
  "$HOSTBIN" "$CARPLAY" >"$OUT/ppid_host.log" 2>&1
  RC=$?
  MD5_AFTER=$(md5of "$CARPLAY")
  chk P3_routine_green "$([ "$RC" = "0" ] && echo 1 || echo 0)" "0 failures (rc=$RC)"
  if [ "$RC" != "0" ]; then grep 'FAIL' "$OUT/ppid_host.log" | sed 's/^/    /'; fi
  chk P4_cow_file_unchanged "$([ "$MD5_BEFORE" = "$MD5_AFTER" ] && echo 1 || echo 0)" \
      "the pinned binary's md5 is unchanged by patch+revert"
  chk P5_refuses_tamper "$(grep -q 'tampered: apply REFUSES' "$OUT/ppid_host.log" && echo 1 || echo 0)" \
      "a tampered site is refused loudly"
  chk P6_knob_grammar "$(grep -q 'knob: near-miss word refused' "$OUT/ppid_host.log" && echo 1 || echo 0)" \
      "the knob grammar is unit-tested"
  echo "    $(tail -1 "$OUT/ppid_host.log")  ($MD5_AFTER)"
else
  no P3_routine_green "runs" "no host binary or no firmware dump"
fi

echo
echo "############ P8: the aarch64 shim ############"
if sh "$SHIMDIR/build.sh" >"$OUT/ppid_shim_build.log" 2>&1; then
  MD5A=$(md5of "$BIN/mib3shim.so")
  chk P8a_shim_builds 1 "bin/mib3shim.so built"
  if $READELF --dyn-syms "$BIN/mib3shim.so" | grep -q "__clear_cache"; then
    no P8b_icache_inline "no __clear_cache libcall" "the flush became a borrowed symbol"
  else
    ok P8b_icache_inline "the flush is inline ic ivau + dsb ish + isb"
    $OBJDUMP -d --disassemble-symbols=pp_write "$BIN/mib3shim.so" 2>/dev/null \
      | grep -qE "ic\s+ivau" || no P8b_icache_inline "ic ivau in pp_write" "not found"
  fi
  { $READELF -V "$BIN/mib3shim.so" | grep -oE "GLIBC_[0-9.]+" | sort -u >"$OUT/ppid_glibc.txt"; } 2>/dev/null
  if [ -s "$OUT/ppid_glibc.txt" ] && [ "$(grep -vc 'GLIBC_2\.\(1[0-9]\|2[0-3]\)$' "$OUT/ppid_glibc.txt")" = "0" ]; then
    ok P8c_glibc_ceiling "<= 2.23 ($(tr '\n' ' ' <"$OUT/ppid_glibc.txt"))"
  else
    no P8c_glibc_ceiling "<= 2.23" "$(tr '\n' ' ' <"$OUT/ppid_glibc.txt")"
  fi
  sh "$SHIMDIR/build.sh" >"$OUT/ppid_shim_build2.log" 2>&1
  MD5B=$(md5of "$BIN/mib3shim.so")
  if [ "$MD5A" = "$MD5B" ]; then ok P8d_reproducible "$MD5A"; else no P8d_reproducible "$MD5A" "$MD5B"; fi
else
  no P8a_shim_builds "builds" "$(tail -3 "$OUT/ppid_shim_build.log" | tr '\n' ' ')"
fi

echo
echo "############ P9: the kit carries the knob and this pin ############"
TARGET=$(sed -n 's/^#define MIB3_PPID_TARGET_DEFAULT "\(.*\)"$/\1/p' "$REPO/src/mib3_shared.h" | head -n1)
chk P9a_target_define "$([ -n "$TARGET" ] && [ "${#TARGET}" = "16" ] && echo 1 || echo 0)" \
    "MIB3_PPID_TARGET_DEFAULT is one 16-hex define in mib3_shared.h"
chk P9b_up_sh_knob "$( { grep -q 'MIB3_SHIM_PPID=on' "$KIT/mib3_env.sh" \
                         && grep -q 'mib3_write_shim_cfg' "$REPO/up.sh"; } && echo 1 || echo 0)" \
    "up.sh knobs() set MIB3_SHIM_PPID=on via the shared writer"
chk P9c_daemon_knob "$( { grep -q 'MIB3_SHIM_PPID=on' "$KIT/mib3_env.sh" \
                         && grep -q 'mib3_write_shim_cfg' "$KIT/pathb_daemon.sh"; } && echo 1 || echo 0)" \
    "pathb_daemon.sh knobs_once sets MIB3_SHIM_PPID=on via the shared writer"
chk P9d_up_sh_pin "$(grep -q "${MD5A:-zzz}" "$REPO/up.sh" && echo 1 || echo 0)" "up.sh pins this build"
chk P9e_inject_pin "$(grep -q "${MD5A:-zzz}" "$REPO/src/inject/run_inject.sh" && echo 1 || echo 0)" "run_inject.sh pins this build"
chk P9f_push_pin "$(grep -q "${MD5A:-zzz}" "$KIT/push_kit.sh" && echo 1 || echo 0)" "push_kit.sh pins this build"
chk P9g_seam_arming "$(grep -rq 'resolve_all_symbols();' "$SHIMDIR"/shim_*.c && \
                     [ "$(grep -h -c 'shim_ensure_ppid();' "$SHIMDIR"/shim_*.c | awk '{s+=$1} END{print s+0}')" -ge 4 ] && echo 1 || echo 0)" \
    "all four seams arm the patch after symbol resolution"

echo
echo "############ P10: the control inbox matches a PREFIX ############"
chk P10_prefix_dispatch "$(grep -q 'token_equals(text + 1, 3, "pid")' "$SHIMDIR/shim_control.c" && echo 1 || echo 0)" \
    "'ppid off' (8 chars) dispatches -- a whole-line match would drop it"

echo
echo "===================================================================="
echo "PPID BENCH: $P passed, $F failed"
echo "  artifacts: $OUT"
[ "$F" = "0" ] || echo "  [!] $F assertion(s) failed -- do not ship this build"
echo "===================================================================="
exit $([ "$F" = "0" ] && echo 0 || echo 1)
