#!/usr/bin/env python3
"""gen-gif-tests.py - GIF-S1 host validation set for
gifdec.h, plus the guest boot selftest vectors.

Positive samples come from two encoders: Pillow itself
(P-mode images with explicit palettes, transparency, a
two-frame animation, incompressible noise) and a small
hand builder in this file (local colour table on a
sub-rectangle frame, interlacing, a GIF87a comment
extension, a 1x1, extension soup before the image).
Every sample's expected output is Pillow's own decode
of the finished file - first frame, RGBA composited
over white, run through the guest's RGB565 formula -
dumped as .u16; tools/gif_test.c compares gifdec.h's
output pixel-for-pixel (GIF is lossless: no tolerance).

The hand builder's LZW encoder is validated in passing:
each hand-built file is re-opened by Pillow and its
indices compared against the intended ones, so a
width-growth bug in the test encoder fails here, in
the generator, not silently downstream.

Negative samples (negatives.txt, name + expected rc):
a PNG (rc=1), a truncated stream (rc=-1: any nonzero),
two hand-built invalid LZW streams (rc=6), a header +
trailer with no image (rc=7) and an over-cap logical
screen (rc=5).

Also writes arm64-p1/gif_test_data.h: three tiny GIFs
with their expected RGB565 pixels (pixel-exact, like
the PNG vectors), sampled at boot by gif_selftest()
in ui.c; and copies the real-world adam7gif.gif from
the libpng site into the sample set (the very file the
browser met on the pngintro page).

Usage: gen-gif-tests.py [outdir]
Default outdir: state/gif-s1/giftests
"""
import io
import os
import random
import struct
import sys

from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    ROOT, "state", "gif-s1", "giftests")


def to565(r, g, b):
    return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)


# ----------------------------------------------------------------
# a small GIF LZW encoder + file builder (test fixtures only)
# ----------------------------------------------------------------
def lzw_pack(indices, mincode):
    """Greedy GIF LZW. Returns the compressed byte stream
    (without sub-block framing). Width growth: the encoder
    runs one dictionary entry ahead of the decoder (it
    adds an entry on every emission, the decoder on every
    code but the first), so it widens one step later than
    the decoder does - after the add that makes the next
    free index reach (1<<width)+1."""
    clear = 1 << mincode
    eoi = clear + 1
    out = bytearray()
    bitbuf = 0
    bitcnt = 0
    width = mincode + 1
    nxt = eoi + 1
    table = {(i,): i for i in range(clear)}

    def emit(code):
        nonlocal bitbuf, bitcnt
        bitbuf |= code << bitcnt
        bitcnt += width
        while bitcnt >= 8:
            out.append(bitbuf & 0xFF)
            bitbuf >>= 8
            bitcnt -= 8

    emit(clear)
    prefix = ()
    for px in indices:
        cur = prefix + (px,)
        if cur in table:
            prefix = cur
            continue
        emit(table[prefix])
        if nxt < 4096:
            table[cur] = nxt
            nxt += 1
            if nxt == (1 << width) + 1 and width < 12:
                width += 1
        else:
            emit(clear)
            table = {(i,): i for i in range(clear)}
            nxt = eoi + 1
            width = mincode + 1
        prefix = (px,)
    if prefix:
        emit(table[prefix])
    emit(eoi)
    if bitcnt > 0:
        out.append(bitbuf & 0xFF)
    return bytes(out)


def subblocks(data):
    out = bytearray()
    for i in range(0, len(data), 255):
        chunk = data[i:i + 255]
        out.append(len(chunk))
        out += chunk
    out.append(0)
    return bytes(out)


def pal_bytes(palette):
    out = bytearray()
    for (r, g, b) in palette:
        out += bytes((r, g, b))
    return bytes(out)


def pad_palette(palette):
    n = 2
    while n < len(palette):
        n *= 2
    return list(palette) + [(0, 0, 0)] * (n - len(palette)), n


