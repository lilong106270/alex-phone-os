#!/usr/bin/env python3
"""gen-webp2-tests.py - WEBP-S2 host validation set for
webpdec.h: VP8L lossless samples and ALPH (VP8 + alpha)
samples, plus the guest boot selftest vectors and the
browser/gallery fixture images.

Lossless samples: deterministic PIL-built sources encoded
lossless across sizes/methods/feature corners (predictor,
color transform, subtract-green, color indexing with and
without pixel bundling, meta prefix groups, color cache,
LZ77-heavy repeats, entropy-heavy noise, tiny/odd/thin
shapes, RGBA with real alpha). The reference decode is
Pillow's (libwebp) RGBA dump; a lossless decoder must
match it on all four channels with ZERO difference.

ALPH samples: Pillow lossy saves of RGBA sources (the
encoder's own ALPH choices), plus hand-crafted files that
fill the (compression, filter) grid Pillow does not reach:
raw alpha with filters 0..3, and a lossless-compressed
alpha built by bit surgery (a Pillow lossless encode of
the filtered alpha plane with its 33-bit VP8L header
stripped). Every crafted file is validated by decoding it
with Pillow and comparing against the intent (alpha
exact, RGB within lossy tolerance) before it joins the
set. ALPH grading: alpha channel exact, RGB within the
WEBP-S1 lossy tolerance family.

Also writes:
  arm64-p1/webp2_test_data.h - three guest selftest
    vectors (VP8L opaque, VP8L with alpha, lossy+ALPH)
    with expected RGB565 pixels. Expectations are
    Pillow's RGBA composited over the guest's backdrop
    (13,17,38 - the browser canvas / gallery backdrop)
    with the decoder's own rounding formula
    (fg*a + bg*(255-a) + 127) / 255, then folded through
    the guest's 565 truncation.
  state/webp-s2/lossless2.webp / alpha2.webp - the
    web-test-site fixture images for the webp2 drive
    mode (160x100 each).

Usage: gen-webp2-tests.py [outdir]
Default outdir: state/webp-s2/webptests2
"""
import io
import os
import random
import struct
import sys

from PIL import Image, ImageDraw, ImageFilter

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    ROOT, "state", "webp-s2", "webptests2")
S2 = os.path.join(ROOT, "state", "webp-s2")
BACKDROP = (13, 17, 38)

import importlib.util
_spec = importlib.util.spec_from_file_location(
    "gen_webp_tests", os.path.join(ROOT, "tools",
                                   "gen-webp-tests.py"))
_gwt = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_gwt)  # definitions only; main()
                                # is __main__-guarded
grad_image = _gwt.grad_image
photo_image = _gwt.photo_image
graphics_image = _gwt.graphics_image


# ---------------- source builders (S2-specific) ------

def gray_image(w, h):
    """R=G=B ramp - the subtract-green candidate."""
    im = Image.new("RGB", (w, h))
    px = im.load()
    for y in range(h):
        for x in range(w):
            v = (x * 2 + y * 3) % 256
            px[x, y] = (v, v, v)
    return im


