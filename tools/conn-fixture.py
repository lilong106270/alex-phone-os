#!/usr/bin/env python3
"""CONN-S1 fixture: a raw-socket TLS server whose whole
job is counting connections.

Two listeners share one certificate (the TLS-S1 test
PKI's srv-rsa: SAN IP 127.0.0.1 + DNS localhost, so the
guest verifies 127.0.0.1 and localhost against the same
cert):

  port A (8470): keep-alive connections, but a
    connection that idles more than IDLE_CLOSE seconds
    after its last response is closed by the server -
    the stale-park heal leg's trigger.
  port B (8471): keep-alive, no idle close - the
    cross-port leg's second origin.

Every connection gets an id; every request and response
is logged with it (CREQ / CRESP conn=<n> ...), plus a
CCLOSE line when a connection ends. The drive counts
distinct conn ids per page load: pooled guest = far
fewer connections than requests, baseline guest = one
connection per request.

Endpoints (paths identical on both ports):
  /cp.html     page with six images /ci/0..5.png on
               port A - the connection-count leg
  /ci/N.png    four-quadrant PNG, colour index N
  /ct.html     page with six images /cd/0..5.png
  /cd/N.png    PNG index N, response delayed 250 ms -
               the latency leg (a pooled page skips six
               handshakes against a slow server)
  /cslow.html  script: fetch /cdata.json, wait 1.5 s
               (the port-A connection idles past its
               0.7 s server close meanwhile), fetch
               /cdata2.json - the heal leg: the second
               fetch must arrive on a NEW connection and
               still succeed
  /cdata.json  {"n":1}   /cdata2.json {"n":2}
  /cpost.html  script: fetch /cdata.json, wait 1.5 s,
               POST /cecho (must FAIL - the pooled
               connection is dead and a POST is never
               resent), then a control POST /cecho
               (must succeed on a fresh connection);
               the title reports both outcomes and the
               fixture counts the POSTs it received:
               exactly one
  /cecho       POST sink (200, body "ok")
  /cx.html     page with three images: one on
               127.0.0.1:8470, one on localhost:8470,
               one on 127.0.0.1:8471 - the cross-origin
               no-mixing leg (three origins, three
               connections, each request on its own
               origin's connection)

Usage: conn-fixture.py <log> [portA] [portB]
"""
import os
import socket
import ssl
import struct
import sys
import threading
import time
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOGPATH = sys.argv[1]
PORTA = int(sys.argv[2]) if len(sys.argv) > 2 else 8470
PORTB = int(sys.argv[3]) if len(sys.argv) > 3 else 8471
IDLE_CLOSE = 0.7   # port A: server closes an idle pooled
                   # connection this long after a response
IMG_DELAY = 0.25   # /cd/N.png per-response delay

_lock = threading.Lock()
_conn_seq = 0
_post_count = 0


def _log(line):
    with _lock:
        with open(LOGPATH, "a") as fh:
            fh.write("%.3f %s\n" % (time.time(), line))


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


def _page(title, body_html):
    return ("<!DOCTYPE html>\n<html>\n<head>\n"
            "<meta charset=\"utf-8\">\n"
            f"<title>{title}</title>\n</head>\n<body>\n"
            f"{body_html}\n</body>\n</html>\n").encode()


def _imgs(paths):
    return "\n".join(
        f'<img src="{p}" alt="ci">' for p in paths)


CP = _page("Conn Pool Page", "<h1>Six images, one origin</h1>\n" +
           _imgs([f"https://127.0.0.1:{PORTA}/ci/{i}.png"
                  for i in range(6)]))
CT = _page("Conn Timing Page", "<h1>Six slow images</h1>\n" +
           _imgs([f"https://127.0.0.1:{PORTA}/cd/{i}.png"
                  for i in range(6)]))
CX = _page("Conn Cross Page", "<h1>Three origins</h1>\n" +
           _imgs([f"https://127.0.0.1:{PORTA}/ci/0.png",
                  f"https://localhost:{PORTA}/ci/1.png",
                  f"https://127.0.0.1:{PORTB}/ci/2.png"]))

