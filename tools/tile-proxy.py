#!/usr/bin/env python3
"""tile-proxy.py - NET-S2 live-tile forwarding proxy.

Runs on the QEMU host (the guest reaches it at 10.0.2.2:8125
through user-net). The guest's map asks for standard-layer
tiles that are not in its packed blob:

    GET /std/<z>/<x>/<y>.tile

The proxy answers with the tile in the kernel's own packed
record format (256-colour RGB565 palette + PackBits index
stream), produced by the *same* pack-tiles.py pack_tile()
that builds the embedded blob - so a live-fetched tile is
byte-identical to what an offline pack would have embedded,
and the guest decodes it through its existing PackBits path.

Why the proxy exists (the NET-S2 trade-off, recorded in
CHECKPOINT.md): the sandbox blocks host UDP, so the guest's
DNS client cannot resolve tile.openstreetmap.de here; and
the kernel has no PNG decoder by design - writing zlib
inflate + PNG unfiltering in-kernel would be a large new
surface for zero display gain. The proxy therefore does the
two things the guest cannot do in this environment: DNS
resolution and PNG -> packed transcode. The guest side -
TCP/HTTP fetch, LRU caching, compositing - is fully real.
A guest-side PNG decoder stays future work; the endpoint is
one constant pair in ui.c (NET_TILE_IP/NET_TILE_PORT).

Upstream: https://tile.openstreetmap.de/<z>/<x>/<y>.png
(the FOSSGIS mirror; tile.openstreetmap.org blocklists this
host's egress - see fetch-tiles.py). PNGs are cached under
tiles-cache/<z>/<x>/<y>.png (outside the pack manifest
rects, so the embedded blob never changes), packed records
under tiles-cache/packed/<md5>.bin, exactly like pack-tiles.
The policy block tile is rejected by md5, as in fetch-tiles.

Every request is logged (one line per tile: source
cache/upstream, PNG bytes, record bytes) to the log path
given as argv[1] - the host-side evidence for ui-drive's
nettiles mode.

Usage: tile-proxy.py [logpath] [port]
"""
import hashlib
import importlib.util
import os
import re
import sys
import threading
import time
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
CACHE = os.path.join(ROOT, "tiles-cache")
PACKED = os.path.join(CACHE, "packed")
UPSTREAM = "https://tile.openstreetmap.de/{z}/{x}/{y}.png"
UA = ("AlexPhoneOS/0.1 tile-proxy (live tile fetch for a "
      "self-written phone OS; contact via project page)")
BLOCK_MD5 = "8e8d1ff492c2bdae445a83ccdb8e449f"  # OSM policy tile

_spec = importlib.util.spec_from_file_location(
    "pack_tiles", os.path.join(HERE, "pack-tiles.py"))
pack_tiles = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(pack_tiles)

LOGPATH = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    ROOT, "logs", "parallel-nettiles-proxy.log")
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 8125
_log_lock = threading.Lock()
_fetch_lock = threading.Lock()  # serialise upstream fetches


def logline(msg):
    line = time.strftime("%Y-%m-%dT%H:%M:%S ") + msg
    with _log_lock:
        with open(LOGPATH, "a") as fh:
            fh.write(line + "\n")


def get_record(z, x, y):
    """(record bytes, source, png bytes) for one std tile."""
    png_path = os.path.join(CACHE, str(z), str(x), f"{y}.png")
    src = "cache"
    if os.path.isfile(png_path):
        with open(png_path, "rb") as fh:
            raw = fh.read()
    else:
        with _fetch_lock:
            if os.path.isfile(png_path):  # raced re-check
                with open(png_path, "rb") as fh:
                    raw = fh.read()
            else:
                url = UPSTREAM.format(z=z, x=x, y=y)
                req = urllib.request.Request(
                    url, headers={"User-Agent": UA})
                with urllib.request.urlopen(req,
                                            timeout=30) as resp:
                    raw = resp.read()
                if hashlib.md5(raw).hexdigest() == BLOCK_MD5:
                    raise ValueError("upstream policy block tile")
                os.makedirs(os.path.dirname(png_path),
                            exist_ok=True)
                with open(png_path, "wb") as fh:
                    fh.write(raw)
                src = "upstream"
                time.sleep(0.15)  # pacing, as in fetch-tiles
    md5 = hashlib.md5(raw).hexdigest()
    cpath = os.path.join(PACKED, md5 + ".bin")
    if os.path.isfile(cpath):
        with open(cpath, "rb") as fh:
            rec = fh.read()
        pack_tiles.unpackbits(rec[512:], 65536)  # re-verify
    else:
        rec, _mae, _idx = pack_tiles.pack_tile(raw)
        os.makedirs(PACKED, exist_ok=True)
        with open(cpath, "wb") as fh:
            fh.write(rec)
    return rec, src, len(raw)


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def log_message(self, *args):
        pass

    def do_GET(self):
        m = re.fullmatch(r"/std/(\d+)/(\d+)/(\d+)\.tile",
                         self.path)
        if not m:
            self.send_error(404)
            return
        z, x, y = (int(g) for g in m.groups())
        try:
            rec, src, pngn = get_record(z, x, y)
        except Exception as exc:  # upstream trouble -> 502
            logline(f"TILE std/{z}/{x}/{y} ERROR {exc}")
            self.send_error(502)
            return
        logline(f"TILE std/{z}/{x}/{y} src={src} "
                f"png={pngn} rec={len(rec)}")
        self.send_response(200)
        self.send_header("Content-Type",
                         "application/octet-stream")
        self.send_header("Content-Length", str(len(rec)))
        self.end_headers()
        self.wfile.write(rec)


if __name__ == "__main__":
    os.makedirs(os.path.dirname(LOGPATH), exist_ok=True)
    logline(f"tile-proxy up on :{PORT}")
    ThreadingHTTPServer(("0.0.0.0", PORT), Handler).serve_forever()
