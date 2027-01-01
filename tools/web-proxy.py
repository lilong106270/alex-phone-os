#!/usr/bin/env python3
"""web-proxy.py - NET-S3 web forwarding proxy.

Runs on the QEMU host (the guest reaches it at 10.0.2.2:8126
through user-net). The guest's minimal browser sends an
absolute-form request for the page it wants:

    GET http://example.com/ HTTP/1.0

and this proxy does the two things the guest cannot do in
this sandbox (the NET-S2 pattern, same as tile-proxy.py):
resolve the host name (the sandbox blocks host UDP, so the
guest's own DNS client is starved here) and fetch the page
over plain http. The response - status line, the headers
the guest cares about (Content-Type, Content-Length,
Location) and the body - is relayed verbatim. Redirects
are NOT followed here: the guest follows up to 5 hops
itself, so its address bar and history see every hop.

Honest scope: response bodies capped at 2 MiB. Every
request is logged (one line: url, status, body bytes) to
the log path given as argv[1] - the host-side evidence for
ui-drive's web mode.

MAP-S4 extension: https:// absolute targets are accepted
too. The guest still speaks plain http to this proxy and
receives the raw upstream bytes - TLS terminates here, on
the same sandbox-egress route every proxy in this project
uses (the guest has no TLS stack; that boundary is
unchanged and stated in CHECKPOINT.md). What changed is
only *what the bytes are for*: the map now fetches raw
tile PNGs (https://tile.openstreetmap.de/<z>/<x>/<y>.png)
through this proxy and decodes them in the guest with its
own PNG decoder, retiring tile-proxy.py's transcode.

TLS-S1 extension: CONNECT tunnels. This is the opposite
split from MAP-S4 and the two must not be conflated: for
the browser's https:// pages the proxy opens a raw TCP
connection to the target and forwards bytes in both
directions without ever seeing plaintext - the guest runs
its own TLS 1.2 stack (arm64-p1/tls.h) end-to-end with the
origin server: handshake, certificate verification and
record encryption all happen inside the guest. The proxy
logs only the CONNECT target and the up/down byte counts.

TLS-S2 extension: CONNECT chaining. Loopback targets
still connect directly (the TLS-S1 test legs), but this
sandbox intercepts raw outbound TCP with a plain HTTP
proxy endpoint, so a public target is reached by chaining
the CONNECT through the egress proxy named in the
environment (https_proxy) - the same route urllib already
takes for plain fetches. Chaining is transport plumbing
only: the egress proxy sees the same ciphertext tunnel,
TLS still terminates in the guest, and the log gains only
a via=egress suffix on the byte-count line.

Usage: web-proxy.py [logpath] [port]
"""
import os
import select
import socket
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
LOGPATH = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    ROOT, "logs", "parallel-web-proxy.log")
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 8126
UA = ("AlexPhoneOS/0.1 web-proxy (text browser fetch for a "
      "self-written phone OS)")
MAX_BODY = 2 * 1024 * 1024
_log_lock = threading.Lock()


def logline(msg):
    line = time.strftime("%Y-%m-%dT%H:%M:%S ") + msg
    with _log_lock:
        with open(LOGPATH, "a") as fh:
            fh.write(line + "\n")


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    """Redirects are returned to the guest, not followed:
    it walks the hops itself (address bar + history)."""

    def redirect_request(self, req, fp, code, msg, headers,
                         newurl):
        return None


_OPENER = urllib.request.build_opener(_NoRedirect)


