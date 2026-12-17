#!/usr/bin/env python3
"""HTTP2-S1 raw fixture: a hand-rolled HTTP/2 server
over the TLS-S1 test PKI, for the protocol legs a
real stack (Node/nghttp2, tools/http2-fixture.js)
will not produce on demand:

  /raw.html      plain 200, HPACK fields logged
  /ping.html     server PING before the response;
                 the guest's PING ACK is logged
  /push.html     PUSH_PROMISE despite ENABLE_PUSH=0:
                 the guest must GOAWAY PROTOCOL_ERROR,
                 then its safety valve retries without
                 ALPN and this fixture serves the page
                 over HTTP/1.1 on the new connection
  /goaway.html   GOAWAY(last=0) + close: the stream
                 was never processed; the retry loads
                 the page (HTTP/1.1 safety valve)
  /flow-echo     POST echo; server SETTINGS caps
                 INITIAL_WINDOW_SIZE at 1000, so a
                 larger body only completes after the
                 fixture's delayed WINDOW_UPDATEs
  /settings.html first response preceded by SETTINGS
                 HEADER_TABLE_SIZE=0; a second request
                 on the same connection proves the
                 guest encoder emitted the dynamic
                 table size update and stayed in sync
                 (this fixture's HPACK decoder is the
                 mirror: desync shows as garbage
                 fields in the log)

HPACK here is an independent implementation; the
Huffman constants are parsed out of arm64-p1/http2.h
so guest, host test and fixture share one source of
normative constants and cannot silently disagree.

Usage: http2-raw-fixture.py <log> <port>
"""
import os
import re
import socket
import ssl
import sys
import threading
import time

ROOT = os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))
LOGPATH = sys.argv[1]
PORT = int(sys.argv[2])

_lock = threading.Lock()
_conn_seq = 0


def log(line):
    with _lock:
        with open(LOGPATH, "a") as fh:
            fh.write("%.3f %s\n" % (time.time(), line))


# ---------- HPACK (independent implementation) ------
def _huff_tables():
    src = open(os.path.join(ROOT, "arm64-p1",
                            "http2.h")).read()

    def vals(name):
        m = re.search(name + r"\[\d+\] = \{(.*?)\};",
                      src, re.S)
        return [v.strip() for v in
                m.group(1).replace("\n", " ").split(",")
                if v.strip()]

    codes = [int(v, 16) for v in vals("H2_HUFF_CODE")]
    lens = [int(v) for v in vals("H2_HUFF_LEN")]
    assert len(codes) == 257 and len(lens) == 257
    return codes, lens


HUFF_CODE, HUFF_LEN = _huff_tables()
HUFF_DECODE = {(HUFF_CODE[i], HUFF_LEN[i]): i
               for i in range(257)}

STATIC = [
    (":authority", ""), (":method", "GET"),
    (":method", "POST"), (":path", "/"),
    (":path", "/index.html"), (":scheme", "http"),
    (":scheme", "https"), (":status", "200"),
    (":status", "204"), (":status", "206"),
    (":status", "304"), (":status", "400"),
    (":status", "404"), (":status", "500"),
    ("accept-charset", ""),
    ("accept-encoding", "gzip, deflate"),
    ("accept-language", ""), ("accept-ranges", ""),
    ("accept", ""), ("access-control-allow-origin", ""),
    ("age", ""), ("allow", ""), ("authorization", ""),
    ("cache-control", ""), ("content-disposition", ""),
    ("content-encoding", ""), ("content-language", ""),
    ("content-length", ""), ("content-location", ""),
    ("content-range", ""), ("content-type", ""),
    ("cookie", ""), ("date", ""), ("etag", ""),
    ("expect", ""), ("expires", ""), ("from", ""),
    ("host", ""), ("if-match", ""),
    ("if-modified-since", ""), ("if-none-match", ""),
    ("if-range", ""), ("if-unmodified-since", ""),
    ("last-modified", ""), ("link", ""),
    ("location", ""), ("max-forwards", ""),
    ("proxy-authenticate", ""),
    ("proxy-authorization", ""), ("range", ""),
    ("referer", ""), ("refresh", ""),
    ("retry-after", ""), ("server", ""),
    ("set-cookie", ""), ("strict-transport-security", ""),
    ("transfer-encoding", ""), ("user-agent", ""),
    ("vary", ""), ("via", ""), ("www-authenticate", ""),
]


