#!/usr/bin/env python3
"""pack-tiles.py - convert the cached tiles into the kernel's
compact tile blob (run by arm64-p1/build.sh for BUILD_UI=1
builds, and standalone for verification).

Two layers share one blob and one sorted index:
  layer 0 "std": OpenStreetMap standard layer PNGs
                 (tiles-cache/<z>/<x>/<y>.png)
  layer 1 "sat": Esri World Imagery JPEGs
                 (tiles-cache/sat/<z>/<x>/<y>.jpg)

Format (tiles.bin; per-tile record, index in tiles_index.h):
  palette : 256 x u16 LE, RGB565 - per-tile adaptive palette
            (Pillow MEDIANCUT, no dithering, from the RGB tile)
  indices : 256x256 palette indices, PackBits-compressed:
            control 0..127   -> copy the next n+1 literal bytes
            control 128..255 -> repeat the next byte (n-127)
The kernel decodes a tile once into an RGB565-expanded u32
cache slot and blits from there - no PNG/JPEG decoder in the
kernel, by design. (The satellite layer quantises with a
small, measured error - aerial photos are not palette art;
the pack report carries the per-layer MAE.)

Also generated:
  arm64-p1/tiles_index.h  sorted tile index (layer in the key)
                          + home constants: MAP_HOME_* is the
                          Wuxi company view (z13), MAP_SZ_* the
                          demoted Shenzhen centre (z8)
  arm64-p1/merc_tab.h     inverse-Mercator table: 4097 x i32
                          lat milli-degrees over normalised
                          v = i/4096 (plus forward lookup by
                          binary search in the kernel)
  tiles-cache/pack-manifest.json   sizes + coverage per layer

Round-trip proof: every record is decoded back here and the
indices compared byte-for-byte with the quantised source.
Packed records are cached under tiles-cache/packed/<md5>.bin
(keyed by the source tile's md5) so rebuilds stay fast; a
cache hit still re-verifies the record decodes to 65536
indices, and the full byte-compare runs on every miss.
Sample tiles are rendered to results/ from the blob alone so
the packed quality can be eyeballed.
"""
import hashlib
import io
import json
import math
import os
import struct
import sys

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
CACHE = os.path.join(ROOT, "tiles-cache")
PACKED = os.path.join(CACHE, "packed")
P1 = os.path.join(ROOT, "arm64-p1")
BLOB = os.path.join(P1, "tiles.bin")

LAYERS = (("std", 0, "", "png"), ("sat", 1, "sat", "jpg"))


def packbits(data):
    out = bytearray()
    i, n = 0, len(data)
    while i < n:
        # run of >=3 identical bytes -> repeat packet
        j = i
        while j < n and data[j] == data[i] and j - i < 128:
            j += 1
        if j - i >= 3:
            out.append(127 + (j - i))
            out.append(data[i])
            i = j
            continue
        # literal packet: extend until a >=3 run starts
        start = i
        while i < n and i - start < 128:
            j = i
            while j < n and data[j] == data[i] and j - i < 128:
                j += 1
            if j - i >= 3 and i > start:
                break
            i += 1
        out.append(i - start - 1)
        out += data[start:i]
    return bytes(out)


def unpackbits(buf, want):
    out = bytearray()
    i = 0
    while len(out) < want:
        c = buf[i]
        i += 1
        if c < 128:
            out += buf[i:i + c + 1]
            i += c + 1
        else:
            out += bytes([buf[i]]) * (c - 127)
            i += 1
    assert len(out) == want, (len(out), want)
    return bytes(out)


def rgb565(r, g, b):
    return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)


