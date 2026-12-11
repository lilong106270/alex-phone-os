#!/usr/bin/env python3
"""IPV6-S1 fixture: one tiny HTTP service, bound on
both stacks (0.0.0.0 and ::, same port), so the guest
can reach the same page over IPv4 (10.0.2.2) and over
IPv6 (fec0::2, slirp's host address). Every request
is logged with the peer's address family - the family
in the log is the evidence of which stack carried
the fetch.
Usage: ipv6-fixture.py <logfile> [port]"""
import socket
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PAGE = (b"<!DOCTYPE html><html><head>"
        b"<title>IPv6 Fixture Page</title></head><body>"
        b"<h1>IPv6 Fixture Page</h1>"
        b"<p>Served by the IPV6-S1 dual-stack fixture.</p>"
        b"</body></html>")

logf = open(sys.argv[1], "a", buffering=1) \
    if len(sys.argv) > 1 else sys.stdout
port = int(sys.argv[2]) if len(sys.argv) > 2 else 8131


class H(BaseHTTPRequestHandler):
    def do_GET(self):
        fam = "AF_INET6" if ":" in self.client_address[0] \
            else "AF_INET"
        logf.write(f"{fam} {self.client_address[0]} "
                   f"{self.command} {self.path}\n")
        if self.path.startswith("/v6.html"):
            body = PAGE
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        else:
            body = b"not found"
            self.send_response(404)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    def log_message(self, *a):
        pass


class S6(ThreadingHTTPServer):
    address_family = socket.AF_INET6

    def server_bind(self):
        self.socket.setsockopt(socket.IPPROTO_IPV6,
                               socket.IPV6_V6ONLY, 1)
        super().server_bind()


s4 = ThreadingHTTPServer(("0.0.0.0", port), H)
s6 = S6(("::", port), H)
threading.Thread(target=s4.serve_forever, daemon=True).start()
print(f"ipv6-fixture on :{port} (v4 + v6)", flush=True)
s6.serve_forever()
