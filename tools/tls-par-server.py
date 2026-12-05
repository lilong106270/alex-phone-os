#!/usr/bin/env python3
"""TLS-S4 fixture: a small threaded HTTPS server for the
concurrent-TLS acceptance legs.

Serves, on one port, with the TLS-S1 test PKI certificates
(state/tls-s1/<name>.crt/.key):

  /tpar.html   page with four https images, each delayed
               300 ms server-side, so a serial fetch pays
               ~4x300 ms of pure delay while a 4-session
               fetch pays ~1x300 ms
  /timg/N.png  the Nth image (120x80 four-quadrant PNG,
               the TCP-S2 /parimg colour scheme), delayed
               300 ms
  /tmix.html   mixed page: one https stylesheet, two
               https images (delayed), one https script
  /tmix.css    one rule colouring .mixnote
  /tmix.js     one console.log line
  /tbad.html   page whose first image points at the
               wrong-CA server on :8452 (must be refused
               with a cert error) and whose second image
               is a good one from this server
  /ats.html    HTTP-S1: page served with the raw ATS
               header shape (all-lowercase names, trailing
               access-control-expose-headers naming
               "Content-Length"); /atsimg.html + /atsimg.png
               are the same shape wrapped around an image

Every request is logged with a wall-clock timestamp so
the host can prove the guest's requests overlapped.

Usage: tls-par-server.py <log> <port> <certname> <ver>
  ver: any | 12 (TLS <= 1.2) | 13 (TLS >= 1.3)
"""
import os
import socket
import ssl
import struct
import sys
import threading
import time
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOGPATH = sys.argv[1]
PORT = int(sys.argv[2])
CERT = sys.argv[3]
VER = sys.argv[4] if len(sys.argv) > 4 else "any"
DELAY = 0.3
BADPORT = 8452


def _chunk(typ, data):
    return (struct.pack(">I", len(data)) + typ + data +
            struct.pack(">I", zlib.crc32(typ + data) & 0xFFFFFFFF))


def _par_png(i):
    tl = (255, 32 * i, 0)
    tr = (0, 255, 32 * i)
    bl = (32 * i, 0, 255)
    br = (200, 200, 200)
    raw = bytearray()
    for y in range(80):
        raw.append(0)
        for x in range(120):
            if y < 40:
                px = tl if x < 60 else tr
            else:
                px = bl if x < 60 else br
            raw += bytes(px)
    png = bytearray(b"\x89PNG\r\n\x1a\n")
    png += _chunk(b"IHDR", struct.pack(">IIBBBBB", 120, 80,
                                       8, 2, 0, 0, 0))
    png += _chunk(b"IDAT", zlib.compress(bytes(raw)))
    png += _chunk(b"IEND", b"")
    return bytes(png)


PNGS = [_par_png(i) for i in range(4)]

TPAR = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>TLS Parallel Page</title>
</head>
<body>
<h1>TLS parallel image page</h1>
<p>Four https images, each delayed on the server.</p>
""" + "\n".join(
    f'<img src="https://127.0.0.1:{PORT}/timg/{i}.png" '
    f'alt="timg{i}">'
    for i in range(4)) + """
<p>All four images arrived.</p>
</body>
</html>
"""

TMIX = f"""<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>TLS Mixed Page</title>
<link rel="stylesheet" href="https://127.0.0.1:{PORT}/tmix.css">
</head>
<body>
<h1>TLS mixed subresources</h1>
<p class="mixnote">This paragraph wears the sheet colour.</p>
<img src="https://127.0.0.1:{PORT}/timg/0.png" alt="mix0">
<img src="https://127.0.0.1:{PORT}/timg/1.png" alt="mix1">
<script src="https://127.0.0.1:{PORT}/tmix.js"></script>
</body>
</html>
"""

ATS = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>ATS Header Page</title>
</head>
<body>
<h1>ATS-shaped response headers</h1>
<p>Lowercase header names, expose-headers last.</p>
<p>The body must survive the split.</p>
</body>
</html>
"""

ATSIMG = f"""<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>ATS Image Page</title>
</head>
<body>
<h1>One ATS-headed image</h1>
<img src="https://127.0.0.1:{PORT}/atsimg.png" alt="atsimg">
</body>
</html>
"""

TMIX_CSS = ".mixnote { color: #123456; }\n"
TMIX_JS = 'console.log("tmix-js-ok");\n'

TBAD = f"""<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>TLS Bad Cert Page</title>
</head>
<body>
<h1>One bad image, one good image</h1>
<img src="https://127.0.0.1:{BADPORT}/timg/0.png" alt="badimg">
<img src="https://127.0.0.1:{PORT}/timg/1.png" alt="goodimg">
</body>
</html>
"""

