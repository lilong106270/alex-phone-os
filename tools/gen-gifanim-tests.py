#!/usr/bin/env python3
"""gen-gifanim-tests.py - GIFANIM-S1 host validation set
for the multi-frame path in gifdec.h
(gifdec_decode_frames).

Every sample is HAND-BUILT with the GIF-S1 generator's
LZW encoder + block builder (imported from
gen-gif-tests.py), so frame rectangles, offsets,
disposal methods, delays, transparency, local palettes
and the NETSCAPE2.0 loop block are all exact. The
expected output of every frame is Pillow's own
seek-composited decode of the finished file (RGBA
blended over white, the GIF-S1 reference formula, run
through the guest's RGB565 formula), dumped per frame
as <name>.f<k>.u16; tools/gifanim_test.c compares the
guest decoder's composited canvases pixel-for-pixel
(GIF is lossless: no tolerance) and checks the
per-frame metadata (clamped delay, disposal, rect)
and the loop count against the manifest.

manifest.txt lines:
  name w h nframes loop delay0,delay1,... (ms, clamped)
  (disposal/rect facts are re-derived by the C test
   from a second line: name@ d0,d1,.. fx,fy,fw,fh;...)
negatives.txt lines: name expected_rc
  (for gifdec_decode_frames: 10 = E_TOOMANY)

Also writes arm64-p1/gifanim_test_data.h: the cycle4
sample's bytes plus its expected frames/delays/loop,
for the guest boot self-test in ui.c.

Usage: gen-gifanim-tests.py [outdir]
Default outdir: state/gifanim-s1/animtests
"""
import importlib.util
import os
import struct
import sys

from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    ROOT, "state", "gifanim-s1", "animtests")

spec = importlib.util.spec_from_file_location(
    "gg", os.path.join(ROOT, "tools", "gen-gif-tests.py"))
gg = importlib.util.module_from_spec(spec)
sys.argv = ["gen-gif-tests.py", os.path.join(
    ROOT, "state", "gifanim-s1", "_gg_unused")]
spec.loader.exec_module(gg)


def clamp_ms(cs):
    return 100 if cs <= 1 else cs * 10


def header(w, h, palette, bg=0, netscape=None):
    pal, pal_n = gg.pad_palette(palette)
    bits = pal_n.bit_length() - 2
    out = bytearray(b"GIF89a")
    out += struct.pack("<HHBBB", w, h, 0x80 | 0x70 | bits,
                       bg, 0)
    out += gg.pal_bytes(pal)
    if netscape is not None:
        out += b"\x21\xFF\x0BNETSCAPE2.0\x03\x01"
        out += struct.pack("<H", netscape)
        out += b"\x00"
    return out, pal_n


def gce(disposal, delay_cs, trans=-1):
    pk = (disposal << 2) | (1 if trans >= 0 else 0)
    return bytes((0x21, 0xF9, 4, pk, delay_cs & 0xFF,
                  (delay_cs >> 8) & 0xFF,
                  trans if trans >= 0 else 0, 0))


def frame(fx, fy, fw, fh, indices, pal_n, lct=None,
          interlace=False):
    if interlace:
        order = (list(range(0, fh, 8)) +
                 list(range(4, fh, 8)) +
                 list(range(2, fh, 4)) +
                 list(range(1, fh, 2)))
        stored = []
        for r in order:
            stored += indices[r * fw:(r + 1) * fw]
    else:
        stored = list(indices)
    mincode = max(2, (pal_n - 1).bit_length())
    out = bytearray()
    out.append(0x2C)
    pk = 0x40 if interlace else 0
    lct_n = 0
    lct_bytes = b""
    if lct is not None:
        lpal, lct_n = gg.pad_palette(lct)
        pk |= 0x80 | (lct_n.bit_length() - 2)
        lct_bytes = gg.pal_bytes(lpal)
        mincode = max(2, (lct_n - 1).bit_length())
    out += struct.pack("<HHHHB", fx, fy, fw, fh, pk)
    out += lct_bytes
    out.append(mincode)
    out += gg.subblocks(gg.lzw_pack(stored, mincode))
    return bytes(out)


def solid(fw, fh, idx):
    return [idx] * (fw * fh)


def rect_of(w, h, base, rx, ry, rw, rh, idx):
    out = []
    for y in range(h):
        for x in range(w):
            out.append(idx if rx <= x < rx + rw and
                       ry <= y < ry + rh else base)
    return out


