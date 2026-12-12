#!/usr/bin/env python3
"""gen-jpeg-tests.py - JPEG-S1 host validation set for
jpegdec.h, plus the guest boot selftest vectors.

Positive samples: deterministic PIL-built sources encoded
across the sampling x quality grid (4:4:4 / 4:2:2 / 4:2:0
/ grayscale, odd sizes, restart markers, one larger
photo-like image). For each, the reference decode is
Pillow/libjpeg itself, dumped as raw RGB888 (.rgb); the
C harness (tools/jpeg_test.c) decodes with the same
jpegdec.h the guest runs and grades per-channel error:
mean absolute error <= 2 and max <= 12 must hold.

Negative samples (negatives.txt, name + expected rc):
a PNG (rc=1, not a JPEG), an over-cap width (rc=5) and a
truncated stream (rc=-1: any nonzero). (A progressive
file was the rc=4 negative until PJPEG-S1 taught the
decoder SOF2; progressive samples are positive now and
live in the second set below.)

PJPEG-S1 adds a second set in state/pjpeg-s1/jpgtests:
progressive encodings (Pillow/libjpeg default multi-scan
script) across the sampling grid, restart markers in
progressive scans, a real-world photo converted to
progressive, and a mid-scan-truncated progressive file
as the negative (any nonzero rc). It also adds the
fourth guest selftest vector (a tiny progressive file)
and state/pjpeg-s1/demo-prog.jpg, the controlled browser
demo image (same 120x80 quadrant pattern, progressive).

JPEG-S2 adds a third set in state/jpeg-s2/jpgtests:
arithmetic-coded encodings (SOF9 sequential / SOF10
progressive, produced by cjpeg -arithmetic from
libjpeg-turbo-progs, plus non-default DAC conditioning
from tools/arith_dac_gen.c) across the same grid,
restart markers in both processes, a real-world photo,
and truncated/bad-DAC negatives. It also adds the fifth
and sixth guest selftest vectors (tiny arithmetic
sequential + progressive files) and
state/jpeg-s2/demo-arith.jpg, the controlled browser
demo image (same quadrant pattern, arithmetic SOF9).
Reference decodes are Pillow/libjpeg, whose arithmetic
decoder is the interop arbiter.

Also writes arm64-p1/jpeg_test_data.h: three tiny JPEGs
with their expected RGB565 pixels (Pillow decode run
through the guest's 565 formula), sampled at boot by
jpeg_selftest() in ui.c, and state/jpeg-s1/demo.jpg:
the controlled browser demo image for web-test-site.py
(120x80 four-quadrant pattern, q90 4:4:4).

Usage: gen-jpeg-tests.py [outdir]
Default outdir: state/jpeg-s1/jpgtests
"""
import io
import os
import random
import subprocess
import sys

from PIL import Image, ImageDraw, ImageFilter

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    ROOT, "state", "jpeg-s1", "jpgtests")


