#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build the legacy CFE boot records and UBI layouts of Broadcom BCA boards.

Y3 packaging belongs to firmware-utils' y3-image, not this helper.

Subcommands:

  boot      BCM6846 boot bundle for the four-volume single-bank layout
  ubi       BCM6846 four-volume single-bank UBI image
  bootfs    boot-file volume content ("filestruct_full.bin") of boards with
            two pureUBI firmware slots, such as the BCM47622
  slot-ubi  UBI image of one such firmware slot (with ubinize)

Record list (METADATA volumes and the boot files)
-------------------------------------------------
A volume holds a list of records, all integers big endian:

  +0    be32  next      bytes from +4 up to and including data_crc,
                        i.e. 12 + len(name) + len(data) + 4
  +4    be32  data_ofs  offset of data counted from +8: 8 + len(name)
  +8    be32  data_len  len(data)
  +12   be32  hdr_crc   crc(bytes +0 .. +11)
  +16         name      ASCII, then NUL bytes
              data      data_len bytes
              data_crc  be32 crc(name + data), name including its NULs

The next record starts at +4 + next. boot and ubi end the name with NULs up
to a multiple of 4 bytes and the list with 16 zero bytes. bootfs and
slot-ubi use one NUL, no padding or alignment anywhere, and end the list
with a be32 0 (next == 0).
crc() is the CRC-32 of zlib/Ethernet (reflected, poly 0xedb88320) with init
0xffffffff and *no* final inversion, i.e. zlib.crc32(x) ^ 0xffffffff, the
same function UBI uses (ubicrc32).

Two firmware slots (bootfs, slot-ubi)
-------------------------------------
METADATA (vol 1) and METADATACOPY (vol 2) hold the same three records:
committed = "0" or "1" (1 byte), cferam.000 = 3 ASCII digits (the slot
sequence number, 000..999) and squash = "1" (rootfs is squashfs on ubiblock).
The images built here carry the safe uncommitted default (committed "0",
cferam.000 "998"), which never wins over a committed slot. To commit a slot,
rewrite both volumes with cferam.000 = "%03d" % ((seq of the running slot
+ 1) % 1000) and committed = "1".

The boot-file volume (vol 10) holds the records cferam.000 (vendor CFE RAM),
vmlinux.lz and the DTB (e.g. 947622.dtb), sorted by name. vmlinux.lz is a
20 byte header of little endian u32 {load, entry, len(lzma), "BRCM", 0}
followed by an LZMA-alone stream; load is p_vaddr of the first PT_LOAD
segment and entry is e_entry of the kernel ELF. CFE decompresses it to
physical load & 0xffffff (below 0xf00000) and copies the DTB to 0x8000.

UBI volumes, in this order:

  id  name                 type     size
  10  filestruct_full.bin  static   boot-file records
   1  METADATA             dynamic  1 LEB
   2  METADATACOPY         dynamic  1 LEB
   0  rootfs               dynamic  squashfs, used through ubiblock
   3  rootfs_data          dynamic  1 MiB, autoresize
