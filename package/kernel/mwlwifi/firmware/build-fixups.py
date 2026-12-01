#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build local 88W8864 RAM-image fixups. Standard library only; no router I/O."""
import argparse
import hashlib
import json
from pathlib import Path
import shlex
import struct
import subprocess
import tempfile

PIN = 'ce99d44001b25de01826fb25881e3ca768afcfae1ec947e8e7c874ab037dfc08'
START, LIMIT = 0x2fc30, 0x3fe6c


def crc_be(data):
    crc = 0
    for byte in data:
        crc ^= byte << 24
        for _ in range(8):
            crc = ((crc << 1) & 0xffffffff) ^ (0x04c11db7 if crc & 0x80000000 else 0)
    return crc


def records(blob):
    result, offset = [], 0
    while offset + 16 <= len(blob):
        head = blob[offset:offset + 16]
        cmd, addr, size = struct.unpack('<III', head[:12])
        offset += 16
        if cmd == 4:
            if size or offset != len(blob):
                raise ValueError('invalid terminal record')
            return result, head
        if cmd != 1 or size < 4 or crc_be(head[:12]) != int.from_bytes(head[12:], 'big'):
            raise ValueError('invalid data record/header CRC')
        payload = blob[offset:offset + size]
        if len(payload) != size or crc_be(payload[:-4]) != int.from_bytes(payload[-4:], 'big'):
            raise ValueError('invalid payload CRC')
        result.append((addr, payload[:-4]))
        offset += size
    raise ValueError('missing terminal record')


def reconstruct(parts):
    result = bytearray()
    for addr, payload in parts:
        if addr != len(result):
            raise ValueError('non-contiguous 8864 image')
        result.extend(payload)
    return result


def encode(parts, terminal):
    result = bytearray()
    for addr, data in parts:
        head = struct.pack('<III', 1, addr, len(data) + 4)
        result += head + crc_be(head).to_bytes(4, 'big')
        result += data + crc_be(data).to_bytes(4, 'big')
    return bytes(result) + terminal


def branch(address, target, link=True):
    delta = target - address - 4
    if delta & 1 or not -(1 << 24) <= delta < (1 << 24):
        raise ValueError('Thumb branch out of range')
    s, i1, i2 = (delta >> 24) & 1, (delta >> 23) & 1, (delta >> 22) & 1
    j1, j2 = 1 ^ i1 ^ s, 1 ^ i2 ^ s
    return struct.pack('<HH', 0xf000 | s << 10 | (delta >> 12) & 1023,
                       (0xd000 if link else 0x9000) | j1 << 13 | j2 << 11 | (delta >> 1) & 2047)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--beacon-rates', action='store_true')
    parser.add_argument('--beacon-only', action='store_true', help='omit the CSA fix (requires --beacon-rates)')
    parser.add_argument('--cc', required=True)
    parser.add_argument('--objcopy', required=True)
    parser.add_argument('--nm', required=True)
    parser.add_argument('input', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    if args.beacon_only and not args.beacon_rates:
        parser.error("--beacon-only requires --beacon-rates")
    blob = args.input.read_bytes()
    if hashlib.sha256(blob).hexdigest() != PIN:
        raise SystemExit('Refusing to modify unknown 88W8864 firmware (requires original 7.2.9.27)')
    parts, terminal = records(blob)
    image = reconstruct(parts)
    if len(parts) != 225 or len(image) != 114272 or encode(parts, terminal) != blob:
        raise SystemExit('Unexpected record layout')
    root = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory() as temp:
        elf, binary = Path(temp) / 'fixups.elf', Path(temp) / 'fixups.bin'
        extra = ['-Wl,--undefined=beacon_patch', str(root / 'beacon-hook.S')] if args.beacon_rates else []
        subprocess.run(shlex.split(args.cc) + [
            '-Os', '-mthumb', '-mcpu=cortex-r4', '-mfloat-abi=soft',
            '-ffreestanding', '-fno-builtin', '-ffunction-sections', '-fdata-sections',
            '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
            '-nostdlib', '-static', '-no-pie', '-Wl,--build-id=none',
            '-Wl,--gc-sections', '-Wl,--entry=' + ('beacon_patch' if args.beacon_only else 'csa_patch'),
            *([] if args.beacon_only else ['-Wl,--undefined=csa_patch']),
            '-Wl,-T,' + str(root / 'linker.ld'), str(root / 'fixups.c'),
            '-o', str(elf)] + extra, check=True)
        symbols = {}
        for line in subprocess.check_output(shlex.split(args.nm) + [str(elf)], text=True).splitlines():
            fields = line.split()
            if len(fields) == 3:
                symbols[fields[2]] = int(fields[0], 16)
        subprocess.run(shlex.split(args.objcopy) + ['-O', 'binary', '--only-section=.text', str(elf), str(binary)], check=True)
        code = binary.read_bytes()
    end = (START + len(code) + 7) & ~7
    # Original startup places heap/stack allocation after low-memory BSS.
    # Include the highest of the four original startup allocation pointers.
    allocation_span = 0xcb0
    if end + allocation_span >= LIMIT or (not args.beacon_only and symbols.get('csa_patch') != START):
        raise SystemExit('Unexpected helper placement / insufficient allocator space')
    if image[0x9624:0x9628] != branch(0x9624, 0x955e):
        raise SystemExit('Unexpected CSA hook')
    modified = image + bytes(end - len(image))
    modified[START:START + len(code)] = code
    if not args.beacon_only:
        modified[0x9624:0x9628] = branch(0x9624, symbols['csa_patch'])
    if args.beacon_rates:
        if image[0x9406:0x9410] != bytes.fromhex('a86202f027f985f82b00'):
            raise SystemExit('Unexpected beacon hook')
        modified[0x9406:0x9410] = branch(0x9406, symbols['beacon_patch'], link=False) + bytes.fromhex('00bf') * 3
    struct.pack_into('<I', modified, 0x470, end)
    new_parts = [(addr, modified[addr:addr + len(data)]) for addr, data in parts]
    for addr in range(len(image), end, 508):
        new_parts.append((addr, modified[addr:min(addr + 508, end)]))
    output = encode(new_parts, terminal)
    verified, _ = records(output)
    if reconstruct(verified) != modified:
        raise SystemExit('Output verification failed')
    args.output.write_bytes(output)
    report = dict(base_sha256=PIN, output_sha256=hashlib.sha256(output).hexdigest(),
                  helper_bytes=len(code), heap_base=hex(end), symbols=symbols,
                  records=len(verified), fixups=([] if args.beacon_only else ['csa-vht']) + (['beacon-basic-rates'] if args.beacon_rates else []))
    args.output.with_suffix('.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report))


if __name__ == '__main__':
    main()