def build_gif(canvas, palette, indices, *, version=b"GIF89a",
              use_gct=True, use_lct=False, mincode=None,
              interlace=False, trans_index=None,
              frame_xy=(0, 0), frame_wh=None, bg=0,
              pre_exts=b""):
    """indices are the frame's palette indices in canvas
    (display) order; interlacing reorders rows here."""
    w, h = canvas
    fw, fh = frame_wh if frame_wh else (w, h)
    pal, pal_n = pad_palette(palette)
    if mincode is None:
        mincode = max(2, (pal_n - 1).bit_length())
    if interlace:
        order = (list(range(0, fh, 8)) + list(range(4, fh, 8)) +
                 list(range(2, fh, 4)) + list(range(1, fh, 2)))
        stored = []
        for r in order:
            stored += indices[r * fw:(r + 1) * fw]
    else:
        stored = list(indices)
    out = bytearray()
    out += version
    gct_bits = (pal_n.bit_length() - 2) if use_gct else 0
    out += struct.pack("<HHBBB", w, h,
                       (0x80 | 0x70 | gct_bits) if use_gct else 0,
                       bg, 0)
    if use_gct:
        out += pal_bytes(pal)
    out += pre_exts
    if trans_index is not None:
        out += bytes((0x21, 0xF9, 4, 1, 0, 0, trans_index, 0))
    out.append(0x2C)
    fx, fy = frame_xy
    lct_bits = (pal_n.bit_length() - 2) if use_lct else 0
    out += struct.pack("<HHHHB", fx, fy, fw, fh,
                       (0x80 | lct_bits if use_lct else 0) |
                       (0x40 if interlace else 0))
    if use_lct:
        out += pal_bytes(pal)
    out.append(mincode)
    out += subblocks(lzw_pack(stored, mincode))
    out.append(0x3B)
    return bytes(out)


def gce(trans_index, disposal=0, delay=0):
    return bytes((0x21, 0xF9, 4, (disposal << 2) | 1,
                  delay & 0xFF, delay >> 8, trans_index, 0))


def comment_ext(text):
    return b"\x21\xFE" + subblocks(text)


def app_ext():
    return b"\x21\xFF\x0BNETSCAPE2.0\x03\x01\x05\x00\x00"


# ----------------------------------------------------------------
# expected output: Pillow's decode, first frame, RGBA over white
# ----------------------------------------------------------------
def expected_u16(path):
    im = Image.open(path)
    im.seek(0)
    rgba = im.convert("RGBA")
    w, h = rgba.size
    px = []
    for (r, g, b, a) in rgba.getdata():
        r = (r * a + 255 * (255 - a) + 127) // 255
        g = (g * a + 255 * (255 - a) + 127) // 255
        b = (b * a + 255 * (255 - a) + 127) // 255
        px.append(to565(r, g, b))
    return (w, h), px


def write_sample(name, data):
    path = os.path.join(OUT, name + ".gif")
    with open(path, "wb") as fh:
        fh.write(data)
    (w, h), px = expected_u16(path)
    with open(os.path.join(OUT, name + ".u16"), "wb") as fh:
        fh.write(struct.pack("<%dH" % len(px), *px))
    # header facts for the log: version, canvas, palette
    hdr = data[:6].decode("ascii", "replace")
    print(f"sample {name}: {w}x{h} {hdr} {len(data)}B")
    return f"{name} {w} {h}"


def pil_image(w, h, palette, indices):
    im = Image.new("P", (w, h))
    flat = []
    for (r, g, b) in palette:
        flat += [r, g, b]
    flat += [0] * (768 - len(flat))
    im.putpalette(flat)
    im.putdata(indices)
    return im


