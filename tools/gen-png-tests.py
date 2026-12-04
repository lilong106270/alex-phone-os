#!/usr/bin/env python3
"""gen-png-tests.py - WEB-S2 host validation set for pngdec.h.

Builds a suite of PNGs covering every color type / bit depth
/ filter / DEFLATE block kind the guest decoder claims, plus
two Pillow-written files (Adam7 interlace, optimized RGB) as
independent-encoder evidence. For every file the expected
RGB565 pixels are computed here from the SOURCE pixels (not
from a decode), following the decoder's documented policy:
16-bit samples reduce to the high byte, sub-8-bit gray
scales onto 0..255, alpha composites over white with
(c*a + 255*(255-a) + 127)//255, quantization r>>3/g>>2/b>>3.

Outputs into <outdir>: <name>.png, <name>.u16 (expected,
little-endian), manifest.txt ("name w h" per line). Also
emits arm64-p1/png_test_data.h with three tiny vectors for
the guest's boot selftest.

Usage: gen-png-tests.py [outdir]
"""
import os
import struct
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    ROOT, "state", "web-s2", "pngtests")
os.makedirs(OUT, exist_ok=True)


def chunk(typ, data):
    c = struct.pack(">I", len(data)) + typ + data
    return c + struct.pack(">I", zlib.crc32(typ + data) & 0xFFFFFFFF)


def paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def apply_filter(row, prev, bpp, filt):
    out = bytearray(len(row))
    for i, v in enumerate(row):
        a = row[i - bpp] if i >= bpp else 0
        b = prev[i] if prev else 0
        c = prev[i - bpp] if (prev and i >= bpp) else 0
        if filt == 0:
            pred = 0
        elif filt == 1:
            pred = a
        elif filt == 2:
            pred = b
        elif filt == 3:
            pred = (a + b) >> 1
        else:
            pred = paeth(a, b, c)
        out[i] = (v - pred) & 0xFF
    return bytes(out)


def pack_row(samples, bd):
    """samples: list of ints (already at the target depth).
    Packs MSB-first for sub-byte depths."""
    if bd == 8:
        return bytes(samples)
    if bd == 16:
        out = bytearray()
        for v in samples:
            out += struct.pack(">H", v)
        return bytes(out)
    out = bytearray()
    acc = 0
    nbits = 0
    for v in samples:
        acc = (acc << bd) | v
        nbits += bd
        if nbits == 8:
            out.append(acc)
            acc = 0
            nbits = 0
    if nbits:
        out.append(acc << (8 - nbits))
    return bytes(out)


def write_png(name, w, h, ct, bd, rows_samples, palette=None,
              filters=None, level=6, strategy=None, interlace=0):
    """rows_samples: per row, the flat sample list (channel-
    interleaved). Filters cycle 0..4 unless given."""
    ch = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ct]
    bpp = max(1, (ch * bd + 7) // 8)
    raw = bytearray()
    prev = None
    for r, samples in enumerate(rows_samples):
        packed = pack_row(samples, bd)
        filt = filters[r % len(filters)] if filters else r % 5
        raw.append(filt)
        raw += apply_filter(packed, prev, bpp, filt)
        prev = packed
    ihdr = struct.pack(">IIBBBBB", w, h, bd, ct, 0, 0, interlace)
    png = bytearray(b"\x89PNG\r\n\x1a\n")
    png += chunk(b"IHDR", ihdr)
    if palette is not None:
        png += chunk(b"PLTE", bytes(palette))
    if strategy is not None:
        co = zlib.compressobj(level, zlib.DEFLATED, 15, 8, strategy)
        zdata = co.compress(bytes(raw)) + co.flush()
    else:
        zdata = zlib.compress(bytes(raw), level)
    png += chunk(b"IDAT", zdata)
    png += chunk(b"IEND", b"")
    with open(os.path.join(OUT, name + ".png"), "wb") as fh:
        fh.write(png)
    return bytes(raw)


def to565(r, g, b):
    return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)


def expect(pixels):
    """pixels: list of (r,g,b,a) 8-bit tuples -> u16 bytes"""
    out = bytearray()
    for r, g, b, a in pixels:
        if a != 255:
            ia = 255 - a
            r = (r * a + 255 * ia + 127) // 255
            g = (g * a + 255 * ia + 127) // 255
            b = (b * a + 255 * ia + 127) // 255
        out += struct.pack("<H", to565(r, g, b))
    return bytes(out)


