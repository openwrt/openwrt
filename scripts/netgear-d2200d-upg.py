#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build firmware images for the NETGEAR D2200D.

The container format is Westell-origin, as used by the stock NETGEAR D2200D
bootloader.

Flash layout (16 MiB SPI NOR, erase block 64 KiB):
  0x000000-0x02ffff  bootloader (system header at 0x02ffe8, vector at 0x02fe74)
  0x030000-0x11ffff  ffs
  0x120000-0x2fffff  reserved (read-only in DTS; never an overlay source)
  0x300000-0x5fffff  kernel/application container start
  0x600000-0xfeffff  rootfs partition (0x9f0000 bytes; parser endpoint)
  0xff0000-0xffffff  reserved final 64 KiB erase block; container tail
                     up to 0xfffffb must stay erased (0xff), stock update
                     vector at 0xfffffc-0xffffffff

The application container is 0xcffffc bytes:
  +0x000000  0xd0-byte FLASH_UPGRADE_HDR
  +0x0000d0  0xa4-byte FLASH_IMAGE_HDR (A_MainApp)
  +0x000174  main image slot:
              loader section: 12-byte header (load/entry/size) + LZMA stream
              that the bootloader inflates as its application, zero padded to
              0x4000; then the kernel section: 12-byte header + LZMA stream
              that the loader itself inflates.  The slot is rounded up so the
              rootfs header lands on an erase block.
  main end   0xa4-byte FLASH_IMAGE_HDR (A_ROOTFS)
  next block squashfs image, 0xff padded to the container end

The rootfs tail is padded with the erased-NOR value 0xff, never zeroes:
mtdsplit's squashfs-split starts rootfs_data in that padding and JFFS2
refuses a filesystem filled with zero bytes.  The final 64 KiB erase block
of flash (0xff0000-0xffffff) is reserved: parser_netgear_d2200d excludes it from
the rootfs and rootfs_data partitions, while the firmware partition still
covers it so sysupgrade preserves the stock update vector at 0xfffffc.
In the container (which ends 4 bytes before the vector) this is the last
0xfffc bytes at offsets 0xcf0000..0xcffffb, all 0xff.

The bootloader never runs the kernel directly.  It inflates its application by
exactly ten times the stream size, which is far too small a budget for a kernel
stream, and it does so through an undocumented contract (see legacy_stream()).
The first-stage loader is small enough to fit that budget and reads the kernel
out of the memory-mapped flash window instead.

The kernel slot length is dynamic: main slot = rootfs header offset - 0x174,
and the rootfs header sits on the first erase block boundary after the
compressed kernel.  The 0x2ffde8/0x300000 split of the stock images is simply
this rule applied to a kernel that ends at 0x2fff5c.

The factory image is exactly the container (stock web UI writes it at
vector_address - container_size and writes the pointer itself).
The Netgear bootloader reads the 32-bit update vector from the last 4 bytes
of flash (0xfffffc), validates it as an application address inside flash, and
refuses to boot if it is missing or invalid.  The sysupgrade image carries
the container bytes through the rootfs_data erase block start plus the
deadc0de marker (plus fwtool metadata).  The reserved final 64 KiB block and
the 4-byte update vector at the end of the flash partition are written by
platform_do_upgrade after the marker-bearing payload.  This keeps the
uploaded sysupgrade image compact, preserves the exact flash layout, and
lets mtd -j splice sysupgrade.tgz at the marker.

Building an image requires the in-tree OpenWrt 7z host tool, passed
explicitly by target/linux/bmips/image/Makefile:
  NETGEAR_UPG_7Z   staging_dir/host/bin/7zr (tools/7z)
No PATH lookup or on-the-fly compiler invocation is used, so ImageBuilder
works without a host compiler and builds remain reproducible.

