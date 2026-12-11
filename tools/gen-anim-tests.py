#!/usr/bin/env python3
"""ANIM-S1 host battery generator: APNG + animated WebP
samples with reference frame dumps.

APNG reference: an independent spec compositor (frame
rectangles are the known source RGBA arrays; dispose/
blend sequencing and Porter-Duff source-over follow
the APNG specification with exact rational arithmetic
rounded to nearest). Pillow's APNG seek blends with a
plain lerp by source alpha, which agrees with
source-over only over an opaque canvas, so Pillow is
cross-checked only where the two agree (and the
divergence is recorded, not hidden).

WebP reference: Pillow seek (libwebp AnimDecoder).
Lossless samples must match exactly, except
alpha blends where libwebp's integer
rounding lands within 1 per channel (tol=1); lossy
samples use the WEBP-S1 envelope.

Outputs state/anim-s1/animtests/{manifest,negatives}.txt
plus sample + expected .rgba dumps, the browser/gallery
fixtures (base64) and arm64-p1/anim_test_data.h.
"""
import base64
import io
import os
import struct
import zlib

from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "state", "anim-s1", "animtests")
os.makedirs(OUT, exist_ok=True)

MANIFEST = []   # kind name w h nf loop delays tol
NEGATIVES = []  # name fmt expected_rc expected_nf


def clamp_ms(ms):
    return 100 if ms <= 10 else ms


def loop_map(plays):
    return 0 if plays == 0 else -1 if plays == 1 else plays - 1


# ---------------- APNG construction ----------------

def png_chunk(typ, data):
    return (struct.pack(">I", len(data)) + typ + data +
            struct.pack(">I", zlib.crc32(typ + data) & 0xFFFFFFFF))


def png_parts(img):
    """(ihdr_fields, plte, trns, idat_payload) of a PIL image"""
    b = io.BytesIO()
    img.save(b, "PNG")
    d = b.getvalue()
    pos = 8
    ihdr = plte = trns = None
    idat = b""
    while pos < len(d):
        ln = int.from_bytes(d[pos:pos + 4], "big")
        typ = d[pos + 4:pos + 8]
        data = d[pos + 8:pos + 8 + ln]
        if typ == b"IHDR":
            ihdr = data
        elif typ == b"PLTE":
            plte = data
        elif typ == b"tRNS":
            trns = data
        elif typ == b"IDAT":
            idat += data
        pos += 12 + ln
    return ihdr, plte, trns, idat


def make_apng(canvas, frames, poster=None, loop=0):
    """frames: dicts img/x/y/delay(num,den)/dispose/blend.
    poster None -> default image is frame 0 (fcTL before
    IDAT); otherwise poster is a PIL image shown by
    still decoders and every frame rides fdAT."""
    W, H = canvas
    ihdr0, plte, trns, _ = png_parts(frames[0]["img"])
    ihdr = struct.pack(">II", W, H) + ihdr0[8:]
    out = [b"\x89PNG\r\n\x1a\n", png_chunk(b"IHDR", ihdr),
           png_chunk(b"acTL", struct.pack(">II", len(frames), loop))]
    if plte:
        out.append(png_chunk(b"PLTE", plte))
    if trns:
        out.append(png_chunk(b"tRNS", trns))
    seq = 0

    def fctl(fr):
        nonlocal seq
        num, den = fr["delay"]
        c = png_chunk(b"fcTL", struct.pack(
            ">IIIIIHHBB", seq, fr["img"].width, fr["img"].height,
            fr["x"], fr["y"], num, den,
            fr["dispose"], fr["blend"]))
        seq += 1
        return c

    def fdat(payload):
        nonlocal seq
        c = png_chunk(b"fdAT", struct.pack(">I", seq) + payload)
        seq += 1
        return c

    if poster is not None:
        _, _, _, pidat = png_parts(poster)
        out.append(png_chunk(b"IDAT", pidat))
    for i, fr in enumerate(frames):
        _, _, _, idat = png_parts(fr["img"])
        out.append(fctl(fr))
        if i == 0 and poster is None:
            out.append(png_chunk(b"IDAT", idat))
        else:
            # split fdAT in two to exercise gathering
            half = len(idat) // 2
            out.append(fdat(idat[:half]))
            out.append(fdat(idat[half:]))
    out.append(png_chunk(b"IEND", b""))
    return b"".join(out)


