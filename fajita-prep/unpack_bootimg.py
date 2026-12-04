#!/usr/bin/env python3
"""
unpack_bootimg.py - parse and structurally validate an Android boot
image (header v0/v1/v2), unpack_bootimg.py-equivalent (stdlib only).

Validation performed:
  - magic == "ANDROID!"
  - header fields decoded and printed; v1+ header_size field matches
    the spec size for its version (1648 / 1660)
  - page_size is a legal mkbootimg value
  - section file offsets derived from page_size + sizes land exactly
    where the layout puts them; total size self-consistent (file size
    equals computed total, trailing garbage reported)
  - id field: SHA1 recomputed per AOSP mkbootimg rules and compared
  - kernel blob: if gzip, decompressed and the ARM64 Image magic
    "ARM\\x64" at offset 56 is checked; appended DTB after the Image
    (Image.gz-dtb layout) is located via the Image header's image_size
    and its FDT magic 0xD00DFEED verified

Exit code 0 = all checks PASS, 1 = any FAIL.
"""

import argparse
import hashlib
import struct
import sys
import zlib

BOOT_MAGIC = b"ANDROID!"
PAGE_SIZES = (2048, 4096, 8192, 16384, 32768, 65536, 131072)
HEADER_SIZES = {0: 1632, 1: 1648, 2: 1660}

failures = []


def check(ok, label, detail=""):
    print("  [%s] %s%s" % ("PASS" if ok else "FAIL", label,
                           (" - " + detail) if detail else ""))
    if not ok:
        failures.append(label)


def pad(n, ps):
    return (n + ps - 1) // ps * ps