def fetch(url, cookie=None, data=None, ctype=None,
          method=None, extra=None):
    """(status, headers dict, body bytes) for one http or
    https URL. Redirects are returned, not followed. The
    fetch goes through urllib so it honours the sandbox's
    egress proxy from the environment (direct TCP egress
    from arbitrary processes is denied in this VM; loopback
    stays direct via no_proxy) - the same route
    tile-proxy.py used.

    COOKIE-S1: the guest owns the cookie jar. Its Cookie
    header (when it sent one) is forwarded verbatim, and
    the upstream's Set-Cookie headers are collected into
    hdrs["set-cookie"] as a list, relayed to the guest by
    do_GET. The proxy itself keeps no cookie state (the
    opener is built without a cookie processor on
    purpose).

    FETCH-S1: a script request may carry any method and
    custom headers (the guest's Headers table); method
    and extra headers are forwarded as given (urllib
    would otherwise pin the request to GET/POST and
    drop the headers, and the guest's fetch/XHR legs
    would test nothing)."""
    u = urllib.parse.urlsplit(url)
    if u.scheme not in ("http", "https") or not u.hostname:
        raise ValueError("only http(s):// URLs")
    # PNA-S1 fixture plumbing: the guest classifies
    # address spaces by URL host, so the fixture needs
    # public/private literal-IP origins; on the fixture
    # port only, those alias hosts are served by the
    # local test site (original authority kept as the
    # Host header). Real 80/443 traffic is untouched.
    alias_host = None
    if u.port == 8130 and u.hostname in (
            "93.184.216.34", "192.168.1.50", "10.0.0.5",
            "a.origin.test", "b.origin.test"):
        alias_host = u.netloc
        url = urllib.parse.urlunsplit(
            (u.scheme, "127.0.0.1:8130", u.path,
             u.query, u.fragment))
    hdrs_out = {
        "User-Agent": UA,
        "Accept": "text/html, */*",
        "Connection": "close",
    }
    if cookie:
        hdrs_out["Cookie"] = cookie
    # FORMS-S1: a form POST body rides along byte-for-byte
    # with its Content-Type (urllib switches to POST when
    # data is given)
    if data is not None and ctype:
        hdrs_out["Content-Type"] = ctype
    if extra:
        for k, v in extra.items():
            hdrs_out[k] = v
    if alias_host:
        hdrs_out["Host"] = alias_host
    req = urllib.request.Request(url, data=data,
                                 headers=hdrs_out,
                                 method=method)
    # JPEG-S1-era fix (found by the nettiles regression,
    # not by any guest change): this egress route drops
    # tile fetches two ways - mid-body cuts (a single
    # resp.read(amt) returned 24,276 of 28,397 bytes and
    # the proxy relayed the short body as a verbatim 200;
    # the guest's PNG decoder quite correctly reported
    # TRUNC) and whole-connection drops before any
    # response ("Remote end closed connection"). A
    # forwarding proxy's contract is verbatim bytes, so:
    # read to EOF in chunks, verify Content-Length when
    # the upstream sent one, retry transient failures up
    # to 3 attempts, and let a persistent failure surface
    # as an honest proxy error - never a truncated relay.
    # HTTPError statuses are answers, relayed at once.
    last_exc = None
    for attempt in (1, 2, 3):
        try:
            resp = _OPENER.open(req, timeout=30)
        except urllib.error.HTTPError as exc:
            resp = exc  # 3xx/4xx/5xx are answers too
        except Exception as exc:
            last_exc = exc
            continue
        try:
            parts = []
            got = 0
            while got <= MAX_BODY:
                chunk = resp.read(
                    min(65536, MAX_BODY + 1 - got))
                if not chunk:
                    break
                parts.append(chunk)
                got += len(chunk)
            body = b"".join(parts)
        except Exception as exc:
            last_exc = exc
            continue
        finally:
            resp.close()
        hdrs = {}
        for k, v in resp.headers.items():
            hdrs[k.lower()] = v
        # a response may carry several Set-Cookie headers;
        # the dict above collapses them, so keep the full
        # list on the side for do_GET to relay verbatim
        get_all = getattr(resp.headers, "get_all", None)
        hdrs["set-cookie"] = list(
            get_all("Set-Cookie") or []) if get_all else []
        status = getattr(resp, "status", None) or \
            resp.getcode()
        clen = hdrs.get("content-length")
        # WGATE-S2: a HEAD answer has no body by
        # definition; its Content-Length describes
        # the GET that never happened, so the
        # short-body check must not retry it
        if method != "HEAD" and clen is not None \
                and len(body) < int(clen):
            last_exc = IOError(
                f"short body {len(body)} < "
                f"content-length {clen}")
            continue
        if len(body) > MAX_BODY:
            body = body[:MAX_BODY]
        return status, hdrs, body
    raise last_exc if last_exc is not None else \
        IOError("fetch failed")


def _is_loopback(host):
    return host in ("localhost", "::1") or \
        host.startswith("127.")