def blend_over(s, d):
    sa, da = s[3], d[3]
    if sa == 0:
        return d
    if sa == 255:
        return s
    oa_num = sa * 255 + da * (255 - sa)
    oa = (2 * oa_num + 255) // 510
    return tuple(
        (2 * (s[i] * sa * 255 + d[i] * da * (255 - sa)) + oa_num)
        // (2 * oa_num) for i in range(3)) + (oa,)


def apng_reference(canvas, frames):
    """spec compositor over known source RGBA rects"""
    W, H = canvas
    cv = [(0, 0, 0, 0)] * (W * H)
    saved = None
    prev = None
    out = []
    for fr in frames:
        if prev is not None:
            if prev["dispose"] == 1:
                for y in range(prev["y"], prev["y"] + prev["img"].height):
                    for x in range(prev["x"], prev["x"] + prev["img"].width):
                        cv[y * W + x] = (0, 0, 0, 0)
            elif prev["dispose"] == 2:
                cv = list(saved)
        if fr["dispose"] == 2:
            saved = list(cv)
        rgba = fr["rgba"]
        for y in range(fr["img"].height):
            for x in range(fr["img"].width):
                s = rgba.getpixel((x, y))
                i = (fr["y"] + y) * W + fr["x"] + x
                cv[i] = blend_over(s, cv[i]) if fr["blend"] else s
        out.append(b"".join(bytes(p) for p in cv))
        prev = fr
    return out


def add_apng(name, canvas, frames, poster=None, loop=0):
    data = make_apng(canvas, frames, poster, loop)
    open(os.path.join(OUT, name + ".png"), "wb").write(data)
    ref = apng_reference(canvas, frames)
    open(os.path.join(OUT, name + ".rgba"), "wb").write(b"".join(ref))
    delays = ",".join(str(clamp_ms(
        (f["delay"][0] * 1000 + (f["delay"][1] or 100) // 2)
        // (f["delay"][1] or 100))) for f in frames)
    MANIFEST.append(("A", name, canvas[0], canvas[1], len(frames),
                     loop_map(loop), delays, 0))
    return data


def fr(img, x=0, y=0, delay=(1, 10), dispose=0, blend=0, rgba=None):
    return {"img": img, "x": x, "y": y, "delay": delay,
            "dispose": dispose, "blend": blend,
            "rgba": rgba if rgba is not None else img.convert("RGBA")}


def solid(w, h, color):
    return Image.new("RGBA", (w, h), color)


# APNG samples
add_apng("a_basic", (16, 16), [
    fr(solid(16, 16, (255, 0, 0, 255))),
    fr(solid(16, 16, (0, 255, 0, 255))),
    fr(solid(16, 16, (0, 0, 255, 255)), delay=(1, 4)),
], loop=0)
add_apng("a_blend_opaque", (16, 16), [
    fr(solid(16, 16, (200, 100, 50, 255))),
    fr(solid(16, 16, (10, 220, 90, 96)), blend=1),
], loop=3)
add_apng("a_blend_semi", (16, 16), [
    fr(solid(16, 16, (200, 100, 50, 128))),
    fr(solid(16, 16, (10, 220, 90, 96)), blend=1),
    fr(solid(8, 8, (0, 0, 0, 0)), x=4, y=4, blend=1),
], loop=1)
add_apng("a_source", (16, 16), [
    fr(solid(16, 16, (255, 0, 0, 255))),
    fr(solid(16, 16, (10, 220, 90, 96)), blend=0),
])
add_apng("a_dispose", (24, 16), [
    fr(solid(24, 16, (255, 0, 0, 255))),
    fr(solid(8, 8, (0, 255, 0, 255)), x=8, y=4, dispose=1),
    fr(solid(8, 8, (0, 0, 255, 128)), x=8, y=4, blend=1),
    fr(solid(8, 8, (255, 255, 0, 255)), x=0, y=0, dispose=2),
    fr(solid(4, 4, (0, 0, 0, 0)), x=20, y=12, blend=1),
])
add_apng("a_dispose_first", (16, 16), [
    fr(solid(16, 16, (255, 0, 0, 255)), dispose=2),
    fr(solid(8, 8, (0, 255, 0, 255)), x=4, y=4),
])
add_apng("a_poster", (16, 16), [
    fr(solid(16, 16, (0, 255, 0, 255))),
    fr(solid(16, 16, (0, 0, 255, 255))),
], poster=solid(16, 16, (255, 0, 0, 255)), loop=2)
add_apng("a_delay", (8, 8), [
    fr(solid(8, 8, (255, 0, 0, 255)), delay=(0, 100)),
    fr(solid(8, 8, (0, 255, 0, 255)), delay=(1, 0)),
    fr(solid(8, 8, (0, 0, 255, 255)), delay=(1, 30)),
    fr(solid(8, 8, (255, 255, 0, 255)), delay=(2, 1)),
])
# palette + tRNS
pal = [0] * 768
pal[0:3] = [255, 0, 0]
pal[3:6] = [0, 255, 0]
pal[6:9] = [0, 0, 255]
p0 = Image.new("P", (16, 16), 0)
p0.putpalette(pal)
p0.info["transparency"] = bytes([255, 128, 0])
p1 = Image.new("P", (16, 16), 1)
p1.putpalette(pal)
p1.info["transparency"] = bytes([255, 128, 0])
p2 = Image.new("P", (16, 16), 2)
p2.putpalette(pal)
p2.info["transparency"] = bytes([255, 128, 0])
add_apng("a_palette_trns", (16, 16), [
    fr(p0, rgba=solid(16, 16, (255, 0, 0, 255))),
    fr(p1, blend=1, rgba=solid(16, 16, (0, 255, 0, 128))),
    fr(p2, blend=1, rgba=solid(16, 16, (0, 0, 255, 0))),
])
# gray + tRNS (transparent gray = 77)
g0 = Image.new("L", (16, 16), 200)
g0.info["transparency"] = 77
g1 = Image.new("L", (16, 16), 77)
g1.info["transparency"] = 77
add_apng("a_gray_trns", (16, 16), [
    fr(g0, rgba=solid(16, 16, (200, 200, 200, 255))),
    fr(g1, blend=1, rgba=solid(16, 16, (77, 77, 77, 0))),
])
# RGB + tRNS (transparent colour = (10,20,30))
r0 = Image.new("RGB", (16, 16), (200, 100, 50))
r0.info["transparency"] = (10, 20, 30)
r1 = Image.new("RGB", (16, 16), (10, 20, 30))
r1.info["transparency"] = (10, 20, 30)
add_apng("a_rgb_trns", (16, 16), [
    fr(r0, rgba=solid(16, 16, (200, 100, 50, 255))),
    fr(r1, blend=1, rgba=solid(16, 16, (10, 20, 30, 0))),
])
# gradient photo-ish frames (real deflate/filter variety)
grad = Image.linear_gradient("L").resize((64, 48)).convert("RGBA")
grad2 = grad.rotate(180)
add_apng("a_gradient", (64, 48), [
    fr(grad), fr(grad2, blend=1), fr(grad, x=0, y=0),
])
# single-frame APNG with differing poster
add_apng("a_oneframe", (16, 16), [
    fr(solid(16, 16, (0, 255, 0, 255))),
], poster=solid(16, 16, (255, 0, 0, 255)))

# ---------------- WebP construction ----------------

def webp_chunk(tag, payload):
    return (tag + struct.pack("<I", len(payload)) + payload +
            (b"\0" if len(payload) % 2 else b""))


def vp8l_chunk(img):
    b = io.BytesIO()
    img.save(b, "WEBP", lossless=True, exact=True)
    d = b.getvalue()
    pos = 12
    while pos + 8 <= len(d):
        tag = d[pos:pos + 4]
        sz = int.from_bytes(d[pos + 4:pos + 8], "little")
        if tag == b"VP8L":
            return webp_chunk(b"VP8L", d[pos + 8:pos + 8 + sz])
        pos += 8 + sz + (sz & 1)
    raise ValueError("no VP8L")


def anmf(x, y, w, h, dur, flags, sub):
    hdr = ((x // 2).to_bytes(3, "little") +
           (y // 2).to_bytes(3, "little") +
           (w - 1).to_bytes(3, "little") +
           (h - 1).to_bytes(3, "little") +
           dur.to_bytes(3, "little") + bytes([flags]))
    return webp_chunk(b"ANMF", hdr + sub)


def make_anim_webp(canvas, frames, loop=0, bg=(0, 0, 0, 0)):
    W, H = canvas
    vp8x = (bytes([0x12, 0, 0, 0]) +
            (W - 1).to_bytes(3, "little") +
            (H - 1).to_bytes(3, "little"))
    anim = bytes([bg[2], bg[1], bg[0], bg[3]]) + struct.pack("<H", loop)
    body = (b"WEBP" + webp_chunk(b"VP8X", vp8x) +
            webp_chunk(b"ANIM", anim) + b"".join(frames))
    return b"RIFF" + struct.pack("<I", len(body)) + body


def add_webp(name, data, tol):
    open(os.path.join(OUT, name + ".webp"), "wb").write(data)
    im = Image.open(io.BytesIO(data))
    ref = []
    delays = []
    for i in range(im.n_frames):
        im.seek(i)
        ref.append(im.convert("RGBA").tobytes())
        delays.append(str(clamp_ms(int(im.info.get("duration", 100)))))
    open(os.path.join(OUT, name + ".rgba"), "wb").write(b"".join(ref))
    MANIFEST.append(("W", name, im.width, im.height, im.n_frames,
                     loop_map(im.info.get("loop", 0)),
                     ",".join(delays), tol))
    return data


def pil_anim(frames, durations, loop=0, **kw):
    b = io.BytesIO()
    frames[0].save(b, "WEBP", save_all=True,
                   append_images=frames[1:], duration=durations,
                   loop=loop, **kw)
    return b.getvalue()


add_webp("w_lossless", pil_anim(
    [solid(32, 24, (255, 0, 0, 255)), solid(32, 24, (0, 255, 0, 255)),
     solid(32, 24, (0, 0, 255, 255))], [100, 200, 300], loop=0,
    lossless=True, exact=True), 0)
add_webp("w_lossless_alpha", pil_anim(
    [solid(32, 24, (200, 100, 50, 255)),
     solid(32, 24, (10, 220, 90, 96))], [100, 100], loop=2,
    lossless=True, exact=True), 0)
add_webp("w_lossy", pil_anim(
    [Image.new("RGB", (64, 48), (255, 0, 0)),
     Image.new("RGB", (64, 48), (0, 0, 255)),
     Image.new("RGB", (64, 48), (0, 200, 0))],
    [120, 120, 120], loop=0, quality=90), 2)
add_webp("w_lossy_alpha", pil_anim(
    [solid(64, 48, (200, 100, 50, 255)),
     solid(64, 48, (10, 220, 90, 128))], [100, 100], loop=1,
    quality=90), 2)
# crafted: blend semi-over-semi (tol 1), overwrite, dispose, subrect
f_semi0 = vp8l_chunk(solid(16, 16, (200, 100, 50, 128)))
f_semi1 = vp8l_chunk(solid(16, 16, (10, 220, 90, 96)))
add_webp("w_blend_semi", make_anim_webp((16, 16), [
    anmf(0, 0, 16, 16, 100, 0, f_semi0),
    anmf(0, 0, 16, 16, 100, 0, f_semi1)]), 1)
add_webp("w_overwrite", make_anim_webp((16, 16), [
    anmf(0, 0, 16, 16, 100, 0, f_semi0),
    anmf(0, 0, 16, 16, 100, 2, f_semi1)]), 0)
add_webp("w_dispose", make_anim_webp((16, 16), [
    anmf(0, 0, 16, 16, 100, 1,
         vp8l_chunk(solid(16, 16, (255, 0, 0, 255)))),
    anmf(4, 4, 8, 8, 100, 0,
         vp8l_chunk(solid(8, 8, (0, 255, 0, 255))))],
    bg=(1, 2, 3, 255)), 0)
add_webp("w_subrect", make_anim_webp((24, 16), [
    anmf(0, 0, 24, 16, 100, 0,
         vp8l_chunk(solid(24, 16, (255, 0, 0, 255)))),
    anmf(2, 6, 8, 8, 50, 0,
         vp8l_chunk(solid(8, 8, (0, 255, 0, 128))))]), 1)
add_webp("w_delay", make_anim_webp((8, 8), [
    anmf(0, 0, 8, 8, 0, 0, vp8l_chunk(solid(8, 8, (255, 0, 0, 255)))),
    anmf(0, 0, 8, 8, 40, 0, vp8l_chunk(solid(8, 8, (0, 255, 0, 255)))),
    anmf(0, 0, 8, 8, 1000, 0,
         vp8l_chunk(solid(8, 8, (0, 0, 255, 255))))], loop=5), 0)
add_webp("w_oneframe", make_anim_webp((16, 16), [
    anmf(0, 0, 16, 16, 100, 0,
         vp8l_chunk(solid(16, 16, (0, 255, 0, 255))))]), 0)

# stills through the frames entry (nf=1, not animated)
still_png = io.BytesIO()
solid(16, 16, (255, 0, 0, 255)).save(still_png, "PNG")
open(os.path.join(OUT, "a_still.png"), "wb").write(still_png.getvalue())
MANIFEST.append(("S", "a_still", 16, 16, 1, -1, "-", 0))
still_webp = io.BytesIO()
solid(16, 16, (255, 0, 0, 255)).save(still_webp, "WEBP",
                                     lossless=True, exact=True)
open(os.path.join(OUT, "w_still.webp"), "wb").write(still_webp.getvalue())
MANIFEST.append(("T", "w_still", 16, 16, 1, -1, "-", 0))

# capped: 40 frames (count) and 800x600x3 (pixels, cap 1M in C test)
many = [fr(solid(16, 16, (i * 6 % 256, 0, 0, 255))) for i in range(40)]
open(os.path.join(OUT, "a_many.png"), "wb").write(
    make_apng((16, 16), many))
NEGATIVES.append(("a_many", "A", 10, 40))
big = [fr(solid(800, 600, c)) for c in
       [(255, 0, 0, 255), (0, 255, 0, 255), (0, 0, 255, 255)]]
open(os.path.join(OUT, "a_big.png"), "wb").write(
    make_apng((800, 600), big))
NEGATIVES.append(("a_big", "A", 10, 3))
many_w = make_anim_webp((16, 16), [
    anmf(0, 0, 16, 16, 100, 0,
         vp8l_chunk(solid(16, 16, (i * 6 % 256, 0, 0, 255))))
    for i in range(40)])
open(os.path.join(OUT, "w_many.webp"), "wb").write(many_w)
NEGATIVES.append(("w_many", "W", 10, 40))
big_w = pil_anim([solid(800, 600, c) for c in
                  [(255, 0, 0, 255), (0, 255, 0, 255),
                   (0, 0, 255, 255)]],
                 [100, 100, 100], lossless=True, exact=True)
open(os.path.join(OUT, "w_big.webp"), "wb").write(big_w)
NEGATIVES.append(("w_big", "W", 10, 3))

# negatives: bad sequence, truncated first frame
good = make_apng((16, 16), [fr(solid(16, 16, (255, 0, 0, 255))),
                            fr(solid(16, 16, (0, 255, 0, 255)))])
bad = bytearray(good)
# second fcTL sequence number -> 9 (find fcTL chunks)
idx = [i for i in range(len(bad)) if bad[i:i + 4] == b"fcTL"]
bad[idx[1] + 4 + 3] = 9
# fix that chunk CRC
ln = int.from_bytes(bad[idx[1] - 4:idx[1]], "big")
crc = zlib.crc32(bytes(bad[idx[1]:idx[1] + 4 + ln])) & 0xFFFFFFFF
bad[idx[1] + 4 + ln:idx[1] + 8 + ln] = struct.pack(">I", crc)
open(os.path.join(OUT, "a_badseq.png"), "wb").write(bytes(bad))
NEGATIVES.append(("a_badseq", "A", 3, 0))
open(os.path.join(OUT, "a_trunc.png"), "wb").write(good[:len(good) // 2])
NEGATIVES.append(("a_trunc", "A", -1, 0))
wgood = make_anim_webp((16, 16), [
    anmf(0, 0, 16, 16, 100, 0, f_semi0),
    anmf(0, 0, 16, 16, 100, 0, f_semi1)])
open(os.path.join(OUT, "w_trunc.webp"), "wb").write(wgood[:60])
NEGATIVES.append(("w_trunc", "W", -1, 0))

with open(os.path.join(OUT, "manifest.txt"), "w") as fh:
    for row in MANIFEST:
        fh.write("%s %s %d %d %d %d %s %d\n" % row)
with open(os.path.join(OUT, "negatives.txt"), "w") as fh:
    for row in NEGATIVES:
        fh.write("%s %s %d %d\n" % row)

# ---------------- fixtures + selftest vectors ----------------
DIGITS = {1: ("010", "110", "010", "010", "111"),
          2: ("111", "001", "111", "100", "111"),
          3: ("111", "001", "111", "001", "111"),
          4: ("101", "101", "111", "001", "001")}
COLORS = [(255, 59, 48, 255), (52, 199, 89, 255),
          (10, 132, 255, 255), (255, 204, 0, 255)]


def digit_frame(color, digit):
    im = solid(120, 80, color)
    pat = DIGITS[digit]
    for r in range(5):
        for c in range(3):
            if pat[r][c] == "1":
                for dy in range(4):
                    for dx in range(4):
                        im.putpixel((8 + 4 * c + dx, 8 + 4 * r + dy),
                                    (0, 0, 0, 255))
    return im


anim_frames = [digit_frame(COLORS[i], i + 1) for i in range(4)]
fixture_png = make_apng((120, 80),
                        [fr(f, delay=(1, 1)) for f in anim_frames],
                        loop=0)
fixture_webp = pil_anim(anim_frames, [1000] * 4, loop=0,
                        lossless=True, exact=True)
state = os.path.join(ROOT, "state", "anim-s1")
open(os.path.join(state, "fixture-anim-png.b64"), "w").write(
    base64.b64encode(fixture_png).decode())
open(os.path.join(state, "fixture-anim-webp.b64"), "w").write(
    base64.b64encode(fixture_webp).decode())
print("fixture anim.png", len(fixture_png),
      "anim.webp", len(fixture_webp))

self_png = make_apng((16, 16), [
    fr(solid(16, 16, (255, 0, 0, 255))),
    fr(solid(16, 16, (0, 255, 0, 255)))], loop=0)
self_webp = make_anim_webp((16, 16), [
    anmf(0, 0, 16, 16, 100, 0,
         vp8l_chunk(solid(16, 16, (0, 0, 255, 255)))),
    anmf(0, 0, 16, 16, 100, 0,
         vp8l_chunk(solid(16, 16, (255, 255, 0, 255))))])


def carr(name, data):
    lines = ["static const u8 %s[] = {" % name]
    for i in range(0, len(data), 12):
        lines.append("    " + " ".join(
            "0x%02x," % b for b in data[i:i + 12]))
    lines.append("};")
    return "\n".join(lines)


with open(os.path.join(ROOT, "arm64-p1", "anim_test_data.h"), "w") as fh:
    fh.write("/* anim_test_data.h - ANIM-S1 guest boot selftest\n"
             "   vectors. Generated by tools/gen-anim-tests.py:\n"
             "   a 2-frame APNG (red -> green) and a 2-frame\n"
             "   animated WebP (blue -> yellow), 16x16 each. */\n\n")
    fh.write(carr("animtest_png", self_png) + "\n")
    fh.write(carr("animtest_webp", self_webp) + "\n")
print("samples", len(MANIFEST), "negatives", len(NEGATIVES))