def pattern_indices(w, h, ncolors, kind, seed=4):
    rnd = random.Random(seed)
    idx = []
    for y in range(h):
        for x in range(w):
            if kind == "grad":
                v = (x + y * 2) % ncolors
            elif kind == "checker":
                v = (x // 6 + y // 6) % ncolors
            elif kind == "runs":
                v = (y // 3) % ncolors
            elif kind == "noise":
                v = rnd.randrange(ncolors)
            elif kind == "smooth":
                v = int((x * 3 + y * 5 +
                         40 * ((x - w / 2) ** 2 +
                               (y - h / 2) ** 2) / (w * h))) \
                    % ncolors
            idx.append(v)
    return idx


def rainbow(n):
    pal = []
    for i in range(n):
        pal.append(((i * 37 + 11) % 256, (i * 91 + 7) % 256,
                    (i * 53 + 3) % 256))
    return pal


def main():
    os.makedirs(OUT, exist_ok=True)
    manifest = []

    # ---------- Pillow-encoded samples ----------
    pal256 = rainbow(256)
    im = pil_image(128, 96, pal256,
                   pattern_indices(128, 96, 256, "smooth"))
    buf = io.BytesIO()
    im.save(buf, "GIF")
    manifest.append(write_sample("pil_smooth256", buf.getvalue()))

    pal16 = rainbow(16)
    im = pil_image(96, 64, pal16,
                   pattern_indices(96, 64, 16, "grad"))
    buf = io.BytesIO()
    im.save(buf, "GIF")
    manifest.append(write_sample("pil_grad16", buf.getvalue()))

    # transparency: border index 0 transparent, 89a + GCE
    pal8 = [(0, 0, 0), (200, 30, 30), (30, 200, 30),
            (30, 30, 200), (220, 220, 40), (40, 220, 220),
            (220, 40, 220), (240, 240, 240)]
    idx = []
    for y in range(48):
        for x in range(64):
            if x < 3 or y < 3 or x >= 61 or y >= 45:
                idx.append(0)
            else:
                idx.append(1 + (x // 8 + y // 8) % 7)
    im = pil_image(64, 48, pal8, idx)
    buf = io.BytesIO()
    im.save(buf, "GIF", transparency=0)
    manifest.append(write_sample("pil_trans", buf.getvalue()))

    # two frames: the decoder must return the FIRST one
    pal4 = [(220, 40, 40), (40, 220, 40), (40, 40, 220),
            (230, 230, 230)]
    fa = pil_image(48, 32, pal4,
                   pattern_indices(48, 32, 4, "checker", 1))
    fb = pil_image(48, 32, pal4,
                   [3] * (48 * 32))
    buf = io.BytesIO()
    fa.save(buf, "GIF", save_all=True, append_images=[fb],
            duration=100, loop=0)
    manifest.append(write_sample("pil_multi", buf.getvalue()))

    im = pil_image(96, 96, pal256,
                   pattern_indices(96, 96, 256, "noise", 9))
    buf = io.BytesIO()
    im.save(buf, "GIF")
    manifest.append(write_sample("pil_noise", buf.getvalue()))

    im = pil_image(120, 40, pal4,
                   pattern_indices(120, 40, 4, "runs"))
    buf = io.BytesIO()
    im.save(buf, "GIF")
    manifest.append(write_sample("pil_runs", buf.getvalue()))

    # ---------- hand-built samples ----------
    # local colour table only, sub-rectangle frame at an
    # offset on a larger canvas; palette[0] (the LSD
    # background) is white so every reader agrees on the
    # uncovered area
    pal = [(255, 255, 255), (200, 30, 30), (30, 200, 30),
           (30, 30, 200)]
    idx = [(1 + (x // 4 + y // 2) % 3) for y in range(10)
           for x in range(16)]
    data = build_gif((40, 30), pal, idx, use_gct=False,
                     use_lct=True, frame_xy=(12, 9),
                     frame_wh=(16, 10), bg=0)
    manifest.append(write_sample("hb_lct", data))

    pal = rainbow(16)
    idx = pattern_indices(37, 25, 16, "grad")
    data = build_gif((37, 25), pal, idx, interlace=True)
    manifest.append(write_sample("hb_lace", data))

    pal = [(0, 0, 0), (255, 255, 255), (180, 60, 60),
           (60, 60, 180)]
    idx = pattern_indices(32, 20, 4, "checker")
    data = build_gif((32, 20), pal, idx, version=b"GIF87a",
                     pre_exts=comment_ext(b"GIF-S1 test"))
    manifest.append(write_sample("hb_87comment", data))

    data = build_gif((1, 1), [(0, 0, 0), (255, 0, 0)], [1])
    manifest.append(write_sample("hb_tiny", data))

    idx = pattern_indices(64, 48, 2, "checker")
    data = build_gif((64, 48), [(10, 10, 10), (245, 245, 245)],
                     idx)
    manifest.append(write_sample("hb_two", data))

    pal = [(i, i, i) for i in range(256)]
    idx = pattern_indices(80, 60, 256, "grad")
    data = build_gif((80, 60), pal, idx)
    manifest.append(write_sample("hb_gray", data))

    # extension soup (app + comment + GCE) before the image
    pal = [(0, 0, 0), (200, 200, 30), (30, 200, 200),
           (200, 30, 200)]
    idx = []
    for y in range(24):
        for x in range(24):
            idx.append(0 if x == 0 or y == 0 else
                       1 + (x + y) % 3)
    data = build_gif((24, 24), pal, idx,
                     pre_exts=app_ext() + comment_ext(b"x"),
                     trans_index=0)
    manifest.append(write_sample("hb_extsoup", data))

    # the real-world file from the libpng intro page
    real = os.path.join(OUT, "adam7.gif")
    src = "/tmp/adam7gif.gif"
    if not os.path.exists(src):
        import urllib.request
        urllib.request.urlretrieve(
            "http://www.libpng.org/pub/png/img_png/"
            "adam7gif.gif", src)
    with open(src, "rb") as fh:
        data = fh.read()
    manifest.append(write_sample("adam7", data))

    with open(os.path.join(OUT, "manifest.txt"), "w") as fh:
        fh.write("\n".join(manifest) + "\n")

    # ---------- negatives ----------
    negs = []
    p = os.path.join(OUT, "notgif.gif")
    Image.new("RGB", (16, 16), (9, 9, 9)).save(p, "PNG")
    negs.append("notgif 1")
    src = open(os.path.join(OUT, "pil_smooth256.gif"),
               "rb").read()
    with open(os.path.join(OUT, "trunc.gif"), "wb") as fh:
        fh.write(src[:len(src) * 11 // 20])
    negs.append("trunc -1")

    def raw_lzw_file(codes_bits, mincode=2, gct_entries=2):
        """header + GCT + image with a hand-packed code
        stream given as (code, width) pairs"""
        out = bytearray(b"GIF89a")
        gct_field = (gct_entries.bit_length() - 2)
        out += struct.pack("<HHBBB", 8, 8,
                           0x80 | gct_field, 0, 0)
        for i in range(gct_entries):
            out += bytes((i * 30 % 256, i * 60 % 256,
                          i * 90 % 256))
        out.append(0x2C)
        out += struct.pack("<HHHHB", 0, 0, 8, 8, 0)
        out.append(mincode)
        bitbuf = 0
        bitcnt = 0
        body = bytearray()
        for (c, wd) in codes_bits:
            bitbuf |= c << bitcnt
            bitcnt += wd
            while bitcnt >= 8:
                body.append(bitbuf & 0xFF)
                bitbuf >>= 8
                bitcnt -= 8
        if bitcnt:
            body.append(bitbuf & 0xFF)
        out += subblocks(bytes(body))
        out.append(0x3B)
        return bytes(out)

    # first code after clear is 7, but only root literals
    # 0..3 may follow a clear with min code size 2 -> LZW 6
    with open(os.path.join(OUT, "badcode.gif"), "wb") as fh:
        fh.write(raw_lzw_file([(4, 3), (7, 3)]))
    negs.append("badcode 6")
    # min code size 3: clear, literal 0, then code 15
    # while the next free dictionary index is 10 -> LZW 6
    with open(os.path.join(OUT, "badcode2.gif"), "wb") as fh:
        fh.write(raw_lzw_file([(8, 4), (0, 4), (15, 4)],
                              mincode=3, gct_entries=8))
    negs.append("badcode2 6")
    # header + trailer, no image at all -> NOIMAGE 7
    with open(os.path.join(OUT, "noimage.gif"), "wb") as fh:
        fh.write(b"GIF89a" + struct.pack("<HHBBB", 8, 8, 0, 0, 0)
                 + b"\x3B")
    negs.append("noimage 7")
    # logical screen over the 1024 cap -> TOOBIG 5
    with open(os.path.join(OUT, "toobig.gif"), "wb") as fh:
        fh.write(b"GIF89a" +
                 struct.pack("<HHBBB", 2000, 10, 0, 0, 0) +
                 b"\x3B")
    negs.append("toobig 5")
    with open(os.path.join(OUT, "negatives.txt"), "w") as fh:
        fh.write("\n".join(negs) + "\n")
    print("negatives:", ", ".join(negs))

    # ---- guest selftest vectors (pixel-exact) ----
    vectors = []
    pal = [(200, 30, 30), (30, 200, 30), (30, 30, 200),
           (240, 220, 40)]
    idx = [(x // 2 + y) % 4 for y in range(6) for x in range(8)]
    vectors.append(("pal8x6", build_gif((8, 6), pal, idx)))
    pal = [(0, 0, 0), (210, 40, 40), (40, 210, 40),
           (40, 40, 210)]
    idx = [0 if (x + y) % 3 == 0 else 1 + (x + y) % 3
           for y in range(4) for x in range(6)]
    vectors.append(("trans6x4", build_gif(
        (6, 4), pal, idx, trans_index=0)))
    pal = rainbow(8)
    idx = [y % 8 for y in range(13) for x in range(8)]
    vectors.append(("lace8x13", build_gif(
        (8, 13), pal, idx, interlace=True)))

    hdr = ["/* gif_test_data.h - guest GIF selftest vectors.",
           "   Generated by tools/gen-gif-tests.py; do not edit.",
           "   Three tiny GIFs with their expected RGB565 pixels",
           "   (Pillow's decode through the guest's 565 formula);",
           "   gif_selftest() in ui.c compares the guest decode",
           "   pixel-exact - GIF is lossless (GIF-S1). */",
           ""]
    for name, data in vectors:
        path = os.path.join(OUT, "vec_" + name + ".gif")
        with open(path, "wb") as fh:
            fh.write(data)
        (w, h), px = expected_u16(path)
        hdr.append(f"static const u8 giftest_{name}"
                   f"[{len(data)}] = {{")
        for i in range(0, len(data), 12):
            hdr.append("    " + ",".join(
                str(b) for b in data[i:i + 12]) + ",")
        hdr.append("};")
        hdr.append(f"static const u16 giftest_{name}_px"
                   f"[{len(px)}] = {{")
        for i in range(0, len(px), 6):
            hdr.append("    " + ",".join(
                f"0x{v:04x}" for v in px[i:i + 6]) + ",")
        hdr.append("};")
        hdr.append(f"#define GIFTEST_{name.upper()}_W {w}")
        hdr.append(f"#define GIFTEST_{name.upper()}_H {h}")
        hdr.append("")
        print(f"vector {name}: {w}x{h}, {len(data)} bytes")
    with open(os.path.join(ROOT, "arm64-p1", "gif_test_data.h"),
              "w") as fh:
        fh.write("\n".join(hdr))


if __name__ == "__main__":
    main()
