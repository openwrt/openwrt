#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Wrap a sysupgrade tar archive for the EnGenius ECW516L stock updater."""

import argparse
import datetime
import hashlib
import os
from pathlib import Path
import re
import struct


def wrap(payload, version, date):
    magic = 0x12345678
    header = bytearray(143)
    version_parts = re.match(r"^(\d+)\.(\d+)\.(\d+)", version)
    if version_parts:
        major, minor, patch = map(int, version_parts.groups())
    else:
        # Snapshots have no numeric release version.
        major, minor, patch = date.year % 100, date.month, date.day
    try:
        digest = hashlib.md5(payload, usedforsecurity=False).digest()
    except TypeError:
        # Python 3.8 does not support usedforsecurity.
        digest = hashlib.md5(payload).digest()
    struct.pack_into(
        ">III16sIII16s", header, 0, 0, 0x101, 0x13A,
        version.encode("ascii"), 0, len(payload), 0,
        digest,
    )
    struct.pack_into(
        ">I8sIIIIIIII7s", header, 92, magic, b"all", major, minor, patch,
        int(date.strftime("%y%m%d")), 0, 0, 0, 7, b"ECW516L",
    )
    struct.pack_into(">I", header, 88, sum(header))

    encoded = bytearray(len(payload))
    for index in range(8):
        mask = (magic >> index) & 0xFF
        table = bytes(value ^ mask for value in range(256))
        encoded[index::8] = payload[index::8].translate(table)
    struct.pack_into(">I", header, 36, sum(encoded) & 0xFFFFFFFF)
    return header + encoded


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--version", required=True)
    args = parser.parse_args()

    epoch = os.environ.get("SOURCE_DATE_EPOCH")
    date = (datetime.datetime.fromtimestamp(int(epoch), datetime.timezone.utc)
            if epoch else datetime.datetime.now(datetime.timezone.utc))
    payload = args.input.read_bytes()
    if payload[257:262] != b"ustar":
        parser.error("expected a sysupgrade tar archive")
    args.output.write_bytes(wrap(payload, args.version, date))


if __name__ == "__main__":
    main()
