#!/usr/bin/env python3
"""fetch-tiles.py - one-time tile fetch for the Alex Phone OS
tile map (standard layer: OpenStreetMap data; satellite layer:
Esri World Imagery). The guest has no network stack; tiles are
packed into the UI build by pack-tiles.py.

History / endpoint notes:
  * 2026-12-01 (tile step): Google tiles are unusable (API key
    + ToS + reach), so the standard layer is OSM data in the
    openstreetmap-carto style. tile.openstreetmap.org answers
    this host's egress with its "Access blocked" policy tile
    (HTTP 200, md5 8e8d1ff4...) for every request - the egress
    IP is evidently blocklisted there - so the fetch uses the
    FOSSGIS mirror tile.openstreetmap.de (same OSM data, same
    style; attribution unchanged). A content guard rejects the
    block tile instead of caching it as map data.
  * 2026-12-01 (Amap-standard step): the coverage centre moves
    to the user's company in Wuxi Xinwu (the reference Amap
    screenshot is centred there), and a satellite layer is
    added from the public Esri World Imagery tiles (same
    slippy grid, z13-z15 Wuxi windows only; attribution drawn
    in the app). Shenzhen is demoted to low-zoom coverage
    (z5-z8) with its POIs kept.

Policy care: a single bounded fetch of a few hundred tiles per
layer, descriptive User-Agent, sequential with pacing, cached
under tiles-cache/ and never re-fetched (existing files are
skipped).

Coverage (rectangles in tile space; a zoom may carry several
rects, the union is fetched):
  std z5   bbox lon 72..136, lat 18..54 (China) + Wuxi window
      z6   bbox lon 100..128, lat 20..35 + Wuxi window
      z7   bbox lon 110..126, lat 24..35 + Wuxi window
           (Shenzhen, Guangzhou, Hong Kong fall inside z6/z7)
      z8   Wuxi window 5x8 + Shenzhen window 5x8
      z9   Wuxi 6x8, z10 Wuxi 6x8, z11 Wuxi 5x8, z12 Wuxi 6x8,
      z13  Wuxi 6x8, z14 Wuxi 7x8, z15 Wuxi 8x8
  sat z13-z15: the same Wuxi windows as std (168 tiles,
      ~21 KB JPEG each measured 2026-12-01)

Writes tiles-cache/<z>/<x>/<y>.png (std),
tiles-cache/sat/<z>/<x>/<y>.jpg (sat) and
tiles-cache/manifest.json (rect lists per layer/zoom + counts
+ the Wuxi company home and the Shenzhen centre as 2^32
fixed-point u/v for the kernel).
"""
import hashlib
import json
import math
import os
import sys
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
CACHE = os.path.join(os.path.dirname(HERE), "tiles-cache")
UA = ("AlexPhoneOS/0.1 tile-map prep (one-time offline fetch; "
      "github-style project alex-phone-os)")
WX_LON, WX_LAT = 120.378, 31.497   # company, Wuxi Xinwu
SZ_LON, SZ_LAT = 114.0577, 22.5455  # Shenzhen centre (demoted)
# tile.openstreetmap.org "Access blocked" policy tile - never
# accept it as map data (see endpoint note in the docstring)
BLOCK_MD5 = "8e8d1ff492c2bdae445a83ccdb8e449f"
ESRI = ("https://server.arcgisonline.com/ArcGIS/rest/services/"
        "World_Imagery/MapServer/tile/{z}/{y}/{x}")


def lon2x(lon, z):
    return int((lon + 180.0) / 360.0 * (1 << z))


def lat2y(lat, z):
    r = math.radians(lat)
    return int((1.0 - math.log(math.tan(r) + 1.0 / math.cos(r))
                / math.pi) / 2.0 * (1 << z))


def bbox_rect(z, lon0, lat1, lon1, lat0):
    """lon/lat bbox -> tile rect (lat1 is the north edge)."""
    return (lon2x(lon0, z), lat2y(lat1, z),
            lon2x(lon1, z), lat2y(lat0, z))


def grid_rect(z, lon, lat, w, h):
    cx, cy = lon2x(lon, z), lat2y(lat, z)
    x0, y0 = cx - w // 2, cy - h // 2
    return (x0, y0, x0 + w - 1, y0 + h - 1)


def plan_std():
    def wx(z, w, h):
        return grid_rect(z, WX_LON, WX_LAT, w, h)

    def sz(z, w, h):
        return grid_rect(z, SZ_LON, SZ_LAT, w, h)

    return {
        5: [bbox_rect(5, 72, 54, 136, 18), wx(5, 5, 8)],
        6: [bbox_rect(6, 100, 35, 128, 20), wx(6, 5, 8)],
        7: [bbox_rect(7, 110, 35, 126, 24), wx(7, 5, 8)],
        8: [wx(8, 5, 8), sz(8, 5, 8)],
        9: [wx(9, 6, 8)],
        10: [wx(10, 6, 8)],
        11: [wx(11, 5, 8)],
        12: [wx(12, 6, 8)],
        13: [wx(13, 6, 8)],
        14: [wx(14, 7, 8)],
        15: [wx(15, 8, 8)],
    }