def _egress_proxy():
    """The sandbox egress proxy named by the environment
    (https_proxy et al.), or None. This sandbox intercepts
    raw outbound TCP with a plain HTTP proxy endpoint, so a
    direct socket to a public host cannot speak TLS - the
    CONNECT below has to be chained through the egress
    proxy, exactly as urllib already does for the plain
    fetch path. The address and any credential are read
    from the environment at runtime and never logged."""
    import base64
    import urllib.parse
    for var in ("https_proxy", "HTTPS_PROXY",
                "http_proxy", "HTTP_PROXY"):
        val = os.environ.get(var)
        if not val:
            continue
        u = urllib.parse.urlparse(val)
        if not u.hostname:
            continue
        auth = None
        if u.username:
            raw = (urllib.parse.unquote(u.username) + ":" +
                   urllib.parse.unquote(u.password or ""))
            auth = "Basic " + base64.b64encode(
                raw.encode()).decode()
        return {"host": u.hostname,
                "port": u.port or 3128,
                "auth": auth}
    return None


def _open_upstream(host, port):
    """Open the raw tunnel socket for a CONNECT target.
    Returns (socket, leftover, via): leftover is any tunnel
    bytes that arrived with a chained CONNECT response head
    (they belong to the client, in order); via is "direct"
    or "egress". Loopback targets always connect directly
    (the TLS-S1 test legs); other targets chain through the
    egress proxy when the environment names one. Either
    way the socket carries ciphertext only - TLS runs
    end-to-end between the guest and the origin server."""
    px = None if _is_loopback(host) else _egress_proxy()
    if px is None:
        return socket.create_connection((host, port),
                                        timeout=15), b"", \
            "direct"
    raw = socket.create_connection((px["host"], px["port"]),
                                   timeout=15)
    try:
        req = (f"CONNECT {host}:{port} HTTP/1.1\r\n"
               f"Host: {host}:{port}\r\n")
        if px["auth"]:
            req += f"Proxy-Authorization: {px['auth']}\r\n"
        req += "\r\n"
        raw.sendall(req.encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            chunk = raw.recv(4096)
            if not chunk:
                raise ConnectionError("egress proxy closed "
                                      "during CONNECT")
            buf += chunk
            if len(buf) > 65536:
                raise ConnectionError("egress CONNECT head "
                                      "too large")
        head, _, leftover = buf.partition(b"\r\n\r\n")
        status = head.split(b"\r\n", 1)[0]
        if b" 200 " not in status and \
                not status.endswith(b" 200"):
            raise ConnectionError("egress proxy refused "
                                  "CONNECT")
        return raw, leftover, "egress"
    except Exception:
        raw.close()
        raise


class Handler(BaseHTTPRequestHandler):
    # CONN-S1: the handler speaks HTTP/1.1 so a guest
    # connection can carry more than one request - the
    # pre-CONN-S1 guest always sent Connection: close
    # and is unaffected; the pool guest's keep-alive
    # requests now actually reuse the connection, and
    # the CONN accept/close lines below count server-
    # side connections for the drive's evidence.
    protocol_version = "HTTP/1.1"

    _conn_seq = 0
    _conn_lock = threading.Lock()

    def setup(self):
        super().setup()
        with Handler._conn_lock:
            Handler._conn_seq += 1
            self._conn_id = Handler._conn_seq
        logline(f"CONN accept id={self._conn_id} "
                f"from={self.client_address[0]}:"
                f"{self.client_address[1]}")

    def finish(self):
        try:
            super().finish()
        finally:
            logline(f"CONN close id={self._conn_id}")

    def log_message(self, *args):
        pass

    # FETCH-S1: headers the guest set itself (its
    # Headers table) ride upstream; hop-by-hop and
    # proxy-owned headers do not
    _SKIP_FWD = {"host", "connection", "content-length",
                 "cookie", "content-type", "user-agent",
                 "accept", "accept-encoding"}

    def _extra_headers(self):
        out = {}
        for k, v in self.headers.items():
            if k.lower() in self._SKIP_FWD:
                continue
            out[k] = v
        return out

    def _handle(self, method):
        """One guest request of any method: absolute-URL
        form, the body (when a Content-Length came with
        it) forwarded byte-for-byte, the guest's own
        headers forwarded, the response relayed like a
        GET's so the guest's cookie jar and redirect
        walk see every leg whole."""
        url = self.path
        if not (url.startswith("http://") or
                url.startswith("https://")):
            logline(f"WEB {url} REJECT "
                    "not-absolute-http")
            self.send_error(400,
                            "absolute http(s):// URL required")
            return
        if url.startswith("http://stream.test/"):
            # FETCH-S2 fixture: slow streamed bodies
            self._stream_fixture(url)
            return
        if url.startswith("http://chunked.test/"):
            # HTTP11-S1 fixture: the one route where the
            # proxy itself speaks chunked to the guest
            self._chunked_fixture(url)
            return
        n = int(self.headers.get("Content-Length") or 0)
        data = self.rfile.read(n) if n > 0 else None
        try:
            status, hdrs, body = fetch(
                url, cookie=self.headers.get("Cookie"),
                data=data,
                ctype=self.headers.get("Content-Type"),
                method=method,
                extra=self._extra_headers())
        except Exception as exc:
            logline(f"WEB {url} ERROR {exc}")
            self.send_error(502, "upstream fetch failed")
            return
        logline(f"WEB {url} status={status} "
                f"bytes={len(body)}")
        self._relay(status, hdrs, body)

    # HTTP11-S1 fixture: http://chunked.test/* is served
    # by the proxy itself as a raw chunked stream - the
    # only way chunked bytes can reach the guest on the
    # http path, whose upstream fetches the proxy always
    # de-chunks and re-serves with a Content-Length. The
    # response is HTTP/1.1 with Transfer-Encoding:
    # chunked (one chunk carries an extension, trailer
    # lines follow the terminal chunk). HTTP11-S1 held
    # the socket open for 45 s after the body to prove
    # framing-driven completion; CONN-S1 retires the
    # sleep - the handler simply returns and the
    # connection stays open for the next request, so
    # the proof is now twofold: the load finishes while
    # the fixture connection is still open (no CONN
    # close line for it), and a pooled guest may serve
    # its next request on this very connection. The
    # drive reads the same URLs with a framing-aware
    # client to obtain the decoded bodies for its
    # expectations.
    _CHK_DOC = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>Chunked Proxy Page</title>
</head>
<body>
<h1>Chunked through the proxy</h1>
<p>The proxy itself framed this one.</p>
<p>Decoded whole or not at all.</p>
</body>
</html>
"""
    _CHK_IMGPAGE = """<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8">
<title>Chunked Proxy Image Page</title>
</head>
<body>
<h1>One chunked image via the proxy</h1>
<img src="http://chunked.test/img.png" alt="chkimg">
</body>
</html>
"""

    @staticmethod
    def _chk_png():
        import struct
        import zlib

        def chunk(typ, data):
            return (struct.pack(">I", len(data)) + typ +
                    data + struct.pack(
                        ">I", zlib.crc32(typ + data)
                        & 0xFFFFFFFF))

        i = 3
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
        png += chunk(b"IHDR", struct.pack(">IIBBBBB",
                                           120, 80, 8, 2,
                                           0, 0, 0))
        png += chunk(b"IDAT", zlib.compress(bytes(raw)))
        png += chunk(b"IEND", b"")
        return bytes(png)

    def _chunked_fixture(self, url):
        path = url[len("http://chunked.test"):]
        if path == "/page.html":
            body = self._CHK_DOC.encode()
            ctype = "text/html; charset=utf-8"
            pieces = 4
        elif path == "/imgpage.html":
            body = self._CHK_IMGPAGE.encode()
            ctype = "text/html; charset=utf-8"
            pieces = 2
        elif path == "/img.png":
            body = self._chk_png()
            ctype = "image/png"
            pieces = 3
        else:
            self.send_error(404, "no such fixture path")
            return
        n = len(body)
        base = n // pieces
        sizes = [base] * pieces
        sizes[-1] += n - base * pieces
        out = bytearray()
        out += ("HTTP/1.1 200 OK\r\n"
                f"Content-Type: {ctype}\r\n"
                "Transfer-Encoding: chunked\r\n"
                "\r\n").encode()
        off = 0
        for i, sz in enumerate(sizes):
            ext = ";x-proxy=1" if i == 1 else ""
            out += ("%x%s\r\n" % (sz, ext)).encode()
            out += body[off:off + sz]
            out += b"\r\n"
            off += sz
        out += b"0\r\nX-Trailer: proxy-end\r\n\r\n"
        self.connection.sendall(bytes(out))
        logline(f"WEB chunked-fixture {path} "
                f"body={n} stays-open conn="
                f"{self._conn_id}")

    # FETCH-S2 fixture: http://stream.test/* is served
    # by the proxy itself as a SLOW stream - three body
    # pieces 700 ms apart, chunked or Content-Length -
    # so the guest's reader/XHR progress timing proves
    # bytes are delivered as they arrive, not buffered
    # whole and re-sliced. /cancel sends eight pieces
    # for the reader.cancel() leg (the guest closing
    # the connection mid-stream is the evidence).
    # Every send is logged with a timestamp.
    _STREAM_PIECES = [b"STREAM-ONE|", b"STREAM-TWO|",
                      b"STREAM-THREE"]

    def _stream_fixture(self, url):
        import time as _time
        path = url[len("http://stream.test"):]
        if path in ("/chunked", "/cl"):
            pieces = self._STREAM_PIECES
            chunked = path == "/chunked"
        elif path == "/cancel":
            pieces = [("CANCEL-PIECE-%d|" % i).encode()
                      for i in range(8)]
            chunked = True
        else:
            self.send_error(404, "no such fixture path")
            return
        total = sum(len(p) for p in pieces)
        head = ("HTTP/1.1 200 OK\r\n"
                "Content-Type: text/plain\r\n"
                "Access-Control-Allow-Origin: *\r\n"
                "Access-Control-Expose-Headers: "
                "X-Stream\r\n"
                "X-Stream: slow\r\n")
        if chunked:
            head += "Transfer-Encoding: chunked\r\n"
        else:
            head += f"Content-Length: {total}\r\n"
        head += "\r\n"
        try:
            self.connection.sendall(head.encode())
            logline(f"WEB stream-fixture {path} head "
                    f"t={_time.time():.3f}")
            for i, piece in enumerate(pieces):
                if i:
                    _time.sleep(0.7)
                if chunked:
                    frame = (("%x\r\n" % len(piece))
                             .encode() + piece + b"\r\n")
                else:
                    frame = piece
                self.connection.sendall(frame)
                logline(f"WEB stream-fixture {path} "
                        f"piece={i} bytes={len(piece)} "
                        f"t={_time.time():.3f}")
            if chunked:
                self.connection.sendall(b"0\r\n\r\n")
            logline(f"WEB stream-fixture {path} done "
                    f"t={_time.time():.3f}")
        except OSError as exc:
            logline(f"WEB stream-fixture {path} "
                    f"send-failed {exc} "
                    f"t={_time.time():.3f}")
            self.close_connection = True

    def do_GET(self):
        self._handle("GET")

    def _relay(self, status, hdrs, body):
        self.send_response(status)
        self.send_header("Content-Type",
                         hdrs.get("content-type",
                                  "application/octet-stream"))
        if "location" in hdrs:
            self.send_header("Location", hdrs["location"])
        # DL-S1: Content-Disposition rides along - the
        # guest's download trigger reads the attachment
        # flag and filename from it, so dropping it here
        # would silently disarm the feature on the http
        # path (the https path terminates in the guest
        # and always saw the raw header)
        if "content-disposition" in hdrs:
            self.send_header("Content-Disposition",
                             hdrs["content-disposition"])
        # DL-S2: Content-Range rides along - the guest's
        # chunked download validates each 206 against
        # its resume record, so dropping it here would
        # silently disarm resume on the http path (the
        # Range request header already forwards via
        # _extra_headers; https terminates in the guest)
        if "content-range" in hdrs:
            self.send_header("Content-Range",
                             hdrs["content-range"])
        # CSP-S1: policy headers ride along - dropping
        # them here would silently disarm CSP on the
        # http path (https terminates in the guest)
        if "content-security-policy" in hdrs:
            self.send_header(
                "Content-Security-Policy",
                hdrs["content-security-policy"])
        if "content-security-policy-report-only" in hdrs:
            self.send_header(
                "Content-Security-Policy-Report-Only",
                hdrs["content-security-policy-report-only"])
        # COOPCOEP-S1: isolation headers ride along -
        # dropping them here would silently disarm
        # COOP/COEP/CORP on the http path (https
        # terminates in the guest), the CSP-S1 shape
        for k in ("cross-origin-opener-policy",
                  "cross-origin-opener-policy-"
                  "report-only",
                  "cross-origin-embedder-policy",
                  "cross-origin-embedder-policy-"
                  "report-only",
                  "cross-origin-resource-policy",
                  "reporting-endpoints",
                  "report-to"):
            if k in hdrs:
                self.send_header(k, hdrs[k])
        # PERMPOL-S1: Permissions Policy headers ride
        # along - dropping them here would silently
        # disarm the policy on the http path (https
        # terminates in the guest), the CSP-S1 shape
        for k in ("permissions-policy",
                  "permissions-policy-report-only",
                  "feature-policy",
                  # FETCHMETA-S1: Referrer-Policy rides
                  # along (the CSP-S1 shape, sixth time)
                  "referrer-policy",
                  # SRI-S1: Client Hints negotiation
                  # rides along (the same shape)
                  "accept-ch", "critical-ch"):
            if k in hdrs:
                self.send_header(k, hdrs[k])
        # CORS-S1: CORS answer headers ride along -
        # dropping them here would silently disarm CORS
        # on the http path (https terminates in the
        # guest), the CSP-S1定罪 shape exactly
        for k, v in hdrs.items():
            if k.startswith("access-control-"):
                self.send_header(k, v)
        for sc in hdrs.get("set-cookie", []):
            self.send_header("Set-Cookie", sc)
        # FETCH-S1: script-readable response headers
        # reach the guest (Response.headers / XHR
        # getResponseHeader read the block the guest's
        # split hands over): X-* plus a small allowlist
        for k, v in hdrs.items():
            if k.startswith("x-") or k in (
                    "etag", "cache-control", "expires",
                    "last-modified", "www-authenticate"):
                self.send_header(k, v)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        """FORMS-S1: the guest's form submission - same
        absolute-URL form as do_GET, the url-encoded body
        forwarded byte-for-byte; the response (Set-Cookie,
        Location) is relayed exactly like a GET's, so the
        guest's own cookie jar and redirect walk see the
        login leg whole."""
        self._handle("POST")

    # FETCH-S1: the remaining methods a script may use
    def do_PUT(self):
        self._handle("PUT")

    def do_DELETE(self):
        self._handle("DELETE")

    def do_PATCH(self):
        self._handle("PATCH")

    def do_HEAD(self):
        self._handle("HEAD")

    def do_OPTIONS(self):
        self._handle("OPTIONS")

    def do_CONNECT(self):
        """TLS-S1: raw byte tunnel. The proxy connects to
        the target and shuttles bytes both ways; it cannot
        see plaintext (the guest terminates TLS itself).
        Logged: target + up/down byte counts, nothing else.
        """
        target = self.path
        host, sep, port_s = target.rpartition(":")
        if not sep or not host:
            logline(f"CONNECT {target} REJECT bad-target")
            self.send_error(400, "CONNECT host:port required")
            return
        try:
            port = int(port_s)
        except ValueError:
            logline(f"CONNECT {target} REJECT bad-port")
            self.send_error(400, "CONNECT host:port required")
            return
        try:
            upstream, leftover, via = _open_upstream(host,
                                                     port)
        except Exception as exc:
            logline(f"CONNECT {target} ERROR "
                    f"{type(exc).__name__}")
            self.send_error(502, "upstream connect failed")
            return
        self.close_connection = True
        try:
            self.connection.sendall(
                b"HTTP/1.1 200 Connection Established\r\n\r\n")
        except OSError:
            upstream.close()
            return
        up = 0
        down = 0
        client = self.connection
        if leftover:
            # tunnel bytes that arrived with the chained
            # CONNECT head: the client's, ahead of anything
            # the tunnel loop will move
            try:
                client.sendall(leftover)
                down += len(leftover)
            except OSError:
                upstream.close()
                return
        client.setblocking(False)
        upstream.setblocking(False)
        socks = [client, upstream]
        try:
            while True:
                readable, _, _ = select.select(socks, [], [],
                                               60)
                if not readable:
                    break  # idle for 60 s: drop the tunnel
                for src in readable:
                    try:
                        data = src.recv(65536)
                    except OSError:
                        data = b""
                    if not data:
                        raise ConnectionResetError("eof")
                    dst = upstream if src is client else client
                    dst.sendall(data)
                    if src is client:
                        up += len(data)
                    else:
                        down += len(data)
        except (ConnectionResetError, OSError):
            pass
        finally:
            upstream.close()
        suffix = f" via={via}" if via != "direct" else ""
        logline(f"CONNECT {target} up={up} down={down}"
                f"{suffix}")


if __name__ == "__main__":
    os.makedirs(os.path.dirname(LOGPATH), exist_ok=True)
    logline(f"web-proxy up on :{PORT}")
    ThreadingHTTPServer(("0.0.0.0", PORT), Handler).serve_forever()
