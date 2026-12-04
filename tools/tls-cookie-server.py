#!/usr/bin/env python3
"""tls-cookie-server.py - COOKIE-S1 Secure-cookie leg.

A minimal HTTPS server for the guest browser's Secure
cookie test. openssl s_server -WWW (the TLS-S1 legs)
cannot set cookies, so this server uses the same TLS-S1
test certificate (state/tls-s1/srv-rsa.crt, anchored at
the guest's built-in test root) and, on every GET:

  - replies with a page reporting which of the two
    tracked cookies arrived with the request, and
  - sets both again: secck=sec-s1 with the Secure
    attribute, plainck=pln-s1 without it.

The pair isolates the Secure rule: after a visit here,
the http test site's /echo (same host 127.0.0.1) must
receive plainck but never secck, while a second visit
here must receive both. Every request is logged with
its Cookie header (`TLSCOOKIE GET <path> cookie=<hdr>`)
to argv[1] as host-side evidence.

Usage: tls-cookie-server.py [logpath] [port]
"""
import os
import socket
import ssl
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
LOGPATH = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    ROOT, "logs", "parallel-cookies-tls.log")
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 8449
CERT = os.path.join(ROOT, "state", "tls-s1", "srv-rsa.crt")
KEY = os.path.join(ROOT, "state", "tls-s1", "srv-rsa.key")
_log_lock = threading.Lock()


def logline(msg):
    line = time.strftime("%Y-%m-%dT%H:%M:%S ") + msg
    with _log_lock:
        with open(LOGPATH, "a") as fh:
            fh.write(line + "\n")


def page(cks):
    def line(name):
        if name in cks:
            return f"<p>收到 {name} {cks[name]}</p>"
        return f"<p>未收到 {name}</p>"
    return ("<!DOCTYPE html>\n<html>\n<head>\n"
            "<meta charset=\"utf-8\">\n"
            "<title>安全会话页</title>\n</head>\n<body>\n"
            "<h1>安全会话测试</h1>\n"
            + line("secck") + "\n" + line("plainck") + "\n"
            "</body>\n</html>\n")


def handle(conn):
    try:
        conn.settimeout(15)
        data = b""
        while b"\r\n\r\n" not in data and len(data) < 65536:
            chunk = conn.recv(4096)
            if not chunk:
                return
            data += chunk
        head = data.split(b"\r\n\r\n", 1)[0].decode(
            "iso-8859-1")
        lines = head.split("\r\n")
        path = lines[0].split(" ")[1] if lines else "/"
        cks = {}
        raw_ck = "-"
        for ln in lines[1:]:
            if ln.lower().startswith("cookie:"):
                raw_ck = ln.split(":", 1)[1].strip()
                for part in raw_ck.split(";"):
                    if "=" in part:
                        k, v = part.split("=", 1)
                        cks[k.strip()] = v.strip()
        logline(f"TLSCOOKIE GET {path} cookie={raw_ck}")
        body = page(cks).encode("utf-8")
        resp = (
            "HTTP/1.0 200 OK\r\n"
            "Content-Type: text/html; charset=utf-8\r\n"
            "Set-Cookie: secck=sec-s1; Path=/; Secure\r\n"
            "Set-Cookie: plainck=pln-s1; Path=/\r\n"
            f"Content-Length: {len(body)}\r\n"
            "\r\n").encode("iso-8859-1") + body
        conn.sendall(resp)
    except (OSError, ssl.SSLError):
        pass
    finally:
        try:
            conn.close()
        except OSError:
            pass


def main():
    os.makedirs(os.path.dirname(LOGPATH), exist_ok=True)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(CERT, KEY)
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("0.0.0.0", PORT))
    srv.listen(16)
    logline(f"tls-cookie-server up on :{PORT}")
    while True:
        raw, _ = srv.accept()
        try:
            conn = ctx.wrap_socket(raw, server_side=True)
        except (OSError, ssl.SSLError):
            raw.close()
            continue
        threading.Thread(target=handle, args=(conn,),
                         daemon=True).start()


if __name__ == "__main__":
    main()
