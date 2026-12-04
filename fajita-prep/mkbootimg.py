#!/usr/bin/env python3
"""
mkbootimg.py - mkbootimg-equivalent Android boot image packer (stdlib only).

Implements the AOSP boot image header format v0/v1/v2 exactly as in
system/tools/mkbootimg/include/bootimg/bootimg.h and AOSP mkbootimg.py
semantics (page-aligned sections, SHA1 id field).

Default parameters are the OnePlus 6T (fajita / SDM845) set; every value
and its source is documented in PARAMS.md next to this file. The header
version default (1) carries conflicting field reports for fajita and
MUST be re-checked against the target phone's stock boot.img before any
real flash (see PARAMS.md).

This tool only validates image *structure*. The kernel produced by the
P1 virt work does NOT run on real fajita hardware (different UART,
memory map, interrupt table).
"""

import argparse
import hashlib
import struct
import sys

BOOT_MAGIC = b"ANDROID!"
PAGE_SIZES = (2048, 4096, 8192, 16384, 32768, 65536, 131072)


def pad_to_page(data_len, page_size):
    return (data_len + page_size - 1) // page_size * page_size


def pack_os_version(os_version, os_patch_level):
    """AOSP encoding: a.b.c in bits 31-11, patch year/month in bits 10-0."""
    if os_version is None:
        return 0
    a, b, c = (int(x) for x in os_version.split("."))
    ver = (a << 25) | (b << 18) | (c << 11)
    if os_patch_level:
        year, month = (int(x) for x in os_patch_level.split("-"))
        ver |= ((year - 2000) << 4) | month
    return ver


def compute_id(kernel, ramdisk, second, recovery_dtbo, dtb, header_version):
    """mkbootimg id: SHA1 over each blob followed by its LE32 size.
    v1+ appends recovery_dtbo, v2 appends dtb (even when empty, the
    zero size word is still hashed for v1+; matches AOSP update_sha)."""
    h = hashlib.sha1()
    for blob in (kernel, ramdisk, second):
        h.update(blob)
        h.update(struct.pack("<I", len(blob)))
    if header_version >= 1:
        h.update(recovery_dtbo)
        h.update(struct.pack("<I", len(recovery_dtbo)))
    if header_version >= 2:
        h.update(dtb)
        h.update(struct.pack("<I", len(dtb)))
    return h.digest() + b"\x00" * 12  # id field is 32 bytes


def build_header(args, sizes, rec_dtbo_offset):
    kernel_addr = args.base + args.kernel_offset
    ramdisk_addr = args.base + args.ramdisk_offset
    second_addr = args.base + args.second_offset
    tags_addr = args.base + args.tags_offset
    dtb_addr = args.base + args.dtb_offset

    img_id = compute_id(sizes["kernel_data"], sizes["ramdisk_data"],
                        sizes["second_data"], sizes["rec_dtbo_data"],
                        sizes["dtb_data"], args.header_version)

    name = args.board.encode()
    cmdline = args.cmdline.encode()
    extra_cmdline = args.extra_cmdline.encode()
    if len(name) > 15:
        raise ValueError("board name too long (max 15 chars + NUL)")
    if len(cmdline) > 511:
        raise ValueError("cmdline too long (max 511 chars + NUL)")
    if len(extra_cmdline) > 1023:
        raise ValueError("extra_cmdline too long (max 1023 chars + NUL)")

    hdr = struct.pack(
        "<8s10I", BOOT_MAGIC,
        sizes["kernel"], kernel_addr,
        sizes["ramdisk"], ramdisk_addr,
        sizes["second"], second_addr,
        tags_addr, args.pagesize, args.header_version,
        pack_os_version(args.os_version, args.os_patch_level))
    hdr += name.ljust(16, b"\x00")
    hdr += cmdline.ljust(512, b"\x00")
    hdr += img_id
    hdr += extra_cmdline.ljust(1024, b"\x00")
    # v0 header size is now 1632 bytes.
    if args.header_version >= 1:
        hdr += struct.pack("<IQI", sizes["rec_dtbo"], rec_dtbo_offset,
                           1648)  # header_size for v1
    if args.header_version >= 2:
        # v2 replaces the header_size value with 1660 and appends dtb fields.
        hdr = hdr[:-4] + struct.pack("<I", 1660)
        hdr += struct.pack("<IQ", sizes["dtb"], dtb_addr)
    return hdr