def grad_image(w, h):
    im = Image.new("RGB", (w, h))
    px = im.load()
    for y in range(h):
        for x in range(w):
            px[x, y] = (x * 255 // max(w - 1, 1),
                        y * 255 // max(h - 1, 1),
                        (x + y) * 255 // max(w + h - 2, 1))
    d = ImageDraw.Draw(im)
    d.ellipse([w // 6, h // 6, w // 2, h // 2], fill=(255, 200, 40))
    d.rectangle([w // 2, h // 3, w - 4, h - 4], fill=(30, 90, 200))
    d.ellipse([w // 3, h // 2, 2 * w // 3, 5 * h // 6],
              fill=(200, 40, 160))
    return im


def photo_image(w, h, seed=7):
    rnd = random.Random(seed)
    im = grad_image(w, h).filter(ImageFilter.GaussianBlur(2))
    d = ImageDraw.Draw(im, "RGBA")
    for _ in range(60):
        x = rnd.randrange(w)
        y = rnd.randrange(h)
        r = rnd.randrange(4, max(5, w // 5))
        col = (rnd.randrange(256), rnd.randrange(256),
               rnd.randrange(256), 110)
        d.ellipse([x - r, y - r, x + r, y + r], fill=col)
    return im.filter(ImageFilter.GaussianBlur(1))


def edges_image(w, h):
    im = Image.new("RGB", (w, h))
    d = ImageDraw.Draw(im)
    cols = [(255, 0, 0), (0, 255, 0), (0, 0, 255),
            (255, 255, 0), (0, 255, 255), (255, 0, 255),
            (255, 255, 255), (0, 0, 0)]
    bw = w // 4
    bh = h // 2
    for i, c in enumerate(cols):
        d.rectangle([(i % 4) * bw, (i // 4) * bh,
                     (i % 4 + 1) * bw - 1, (i // 4 + 1) * bh - 1],
                    fill=c)
    for y in range(h):  # 8px checker strip at the bottom
        for x in range(w):
            if y >= h - 8:
                v = 255 if ((x // 8) + (y // 8)) % 2 else 0
                im.putpixel((x, y), (v, 255 - v, v))
    return im


def gray_image(w, h):
    im = Image.new("L", (w, h))
    px = im.load()
    for y in range(h):
        for x in range(w):
            px[x, y] = (x * 3 + y * 5) % 256
    d = ImageDraw.Draw(im)
    d.ellipse([w // 5, h // 5, 3 * w // 5, 3 * h // 5], fill=230)
    d.rectangle([w // 2, h // 2, w - 3, h - 3], fill=40)
    return im


SAMPLES = [
    # name, image, save kwargs
    ("grad444", grad_image(96, 72), dict(quality=90, subsampling=0)),
    ("grad422", grad_image(96, 72), dict(quality=85, subsampling=1)),
    ("grad420", grad_image(96, 72), dict(quality=85, subsampling=2)),
    ("photo420q50", photo_image(128, 96), dict(quality=50, subsampling=2)),
    ("photo420q75", photo_image(128, 96), dict(quality=75, subsampling=2)),
    ("photo444q95", photo_image(128, 96), dict(quality=95, subsampling=0)),
    ("edges422", edges_image(96, 64), dict(quality=88, subsampling=1)),
    ("edges420", edges_image(96, 64), dict(quality=80, subsampling=2)),
    ("gray85", gray_image(80, 60), dict(quality=85)),
    ("odd420", photo_image(61, 43, seed=3), dict(quality=80, subsampling=2)),
    ("odd444", grad_image(37, 25), dict(quality=90, subsampling=0)),
    ("rst420", photo_image(128, 96, seed=11),
     dict(quality=80, subsampling=2, restart_marker_blocks=2)),
    ("big420", photo_image(256, 192, seed=5), dict(quality=82, subsampling=2)),
    ("tiny444", grad_image(8, 8), dict(quality=90, subsampling=0)),
]


def to565(r, g, b):
    return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)


def save_sample(name, im, kw):
    path = os.path.join(OUT, name + ".jpg")
    im.save(path, "JPEG", **kw)
    ref = Image.open(path).convert("RGB")
    with open(os.path.join(OUT, name + ".rgb"), "wb") as fh:
        fh.write(ref.tobytes())
    return ref.size


def main():
    os.makedirs(OUT, exist_ok=True)
    manifest = []
    for name, im, kw in SAMPLES:
        w, h = save_sample(name, im, kw)
        manifest.append(f"{name} {w} {h}")
        print(f"sample {name}: {w}x{h}")
    with open(os.path.join(OUT, "manifest.txt"), "w") as fh:
        fh.write("\n".join(manifest) + "\n")

    negs = []
    # not a JPEG at all: a PNG (E_SIGNATURE 1)
    p = os.path.join(OUT, "notjpg.jpg")
    grad_image(32, 24).save(p, "PNG")
    negs.append("notjpg 1")
    # over the 1024 width cap (E_TOOBIG 5)
    p = os.path.join(OUT, "huge.jpg")
    grad_image(1030, 10).save(p, "JPEG", quality=80, subsampling=2)
    negs.append("huge 5")
    # truncated stream: any nonzero rc
    src = open(os.path.join(OUT, "grad420.jpg"), "rb").read()
    with open(os.path.join(OUT, "trunc.jpg"), "wb") as fh:
        fh.write(src[:len(src) * 3 // 5])
    negs.append("trunc -1")
    with open(os.path.join(OUT, "negatives.txt"), "w") as fh:
        fh.write("\n".join(negs) + "\n")
    print("negatives:", ", ".join(negs))

    # ---- guest selftest vectors ----
    def quadrant(w, h):
        im = Image.new("RGB", (w, h))
        d = ImageDraw.Draw(im)
        d.rectangle([0, 0, w // 2 - 1, h // 2 - 1], fill=(240, 30, 30))
        d.rectangle([w // 2, 0, w - 1, h // 2 - 1], fill=(30, 200, 60))
        d.rectangle([0, h // 2, w // 2 - 1, h - 1], fill=(40, 60, 230))
        d.rectangle([w // 2, h // 2, w - 1, h - 1], fill=(240, 210, 30))
        return im

    def cjpeg_bytes(im, args):
        # arithmetic encoding via libjpeg-turbo's cjpeg;
        # Pillow can decode arithmetic JPEGs but not write
        # them (JPEG-S2)
        tmpdir = os.path.join(ROOT, "state", "jpeg-s2")
        os.makedirs(tmpdir, exist_ok=True)
        src = os.path.join(tmpdir, "vec-src.ppm")
        dst = os.path.join(tmpdir, "vec-dst.jpg")
        im.save(src)
        subprocess.run(["cjpeg", "-arithmetic"] + args +
                       ["-outfile", dst, src], check=True)
        return open(dst, "rb").read()

    vectors = [
        ("rgb444", quadrant(16, 16), dict(quality=92, subsampling=0)),
        ("rgb420", photo_image(16, 16, seed=9),
         dict(quality=85, subsampling=2)),
        ("gray", gray_image(12, 10), dict(quality=88)),
        ("prog420", photo_image(16, 16, seed=9),
         dict(quality=85, subsampling=2, progressive=True)),
        ("arith444", quadrant(16, 16),
         ["-quality", "92", "-sample", "1x1"]),
        ("arithprog420", photo_image(16, 16, seed=9),
         ["-quality", "85", "-sample", "2x2", "-progressive"]),
    ]
    hdr = ["/* jpeg_test_data.h - guest JPEG selftest vectors.",
           "   Generated by tools/gen-jpeg-tests.py; do not edit.",
           "   Six tiny JPEGs with their expected RGB565 pixels",
           "   (Pillow's decode through the guest's 565 formula);",
           "   jpeg_selftest() in ui.c compares the guest decode",
           "   per channel with tolerance - JPEG is lossy, so",
           "   unlike the PNG vectors this is a sampled check,",
           "   not pixel-exact (JPEG-S1; arithmetic vectors",
           "   JPEG-S2). */",
           ""]
    for name, im, kw in vectors:
        if isinstance(kw, list):
            data = cjpeg_bytes(im, kw)
        else:
            buf = io.BytesIO()
            im.save(buf, "JPEG", **kw)
            data = buf.getvalue()
        ref = Image.open(io.BytesIO(data)).convert("RGB")
        w, h = ref.size
        px = [to565(*ref.getpixel((x, y)))
              for y in range(h) for x in range(w)]
        hdr.append(f"static const u8 jpgtest_{name}"
                   f"[{len(data)}] = {{")
        for i in range(0, len(data), 12):
            hdr.append("    " + ",".join(
                str(b) for b in data[i:i + 12]) + ",")
        hdr.append("};")
        hdr.append(f"static const u16 jpgtest_{name}_px"
                   f"[{len(px)}] = {{")
        for i in range(0, len(px), 6):
            hdr.append("    " + ",".join(
                f"0x{v:04x}" for v in px[i:i + 6]) + ",")
        hdr.append("};")
        hdr.append(f"#define JPGTEST_{name.upper()}_W {w}")
        hdr.append(f"#define JPGTEST_{name.upper()}_H {h}")
        hdr.append("")
        print(f"vector {name}: {w}x{h}, {len(data)} bytes")
    with open(os.path.join(ROOT, "arm64-p1", "jpeg_test_data.h"),
              "w") as fh:
        fh.write("\n".join(hdr))

    # ---- controlled browser demo image (web-test-site) ----
    demo = quadrant(120, 80)
    dpath = os.path.join(ROOT, "state", "jpeg-s1", "demo.jpg")
    demo.save(dpath, "JPEG", quality=90, subsampling=0)
    print(f"demo.jpg: {os.path.getsize(dpath)} bytes -> {dpath}")

    # ---- PJPEG-S1 progressive sample set ----
    pjdir = os.path.join(ROOT, "state", "pjpeg-s1", "jpgtests")
    os.makedirs(pjdir, exist_ok=True)
    prog_samples = [
        ("prog444", grad_image(96, 72),
         dict(quality=90, subsampling=0, progressive=True)),
        ("prog422", grad_image(96, 72),
         dict(quality=85, subsampling=1, progressive=True)),
        ("prog420", photo_image(128, 96),
         dict(quality=80, subsampling=2, progressive=True)),
        ("prog420q50", photo_image(128, 96),
         dict(quality=50, subsampling=2, progressive=True)),
        ("prog444q95", photo_image(128, 96),
         dict(quality=95, subsampling=0, progressive=True)),
        ("proggray", gray_image(80, 60),
         dict(quality=85, progressive=True)),
        ("progodd420", photo_image(61, 43, seed=3),
         dict(quality=80, subsampling=2, progressive=True)),
        ("progrst420", photo_image(128, 96, seed=11),
         dict(quality=80, subsampling=2, progressive=True,
              restart_marker_blocks=2)),
    ]
    pman = []
    for name, im, kw in prog_samples:
        path = os.path.join(pjdir, name + ".jpg")
        im.save(path, "JPEG", **kw)
        ref = Image.open(path).convert("RGB")
        with open(os.path.join(pjdir, name + ".rgb"), "wb") as fh:
            fh.write(ref.tobytes())
        pman.append(f"{name} {ref.size[0]} {ref.size[1]}")
        print(f"prog sample {name}: {ref.size[0]}x{ref.size[1]}")
    # real-world photo: a genuine photograph (feed media
    # cache; the original is itself a progressive-encoded
    # 1280x800 web photo - too wide for the decoder cap, so
    # it is resized to 640x400 and re-encoded progressive
    # by libjpeg here; provenance noted, not hidden)
    srcphoto = ("/home/hatch/workspace/feed/media/3p/"
                "8f540bbf993d145b82c4d86aed5a84adbdab5c4eb7c22d5"
                "eec254e1586879216/hero.jpg")
    rpath = os.path.join(pjdir, "realphoto.jpg")
    if os.path.exists(srcphoto):
        rim = Image.open(srcphoto).convert("RGB")
        rim = rim.resize((640, 400), Image.LANCZOS)
        rim.save(rpath, "JPEG", quality=85, subsampling=2,
                 progressive=True)
    else:
        # feed-cache source rotated away (JPEG-S2 rerun):
        # keep the previously generated sample as-is
        assert os.path.exists(rpath), "realphoto.jpg missing"
        print("prog sample realphoto: source gone, "
              "keeping existing file")
    ref = Image.open(rpath).convert("RGB")
    with open(os.path.join(pjdir, "realphoto.rgb"), "wb") as fh:
        fh.write(ref.tobytes())
    pman.append(f"realphoto {ref.size[0]} {ref.size[1]}")
    print(f"prog sample realphoto: {ref.size[0]}x{ref.size[1]}"
          f" (source {srcphoto})")
    with open(os.path.join(pjdir, "manifest.txt"), "w") as fh:
        fh.write("\n".join(pman) + "\n")
    pnegs = []
    # progressive stream truncated mid-scan: any nonzero rc
    src = open(os.path.join(pjdir, "prog420.jpg"), "rb").read()
    with open(os.path.join(pjdir, "progtrunc.jpg"), "wb") as fh:
        fh.write(src[:len(src) * 11 // 20])
    pnegs.append("progtrunc -1")
    # not a JPEG at all: a PNG (E_SIGNATURE 1)
    grad_image(32, 24).save(os.path.join(pjdir, "prognot.jpg"),
                            "PNG")
    pnegs.append("prognot 1")
    with open(os.path.join(pjdir, "negatives.txt"), "w") as fh:
        fh.write("\n".join(pnegs) + "\n")
    print("prog negatives:", ", ".join(pnegs))

    # ---- PJPEG-S1 controlled browser demo image ----
    demo = quadrant(120, 80)
    dpath = os.path.join(ROOT, "state", "pjpeg-s1",
                         "demo-prog.jpg")
    demo.save(dpath, "JPEG", quality=90, subsampling=0,
              progressive=True)
    print(f"demo-prog.jpg: {os.path.getsize(dpath)} bytes"
          f" -> {dpath}")

    # ---- JPEG-S2 arithmetic-coded sample set ----
    ajdir = os.path.join(ROOT, "state", "jpeg-s2", "jpgtests")
    os.makedirs(ajdir, exist_ok=True)
    # non-default DAC conditioning needs the libjpeg API;
    # cjpeg only emits the defaults (L=0, U=1, Kx=5)
    dacgen = os.path.join(ROOT, "state", "jpeg-s2",
                          "arith_dac_gen")
    subprocess.run(
        ["gcc", "-O2", "-o", dacgen,
         os.path.join(ROOT, "tools", "arith_dac_gen.c"),
         "-ljpeg"], check=True)

    def arith_sample(name, im, args, dac=None):
        gray = im.mode == "L"
        src = os.path.join(ajdir, name + (".pgm" if gray
                                          else ".ppm"))
        dst = os.path.join(ajdir, name + ".jpg")
        im.save(src)
        if dac is not None:
            q, sample, prog = args
            cmd = [dacgen, src, dst, str(q), sample] + \
                [str(v) for v in dac]
            if prog:
                cmd.append("progressive")
        else:
            cmd = ["cjpeg", "-arithmetic"] + args + \
                ["-outfile", dst, src]
        subprocess.run(cmd, check=True)
        os.remove(src)
        ref = Image.open(dst).convert("RGB")
        with open(os.path.join(ajdir, name + ".rgb"),
                  "wb") as fh:
            fh.write(ref.tobytes())
        print(f"arith sample {name}: {ref.size[0]}x"
              f"{ref.size[1]}")
        return f"{name} {ref.size[0]} {ref.size[1]}"

    aman = []
    seq_samples = [
        ("a444", grad_image(96, 72),
         ["-quality", "90", "-sample", "1x1"]),
        ("a422", grad_image(96, 72),
         ["-quality", "85", "-sample", "2x1"]),
        ("a420", grad_image(96, 72),
         ["-quality", "85", "-sample", "2x2"]),
        ("a420q50", photo_image(128, 96),
         ["-quality", "50", "-sample", "2x2"]),
        ("a420q10", photo_image(128, 96),
         ["-quality", "10", "-sample", "2x2"]),
        ("a444q95", photo_image(128, 96),
         ["-quality", "95", "-sample", "1x1"]),
        ("a444q100", grad_image(96, 72),
         ["-quality", "100", "-sample", "1x1"]),
        ("aedges420", edges_image(96, 64),
         ["-quality", "80", "-sample", "2x2"]),
        ("agray", gray_image(80, 60), ["-quality", "85"]),
        ("aodd420", photo_image(61, 43, seed=3),
         ["-quality", "80", "-sample", "2x2"]),
        ("aodd444", grad_image(37, 25),
         ["-quality", "90", "-sample", "1x1"]),
        ("arst420", photo_image(128, 96, seed=11),
         ["-quality", "80", "-sample", "2x2",
          "-restart", "2B"]),
        ("arst444", grad_image(96, 72),
         ["-quality", "90", "-sample", "1x1",
          "-restart", "1B"]),
        ("abig420", photo_image(256, 192, seed=5),
         ["-quality", "82", "-sample", "2x2"]),
        ("atiny444", grad_image(8, 8),
         ["-quality", "90", "-sample", "1x1"]),
    ]
    prog_samples_a = [
        ("aprog444", grad_image(96, 72),
         ["-quality", "90", "-sample", "1x1", "-progressive"]),
        ("aprog422", grad_image(96, 72),
         ["-quality", "85", "-sample", "2x1", "-progressive"]),
        ("aprog420", photo_image(128, 96),
         ["-quality", "80", "-sample", "2x2", "-progressive"]),
        ("aprog420q50", photo_image(128, 96),
         ["-quality", "50", "-sample", "2x2", "-progressive"]),
        ("aprog444q95", photo_image(128, 96),
         ["-quality", "95", "-sample", "1x1", "-progressive"]),
        ("aproggray", gray_image(80, 60),
         ["-quality", "85", "-progressive"]),
        ("aprogodd420", photo_image(61, 43, seed=3),
         ["-quality", "80", "-sample", "2x2", "-progressive"]),
        ("aprogrst420", photo_image(128, 96, seed=11),
         ["-quality", "80", "-sample", "2x2", "-progressive",
          "-restart", "2B"]),
    ]
    for name, im, args in seq_samples + prog_samples_a:
        aman.append(arith_sample(name, im, args))
    # real-world photo, arithmetic progressive: lossless
    # jpegtran transcode of the PJPEG-S1 realphoto sample
    # (identical coefficients, arithmetic entropy coding)
    dst = os.path.join(ajdir, "arealphoto.jpg")
    subprocess.run(
        ["jpegtran", "-arithmetic", "-progressive",
         "-outfile", dst,
         os.path.join(pjdir, "realphoto.jpg")], check=True)
    ref = Image.open(dst).convert("RGB")
    with open(os.path.join(ajdir, "arealphoto.rgb"),
              "wb") as fh:
        fh.write(ref.tobytes())
    aman.append(f"arealphoto {ref.size[0]} {ref.size[1]}")
    print(f"arith sample arealphoto: {ref.size[0]}x"
          f"{ref.size[1]}")
    # non-default DAC conditioning (L0 U0 K0 L1 U1 K1)
    aman.append(arith_sample(
        "adac420", photo_image(128, 96), (85, "2x2", False),
        dac=(1, 2, 3, 0, 3, 8)))
    aman.append(arith_sample(
        "adacprog420", photo_image(128, 96), (85, "2x2", True),
        dac=(1, 2, 3, 0, 3, 8)))
    aman.append(arith_sample(
        "adac444", grad_image(96, 72), (90, "1x1", False),
        dac=(2, 4, 1, 1, 1, 20)))
    aman.append(arith_sample(
        "adacgray", gray_image(80, 60), (85, "1x1", False),
        dac=(1, 2, 3, 0, 1, 5)))
    with open(os.path.join(ajdir, "manifest.txt"), "w") as fh:
        fh.write("\n".join(aman) + "\n")
    anegs = []
    # sequential arithmetic truncated mid-scan
    src = open(os.path.join(ajdir, "a420.jpg"), "rb").read()
    with open(os.path.join(ajdir, "atrunc.jpg"), "wb") as fh:
        fh.write(src[:len(src) * 3 // 5])
    anegs.append("atrunc -1")
    # progressive arithmetic truncated mid-scan
    src = open(os.path.join(ajdir, "aprog420.jpg"),
               "rb").read()
    with open(os.path.join(ajdir, "aprogtrunc.jpg"),
              "wb") as fh:
        fh.write(src[:len(src) * 11 // 20])
    anegs.append("aprogtrunc -1")
    # DAC with an out-of-range table id (Tb=5): E_FORMAT 3
    src = bytearray(open(os.path.join(ajdir, "adac420.jpg"),
                         "rb").read())
    i = src.find(b"\xff\xcc")
    assert i >= 0
    src[i + 4] = 0x05  # Tc=0, Tb=5
    with open(os.path.join(ajdir, "adacbad.jpg"), "wb") as fh:
        fh.write(src)
    anegs.append("adacbad 3")
    # not a JPEG at all: a PNG (E_SIGNATURE 1)
    grad_image(32, 24).save(os.path.join(ajdir, "anotjpg.jpg"),
                            "PNG")
    anegs.append("anotjpg 1")
    with open(os.path.join(ajdir, "negatives.txt"), "w") as fh:
        fh.write("\n".join(anegs) + "\n")
    print("arith negatives:", ", ".join(anegs))

    # ---- JPEG-S2 controlled browser demo image ----
    dpath = os.path.join(ROOT, "state", "jpeg-s2",
                         "demo-arith.jpg")
    src = os.path.join(ROOT, "state", "jpeg-s2",
                       "demo-src.ppm")
    quadrant(120, 80).save(src)
    subprocess.run(["cjpeg", "-arithmetic", "-quality", "90",
                    "-sample", "1x1", "-outfile", dpath, src],
                   check=True)
    os.remove(src)
    print(f"demo-arith.jpg: {os.path.getsize(dpath)} bytes"
          f" -> {dpath}")


if __name__ == "__main__":
    main()
