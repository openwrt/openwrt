#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build an Android Boot Image Header v0 from a kernel Image."""

import argparse
import hashlib
import struct
import sys

BOOT_MAGIC = b'ANDROID!'


def pad(data, page_size):
    return data + b'\x00' * (-len(data) % page_size)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--kernel', required=True)
    ap.add_argument('--pagesize', type=int, default=2048)
    ap.add_argument('--base', type=lambda x: int(x, 0), default=0x10000000)
    ap.add_argument('--cmdline', default='')
    ap.add_argument('-o', '--output', required=True)
    args = ap.parse_args()

    with open(args.kernel, 'rb') as f:
        kernel = f.read()

    cmdline = args.cmdline.encode()
    # v0 header id: sha1(kernel, kernel_size, initrd_size, ...) with zero sizes
    sha = hashlib.sha1()
    sha.update(kernel)
    sha.update(struct.pack('<I', len(kernel)))
    sha.update(struct.pack('<I', 0))
    sha.update(struct.pack('<I', 0))
    img_id = sha.digest().ljust(32, b'\x00')

    header = struct.pack(
        '<8s10I16s512s32s1024s',
        BOOT_MAGIC,
        len(kernel),
        args.base + 0x00008000,   # kernel_addr
        0,                        # ramdisk_size
        args.base + 0x01000000,   # ramdisk_addr
        0,                        # second_size
        args.base + 0x00f00000,   # second_addr
        args.base + 0x00000100,   # tags_addr
        args.pagesize,
        0,                        # header_version
        0,                        # os_version
        b'',                      # name
        cmdline[:512],
        img_id,
        cmdline[512:1536],
    )

    with open(args.output, 'wb') as out:
        out.write(pad(header, args.pagesize))
        out.write(pad(kernel, args.pagesize))


if __name__ == '__main__':
    sys.exit(main())