def huff_decode(data):
    out = bytearray()
    acc = 0
    nbits = 0
    for byte in data:
        for b in range(7, -1, -1):
            acc = (acc << 1) | ((byte >> b) & 1)
            nbits += 1
            sym = HUFF_DECODE.get((acc, nbits))
            if sym is not None:
                if sym == 256:
                    raise ValueError("EOS in string")
                out.append(sym)
                acc = 0
                nbits = 0
    if nbits >= 8 or (nbits and acc != (1 << nbits) - 1):
        raise ValueError("bad huffman padding")
    return bytes(out)


def huff_encode(data):
    acc = 0
    nbits = 0
    out = bytearray()
    for byte in data:
        acc = (acc << HUFF_LEN[byte]) | HUFF_CODE[byte]
        nbits += HUFF_LEN[byte]
        while nbits >= 8:
            nbits -= 8
            out.append((acc >> nbits) & 0xff)
        acc &= (1 << nbits) - 1 if nbits else 0
    if nbits:
        pad = 8 - nbits
        out.append(((acc << pad) | ((1 << pad) - 1)) & 0xff)
    return bytes(out)


class Hpack:
    """One direction's dynamic table + codec."""

    def __init__(self):
        self.dyn = []  # newest first
        self.cap = 4096
        self.size = 0

    def _insert(self, name, value):
        esize = len(name) + len(value) + 32
        if esize > self.cap:
            self.dyn = []
            self.size = 0
            return
        while self.size + esize > self.cap and self.dyn:
            n, v = self.dyn.pop()
            self.size -= len(n) + len(v) + 32
        self.dyn.insert(0, (name, value))
        self.size += esize

    def set_cap(self, cap):
        self.cap = cap
        while self.size > self.cap and self.dyn:
            n, v = self.dyn.pop()
            self.size -= len(n) + len(v) + 32

    def lookup(self, idx):
        if 1 <= idx <= 61:
            return STATIC[idx - 1]
        return self.dyn[idx - 62]

    @staticmethod
    def _int(buf, at, prefix):
        mask = (1 << prefix) - 1
        v = buf[at] & mask
        at += 1
        if v < mask:
            return v, at
        shift = 0
        while True:
            b = buf[at]
            at += 1
            v += (b & 0x7f) << shift
            shift += 7
            if not b & 0x80:
                return v, at

    def _str(self, buf, at):
        huff = buf[at] & 0x80
        slen, at = self._int(buf, at, 7)
        raw = buf[at:at + slen]
        at += slen
        return (huff_decode(raw) if huff else raw), at

    def decode(self, block):
        fields = []
        at = 0
        while at < len(block):
            b = block[at]
            if b & 0x80:
                idx, at = self._int(block, at, 7)
                fields.append(self.lookup(idx))
            elif b & 0xe0 == 0x20:
                newcap, at = self._int(block, at, 5)
                log("HPACK size-update cap=%d" % newcap)
                self.set_cap(newcap)
            else:
                incremental = b & 0xc0 == 0x40
                idx, at = self._int(block, at,
                                    6 if incremental else 4)
                if idx == 0:
                    name, at = self._str(block, at)
                    name = name.decode("latin1")
                else:
                    name = self.lookup(idx)[0]
                value, at = self._str(block, at)
                value = value.decode("latin1")
                fields.append((name, value))
                if incremental:
                    self._insert(name, value)
        return fields

    @staticmethod
    def _put_int(prefix, flags, v):
        mask = (1 << prefix) - 1
        if v < mask:
            return bytes([flags | v])
        out = bytearray([flags | mask])
        v -= mask
        while v >= 128:
            out.append((v & 0x7f) | 0x80)
            v >>= 7
        out.append(v)
        return bytes(out)

    def _put_str(self, s):
        raw = s.encode("latin1")
        enc = huff_encode(raw)
        if len(enc) < len(raw):
            return self._put_int(7, 0x80, len(enc)) + enc
        return self._put_int(7, 0, len(raw)) + raw

    def encode(self, fields):
        """Literal-with-incremental-indexing encoder
        (name index when static matches), enough to
        exercise the guest decoder's dynamic table
        and Huffman path."""
        out = bytearray()
        for name, value in fields:
            name_idx = 0
            for i, (sn, sv) in enumerate(STATIC):
                if sn == name and sv == value:
                    name_idx = -(i + 1)  # exact
                    break
                if sn == name and not name_idx:
                    name_idx = i + 1
            if name_idx < 0:
                out += self._put_int(7, 0x80, -name_idx)
                continue
            out += self._put_int(6, 0x40, name_idx)
            if not name_idx:
                out += self._put_str(name)
            out += self._put_str(value)
            self._insert(name, value)
        return bytes(out)