Checksums are the one's complement of standard zlib CRC-32 (no final XOR),
matching the stock Netgear/Westell code.
"""

import argparse
import datetime
import lzma
import os
import struct
import subprocess
import sys
import tempfile
import zlib

FLASH_BASE = 0x300000
FLASH_MAPPED_BASE = 0xB8000000
CONTAINER_SIZE = 0xCFFFFC
# uiImageLength in the top-level FLASH_UPGRADE_HDR covers the whole container,
# not just the bytes after the header.  Stock CheckMultiImages computes the
# image CRC from 0xd0 through imageLength - 1.
TOP_IMAGE_LENGTH = CONTAINER_SIZE
SYS_UPGRADE_SIZE = 0xD00000
CONTAINER_START_ADDR = FLASH_MAPPED_BASE + FLASH_BASE  # 0xb8300000
VECTOR_FLASH_OFFSET = 0xFFFFFC  # byte offset in flash

TOP_HDR_SIZE = 0xD0
TOP_HDR_CRC_LEN = 0xCC
IMAGE_HDR_SIZE = 0xA4
IMAGE_HDR_CRC_LEN = 0xA0

MAIN_HDR_OFF = TOP_HDR_SIZE
MAIN_PAYLOAD_OFF = MAIN_HDR_OFF + IMAGE_HDR_SIZE
ERASE_BLOCK = 0x10000

assert MAIN_PAYLOAD_OFF == 0x174
assert VECTOR_FLASH_OFFSET == FLASH_BASE + CONTAINER_SIZE
assert SYS_UPGRADE_SIZE == CONTAINER_SIZE + 4

# The last 64 KiB erase block of the 16 MiB flash holds the stock update
# vector at 0xfffffc and is reserved out of the rootfs/rootfs_data mtd
# partitions by parser_netgear_d2200d.  It stays part of the firmware partition.
RESERVED_TAIL_FLASH_OFFSET = FLASH_BASE + SYS_UPGRADE_SIZE - ERASE_BLOCK
RESERVED_TAIL_CONTAINER_OFFSET = RESERVED_TAIL_FLASH_OFFSET - FLASH_BASE
RESERVED_TAIL_CONTAINER_SIZE = CONTAINER_SIZE - RESERVED_TAIL_CONTAINER_OFFSET
assert RESERVED_TAIL_CONTAINER_OFFSET == 0xCF0000
assert RESERVED_TAIL_CONTAINER_SIZE == 0xFFFC
assert RESERVED_TAIL_FLASH_OFFSET + ERASE_BLOCK == FLASH_BASE + SYS_UPGRADE_SIZE

JFFS2_EOF = b"\xde\xad\xc0\xde"


def align_up(value: int, align: int = ERASE_BLOCK) -> int:
    return (value + align - 1) // align * align


def layout(kernel_payload: int):
    """Place the rootfs header after the kernel, on an erase block boundary.

    The kernel slot length is not fixed: it grows with the kernel and the
    rootfs moves up accordingly.  Only the rootfs header offset has to stay
    erase block aligned so the parser can hand out an mtd partition the
    writer may erase, and the rootfs has to end at the container end.

    Returns (main_length, rootfs_hdr_off, rootfs_payload_off, rootfs_length).
    """
    rootfs_payload_off = align_up(MAIN_PAYLOAD_OFF + kernel_payload + IMAGE_HDR_SIZE)
    rootfs_hdr_off = rootfs_payload_off - IMAGE_HDR_SIZE
    main_length = rootfs_hdr_off - MAIN_PAYLOAD_OFF
    rootfs_length = CONTAINER_SIZE - rootfs_payload_off
    if main_length < kernel_payload:
        raise SystemExit("container too small for the kernel")
    if rootfs_length <= 0:
        raise SystemExit("kernel too large: no room left for the rootfs")
    return main_length, rootfs_hdr_off, rootfs_payload_off, rootfs_length


def crc32_upg(data: bytes) -> int:
    return (~zlib.crc32(data)) & 0xFFFFFFFF


def fixed_str(value: str, length: int) -> bytes:
    raw = value.encode("utf-8")
    return raw[: length - 1].ljust(length, b"\0")


def build_image_hdr(app_type: str, version: str, date: str,
                    description: str, new_name: str,
                    load_addr: int, image_length: int,
                    inflated_length: int = 0) -> bytes:
    hdr = struct.pack(">HH", 1, IMAGE_HDR_SIZE)
    hdr += fixed_str(app_type, 16)
    hdr += fixed_str(version, 16)
    hdr += fixed_str(date, 32)
    hdr += fixed_str(description, 40)
    hdr += fixed_str(new_name, 40)
    hdr += struct.pack(">III", load_addr, image_length, inflated_length)
    assert len(hdr) == IMAGE_HDR_CRC_LEN
    hdr += struct.pack(">I", crc32_upg(hdr))
    assert len(hdr) == IMAGE_HDR_SIZE
    return hdr


# The bootloader's application header parser (file offset 0x8c8c) reads exactly
# 5 header bytes -- one properties byte and a 4-byte dictionary size -- and
# hands everything after them to LzmaDecode() with outSize = in_size * 10.
#
# Its decoder contract is:
#   * LzmaDecode() returns LZMA_RESULT_OK (0),
#   * it consumes every byte of the input stream, and
#   * it fills the output bound exactly.
# The decoder has no end-marker handling: if it needs another input bit after
# the input is exhausted, RC_TEST returns LZMA_RESULT_DATA_ERROR.  The build
# only round-trips this stream through liblzma (see _inflates_to()), which is
# more permissive than the bootloader's decoder; liblzma's encoder output is
# not accepted by the bootloader.
LZMA_HDR_SIZE = 5
LZMA_PROPS = 0x5D
LZMA_DICT = 1 << 23
STREAM_PREFIX = bytes([LZMA_PROPS]) + struct.pack("<I", LZMA_DICT)
LZMA_FILTERS = [{"id": lzma.FILTER_LZMA1, "dict_size": LZMA_DICT,
                 "lc": 3, "lp": 0, "pb": 2}]

# The application the bootloader runs is a small loader that reads the kernel
# section out of flash, so the kernel's own stream format is up to that loader
# (it wants a standard 13-byte LZMA_ALONE header).  The kernel section starts
# on a fixed alignment inside the main slot, which is what the loader's
# KERNEL_FLASH_ADDR is derived from.
KERNEL_ALIGN = 0x4000
STUB_LOAD_ADDR = 0x00B00000
STUB_ENTRY = 0x80B00000
# Loader staging area: STAGE_ADDR (0x80c00000) up to LZMA_TEXT_START (0x81000000).
STAGE_SIZE = 0x400000


def _inflates_to(data: bytes, body: bytes, outlen: int) -> bool:
    dec = lzma.LZMADecompressor(format=lzma.FORMAT_RAW, filters=LZMA_FILTERS)
    try:
        out = dec.decompress(body, max_length=outlen)
    except lzma.LZMAError:
        return False
    return len(out) == outlen and out == data[:outlen]


# 7-Zip's LZMA encoder is required for the stub stream: its size-bounded body
# (the packed stream of a .7z archive, without an end marker) is what the
# Broadcom/CodeReal decoder in the stock bootloader accepts.  liblzma produces
# a different body and its output has repeatedly been rejected by the CFE
# wrapper; never replace this encoder with liblzma.
def _seven_zip_body(data: bytes) -> bytes:
    seven_zip = os.environ.get("NETGEAR_UPG_7Z")
    if not seven_zip:
        raise SystemExit(
            "netgear-d2200d-upg: set NETGEAR_UPG_7Z to the in-tree 7zr host tool")
    with tempfile.TemporaryDirectory(prefix="netgear-d2200d-upg-7z-") as td:
        src = os.path.join(td, "in.bin")
        arc = os.path.join(td, "out.7z")
        with open(src, "wb") as f:
            f.write(data)
        try:
            seq = [seven_zip, "a", "-t7z", "-mx=9",
                   "-m0=lzma:d=8m:lc=3:lp=0:pb=2", "-mhc=off",
                   arc, src]
            subprocess.run(seq, stdout=subprocess.DEVNULL,
                           stderr=subprocess.PIPE, check=True)
        except FileNotFoundError:
            raise SystemExit(
                f"netgear-d2200d-upg: 7zr host tool not found: {seven_zip}")
        except subprocess.CalledProcessError as e:
            msg = e.stderr.decode(errors="replace").strip()
            raise SystemExit(f"netgear-d2200d-upg: 7zr failed: {msg}")
        with open(arc, "rb") as f:
            blob = f.read()
    if not blob.startswith(b"7z\xbc\xaf\x27\x1c"):
        raise SystemExit("netgear-d2200d-upg: 7z produced an unexpected archive")
    # The 7z signature header is 32 bytes; the next-header offset (from byte
    # 32) is a u64 LE at offset 12 and equals the packed-stream length.
    packed = struct.unpack_from("<Q", blob, 12)[0]
    if packed == 0 or 32 + packed > len(blob):
        raise SystemExit("netgear-d2200d-upg: 7z produced a malformed packed stream")
    return blob[32:32 + packed]


def _padded(data: bytes, total: int, filler) -> bytes:
    body = bytearray(max(0, total - len(data)))
    if filler is not None:
        pos, marker = filler
        pos = pos if pos >= 0 else len(body) + pos
        body[pos:pos + len(marker)] = marker
    return data + bytes(body)


# Optional single bytes written into the zero padding to break fixed-point
# cycles of the encoder length (they are only ever decoded, never executed).
_FILLERS = [None, (0, b"\x01"), (-1, b"\x01"), (0, b"\xff"), (-1, b"\x5a")]


def legacy_stream(data: bytes) -> bytes:
    """Stream the bootloader's own decoder accepts.

    The bootloader calls LzmaDecode(src, in_size, dst, in_size * 10) and only
    runs the application when the call succeeds after consuming every input
    byte and filling the bound exactly.  A 7-Zip LZMA body has that shape when
    the zero-padded image length is at the fixed point
    ``padded_len == 10 * (5 + len(7z_body))``.  Padding bytes past the image
    are never executed.  The accepted stream is only round-tripped through
    liblzma, which is more permissive than the bootloader's decoder.
    """
    total = len(data)
    fi = 0
    tried = set()
    for _ in range(64):
        if (total, fi) in tried:
            fi += 1
            if fi == len(_FILLERS):
                fi = 0
                total += 10
            continue
        if total < len(data):
            total = len(data)
        tried.add((total, fi))
        padded = _padded(data, total, _FILLERS[fi])
        raw = _seven_zip_body(padded)
        want = 10 * (len(raw) + LZMA_HDR_SIZE)
        if want == total:
            if not _inflates_to(padded, raw, total):
                raise SystemExit("legacy_stream: round-trip mismatch")
            stream = bytes([LZMA_PROPS]) + struct.pack("<I", LZMA_DICT) + raw
            if len(stream) * 10 != total:
                raise SystemExit("legacy_stream: bad stream length")
            return stream
        total = want
        fi = 0
    raise SystemExit("no LZMA stream satisfied out_size == in_size * 10")


def sized_stream(data: bytes) -> bytes:
    """Standard LZMA_ALONE stream, as expected by the in-tree lzma-loader."""
    alone = lzma.compress(data, format=lzma.FORMAT_ALONE, filters=LZMA_FILTERS)
    stream = (bytes([LZMA_PROPS]) + struct.pack("<I", LZMA_DICT)
              + struct.pack("<Q", len(data)) + alone[13:])
    if struct.unpack("<Q", stream[5:13])[0] != len(data):
        raise SystemExit("sized_stream: bad uncompressed size header")
    if not _inflates_to(data, stream[13:], len(data)):
        raise SystemExit("sized_stream: liblzma round-trip mismatch")
    return stream


def stub_flash_addr() -> int:
    """Flash address of the kernel section, as seen through the mtd mapping."""
    return CONTAINER_START_ADDR + MAIN_PAYLOAD_OFF + KERNEL_ALIGN


def parse_image_hdrs(container: bytes, copy_name: str = "D2200D-10000S"):
    """Mirror the validation done by the stock upgrade code."""
    assert len(container) == CONTAINER_SIZE
    version, size = struct.unpack(">HH", container[0:4])
    assert version == 1 and size == TOP_HDR_SIZE, "bad top header version/size"
    assert container[4:36].split(b"\0", 1)[0].decode() == "OpenWrt UPG"
    assert container[36:68].split(b"\0", 1)[0].decode() == copy_name
    image_len, image_crc, hdr_crc = struct.unpack(">III", container[196:208])
    assert image_len == TOP_IMAGE_LENGTH, "bad top image length"
    assert hdr_crc == crc32_upg(container[:TOP_HDR_CRC_LEN]), "bad top header CRC"
    assert image_crc == crc32_upg(container[TOP_HDR_SIZE:image_len]), "bad top image CRC"

    # The kernel slot length is only known from the A_MainApp header; the rootfs
    # header follows the kernel slot and the rootfs fills the rest.
    rootfs_hdr_off = MAIN_PAYLOAD_OFF + struct.unpack(
        ">I", container[MAIN_HDR_OFF + 0x98:MAIN_HDR_OFF + 0x9C])[0]
    rootfs_length = CONTAINER_SIZE - (rootfs_hdr_off + IMAGE_HDR_SIZE)
    assert rootfs_hdr_off + IMAGE_HDR_SIZE <= CONTAINER_SIZE, "bad main slot length"

    offset = TOP_HDR_SIZE
    found_main = False
    found_rootfs = False
    while offset < len(container):
        hdr = container[offset:offset + IMAGE_HDR_SIZE]
        version, size = struct.unpack(">HH", hdr[0:4])
        assert version == 1 and size == IMAGE_HDR_SIZE, "bad image header"
        assert hdr[IMAGE_HDR_CRC_LEN:IMAGE_HDR_SIZE] == struct.pack(
            ">I", crc32_upg(hdr[:IMAGE_HDR_CRC_LEN])), "bad image header CRC"
        app_type = hdr[4:20].split(b"\0", 1)[0].decode()
        length = struct.unpack(">I", hdr[0x98:0x9C])[0]
        if app_type == "A_MainApp":
            assert offset == MAIN_HDR_OFF
            assert length == rootfs_hdr_off - MAIN_PAYLOAD_OFF, \
                f"main slot {length:#x} != rootfs header offset {rootfs_hdr_off:#x} - {MAIN_PAYLOAD_OFF:#x}"
            payload = container[offset + IMAGE_HDR_SIZE:offset + IMAGE_HDR_SIZE + length]
            load, entry, comp_size = struct.unpack(">III", payload[:12])
            assert load == STUB_LOAD_ADDR
            assert entry == STUB_ENTRY
            assert 0 < comp_size <= KERNEL_ALIGN - 12, "bad loader stream size"
            stub_stream = payload[12:12 + comp_size]
            assert stub_stream[:LZMA_HDR_SIZE] == STREAM_PREFIX, \
                "bad loader stream properties header"
            assert not any(payload[12 + comp_size:KERNEL_ALIGN]), \
                "non-zero padding before kernel header"
            assert length >= KERNEL_ALIGN + 12, "main slot too small for kernel header"
            kload, kentry, ksize = struct.unpack(
                ">III", payload[KERNEL_ALIGN:KERNEL_ALIGN + 12])
            assert kload == 0x00010000 and kentry == 0x80010000
            assert 0 < ksize <= length - KERNEL_ALIGN - 12, "bad kernel stream size"
            assert ksize <= STAGE_SIZE, \
                f"kernel stream {ksize:#x} exceeds loader staging area {STAGE_SIZE:#x}"
            kernel_stream = payload[KERNEL_ALIGN + 12:KERNEL_ALIGN + 12 + ksize]
            assert kernel_stream[:LZMA_HDR_SIZE] == STREAM_PREFIX, \
                "bad kernel stream properties header"
            kernel_out = struct.unpack("<Q", kernel_stream[5:13])[0]
            assert 0 < kernel_out <= 0x04000000, "bad kernel uncompressed size"
            found_main = True
        elif app_type == "A_ROOTFS":
            assert offset == rootfs_hdr_off
            assert length == rootfs_length
            found_rootfs = True
        else:
            raise AssertionError(f"unexpected app type {app_type!r}")
        offset += IMAGE_HDR_SIZE + length
    assert offset == len(container), f"images end at {offset:#x}, expected {len(container):#x}"
    assert found_main and found_rootfs, "missing main/rootfs image"
    reserved = container[RESERVED_TAIL_CONTAINER_OFFSET:]
    assert reserved == b"\xff" * RESERVED_TAIL_CONTAINER_SIZE, \
        "reserved final 64 KiB flash block is not erased (0xff)"
    return True


def verify_image(path: str) -> int:
    """Re-check an existing factory or sysupgrade image, including streams."""
    with open(path, "rb") as f:
        raw = f.read()
    if len(raw) == CONTAINER_SIZE:
        mode = "factory"
        container = raw
    else:
        if len(raw) < MAIN_PAYLOAD_OFF:
            raise SystemExit(
                f"{path}: too small for a D2200D image ({len(raw)} bytes)")
        main_length = struct.unpack(
            ">I", raw[MAIN_HDR_OFF + 0x98:MAIN_HDR_OFF + 0x9C])[0]
        rootfs_hdr_off = MAIN_PAYLOAD_OFF + main_length
        rootfs_payload_off = rootfs_hdr_off + IMAGE_HDR_SIZE
        if rootfs_payload_off + 48 > len(raw) or \
                rootfs_payload_off + 48 > CONTAINER_SIZE:
            raise SystemExit(
                f"{path}: truncated sysupgrade image (rootfs at "
                f"{rootfs_payload_off:#x}, size {len(raw)})")
        if raw[rootfs_payload_off:rootfs_payload_off + 4] != b"hsqs":
            raise AssertionError("rootfs payload is not squashfs")
        squashfs_used = struct.unpack_from("<Q", raw, rootfs_payload_off + 40)[0]
        if squashfs_used == 0 or rootfs_payload_off + squashfs_used > CONTAINER_SIZE:
            raise SystemExit(
                f"{path}: bad squashfs size {squashfs_used:#x} at "
                f"rootfs offset {rootfs_payload_off:#x}")
        rootfs_data_off = rootfs_payload_off + align_up(squashfs_used)
        if rootfs_data_off >= RESERVED_TAIL_CONTAINER_OFFSET:
            raise SystemExit(
                f"{path}: rootfs_data starts at {rootfs_data_off:#x}, "
                f"inside or past the reserved final 64 KiB block")
        marker_end = rootfs_data_off + len(JFFS2_EOF)
        if len(raw) < marker_end:
            raise SystemExit(
                f"{path}: truncated sysupgrade image ({len(raw)} bytes, "
                f"expected at least {marker_end})")
        if raw[rootfs_data_off:marker_end] != JFFS2_EOF:
            raise SystemExit(
                f"{path}: missing JFFS2 EOF marker at {rootfs_data_off:#x}")
        pad_start = rootfs_payload_off + squashfs_used
        if raw[pad_start:rootfs_data_off] != \
                b"\xff" * (rootfs_data_off - pad_start):
            raise SystemExit(
                f"{path}: rootfs padding up to {rootfs_data_off:#x} "
                "is not erased (0xff)")
        # Trailing bytes beyond the marker are fwtool metadata. Rebuild the
        # padded container the bootloader sees, with 0xff in place of the
        # marker, so header/CRC/geometry checks run on the original container.
        container = raw[:rootfs_data_off] + \
            b"\xff" * (CONTAINER_SIZE - rootfs_data_off)
        mode = "sysupgrade"
    parse_image_hdrs(container)

    main_length = struct.unpack(
        ">I", container[MAIN_HDR_OFF + 0x98:MAIN_HDR_OFF + 0x9C])[0]
    rootfs_hdr_off = MAIN_PAYLOAD_OFF + main_length
    rootfs_payload_off = rootfs_hdr_off + IMAGE_HDR_SIZE
    rootfs_length = CONTAINER_SIZE - rootfs_payload_off
    assert container[rootfs_payload_off:rootfs_payload_off + 4] == b"hsqs", \
        "rootfs payload is not squashfs"
    squashfs_used = struct.unpack_from("<Q", container, rootfs_payload_off + 40)[0]
    rootfs_limit = rootfs_length - RESERVED_TAIL_CONTAINER_SIZE
    assert 0 < squashfs_used <= rootfs_limit, \
        f"rootfs squashfs {squashfs_used:#x} overlaps the reserved final 64 KiB block"
    assert rootfs_payload_off + align_up(squashfs_used) <= RESERVED_TAIL_CONTAINER_OFFSET, \
        "rootfs_data would start inside the reserved final 64 KiB block"
    assert container[rootfs_payload_off + squashfs_used:] == \
        b"\xff" * (rootfs_length - squashfs_used), \
        "rootfs padding/tail is not erased (0xff); JFFS2 rootfs_data needs 0xff"
    payload = container[MAIN_PAYLOAD_OFF:MAIN_PAYLOAD_OFF + main_length]
    _load, _entry, stub_size = struct.unpack(">III", payload[:12])
    stub_stream = payload[12:12 + stub_size]
    _kload, _kentry, kernel_size = struct.unpack(
        ">III", payload[KERNEL_ALIGN:KERNEL_ALIGN + 12])
    kernel_stream = payload[KERNEL_ALIGN + 12:KERNEL_ALIGN + 12 + kernel_size]
    kernel_out = struct.unpack("<Q", kernel_stream[5:13])[0]

    print(f"{path}: mode={mode} OK loader_stream={len(stub_stream)} "
          f"kernel_stream={len(kernel_stream)} kernel_out={kernel_out}")
    return 0


def build(args) -> int:
    with open(args.stub, "rb") as f:
        stub = f.read()
    with open(args.kernel, "rb") as f:
        kernel = f.read()
    with open(args.rootfs, "rb") as f:
        rootfs = f.read()

    if not stub:
        raise SystemExit("loader image is empty")
    if not kernel:
        raise SystemExit("kernel image is empty")

    stub_stream = legacy_stream(stub)
    kernel_stream = sized_stream(kernel)

    payload = struct.pack(">III", STUB_LOAD_ADDR, STUB_ENTRY, len(stub_stream))
    payload += stub_stream
    if len(payload) > KERNEL_ALIGN:
        raise SystemExit(
            f"loader takes {len(payload)} bytes, does not fit the "
            f"{KERNEL_ALIGN:#x} byte section")
    payload += b"\0" * (KERNEL_ALIGN - len(payload))
    payload += struct.pack(">III", args.load_addr & 0x1FFFFFFF, args.entry,
                           len(kernel_stream))
    payload += kernel_stream

    main_length, rootfs_hdr_off, rootfs_payload_off, rootfs_length = \
        layout(len(payload))
    rootfs_limit = rootfs_length - RESERVED_TAIL_CONTAINER_SIZE
    if len(rootfs) > rootfs_limit:
        raise SystemExit(
            f"rootfs too large: {len(rootfs)} bytes > {rootfs_limit} bytes "
            f"(must leave the final 64 KiB flash block reserved; kernel takes "
            f"{main_length:#x} bytes of the container)")
    main_slot = payload + b"\0" * (main_length - len(payload))
    # Erased SPI NOR is 0xff; rootfs_data (squashfs-split) lives in this tail
    # and JFFS2 rejects zero-filled blocks.  The final erase block is reserved
    # from rootfs/rootfs_data by parser_netgear_d2200d and must also be 0xff here.
    rootfs_slot = rootfs + b"\xff" * (rootfs_length - len(rootfs))

    date = args.date
    if not date:
        epoch = os.environ.get("SOURCE_DATE_EPOCH")
        if epoch:
            date = datetime.datetime.fromtimestamp(
                int(epoch), datetime.timezone.utc).strftime("%Y%m%d")
        else:
            date = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d")

    version = args.version
    main_hdr = build_image_hdr(
        "A_MainApp", version, date, "OpenWrt Linux Kernel", "OpenWrt", 0, main_length)
    rootfs_hdr = build_image_hdr(
        "A_ROOTFS", version, date, "OpenWrt Root Filesystem", "OpenWrt", 0, rootfs_length)

    container = bytearray(b"\xff" * CONTAINER_SIZE)
    container[MAIN_HDR_OFF:MAIN_HDR_OFF + IMAGE_HDR_SIZE] = main_hdr
    container[MAIN_PAYLOAD_OFF:MAIN_PAYLOAD_OFF + main_length] = main_slot
    container[rootfs_hdr_off:rootfs_hdr_off + IMAGE_HDR_SIZE] = rootfs_hdr
    container[rootfs_payload_off:rootfs_payload_off + rootfs_length] = rootfs_slot

    top = bytearray()
    top += struct.pack(">HH", 1, TOP_HDR_SIZE)
    top += fixed_str("OpenWrt UPG", 32)
    top += fixed_str("D2200D-10000S", 32)
    top += fixed_str(version, 16)
    top += fixed_str(date, 32)
    top += fixed_str("OpenWrt for NETGEAR D2200D", 40)
    top += fixed_str("OpenWrt", 40)
    top += struct.pack(">I", TOP_IMAGE_LENGTH)
    top += b"\0" * 8  # image checksum and header checksum placeholders
    assert len(top) == TOP_HDR_SIZE
    container[:TOP_HDR_SIZE] = top
    struct.pack_into(">I", container, 0xC4, TOP_IMAGE_LENGTH)
    struct.pack_into(">I", container, 0xC8, crc32_upg(bytes(container[TOP_HDR_SIZE:TOP_IMAGE_LENGTH])))
    struct.pack_into(">I", container, 0xCC, crc32_upg(bytes(container[:TOP_HDR_CRC_LEN])))
    container = bytes(container)
    parse_image_hdrs(container)

    if args.mode == "factory":
        # Stock web UI images keep the complete padded container unchanged.
        output = container
    elif args.mode == "sysupgrade":
        if len(rootfs) < 48 or rootfs[:4] != b"hsqs":
            raise SystemExit("rootfs image is not squashfs")
        rootfs_used = struct.unpack_from("<Q", rootfs, 40)[0]
        if rootfs_used == 0 or rootfs_used > len(rootfs):
            raise SystemExit(
                f"bad squashfs size {rootfs_used:#x} for rootfs {len(rootfs):#x}")
        if rootfs[rootfs_used:] != b"\xff" * (len(rootfs) - rootfs_used):
            raise SystemExit("rootfs trailing padding is not erased (0xff)")
        rootfs_data_off = rootfs_payload_off + align_up(rootfs_used)
        if rootfs_data_off >= RESERVED_TAIL_CONTAINER_OFFSET:
            raise SystemExit(
                f"rootfs_data starts at {rootfs_data_off:#x}, inside or past "
                f"the reserved final 64 KiB block "
                f"({RESERVED_TAIL_CONTAINER_OFFSET:#x})")
        pad_start = rootfs_payload_off + rootfs_used
        if container[pad_start:rootfs_data_off] != \
                b"\xff" * (rootfs_data_off - pad_start):
            raise SystemExit(
                "rootfs padding up to rootfs_data is not erased (0xff)")
        # Carry the container through the start of rootfs_data and append
        # the JFFS2 EOF marker so mtd -j can splice the config backup there.
        output = container[:rootfs_data_off] + JFFS2_EOF
    else:
        raise SystemExit(f"unknown mode {args.mode}")

    with open(args.output, "wb") as f:
        f.write(output)
    print(f"{args.output}: mode={args.mode} loader={len(stub)} "
          f"loader_stream={len(stub_stream)} kernel={len(kernel)} "
          f"kernel_stream={len(kernel_stream)} rootfs={len(rootfs)} "
          f"size={len(output)}")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--stub", help="loader image that the bootloader starts")
    ap.add_argument("--kernel")
    ap.add_argument("--rootfs")
    ap.add_argument("--output")
    ap.add_argument("--mode", choices=("factory", "sysupgrade"))
    ap.add_argument("--version", default="OpenWrt")
    ap.add_argument("--date", default="")
    ap.add_argument("--load-addr", type=lambda x: int(x, 0), default=0x00010000)
    ap.add_argument("--entry", type=lambda x: int(x, 0), default=0x80010000)
    ap.add_argument("--stub-flash-addr", action="store_true",
                    help="print the kernel section's flash address and exit")
    ap.add_argument("--verify", metavar="IMAGE",
                    help="verify an existing factory or sysupgrade image and exit")
    args = ap.parse_args()
    if args.stub_flash_addr:
        print("0x%08x" % stub_flash_addr())
        return 0
    if args.verify:
        return verify_image(args.verify)
    for name in ("kernel", "rootfs", "output", "mode"):
        if not getattr(args, name):
            ap.error("--%s is required" % name)
    if not args.stub:
        ap.error("--stub is required")
    return build(args)


if __name__ == "__main__":
    sys.exit(main())
