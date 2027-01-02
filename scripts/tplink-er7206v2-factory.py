#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Create the factory image for the TP-Link ER7206 v2 from an OpenWrt UBI
# image. It is installed through the recovery web page of the bootloader.

import argparse
import hashlib
import struct

HEADER_LEN = 0x1040
PTN_TABLE_LEN = 0x10000
HEADER_MAGIC = (0xa5a5a5a5, 0x8f72632a, 0x040f8600,
                0x9206bb51, 0xd2b7636a, 0x5a5a5a5a)
BLOB_MAGIC = bytes.fromhex("aa55d98f04e955aa")

ERASE_SIZE = 0x20000
SLOT_SIZE = 0x2300000

SUPPORT_LIST = (
    ("2.0", "00000000", "00000000"),
    ("2.20", "00000000", "00000000"),
    ("2.30", "00000000", "00000000"),
)

PARTITION_TABLE = (
    ("BL2",             0x00000000, 0x00100000, 0x11111111),
    ("u-boot-env",      0x00100000, 0x00080000, 0x44444444),
    ("Factory",         0x00180000, 0x00200000, 0x55555555),
    ("FIP",             0x00380000, 0x00200000, 0x66666666),
    ("ubi",             0x00580000, 0x02300000, 0x77777777),
    ("ubi.b",           0x02880000, 0x02300000, 0x88888888),
    ("database",        0x04B80000, 0x01E00000, 0x88889999),
    ("support-list",    0x06980000, 0x00020000, 0x99999999),
    ("user-config",     0x069A0000, 0x00A00000, 0xAAAAAAAA),
    ("partition-table", 0x073A0000, 0x00020000, 0xAAAAAAAB),
    ("device-info",     0x073C0000, 0x00020000, 0xAAAAAAAC),
    ("device-info.b",   0x073E0000, 0x00020000, 0xAAAAAAAD),
    ("tddp",            0x07400000, 0x00020000, 0xAAAAAAAE),
    ("tddp.b",          0x07420000, 0x00020000, 0xAAAAAAAF),
    ("extra-para-ubi",  0x07440000, 0x00200000, 0xAAAAAABA),
    ("firmware-info",   0x07640000, 0x00020000, 0xAAAAAADA),
    ("firmware-info.b", 0x07660000, 0x00020000, 0xAAAAAAEA),
)


def blob(payload):
    payload = payload.encode()
    return BLOB_MAGIC + struct.pack(">II", len(payload), 0) + payload


def support_list():
    rows = ",\n".join(
        '\t\t{"model_name": "ER7206", "model_version": "%s", '
        '"special_id": "%s", "flash_version": "%s"}' % row
        for row in SUPPORT_LIST)
    return blob('{\n\t"support-list":[\n' + rows + '\n\t]\n}')


def partition_table():
    rows = ", ".join(
        '{\n\t\t\t"name":\t"%s",\n\t\t\t"base":\t"0x%08X",\n'
        '\t\t\t"size":\t"0x%08X",\n\t\t\t"attr":\t"0x%08X"\n\t\t}' % row
        for row in PARTITION_TABLE)
    return blob('{\n\t"disk-size":\t"0x08000000",\n'
                '\t"partition-table":\t[' + rows + ']\n}')


def main():
    parser = argparse.ArgumentParser(
        description="Create a TP-Link ER7206 v2 recovery image")
    parser.add_argument("ubi", help="input UBI image")
    parser.add_argument("output", help="output recovery image")
    args = parser.parse_args()

    with open(args.ubi, "rb") as f:
        ubi = f.read()

    if ubi[:4] != b"UBI#" or len(ubi) % ERASE_SIZE:
        raise SystemExit("input is not a UBI image")
    if len(ubi) > SLOT_SIZE:
        raise SystemExit("UBI image does not fit into the firmware slot")

    parts = (("ubi", ubi),
             ("support-list", support_list()),
             ("partition-table", partition_table()))

    entries = []
    offset = 0
    for name, data in parts:
        entries.append(
            '{\n\t\t\t"name":\t"%s",\n\t\t\t"base":\t"0x%08X",\n'
            '\t\t\t"size":\t"0x%08X"\n\t\t}' % (name, offset, len(data)))
        offset += len(data)

    table = ('{\n\t"up-ptn-table":\t[' + ", ".join(entries) + ']\n}').encode()
    body = table.ljust(PTN_TABLE_LEN, b"\0") + b"".join(d for _, d in parts)

    header = bytearray(HEADER_LEN)
    struct.pack_into(">6I", header, 0, *HEADER_MAGIC)
    struct.pack_into(">4I", header, 0x18, 1, 0, HEADER_LEN,
                     HEADER_LEN + len(body))
    header[0x30:0x40] = hashlib.md5(body).digest()

    with open(args.output, "wb") as f:
        f.write(header)
        f.write(body)


if __name__ == "__main__":
    main()