def main():
    p = argparse.ArgumentParser(description="Pack an Android boot image (v0/v1/v2)")
    p.add_argument("--kernel", required=True)
    p.add_argument("--ramdisk")
    p.add_argument("--second")
    p.add_argument("--recovery-dtbo")
    p.add_argument("--dtb", help="v2 only: separate dtb blob")
    p.add_argument("--cmdline", default="")
    p.add_argument("--extra-cmdline", default="")
    p.add_argument("--board", default="")
    p.add_argument("--base", type=lambda x: int(x, 0), default=0x00000000)
    p.add_argument("--kernel_offset", type=lambda x: int(x, 0), default=0x00008000)
    p.add_argument("--ramdisk_offset", type=lambda x: int(x, 0), default=0x01000000)
    p.add_argument("--second_offset", type=lambda x: int(x, 0), default=0x00F00000)
    p.add_argument("--tags_offset", type=lambda x: int(x, 0), default=0x00000100)
    p.add_argument("--dtb_offset", type=lambda x: int(x, 0), default=0x01F00000)
    p.add_argument("--pagesize", type=int, default=4096)
    p.add_argument("--header_version", type=int, default=1)
    p.add_argument("--os_version")
    p.add_argument("--os_patch_level")
    p.add_argument("--output", required=True)
    args = p.parse_args()

    if args.pagesize not in PAGE_SIZES:
        sys.exit("bad pagesize %d" % args.pagesize)
    if args.header_version not in (0, 1, 2):
        sys.exit("unsupported header_version %d" % args.header_version)
    if args.dtb and args.header_version < 2:
        sys.exit("--dtb requires header_version >= 2")

    def read(path):
        if not path:
            return b""
        with open(path, "rb") as f:
            return f.read()

    sizes = {
        "kernel_data": read(args.kernel),
        "ramdisk_data": read(args.ramdisk),
        "second_data": read(args.second),
        "rec_dtbo_data": read(args.recovery_dtbo),
        "dtb_data": read(args.dtb),
    }
    sizes["kernel"] = len(sizes["kernel_data"])
    sizes["ramdisk"] = len(sizes["ramdisk_data"])
    sizes["second"] = len(sizes["second_data"])
    sizes["rec_dtbo"] = len(sizes["rec_dtbo_data"])
    sizes["dtb"] = len(sizes["dtb_data"])

    ps = args.pagesize
    # Section file offsets (AOSP layout): header page, kernel, ramdisk,
    # second, then recovery_dtbo (v1+), then dtb (v2).
    off = ps
    kernel_off = off; off += pad_to_page(sizes["kernel"], ps)
    ramdisk_off = off; off += pad_to_page(sizes["ramdisk"], ps)
    second_off = off; off += pad_to_page(sizes["second"], ps)
    rec_dtbo_off = off
    if args.header_version >= 1:
        off += pad_to_page(sizes["rec_dtbo"], ps)
    dtb_off = off
    if args.header_version >= 2:
        off += pad_to_page(sizes["dtb"], ps)
    total = off

    hdr = build_header(args, sizes, rec_dtbo_off if args.header_version >= 1 else 0)
    if len(hdr) > ps:
        sys.exit("header (%d bytes) exceeds one page (%d)" % (len(hdr), ps))

    with open(args.output, "wb") as out:
        out.write(hdr.ljust(ps, b"\x00"))
        for blob in (sizes["kernel_data"], sizes["ramdisk_data"],
                     sizes["second_data"]):
            out.write(blob)
            out.write(b"\x00" * (pad_to_page(len(blob), ps) - len(blob)))
        if args.header_version >= 1:
            blob = sizes["rec_dtbo_data"]
            out.write(blob)
            out.write(b"\x00" * (pad_to_page(len(blob), ps) - len(blob)))
        if args.header_version >= 2:
            blob = sizes["dtb_data"]
            out.write(blob)
            out.write(b"\x00" * (pad_to_page(len(blob), ps) - len(blob)))

    print("wrote %s: total=%d page=%d header_version=%d" %
          (args.output, total, ps, args.header_version))
    print("  kernel  @%#010x size=%d (file off %d)" %
          (args.base + args.kernel_offset, sizes["kernel"], kernel_off))
    print("  ramdisk @%#010x size=%d (file off %d)" %
          (args.base + args.ramdisk_offset, sizes["ramdisk"], ramdisk_off))
    print("  second  @%#010x size=%d (file off %d)" %
          (args.base + args.second_offset, sizes["second"], second_off))
    print("  tags    @%#010x" % (args.base + args.tags_offset))
    if args.header_version >= 1:
        print("  rec_dtbo size=%d (file off %d)" % (sizes["rec_dtbo"], rec_dtbo_off))
    if args.header_version >= 2:
        print("  dtb     @%#010x size=%d (file off %d)" %
              (args.base + args.dtb_offset, sizes["dtb"], dtb_off))


if __name__ == "__main__":
    main()
