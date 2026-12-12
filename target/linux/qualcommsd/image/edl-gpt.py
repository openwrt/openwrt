#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Generate the GPT images for the EDL installer from a layout file.

usage: edl-gpt.py <layout> <disk-sectors> <out-dir>

Outputs, for a disk of 512 byte sectors:
  gpt_primary.bin  34 sectors for LBA 0..33: protective MBR, header, entries
  gpt_backup.bin   33 sectors for LBA <disk-sectors>-33..-1: entries, header

Layout file, one item per line, '#' starts a comment:
  disk-guid <guid>      GUID of the disk
  entries <n>           number of entries in the array (default 128, max 128)
  <index> <name> <first-lba> <sectors> <type-guid> <attributes>
                        partition entry; index is 1-based, attributes is the
                        64-bit attribute field in hex

The partition GUIDs are derived from the disk GUID and the partition name, so
the output is reproducible. The layout is checked for duplicate indexes and
names, empty or overlapping partitions and partitions outside of the usable
range.
"""

import os
import struct
import sys
import uuid
import zlib

SECTOR = 512
ENTRY_SIZE = 128
HEADER_SIZE = 92
ARRAY_SECTORS = 32                      # space reserved for 128 entries
MAX_ENTRIES = ARRAY_SECTORS * SECTOR // ENTRY_SIZE
FIRST_USABLE = 2 + ARRAY_SECTORS        # protective MBR, header, array
NAME_CHARS = 36                         # UTF-16 code units in an entry


class LayoutError(Exception):
    pass


def parse_layout(path):
    disk_guid = None
    entries = MAX_ENTRIES
    parts = []

    with open(path) as f:
        lines = f.readlines()

    for num, line in enumerate(lines, 1):
        fields = line.split('#')[0].split()
        if not fields:
            continue
        where = '%s:%d' % (path, num)
        try:
            if fields[0] == 'disk-guid' and len(fields) == 2:
                disk_guid = uuid.UUID(fields[1])
            elif fields[0] == 'entries' and len(fields) == 2:
                entries = int(fields[1])
            elif len(fields) == 6:
                parts.append({
                    'index': int(fields[0]),
                    'name': fields[1],
                    'first': int(fields[2]),
                    'sectors': int(fields[3]),
                    'type': uuid.UUID(fields[4]),
                    'attr': int(fields[5], 16),
                    'where': where,
                })
            else:
                raise LayoutError('%s: cannot parse "%s"' % (where, line.strip()))
        except ValueError as e:
            raise LayoutError('%s: %s' % (where, e))

    if disk_guid is None:
        raise LayoutError('%s: no disk-guid' % path)
    if not 1 <= entries <= MAX_ENTRIES:
        raise LayoutError('%s: entries must be 1..%d' % (path, MAX_ENTRIES))
    return disk_guid, entries, parts


def check_layout(parts, entries, last_usable):
    indexes = {}
    names = {}

    for p in parts:
        where, name = p['where'], p['name']
        if not 1 <= p['index'] <= entries:
            raise LayoutError('%s: %s: index %d not in 1..%d' %
                              (where, name, p['index'], entries))
        if p['index'] in indexes:
            raise LayoutError('%s: %s: index %d already used by %s' %
                              (where, name, p['index'], indexes[p['index']]))
        if name in names:
            raise LayoutError('%s: duplicate partition name %s' % (where, name))
        if len(name) > NAME_CHARS:
            raise LayoutError('%s: %s: name longer than %d characters' %
                              (where, name, NAME_CHARS))
        if p['sectors'] < 1:
            raise LayoutError('%s: %s: empty partition' % (where, name))
        if p['first'] < FIRST_USABLE or p['first'] + p['sectors'] - 1 > last_usable:
            raise LayoutError('%s: %s: LBA %d..%d is outside of the usable range %d..%d' %
                              (where, name, p['first'], p['first'] + p['sectors'] - 1,
                               FIRST_USABLE, last_usable))
        if not 0 <= p['attr'] < 1 << 64:
            raise LayoutError('%s: %s: attributes do not fit in 64 bits' % (where, name))
        indexes[p['index']] = name
        names[name] = p['index']

    ordered = sorted(parts, key=lambda p: p['first'])
    for prev, cur in zip(ordered, ordered[1:]):
        if cur['first'] <= prev['first'] + prev['sectors'] - 1:
            raise LayoutError('%s: %s overlaps %s' % (cur['where'], cur['name'], prev['name']))


def build(disk_guid, entries, parts, disk):
    last_usable = disk - 34
    check_layout(parts, entries, last_usable)

    array = bytearray(ARRAY_SECTORS * SECTOR)
    for p in parts:
        entry = struct.pack('<16s16sQQQ72s', p['type'].bytes_le,
                            uuid.uuid5(disk_guid, p['name']).bytes_le,
                            p['first'], p['first'] + p['sectors'] - 1, p['attr'],
                            p['name'].encode('utf-16le'))
        array[(p['index'] - 1) * ENTRY_SIZE:p['index'] * ENTRY_SIZE] = entry
    array_crc = zlib.crc32(bytes(array[:entries * ENTRY_SIZE]))

    def header(this, other, entry_lba):
        h = bytearray(struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x10000, HEADER_SIZE,
                                  0, 0, this, other, FIRST_USABLE, last_usable,
                                  disk_guid.bytes_le, entry_lba, entries, ENTRY_SIZE,
                                  array_crc))
        struct.pack_into('<I', h, 16, zlib.crc32(bytes(h)))
        return bytes(h).ljust(SECTOR, b'\0')

    # protective MBR with the CHS and size values of the stock tables
    mbr = bytearray(SECTOR)
    mbr[446:462] = struct.pack('<B3sB3sII', 0, b'\x00\x01\x00', 0xee, b'\xff\xff\xff',
                               1, 0xffffffff)
    mbr[510:512] = b'\x55\xaa'

    primary = bytes(mbr) + header(1, disk - 1, 2) + bytes(array)
    backup = bytes(array) + header(disk - 1, 1, disk - 33)
    return primary, backup


def main():
    if len(sys.argv) != 4:
        sys.exit('usage: edl-gpt.py <layout> <disk-sectors> <out-dir>')
    layout, out = sys.argv[1], sys.argv[3]

    try:
        disk = int(sys.argv[2])
        if disk < 2 * FIRST_USABLE + 1:
            raise LayoutError('disk of %d sectors is too small' % disk)
        disk_guid, entries, parts = parse_layout(layout)
        primary, backup = build(disk_guid, entries, parts, disk)
    except (OSError, ValueError, LayoutError) as e:
        sys.exit('edl-gpt.py: %s' % e)

    os.makedirs(out, exist_ok=True)
    for name, data in (('gpt_primary.bin', primary), ('gpt_backup.bin', backup)):
        path = os.path.join(out, name)
        with open(path, 'wb') as f:
            f.write(data)
        os.chmod(path, 0o644)


if __name__ == '__main__':
    main()