# ---------- frame layer -----------------------------
FT = {0: "DATA", 1: "HEADERS", 2: "PRIORITY",
      3: "RST", 4: "SETTINGS", 5: "PUSH", 6: "PING",
      7: "GOAWAY", 8: "WNDUPD", 9: "CONT"}


def send_frame(conn, ftype, flags, stream, payload=b""):
    hdr = (len(payload).to_bytes(3, "big") +
           bytes([ftype, flags]) +
           (stream & 0x7fffffff).to_bytes(4, "big"))
    conn.sendall(hdr + payload)


def recv_exact(conn, n):
    buf = b""
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            return None
        buf += chunk
    return buf


def page(title, body):
    return ("<!doctype html><html><head><title>%s"
            "</title></head><body>%s</body></html>"
            % (title, body)).encode()


def serve_h1(conn, cid, first):
    """HTTP/1.1 fallback leg: read the request head,
    serve the page the h2 leg refused."""
    data = first
    while b"\r\n\r\n" not in data:
        chunk = conn.recv(4096)
        if not chunk:
            return
        data += chunk
    line = data.split(b"\r\n")[0].decode("latin1")
    log("H1 conn=%d %s" % (cid, line))
    path = line.split(" ")[1] if " " in line else "/"
    body = page("Raw Fallback",
                "<p>raw-fallback %s</p>" % path)
    conn.sendall(b"HTTP/1.1 200 OK\r\n"
                 b"Content-Type: text/html\r\n"
                 b"Content-Length: " +
                 str(len(body)).encode() +
                 b"\r\nConnection: close\r\n\r\n" + body)
    log("H1-RESP conn=%d %s status=200" % (cid, path))