def expected_frames(path):
    """Pillow seek-composited frames, RGBA over white,
    as RGB565 lists (the GIF-S1 reference formula)."""
    im = Image.open(path)
    frames = []
    for k in range(im.n_frames):
        im.seek(k)
        rgba = im.convert("RGBA")
        px = []
        for (r, g, b, a) in rgba.getdata():
            r = (r * a + 255 * (255 - a) + 127) // 255
            g = (g * a + 255 * (255 - a) + 127) // 255
            b = (b * a + 255 * (255 - a) + 127) // 255
            px.append(gg.to565(r, g, b))
        frames.append(px)
    return frames


def write_sample(name, data, delays_cs, disposals, rects,
                 loop):
    path = os.path.join(OUT, name + ".gif")
    with open(path, "wb") as fh:
        fh.write(data)
    frames = expected_frames(path)
    assert len(frames) == len(delays_cs), \
        f"{name}: PIL sees {len(frames)} frames, " \
        f"built {len(delays_cs)}"
    for k, px in enumerate(frames):
        with open(os.path.join(OUT, f"{name}.f{k}.u16"),
                  "wb") as fh:
            fh.write(struct.pack("<%dH" % len(px), *px))
    print(f"sample {name}: {len(frames)} frames "
          f"{len(data)}B loop={loop}")
    return path