def plan_sat(std):
    return {z: list(std[z]) for z in (13, 14, 15)}


def rect_tiles(rects):
    s = set()
    for x0, y0, x1, y1 in rects:
        for x in range(x0, x1 + 1):
            for y in range(y0, y1 + 1):
                s.add((x, y))
    return s


def fetch_one(url, magic, block_md5=None):
    data = None
    for attempt in range(3):
        try:
            req = urllib.request.Request(url, headers={
                "User-Agent": UA})
            with urllib.request.urlopen(req, timeout=25) as fh:
                data = fh.read()
            break
        except Exception as e:  # noqa: BLE001
            print(f"  retry {url}: {e}")
            time.sleep(1.0)
    if not data or not data.startswith(magic):
        return None
    if block_md5 and hashlib.md5(data).hexdigest() == block_md5:
        return None
    return data


def fetch_layer(name, plan, subdir, ext, urlfmt, magic,
                block_md5=None):
    got = skip = fail = 0
    nbytes = 0
    for z in sorted(plan):
        tiles = rect_tiles(plan[z])
        for x, y in sorted(tiles):
            if subdir:
                d = os.path.join(CACHE, subdir, str(z), str(x))
            else:
                d = os.path.join(CACHE, str(z), str(x))
            p = os.path.join(d, f"{y}.{ext}")
            if os.path.exists(p) and os.path.getsize(p) > 0:
                skip += 1
                nbytes += os.path.getsize(p)
                continue
            url = urlfmt.format(z=z, x=x, y=y)
            data = fetch_one(url, magic, block_md5)
            if data is None:
                print(f"  FAIL {name} {z}/{x}/{y}")
                fail += 1
                continue
            os.makedirs(d, exist_ok=True)
            with open(p, "wb") as fh:
                fh.write(data)
            got += 1
            nbytes += len(data)
            time.sleep(0.15)  # pacing: be polite
        print(f"  {name} z{z} done (got={got} skip={skip} "
              f"fail={fail})", flush=True)
    return {"fetched": got, "cached": skip, "failed": fail,
            "bytes": nbytes, "tiles": got + skip}


def uv(lon, lat):
    u = int((lon + 180.0) / 360.0 * (1 << 32))
    r = math.radians(lat)
    v = int((1.0 - math.log(math.tan(r) + 1.0 / math.cos(r))
             / math.pi) / 2.0 * (1 << 32))
    return u, v


def main():
    std = plan_std()
    sat = plan_sat(std)
    for name, plan in (("std", std), ("sat", sat)):
        total = sum(len(rect_tiles(r)) for r in plan.values())
        print(f"plan {name}: {total} tiles over zooms "
              f"{min(plan)}..{max(plan)}", flush=True)
        for z in sorted(plan):
            print(f"  z{z}: {plan[z]} "
                  f"({len(rect_tiles(plan[z]))})", flush=True)

    r_std = fetch_layer(
        "std", std, "", "png",
        "https://tile.openstreetmap.de/{z}/{x}/{y}.png",
        b"\x89PNG", BLOCK_MD5)
    r_sat = fetch_layer(
        "sat", sat, "sat", "jpg", ESRI, b"\xff\xd8")

    wu, wv = uv(WX_LON, WX_LAT)
    su, sv = uv(SZ_LON, SZ_LAT)

    def ser(plan):
        return {str(z): [list(r) for r in rects]
                for z, rects in plan.items()}

    man = {
        "source_std": "OpenStreetMap data, standard "
                      "openstreetmap-carto style, via FOSSGIS "
                      "mirror tile.openstreetmap.de "
                      "(tile.openstreetmap.org blocklists this "
                      "egress; see fetch-tiles.py docstring)",
        "source_sat": "Esri World Imagery (public tile "
                      "endpoint, server.arcgisonline.com)",
        "attribution_std": "(c) OpenStreetMap contributors",
        "attribution_sat": "Imagery (c) Esri World Imagery",
        "home": {"name": "wuxi-company", "lon": WX_LON,
                 "lat": WX_LAT, "u32": wu, "v32": wv},
        "home2": {"name": "shenzhen", "lon": SZ_LON,
                  "lat": SZ_LAT, "u32": su, "v32": sv},
        "layers": {"std": ser(std), "sat": ser(sat)},
        "std": r_std, "sat": r_sat,
    }
    with open(os.path.join(CACHE, "manifest.json"), "w") as fh:
        json.dump(man, fh, indent=1)
    print(f"done: std {r_std}, sat {r_sat}")
    print(f"wuxi u32={wu} v32={wv}; shenzhen u32={su} v32={sv}")
    return 1 if (r_std["failed"] or r_sat["failed"]) else 0


if __name__ == "__main__":
    sys.exit(main())