def serve_h2(conn, cid):
    preface = recv_exact(conn, 24)
    if preface != b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n":
        log("BAD-PREFACE conn=%d %r" % (cid, preface))
        return
    log("PREFACE conn=%d ok" % cid)
    dec = Hpack()   # guest -> us
    enc = Hpack()   # us -> guest
    streams = {}    # id -> {fields, body}
    # server SETTINGS must be the first frame we send
    # (RFC 9113 3.4): INITIAL_WINDOW_SIZE=1000 caps
    # the guest's send window for the flow leg
    send_frame(conn, 4, 0, 0,
               (4).to_bytes(2, "big") +
               (1000).to_bytes(4, "big"))
    log("SETTINGS-OUT conn=%d initwin=1000" % cid)
    while True:
        hdr = recv_exact(conn, 9)
        if hdr is None:
            log("EOF conn=%d" % cid)
            return
        plen = int.from_bytes(hdr[0:3], "big")
        ftype, flags = hdr[3], hdr[4]
        stream = int.from_bytes(hdr[5:9], "big") & 0x7fffffff
        payload = recv_exact(conn, plen) if plen else b""
        if payload is None:
            log("EOF-MIDFRAME conn=%d" % cid)
            return
        log("FRAME conn=%d %s flags=%d stream=%d len=%d"
            % (cid, FT.get(ftype, str(ftype)), flags,
               stream, plen))
        if ftype == 4:  # SETTINGS
            if flags & 1:
                log("SETTINGS-ACK conn=%d" % cid)
                continue
            for i in range(0, plen, 6):
                sid = int.from_bytes(payload[i:i + 2],
                                     "big")
                val = int.from_bytes(payload[i + 2:i + 6],
                                     "big")
                log("SETTING conn=%d id=%d val=%d"
                    % (cid, sid, val))
            send_frame(conn, 4, 1, 0)  # ACK
            continue
        if ftype == 6:  # PING
            if flags & 1:
                log("PING-ACK conn=%d payload=%r"
                    % (cid, payload))
            else:
                send_frame(conn, 6, 1, 0, payload)
            continue
        if ftype == 7:  # GOAWAY
            last = int.from_bytes(payload[0:4],
                                  "big") & 0x7fffffff
            code = int.from_bytes(payload[4:8], "big")
            log("GOAWAY-IN conn=%d last=%d code=%d"
                % (cid, last, code))
            continue
        if ftype == 8:  # WINDOW_UPDATE
            inc = int.from_bytes(payload, "big") & 0x7fffffff
            log("WNDUPD-IN conn=%d stream=%d inc=%d"
                % (cid, stream, inc))
            continue
        if ftype == 3:  # RST
            code = int.from_bytes(payload, "big")
            log("RST-IN conn=%d stream=%d code=%d"
                % (cid, stream, code))
            continue
        if ftype in (1, 9):  # HEADERS / CONTINUATION
            st = streams.setdefault(
                stream, {"block": b"", "body": b"",
                         "fields": None})
            block = payload
            if ftype == 1:
                at = 0
                pad = 0
                if flags & 8:
                    pad = payload[0]
                    at = 1
                if flags & 0x20:
                    at += 5
                block = payload[at:plen - pad if pad
                                else plen]
            st["block"] += block
            if not flags & 4:
                continue
            try:
                fields = dec.decode(st["block"])
            except Exception as e:
                log("HPACK-FAIL conn=%d stream=%d %s"
                    % (cid, stream, e))
                return
            st["fields"] = fields
            st["block"] = b""
            desc = " ".join("%s=%s" % kv for kv in fields)
            log("HEADERS conn=%d stream=%d %s"
                % (cid, stream, desc))
            if flags & 1:
                if not respond(conn, cid, stream, fields,
                               st["body"], enc):
                    return
            continue
        if ftype == 0:  # DATA
            st = streams.setdefault(
                stream, {"block": b"", "body": b"",
                         "fields": None})
            at = 0
            pad = 0
            if flags & 8:
                pad = payload[0]
                at = 1
            data = payload[at:plen - pad if pad else plen]
            st["body"] += data
            log("DATA conn=%d stream=%d bytes=%d total=%d"
                % (cid, stream, len(data),
                   len(st["body"])))
            path = dict(st["fields"] or []).get(":path", "")
            if path.startswith("/flow-echo") and \
                    not flags & 1:
                # body is window-blocked at 1000; open
                # the window after a beat so the log
                # shows the stall then the flush
                def open_window():
                    time.sleep(0.6)
                    try:
                        send_frame(conn, 8, 0, stream,
                                   (100000).to_bytes(
                                       4, "big"))
                        send_frame(conn, 8, 0, 0,
                                   (100000).to_bytes(
                                       4, "big"))
                        log("WNDUPD-OUT conn=%d stream=%d"
                            % (cid, stream))
                    except OSError:
                        pass
                threading.Thread(
                    target=open_window,
                    daemon=True).start()
            if flags & 1:
                if not respond(conn, cid, stream,
                               st["fields"], st["body"],
                               enc):
                    return
            continue
        # unknown frames: logged above, ignored


