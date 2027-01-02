#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
Sercomm VD625 (TIM AGCOMBO / AGSOT) Web GUI Factory Image Builder & Inspector.

Implements the exact libfwutil.so (AGSOT_1.0.8) format verified live with
`/usr/sbin/imageupgrade -dc`:
  - 160-byte outer header:
      [0x00..0x20] SHA-256 of (b'\x00'*32 + hdr[0x20:0xA0] + ciphertext)
      [0x20..0x40] Version string (null-padded, e.g. "OpenWrt")
      [0x40..0x60] 32-byte random/salt block used in key derivation
      [0x60..0x80] 32-byte IV block (first 16 bytes used as AES-256-CBC IV)
      [0x80..0xA0] ASCII decimal length of plaintext payload (null-padded)
  - Plaintext payload (before AES-256-CBC):
      [0x00..0x70] Sercomm PID (112 bytes; VD625 HWID "BNU" = 00000000424e55...)
      [0x70..0x80] 16-byte padding ("\r\n" + 14 NULs)
      [0x80..0xA0] SHA-256 of gzipped partition stream
      [0xA0..end ] gzipped Sercomm partition stream (kernel_rootfs first)
"""

import argparse
import gzip
import hashlib
import os
from typing import Optional
import struct
import subprocess
import tempfile

SALT_1 = b"b7293e8150d1330c6c3d93f2fa81331b"
SALT_2 = b"83f323b7132703029da5f4a9daa72a60"
KEY_TABLE = b"26aejsw37bfktx48chmuy59dipvz"

# VD625 (TIM AGCOMBO / BNU) 112-byte PID from /tmp/hw_info/pid
DEFAULT_VD625_PID = (
    b"00000000424e5500000000000000000000000000000000000000000000000000"
    b"000000000000413030310000000000000000100000000000"
)


def derive_aes_key(rand_field: bytes, version_bytes: bytes) -> bytes:
    """Replicates libfwutil.so @ 0x1dd8 -> 0x1650 -> 0x17c8."""
    assert len(rand_field) == 32
    ver = version_bytes.split(b"\x00", 1)[0]
    m1 = hashlib.md5(rand_field + ver).digest()
    m2 = hashlib.md5(SALT_1 + ver).digest()
    m3 = hashlib.md5(SALT_2 + ver).digest()
    m4 = hashlib.md5(m1 + m2 + m3).digest()

    buf = bytearray(33)
    for i in range(16):
        s = f"{m4[i]:x}".encode("ascii")
        buf[i * 2 : i * 2 + len(s)] = s
        if len(s) == 1:
            buf[i * 2 + 1] = 0

    return bytes(KEY_TABLE[b % 28] for b in buf[:32])


def openssl_aes256_cbc(data: bytes, key: bytes, iv: bytes, decrypt: bool = False,
                       openssl_bin: str = "openssl") -> bytes:
    with tempfile.NamedTemporaryFile(delete=False) as fin, tempfile.NamedTemporaryFile(delete=False) as fout:
        fin.write(data)
        in_path, out_path = fin.name, fout.name
    try:
        cmd = [
            openssl_bin, "enc", "-aes-256-cbc",
            "-in", in_path, "-out", out_path,
            "-K", key.hex(), "-iv", iv[:16].hex(),
        ]
        if decrypt:
            cmd.insert(2, "-d")
        subprocess.check_call(cmd)
        with open(out_path, "rb") as f:
            return f.read()
    finally:
        for p in (in_path, out_path):
            if os.path.exists(p):
                os.unlink(p)


def pack_image(in_path: str, out_path: str, version: str = "OpenWrt",
               pid_path: Optional[str] = None, openssl_bin: str = "openssl",
               raw_kfs: bool = False):
    with open(in_path, "rb") as f:
        raw_bytes = f.read()

    if raw_kfs:
        # VD625 imageupgrade reads a 128-byte (4 x 32B) partition header from
        # the gzipped stream (NOT the 160-byte 5 x 32B header used by other
        # Sercomm models): name, decimal size, version, reserved.
        kfs_hdr = struct.pack(
            "32s32s32s32s",
            b"kernel_rootfs",
            str(len(raw_bytes)).encode("ascii"),
            version.encode("ascii")[:31],
            b"",
        )
        gz_bytes = gzip.compress(kfs_hdr + raw_bytes, compresslevel=9, mtime=0)
    else:
        gz_bytes = raw_bytes

    if pid_path:
        with open(pid_path, "rb") as f:
            pid = f.read(0x70)
    else:
        pid = DEFAULT_VD625_PID

    if len(pid) != 0x70:
        raise ValueError(f"PID must be 112 (0x70) bytes, got {len(pid)}")

    inner_sha = hashlib.sha256(gz_bytes).digest()
    plaintext = pid + b"\r\n" + b"\x00" * 14 + inner_sha + gz_bytes

    ver_b = version.encode("ascii")[:31]
    rand_field = hashlib.sha256(b"vd625-rand:" + ver_b + inner_sha).digest()
    iv_field = hashlib.sha256(b"vd625-iv:" + ver_b + inner_sha).digest()
    size_field = str(len(plaintext)).encode("ascii")

    key = derive_aes_key(rand_field, ver_b)
    ciphertext = openssl_aes256_cbc(plaintext, key, iv_field[:16], decrypt=False,
                                    openssl_bin=openssl_bin)

    hdr_zero = struct.pack("32s32s32s32s32s", b"", ver_b, rand_field, iv_field, size_field)
    outer_sha = hashlib.sha256(hdr_zero + ciphertext).digest()
    hdr = outer_sha + hdr_zero[32:]

    with open(out_path, "wb") as f:
        f.write(hdr + ciphertext)


def inspect_image(img_path: str, extract_gz: Optional[str] = None, openssl_bin: str = "openssl"):
    with open(img_path, "rb") as f:
        raw = f.read()

    if len(raw) < 160:
        raise ValueError("File too small (< 160 bytes)")

    hdr = raw[:160]
    ciphertext = raw[160:]

    outer_sha_hdr = hdr[0x00:0x20]
    ver_b = hdr[0x20:0x40]
    rand_field = hdr[0x40:0x60]
    iv_field = hdr[0x60:0x80]
    size_str = hdr[0x80:0xA0].split(b"\x00", 1)[0].decode("ascii", errors="replace")

    outer_sha_calc = hashlib.sha256(b"\x00" * 32 + hdr[0x20:0xA0] + ciphertext).digest()
    sha_ok = outer_sha_hdr == outer_sha_calc

    key = derive_aes_key(rand_field, ver_b)
    print(f"Image: {img_path} ({len(raw)} bytes)")
    ver_str = ver_b.split(b"\x00", 1)[0].decode("ascii", errors="replace")
    print(f"  Version    : {ver_str}")
    print(f"  Plain Size : {size_str}")
    print(f"  Outer SHA  : {'OK' if sha_ok else 'MISMATCH'} ({outer_sha_hdr.hex()[:16]}...)")
    print(f"  AES Key    : {key.decode('ascii')}")

    plaintext = openssl_aes256_cbc(ciphertext, key, iv_field[:16], decrypt=True,
                                   openssl_bin=openssl_bin)
    if size_str.isdigit():
        plaintext = plaintext[: int(size_str)]

    pid = plaintext[:0x70]
    inner_sha_hdr = plaintext[0x80:0xA0]
    gz_bytes = plaintext[0xA0:]
    inner_sha_calc = hashlib.sha256(gz_bytes).digest()

    print(f"  PID[0:14]  : {pid[:14].decode('ascii', errors='replace')}")
    print(f"  Inner SHA  : {'OK' if inner_sha_hdr == inner_sha_calc else 'MISMATCH'}")
    print(f"  Gzip Magic : {gz_bytes[:2].hex()} ({len(gz_bytes)} bytes)")

    if extract_gz:
        with open(extract_gz, "wb") as f:
            f.write(gz_bytes)
        print(f"  Extracted gzipped payload -> {extract_gz}")


def main():
    p = argparse.ArgumentParser(description="Sercomm VD625 Web GUI firmware packer/inspector")
    p.add_argument("--openssl", default="openssl", help="Path to openssl binary")
    sub = p.add_subparsers(dest="cmd", required=True)

    p_pack = sub.add_parser("pack", help="Pack a gzipped or raw kernel_rootfs image into a VD625 .img")
    p_pack.add_argument("-i", "--input", required=True, help="Input .gz partition stream (or raw kernel+ubi with --raw-kfs)")
    p_pack.add_argument("-o", "--output", required=True, help="Output encrypted .img file")
    p_pack.add_argument("--version", default="OpenWrt", help="Firmware version string (default: OpenWrt)")
    p_pack.add_argument("--pid", default=None, help="Optional 112-byte PID file (defaults to VD625 BNU PID)")
    p_pack.add_argument("--raw-kfs", action="store_true", help="Prepend 128-byte VD625 kernel_rootfs header and gzip")

    p_insp = sub.add_parser("inspect", help="Verify and decrypt a VD625 .img file")
    p_insp.add_argument("-i", "--input", required=True, help="Input encrypted .img file")
    p_insp.add_argument("--extract-gz", default=None, help="Optional path to save decrypted .gz payload")

    args = p.parse_args()
    if args.cmd == "pack":
        pack_image(args.input, args.output, args.version, args.pid, args.openssl, args.raw_kfs)
    elif args.cmd == "inspect":
        inspect_image(args.input, args.extract_gz, args.openssl)


if __name__ == "__main__":
    main()
