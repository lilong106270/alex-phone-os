#!/usr/bin/env python3
"""HTTP11-S1 fixture: a raw-socket HTTPS server for the
HTTP/1.1 + chunked acceptance legs.

Unlike tls-par-server.py (BaseHTTPRequestHandler, which
frames and closes on its own), this server writes raw
response bytes and deliberately IGNORES the guest's
Connection header: after a chunked (or Content-Length)
response it keeps the TLS connection open. A guest that
still completes the load promptly therefore proves its
completion is framing-driven, not close-driven - the
exact behaviour HTTP11-S1 adds. Every request head is
logged verbatim (request line + headers) so the drive
can assert the guest really speaks HTTP/1.1 with a
complete Host header, and the moment the guest closes
an idle connection is logged with its elapsed time.

CONN-S1: serve() is a keep-alive loop now - one TLS
connection serves request after request, each logged
with its connection id (conn=<n>), until the peer
closes or the connection idles for HOLD seconds. The
HOLD <path> peer-closed / released lines keep their
shape (plus the conn id): they are now emitted when
the peer closes an IDLE pooled connection, which is
the same framing evidence one level up - and two REQ
lines sharing a conn id are the server-side proof of
reuse.

Endpoints (all on one TLS port, test PKI srv-rsa):
  /chk.html    chunked document: five chunks, one with a
               chunk extension, trailer lines after the
               terminal chunk; connection held open
  /chkimg.html plain Content-Length page wrapping
               /chkimg.png
  /chkimg.png  the 120x80 four-quadrant PNG (the
               tls-par colour scheme, index 2), chunked
               in three pieces; connection held open
  /chkjs.html  page whose inline script fetches
               /chk.json and logs the parsed body
  /chk.json    chunked JSON {"n":11,"tag":"chk-11"}
  /cl.html     Content-Length document, connection held
               open (framing completion without chunking)

Usage: http11-fixture.py <log> <port>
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
PORT = int(sys.argv[2])
HOLD = 120.0

_lock = threading.Lock()
_conn_seq = 0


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


PNG = _par_png(2)

DOC = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>Chunked Doc Page</title>
</head>
<body>
<h1>Chunked transfer coding</h1>
<p>Five chunks, one extension, two trailers.</p>
<p>The body must arrive whole and decoded.</p>
</body>
</html>
"""

IMG = f"""<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>Chunked Image Page</title>
</head>
<body>
<h1>One chunked image</h1>
<img src="https://127.0.0.1:{PORT}/chkimg.png" alt="chkimg">
</body>
</html>
"""

CLDOC = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>Framed Length Page</title>
</head>
<body>
<h1>Content-Length framing</h1>
<p>No chunking here; the length alone ends the wait.</p>
</body>
</html>
"""

JS = f"""<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>Chunked Fetch Page</title>
</head>
<body>
<h1>Script fetch of a chunked body</h1>
<script>
fetch("https://127.0.0.1:{PORT}/chk.json")
  .then(function (r) {{ return r.json(); }})
  .then(function (j) {{
      console.log("chkjson n=" + j.n + " tag=" + j.tag);
      document.title = "chk done " + j.tag;
  }})
  .catch(function (e) {{ console.log("chkjson err"); }});
