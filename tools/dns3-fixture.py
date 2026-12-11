#!/usr/bin/env python3
"""DNS-S3 engine-leg fixture: multi-image / script pages
behind the NAMED host 'localhost' (resolved by the
DNS-S2 fixture to 10.0.2.2 on the spare host, and by the
sandbox host resolver through the proxy locally).

  :8131 http   /multi.html  - four <img> at
               http://localhost:8131/i/N.png plus a
               script fetch() to /japi/1.json
               (the plain image engine + JSF http legs)
  :8453 https  /tmulti.html - four <img> at
               https://localhost:8453/i/N.png
               (the TLS image engine legs; certificate
               is the TLS-S1 srv-rsa one, SAN includes
               DNS:localhost)
               /tjs.html    - script fetch() x2 to
               /japi/N.json (the JSF https legs)
               /tbad3.html  - one <img> at
               https://bad.dns3.test:8454/i/0.png
               (resolves fine, certificate is for
               other.dns3.test - must be rejected) and
               one good <img> at :8453
  :8454 https  the wrong-name server (certificate SAN
               DNS:other.dns3.test only)

Every request is logged as one line:
  REQ <port> <path> host=<Host header>
so a drive can prove which server leg a fetch took and
in which request form it arrived (absolute vs origin).

Usage: dns3-fixture.py <logfile> <good.crt> <good.key>
       <bad.crt> <bad.key>
"""
import json
import socket
import ssl
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LOG = sys.argv[1]
GOOD_CRT, GOOD_KEY = sys.argv[2], sys.argv[3]
BAD_CRT, BAD_KEY = sys.argv[4], sys.argv[5]
_lock = threading.Lock()


def log(line):
    with _lock:
        with open(LOG, "a") as f:
            f.write(line + "\n")


def par_png(idx):
    """TLS-S1's four-quadrant test PNG (same generator
    as tools/tls-par-server.py, self-contained)."""
    import struct
    import zlib

    def chunk(typ, data):
        c = struct.pack(">I", len(data)) + typ + data
        c += struct.pack(">I", zlib.crc32(typ + data)
                         & 0xFFFFFFFF)
        return c

    w = h = 64
    raw = b""
    for y in range(h):
        raw += b"\x00"
        for x in range(w):
            quad = (1 if x >= 32 else 0) + \
                   (2 if y >= 32 else 0)
            pal = [(200, 40, 40), (40, 200, 40),
                   (40, 40, 200), (220, 200, 40)]
            raw += bytes(pal[(quad + idx) % 4])
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr)
            + chunk(b"IDAT", zlib.compress(raw))
            + chunk(b"IEND", b""))


def page(title, body):
    return ("<!DOCTYPE html><html><head><title>" + title
            + "</title></head><body>" + body
            + "</body></html>").encode()


def imgs(scheme, port, count):
    out = ""
    for n in range(count):
        out += ('<img src="%s://localhost:%d/i/%d.png">'
                % (scheme, port, n))
    return out


MULTI = page("DNS3 Multi Page",
             imgs("http", 8131, 4)
             + "<script>"
               "fetch('/japi/1.json')"
               ".then(function(r){return r.text();})"
               ".then(function(t){"
               "console.log('dns3 http fetch '+t);});"
               "</script>")

TMULTI = page("DNS3 TLS Multi Page",
              imgs("https", 8453, 4))

TJS = page("DNS3 JS Page",
           "<script>"
           "var got=0;"
           "function one(n){"
           "fetch('/japi/'+n+'.json')"
           ".then(function(r){return r.text();})"
           ".then(function(t){got++;"
           "console.log('dns3 tls fetch '+t);"
           "if(got==2)"
           "console.log('dns3 tls batch done');});}"
           "one(1);one(2);"
           "</script>")

TBAD3 = page("DNS3 Bad Page",
             '<img src="https://bad.dns3.test:8454'
             '/i/0.png">'
             '<img src="https://localhost:8453'
             '/i/1.png">')


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    # buffered writer, as in tls-par-server.py
    wbufsize = -1

    def setup(self):
        # Wrap the connection HERE, in the handler
        # thread - the TLS-S4 fixture lesson: wrapping
        # the LISTENING socket makes accept() perform
        # each handshake synchronously in the server's
        # main loop, which serializes handshakes and
        # deadlocks against a client whose handshake
        # order differs from the accept order.
        if self.server.tls_ctx is not None:
            self.connection = \
                self.server.tls_ctx.wrap_socket(
                    self.request, server_side=True)
            if self.timeout is not None:
                self.connection.settimeout(self.timeout)
            if self.disable_nagle_algorithm:
                self.connection.setsockopt(
                    socket.IPPROTO_TCP,
                    socket.TCP_NODELAY, True)
            self.rfile = self.connection.makefile(
                'rb', self.rbufsize)
            self.wfile = self.connection.makefile(
                'wb', self.wbufsize)
        else:
            super().setup()

    def log_message(self, *a):
        pass

    def _send(self, code, ctype, body):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        port = self.server.server_address[1]
        log("REQ %d %s host=%s"
            % (port, self.path,
               self.headers.get("Host", "")))
        p = self.path
        if p.startswith("/i/") and p.endswith(".png"):
            n = int(p[3:-4])
            self._send(200, "image/png", par_png(n))
        elif p.startswith("/japi/") \
                and p.endswith(".json"):
            n = int(p[6:-5])
            body = json.dumps(
                {"n": n, "tag": "dns3-%d" % n}).encode()
            self._send(200, "application/json", body)
        elif p == "/multi.html":
            self._send(200, "text/html", MULTI)
        elif p == "/tmulti.html":
            self._send(200, "text/html", TMULTI)
        elif p == "/tjs.html":
            self._send(200, "text/html", TJS)
        elif p == "/tbad3.html":
            self._send(200, "text/html", TBAD3)
        else:
            self._send(404, "text/plain", b"nope")


def serve(port, crt=None, key=None):
    srv = ThreadingHTTPServer(("0.0.0.0", port), H)
    srv.daemon_threads = True
    srv.tls_ctx = None
    if crt:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(crt, key)
        srv.tls_ctx = ctx
    t = threading.Thread(target=srv.serve_forever,
                         daemon=True)
    t.start()
    return srv


def main():
    serve(8131)
    serve(8453, GOOD_CRT, GOOD_KEY)
    serve(8454, BAD_CRT, BAD_KEY)
    log("READY")
    threading.Event().wait()


if __name__ == "__main__":
    main()
