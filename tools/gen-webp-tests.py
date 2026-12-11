#!/usr/bin/env python3
"""gen-webp-tests.py - WEBP-S1 host validation set for
webpdec.h, plus the guest boot selftest vectors.

Positive samples: deterministic PIL-built sources encoded
as lossy WebP across sizes and qualities (photo-like
gradient+noise, sharp graphics with chroma edges, smooth
gradients, odd/tiny/wide/tall shapes, very low and very
high quality, one VP8X+ALPH file whose alpha the guest
ignores). For each, the reference decode is Pillow's
(libwebp) itself, dumped as raw RGB888 (.rgb); the C
harness (tools/webp_test.c) decodes with the same
webpdec.h the guest runs and grades per-channel error.

A small independent Python VP8 bit-reader parses each
file's frame/segment/filter headers and prints a
coverage table (partitions, segments, filter type,
i4x4 usage is inside the entropy stream and not
reported) so the set's feature coverage is explicit,
not assumed.

Negative samples (negatives.txt, name + expected rc):
a PNG (rc=1), a lossless VP8L file (rc=4), an
over-cap width (rc=5) and a mid-stream truncation
(rc=-1: any nonzero).

Also writes arm64-p1/webp_test_data.h: three tiny WebPs
with their expected RGB565 pixels (Pillow decode run
through the guest's 565 formula), sampled at boot by
webp_selftest() in ui.c, and state/webp-s1/demo.webp:
the controlled browser demo image for web-test-site.py
(160x100 quadrant pattern, q88).

Usage: gen-webp-tests.py [outdir]
Default outdir: state/webp-s1/webptests
"""
import io
import os
import random
import struct
import sys

from PIL import Image, ImageDraw, ImageFilter

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    ROOT, "state", "webp-s1", "webptests")