CSLOW = f"""<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>Conn Slow Page</title>
</head>
<body>
<h1>Idle-close heal</h1>
<script>
fetch("https://127.0.0.1:{PORTA}/cdata.json")
  .then(function (r) {{ return r.json(); }})
  .then(function (j) {{
      console.log("cslow first n=" + j.n);
      setTimeout(function () {{
          fetch("https://127.0.0.1:{PORTA}/cdata2.json")
            .then(function (r) {{ return r.json(); }})
            .then(function (j2) {{
                console.log("cslow second n=" + j2.n);
                document.title = "cslow done " + j2.n;
            }})
            .catch(function (e) {{
                console.log("cslow second err");
            }});
      }}, 1500);
  }})
  .catch(function (e) {{ console.log("cslow first err"); }});
</script>
</body>
</html>
""".encode()

CPOST = f"""<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>Conn Post Page</title>
</head>
<body>
<h1>POST never resends</h1>
<script>
var outcome = "none";
fetch("https://127.0.0.1:{PORTA}/cdata.json")
  .then(function (r) {{ return r.json(); }})
  .then(function (j) {{
      console.log("cpost first n=" + j.n);
      setTimeout(function () {{
          fetch("https://127.0.0.1:{PORTA}/cecho", {{
              method: "POST",
              headers: {{"Content-Type":
                        "application/x-www-form-urlencoded"}},
              body: "a=1"
          }})
            .then(function (r) {{
                outcome = "unexpected-ok";
                console.log("cpost stale-post ok");
                control();
            }})
            .catch(function (e) {{
                outcome = "failed";
                console.log("cpost stale-post failed");
                control();
            }});
      }}, 1500);
  }})
  .catch(function (e) {{ console.log("cpost first err"); }});
function control() {{
    fetch("https://127.0.0.1:{PORTA}/cecho", {{
        method: "POST",
        headers: {{"Content-Type":
                  "application/x-www-form-urlencoded"}},
        body: "b=2"
    }})
      .then(function (r) {{ return r.text(); }})
      .then(function (t) {{
          console.log("cpost control ok " + t);
          document.title = "cpost " + outcome + " control-ok";
      }})
      .catch(function (e) {{
          console.log("cpost control err");
          document.title = "cpost " + outcome + " control-err";
      }});
}}
</script>
</body>
</html>
""".encode()

DATA1 = b'{"n":1}'
DATA2 = b'{"n":2}'


def _response(path):
    """(body, content-type, delay) for one request path."""
    if path == "/cp.html":
        return CP, "text/html; charset=utf-8", 0
    if path == "/ct.html":
        return CT, "text/html; charset=utf-8", 0
    if path == "/cx.html":
        return CX, "text/html; charset=utf-8", 0
    if path == "/cslow.html":
        return CSLOW, "text/html; charset=utf-8", 0
    if path == "/cpost.html":
        return CPOST, "text/html; charset=utf-8", 0
    if path == "/cdata.json":
        return DATA1, "application/json", 0
    if path == "/cdata2.json":
        return DATA2, "application/json", 0
    if path == "/cecho":
        return b"ok", "text/plain", 0
    if path.startswith("/ci/") and path.endswith(".png"):
        try:
            n = int(path[4:-4])
        except ValueError:
            n = 0
        return _par_png(n % 8), "image/png", 0
    if path.startswith("/cd/") and path.endswith(".png"):
        try:
            n = int(path[4:-4])
        except ValueError:
            n = 0
        return _par_png(n % 8), "image/png", IMG_DELAY
    return b"nope", "text/plain", 0


