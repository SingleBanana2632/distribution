#!/usr/bin/env python3
"""Pack and verify an Android boot.img v0 matching GPD XD+ (MT8176) LK offsets.

Offsets verified from android_device_gpd_xdplus/BoardConfig.mk:
  BOARD_KERNEL_BASE        := 0x40000000
  BOARD_KERNEL_OFFSET      := 0x00080000  (kernel_addr  = 0x40080000)
  BOARD_KERNEL_TAGS_OFFSET := 0x14000000  (tags_addr    = 0x54000000)
  BOARD_RAMDISK_OFFSET     := 0x15000000  (ramdisk_addr = 0x55000000)
  BOARD_KERNEL_PAGESIZE    := 2048
  BOARD_BOOTIMAGE_PARTITION_SIZE     := 0x01000000 (16 MiB)
  BOARD_RECOVERYIMAGE_PARTITION_SIZE := 0x01000000 (16 MiB)
"""
from __future__ import annotations

import argparse
import hashlib
import pathlib
import struct
import sys

MAGIC = b"ANDROID!"
WARN_PARTITION_SIZE = 0x01000000  # 16 MiB
MAX_PARTITION_SIZE = 0x04000000   # 64 MiB (real boot=64 MiB, recovery=96 MiB)
HEADER_FMT = "<8s10I16s512s32s1024s"
HEADER_SIZE = struct.calcsize(HEADER_FMT)
assert HEADER_SIZE == 1632, HEADER_SIZE


def pad_to_page(data: bytes, page_size: int) -> bytes:
    rem = len(data) % page_size
    return data if rem == 0 else data + b"\x00" * (page_size - rem)


def build_bootimg(
    kernel_path: pathlib.Path,
    ramdisk_path: pathlib.Path,
    out_path: pathlib.Path,
    cmdline: str,
    base: int = 0x40000000,
    kernel_offset: int = 0x00080000,
    ramdisk_offset: int = 0x15000000,
    tags_offset: int = 0x14000000,
    second_offset: int = 0x00F00000,
    page_size: int = 2048,
    board_name: str = "xdplus-m1",
) -> None:
    kernel = kernel_path.read_bytes()
    ramdisk = ramdisk_path.read_bytes()
    cmdline_bytes = cmdline.encode("ascii")
    if len(cmdline_bytes) >= 512:
        raise ValueError(f"cmdline too long ({len(cmdline_bytes)} >= 512 bytes)")

    sha = hashlib.sha1()
    sha.update(kernel)
    sha.update(struct.pack("<I", len(kernel)))
    sha.update(ramdisk)
    sha.update(struct.pack("<I", len(ramdisk)))
    sha.update(b"")
    sha.update(struct.pack("<I", 0))
    digest = sha.digest().ljust(32, b"\x00")

    header = struct.pack(
        HEADER_FMT,
        MAGIC,
        len(kernel),
        base + kernel_offset,
        len(ramdisk),
        base + ramdisk_offset,
        0,
        base + second_offset,
        base + tags_offset,
        page_size,
        0,  # header_version = 0 (v0)
        0,  # os_version = 0
        board_name.encode("ascii")[:15].ljust(16, b"\x00"),
        cmdline_bytes.ljust(512, b"\x00"),
        digest,
        b"\x00" * 1024,
    )

    image = (
        pad_to_page(header, page_size)
        + pad_to_page(kernel, page_size)
        + pad_to_page(ramdisk, page_size)
    )
    out_path.write_bytes(image)


def verify_bootimg(path: pathlib.Path, max_size: int = MAX_PARTITION_SIZE) -> None:
    data = path.read_bytes()
    if len(data) < HEADER_SIZE:
        raise ValueError(f"File too small: {len(data)} bytes")

    (
        magic,
        kernel_size,
        kernel_addr,
        ramdisk_size,
        ramdisk_addr,
        second_size,
        second_addr,
        tags_addr,
        page_size,
        header_ver,
        os_ver,
        name,
        cmdline,
        digest,
        _extra,
    ) = struct.unpack(HEADER_FMT, data[:HEADER_SIZE])

    assert magic == MAGIC, f"Bad magic: {magic!r}"
    assert page_size == 2048, f"Unexpected page_size: {page_size}"
    assert kernel_addr == 0x40080000, f"Unexpected kernel_addr: {kernel_addr:#x}"
    assert tags_addr == 0x54000000, f"Unexpected tags_addr: {tags_addr:#x}"
    assert ramdisk_addr == 0x55000000, f"Unexpected ramdisk_addr: {ramdisk_addr:#x}"
    assert header_ver == 0, f"Unexpected header_ver: {header_ver}"

    def pages(n: int) -> int:
        return (n + page_size - 1) // page_size

    expected_len = (1 + pages(kernel_size) + pages(ramdisk_size) + pages(second_size)) * page_size
    assert len(data) == expected_len, f"Size mismatch: {len(data)} != {expected_len}"
    assert len(data) <= max_size, f"Image exceeds 64 MiB partition limit: {len(data)} > {max_size}"
    if len(data) > WARN_PARTITION_SIZE:
        print(f"  WARNING      : image exceeds 16 MiB ({len(data):,} bytes); verify LK load limit!")

    print(f"VERIFIED: {path}")
    print(f"  magic        : {magic.decode('ascii')}")
    print(f"  name         : {name.rstrip(b'\\x00').decode('ascii', 'replace')}")
    print(f"  page_size    : {page_size}")
    print(f"  kernel_size  : {kernel_size:,} bytes ({kernel_size/1024/1024:.2f} MiB) @ {kernel_addr:#x}")
    print(f"  ramdisk_size : {ramdisk_size:,} bytes ({ramdisk_size/1024/1024:.2f} MiB) @ {ramdisk_addr:#x}")
    print(f"  tags_addr    : {tags_addr:#x}")
    print(f"  cmdline      : {cmdline.rstrip(b'\\x00').decode('ascii', 'replace')}")
    print(f"  total_size   : {len(data):,} / {max_size:,} bytes ({len(data)/max_size*100:.1f}% of 64 MiB)")
    print(f"  id (sha1)    : {digest[:20].hex()}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--kernel", required=True, type=pathlib.Path)
    ap.add_argument("--ramdisk", required=True, type=pathlib.Path)
    ap.add_argument("--out", required=True, type=pathlib.Path)
    ap.add_argument(
        "--cmdline",
        default="console=tty1 console=ttyS0,921600n8 earlycon log_buf_len=4M loglevel=7",
    )
    args = ap.parse_args()
    build_bootimg(args.kernel, args.ramdisk, args.out, args.cmdline)
    verify_bootimg(args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
