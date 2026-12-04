#!/usr/bin/env python3
"""data-proxy.py - NET-S4 live-data proxy.

Runs on the QEMU host (the guest reaches it at 10.0.2.2:8127
through user-net). Serves the two tiny JSON documents that
replace the guest's last built-in/sample datasets:

    GET /wx.json   current weather + today's high/low for the
                   company point (Wuxi Xinwu, 120.378E,
                   31.497N) from Open-Meteo (no API key):
                   {"temp":17.6,"code":0,"hi":22.0,"lo":7.7}
                   (temp/hi/lo in deg C, code = WMO code)
    GET /fx.json   ECB reference rates via Frankfurter (no
                   API key), inverted to CNY per one unit of
                   foreign currency, 6 decimals, with the
                   upstream data date kept verbatim:
                   {"date":"2026-11-30","USD":6.652904,
                    "EUR":7.247032,"JPY":0.041672,
                    "HKD":0.849318}
    GET /time      TIME-S1: the proxy host's own current unix
                   epoch, {"epoch":1796122322}. The guest
                   applies it as its wall-clock epoch base, so
                   every wall-clock consumer (home/lock date,
                   calendar today, world clock, alarm, TOTP)
                   leaves the built-in 2026-11-24 base and runs
                   on real time. Not cached - the value IS the
                   moment it is served.

The proxy exists for the same reason as tile-proxy.py and
web-proxy.py (the NET-S2 pattern): the guest cannot resolve
names in this sandbox (host UDP is blocked, so its own DNS
client starves) and the upstreams are https, which the
guest's minimal stack does not speak. The guest's fetch,
parse and display path is entirely real; only name
resolution + TLS + JSON reshaping happen here. Upstream
answers are cached for 120 s so a boot-time pull and the
driver's cross-check see the same numbers. Every request
is logged (one line) to the log path given as argv[1] -
the host-side evidence for ui-drive's live mode.

Usage: data-proxy.py [logpath] [port]
"""
import json
import os
import sys
import threading
import time
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
LOGPATH = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    ROOT, "logs", "parallel-live-proxy.log")
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 8127
UA = "AlexPhoneOS/0.1 data-proxy (live data for a self-written phone OS)"
WX_URL = ("https://api.open-meteo.com/v1/forecast"
          "?latitude=31.497&longitude=120.378"
          "&current=temperature_2m,weather_code"
          "&daily=temperature_2m_max,temperature_2m_min"
          "&timezone=Asia%2FShanghai&forecast_days=1")
FX_URL = ("https://api.frankfurter.dev/v1/latest"
          "?from=CNY&to=USD,EUR,JPY,HKD")
CACHE_TTL = 120
_log_lock = threading.Lock()
_cache_lock = threading.Lock()
_cache = {"wx": (0.0, None), "fx": (0.0, None)}


def logline(msg):
    line = time.strftime("%Y-%m-%dT%H:%M:%S ") + msg
    with _log_lock:
        with open(LOGPATH, "a") as fh:
            fh.write(line + "\n")


def fetch_json(url):
    """Upstream JSON through urllib, which honours the
    sandbox's egress proxy from the environment - the same
    route web-proxy.py and tile-proxy.py take."""
    req = urllib.request.Request(url, headers={
        "User-Agent": UA, "Accept": "application/json"})
    with urllib.request.urlopen(req, timeout=30) as resp:
        return json.loads(resp.read().decode("utf-8"))


def wx_doc():
    now = time.time()
    with _cache_lock:
        ts, body = _cache["wx"]
        if body is not None and now - ts < CACHE_TTL:
            return body, "cache"
    d = fetch_json(WX_URL)
    doc = {"temp": d["current"]["temperature_2m"],
           "code": d["current"]["weather_code"],
           "hi": d["daily"]["temperature_2m_max"][0],
           "lo": d["daily"]["temperature_2m_min"][0]}
    body = json.dumps(doc, separators=(",", ":")).encode()
    with _cache_lock:
        _cache["wx"] = (now, body)
    logline(f"DATA wx temp={doc['temp']} code={doc['code']} "
            f"hi={doc['hi']} lo={doc['lo']} src=upstream")
    return body, "upstream"


def fx_doc():
    now = time.time()
    with _cache_lock:
        ts, body = _cache["fx"]
        if body is not None and now - ts < CACHE_TTL:
            return body, "cache"
    d = fetch_json(FX_URL)
    rates = d["rates"]
    inv = {c: 1.0 / rates[c] for c in ("USD", "EUR", "JPY", "HKD")}
    body = ('{"date":"%s","USD":%.6f,"EUR":%.6f,"JPY":%.6f,'
            '"HKD":%.6f}' % (d["date"], inv["USD"], inv["EUR"],
                             inv["JPY"], inv["HKD"])).encode()
    with _cache_lock:
        _cache["fx"] = (now, body)
    logline(f"DATA fx date={d['date']} "
            + " ".join(f"{c}={inv[c]:.6f}"
                       for c in ("USD", "EUR", "JPY", "HKD"))
            + " src=upstream")
    return body, "upstream"


def time_doc():
    epoch = int(time.time())
    logline(f"DATA time epoch={epoch}")
    return json.dumps({"epoch": epoch},
                      separators=(",", ":")).encode()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def log_message(self, *args):
        pass

    def do_GET(self):
        try:
            if self.path == "/wx.json":
                body, _src = wx_doc()
            elif self.path == "/fx.json":
                body, _src = fx_doc()
            elif self.path == "/time":
                body = time_doc()
            else:
                self.send_error(404,
                                "wx.json / fx.json / time only")
                return
        except Exception as exc:
            logline(f"DATA {self.path} ERROR {exc}")
            self.send_error(502, "upstream fetch failed")
            return
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


if __name__ == "__main__":
    os.makedirs(os.path.dirname(LOGPATH), exist_ok=True)
    logline(f"data-proxy up on :{PORT}")
    ThreadingHTTPServer(("0.0.0.0", PORT), Handler).serve_forever()