def serve(conn, cid, idle_close):
    global _post_count
    reqs = 0
    t0 = time.time()
    try:
        buf = b""
        conn.settimeout(30)
        while True:
            try:
                while b"\r\n\r\n" not in buf:
                    data = conn.recv(4096)
                    if not data:
                        _log(f"CCLOSE conn={cid} reqs={reqs} "
                             f"after={time.time() - t0:.2f}s "
                             f"by=peer")
                        return
                    buf += data
            except (socket.timeout, ssl.SSLError):
                _log(f"CCLOSE conn={cid} reqs={reqs} "
                     f"after={time.time() - t0:.2f}s "
                     f"by=idle-timeout")
                return
            idx = buf.index(b"\r\n\r\n") + 4
            head, buf = buf[:idx], buf[idx:]
            text = head.decode("utf-8", "replace")
            lines = text.split("\r\n")
            first = lines[0].split(" ")
            method = first[0]
            path = first[1] if len(first) > 1 else "?"
            clen = 0
            for ln in lines[1:]:
                if ln.lower().startswith("content-length:"):
                    try:
                        clen = int(ln.split(":", 1)[1])
                    except ValueError:
                        clen = 0
            # read the request body (POST legs) so the
            # keep-alive loop stays in sync
            while len(buf) < clen:
                data = conn.recv(4096)
                if not data:
                    _log(f"CCLOSE conn={cid} reqs={reqs} "
                         f"after={time.time() - t0:.2f}s "
                         f"by=peer-midbody")
                    return
                buf += data
            body_in, buf = buf[:clen], buf[clen:]
            reqs += 1
            _log(f"CREQ conn={cid} {method} {path} "
                 f"body={len(body_in)}")
            if method == "POST":
                with _lock:
                    _post_count += 1
                    pc = _post_count
                _log(f"CPOST count={pc} path={path} "
                     f"body={body_in.decode('utf-8', 'replace')}")
            payload, ctype, delay = _response(path)
            status = "200 OK" if payload != b"nope" \
                else "404 Not Found"
            resp = (f"HTTP/1.1 {status}\r\n"
                    f"Content-Type: {ctype}\r\n"
                    f"Content-Length: {len(payload)}\r\n"
                    f"\r\n").encode() + payload
            if delay:
                time.sleep(delay)
            conn.sendall(resp)
            _log(f"CRESP conn={cid} {path} "
                 f"bytes={len(resp)}")
            if idle_close:
                # the server closes an idle connection
                # IDLE_CLOSE after its last response; the
                # read above races that clock on purpose -
                # a pooled peer must heal, not hang
                conn.settimeout(IDLE_CLOSE)
            else:
                conn.settimeout(120)
    except (ssl.SSLError, ConnectionResetError, OSError) \
            as exc:
        _log(f"CCLOSE conn={cid} reqs={reqs} "
             f"after={time.time() - t0:.2f}s "
             f"by=error:{type(exc).__name__}")
    finally:
        try:
            conn.close()
        except OSError:
            pass


def _wrap_and_serve(raw, port, idle_close, ctx):
    """Wrap one accepted socket and serve it. Runs in
    its own thread: the guest opens several connections
    at once and expects the handshakes to proceed in
    parallel (tls-par-server.py, the TLS-S4 fixture,
    wraps per handler thread the same way) - wrapping
    in the accept loop serializes them and stalls the
    queue behind the first handshake."""
    global _conn_seq
    try:
        conn = ctx.wrap_socket(raw, server_side=True)
    except (ssl.SSLError, ConnectionResetError,
            OSError) as exc:
        _log(f"wrap error {type(exc).__name__}")
        raw.close()
        return
    with _lock:
        _conn_seq += 1
        cid = _conn_seq
    _log(f"COPEN conn={cid} port={port} "
         f"cipher={conn.cipher()[0]} "
         f"ver={conn.version()}")
    serve(conn, cid, idle_close)


def listener(port, idle_close, ctx):
    lsock = socket.socket(socket.AF_INET,
                          socket.SOCK_STREAM)
    lsock.setsockopt(socket.SOL_SOCKET,
                     socket.SO_REUSEADDR, 1)
    lsock.bind(("127.0.0.1", port))
    lsock.listen(16)
    _log(f"conn-fixture up port={port} "
         f"idle_close={idle_close}")
    while True:
        raw, addr = lsock.accept()
        threading.Thread(target=_wrap_and_serve,
                         args=(raw, port, idle_close, ctx),
                         daemon=True).start()


def main():
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tlsdir = os.path.join(ROOT, "state", "tls-s1")
    ctx.load_cert_chain(os.path.join(tlsdir, "srv-rsa.crt"),
                        os.path.join(tlsdir, "srv-rsa.key"))
    threading.Thread(target=listener,
                     args=(PORTB, False, ctx),
                     daemon=True).start()
    listener(PORTA, True, ctx)


if __name__ == "__main__":
    main()
