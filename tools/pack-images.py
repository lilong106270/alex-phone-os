#!/usr/bin/env python3
"""pack-images.py - generate and pack the launcher's embedded
pictures (wallpaper, photo-card image, gallery set) into the
kernel's compact image blob (run by arm64-p1/build.sh for
BUILD_UI=1 builds, and standalone for verification).

Same record format as the map tiles (tools/pack-tiles.py), one
record per picture at its own size:
  palette : 256 x u16 LE, RGB565 - per-image adaptive palette
            (Pillow MEDIANCUT, no dithering)
  indices : w*h palette indices, PackBits-compressed:
            control 0..127   -> copy the next n+1 literal bytes
            control 128..255 -> repeat the next byte (n-127)
The kernel decodes a picture once into a u32 buffer and blits
from there - no PNG/JPEG decoder in the kernel, by design.

Sources (all generated or composed on the host, no user
screenshots, no external downloads):
  wallpaper  1080x2400  procedural dusk mountain-lake scene
                        (gradient sky, sun glow, ridge
                        silhouettes, lake reflection, bottom
                        darkening baked in for icon legibility)
  photo      960x420    procedural lakeside scene (morning)
  gal_lake   1080x1440  procedural lakeside variant (teal)
  gal_sat    1080x1440  mosaic of the packed Esri satellite
                        tiles around the Wuxi company point
                        (tiles-cache/sat z15), centre crop
  gal_std    1080x1440  mosaic of the OSM standard tiles
                        around the same point (z14)
  gal_flow   1080x1440  procedural abstract light ribbons

Outputs:
  arm64-p1/images.bin       the blob
  arm64-p1/images_index.h   struct img_ent index + names
Round-trip proof: every record is decoded back here and the
indices compared byte-for-byte with the quantised source.
"""
import io
import math
import os
import struct
import sys

from PIL import Image, ImageChops, ImageDraw

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
P1 = os.path.join(ROOT, "arm64-p1")
TILES = os.path.join(ROOT, "tiles-cache")

COMPANY_LON, COMPANY_LAT = 120.378, 31.497


# ---------------- procedural scenes ----------------

def vgrad(w, h, stops):
    """Vertical gradient from (pos0..1, (r,g,b)) stops."""
    img = Image.new("RGB", (1, h))
    px = img.load()
    for y in range(h):
        t = y / max(1, h - 1)
        for i in range(len(stops) - 1):
            p0, c0 = stops[i]
            p1, c1 = stops[i + 1]
            if p0 <= t <= p1:
                f = 0 if p1 == p0 else (t - p0) / (p1 - p0)
                px[0, y] = tuple(
                    int(c0[k] + (c1[k] - c0[k]) * f) for k in range(3))
                break
    return img.resize((w, h))


def ridge(draw, w, h, base_y, amp, color, seed):
    pts = []
    for x in range(0, w + 32, 32):
        t = x / w
        y = base_y + amp * (0.55 * math.sin(t * 5.1 + seed)
                            + 0.30 * math.sin(t * 11.7 + seed * 2.3)
                            + 0.15 * math.sin(t * 23.9 + seed * 4.1))
        pts.append((x, y))
    pts += [(w, h), (0, h)]
    draw.polygon(pts, fill=color)


def glow(draw, cx, cy, r, color):
    for i in range(10, 0, -1):
        rr = r * i // 4
        a = 14
        draw.ellipse([cx - rr, cy - rr, cx + rr, cy + rr],
                     fill=tuple(min(255, color[k] + (10 - i) * a)
                                for k in range(3)))


def denoise_bands(img):
    """Light gaussian noise so the 256-colour palette does not
    band the smooth gradients into visible steps."""
    n = Image.effect_noise(img.size, 7).convert("RGB")
    return ImageChops.add(img, n, 1, -128)