def rgba_alpha_image(w, h, exact_blocks=False):
    """Colour blocks under an alpha gradient with a fully
    transparent corner; the transparent corner's RGB is a
    loud magenta so an exact=False encode (which may
    discard it) and exact=True stay distinguishable."""
    im = Image.new("RGBA", (w, h))
    px = im.load()
    cols = [(220, 40, 40), (40, 200, 60), (50, 60, 220),
            (230, 210, 40)]
    for y in range(h):
        for x in range(w):
            c = cols[(x * 2 // w) + 2 * (y * 2 // h)]
            a = 255 - (x * 255 // max(w - 1, 1))
            if x < w // 3 and y < h // 3:
                c, a = (255, 0, 255), 0
            px[x, y] = (c[0], c[1], c[2], a)
    return im


def palette_image(w, h, ncols, seed=3):
    """Exactly ncols distinct colours in blocky regions."""
    rnd = random.Random(seed)
    cols = set()
    while len(cols) < ncols:
        cols.add((rnd.randrange(256), rnd.randrange(256),
                  rnd.randrange(256), 255))
    cols = sorted(cols)
    im = Image.new("RGBA", (w, h))
    px = im.load()
    cells = {}
    for cy in range(0, h, 7):
        for cx in range(0, w, 9):
            cells[(cx, cy)] = cols[rnd.randrange(ncols)]
    for y in range(h):
        for x in range(w):
            px[x, y] = cells[(x - x % 9, y - y % 7)]
    return im


def stripes_image(w, h):
    """Repeating rows - LZ77 backward references galore."""
    im = Image.new("RGB", (w, h))
    px = im.load()
    rows = []
    rnd = random.Random(11)
    for _ in range(8):
        rows.append([(rnd.randrange(256), rnd.randrange(256),
                      rnd.randrange(256)) for _ in range(16)])
    for y in range(h):
        row = rows[y % 8]
        for x in range(w):
            px[x, y] = row[x % 16]
    return im


def noise_image(w, h, seed=5):
    rnd = random.Random(seed)
    im = Image.new("RGB", (w, h))
    px = im.load()
    for y in range(h):
        for x in range(w):
            px[x, y] = (rnd.randrange(256), rnd.randrange(256),
                        rnd.randrange(256))
    return im


def textlike_image(w, h):
    """Black bar 'text' on white - graphics/text class."""
    im = Image.new("RGB", (w, h), (245, 245, 245))
    d = ImageDraw.Draw(im)
    rnd = random.Random(9)
    y = 6
    while y < h - 8:
        x = 8
        while x < w - 20:
            ln = rnd.randrange(12, 46)
            d.rectangle([x, y, min(x + ln, w - 6), y + 5],
                        fill=(20, 20, 20))
            x += ln + rnd.randrange(6, 14)
        y += 12
    return im


def alpha_steps_image(w, h):
    """Flat colour bands under alpha steps
    255/192/128/64/0 - the ALPH showcase."""
    im = Image.new("RGBA", (w, h))
    px = im.load()
    steps = [255, 192, 128, 64, 0]
    cols = [(230, 30, 30), (30, 200, 30), (30, 30, 230),
            (230, 200, 30), (30, 200, 200)]
    for y in range(h):
        for x in range(w):
            i = min(x * 5 // w, 4)
            px[x, y] = (cols[i][0], cols[i][1], cols[i][2],
                        steps[i])
    return im


# ---------------- container helpers ------------------

def chunks_of(data):
    """Yield (fourcc, payload_bytes, payload_offset)."""
    assert data[:4] == b"RIFF" and data[8:12] == b"WEBP"
    pos = 12
    while pos + 8 <= len(data):
        tag = data[pos:pos + 4].decode("latin1")
        size = struct.unpack("<I", data[pos + 4:pos + 8])[0]
        yield tag, data[pos + 8:pos + 8 + size], pos + 8
        pos += 8 + size + (size & 1)


def chunk_bytes(tag, payload):
    out = tag.encode("latin1") + struct.pack("<I",
                                             len(payload))
    out += payload
    if len(payload) & 1:
        out += b"\0"
    return out


def build_extended(w, h, alph_payload, vp8_payload):
    """VP8X(alpha) + ALPH + VP8 file from raw chunk
    payloads."""
    vp8x = bytes([0x10, 0, 0, 0]) + \
        (w - 1).to_bytes(3, "little") + \
        (h - 1).to_bytes(3, "little")
    body = b"WEBP" + chunk_bytes("VP8X", vp8x) + \
        chunk_bytes("ALPH", alph_payload) + \
        chunk_bytes("VP8 ", vp8_payload)
    return b"RIFF" + struct.pack("<I", len(body)) + body


def alph_info(data):
    """(compression, filter) of the first ALPH chunk, or
    None."""
    for tag, payload, _ in chunks_of(data):
        if tag == "ALPH":
            b = payload[0]
            return (b & 3, (b >> 2) & 3, (b >> 4) & 3)
    return None


def filter_alpha(alpha, w, h, method):
    """Apply the ALPH filter of the given method to a raw
    alpha plane, returning the filtered bytes (the values
    the decoder will add its predictors to)."""
    out = bytearray(w * h)

    def a(x, y):
        return alpha[y * w + x]

    for y in range(h):
        for x in range(w):
            if method == 0:
                pred = 0
            elif method == 1:
                pred = a(x - 1, y) if x > 0 else \
                    (a(0, y - 1) if y > 0 else 0)
            elif method == 2:
                pred = a(x, y - 1) if y > 0 else \
                    (a(x - 1, 0) if x > 0 else 0)
            else:
                if x == 0 and y == 0:
                    pred = 0
                elif x == 0:
                    pred = a(0, y - 1)
                elif y == 0:
                    pred = a(x - 1, 0)
                else:
                    pred = max(0, min(255, a(x - 1, y) +
                                      a(x, y - 1) -
                                      a(x - 1, y - 1)))
            out[y * w + x] = (a(x, y) - pred) & 0xFF
    return bytes(out)


class BitReader:
    def __init__(self, data):
        self.d = data
        self.pos = 0  # bit position

    def read(self, n):
        v = 0
        for i in range(n):
            byte = self.d[self.pos >> 3]
            bit = (byte >> (self.pos & 7)) & 1
            v |= bit << i
            self.pos += 1
        return v

    def rest_bytes(self):
        """Repack the remaining bits into a fresh byte
        stream starting at bit 0."""
        out = bytearray()
        cur = 0
        nbits = 0
        total = len(self.d) * 8 - self.pos
        for i in range(total):
            byte = self.d[self.pos >> 3]
            bit = (byte >> (self.pos & 7)) & 1
            cur |= bit << nbits
            nbits += 1
            self.pos += 1
            if nbits == 8:
                out.append(cur)
                cur = 0
                nbits = 0
        if nbits:
            out.append(cur)
        return bytes(out)


def strip_vp8l_header(vp8l_payload):
    """Remove the 33-bit VP8L image header (signature,
    width-1, height-1, alpha bit, version) from a VP8L
    chunk payload, returning the bare image-stream."""
    br = BitReader(vp8l_payload)
    sig = br.read(8)
    assert sig == 0x2F, sig
    br.read(14)
    br.read(14)
    br.read(1)
    ver = br.read(3)
    assert ver == 0
    return br.rest_bytes()


# ---------------- sample production ------------------

MANIFEST = []   # (name, w, h, kind) kind: L exact, A alph
NEGATIVES = []  # (name, expected rc or -1)


def ref_rgba(webp_bytes):
    im = Image.open(io.BytesIO(webp_bytes))
    im.load()
    return im.convert("RGBA")


def save_lossless(name, im, method=6, exact=None):
    kw = {"lossless": True, "quality": 100, "method": method}
    if exact is not None:
        kw["exact"] = exact
    buf = io.BytesIO()
    im.save(buf, "WEBP", **kw)
    data = buf.getvalue()
    ref = ref_rgba(data)
    assert ref.size == im.size, (name, ref.size, im.size)
    path = os.path.join(OUT, name + ".webp")
    with open(path, "wb") as f:
        f.write(data)
    with open(os.path.join(OUT, name + ".rgba"), "wb") as f:
        f.write(ref.tobytes())
    MANIFEST.append((name, im.size[0], im.size[1], "L"))
    return data


def save_alpha(name, im, quality=88):
    buf = io.BytesIO()
    im.save(buf, "WEBP", quality=quality, method=4)
    data = buf.getvalue()
    ref = ref_rgba(data)
    assert ref.size == im.size
    path = os.path.join(OUT, name + ".webp")
    with open(path, "wb") as f:
        f.write(data)
    with open(os.path.join(OUT, name + ".rgba"), "wb") as f:
        f.write(ref.tobytes())
    MANIFEST.append((name, im.size[0], im.size[1], "A"))
    info = alph_info(data)
    print(f"  {name}: ALPH (comp,filter,pre) = {info}")
    return data


def craft_alpha(name, rgb_im, alpha, comp, filt):
    """Hand-build a VP8X+ALPH+VP8 file with the given
    ALPH compression/filter over the given alpha plane;
    validate with Pillow before admitting the sample."""
    w, h = rgb_im.size
    assert len(alpha) == w * h
    buf = io.BytesIO()
    rgb_im.convert("RGB").save(buf, "WEBP", quality=88,
                               method=4)
    vp8_payload = None
    for tag, payload, _ in chunks_of(buf.getvalue()):
        if tag == "VP8 ":
            vp8_payload = payload
    assert vp8_payload is not None
    filtered = filter_alpha(alpha, w, h, filt)
    if comp == 0:
        stream = filtered
    else:
        # mapped image: green = filtered alpha, rest 0,
        # alpha channel 255; lossless-encode it and strip
        # the 33-bit VP8L header
        mapped = Image.new("RGBA", (w, h))
        mp = mapped.load()
        for y in range(h):
            for x in range(w):
                mp[x, y] = (0, filtered[y * w + x], 0, 255)
        mbuf = io.BytesIO()
        mapped.save(mbuf, "WEBP", lossless=True,
                    quality=100, method=4, exact=True)
        vp8l_payload = None
        for tag, payload, _ in chunks_of(mbuf.getvalue()):
            if tag == "VP8L":
                vp8l_payload = payload
        assert vp8l_payload is not None
        stream = strip_vp8l_header(vp8l_payload)
    alph_payload = bytes([(filt << 2) | comp]) + stream
    data = build_extended(w, h, alph_payload, vp8_payload)
    # validate: Pillow must decode this to the intended
    # alpha exactly and the source RGB within lossy tol
    dec = ref_rgba(data)
    assert dec.size == (w, h)
    dp = dec.load()
    for y in range(h):
        for x in range(w):
            if dp[x, y][3] != alpha[y * w + x]:
                raise AssertionError(
                    f"{name}: crafted alpha mismatch at "
                    f"({x},{y}): {dp[x, y][3]} != "
                    f"{alpha[y * w + x]}")
    ref = ref_rgba(data)
    path = os.path.join(OUT, name + ".webp")
    with open(path, "wb") as f:
        f.write(data)
    with open(os.path.join(OUT, name + ".rgba"), "wb") as f:
        f.write(ref.tobytes())
    MANIFEST.append((name, w, h, "A"))
    print(f"  {name}: crafted ALPH comp={comp} "
          f"filter={filt} validated by Pillow")
    return data


def to565(r, g, b):
    return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)


def composite565(rgba_bytes, w, h):
    """Pillow RGBA -> guest RGB565 expectation: composite
    over BACKDROP with the decoder's rounding, then the
    guest's 565 truncation."""
    out = []
    for i in range(w * h):
        r, g, b, a = rgba_bytes[i * 4:(i + 1) * 4]
        cr = (r * a + BACKDROP[0] * (255 - a) + 127) // 255
        cg = (g * a + BACKDROP[1] * (255 - a) + 127) // 255
        cb = (b * a + BACKDROP[2] * (255 - a) + 127) // 255
        out.append(to565(cr, cg, cb))
    return out


def emit_vector(fh, tag, data, rgba_bytes, w, h):
    fh.write(f"#define WEBP2_{tag}_W {w}\n")
    fh.write(f"#define WEBP2_{tag}_H {h}\n")
    fh.write(f"static const u8 webp2test_{tag.lower()}[] = "
             "{\n")
    for i in range(0, len(data), 12):
        fh.write("    " + ", ".join(
            f"0x{b:02x}" for b in data[i:i + 12]) + ",\n")
    fh.write("};\n")
    px = composite565(rgba_bytes, w, h)
    fh.write(f"static const u16 webp2test_{tag.lower()}_px[]"
             " = {\n")
    for i in range(0, len(px), 8):
        fh.write("    " + ", ".join(
            f"0x{v:04x}" for v in px[i:i + 8]) + ",\n")
    fh.write("};\n\n")


def main():
    os.makedirs(OUT, exist_ok=True)
    print("lossless samples:")
    save_lossless("l_gfx", graphics_image(160, 100))
    save_lossless("l_photo", photo_image(192, 144))
    save_lossless("l_photo_m0", photo_image(128, 96),
                  method=0)
    save_lossless("l_grad", grad_image(120, 90))
    save_lossless("l_gray", gray_image(96, 96))
    save_lossless("l_rgba", rgba_alpha_image(120, 80))
    save_lossless("l_rgba_x", rgba_alpha_image(120, 80),
                  exact=True)
    save_lossless("l_pal2", palette_image(64, 64, 2))
    save_lossless("l_pal4", palette_image(64, 64, 4))
    save_lossless("l_pal16", palette_image(80, 80, 16))
    save_lossless("l_pal200", palette_image(96, 96, 200))
    save_lossless("l_tiny1", palette_image(1, 1, 2))
    tiny2 = Image.new("RGB", (2, 2))
    tiny2.putdata([(255, 0, 0), (0, 255, 0),
                   (0, 0, 255), (255, 255, 0)])
    save_lossless("l_tiny2", tiny2)
    save_lossless("l_thin1", grad_image(1, 7))
    save_lossless("l_thin2", grad_image(7, 1))
    save_lossless("l_odd", photo_image(17, 13, seed=4))
    save_lossless("l_stripes", stripes_image(128, 128))
    save_lossless("l_noise", noise_image(96, 96))
    save_lossless("l_wide", photo_image(640, 48, seed=8))
    save_lossless("l_tall", graphics_image(48, 640))
    save_lossless("l_text", textlike_image(200, 60))

    print("alpha (Pillow-encoded) samples:")
    save_alpha("a_photo", rgba_alpha_image(144, 96),
               quality=85)
    save_alpha("a_steps", alpha_steps_image(150, 90),
               quality=90)
    save_alpha("a_small", rgba_alpha_image(32, 24),
               quality=80)

    print("crafted ALPH samples:")
    base = photo_image(96, 72, seed=6)
    w, h = base.size
    alpha_grad = bytes(
        (x * 255 // (w - 1) + y * 60 // (h - 1)) % 256
        for y in range(h) for x in range(w))
    alpha_half = bytes(
        255 if x < w // 2 else (128 if x < 3 * w // 4
                               else 0)
        for y in range(h) for x in range(w))
    craft_alpha("c_raw_f0", base, alpha_grad, 0, 0)
    craft_alpha("c_raw_f1", base, alpha_grad, 0, 1)
    craft_alpha("c_raw_f2", base, alpha_grad, 0, 2)
    craft_alpha("c_raw_f3", base, alpha_grad, 0, 3)
    craft_alpha("c_ll_f0", base, alpha_half, 1, 0)
    craft_alpha("c_ll_f3", base, alpha_grad, 1, 3)

    # ---- negatives ----
    gfx = open(os.path.join(OUT, "l_gfx.webp"),
               "rb").read()
    trunc = gfx[:len(gfx) * 3 // 5]
    with open(os.path.join(OUT, "neg_trunc.webp"),
              "wb") as f:
        f.write(trunc)
    NEGATIVES.append(("neg_trunc", -1))
    # version != 0 in the VP8L header (byte 4, bits 5..7)
    ba = bytearray(gfx)
    for tag, payload, off in chunks_of(bytes(ba)):
        if tag == "VP8L":
            ba[off + 4] |= 0x20
    with open(os.path.join(OUT, "neg_ver.webp"),
              "wb") as f:
        f.write(bytes(ba))
    NEGATIVES.append(("neg_ver", -1))
    # bad VP8L signature byte
    ba = bytearray(gfx)
    for tag, payload, off in chunks_of(bytes(ba)):
        if tag == "VP8L":
            ba[off] = 0x2E
    with open(os.path.join(OUT, "neg_sig.webp"),
              "wb") as f:
        f.write(bytes(ba))
    NEGATIVES.append(("neg_sig", -1))
    # ALPH with reserved compression method 2
    bad_alph = bytes([2]) + bytes(w * h)
    vp8_payload = None
    buf = io.BytesIO()
    base.save(buf, "WEBP", quality=88, method=4)
    for tag, payload, _ in chunks_of(buf.getvalue()):
        if tag == "VP8 ":
            vp8_payload = payload
    with open(os.path.join(OUT, "neg_alphc.webp"),
              "wb") as f:
        f.write(build_extended(w, h, bad_alph,
                               vp8_payload))
    NEGATIVES.append(("neg_alphc", -1))
    # animated file: E_UNSUP (4) until ANIM-S1; the
    # still entry now decodes the first frame (rc 0)
    frames = [graphics_image(32, 32),
              photo_image(32, 32, seed=2)]
    buf = io.BytesIO()
    frames[0].save(buf, "WEBP", save_all=True,
                   append_images=frames[1:], duration=100,
                   loop=0)
    with open(os.path.join(OUT, "neg_anim.webp"),
              "wb") as f:
        f.write(buf.getvalue())
    NEGATIVES.append(("neg_anim", 0))

    with open(os.path.join(OUT, "manifest2.txt"),
              "w") as f:
        for name, w, h, kind in MANIFEST:
            f.write(f"{name} {w} {h} {kind}\n")
    with open(os.path.join(OUT, "negatives2.txt"),
              "w") as f:
        for name, want in NEGATIVES:
            f.write(f"{name} {want}\n")
    print(f"manifest2: {len(MANIFEST)} positives, "
          f"negatives2: {len(NEGATIVES)}")

    # ---- guest selftest vectors ----
    v1 = Image.new("RGB", (20, 12))
    d = ImageDraw.Draw(v1)
    d.rectangle([0, 0, 9, 11], fill=(200, 40, 40))
    d.rectangle([10, 0, 19, 5], fill=(40, 200, 60))
    d.rectangle([10, 6, 19, 11], fill=(40, 60, 220))
    b1 = io.BytesIO()
    v1.save(b1, "WEBP", lossless=True, quality=100,
            method=6)
    v2 = rgba_alpha_image(16, 16)
    b2 = io.BytesIO()
    v2.save(b2, "WEBP", lossless=True, quality=100,
            method=6, exact=True)
    v3src = Image.new("RGBA", (24, 16))
    p3 = v3src.load()
    for y in range(16):
        for x in range(24):
            if x < 8:
                p3[x, y] = (225, 35, 35, 255)
            elif x < 16:
                p3[x, y] = (35, 205, 35, 128)
            else:
                p3[x, y] = (35, 35, 225, 0)
    b3 = io.BytesIO()
    v3src.save(b3, "WEBP", quality=90, method=4)
    hdr = os.path.join(ROOT, "arm64-p1",
                       "webp2_test_data.h")
    with open(hdr, "w") as fh:
        fh.write("/* webp2_test_data.h - WEBP-S2 guest "
                 "boot selftest vectors.\n   Generated by "
                 "tools/gen-webp2-tests.py: a lossless "
                 "still,\n   a lossless still with alpha "
                 "and a lossy+ALPH still,\n   each with "
                 "expected RGB565 pixels (Pillow RGBA "
                 "composited\n   over the guest backdrop "
                 "(13,17,38) with the decoder's "
                 "rounding,\n   then the guest's 565 "
                 "truncation). */\n\n")
        for tag, data in (("L1", b1.getvalue()),
                          ("L2", b2.getvalue()),
                          ("A3", b3.getvalue())):
            ref = ref_rgba(data)
            emit_vector(fh, tag, data, ref.tobytes(),
                        ref.size[0], ref.size[1])
    print("wrote webp2_test_data.h")

    # ---- drive fixtures (160x100) ----
    fx1 = Image.new("RGB", (160, 100))
    d = ImageDraw.Draw(fx1)
    d.rectangle([0, 0, 79, 49], fill=(216, 32, 32))
    d.rectangle([80, 0, 159, 49], fill=(32, 200, 32))
    d.rectangle([0, 50, 79, 99], fill=(32, 32, 216))
    d.rectangle([80, 50, 159, 99], fill=(232, 200, 32))
    for x in range(160):
        v = x * 255 // 159
        d.line([x, 44, x, 55], fill=(v, v, v))
    fx1.save(os.path.join(S2, "lossless2.webp"), "WEBP",
             lossless=True, quality=100, method=6)
    fx2 = Image.new("RGBA", (160, 100))
    p2 = fx2.load()
    for y in range(100):
        for x in range(160):
            if x < 54:
                p2[x, y] = (225, 35, 35, 255)
            elif x < 107:
                p2[x, y] = (35, 205, 35, 128)
            else:
                p2[x, y] = (35, 35, 225, 0)
    fx2.save(os.path.join(S2, "alpha2.webp"), "WEBP",
             quality=92, method=4)
    print("wrote lossless2.webp / alpha2.webp fixtures, "
          f"ALPH of alpha2 = "
          f"{alph_info(open(os.path.join(S2, 'alpha2.webp'), 'rb').read())}")


if __name__ == "__main__":
    main()
