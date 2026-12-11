#!/usr/bin/env python3
"""DNS-S2 fixture (spare-host verification): a
controllable UDP DNS server on :8053 plus a tiny HTTP
origin on :8130 for the guest's direct route.

Names served:
  web.dns2.test     A 10.0.2.2, TTL 60
  alias.dns2.test   CNAME web.dns2.test, no A record
                    (the resolver must follow it)
  badtxid.dns2.test A 10.0.2.2, TTL 60 - but the first
                    answer packet carries a wrong
                    transaction id and only the second,
                    0.25 s later, is valid (the
                    resolver must consume the bad one
                    and keep waiting)
  gone.dns2.test    NXDOMAIN (rcode 3)
  localhost         A 10.0.2.2, TTL 60 (DNS-S3: the
                    engine legs' named host - one name
                    that the local sandbox's proxy can
                    also resolve, so the same fixture
                    pages work in both environments)
  bad.dns3.test     A 10.0.2.2, TTL 60 (DNS-S3: the
                    cert-mismatch leg's host - it
                    resolves fine; its server presents a
                    certificate for a different name)
Anything else gets NXDOMAIN too.

Every query is appended to the DNS log (argv[1]) as
"QUERY <name> n=<running count for that name>".
The HTTP side serves one fixed page (title
"DNS2 Fixture Page") on any path and logs each hit to
the HTTP log (argv[2]) as "GET <path> host=<host>".

Usage: dns-fixture.py <dnslog> <httplog>
"""
import socket
import struct
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer

A_IP = bytes([10, 0, 2, 2])
TTL = 60
counts = {}
lock = threading.Lock()


def encode_name(name):
    out = b""
    for lab in name.split("."):
        out += bytes([len(lab)]) + lab.encode()
    return out + b"\x00"


def parse_qname(msg, off=12):
    labels = []
    while True:
        ln = msg[off]
        if ln == 0:
            off += 1
            break
        labels.append(msg[off + 1:off + 1 + ln].decode())
        off += 1 + ln
    return ".".join(labels), off


def build_response(q, name, txid=None, rcode=0,
                   answers=()):
    if txid is None:
        txid = struct.unpack(">H", q[:2])[0]
    qend = parse_qname(q)[1] + 4
    question = q[12:qend]
    flags = 0x8180 | rcode
    hdr = struct.pack(">HHHHHH", txid, flags, 1,
                      len(answers), 0, 0)
    body = b""
    for rtype, rdata in answers:
        body += b"\xc0\x0c" + struct.pack(
            ">HHIH", rtype, 1, TTL, len(rdata)) + rdata
    return hdr + question + body


def handle_query(dnslog, data, addr, sock):
    try:
        name, _ = parse_qname(data)
    except Exception:
        return
    with lock:
        counts[name] = counts.get(name, 0) + 1
        n = counts[name]
    with open(dnslog, "a") as f:
        f.write(f"QUERY {name} n={n}\n")
    if name == "web.dns2.test":
        resp = build_response(data, name,
                              answers=[(1, A_IP)])
        sock.sendto(resp, addr)
    elif name in ("localhost", "bad.dns3.test"):
        resp = build_response(data, name,
                              answers=[(1, A_IP)])
        sock.sendto(resp, addr)
    elif name == "alias.dns2.test":
        resp = build_response(
            data, name,
            answers=[(5, encode_name("web.dns2.test"))])
        sock.sendto(resp, addr)
    elif name == "badtxid.dns2.test":
        bad = build_response(data, name,
                             txid=struct.unpack(
                                 ">H", data[:2])[0] ^ 0xFFFF,
                             answers=[(1, A_IP)])
        sock.sendto(bad, addr)
        time.sleep(0.25)
        resp = build_response(data, name,
                              answers=[(1, A_IP)])
        sock.sendto(resp, addr)
    else:
        resp = build_response(data, name, rcode=3)
        sock.sendto(resp, addr)


PAGE = (b"<html><head><title>DNS2 Fixture Page</title>"
        b"</head><body><p>served direct</p></body>"
        b"</html>")


def make_http_handler(httplog):
    class H(BaseHTTPRequestHandler):
        def do_GET(self):
            with open(httplog, "a") as f:
                f.write(f"GET {self.path} "
                        f"host={self.headers.get('Host')}\n")
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.send_header("Content-Length",
                             str(len(PAGE)))
            self.end_headers()
            self.wfile.write(PAGE)

        def log_message(self, *a):
            pass

    return H


def main():
    dnslog, httplog = sys.argv[1], sys.argv[2]
    sock = socket.socket(socket.AF_INET,
                         socket.SOCK_DGRAM)
    sock.bind(("0.0.0.0", 8053))
    httpd = HTTPServer(("0.0.0.0", 8130),
                       make_http_handler(httplog))
    threading.Thread(target=httpd.serve_forever,
                     daemon=True).start()
    print("dns-fixture up: udp :8053, http :8130",
          flush=True)
    while True:
        data, addr = sock.recvfrom(2048)
        handle_query(dnslog, data, addr, sock)


if __name__ == "__main__":
    main()