def scene(w, h, sky, sun_xy, sun_c, ridges, lake_top, lake_c,
          darken_bottom=0.0, sun_r=34):
    img = vgrad(w, h, sky)
    d = ImageDraw.Draw(img)
    glow(d, sun_xy[0], sun_xy[1], min(w, h) // 9, sun_c)
    d.ellipse([sun_xy[0] - sun_r, sun_xy[1] - sun_r,
               sun_xy[0] + sun_r, sun_xy[1] + sun_r], fill=sun_c)
    for (base, amp, col, seed) in ridges:
        ridge(d, w, h, int(h * base), int(h * amp), col, seed)
    # lake: mirrored gradient + ripple strokes
    lake = vgrad(w, h - lake_top,
                 [(0.0, lake_c[0]), (1.0, lake_c[1])])
    img.paste(lake, (0, lake_top))
    d = ImageDraw.Draw(img)
    for i in range(90):
        y = lake_top + 12 + (i * 37) % max(1, h - lake_top - 24)
        cx = (i * 173) % w
        ln = 40 + (i * 29) % 130
        f = (y - lake_top) / max(1, h - lake_top)
        col = tuple(int(lake_c[1][k] + (255 - lake_c[1][k]) * 0.25 * f)
                    for k in range(3))
        d.line([cx - ln // 2, y, cx + ln // 2, y], fill=col, width=3)
    if darken_bottom > 0:
        dark = Image.new("RGB", (w, h), (6, 8, 20))
        mask = Image.new("L", (1, h), 0)
        mp = mask.load()
        for y in range(h):
            t = y / h
            mp[0, y] = int(255 * darken_bottom *
                           max(0.0, (t - 0.62) / 0.38) ** 1.5)
        img = Image.composite(dark, img, mask.resize((w, h)))
    return denoise_bands(img)


def wallpaper():
    return scene(
        1080, 2400,
        [(0.0, (38, 58, 110)), (0.34, (96, 108, 168)),
         (0.46, (232, 144, 106)), (0.52, (250, 190, 130)),
         (0.56, (70, 84, 138)), (1.0, (24, 32, 66))],
        (700, 1150), (255, 214, 150),
        [(0.40, 0.045, (52, 58, 108), 1.7),
         (0.46, 0.055, (34, 40, 84), 4.2),
         (0.52, 0.05, (20, 26, 58), 8.9)],
        1344, ((120, 96, 120), (16, 22, 52)),
        darken_bottom=0.55)


def photo():
    return scene(
        960, 420,
        [(0.0, (86, 140, 196)), (0.5, (168, 205, 232)),
         (0.62, (226, 238, 244)), (1.0, (60, 96, 140))],
        (300, 205), (255, 240, 200),
        [(0.42, 0.10, (74, 110, 138), 2.9),
         (0.55, 0.11, (44, 76, 110), 6.4)],
        262, ((150, 180, 200), (40, 74, 112)), sun_r=24)


def gal_lake():
    return scene(
        1080, 1440,
        [(0.0, (40, 110, 128)), (0.45, (120, 190, 188)),
         (0.58, (214, 238, 224)), (1.0, (30, 70, 84))],
        (760, 640), (255, 246, 205),
        [(0.40, 0.07, (46, 96, 104), 3.3),
         (0.50, 0.08, (28, 66, 78), 7.7)],
        806, ((130, 178, 172), (22, 54, 66)))


def gal_flow():
    w, h = 1080, 1440
    img = vgrad(w, h, [(0.0, (10, 12, 34)), (0.55, (22, 20, 54)),
                       (1.0, (8, 10, 26))])
    layer = Image.new("RGB", (w, h), (0, 0, 0))
    d = ImageDraw.Draw(layer)
    cols = [(64, 140, 255), (168, 85, 247), (34, 197, 160),
            (250, 160, 80)]
    for k, col in enumerate(cols):
        pts = []
        for x in range(0, w + 16, 16):
            t = x / w
            y = h * (0.22 + 0.16 * k) + 130 * math.sin(
                t * 4.4 + k * 1.9) + 60 * math.sin(t * 9.7 + k)
            pts.append((x, y))
        for wd, f in ((26, 0.25), (14, 0.5), (6, 1.0)):
            cc = tuple(int(c * f) for c in col)
            d.line(pts, fill=cc, width=wd, joint="curve")
    # additive-ish merge
    ip, lp = img.load(), layer.load()
    for y in range(h):
        for x in range(w):
            a, b = ip[x, y], lp[x, y]
            ip[x, y] = (min(255, a[0] + b[0]), min(255, a[1] + b[1]),
                        min(255, a[2] + b[2]))
    return denoise_bands(img)


# ---------------- tile mosaics ----------------

def slippy(lon, lat, z):
    n = 1 << z
    x = int((lon + 180.0) / 360.0 * n)
    r = math.radians(lat)
    y = int((1 - math.asinh(math.tan(r)) / math.pi) / 2 * n)
    return x, y


def mosaic(z, layer, w, h):
    cx, cy = slippy(COMPANY_LON, COMPANY_LAT, z)
    tw, th = w // 256 + 2, h // 256 + 2
    canvas = Image.new("RGB", (tw * 256, th * 256), (170, 190, 205))
    got = 0
    for i in range(tw):
        for j in range(th):
            tx, ty = cx - tw // 2 + i, cy - th // 2 + j
            if layer == "sat":
                p = os.path.join(TILES, "sat", str(z), str(tx),
                                 f"{ty}.jpg")
            else:
                p = os.path.join(TILES, str(z), str(tx), f"{ty}.png")
            if os.path.exists(p):
                try:
                    canvas.paste(Image.open(p).convert("RGB"),
                                 (i * 256, j * 256))
                    got += 1
                except Exception:
                    pass
    if got < (tw * th) * 4 // 5:
        return None
    ox = (tw * 256 - w) // 2
    oy = (th * 256 - h) // 2
    return canvas.crop((ox, oy, ox + w, oy + h))


# ---------------- packing (tile-identical records) ----------------

def packbits_encode(data):
    out = bytearray()
    i, n = 0, len(data)
    while i < n:
        run = 1
        while i + run < n and data[i + run] == data[i] and run < 128:
            run += 1
        if run >= 3:
            out.append(127 + run)
            out.append(data[i])
            i += run
            continue
        start = i
        i += run  # a 1-2 byte run is safe literal material
        while i < n and i - start < 128:
            r = 1
            while i + r < n and data[i + r] == data[i] and r < 3:
                r += 1
            if r >= 3:
                break
            take = min(r, 128 - (i - start))
            i += take
            if take < r:
                break
        out.append(i - start - 1)
        out += data[start:i]
    return bytes(out)


def packbits_decode(blob, want):
    out = bytearray()
    i = 0
    while len(out) < want:
        c = blob[i]
        i += 1
        if c < 128:
            out += blob[i:i + c + 1]
            i += c + 1
        else:
            out += bytes([blob[i]]) * (c - 127)
            i += 1
    return bytes(out)


def pack_image(img):
    q = img.quantize(colors=256, method=Image.MEDIANCUT,
                     dither=Image.NONE)
    pal = (q.getpalette() + [0] * 768)[:256 * 3]
    pal565 = bytearray()
    for i in range(256):
        r, g, b = pal[3 * i], pal[3 * i + 1], pal[3 * i + 2]
        v = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)
        pal565 += struct.pack("<H", v)
    idx = q.tobytes()
    enc = packbits_encode(idx)
    assert packbits_decode(enc, len(idx)) == idx, "round-trip failed"
    return bytes(pal565) + enc


def main():
    jobs = [
        ("wallpaper", "黄昏山湖", wallpaper()),
        ("photo", "湖畔", photo()),
        ("gal_lake", "湖畔", gal_lake()),
    ]
    sat = mosaic(15, "sat", 1080, 1440)
    if sat is not None:
        jobs.append(("gal_sat", "无锡卫星图", sat))
    std = mosaic(14, "std", 1080, 1440)
    if std is not None:
        jobs.append(("gal_std", "无锡街区", std))
    jobs.append(("gal_flow", "流光", gal_flow()))

    blob = bytearray()
    ents = []
    for name, label, img in jobs:
        rec = pack_image(img)
        ents.append((name, label, img.width, img.height, len(blob)))
        blob += rec
        print(f"{name}: {img.width}x{img.height} record "
              f"{len(rec)} B at off {ents[-1][4]}")
    with open(os.path.join(P1, "images.bin"), "wb") as f:
        f.write(blob)
    lines = ["/* generated by tools/pack-images.py - do not edit */",
             "struct img_ent { const char *name; const char *label;",
             "                 u16 w, h; u32 off; };",
             "static const struct img_ent IMAGES[] = {"]
    for name, label, w, h, off in ents:
        lines.append(f'    {{"{name}", "{label}", {w}, {h}, {off}}},')
    lines.append("};")
    lines.append(f"#define IMG_COUNT {len(ents)}")
    with open(os.path.join(P1, "images_index.h"), "w") as f:
        f.write("\n".join(lines) + "\n")
    print(f"images.bin {len(blob)} B, {len(ents)} images")


if __name__ == "__main__":
    main()
