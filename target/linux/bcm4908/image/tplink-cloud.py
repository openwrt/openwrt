#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Wrap a BCM4908 firmware image in a TP-Link Cloud container.
#
# The preamble layout (big-endian size, 16-byte salt MD5) and md5_salt
# follow firmware-utils tplink-safeloader's generate_factory_image().

import argparse
import hashlib
import struct
from pathlib import Path

PREAMBLE_SIZE = 0x14
HEADER_SIZE = 0x1000
PAYLOAD_OFFSET = PREAMBLE_SIZE + HEADER_SIZE
SIGNATURE_OFFSET = 0x130
SIGNATURE_SIZE = 0x80

MD5_SALT = bytes([
    0x7a, 0x2b, 0x15, 0xed,
    0x9b, 0x98, 0x59, 0x6d,
    0xe5, 0x04, 0xab, 0x44,
    0xac, 0x2a, 0x9f, 0x4e,
])

BOARDS = {
    "archer-a20-v1": {
        "fw_type": "Cloud",
        "support_list": (
            b"SupportList:\n"
            b"{product_name:Archer A20,product_ver:1.0.0,special_id:55530000}\n"
            b"{product_name:Archer A20,product_ver:1.0.0,special_id:45550000}\n"
            b"{product_name:Archer A20,product_ver:1.0.0,special_id:43410000}\n"
            b"{product_name:Archer A20,product_ver:1.0.0,special_id:4A500000}"
        ),
        "soft_version": (
            b"soft_ver:1.1.4 Build 20231011 rel.36819\n"
            b"fw_id:A7D60F47860DD6B33E656A83BD952DD0\n"
            b"cfg_ver:C40002.0.0V1.0.0P1\n"
        ),
    },
}


def make_partition_header(name, data_offset, next_offset, data_size):
    name_bytes = name.encode()
    if len(name_bytes) > 32:
        raise ValueError(f"partition name too long: {name}")

    return (
        name_bytes.ljust(32, b"\0")
        + struct.pack(">III", data_offset, next_offset, data_size)
    )


def make_partition_table(support_list, soft_version):
    table = bytearray()

    support_entry_offset = len(table)
    support_data_offset = support_entry_offset + 0x2C
    support_next_offset = support_data_offset + len(support_list)
    table += make_partition_header(
        "support-list",
        support_data_offset,
        support_next_offset,
        len(support_list),
    )
    table += support_list

    soft_entry_offset = len(table)
    soft_data_offset = soft_entry_offset + 0x2C
    table += make_partition_header(
        "soft-version",
        soft_data_offset,
        0,
        len(soft_version),
    )
    table += soft_version

    return bytes(table)


def build_image(board, payload, fw_type):
    support_list = board["support_list"]
    soft_version = board["soft_version"]

    table = make_partition_table(support_list, soft_version)
    payload_offset = PAYLOAD_OFFSET + len(table)
    total_len = payload_offset + len(payload)

    image = bytearray(total_len)

    image[0:4] = struct.pack(">I", total_len)
    image[PREAMBLE_SIZE:PAYLOAD_OFFSET] = b"\0" * HEADER_SIZE
    fw_type_line = f"fw-type:{fw_type}\n".encode()
    if PREAMBLE_SIZE + len(fw_type_line) > PAYLOAD_OFFSET:
        raise ValueError("fw-type line does not fit in header")
    image[PREAMBLE_SIZE:PREAMBLE_SIZE + len(fw_type_line)] = fw_type_line

    # The signature area is left zero for unsigned images; it is covered
    # by the salted MD5 below as zeros.
    image[SIGNATURE_OFFSET:SIGNATURE_OFFSET + SIGNATURE_SIZE] = (
        b"\0" * SIGNATURE_SIZE
    )

    image[PAYLOAD_OFFSET:PAYLOAD_OFFSET + len(table)] = table
    image[payload_offset:] = payload

    digest = hashlib.md5(MD5_SALT + bytes(image[PREAMBLE_SIZE:])).digest()
    image[4:20] = digest

    return bytes(image)


def main():
    parser = argparse.ArgumentParser(
        description="Wrap a BCM4908 image in a TP-Link Cloud container"
    )
    parser.add_argument("-B", "--board", required=True, choices=sorted(BOARDS))
    parser.add_argument("-i", "--input", required=True, type=Path)
    parser.add_argument("-o", "--output", required=True, type=Path)
    parser.add_argument(
        "--fw-type",
        help="override the image fw-type string (default from board profile)",
    )
    args = parser.parse_args()

    board = BOARDS[args.board]
    fw_type = args.fw_type if args.fw_type is not None else board["fw_type"]
    payload = args.input.read_bytes()
    image = build_image(board, payload, fw_type)
    args.output.write_bytes(image)


if __name__ == "__main__":
    main()