def main():
    os.makedirs(OUT, exist_ok=True)
    manifest = []
    negatives = []

    # palette: 0 white 1 red 2 green 3 blue 4 yellow
    #          5 magenta 6 cyan 7 black
    PAL = [(255, 255, 255), (255, 0, 0), (0, 200, 0),
           (0, 0, 255), (255, 255, 0), (255, 0, 255),
           (0, 255, 255), (0, 0, 0)]

    def emit(name, w, h, parts, delays, disposals, rects,
             loop):
        """parts: list of GIF byte chunks (gce+frame)."""
        hdr, _ = header(w, h, PAL, bg=0, netscape=loop)
        data = bytes(hdr) + b"".join(parts) + b"\x3B"
        path = write_sample(name, data, delays, disposals,
                            rects, -1 if loop is None
                            else loop)
        im = Image.open(path)
        manifest.append(
            f"{name} {w} {h} {len(delays)} "
            f"{-1 if loop is None else loop} " +
            ",".join(str(clamp_ms(c)) for c in delays))
        manifest.append(
            f"{name}@ " + ";".join(
                f"{d},{r[0]},{r[1]},{r[2]},{r[3]}"
                for d, r in zip(disposals, rects)))
        return path

    # ---- cycle4: four full frames, plain disposal 1 --
    W, H = 24, 16
    parts, rects = [], []
    for i, c in enumerate((1, 2, 3, 4)):
        parts.append(gce(1, 50))
        parts.append(frame(0, 0, W, H, solid(W, H, c), 8))
        rects.append((0, 0, W, H))
    p_cycle4 = emit("cycle4", W, H, parts, [50] * 4,
                    [1] * 4, rects, 0)

    # ---- disp2 / disp3: the hand-verified trio --------
    W, H = 10, 6
    for tag, d1 in (("disp2", 2), ("disp3", 3),
                    ("disp1", 1)):
        parts = [
            gce(1, 10) + frame(0, 0, W, H,
                               solid(W, H, 1), 8),
            gce(d1, 20) + frame(3, 2, 4, 2,
                                solid(4, 2, 2), 8),
            gce(1, 30) + frame(0, 0, 3, 2,
                               solid(3, 2, 3), 8),
        ]
        emit(tag, W, H, parts, [10, 20, 30], [1, d1, 1],
             [(0, 0, 10, 6), (3, 2, 4, 2), (0, 0, 3, 2)],
             3)

    # ---- dispmix: transparency holes + all disposals -
    W, H = 20, 12
    f0 = rect_of(W, H, 1, 0, 0, W, H, 1)
    # frame 1: cyan block with a transparent hole (idx 0
    # is the transparent index; block corners show the
    # red beneath through the hole)
    f1 = []
    for y in range(6):
        for x in range(8):
            f1.append(0 if (x in (0, 7) or y in (0, 5))
                      else 6)
    f3 = solid(5, 4, 4)
    f4 = rect_of(W, H, 5, 0, 0, W, H, 5)
    parts = [
        gce(1, 40) + frame(0, 0, W, H, f0, 8),
        gce(0, 40, trans=0) + frame(6, 3, 8, 6, f1, 8),
        gce(2, 40) + frame(0, 0, 6, 5,
                           solid(6, 5, 2), 8),
        gce(3, 40) + frame(14, 7, 5, 4, f3, 8),
        gce(1, 40) + frame(0, 0, W, H, f4, 8),
    ]
    emit("dispmix", W, H, parts, [40] * 5,
         [1, 0, 2, 3, 1],
         [(0, 0, 20, 12), (6, 3, 8, 6), (0, 0, 6, 5),
          (14, 7, 5, 4), (0, 0, 20, 12)], 0)

    # ---- clamp: delays 0 / 1 / 25 cs, no NETSCAPE ----
    W, H = 8, 8
    parts = [
        gce(1, 0) + frame(0, 0, W, H, solid(W, H, 1), 8),
        gce(1, 1) + frame(0, 0, W, H, solid(W, H, 2), 8),
        gce(1, 25) + frame(0, 0, W, H, solid(W, H, 3), 8),
    ]
    emit("clamp", W, H, parts, [0, 1, 25], [1, 1, 1],
         [(0, 0, 8, 8)] * 3, None)

    # ---- lctanim: frame 1 carries its own palette ----
    W, H = 12, 8
    lct = [(10, 10, 10), (250, 128, 0), (0, 128, 250),
           (128, 0, 250)]
    parts = [
        gce(1, 30) + frame(0, 0, W, H, solid(W, H, 1), 8),
        gce(1, 30) + frame(2, 2, 6, 4, solid(6, 4, 1),
                           8, lct=lct),
        gce(1, 30) + frame(0, 0, W, H, solid(W, H, 3), 8),
    ]
    emit("lctanim", W, H, parts, [30, 30, 30], [1, 1, 1],
         [(0, 0, 12, 8), (2, 2, 6, 4), (0, 0, 12, 8)], 0)

    # ---- lace2: interlaced second frame --------------
    W, H = 16, 13
    idx = [(x + y) % 7 + 1 for y in range(H) for x in
           range(W)]
    parts = [
        gce(1, 30) + frame(0, 0, W, H, solid(W, H, 7),
                           8),
        gce(1, 30) + frame(0, 0, W, H, idx, 8,
                           interlace=True),
    ]
    emit("lace2", W, H, parts, [30, 30], [1, 1],
         [(0, 0, 16, 13)] * 2, 0)

    # ---- negatives for decode_frames ------------------
    # 40 frames: over the 32-frame budget -> E_TOOMANY
    W, H = 8, 8
    hdr, _ = header(W, H, PAL, bg=0, netscape=0)
    parts = []
    for i in range(40):
        parts.append(gce(1, 10))
        parts.append(frame(0, 0, W, H,
                           solid(W, H, 1 + i % 7), 8))
    data = bytes(hdr) + b"".join(parts) + b"\x3B"
    with open(os.path.join(OUT, "toomany.gif"),
              "wb") as fh:
        fh.write(data)
    negatives.append("toomany 10")
    print("sample toomany: 40 frames (negative rc=10)")

    # the real 65-frame adam7gif from the GIF-S1 set
    src = os.path.join(ROOT, "state", "gif-s1",
                       "giftests", "adam7.gif")
    if os.path.exists(src):
        with open(src, "rb") as fh:
            data = fh.read()
        with open(os.path.join(OUT, "adam65.gif"),
                  "wb") as fh:
            fh.write(data)
        negatives.append("adam65 10")
        print("sample adam65: real 65-frame file "
              "(negative rc=10)")

    with open(os.path.join(OUT, "manifest.txt"),
              "w") as fh:
        fh.write("\n".join(manifest) + "\n")
    with open(os.path.join(OUT, "negatives.txt"),
              "w") as fh:
        fh.write("\n".join(negatives) + "\n")

    # ---- guest self-test vector: cycle4 ---------------
    with open(p_cycle4, "rb") as fh:
        gif_bytes = fh.read()
    frames = expected_frames(p_cycle4)
    out = ["/* gifanim_test_data.h - generated by",
           "   tools/gen-gifanim-tests.py (the cycle4",
           "   sample of the GIFANIM-S1 host set): a",
           "   4-frame 24x16 GIF, delays 500 ms, loop 0,",
           "   with its Pillow-composited frames. */"]
    out.append("static const u8 gifanimtest_gif[] = {")
    for i in range(0, len(gif_bytes), 12):
        out.append("    " + ",".join(
            str(b) for b in gif_bytes[i:i + 12]) + ",")
    out.append("};")
    out.append(f"#define GIFANIMTEST_LEN "
               f"{len(gif_bytes)}")
    out.append("#define GIFANIMTEST_W 24")
    out.append("#define GIFANIMTEST_H 16")
    out.append("#define GIFANIMTEST_NF 4")
    flat = [px for fr in frames for px in fr]
    out.append("static const u16 gifanimtest_px[] = {")
    for i in range(0, len(flat), 8):
        out.append("    " + ",".join(
            str(v) for v in flat[i:i + 8]) + ",")
    out.append("};")
    with open(os.path.join(ROOT, "arm64-p1",
                           "gifanim_test_data.h"),
              "w") as fh:
        fh.write("\n".join(out) + "\n")
    print("wrote arm64-p1/gifanim_test_data.h")


if __name__ == "__main__":
    main()
