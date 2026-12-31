#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Cross-build mib3shim.so for the LG MIB3 unit (aarch64).
#
# Links the unit's own libc/libdl when R8830L_ROOTFS is present, else generated
# stubs -- linking reads only SONAME and version nodes, so both give the same
# .so. dlsym is guaranteed available either way.
set -e
CC=/opt/homebrew/opt/llvm/bin/clang
LLD=/opt/homebrew/opt/lld/bin/ld.lld
READELF=/opt/homebrew/opt/llvm/bin/llvm-readelf
# Resolve both paths to ABSOLUTE before cd: $0 is relative.
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
BIN="$REPO/bin"
mkdir -p "$BIN"
cd "$HERE" || exit 1

MD5SUM() { if command -v md5sum >/dev/null 2>&1; then md5sum "$1" | awk '{print $1}'; else md5 -q "$1"; fi; }

if [ -f "$REPO/R8830L_ROOTFS/lib64/libc.so.6" ]; then
  LIBC="$REPO/R8830L_ROOTFS/lib64/libc.so.6"
  LIBDL="$(ls "$REPO"/R8830L_ROOTFS/lib64/libdl-*.so 2>/dev/null | head -n1)"
else
  sh "$REPO/tools/mk_linkstubs.sh"
  LIBC="$REPO/tests/build/linkstubs/libc.so.6"
  LIBDL="$REPO/tests/build/linkstubs/libdl.so.2"
fi
echo "linking against: $LIBC  $LIBDL"

SRCS="shim_log.c shim_config.c shim_cf.c shim_advert.c shim_commands.c \
      shim_control.c shim_delivery.c shim_crypto.c shim_receiver.c \
      shim_events.c shim_navtext_glue.c mib3navtext.c mib3ppid.c"

$CC --target=aarch64-linux-gnu -O2 -fPIC -fvisibility=default -nostdlib \
    -fno-builtin-calloc -Wall -Wextra -Wno-unused-parameter \
    --ld-path="$LLD" -shared -o "$BIN/mib3shim.so" $SRCS "$LIBC" "$LIBDL"
echo "built $BIN/mib3shim.so ($(wc -c < "$BIN/mib3shim.so") bytes)"

ABI_REPO="$REPO"; . "$REPO/tools/abi_check.sh"
abi_check "$BIN/mib3shim.so" libc.so.6 libdl.so.2

for _s in AirPlayInfoArrayAddScreenDisplay AirPlayReceiverSessionSetup AirPlayCopyServerInfo AirPlayReceiverSessionSetDelegate AirPlayReceiverSessionSetNightMode; do
  $READELF --dyn-syms "$BIN/mib3shim.so" | grep -q "GLOBAL.* $_s\$" || { echo "MISSING SEAM: $_s"; exit 1; }
done
echo "exported seams: ok"

# The nav-text gate's three hooks.  They are not seams: they are libc call slots
# inside the carplay executable, patched by the HOOKS table in
# src/inject/inject_shim.py.  If one of them goes missing the injector installs
# two of three and the gate never sees a record, so the build fails here
# instead.
for _s in mib3_nt_connect mib3_nt_send mib3_nt_close; do
  $READELF --dyn-syms "$BIN/mib3shim.so" | grep -q "GLOBAL.* $_s\$" || { echo "MISSING HOOK: $_s"; exit 1; }
done
echo "exported hooks: ok"
# An exported plain connect/send/close would be found by RTLD_DEFAULT, and the
# shim's own helper socket would then call the gate, recursively.  Refuse it.
for _s in connect send close; do
  if $READELF --dyn-syms "$BIN/mib3shim.so" | grep -q "GLOBAL.* $_s\$"; then
    echo "REFUSING: the shim must NOT export $_s (RTLD_DEFAULT would find it)"; exit 1
  fi
done
echo "no bare libc exports: ok"

# The PPID patch flushes the instruction cache with __builtin___clear_cache,
# which on aarch64 must lower to inline cache instructions.  If a toolchain
# ever lowers it to a libcall, an undefined __clear_cache would appear here
# and the -nostdlib shim would fail to load on the unit.
if $READELF --dyn-syms "$BIN/mib3shim.so" | grep -q "__clear_cache"; then
  echo "REFUSING: __builtin___clear_cache emitted a libcall (__clear_cache)"; exit 1
fi
echo "icache flush is inline: ok"

if $READELF --dyn-syms "$BIN/mib3shim.so" | grep -q " setenv@"; then
  echo "REFUSING: mib3shim.so imports thread-unsafe setenv()"; exit 1
fi
echo "zero setenv imports: ok"

_g=$(MD5SUM "$BIN/mib3shim.so"); _p="$(sed -n 's/^SHIM_PIN=//p' "$REPO/up.sh" | head -n1)"
if [ "$_g" = "$_p" ]; then echo "pin: $_g  matches up.sh"; else echo "pin: $_g  up.sh pins $_p"; fi

# The out-of-process decode host belonged to Path A and is not built.
