#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Add the NETGEAR GS316EP/EPP runtime fields to a legacy uImage."""

import struct
import sys
from pathlib import Path
from zlib import crc32


def wrap(image):
    if len(image) <= 64:
        raise ValueError("empty or truncated uImage")

    magic, hcrc, _, size, _, _, dcrc = struct.unpack_from(">7I", image)
    if magic != 0x27051956 or size + 64 != len(image):
        raise ValueError("invalid uImage header or length")

    image[4:8] = bytes(4)
    if hcrc != crc32(image[:64]) or dcrc != crc32(image[64:]):
        raise ValueError("invalid uImage CRC")

    # Both checksums use an empty name field. The outer checksum
    # includes the new header CRC and is stored inverted.
    image[32:64] = bytes(32)
    struct.pack_into(">I", image, 4, crc32(image[:64]))
    checksum = crc32(image) ^ 0xffffffff

    # Both models use the same board ID and a seven-character version.
    struct.pack_into(">16sII8s", image, 32, b"GS316EP", checksum,
                     len(image), b"9.9.9.9")
    return image


if __name__ == "__main__":
    src, dst = sys.argv[1:]
    Path(dst).write_bytes(wrap(bytearray(Path(src).read_bytes())))