def pack_tile(raw):
    """Source tile bytes -> (record bytes, mae, indices)."""
    img = Image.open(io.BytesIO(raw)).convert("RGB")
    assert img.size == (256, 256), img.size
    q = img.quantize(colors=256, method=Image.MEDIANCUT,
                     dither=Image.NONE)
    pal = q.getpalette()  # RGB triples; may be short
    pal = (list(pal) + [0] * 768)[:768]
    idx = q.tobytes()     # 65536 indices
    assert len(idx) == 65536
    qb = q.convert("RGB").tobytes()
    ob = img.tobytes()
    err = sum(abs(a - b) for a, b in zip(ob, qb))
    mae = err / len(ob)
    pal565 = bytearray()
    for i in range(256):
        r, g, b = pal[3 * i:3 * i + 3]
        pal565 += struct.pack("<H", rgb565(r, g, b))
    return bytes(pal565) + packbits(idx), mae, idx


def main():
    man_path = os.path.join(CACHE, "manifest.json")
    if not os.path.isfile(man_path):
        if os.path.isfile(BLOB):
            print("pack-tiles: no tile cache; keeping existing "
                  "tiles.bin")
            return 0
        sys.stderr.write("pack-tiles: tiles-cache/manifest.json "
                         "missing - run tools/fetch-tiles.py\n")
        return 1
    with open(man_path) as fh:
        man = json.load(fh)
    os.makedirs(PACKED, exist_ok=True)

    entries = []  # (key, layer, z, x, y, off, len)
    blob = bytearray()
    samples = {}
    stats = {}
    for lname, layer, subdir, ext in LAYERS:
        hashes = set()
        count = 0
        mae_sum, mae_worst = 0.0, 0.0
        layer_bytes = 0
        zooms = man["layers"][lname]
        for zs, rects in sorted(zooms.items(),
                                key=lambda kv: int(kv[0])):
            z = int(zs)
            tiles = set()
            for x0, y0, x1, y1 in rects:
                for x in range(x0, x1 + 1):
                    for y in range(y0, y1 + 1):
                        tiles.add((x, y))
            for x, y in sorted(tiles):
                if subdir:
                    p = os.path.join(CACHE, subdir, zs, str(x),
                                     f"{y}.{ext}")
                else:
                    p = os.path.join(CACHE, zs, str(x),
                                     f"{y}.{ext}")
                with open(p, "rb") as fh:
                    raw = fh.read()
                md5 = hashlib.md5(raw).hexdigest()
                hashes.add(md5)
                count += 1
                cpath = os.path.join(PACKED, md5 + ".bin")
                mpath = os.path.join(PACKED, md5 + ".mae")
                if os.path.isfile(cpath) and \
                        os.path.isfile(mpath):
                    with open(cpath, "rb") as fh:
                        rec = fh.read()
                    with open(mpath) as fh:
                        mae = float(fh.read())
                    # cheap re-verification on a cache hit
                    unpackbits(rec[512:], 65536)
                else:
                    rec, mae, idx = pack_tile(raw)
                    dec = unpackbits(rec[512:], 65536)
                    assert dec == idx, (lname, z, x, y)
                    with open(cpath, "wb") as fh:
                        fh.write(rec)
                    with open(mpath, "w") as fh:
                        fh.write(repr(mae))
                mae_sum += mae
                mae_worst = max(mae_worst, mae)
                off = len(blob)
                blob += rec
                layer_bytes += len(rec)
                key = (layer, z, x, y)
                entries.append((key, off, len(rec)))
                # centre-ish sample per layer/zoom for eyeball
                cx = sum(r[0] + r[2] for r in rects) // \
                    (2 * len(rects))
                cy = sum(r[1] + r[3] for r in rects) // \
                    (2 * len(rects))
                if x == cx and y == cy:
                    samples[(lname, z)] = rec
        # content guard: a healthy fetch has nearly all-distinct
        # tiles; a wall of identical files means an upstream
        # block page was cached as data (this happened once -
        # see fetch-tiles.py). Refuse to pack that.
        assert len(hashes) > count // 2, (
            f"{lname}: only {len(hashes)} distinct tiles among "
            f"{count} - upstream block page suspected")
        stats[lname] = {
            "tiles": count, "blob_bytes": layer_bytes,
            "mae_mean": round(mae_sum / max(count, 1), 3),
            "mae_worst": round(mae_worst, 3),
            "per_tile_avg": round(layer_bytes / max(count, 1)),
        }
    entries.sort()
    with open(BLOB, "wb") as fh:
        fh.write(blob)

    home, home2 = man["home"], man["home2"]
    with open(os.path.join(P1, "tiles_index.h"), "w") as fh:
        fh.write("/* generated by tools/pack-tiles.py - do not "
                 "edit */\n\n")
        fh.write("/* home view: Wuxi company centre, 2^32 "
                 "fixed-point normalised coords "
                 "(fetch-tiles.py manifest) */\n")
        fh.write(f"#define MAP_HOME_U {home['u32']}ULL\n")
        fh.write(f"#define MAP_HOME_V {home['v32']}ULL\n")
        fh.write("#define MAP_HOME_Z 13\n")
        fh.write("/* second home: Shenzhen centre (demoted "
                 "coverage, z8 window) */\n")
        fh.write(f"#define MAP_SZ_U {home2['u32']}ULL\n")
        fh.write(f"#define MAP_SZ_V {home2['v32']}ULL\n")
        fh.write("#define MAP_SZ_Z 8\n")
        fh.write("#define MAP_ZMIN 5\n")
        fh.write("#define MAP_ZMAX 15\n")
        fh.write("#define MAP_SAT_ZMIN 13\n\n")
        fh.write("struct tile_ent { unsigned char z; "
                 "unsigned char layer; unsigned short x, y; "
                 "unsigned int off, len; };\n")
        fh.write(f"#define TILE_COUNT {len(entries)}\n")
        fh.write("static const struct tile_ent TILES[TILE_COUNT]"
                 " = {\n")
        for (layer, z, x, y), off, ln in entries:
            fh.write(f"    {{{z}, {layer}, {x}, {y}, {off}, "
                     f"{ln}}},\n")
        fh.write("};\n")

    # inverse-Mercator table: lat_mdeg at v = i/4096
    with open(os.path.join(P1, "merc_tab.h"), "w") as fh:
        fh.write("/* generated by tools/pack-tiles.py - do not "
                 "edit */\n\n")
        fh.write("#define MERC_N 4096\n")
        fh.write("static const int MERC_LAT[MERC_N + 1] = {\n")
        for i in range(4097):
            v = i / 4096.0
            lat = math.degrees(math.atan(math.sinh(
                math.pi * (1.0 - 2.0 * v))))
            fh.write(f"    {int(round(lat * 1000))},\n")
        fh.write("};\n")

    # eyeball samples rendered from the blob alone
    resdir = os.path.join(ROOT, "results")
    os.makedirs(resdir, exist_ok=True)
    for (lname, z), rec in samples.items():
        pal565, idx = rec[:512], unpackbits(rec[512:], 65536)
        out = Image.new("RGB", (256, 256))
        px = []
        for i in idx:
            c = struct.unpack_from("<H", pal565, 2 * i)[0]
            r = ((c >> 11) & 31) * 255 // 31
            g = ((c >> 5) & 63) * 255 // 63
            b = (c & 31) * 255 // 31
            px.append((r, g, b))
        out.putdata(px)
        out.save(os.path.join(
            resdir, f"tiles-sample-{lname}-z{z}.png"))

    pack = {"tiles": len(entries), "blob_bytes": len(blob),
            "layers": stats}
    with open(os.path.join(CACHE, "pack-manifest.json"),
              "w") as fh:
        json.dump(pack, fh, indent=1)
    print(f"pack-tiles: {pack['tiles']} tiles, blob "
          f"{pack['blob_bytes']} bytes; " +
          "; ".join(
              f"{k}: {v['tiles']} tiles {v['blob_bytes']} B "
              f"MAE mean {v['mae_mean']} worst {v['mae_worst']}"
              for k, v in stats.items()))
    return 0


if __name__ == "__main__":
    sys.exit(main())
