#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# =============================================================================
# run_shim_unit.sh -- host-side unit test suite for the modular CarPlay shim.
#
# Verifies:
#   1. Dynamic aarch64 offset & delegate-size probes against BOTH real firmware
#      binaries (R8830L + R9410L libAirPlay.so) + synthetic shifted binaries.
#   2. Single-pass AVCC -> Annex-B conversion + IDR detection (SEI/AUD-before-IDR,
#      P-slice, truncated/zero NAL, and 1/2/3-byte length sizes).
#   3. Thread-safe in-process config store (reload on change, zero setenv(),
#      rejects non-MIB3_SHIM_* keys, concurrent reader/writer safety).
#   4. Partial-header delivery recovery against a real AF_UNIX socket.
#   5. View-area classifier & clamping across 1280x480, 1440x540, and 800x480
#      + session invalidation & setNightMode safety.
#   6. aarch64 cross-build & ABI / seam / hook / inline-icache / zero-setenv gate.
#
# Usage: bash tests/run_shim_unit.sh
# =============================================================================
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"
SHIM="$REPO/src/shim"
OUT="${SHIM_UNIT_OUT:-$REPO/tests/build/shim-unit}"
CC=${CC:-cc}
PY=python3
mkdir -p "$OUT"

P=0; F=0
ok(){ echo "SHIMUNIT $1 exp=$2 got=$2 PASS"; P=$((P+1)); }
no(){ echo "SHIMUNIT $1 exp=$2 got=$3 FAIL"; F=$((F+1)); }

echo "############ 1. Strict host build of shipping modular shim sources ############"
HOSTBIN="$OUT/test_shim_unit"
HOST_SRCS="$HERE/test_shim_unit.c \
  $SHIM/shim_log.c \
  $SHIM/shim_config.c \
  $SHIM/shim_cf.c \
  $SHIM/shim_advert.c \
  $SHIM/shim_commands.c \
  $SHIM/shim_control.c \
  $SHIM/shim_delivery.c \
  $SHIM/shim_crypto.c \
  $SHIM/shim_events.c"

if $CC -O2 -g -DSHIM_HOST_TEST -Wall -Wextra -Werror -Wno-unused-parameter \
      -pthread -o "$HOSTBIN" $HOST_SRCS 2>"$OUT/host_build.log"; then
  ok build_host_werror clean
else
  no build_host_werror clean "$(head -5 "$OUT/host_build.log" | tr '\n' ' ')"
  cat "$OUT/host_build.log"
  exit 1
fi

echo
echo "############ 2. Extract real R8830L & R9410L libAirPlay.so slices ############"
R88_SO="$REPO/R8830L_ROOTFS/lge/app_rw/lib64/libAirPlay.so"
R94_SO="$REPO/../MOI3_EU_VW_R9410L_MU1941_3G0919360TG/Data/MIB3OI_CPU.CPU_2023323-1139/21/_sys_work/lge_custom/lib64/libAirPlay.so"

extract_slices() {
  local so="$1" prefix="$2"
  $PY - "$so" "$OUT/${prefix}_setup.bin" "$OUT/${prefix}_delegate.bin" <<'PY'
import sys
from elftools.elf.elffile import ELFFile

so_path, out_setup, out_del = sys.argv[1], sys.argv[2], sys.argv[3]
with open(so_path, "rb") as fh:
    elf = ELFFile(fh)
    text = elf.get_section_by_name(".text")
    dynsym = elf.get_section_by_name(".dynsym")
    tdata = text.data()
    tbase = text.header.sh_addr
    want = {
        "AirPlayReceiverSessionSetup": out_setup,
        "AirPlayReceiverSessionSetDelegate": out_del,
    }
    found = 0
    for sym in dynsym.iter_symbols():
        if sym.name in want:
            off = sym["st_value"] - tbase
            sz = sym["st_size"]
            open(want[sym.name], "wb").write(tdata[off:off + sz])
            found += 1
    assert found == 2, f"expected 2 symbols, found {found}"
PY
}

R88_SETUP=""; R88_DEL=""; R94_SETUP=""; R94_DEL=""
if [ -f "$R88_SO" ]; then
  if extract_slices "$R88_SO" r8830l; then
    R88_SETUP="$OUT/r8830l_setup.bin"
    R88_DEL="$OUT/r8830l_delegate.bin"
    ok extract_r8830l_slices "extracted Setup + SetDelegate"
  else
    no extract_r8830l_slices "extracted" "failed"
  fi
else
  echo "  note: R8830L libAirPlay.so not found -- real R8830L probe skipped"
fi

if [ -f "$R94_SO" ]; then
  if extract_slices "$R94_SO" r9410l; then
    R94_SETUP="$OUT/r9410l_setup.bin"
    R94_DEL="$OUT/r9410l_delegate.bin"
    ok extract_r9410l_slices "extracted Setup + SetDelegate"
  else
    no extract_r9410l_slices "extracted" "failed"
  fi
else
  echo "  note: R9410L libAirPlay.so not found -- real R9410L probe skipped"
fi

echo
echo "############ 3. Run host unit tests ############"
if "$HOSTBIN" "$OUT" "$R88_SETUP" "$R88_DEL" "$R94_SETUP" "$R94_DEL" >"$OUT/unit.log" 2>&1; then
  cat "$OUT/unit.log"
  SUMMARY="$(tail -1 "$OUT/unit.log")"
  ok host_unit_suite "$SUMMARY"
else
  cat "$OUT/unit.log"
  no host_unit_suite "0 failures" "$(grep 'FAIL' "$OUT/unit.log" | head -3 | tr '\n' ' ')"
fi

echo
echo "############ 4. aarch64 cross-build & ABI / seam / zero-setenv gate ############"
if sh "$SHIM/build.sh" >"$OUT/aarch64_build.log" 2>&1; then
  cat "$OUT/aarch64_build.log" | sed 's/^/  /'
  ok aarch64_shim_build "built + ABI + seams + hooks + inline icache + zero setenv"
else
  cat "$OUT/aarch64_build.log"
  no aarch64_shim_build clean "$(tail -3 "$OUT/aarch64_build.log" | tr '\n' ' ')"
fi

echo
echo "============================================================"
echo "Shim unit bench: PASS=$P FAIL=$F"
echo "============================================================"
[ "$F" -eq 0 ]