"""

import argparse
import hashlib
import lzma
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib


CFERAM_SHA256 = "4c68fd0a16b4b87bb8e46719e4751f0055c0217fce604ee90bf7a1c9f6852c2e"
LEB_SIZE = 126976
KERNEL_LEBS = 128

# Memory map of the BCM47622 CFE, check it before adding other SoCs
CFE_RAM_BASE = 0xf00000     # CFE RAM, the kernel must end below it
DTB_ADDR = 0x8000
# CFE refuses DTBs above 0x7c00 bytes, but then opens them with 0x800 bytes
# of headroom, which only stays inside its 0x8000 buffer up to 0x7800 bytes.
DTB_MAX = 0x7800


def crc(data):
    return zlib.crc32(data) ^ 0xffffffff


def records(files, align=4, tail=bytes(16)):
    result = bytearray()
    for name, data in files:
        name = name.encode("ascii") + b"\0"
        name += bytes(-len(name) % align)
        header = struct.pack(">III", 16 + len(name) + len(data),
                             8 + len(name), len(data))
        result += header + struct.pack(">I", crc(header))
        result += name + data + struct.pack(">I", crc(name + data))
    return result + tail


def slot_records(files):
    return records(files, align=1, tail=struct.pack(">I", 0))


# The state of a freshly written, not yet committed slot (as in stock images)
DEFAULT_METADATA = slot_records([("committed", b"0"), ("cferam.000", b"998"),
                                 ("squash", b"1")])


def boot_bundle(args):
    cferam = args.cferam.read_bytes()
    if hashlib.sha256(cferam).hexdigest() != CFERAM_SHA256:
        raise ValueError("CFERAM is not the supported XG6846B 1.0.38-164.255-IOP2.2 binary")
    kernel = args.kernel.read_bytes()
    if len(kernel) < 48 or kernel[36:40] != b"\x18\x28\x6f\x01":
        raise ValueError("expected an ARM zImage with appended board DTB")
    dtb = args.dtb.read_bytes()
    if not dtb.startswith(b"\xd0\x0d\xfe\xed") or not kernel.endswith(dtb):
        raise ValueError("kernel must end with the supplied board DTB")
    compressed = lzma.compress(kernel, format=lzma.FORMAT_ALONE, filters=[{
        "id": lzma.FILTER_LZMA1, "dict_size": 1 << 22,
        "lc": 1, "lp": 2, "pb": 2,
    }])
    # CFE's LZMA-alone decoder expects the actual uncompressed length.
    compressed = compressed[:5] + struct.pack("<Q", len(kernel)) + compressed[13:]
    header = struct.pack("<III4sI", 0x00200000, 0x00200000,
                         len(compressed), b"BRCM", 0)
    result = records([("cferam.000", cferam),
                      ("vmlinux.lz", header + compressed), ("96846.dtb", dtb)])
    if len(result) > KERNEL_LEBS * LEB_SIZE:
        raise ValueError("boot bundle exceeds the fixed kernel_0 reservation")
    args.output.write_bytes(result)


def ubi_image(args):
    if args.rootfs.read_bytes()[:4] != b"\x31\x18\x10\x06":
        raise ValueError("rootfs_0 must contain UBIFS")
    metadata = records([("committed", b"1"), ("cferam.000", b"999")])
    with tempfile.TemporaryDirectory(prefix="bcmbca-", dir=args.output.parent) as directory:
        tmp = Path(directory)
        (tmp / "metadata").write_bytes(metadata)
        sections = []
        for vol_id, name, kind, image, extra in [
            (0, "rootfs_0", "dynamic", args.rootfs, "vol_flags=autoresize\n"),
            (1, "METADATA", "dynamic", tmp / "metadata", f"vol_size={LEB_SIZE}\n"),
            (2, "METADATACOPY", "dynamic", tmp / "metadata", f"vol_size={LEB_SIZE}\n"),
            (10, "kernel_0", "static", args.kernel,
             f"vol_size={KERNEL_LEBS * LEB_SIZE}\n"),
        ]:
            sections.append(f"[{name}]\nmode=ubi\nimage={image.resolve()}\n"
                            f"vol_id={vol_id}\nvol_type={kind}\nvol_name={name}\n{extra}\n")
        config = tmp / "ubinize.ini"
        config.write_text("".join(sections))
        subprocess.run([args.ubinize, "-o", str(args.output), "-p", "131072",
                        "-m", "2048", "-O", "2048", "-Q", "6846", str(config)],
                       check=True)


def elf_load_entry(elf):
    """Return (p_vaddr of the first PT_LOAD, e_entry) of a 32 bit LE ELF."""
    if elf[:4] != b"\x7fELF" or elf[4:6] != b"\x01\x01":
        raise ValueError("kernel is not a 32 bit little endian ELF file")
    entry, phoff = struct.unpack_from("<II", elf, 24)
    phentsize, phnum = struct.unpack_from("<HH", elf, 42)
    for i in range(phnum):
        p_type, _, p_vaddr = struct.unpack_from("<III", elf,
                                                phoff + i * phentsize)
        if p_type == 1:                                 # PT_LOAD
            return p_vaddr, entry
    raise ValueError("kernel ELF has no PT_LOAD segment")


def vmlinux_lz(lzma_data, load, entry):
    props, _, size = struct.unpack_from("<BIQ", lzma_data)
    if props >= 9 * 5 * 5 or size >> 32:
        raise ValueError("kernel must be an LZMA-alone stream with the size "
                         "in its header")
    phys = load & 0xffffff
    if phys < 2 * DTB_ADDR:
        raise ValueError(f"kernel load address {load:#x} overlaps the DTB at "
                         f"{DTB_ADDR:#x}")
    if phys + size > CFE_RAM_BASE:
        raise ValueError(f"kernel ({size} bytes at {phys:#x}) overlaps CFE RAM "
                         f"at {CFE_RAM_BASE:#x}")
    return struct.pack("<III4sI", load, entry, len(lzma_data), b"BRCM", 0) \
        + lzma_data


def bootfs(args):
    dtb = args.dtb.read_bytes()
    if len(dtb) > DTB_MAX:
        raise ValueError(f"DTB is {len(dtb)} bytes, CFE takes at most {DTB_MAX}")
    cferam = args.cferam.read_bytes()
    # Rescue lives in cferam, a broken one in the newest slot can't be
    # recovered. Only take the builds the device lists.
    if hashlib.sha256(cferam).hexdigest() not in args.cferam_sha256:
        raise ValueError(f"{args.cferam} is not a supported cferam.000 build")
    load, entry = elf_load_entry(args.elf.read_bytes())
    files = {"cferam.000": cferam,
             "vmlinux.lz": vmlinux_lz(args.kernel.read_bytes(), load, entry),
             args.dtb_name: dtb}
    args.output.write_bytes(slot_records(sorted(files.items())))


def slot_ubi(args):
    with tempfile.TemporaryDirectory(dir=args.output.parent) as directory:
        tmp = Path(directory)
        (tmp / "metadata").write_bytes(DEFAULT_METADATA)
        volumes = [
            (10, "filestruct_full.bin", "static", f"image={args.bootfs}"),
            (1, "METADATA", "dynamic", f"image={tmp / 'metadata'}"),
            (2, "METADATACOPY", "dynamic", f"image={tmp / 'metadata'}"),
            (0, "rootfs", "dynamic", f"image={args.rootfs}"),
            (3, "rootfs_data", "dynamic",
             "vol_size=1MiB\nvol_flags=autoresize"),
        ]
        config = tmp / "ubinize.ini"
        config.write_text("".join(
            f"[{name}]\nmode=ubi\nvol_id={vol_id}\nvol_type={vol_type}\n"
            f"vol_name={name}\n{extra}\n"
            for vol_id, name, vol_type, extra in volumes))
        cmd = ["ubinize", "-o", str(args.output), "-p", args.peb_size,
               "-m", args.page_size]
        if os.environ.get("SOURCE_DATE_EPOCH"):
            cmd += ["-Q", os.environ["SOURCE_DATE_EPOCH"]]
        subprocess.run(cmd + [str(config)], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    commands = parser.add_subparsers(dest="command", required=True)
    boot = commands.add_parser("boot", help="BCM6846 boot bundle")
    boot.add_argument("--kernel", type=Path, required=True)
    boot.add_argument("--dtb", type=Path, required=True)
    boot.add_argument("--cferam", type=Path, required=True)
    boot.add_argument("--output", type=Path, required=True)
    boot.set_defaults(func=boot_bundle)
    ubi = commands.add_parser("ubi", help="BCM6846 single-bank UBI image")
    ubi.add_argument("--kernel", type=Path, required=True)
    ubi.add_argument("--rootfs", type=Path, required=True)
    ubi.add_argument("--ubinize", required=True)
    ubi.add_argument("--output", type=Path, required=True)
    ubi.set_defaults(func=ubi_image)
    p = commands.add_parser("bootfs", help="boot-file volume of a slot")
    p.add_argument("--kernel", type=Path, required=True,
                   help="LZMA-alone kernel image")
    p.add_argument("--elf", type=Path, required=True,
                   help="kernel ELF (load/entry)")
    p.add_argument("--dtb", type=Path, required=True, help="device tree blob")
    p.add_argument("--dtb-name", required=True,
                   help="file name CFE looks up, e.g. 947622.dtb")
    p.add_argument("--cferam", type=Path, required=True,
                   help="vendor cferam.000")
    p.add_argument("--cferam-sha256", nargs="+", required=True,
                   help="SHA-256 of the cferam.000 builds known to work")
    p.add_argument("-o", "--output", type=Path, required=True)
    p.set_defaults(func=bootfs)
    p = commands.add_parser("slot-ubi", help="UBI image of a firmware slot")
    p.add_argument("--bootfs", type=Path, required=True,
                   help="output of 'bootfs'")
    p.add_argument("--rootfs", type=Path, required=True,
                   help="squashfs image")
    p.add_argument("--peb-size", required=True, help="ubinize -p")
    p.add_argument("--page-size", required=True, help="ubinize -m")
    p.add_argument("-o", "--output", type=Path, required=True)
    p.set_defaults(func=slot_ubi)
    args = parser.parse_args()
    try:
        args.func(args)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"bcmbca-cfe-image: {error}\n")


if __name__ == "__main__":
    main()
