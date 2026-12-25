#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Append the 40 byte trailer: magic, crc32, version[12], date[16], size."""
import struct, sys, time, os, zlib
src, dst, ver = sys.argv[1:4]
d = open(src, 'rb').read()
d += b'\0' * (-len(d) % 4)
date = time.strftime('%Y%m%d', time.gmtime(int(os.environ.get('SOURCE_DATE_EPOCH', time.time()))))
open(dst, 'wb').write(d + struct.pack('<II12s16sI', 0x18140801, zlib.crc32(d), ver.encode(), date.encode(), len(d)))
print(dst, len(d) + 40)