_lock = threading.Lock()


def _log(line):
    with _lock:
        with open(LOGPATH, "a") as fh:
            fh.write("%.3f %s\n" % (time.time(), line))


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"
    # buffered writer: avoids the unbuffered _SocketWriter
    # branch of the stock setup() (see setup below)
    wbufsize = -1

    def setup(self):
        # TLS-S4 fixture fix: wrap the connection HERE, in the
        # handler thread. The first version wrapped the
        # LISTENING socket, so accept() performed each TLS
        # handshake synchronously in the server's main loop:
        # handshakes serialized, and when the accept order
        # differed from the client's sequential handshake
        # order the pair deadlocked (server blocked in wrap
        # for connection B's ClientHello while the client
        # blocked awaiting connection A's ServerHello) until
        # the client's 15 s handshake timeout. Real servers
        # handshake per-connection in worker threads.
        # (BaseHTTPRequestHandler.setup cannot be reused
        # after the wrap: it resets self.connection to the
        # raw request socket, whose fd the SSLSocket has
        # detached. Its body is therefore replicated here
        # on the wrapped socket.)
        self.connection = self.server.tls_ctx.wrap_socket(
            self.request, server_side=True)
        if self.timeout is not None:
            self.connection.settimeout(self.timeout)
        if self.disable_nagle_algorithm:
            self.connection.setsockopt(socket.IPPROTO_TCP,
                                       socket.TCP_NODELAY, True)
        self.rfile = self.connection.makefile('rb',
                                              self.rbufsize)
        self.wfile = self.connection.makefile('wb',
                                              self.wbufsize)

    def log_message(self, fmt, *args):
        pass

    def _send(self, body, ctype):
        if isinstance(body, str):
            body = body.encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _send_ats(self, body, ctype):
        """HTTP-S1 fixture: the ATS response shape that
        exposed the guest's web_split_response defect -
        every header name lowercase, the real content-length
        NOT last, and a trailing
        access-control-expose-headers line whose value
        names "Content-Length" capitalised. The guest's old
        case-sensitive, unanchored scan missed the real
        lowercase line, matched the value's capitalised
        token, found no ':' after it inside the head, and
        clamped the body to 0. Written raw on purpose:
        BaseHTTPRequestHandler would prepend its own
        canonical-case Server/Date lines."""
        if isinstance(body, str):
            body = body.encode("utf-8")
        head = ("HTTP/1.1 200 OK\r\n"
                f"content-type: {ctype}\r\n"
                f"content-length: {len(body)}\r\n"
                "access-control-expose-headers: "
                "Content-Length\r\n"
                "\r\n").encode("ascii")
        self.wfile.write(head + body)
        self.close_connection = True

    def do_GET(self):
        path = self.path.split("?")[0]
        _log(f"GET {path} begin")
        try:
            if path == "/ats.html":
                self._send_ats(ATS, "text/html; charset=utf-8")
            elif path == "/atsimg.html":
                self._send(ATSIMG, "text/html; charset=utf-8")
            elif path == "/atsimg.png":
                self._send_ats(PNGS[1], "image/png")
            elif path == "/tpar.html":
                self._send(TPAR, "text/html; charset=utf-8")
            elif path == "/tmix.html":
                self._send(TMIX, "text/html; charset=utf-8")
            elif path == "/tbad.html":
                self._send(TBAD, "text/html; charset=utf-8")
            elif path == "/tmix.css":
                self._send(TMIX_CSS, "text/css")
            elif path == "/tmix.js":
                self._send(TMIX_JS, "text/javascript")
            elif path.startswith("/timg/") and \
                    path.endswith(".png"):
                idx = int(path[len("/timg/"):-len(".png")])
                time.sleep(DELAY)
                self._send(PNGS[idx], "image/png")
            else:
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.end_headers()
        finally:
            _log(f"GET {path} end")


def main():
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tlsdir = os.path.join(ROOT, "state", "tls-s1")
    ctx.load_cert_chain(os.path.join(tlsdir, CERT + ".crt"),
                        os.path.join(tlsdir, CERT + ".key"))
    if VER == "12":
        ctx.maximum_version = ssl.TLSVersion.TLSv1_2
    elif VER == "13":
        ctx.minimum_version = ssl.TLSVersion.TLSv1_3
    httpd = ThreadingHTTPServer(("127.0.0.1", PORT), Handler)
    httpd.daemon_threads = True
    httpd.tls_ctx = ctx
    _log(f"tls-par-server up port={PORT} cert={CERT} ver={VER}")
    httpd.serve_forever()


if __name__ == "__main__":
    main()