def respond(conn, cid, stream, fields, body, enc):
    """Returns False when the connection should close."""
    hdrs = dict(fields or [])
    path = hdrs.get(":path", "/")
    log("REQ conn=%d stream=%d %s %s body=%d"
        % (cid, stream, hdrs.get(":method", "?"), path,
           len(body)))

    def reply(status, extra, payload):
        block = enc.encode(
            [(":status", str(status)),
             ("content-type", "text/html"),
             ("content-length", str(len(payload))),
             ("access-control-allow-origin", "*")] +
            extra)
        send_frame(conn, 1, 4, stream, block)
        if payload:
            send_frame(conn, 0, 1, stream, payload)
        else:
            send_frame(conn, 0, 1, stream, b"")
        log("RESP conn=%d stream=%d %s status=%d"
            % (cid, stream, path, status))

    if path.startswith("/push.html"):
        # promise a pushed stream despite ENABLE_PUSH=0
        promised = (2).to_bytes(4, "big")
        block = enc.encode(
            [(":method", "GET"), (":scheme", "https"),
             (":authority", hdrs.get(":authority", "")),
             (":path", "/pushed.css")])
        send_frame(conn, 5, 4, stream, promised + block)
        log("PUSH-OUT conn=%d stream=%d" % (cid, stream))
        return True  # guest GOAWAYs; read loop logs it
    if path.startswith("/goaway.html"):
        send_frame(conn, 7, 0, 0,
                   (0).to_bytes(4, "big") +
                   (0).to_bytes(4, "big"))
        log("GOAWAY-OUT conn=%d last=0" % cid)
        return False
    if path.startswith("/ping.html"):
        send_frame(conn, 6, 0, 0, b"rawping!")
        log("PING-OUT conn=%d" % cid)
        reply(200, [], page("Raw Ping",
                            "<p>raw-ping</p>"))
        return True
    if path.startswith("/settings.html"):
        # shrink the guest encoder table to zero
        # before answering; the next request on this
        # connection must carry the size update
        send_frame(conn, 4, 0, 0,
                   (1).to_bytes(2, "big") +
                   (0).to_bytes(4, "big"))
        log("SETTINGS-OUT conn=%d table=0" % cid)
        # redirect on the same connection: the serial
        # walk follows it over the claimed session, so
        # the second HEADERS block must carry the
        # dynamic table size update
        reply(302, [("location", "/api-raw")],
              page("Raw Settings", "<p>redir</p>"))
        return True
    if path.startswith("/flow-echo"):
        payload = b"flow-echo:" + str(len(body)).encode()
        block = enc.encode(
            [(":status", "200"),
             ("content-type", "text/plain"),
             ("access-control-allow-origin", "*"),
             ("content-length", str(len(payload)))])
        send_frame(conn, 1, 4, stream, block)
        send_frame(conn, 0, 1, stream, payload)
        log("RESP conn=%d stream=%d %s status=200"
            % (cid, stream, path))
        return True
    reply(200, [], page("Raw Page",
                        "<p>raw-ok %s</p>" % path))
    return True


def serve(conn, cid):
    try:
        alpn = conn.selected_alpn_protocol()
        log("CONN id=%d alpn=%s" % (cid, alpn))
        if alpn == "h2":
            serve_h2(conn, cid)
        else:
            first = conn.recv(4096)
            if first:
                serve_h1(conn, cid, first)
    except (ssl.SSLError, ConnectionResetError,
            BrokenPipeError, OSError) as e:
        log("CONN-ERR id=%d %s" % (cid, e))
    finally:
        try:
            conn.close()
        except OSError:
            pass
        log("CLOSE id=%d" % cid)


def main():
    tlsdir = os.path.join(ROOT, "state", "tls-s1")
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(
        os.path.join(tlsdir, "srv-rsa.crt"),
        os.path.join(tlsdir, "srv-rsa.key"))
    ctx.set_alpn_protocols(["h2", "http/1.1"])
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR,
                   1)
    srv.bind(("127.0.0.1", PORT))
    srv.listen(16)
    log("LISTEN port=%d" % PORT)
    global _conn_seq
    while True:
        raw, _ = srv.accept()
        _conn_seq += 1
        cid = _conn_seq
        try:
            conn = ctx.wrap_socket(raw, server_side=True)
        except (ssl.SSLError, OSError) as e:
            log("TLS-FAIL id=%d %s" % (cid, e))
            continue
        threading.Thread(target=serve, args=(conn, cid),
                         daemon=True).start()


if __name__ == "__main__":
    main()