def save_expect(name, pixels):
    with open(os.path.join(OUT, name + ".u16"), "wb") as fh:
        fh.write(expect(pixels))


def pattern_rgb(w, h, seed=0):
    px = []
    for y in range(h):
        for x in range(w):
            px.append(((x * 7 + seed) & 0xFF, (y * 11 + x) & 0xFF,
                       ((x + y) * 5 + seed * 3) & 0xFF, 255))
    return px


def rows_of(px, w, h, ch, conv):
    rows = []
    for y in range(h):
        row = []
        for x in range(w):
            row.extend(conv(px[y * w + x]))
        rows.append(row)
    return rows


manifest = []


def add(name, w, h):
    manifest.append(f"{name} {w} {h}")


# --- 1. gray8, all filters cycling ---
w, h = 37, 23
px = [((x * 6 + y * 9) & 0xFF,) * 3 + (255,)
      for y in range(h) for x in range(w)]
write_png("gray8", w, h, 0, 8, rows_of(px, w, h, 1, lambda p: [p[0]]))
save_expect("gray8", px)
add("gray8", w, h)

# --- 2. gray16 ---
w, h = 19, 11
px16 = [(x * 3000 + y * 5000) & 0xFFFF for y in range(h) for x in range(w)]
write_png("gray16", w, h, 0, 16,
          [[v for v in px16[y * w:(y + 1) * w]] for y in range(h)])
save_expect("gray16", [(v >> 8,) * 3 + (255,) for v in px16])
add("gray16", w, h)

# --- 3. gray1 checker ---
w, h = 16, 8
bits = [(x + y) & 1 for y in range(h) for x in range(w)]
write_png("gray1", w, h, 0, 1,
          [bits[y * w:(y + 1) * w] for y in range(h)], filters=[0])
save_expect("gray1", [(v * 255,) * 3 + (255,) for v in bits])
add("gray1", w, h)

# --- 4. gray2 ---
w, h = 14, 6
vals = [(x + y * 2) & 3 for y in range(h) for x in range(w)]
write_png("gray2", w, h, 0, 2,
          [vals[y * w:(y + 1) * w] for y in range(h)], filters=[0])
save_expect("gray2", [(v * 85,) * 3 + (255,) for v in vals])
add("gray2", w, h)

# --- 5. rgb8, all filters ---
w, h = 37, 23
px = pattern_rgb(w, h, 3)
write_png("rgb8", w, h, 2, 8, rows_of(px, w, h, 3, lambda p: list(p[:3])))
save_expect("rgb8", px)
add("rgb8", w, h)

# --- 6. rgb16 ---
w, h = 13, 7
px16 = [((x * 4000) & 0xFFFF, (y * 9000) & 0xFFFF,
         ((x + y) * 7000) & 0xFFFF) for y in range(h) for x in range(w)]
write_png("rgb16", w, h, 2, 16,
          [[c for pxv in px16[y * w:(y + 1) * w] for c in pxv]
           for y in range(h)])
save_expect("rgb16", [(r >> 8, g >> 8, b >> 8, 255)
                      for r, g, b in px16])
add("rgb16", w, h)