</script>
</body>
</html>
"""

JSON = '{"n":11,"tag":"chk-11"}'


def chunk_stream(body, pieces, ext_at=None):
    """Split body into the given piece sizes and frame
    them as a chunked stream; the piece numbered ext_at
    carries a chunk extension; two trailer lines follow
    the terminal chunk."""
    if isinstance(body, str):
        body = body.encode("utf-8")
    out = bytearray()
    off = 0
    for i, n in enumerate(pieces):
        part = body[off:off + n]
        off += n
        ext = ";x-fixture=1" if i == ext_at else ""
        out += ("%x%s\r\n" % (len(part), ext)).encode()
        out += part
        out += b"\r\n"
    assert off == len(body), (off, len(body))
    out += b"0\r\nX-Trailer-One: alpha\r\n" \
           b"X-Trailer-Two: beta\r\n\r\n"
    return bytes(out)


def split_pieces(body, k):
    n = len(body)
    base = n // k
    pieces = [base] * k
    pieces[-1] += n - base * k
    return pieces


def _response(path):
    if path == "/chk.html":
        raw = chunk_stream(DOC, split_pieces(
            DOC.encode(), 5), ext_at=2)
        return ("HTTP/1.1 200 OK\r\n"
                "Content-Type: text/html; charset=utf-8\r\n"
                "Transfer-Encoding: chunked\r\n"
                "\r\n").encode() + raw
    if path == "/chkimg.html":
        b = IMG.encode()
        return ("HTTP/1.1 200 OK\r\n"
                "Content-Type: text/html; charset=utf-8\r\n"
                f"Content-Length: {len(b)}\r\n"
                "\r\n").encode() + b
    if path == "/chkimg.png":
        raw = chunk_stream(PNG, split_pieces(PNG, 3))
        return ("HTTP/1.1 200 OK\r\n"
                "Content-Type: image/png\r\n"
                "Transfer-Encoding: chunked\r\n"
                "\r\n").encode() + raw
    if path == "/chkjs.html":
        b = JS.encode()
        return ("HTTP/1.1 200 OK\r\n"
                "Content-Type: text/html; charset=utf-8\r\n"
                f"Content-Length: {len(b)}\r\n"
                "\r\n").encode() + b
    if path == "/chk.json":
        raw = chunk_stream(JSON, split_pieces(
            JSON.encode(), 2))
        return ("HTTP/1.1 200 OK\r\n"
                "Content-Type: application/json\r\n"
                "Transfer-Encoding: chunked\r\n"
                "\r\n").encode() + raw
    if path == "/cl.html":
        b = CLDOC.encode()
        return ("HTTP/1.1 200 OK\r\n"
                "Content-Type: text/html; charset=utf-8\r\n"
                f"Content-Length: {len(b)}\r\n"
                "\r\n").encode() + b
    return (b"HTTP/1.1 404 Not Found\r\n"
            b"Content-Length: 0\r\n\r\n")


def serve(conn, addr):
    global _conn_seq
    with _lock:
        _conn_seq += 1
        cid = _conn_seq
    try:
        buf = b""
        last = None  # last path served on this connection
        t_last = time.time()
        conn.settimeout(30)
        while True:
            try:
                while b"\r\n\r\n" not in buf:
                    data = conn.recv(4096)
                    if not data:
                        if last:
                            _log(f"HOLD {last} peer-closed "
                                 f"after "
                                 f"{time.time() - t_last:.2f}s"
                                 f" conn={cid}")
                        else:
                            _log(f"CONN {cid} closed-empty")
                        return
                    buf += data
            except (socket.timeout, ssl.SSLError):
                if last:
                    _log(f"HOLD {last} released after "
                         f"{time.time() - t_last:.2f}s "
                         f"conn={cid}")
                else:
                    _log(f"CONN {cid} idle-timeout")
                return
            idx = buf.index(b"\r\n\r\n") + 4
            reqhead, buf = buf[:idx], buf[idx:]
            text = reqhead.decode("utf-8", "replace")
            lines = text.split("\r\n")
            _log(f"REQ conn={cid} " +
                 " | ".join(lines[:-2]))
            path = lines[0].split(" ")[1]
            resp = _response(path)
            conn.sendall(resp)
            _log(f"RESP conn={cid} {path} "
                 f"bytes={len(resp)} stays-open")
            last = path
            t_last = time.time()
            conn.settimeout(HOLD)
    except (ssl.SSLError, ConnectionResetError, OSError) \
            as exc:
        _log(f"conn error {type(exc).__name__} conn={cid}")
    finally:
        try:
            conn.close()
        except OSError:
            pass


def main():
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tlsdir = os.path.join(ROOT, "state", "tls-s1")
    ctx.load_cert_chain(os.path.join(tlsdir, "srv-rsa.crt"),
                        os.path.join(tlsdir, "srv-rsa.key"))
    lsock = socket.socket(socket.AF_INET,
                          socket.SOCK_STREAM)
    lsock.setsockopt(socket.SOL_SOCKET,
                     socket.SO_REUSEADDR, 1)
    lsock.bind(("127.0.0.1", PORT))
    lsock.listen(16)
    _log(f"http11-fixture up port={PORT}")
    while True:
        raw, addr = lsock.accept()
        try:
            conn = ctx.wrap_socket(raw, server_side=True)
        except (ssl.SSLError, ConnectionResetError,
                OSError) as exc:
            _log(f"wrap error {type(exc).__name__}")
            raw.close()
            continue
        _log("TLS negotiated %s %s" % (
            conn.cipher()[0], conn.version()))
        threading.Thread(target=serve, args=(conn, addr),
                         daemon=True).start()


if __name__ == "__main__":
    main()
