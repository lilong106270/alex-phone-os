#!/usr/bin/env python3
"""ws-echo-server.py - WS-S1 WebSocket echo fixture.

A hand-rolled RFC 6455 server on a raw socket (no
third-party modules): HTTP Upgrade handshake with the
Sec-WebSocket-Accept proof, frame parse (client frames
arrive masked and are unmasked here), text echo, a
server-initiated push and ping, close echo. Everything
the guest does is mirrored into the log file - the
host-side evidence for ui-drive's ws mode:

    WSECHO up port=<n> tls=<0|1>
    WSECHO accept key=<sec-websocket-key>
    WSECHO origin=<origin header or -> (ORIGIN-S2)
    WSECHO push sent
    WSECHO ping sent probe42
    WSECHO echo <text>
    WSECHO bin len=<n>
    WSECHO pong probe42
    WSECHO close code=<n>
    WSECHO drop            (transport went away first)

Behaviour per connection, in order: complete the
handshake, send one text frame "srv-push-hello", send
a ping with payload "probe42" (the guest must answer
with a pong carrying the same payload), echo every
text frame back verbatim, answer the FIRST text frame
additionally with one binary frame b"BIN\\x01\\x02"
(the guest's stated binary口径 delivers it to JS as
base64 "QklOAQI="), echo a close frame back with the
same code and then close the TCP connection.

Usage: ws-echo-server.py [logpath] [port] [--tls]
--tls wraps the socket with the TLS-S1 test material
(state/tls-s1/srv-rsa.crt/.key, SAN localhost /
127.0.0.1) so the same script serves the wss:// leg.
"""
import base64
import hashlib
import os
import socket
import ssl
import struct
import sys
import threading

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
LOGPATH = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    ROOT, "logs", "parallel-ws-echo.log")
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 8131
TLS = "--tls" in sys.argv
GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

_log_lock = threading.Lock()


def log(line):
    with _log_lock:
        with open(LOGPATH, "a", encoding="utf-8") as f:
            f.write(line + "\n")


class Conn:
    def __init__(self, sock):
        self.s = sock
        self.buf = b""

    def readn(self, n):
        while len(self.buf) < n:
            chunk = self.s.recv(65536)
            if not chunk:
                raise ConnectionError("eof")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def read_until(self, marker, cap=16384):
        while marker not in self.buf:
            if len(self.buf) > cap:
                raise ConnectionError("head too big")
            chunk = self.s.recv(65536)
            if not chunk:
                raise ConnectionError("eof")
            self.buf += chunk
        head, self.buf = self.buf.split(marker, 1)
        return head

    def send_frame(self, op, payload):
        n = len(payload)
        if n < 126:
            hdr = struct.pack("!BB", 0x80 | op, n)
        elif n <= 0xFFFF:
            hdr = struct.pack("!BBH", 0x80 | op, 126, n)
        else:
            hdr = struct.pack("!BBQ", 0x80 | op, 127, n)
        self.s.sendall(hdr + payload)

    def read_frame(self):
        """Returns (fin, opcode, payload) or None on EOF."""
        try:
            h = self.readn(2)
        except ConnectionError:
            return None
        fin = bool(h[0] & 0x80)
        op = h[0] & 0x0F
        masked = bool(h[1] & 0x80)
        ln = h[1] & 0x7F
        if ln == 126:
            ln = struct.unpack("!H", self.readn(2))[0]
        elif ln == 127:
            ln = struct.unpack("!Q", self.readn(8))[0]
        mask = self.readn(4) if masked else None
        payload = self.readn(ln) if ln else b""
        if mask:
            payload = bytes(b ^ mask[i & 3]
                            for i, b in enumerate(payload))
        return fin, op, payload


def handle(raw):
    try:
        if TLS:
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            base = os.path.join(ROOT, "state", "tls-s1")
            ctx.load_cert_chain(os.path.join(base, "srv-rsa.crt"),
                                os.path.join(base, "srv-rsa.key"))
            sock = ctx.wrap_socket(raw, server_side=True)
        else:
            sock = raw
        c = Conn(sock)
        head = c.read_until(b"\r\n\r\n").decode("latin1")
        key = None
        origin = "-"
        for line in head.split("\r\n"):
            if line.lower().startswith("sec-websocket-key:"):
                key = line.split(":", 1)[1].strip()
            if line.lower().startswith("origin:"):
                origin = line.split(":", 1)[1].strip()
        if not key:
            log("WSECHO no-key")
            return
        accept = base64.b64encode(
            hashlib.sha1((key + GUID).encode()).digest()
        ).decode()
        resp = ("HTTP/1.1 101 Switching Protocols\r\n"
                "Upgrade: websocket\r\n"
                "Connection: Upgrade\r\n"
                f"Sec-WebSocket-Accept: {accept}\r\n\r\n")
        sock.sendall(resp.encode())
        log(f"WSECHO accept key={key}")
        log(f"WSECHO origin={origin}")
        c.send_frame(0x1, b"srv-push-hello")
        log("WSECHO push sent")
        c.send_frame(0x9, b"probe42")
        log("WSECHO ping sent probe42")
        echoed = False
        frag_op = None
        frag = b""
        while True:
            fr = c.read_frame()
            if fr is None:
                log("WSECHO drop")
                return
            fin, op, payload = fr
            if op == 0x8:
                code = struct.unpack("!H", payload[:2])[0] \
                    if len(payload) >= 2 else 1005
                log(f"WSECHO close code={code}")
                try:
                    c.send_frame(0x8, payload[:2])
                except OSError:
                    pass
                return
            if op == 0x9:
                c.send_frame(0xA, payload)
                continue
            if op == 0xA:
                log(f"WSECHO pong {payload.decode('latin1')}")
                continue
            if op in (0x1, 0x2) or op == 0x0:
                if op != 0x0:
                    frag_op = op
                    frag = payload
                else:
                    frag += payload
                if not fin:
                    continue
                op, payload = frag_op, frag
                frag_op, frag = None, b""
                if op == 0x1:
                    log(f"WSECHO echo "
                        f"{payload.decode('utf-8', 'replace')}")
                    c.send_frame(0x1, payload)
                    if not echoed:
                        echoed = True
                        c.send_frame(0x2, b"BIN\x01\x02")
                        log("WSECHO bin sent len=5")
                else:
                    log(f"WSECHO bin len={len(payload)}")
                    c.send_frame(0x2, payload)
                continue
            log(f"WSECHO badop {op}")
            return
    except (ConnectionError, OSError, ssl.SSLError) as e:
        log(f"WSECHO drop ({type(e).__name__})")
    finally:
        try:
            raw.close()
        except OSError:
            pass


def main():
    if os.path.exists(LOGPATH):
        os.unlink(LOGPATH)
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", PORT))
    srv.listen(8)
    log(f"WSECHO up port={PORT} tls={1 if TLS else 0}")
    while True:
        conn, _ = srv.accept()
        threading.Thread(target=handle, args=(conn,),
                         daemon=True).start()


if __name__ == "__main__":
    main()
