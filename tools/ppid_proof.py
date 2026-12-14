#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""ppid_proof.py -- read the PPID patch facts out of the firmware dump.

Everything the shim's PPID patch assumes about the shipped binary, checked
against the dump itself so the assumption can never silently rot:

  * the pinned carplay binary is the analyzed build (md5);
  * the four patch sites hold exactly the original bytes the shim stores;
  * vaddr == file offset in the LOADs that carry the sites (the PIE
    arithmetic behind "runtime address = load base + vaddr");
  * there is a LOAD at file offset 0 with vaddr 0 (that mapping's start IS
    the load base the shim parses out of /proc/self/maps);
  * the pages' original protections are what the shim restores: the string
    sites sit in a read-only segment, the instruction site in a
    read+execute segment.

Usage: python3 tools/ppid_proof.py <R8830L_ROOTFS>
Exit 0 iff every fact holds.  Bench only; nothing is written.
"""
import hashlib
import os
import struct
import sys

CARPLAY_REL = "lge/app_rw/smartlink/carplay/carplay"
CARPLAY_MD5 = "94f9a2d02325e98255a281ddd289037a"

# the shim's site table (src/shim/mib3ppid.c); asserted, not trusted
SITES = [
    (0x2C8CA0, b"0791ddfb5eb64816", "the 59-61 selector string"),
    (0x2C8CB8, b"b096bb8f6e334a29", "the 65-69 selector string"),
    (0x2C8CD0, b"e7c390b2" + b"\x00" * 8, "the default string + padding"),
    (0x25BB8C, b"\x82\x01\x80\x52", "movz w2,#0xc (the length-12 default)"),
]
PT_LOAD, PF_X, PF_W, PF_R = 1, 1, 2, 4


def fail(msg):
    print("PROOF FAIL %s" % msg)
    sys.exit(1)


def main(root):
    path = os.path.join(root, CARPLAY_REL)
    try:
        blob = open(path, "rb").read()
    except OSError as e:
        fail("cannot read %s: %s" % (path, e))

    # 1. the analyzed build
    got = hashlib.md5(blob).hexdigest()
    if got != CARPLAY_MD5:
        fail("carplay md5 %s != %s (a different train or build)" % (got, CARPLAY_MD5))
    print("PROBE OK   carplay md5 %s" % got)

    # 2. the four sites hold the originals the shim stores
    for vaddr, want, what in SITES:
        found = blob[vaddr:vaddr + len(want)]
        if found != want:
            fail("site at 0x%x holds %r, expected %r (%s)"
                 % (vaddr, found, want, what))
        print("PROBE OK   site 0x%-8x %s" % (vaddr, what))

    # 3. the segment arithmetic: vaddr == offset in the carrying LOADs,
    #    and the protections match what the patch restores -- this binary
    #    packs .text and .rodata into ONE R E LOAD, so every patch page is
    #    r-xp in the live process and the shim restores both to read+execute
    if blob[:4] != b"\x7fELF" or blob[4] != 2 or blob[5] != 1:
        fail("not an ELF64 little-endian binary")
    e_phoff = struct.unpack_from("<Q", blob, 0x20)[0]
    e_phentsize = struct.unpack_from("<H", blob, 0x36)[0]
    e_phnum = struct.unpack_from("<H", blob, 0x38)[0]
    loads = []
    for i in range(e_phnum):
        ph = blob[e_phoff + i * e_phentsize:e_phoff + (i + 1) * e_phentsize]
        p_type, p_flags = struct.unpack_from("<II", ph, 0)
        p_offset, p_vaddr = struct.unpack_from("<QQ", ph, 8)
        p_filesz = struct.unpack_from("<Q", ph, 32)[0]
        if p_type == PT_LOAD:
            loads.append((p_offset, p_vaddr, p_filesz, p_flags))

    def segment_of(vaddr):
        for off, va, sz, fl in loads:
            if va <= vaddr < va + sz:
                return off, va, sz, fl
        return None

    for vaddr, _want, what in SITES:
        seg = segment_of(vaddr)
        if not seg:
            fail("no LOAD contains the site at 0x%x" % vaddr)
        off, va, sz, fl = seg
        if off != va:
            fail("site 0x%x: file offset 0x%x != vaddr 0x%x -- the "
                 "load-base arithmetic breaks" % (vaddr, off, va))
        if fl != (PF_R | PF_X):
            fail("site 0x%x sits in flags 0x%x, expected R|X (0x%x) -- the "
                 "restore protection the shim passes is wrong"
                 % (vaddr, fl, PF_R | PF_X))
    print("PROBE OK   all sites: vaddr == offset, segment is R|X (one RX LOAD)")

    # 4. a LOAD at offset 0 vaddr 0: the /proc/self/maps line the shim picks
    zero = [l for l in loads if l[0] == 0 and l[1] == 0]
    if not zero:
        fail("no LOAD at file offset 0 with vaddr 0 -- the offset-0 mapping "
             "is not the load base")
    print("PROBE OK   LOAD at offset 0 / vaddr 0 (the offset-0 maps line IS the base)")

    print("PROOF RESULT: ALL PASS")
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print(__doc__)
        sys.exit(2)
    sys.exit(main(sys.argv[1]))