def cstr(b):
    return b.split(b"\x00")[0].decode("utf-8", "replace")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--boot_img", required=True)
    ap.add_argument("--out", help="optional dir to extract kernel/ramdisk")
    args = ap.parse_args()

    data = open(args.boot_img, "rb").read()
    print("file: %s (%d bytes)" % (args.boot_img, len(data)))

    check(data[:8] == BOOT_MAGIC, "magic", repr(data[:8]))
    if failures:
        sys.exit(1)

    (kernel_size, kernel_addr, ramdisk_size, ramdisk_addr,
     second_size, second_addr, tags_addr, page_size,
     header_version, os_version) = struct.unpack_from("<10I", data, 8)
    name = cstr(data[48:64])
    cmdline = cstr(data[64:576])
    img_id = data[576:608]
    extra_cmdline = cstr(data[608:1632])

    print("header_version=%d page_size=%d os_version=%#x" %
          (header_version, page_size, os_version))
    print("  kernel  addr=%#010x size=%d" % (kernel_addr, kernel_size))
    print("  ramdisk addr=%#010x size=%d" % (ramdisk_addr, ramdisk_size))
    print("  second  addr=%#010x size=%d" % (second_addr, second_size))
    print("  tags    addr=%#010x" % tags_addr)
    print("  name=%r cmdline=%r" % (name, cmdline))
    if extra_cmdline:
        print("  extra_cmdline=%r" % extra_cmdline)

    check(header_version in HEADER_SIZES, "header_version known",
          str(header_version))
    check(page_size in PAGE_SIZES, "page_size legal", str(page_size))
    if header_version not in HEADER_SIZES or page_size not in PAGE_SIZES:
        sys.exit(1)

    rec_dtbo_size = rec_dtbo_offset = dtb_size = dtb_addr = 0
    if header_version >= 1:
        rec_dtbo_size, rec_dtbo_offset, header_size = \
            struct.unpack_from("<IQI", data, 1632)
        print("  rec_dtbo size=%d offset=%d header_size=%d" %
              (rec_dtbo_size, rec_dtbo_offset, header_size))
        check(header_size == HEADER_SIZES[header_version],
              "header_size field matches spec",
              "%d vs %d" % (header_size, HEADER_SIZES[header_version]))
    if header_version >= 2:
        dtb_size, dtb_addr = struct.unpack_from("<IQ", data, 1648)
        print("  dtb addr=%#x size=%d" % (dtb_addr, dtb_size))

    # ---- layout consistency ----
    ps = page_size
    off = ps
    kernel_off = off; off += pad(kernel_size, ps)
    ramdisk_off = off; off += pad(ramdisk_size, ps)
    second_off = off; off += pad(second_size, ps)
    rec_off = off
    if header_version >= 1:
        off += pad(rec_dtbo_size, ps)
    dtb_off = off
    if header_version >= 2:
        off += pad(dtb_size, ps)
    total = off
    print("computed layout: kernel@%d ramdisk@%d second@%d total=%d" %
          (kernel_off, ramdisk_off, second_off, total))
    check(total == len(data), "total size self-consistent",
          "computed %d vs file %d" % (total, len(data)))
    if header_version >= 1:
        check(rec_dtbo_offset == rec_off, "recovery_dtbo_offset matches layout",
              "%d vs %d" % (rec_dtbo_offset, rec_off))

    kernel = data[kernel_off:kernel_off + kernel_size]
    ramdisk = data[ramdisk_off:ramdisk_off + ramdisk_size]
    second = data[second_off:second_off + second_size]
    rec_dtbo = data[rec_off:rec_off + rec_dtbo_size] if header_version >= 1 else b""
    dtb = data[dtb_off:dtb_off + dtb_size] if header_version >= 2 else b""

    # ---- id recompute ----
    h = hashlib.sha1()
    for blob in (kernel, ramdisk, second):
        h.update(blob)
        h.update(struct.pack("<I", len(blob)))
    if header_version >= 1:
        h.update(rec_dtbo)
        h.update(struct.pack("<I", len(rec_dtbo)))
    if header_version >= 2:
        h.update(dtb)
        h.update(struct.pack("<I", len(dtb)))
    expect_id = h.digest() + b"\x00" * 12
    check(img_id == expect_id, "id field = SHA1(sizes+blobs) per AOSP")

    # ---- kernel blob sanity ----
    raw = kernel
    blob_tail = b""
    if kernel[:2] == b"\x1f\x8b":
        # gzip member followed by appended DTB (Image.gz-dtb): decompress
        # only the first member; the DTB lands in unused_data.
        d = zlib.decompressobj(31)
        raw = d.decompress(kernel)
        blob_tail = d.unused_data
        print("kernel blob is gzip, decompressed %d -> %d bytes, "
              "%d bytes after gzip stream" %
              (len(kernel), len(raw), len(blob_tail)))
    if len(raw) >= 64 and raw[56:60] == b"ARM\x64":
        text_offset, image_size = struct.unpack_from("<QQ", raw, 8)
        print("ARM64 Image: text_offset=%#x image_size=%#x" %
              (text_offset, image_size))
        check(True, "kernel carries ARM64 Image magic")
        app = raw[image_size:] if len(raw) > image_size else blob_tail
        if app:
            is_fdt = len(app) >= 4 and struct.unpack(">I", app[:4])[0] == 0xD00DFEED
            check(is_fdt, "appended DTB after Image (Image.gz-dtb)",
                  "%d bytes appended, FDT magic %s" %
                  (len(app), "ok" if is_fdt else "MISSING"))
    else:
        check(False, "kernel carries ARM64 Image magic",
              "not an ARM64 Image (first bytes %s)" % raw[:8].hex())

    if args.out:
        import os
        os.makedirs(args.out, exist_ok=True)
        open(os.path.join(args.out, "kernel"), "wb").write(kernel)
        open(os.path.join(args.out, "ramdisk"), "wb").write(ramdisk)
        print("extracted kernel/ramdisk to %s" % args.out)

    print("RESULT: %s" % ("ALL CHECKS PASS" if not failures
                          else "FAILURES: %s" % ", ".join(failures)))
    sys.exit(0 if not failures else 1)


if __name__ == "__main__":
    main()