# --- 7. rgba8 (alpha gradient) ---
w, h = 31, 17
px = [((x * 8) & 0xFF, (y * 15) & 0xFF, 128, (x * 255) // max(1, w - 1))
      for y in range(h) for x in range(w)]
write_png("rgba8", w, h, 6, 8, rows_of(px, w, h, 4, lambda p: list(p)))
save_expect("rgba8", px)
add("rgba8", w, h)

# --- 8. gray+alpha8 ---
w, h = 21, 9
px = [((x * 12) & 0xFF, (x * 12) & 0xFF, (x * 12) & 0xFF,
       255 - ((y * 255) // max(1, h - 1)))
      for y in range(h) for x in range(w)]
write_png("ga8", w, h, 4, 8,
          rows_of(px, w, h, 2, lambda p: [p[0], p[3]]))
save_expect("ga8", px)
add("ga8", w, h)

# --- 9. palette8 (16 entries) ---
w, h = 29, 13
pal = []
for i in range(16):
    pal += [i * 17, 255 - i * 17, (i * 37) & 0xFF]
idx = [(x + y * 3) & 15 for y in range(h) for x in range(w)]
write_png("pal8", w, h, 3, 8,
          [idx[y * w:(y + 1) * w] for y in range(h)], palette=pal)
save_expect("pal8", [(pal[i * 3], pal[i * 3 + 1], pal[i * 3 + 2], 255)
                     for i in idx])
add("pal8", w, h)

# --- 10. palette4 (12 entries) ---
w, h = 18, 10
pal = []
for i in range(12):
    pal += [(i * 23) & 0xFF, (i * 41) & 0xFF, 200 - i * 9]
idx = [(x * 2 + y) % 12 for y in range(h) for x in range(w)]
write_png("pal4", w, h, 3, 4,
          [idx[y * w:(y + 1) * w] for y in range(h)], palette=pal,
          filters=[0, 2])
save_expect("pal4", [(pal[i * 3], pal[i * 3 + 1], pal[i * 3 + 2], 255)
                     for i in idx])
add("pal4", w, h)

# --- 11. palette1 ---
w, h = 24, 6
pal = [10, 20, 30, 240, 230, 220]
idx = [(x // 3 + y) & 1 for y in range(h) for x in range(w)]
write_png("pal1", w, h, 3, 1,
          [idx[y * w:(y + 1) * w] for y in range(h)], palette=pal,
          filters=[0])
save_expect("pal1", [(pal[i * 3], pal[i * 3 + 1], pal[i * 3 + 2], 255)
                     for i in idx])
add("pal1", w, h)

# --- 12. rgb8, DEFLATE stored blocks (level 0) ---
w, h = 23, 9
px = pattern_rgb(w, h, 9)
write_png("rgb8_stored", w, h, 2, 8,
          rows_of(px, w, h, 3, lambda p: list(p[:3])), level=0)
save_expect("rgb8_stored", px)
add("rgb8_stored", w, h)

# --- 13. rgb8, fixed Huffman ---
w, h = 23, 9
px = pattern_rgb(w, h, 21)
write_png("rgb8_fixed", w, h, 2, 8,
          rows_of(px, w, h, 3, lambda p: list(p[:3])),
          strategy=zlib.Z_FIXED)
save_expect("rgb8_fixed", px)
add("rgb8_fixed", w, h)

# --- 14. rgb8 larger, level 9 (dynamic Huffman expected) ---
w, h = 128, 96
px = []
for y in range(h):
    for x in range(w):
        v = (x ^ y) * 3 & 0xFF
        px.append((v, (x * x + y) & 0xFF, (255 - x * 2) & 0xFF, 255))
write_png("rgb8_dyn", w, h, 2, 8,
          rows_of(px, w, h, 3, lambda p: list(p[:3])), level=9)
save_expect("rgb8_dyn", px)
add("rgb8_dyn", w, h)

# --- 15/16. Pillow-written: interlaced RGBA + optimized RGB ---
from PIL import Image
w, h = 26, 14
img = Image.new("RGBA", (w, h))
img.putdata([((x * 9) & 0xFF, (y * 18) & 0xFF, (x + y * 2) & 0xFF,
              (x * 255) // (w - 1)) for y in range(h) for x in range(w)])
img.save(os.path.join(OUT, "pillow_interlaced.png"), interlace=1)
back = Image.open(os.path.join(OUT, "pillow_interlaced.png"))
save_expect("pillow_interlaced", list(back.convert("RGBA").getdata()))
add("pillow_interlaced", w, h)

w, h = 40, 24
img = Image.new("RGB", (w, h))
img.putdata([((x * 6 + y * 3) & 0xFF, (x * y) & 0xFF, (200 - y * 8) & 0xFF)
             for y in range(h) for x in range(w)])
img.save(os.path.join(OUT, "pillow_rgb.png"), optimize=True)
back = Image.open(os.path.join(OUT, "pillow_rgb.png"))
save_expect("pillow_rgb", [(r, g, b, 255)
                           for r, g, b in back.convert("RGB").getdata()])
add("pillow_rgb", w, h)

with open(os.path.join(OUT, "manifest.txt"), "w") as fh:
    fh.write("\n".join(manifest) + "\n")

# --- guest selftest vectors (tiny, embedded in the image) ---
tests = []
# rgb8 4x3, distinct colors
spx = [(255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 0),
       (0, 255, 255), (255, 0, 255), (128, 128, 128), (255, 128, 0),
       (0, 128, 255), (64, 32, 16), (255, 255, 255), (0, 0, 0)]
raw = bytearray()
for y in range(3):
    raw.append(0)
    for x in range(4):
        raw += bytes(spx[y * 4 + x])
png = bytearray(b"\x89PNG\r\n\x1a\n")
png += chunk(b"IHDR", struct.pack(">IIBBBBB", 4, 3, 8, 2, 0, 0, 0))
png += chunk(b"IDAT", zlib.compress(bytes(raw)))
png += chunk(b"IEND", b"")
tests.append(("rgb4x3", bytes(png), 4, 3,
              [to565(r, g, b) for r, g, b in spx]))
# palette4 4x2
pal = [200, 0, 0, 0, 200, 0, 0, 0, 200, 30, 30, 30]
idx = [0, 1, 2, 3, 3, 2, 1, 0]
raw = bytearray()
for y in range(2):
    raw.append(0)
    raw.append((idx[y * 4] << 4) | idx[y * 4 + 1])
    raw.append((idx[y * 4 + 2] << 4) | idx[y * 4 + 3])
png = bytearray(b"\x89PNG\r\n\x1a\n")
png += chunk(b"IHDR", struct.pack(">IIBBBBB", 4, 2, 4, 3, 0, 0, 0))
png += chunk(b"PLTE", bytes(pal))
png += chunk(b"IDAT", zlib.compress(bytes(raw)))
png += chunk(b"IEND", b"")
tests.append(("pal4x2", bytes(png), 4, 2,
              [to565(pal[i * 3], pal[i * 3 + 1], pal[i * 3 + 2])
               for i in idx]))
# rgba8 2x2 with alpha (composite over white)
spx = [(255, 0, 0, 255), (0, 255, 0, 128), (0, 0, 255, 0),
       (100, 150, 200, 64)]
raw = bytearray()
for y in range(2):
    raw.append(0)
    for x in range(2):
        raw += bytes(spx[y * 2 + x])
png = bytearray(b"\x89PNG\r\n\x1a\n")
png += chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 2, 8, 6, 0, 0, 0))
png += chunk(b"IDAT", zlib.compress(bytes(raw)))
png += chunk(b"IEND", b"")
exp = []
for r, g, b, a in spx:
    ia = 255 - a
    exp.append(to565((r * a + 255 * ia + 127) // 255,
                     (g * a + 255 * ia + 127) // 255,
                     (b * a + 255 * ia + 127) // 255))
tests.append(("rgba2x2", bytes(png), 2, 2, exp))

hdr = ["/* png_test_data.h - guest PNG selftest vectors.",
       "   Generated by tools/gen-png-tests.py; do not edit.",
       "   Three tiny PNGs with their expected RGB565 pixels,",
       "   decoded at boot by png_selftest() (WEB-S2). */",
       ""]
for name, data, w, h, exp565 in tests:
    hdr.append(f"static const u8 pngtest_{name}[{len(data)}] = {{")
    for i in range(0, len(data), 12):
        hdr.append("    " + ",".join(str(b) for b in data[i:i + 12]) + ",")
    hdr.append("};")
    hdr.append(f"static const u16 pngtest_{name}_px[{len(exp565)}] = {{")
    for i in range(0, len(exp565), 6):
        hdr.append("    " + ",".join(
            f"0x{v:04x}" for v in exp565[i:i + 6]) + ",")
    hdr.append("};")
    hdr.append(f"#define PNGTEST_{name.upper()}_W {w}")
    hdr.append(f"#define PNGTEST_{name.upper()}_H {h}")
    hdr.append("")
with open(os.path.join(ROOT, "arm64-p1", "png_test_data.h"), "w") as fh:
    fh.write("\n".join(hdr))

# --- report DEFLATE block kinds present in the suite ---
def first_btype(path):
    data = open(path, "rb").read()
    pos = 8
    while pos < len(data):
        ln = struct.unpack(">I", data[pos:pos + 4])[0]
        if data[pos + 4:pos + 8] == b"IDAT":
            z = data[pos + 8:pos + 8 + ln]
            bits = z[2] | ((z[3] & 1) << 8)
            return (bits >> 1) & 3
        pos += 12 + ln
    return None


kinds = {}
for line in manifest:
    name = line.split()[0]
    kinds.setdefault(first_btype(os.path.join(OUT, name + ".png")),
                     []).append(name)
print(f"pngtests: {len(manifest)} files in {OUT}")
for k in sorted(kinds, key=lambda v: -1 if v is None else v):
    print(f"  BTYPE={k}: {', '.join(kinds[k])}")
print("png_test_data.h written")