def grad_image(w, h):
    im = Image.new("RGB", (w, h))
    px = im.load()
    for y in range(h):
        for x in range(w):
            px[x, y] = (x * 255 // max(w - 1, 1),
                        y * 255 // max(h - 1, 1),
                        (x + y) * 255 // max(w + h - 2, 1))
    return im


def photo_image(w, h, seed=7):
    """Photo-like: blurred color blobs + fine noise +
    a few sharp shapes on top."""
    rnd = random.Random(seed)
    im = Image.new("RGB", (w, h))
    d = ImageDraw.Draw(im)
    for _ in range(28):
        cx, cy = rnd.randrange(w), rnd.randrange(h)
        r = rnd.randrange(10, max(12, min(w, h) // 2))
        col = (rnd.randrange(256), rnd.randrange(256),
               rnd.randrange(256))
        d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=col)
    im = im.filter(ImageFilter.GaussianBlur(radius=3))
    px = im.load()
    for y in range(h):
        for x in range(w):
            r, g, b = px[x, y]
            n = rnd.randrange(-14, 15)
            px[x, y] = (max(0, min(255, r + n)),
                        max(0, min(255, g + n)),
                        max(0, min(255, b + n)))
    d = ImageDraw.Draw(im)
    d.rectangle([w // 8, h // 8, w // 3, h // 3],
                outline=(255, 255, 0), width=2)
    d.line([0, h - 1, w - 1, 0], fill=(0, 255, 255), width=2)
    return im


def graphics_image(w, h):
    """Flat blocks with hard chroma edges (red/blue
    neighbours) - the chroma upsampling discriminator."""
    im = Image.new("RGB", (w, h))
    d = ImageDraw.Draw(im)
    cols = [(255, 0, 0), (0, 0, 255), (0, 200, 0),
            (255, 255, 0), (255, 0, 255), (0, 255, 255),
            (240, 240, 240), (16, 16, 16)]
    bw = w // 4
    bh = h // 2
    for i, c in enumerate(cols):
        d.rectangle([(i % 4) * bw, (i // 4) * bh,
                     (i % 4 + 1) * bw - 1, (i // 4 + 1) * bh - 1],
                    fill=c)
    d.line([0, 0, w - 1, h - 1], fill=(255, 128, 0), width=1)
    d.line([w - 1, 0, 0, h - 1], fill=(128, 0, 255), width=1)
    return im


def smooth_image(w, h):
    """Very smooth two-axis gradient - the dithering
    discriminator (dither would add visible noise)."""
    im = Image.new("RGB", (w, h))
    px = im.load()
    for y in range(h):
        for x in range(w):
            px[x, y] = (100 + x * 60 // max(w - 1, 1),
                        90 + y * 70 // max(h - 1, 1),
                        140)
    return im


# ---------- minimal VP8 header bit-reader (coverage) ----------
class BoolDec:
    def __init__(self, data):
        self.buf = data
        self.value = 0
        self.count = -8
        self.range = 255
        self.pos = 0
        self._fill()

    def _fill(self):
        while self.count <= 48:
            shift = 48 - self.count
            if self.pos < len(self.buf):
                self.value |= self.buf[self.pos] << shift
                self.pos += 1
                self.count += 8
            else:
                self.count += 0x40000000
                break

    def bit(self, prob):
        if self.count < 0:
            self._fill()
        split = 1 + (((self.range - 1) * prob) >> 8)
        bigsplit = split << 56
        if self.value >= bigsplit:
            self.range -= split
            self.value -= bigsplit
            bit = 1
        else:
            self.range = split
            bit = 0
        shift = 0
        r = self.range
        while (r << shift) < 128:
            shift += 1
        self.range = r << shift
        self.value = (self.value << shift) & (2**64 - 1)
        self.count -= shift
        return bit

    def value_bits(self, n):
        v = 0
        for _ in range(n):
            v = (v << 1) | self.bit(128)
        return v

    def signed(self, n):
        v = self.value_bits(n)
        return -v if self.bit(128) else v


def vp8_header_info(webp_bytes):
    """Parse just enough of the VP8 frame header to
    report feature coverage. Returns a dict."""
    # find the VP8 chunk
    pos = 12
    frame = None
    while pos + 8 <= len(webp_bytes):
        tag = webp_bytes[pos:pos + 4]
        size = struct.unpack("<I", webp_bytes[pos + 4:pos + 8])[0]
        if tag == b"VP8 ":
            frame = webp_bytes[pos + 8:pos + 8 + size]
            break
        pos += 8 + size + (size & 1)
    if frame is None or len(frame) < 10:
        return {"err": "no frame"}
    bits = frame[0] | (frame[1] << 8) | (frame[2] << 16)
    info = {"key": not (bits & 1),
            "part0": bits >> 5,
            "w": (frame[6] | (frame[7] << 8)) & 0x3fff,
            "h": (frame[8] | (frame[9] << 8)) & 0x3fff}
    br = BoolDec(frame[10:10 + (bits >> 5)])
    br.bit(128)  # colorspace
    br.bit(128)  # clamp
    use_seg = br.bit(128)
    info["segments"] = 0
    if use_seg:
        upd_map = br.bit(128)
        if br.bit(128):
            br.bit(128)
            for _ in range(4):
                if br.bit(128):
                    br.signed(7)
            for _ in range(4):
                if br.bit(128):
                    br.signed(6)
        if upd_map:
            for _ in range(3):
                if br.bit(128):
                    br.value_bits(8)
        info["segments"] = "map" if upd_map else "hdr"
    info["simple"] = br.bit(128)
    info["level"] = br.value_bits(6)
    info["sharp"] = br.value_bits(3)
    if br.bit(128):
        if br.bit(128):
            for _ in range(4):
                if br.bit(128):
                    br.signed(6)
            for _ in range(4):
                if br.bit(128):
                    br.signed(6)
    info["partitions"] = 1 << br.value_bits(2)
    info["filter"] = 0 if info["level"] == 0 else (
        1 if info["simple"] else 2)
    return info


SAMPLES = [
    # name, image, quality
    ("photo240", photo_image(240, 160), 80),
    ("photo320", photo_image(320, 240, seed=11), 75),
    ("graphics", graphics_image(200, 120), 90),
    ("smooth", smooth_image(256, 144), 85),
    ("grad", grad_image(180, 120), 70),
    ("small16", photo_image(16, 16, seed=3), 80),
    ("tiny7x5", graphics_image(28, 20).crop((0, 0, 7, 5)), 80),
    ("wide", photo_image(640, 48, seed=5), 80),
    ("tall", photo_image(48, 640, seed=6), 80),
    ("odd333", photo_image(333, 111, seed=9), 80),
    ("lowq", photo_image(200, 150, seed=13), 8),
    ("hiq", photo_image(200, 150, seed=13), 100),
    ("big", photo_image(1024, 768, seed=17), 82),
    ("gray", photo_image(160, 120, seed=19).convert("L")
     .convert("RGB"), 80),
]


def save_sample(name, im, q, extra=None):
    path = os.path.join(OUT, name + ".webp")
    kw = {"quality": q, "method": 4}
    if extra:
        kw.update(extra)
    im.save(path, "WEBP", **kw)
    raw = open(path, "rb").read()
    ref = Image.open(io.BytesIO(raw)).convert("RGB")
    with open(os.path.join(OUT, name + ".rgb"), "wb") as f:
        f.write(ref.tobytes())
    return ref.size, vp8_header_info(raw)


def main():
    os.makedirs(OUT, exist_ok=True)
    lines = []
    cover = []
    for name, im, q in SAMPLES:
        (w, h), info = save_sample(name, im, q)
        lines.append(f"{name} {w} {h}")
        cover.append((name, info))
    # VP8X + ALPH: RGBA source with real transparency
    rgba = photo_image(120, 90, seed=23).convert("RGBA")
    px = rgba.load()
    for y in range(rgba.size[1]):
        for x in range(rgba.size[0]):
            r, g, b, a = px[x, y]
            px[x, y] = (r, g, b, 128 if (x // 10) % 2 else 255)
    (w, h), info = save_sample("alpha", rgba, 85)
    lines.append(f"alpha {w} {h}")
    cover.append(("alpha", info))
    # extra fixtures produced by the helper encoders
    # (tools/webp-enc/): libwebp with an explicit filter
    # type / sharpness, and libvpx frames wrapped into
    # WebP for multi-partition coverage. They live in
    # state/webp-s1/extra/; when present they join the
    # manifest with a Pillow reference dump.
    extra_dir = os.path.join(ROOT, "state", "webp-s1",
                             "extra")
    if os.path.isdir(extra_dir):
        for fn in sorted(os.listdir(extra_dir)):
            if not fn.endswith(".webp"):
                continue
            name = fn[:-5]
            raw = open(os.path.join(extra_dir, fn),
                       "rb").read()
            with open(os.path.join(OUT, fn), "wb") as f:
                f.write(raw)
            ref = Image.open(io.BytesIO(raw)).convert("RGB")
            with open(os.path.join(OUT, name + ".rgb"),
                      "wb") as f:
                f.write(ref.tobytes())
            w, h = ref.size
            lines.append(f"{name} {w} {h}")
            cover.append((name, vp8_header_info(raw)))
    with open(os.path.join(OUT, "manifest.txt"), "w") as f:
        f.write("\n".join(lines) + "\n")

    # negatives
    negs = []
    png = grad_image(64, 48)
    ppath = os.path.join(OUT, "notwebp.webp")
    png.save(ppath, "PNG")
    negs.append("notwebp 1")
    ll = photo_image(120, 90, seed=29)
    ll.save(os.path.join(OUT, "lossless.webp"), "WEBP",
            lossless=True)
    negs.append("lossless 4")
    big = photo_image(1030, 40, seed=31)
    big.save(os.path.join(OUT, "toobig.webp"), "WEBP",
             quality=80)
    negs.append("toobig 5")
    raw = open(os.path.join(OUT, "photo240.webp"), "rb").read()
    with open(os.path.join(OUT, "trunc.webp"), "wb") as f:
        f.write(raw[:len(raw) * 3 // 5])
    negs.append("trunc -1")
    with open(os.path.join(OUT, "negatives.txt"), "w") as f:
        f.write("\n".join(negs) + "\n")

    print("coverage (PIL/libwebp encoder output):")
    for name, info in cover:
        print(f"  {name}: {info}")

    # ---- guest boot selftest vectors ----
    vecs = [
        ("photo24", photo_image(24, 16, seed=41), 85),
        ("gfx16", graphics_image(16, 16), 90),
        ("grad32", grad_image(32, 8), 80),
    ]
    out = ["/* webp_test_data.h - WEBP-S1 guest boot "
           "selftest vectors.",
           "   Generated by tools/gen-webp-tests.py: tiny "
           "lossy WebPs plus",
           "   their expected RGB565 pixels (Pillow decode "
           "through the",
           "   guest's 565 truncation formula). */", ""]
    for name, im, q in vecs:
        buf = io.BytesIO()
        im.save(buf, "WEBP", quality=q, method=4)
        data = buf.getvalue()
        ref = Image.open(io.BytesIO(data)).convert("RGB")
        w, h = ref.size
        px = ref.load()
        vals = []
        for y in range(h):
            for x in range(w):
                r, g, b = px[x, y]
                vals.append(((r >> 3) << 11) | ((g >> 2) << 5)
                            | (b >> 3))
        uname = name.upper()
        out.append(f"#define WEBPTEST_{uname}_W {w}")
        out.append(f"#define WEBPTEST_{uname}_H {h}")
        out.append(f"static const u8 webptest_{name}[] = {{")
        for i in range(0, len(data), 12):
            out.append("    " + ", ".join(
                f"0x{b:02x}" for b in data[i:i + 12]) + ",")
        out.append("};")
        out.append(f"static const u16 webptest_{name}_px[] = {{")
        for i in range(0, len(vals), 8):
            out.append("    " + ", ".join(
                f"0x{v:04x}" for v in vals[i:i + 8]) + ",")
        out.append("};")
        out.append("")
    with open(os.path.join(ROOT, "arm64-p1",
                           "webp_test_data.h"), "w") as f:
        f.write("\n".join(out))

    # ---- browser demo fixture ----
    demo = Image.new("RGB", (160, 100))
    d = ImageDraw.Draw(demo)
    d.rectangle([0, 0, 79, 49], fill=(216, 32, 32))
    d.rectangle([80, 0, 159, 49], fill=(32, 200, 32))
    d.rectangle([0, 50, 79, 99], fill=(32, 32, 216))
    d.rectangle([80, 50, 159, 99], fill=(232, 200, 32))
    for x in range(160):
        v = x * 255 // 159
        d.line([x, 44, x, 55], fill=(v, v, v))
    demo.save(os.path.join(ROOT, "state", "webp-s1",
                           "demo.webp"), "WEBP", quality=88,
              method=4)
    print("wrote manifest, negatives, webp_test_data.h, "
          "demo.webp")


if __name__ == "__main__":
    main()
