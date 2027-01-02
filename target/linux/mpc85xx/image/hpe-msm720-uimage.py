#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build the HP MSM720 NAND kernel image (what HP U-Boot autoboot reads at NAND 0x100000).
Layout (load = entry = 0x2ff0000): ePAPR entry stub (hpe-msm720-stub.S, padded to 4 KiB),
DTB (padded to 60 KiB, at 0x2ff1000), OpenWrt zImage linked at 0x3000000.
Wrapped in a legacy uImage (kernel, linux, ppc, none) with ih_time = 0 (HP bootm subtracts it from the
copy length) and the HP board tail in name bytes 16..31: board 0x8302, NAND staging 0x00600000,
gunzip limit 0x00400000, stock timestamp 0x573ef1c4.
Usage: hpe-msm720-uimage.py STUB_BIN DTB ZIMAGE OUT"""
import struct, sys, zlib
stub, dtb, zimg = (open(f, 'rb').read() for f in sys.argv[1:4])
assert len(stub) < 0x1000, 'stub too big'
assert len(dtb) <= 0xf000, 'DTB too big for the embedded area'
data = stub.ljust(0x1000, b'\0') + dtb.ljust(0xf000, b'\0') + zimg
assert 0x2ff0000 + len(data) < 0x4000000, 'image runs past the stub flush range'
name = b'OpenWrt MSM720'.ljust(16, b'\0') + bytes.fromhex('83020000006000000040000057' '3ef1c4')
def hdr(hcrc):
    return struct.pack('>IIIIIIIBBBB32s', 0x27051956, hcrc, 0, len(data), 0x2ff0000, 0x2ff0000,
                       zlib.crc32(data) & 0xffffffff, 5, 7, 2, 0, name)
h = hdr(0); h = hdr(zlib.crc32(h) & 0xffffffff)
open(sys.argv[4], 'wb').write(h + data)
