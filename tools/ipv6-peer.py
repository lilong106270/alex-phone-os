#!/usr/bin/env python3
"""IPV6-S1 virtual peer: a complete little IPv6 (and
just enough IPv4) neighbour for the guest, spoken
over QEMU's socket netdev (raw Ethernet frames in
UDP datagrams on loopback). The peer is a router +
DNS server + HTTP server in one process:

- DHCPv4: offers 10.0.2.15 with gateway 10.0.2.2 /
  DNS 10.0.2.3 (the slirp-shaped lease the guest's
  bring-up expects), ARP for both addresses, ICMPv4
  echo, and a v4 DNS service at 10.0.2.3 that
  answers every A query NODATA - so the guest's
  A-first resolver must fall through to AAAA.
- IPv6: answers RS with an RA (prefix
  2001:db8:1::/64 autonomous, RDNSS pointing at the
  peer), answers NS for its own addresses, answers
  ICMPv6 echo, serves AAAA over UDP/53
  (example.com -> 2001:db8:1::99, anything else
  NODATA), and serves the fixture page over a
  minimal TCP stack on [2001:db8:1::99]:8131.

Every event is logged; the log is the evidence.
Transport: QEMU's socket netdev in TCP listen mode
(-netdev socket,id=n0,listen=127.0.0.1:<port>) - this
sandbox refuses every host UDP sendto, loopback
included, so the UDP-datagram form of the socket
netdev cannot carry a frame here. Stream mode
frames each packet with a 4-byte big-endian length.
Usage: ipv6-peer.py <logfile> [qemu_tcp_port]
"""
import base64
import hashlib
import ipaddress
import socket
import ssl
import struct
import sys
import time

PEER_MAC = bytes.fromhex("525600000099")
GUEST_MAC = bytearray(bytes.fromhex("525400123456"))
BC_MAC = b"\xff" * 6
PEER_LL = ipaddress.IPv6Address("fe80::99").packed
PEER_G = ipaddress.IPv6Address("2001:db8:1::99").packed
PREFIX8 = ipaddress.IPv6Address("2001:db8:1::").packed[:8]
ALLNODES = ipaddress.IPv6Address("ff02::1").packed
PEER_V4 = {bytes([10, 0, 2, 2]), bytes([10, 0, 2, 3]),
           bytes([10, 0, 2, 99])}
PEER4 = bytes([10, 0, 2, 99])  # NET-S3: the v4 server
GW4 = bytes([10, 0, 2, 2])
DNS4 = bytes([10, 0, 2, 3])
GUEST4 = bytes([10, 0, 2, 15])

PAGE = (b"<!DOCTYPE html><html><head>"
        b"<title>IPv6 Fixture Page</title></head><body>"
        b"<h1>IPv6 Fixture Page</h1>"
        b"<p>Served by the IPV6-S1 virtual peer.</p>"
        b"</body></html>")

# ---------------- IPV6-S2 fixture content -------------
# Path-aware content for the engine legs. The S1 legs
# keep their behaviour: any path the S2 tables do not
# know (including /v6.html and /) still gets PAGE.

GOOD_CRT = sys.argv[3] if len(sys.argv) > 3 else None
GOOD_KEY = sys.argv[4] if len(sys.argv) > 4 else None
BAD_CRT = sys.argv[5] if len(sys.argv) > 5 else None
BAD_KEY = sys.argv[6] if len(sys.argv) > 6 else None
TLS_PORTS = (8443, 8444, 8445) if GOOD_CRT else ()

# NET-S3: argv[7] == "dual" also answers A for
# example.com (the race legs need a name with both
# families AND a certificate; the legacy modes keep
# the A-NODATA shape byte-identical). Race ports
# encode the connect behaviour per family:
#   8141  v6 SYNACK delayed 0.6 s, v4 delayed 3 s
#   8142  v4 SYNACK delayed 0.6 s, v6 delayed 3 s
# (the winner is delayed past the guest's 250 ms
# race stagger so both legs really engage)
#   8143  both families RST at once
# The v4 server (10.0.2.99) mirrors the v6 services
# on 8131/8132/8133 and the TLS ports.
DUAL = len(sys.argv) > 7 and sys.argv[7] == "dual"
RACE_PORTS = (8141, 8142, 8143)
SLOW_SECS = 3.0
DUAL_NAMES = ("he.example.com", "cache.example.com")


def par_png(idx):
    """The four-quadrant test PNG (same generator as
    tools/dns3-fixture.py, self-contained)."""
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


def _page(title, body):
    return ("<!DOCTYPE html><html><head><title>" +
            title + "</title></head><body>" + body +
            "</body></html>").encode()


def _imgs(urlfmt, count):
    return "".join('<img src="' + urlfmt % n + '">'
                   for n in range(count))


MULTI6 = _page(
    "IPv6 Engine Multi",
    _imgs("http://example.com:8131/i/%d.png", 3))
LITMULTI6 = _page(
    "IPv6 Literal Multi",
    _imgs("http://[2001:db8:1::99]:8131/i/%d.png", 3))
FETCH6 = _page(
    "IPv6 Fetch",
    "<script>"
    "fetch('http://example.com:8131/data.json')"
    ".then(function(r){return r.text();})"
    ".then(function(t){"
    "console.log('fetch6 named '+t);});"
    "fetch('http://[2001:db8:1::99]:8131/data.json')"
    ".then(function(r){return r.text();})"
    ".then(function(t){"
    "console.log('fetch6 lit '+t);});"
    "</script>")
WS6 = _page(
    "IPv6 WS",
    "<script>"
    "function leg(url, tag, val, next){"
    "var w = new WebSocket(url);"
    "w.onopen = function(){ w.send(val); };"
    "w.onmessage = function(e){"
    "console.log('ws6 ' + tag + ' echo ' + e.data);"
    "w.close(); };"
    "w.onclose = function(){ if (next) next(); };"
    "w.onerror = function(){"
    "console.log('ws6 ' + tag + ' error'); };"
    "}"
    "leg('ws://example.com:8132/ws', 'named', 'ws6-named',"
    "function(){"
    "leg('ws://[2001:db8:1::99]:8132/ws', 'lit', 'ws6-lit',"
    "function(){ console.log('ws6 plain done'); });"
    "});"
    "</script>")
# The wss leg gets its own page: the guest caps a page
# at JS_WS_MAXCONN=2 WebSocket records for the page's
# whole lifetime (records are freed only at teardown),
# so a three-socket chain on one page cannot run.
WS6B = _page(
    "IPv6 WSS",
    "<script>"
    "var w = new WebSocket('wss://example.com:8445/ws');"
    "w.onopen = function(){ w.send('ws6-wss'); };"
    "w.onmessage = function(e){"
    "console.log('ws6 wss echo ' + e.data);"
    "w.close(); };"
    "w.onclose = function(){"
    "console.log('ws6 wss done'); };"
    "w.onerror = function(){"
    "console.log('ws6 wss error'); };"
    "</script>")
POOL6 = _page(
    "IPv6 Pool",
    _imgs("http://example.com:8133/k/%d.png", 5))
TPAGE = _page("IPv6 TLS Page",
              "<h1>IPv6 TLS Page</h1>")
TMULTI6 = _page(
    "IPv6 TLS Multi",
    _imgs("https://example.com:8443/i/%d.png", 5))
TJS6 = _page(
    "IPv6 TLS Fetch",
    "<script>"
    "fetch('/japi/1.json')"
    ".then(function(r){return r.text();})"
    ".then(function(t){"
    "console.log('tjs6 fetch '+t);});"
    "</script>")
DATA_JSON = b'{"ipv6":"ok"}'
TJAPI_JSON = b'{"t6":"ok"}'
HEPAGE = _page("HE Fixture Page",
               "<h1>HE Fixture Page</h1>")
CACHEPAGE = _page("Cache Fixture Page",
                  "<h1>Cache Fixture Page</h1>")
HEMULTI = _page(
    "HE Multi",
    _imgs("http://he.example.com:8142/i/%d.png", 3))
WS4 = _page(
    "WS Four",
    "<script>"
    "var done = 0;"
    "function leg(n){"
    "var w = new WebSocket('ws://example.com:8132/ws');"
    "w.onopen = function(){ w.send('ws4-' + n); };"
    "w.onmessage = function(e){"
    "console.log('ws4 echo ' + e.data); w.close(); };"
    "w.onclose = function(){ done++;"
    "if (done == 4) console.log('ws4 done'); };"
    "w.onerror = function(){"
    "console.log('ws4 error ' + n); };"
    "}"
    "leg(0); leg(1); leg(2); leg(3);"
    "</script>")


def content_for(path):
    """(body, content-type) for a request path, shared
    by every HTTP service of the peer."""
    if path == "/multi6.html":
        return MULTI6, "text/html"
    if path == "/litmulti6.html":
        return LITMULTI6, "text/html"
    if path == "/fetch6.html":
        return FETCH6, "text/html"
    if path == "/ws6.html":
        return WS6, "text/html"
    if path == "/ws6b.html":
        return WS6B, "text/html"
    if path == "/pool6.html":
        return POOL6, "text/html"
    if path == "/tpage.html":
        return TPAGE, "text/html"
    if path == "/tmulti6.html":
        return TMULTI6, "text/html"
    if path == "/tjs6.html":
        return TJS6, "text/html"
    if path == "/he.html":
        return HEPAGE, "text/html"
    if path == "/cache.html":
        return CACHEPAGE, "text/html"
    if path == "/hemulti.html":
        return HEMULTI, "text/html"
    if path == "/ws4.html":
        return WS4, "text/html"
    if path == "/data.json":
        return DATA_JSON, "application/json"
    if path == "/japi/1.json":
        return TJAPI_JSON, "application/json"
    if path.startswith("/i/") or path.startswith("/k/"):
        try:
            n = int(path.split("/")[2].split(".")[0])
        except (IndexError, ValueError):
            n = 0
        return par_png(n), "image/png"
    return PAGE, "text/html"


def http_response(path, keep_alive):
    body, ctype = content_for(path)
    resp = (b"HTTP/1.1 200 OK\r\n"
            # CORS-S1: literal-IP fetch is cross-origin
            b"Access-Control-Allow-Origin: *\r\n"
            b"Content-Type: " +
            ctype.encode() + b"\r\n"
            b"Content-Length: " +
            str(len(body)).encode() + b"\r\n"
            b"Connection: " +
            (b"keep-alive" if keep_alive else b"close") +
            b"\r\n\r\n" + body)
    return resp

logf = open(sys.argv[1], "a", buffering=1) \
    if len(sys.argv) > 1 else sys.stdout
qemu_port = int(sys.argv[2]) if len(sys.argv) > 2 else 10098

link = None          # the TCP connection to QEMU
linkbuf = bytearray()


def link_connect():
    global link
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.settimeout(2)
    s.connect(("127.0.0.1", qemu_port))
    s.settimeout(0.5)
    link = s
    log("link up to qemu on", qemu_port)


def log(*a):
    logf.write(" ".join(str(x) for x in a) + "\n")


def cksum(data):
    if len(data) % 2:
        data += b"\0"
    s = sum(struct.unpack(">%dH" % (len(data) // 2), data))
    s = (s >> 16) + (s & 0xFFFF)
    s += s >> 16
    return (~s) & 0xFFFF


def cksum6(src, dst, proto, payload):
    ph = src + dst + struct.pack(">I", len(payload)) + \
        b"\0\0\0" + bytes([proto])
    return cksum(ph + payload)


def send_frame(dst_mac, ethertype, payload):
    if link is None:
        return
    frame = bytes(dst_mac) + PEER_MAC + \
        struct.pack(">H", ethertype) + payload
    try:
        link.sendall(struct.pack(">I", len(frame)) + frame)
    except OSError:
        globals()["link"] = None


def send_ip6(src, dst, dst_mac, proto, payload, hlim=64):
    hdr = b"\x60\0\0\0" + struct.pack(">HBB", len(payload),
                                      proto, hlim) + src + dst
    send_frame(dst_mac, 0x86DD, hdr + payload)


def send_icmp6(src, dst, dst_mac, typ, body, hlim=64):
    msg = struct.pack(">BBH", typ, 0, 0) + body
    msg = msg[:2] + struct.pack(
        ">H", cksum6(src, dst, 58, msg)) + msg[4:]
    send_ip6(src, dst, dst_mac, 58, msg, hlim)


def ip6_str(b):
    return str(ipaddress.IPv6Address(b))


# ---------------- IPv6 router side ----------------

def send_ra(dst6, dst_mac):
    body = struct.pack(">BBHII", 64, 0, 1800, 0, 0)
    body += b"\x01\x01" + PEER_MAC                     # SLLA
    body += struct.pack(">BBBBIII", 3, 4, 64, 0xC0,
                        86400, 86400, 0) + \
        PREFIX8 + b"\0" * 8                            # prefix /64
    body += b"\x19\x03" + struct.pack(">HI", 0, 1800) + \
        PEER_G                                         # RDNSS
    send_icmp6(PEER_LL, dst6, dst_mac, 134, body, 255)
    log("RA ->", ip6_str(dst6))


def send_na(target, dst6, dst_mac):
    body = b"\x60\0\0\0" + target + b"\x02\x01" + PEER_MAC
    send_icmp6(target, dst6, dst_mac, 136, body, 255)
    log("NA target", ip6_str(target), "->", ip6_str(dst6))


def handle_icmp6(src, dst, payload, src_mac):
    typ = payload[0]
    if typ == 133:  # RS
        log("RS from", ip6_str(src))
        send_ra(src, src_mac)
    elif typ == 135:  # NS
        target = payload[8:24]
        log("NS for", ip6_str(target), "from", ip6_str(src))
        if target in (PEER_LL, PEER_G):
            if src == b"\0" * 16:
                send_na(target, ALLNODES,
                        bytes.fromhex("333300000001"))
            else:
                send_na(target, src, src_mac)
    elif typ == 128:  # echo request
        if dst in (PEER_LL, PEER_G):
            body = payload[4:]
            send_icmp6(dst, src, src_mac, 129, body)
            log("ECHO", ip6_str(src), "->", ip6_str(dst),
                "replied")
    elif typ == 136:
        log("NA from", ip6_str(src))


# ---------------- DNS (v4 + v6) ----------------

def dns_reply(query):
    """(name, qtype, rdata-or-None) for a DNS query
    payload; rdata None = NODATA answer."""
    off = 12
    labels = []
    while off < len(query) and query[off] != 0:
        l = query[off]
        labels.append(query[off + 1:off + 1 + l])
        off += 1 + l
    name = b".".join(labels).decode("ascii", "replace")
    qend = off + 1
    qtype, _qclass = struct.unpack(">HH",
                                   query[qend:qend + 4])
    question = query[12:qend + 4]
    rdata = None
    if qtype == 28 and (name == "example.com" or
                        name in DUAL_NAMES):
        rdata = PEER_G
    elif qtype == 1 and (name in DUAL_NAMES or
                         (DUAL and
                          name == "example.com")):
        rdata = PEER4
    an = 0
    ans = b""
    if rdata is not None:
        an = 1
        ans = b"\xc0\x0c" + struct.pack(">HHIH", qtype, 1,
                                        300, len(rdata)) \
            + rdata
    txid = query[0:2]
    hdr = txid + struct.pack(">HHHHH", 0x8180, 1, an, 0, 0)
    return name, qtype, hdr + question + ans


def handle_dns6(src, dst, payload, src_mac):
    name, qtype, resp = dns_reply(payload)
    log("DNS6 qtype=%d name=%s -> %s" %
        (qtype, name,
         "AAAA " + ip6_str(PEER_G) if qtype == 28 and
         (name == "example.com" or
          name in DUAL_NAMES) else "NODATA"))
    return resp


# ---------------- TCP servers (v6) -----------------
# One small connection framework keyed by
# (src, sport, dport); per-port services on top:
#   80/8131  HTTP, one request then close (the S1
#            behaviour - now path-aware content)
#   8133     HTTP keep-alive (the pool legs: several
#            requests per connection, never a FIN
#            from us)
#   8132     WebSocket echo (hand-rolled RFC 6455,
#            the ws-echo-server.py behaviour)
#   8443     TLS (ssl.MemoryBIO over this transport)
#            with the good test-CA certificate -
#            HTTP keep-alive inside
#   8444     TLS with the wrong-name certificate
#   8445     TLS with the good certificate, WebSocket
#            echo inside
# TCP bookkeeping is deliberately minimal but honest:
# in-order delivery only (the stream netdev delivers
# frames in order), a pure ACK for retransmitted
# data, FIN answered with FIN.

conns = {}  # (fam, src, sport, dport) -> state dict
_conn_ids = [0]
pending_syn = []  # NET-S3 delayed SYNACKs (race legs)
SERVED_PORTS = (80, 8131, 8132, 8133) + RACE_PORTS

WS_GUID = b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def send_tcp6(src, dst, dst_mac, sport, dport, seq, ack,
              flags, data=b""):
    hdr = struct.pack(">HHIIBBHHH", sport, dport, seq,
                      ack, 5 << 4, flags, 60000, 0, 0)
    c = cksum6(src, dst, 6, hdr + data)
    hdr = hdr[:16] + struct.pack(">H", c) + hdr[18:]
    send_ip6(src, dst, dst_mac, 6, hdr + data)


def send_tcp4(dst, dst_mac, sport, dport, seq, ack,
              flags, data=b""):
    hdr = struct.pack(">HHIIBBHHH", sport, dport, seq,
                      ack, 5 << 4, flags, 60000, 0, 0)
    ph = PEER4 + dst + struct.pack(">BBH", 0, 6,
                                   len(hdr) + len(data))
    c = cksum(ph + hdr + data)
    hdr = hdr[:16] + struct.pack(">H", c) + hdr[18:]
    send_ip4(PEER4, dst, dst_mac, 6, hdr + data)


def _tcp_seg(st, seq, ack, flags, data=b""):
    if st["fam"] == 6:
        send_tcp6(PEER_G, st["src"], st["mac"],
                  st["dport"], st["sport"], seq, ack,
                  flags, data)
    else:
        send_tcp4(st["src"], st["mac"], st["dport"],
                  st["sport"], seq, ack, flags, data)


def tcp_send(st, data, flags=0x18):
    if data:
        _tcp_seg(st, st["seq"], st["ack"], flags, data)
        st["seq"] += len(data)
    elif flags != 0x18:
        _tcp_seg(st, st["seq"], st["ack"], flags)


def tcp_fin(st):
    _tcp_seg(st, st["seq"], st["ack"], 0x19)
    st["seq"] += 1
    st["fin_sent"] = True


def _req_path(req):
    parts = req.split(b"\r\n", 1)[0].split(b" ")
    if len(parts) >= 2:
        return parts[1].decode("ascii", "replace")
    return "?"


def _take_requests(st):
    """Pop every complete request head out of st['rx'];
    returns the list of paths."""
    out = []
    while True:
        i = st["rx"].find(b"\r\n\r\n")
        if i < 0:
            return out
        out.append(_req_path(bytes(st["rx"][:i])))
        del st["rx"][:i + 4]


# ---- WebSocket protocol (shared plain / TLS) ----

def ws_frame(op, payload):
    n = len(payload)
    if n < 126:
        hdr = struct.pack("!BB", 0x80 | op, n)
    elif n <= 0xFFFF:
        hdr = struct.pack("!BBH", 0x80 | op, 126, n)
    else:
        hdr = struct.pack("!BBQ", 0x80 | op, 127, n)
    return hdr + payload


def ws_serve(st, emit):
    """Consume st['wsbuf']; emit(bytes) sends one
    WS-layer byte string to the client."""
    if not st["ws_open"]:
        i = st["wsbuf"].find(b"\r\n\r\n")
        if i < 0:
            return
        head = bytes(st["wsbuf"][:i])
        del st["wsbuf"][:i + 4]
        key = None
        for line in head.split(b"\r\n"):
            if line.lower().startswith(
                    b"sec-websocket-key:"):
                key = line.split(b":", 1)[1].strip()
        if key is None:
            st["dead"] = True
            return
        accept = base64.b64encode(
            hashlib.sha1(key + WS_GUID).digest())
        emit(b"HTTP/1.1 101 Switching Protocols\r\n"
             b"Upgrade: websocket\r\n"
             b"Connection: Upgrade\r\n"
             b"Sec-WebSocket-Accept: " + accept +
             b"\r\n\r\n")
        st["ws_open"] = True
        log("WS6 open port", st["dport"])
    while True:
        buf = st["wsbuf"]
        if len(buf) < 2:
            return
        fin = bool(buf[0] & 0x80)
        op = buf[0] & 0x0F
        masked = bool(buf[1] & 0x80)
        ln = buf[1] & 0x7F
        off = 2
        if ln == 126:
            if len(buf) < off + 2:
                return
            ln = struct.unpack(">H", buf[off:off + 2])[0]
            off += 2
        elif ln == 127:
            if len(buf) < off + 8:
                return
            ln = struct.unpack(">Q", buf[off:off + 8])[0]
            off += 8
        mask = b""
        if masked:
            if len(buf) < off + 4:
                return
            mask = bytes(buf[off:off + 4])
            off += 4
        if len(buf) < off + ln:
            return
        payload = bytes(buf[off:off + ln])
        del st["wsbuf"][:off + ln]
        if masked:
            payload = bytes(
                b ^ mask[i % 4]
                for i, b in enumerate(payload))
        if op == 8:  # close
            emit(ws_frame(8, payload[:2]))
            log("WS6 close port", st["dport"])
            st["ws_close"] = True
            return
        if op == 9:  # ping -> pong
            emit(ws_frame(10, payload))
        elif op in (1, 2) and fin:
            if op == 1:
                log("WS6 echo",
                    payload.decode("utf-8", "replace"))
            emit(ws_frame(op, payload))
        # fragmented frames (op 0) are not expected
        # from this guest (WS-S1 sends whole messages)


# ---- TLS over the raw transport (MemoryBIO) ----

def tls_new_state(st):
    crt, key = (BAD_CRT, BAD_KEY) if st["dport"] == 8444 \
        else (GOOD_CRT, GOOD_KEY)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(crt, key)
    st["in"] = ssl.MemoryBIO()
    st["out"] = ssl.MemoryBIO()
    st["ssl"] = ctx.wrap_bio(st["in"], st["out"],
                             server_side=True)
    st["hs"] = False
    st["app"] = bytearray()


def tls_flush(st):
    while True:
        d = st["out"].read(1200)
        if not d:
            return
        tcp_send(st, d)


def tls_write(st, data):
    view = memoryview(data)
    while len(view) > 0:
        try:
            n = st["ssl"].write(view)
        except ssl.SSLWantReadError:
            tls_pump(st)
            continue
        view = view[n:]
    tls_flush(st)


def tls_pump(st):
    """Drive the handshake / reads after new ciphertext
    landed in the in-BIO; returns newly decrypted
    application bytes."""
    got = bytearray()
    for _ in range(10):
        if not st["hs"]:
            try:
                st["ssl"].do_handshake()
                st["hs"] = True
                log("TLS6 handshake ok port",
                    st["dport"])
            except ssl.SSLWantReadError:
                pass
            except ssl.SSLError as e:
                log("TLS6 handshake fail port",
                    st["dport"], repr(e))
                st["dead"] = True
        if st["hs"]:
            try:
                d = st["ssl"].read(65536)
                if not d:
                    st["dead"] = True
                else:
                    got += d
            except ssl.SSLWantReadError:
                pass
            except ssl.SSLError:
                st["dead"] = True
        tls_flush(st)
        if st["in"].pending == 0:
            break
    return bytes(got)


def _accept(fam, src, src_mac, sport, dport, ack):
    _conn_ids[0] += 1
    st = {"id": _conn_ids[0], "fam": fam, "src": src,
          "mac": src_mac, "sport": sport,
          "dport": dport, "seq": 1001,
          "ack": ack, "rx": bytearray(),
          "answered": False, "fin_sent": False,
          "dead": False, "ws_open": False,
          "ws_close": False,
          "wsbuf": bytearray()}
    conns[(fam, src, sport, dport)] = st
    if dport in TLS_PORTS:
        tls_new_state(st)
    _tcp_seg(st, 1000, ack, 0x12)
    log("TCP SYN fam", fam, "sport", sport,
        "port", dport, "conn", st["id"])
    return st


def handle_tcp(fam, src, dst, payload, src_mac):
    sport, dport, seq, ack = struct.unpack(">HHII",
                                           payload[:12])
    if dport not in SERVED_PORTS + TLS_PORTS:
        return
    flags = payload[13]
    hlen = (payload[12] >> 4) * 4
    data = payload[hlen:]
    key = (fam, src, sport, dport)
    if flags & 0x04:  # RST
        conns.pop(key, None)
        return
    if flags & 0x02:  # SYN
        if key in conns:
            # retransmitted SYN: resend the SYNACK
            _tcp_seg(conns[key], 1000,
                     conns[key]["ack"], 0x12)
            return
        if dport == 8143:
            # NET-S3 dual-failure leg: refuse at once
            log("TCP RST fam", fam, "port", dport)
            if fam == 6:
                send_tcp6_rst(src, dst, src_mac,
                              payload)
            else:
                send_tcp4_rst(src, dst, src_mac,
                              payload)
            return
        delay = {(8141, 6): 0.6, (8141, 4): SLOW_SECS,
                 (8142, 4): 0.6,
                 (8142, 6): SLOW_SECS}.get((dport, fam))
        if delay:
            # NET-S3 race leg: hold the SYNACK; a
            # retransmitted SYN does not restart the
            # clock
            for pd in pending_syn:
                if pd["key"] == key:
                    return
            pending_syn.append(
                {"key": key, "fam": fam, "src": src,
                 "mac": src_mac, "sport": sport,
                 "dport": dport, "ack": seq + 1,
                 "due": time.time() + delay})
            log("TCP SYN slow fam", fam, "port", dport,
                "held", delay)
            return
        _accept(fam, src, src_mac, sport, dport,
                seq + 1)
        return
    st = conns.get(key)
    if st is None:
        return
    if data:
        if seq == st["ack"]:
            st["ack"] += len(data)
            _tcp_data(st, data)
        elif seq < st["ack"]:
            tcp_send(st, b"", 0x10)  # duplicate: re-ACK
        # a future segment is dropped; the guest's
        # retransmit restores order
        if st.get("dead") or st.get("ws_close"):
            if not st["fin_sent"]:
                tcp_fin(st)
            conns.pop(key, None)
            return
    if flags & 0x01:  # FIN
        if not st["fin_sent"]:
            _tcp_seg(st, st["seq"], st["ack"], 0x11)
        conns.pop(key, None)


def handle_tcp6(src, dst, payload, src_mac):
    if dst != PEER_G:
        return
    handle_tcp(6, src, dst, payload, src_mac)


def _tcp_data(st, data):
    dport = st["dport"]
    if dport in (80, 8131) + RACE_PORTS:
        # one request, one response, close (S1 shape)
        st["rx"] += data
        if not st["answered"]:
            paths = _take_requests(st)
            if paths:
                st["answered"] = True
                resp = http_response(paths[0], False)
                tcp_send(st, resp)
                tcp_fin(st)
                log("TCP GET", paths[0], "-> 200 (",
                    len(resp), "bytes )")
    elif dport == 8133:
        st["rx"] += data
        for path in _take_requests(st):
            resp = http_response(path, True)
            tcp_send(st, resp)
            log("KA GET", path, "conn", st["id"])
    elif dport == 8132:
        st["wsbuf"] += data
        ws_serve(st, lambda b: tcp_send(st, b))
    elif dport in TLS_PORTS:
        st["in"].write(data)
        app = tls_pump(st)
        if app:
            if dport == 8445:
                st["wsbuf"] += app
                ws_serve(st,
                         lambda b: tls_write(st, b))
            else:
                st["rx"] += app
                for path in _take_requests(st):
                    resp = http_response(path, True)
                    tls_write(st, resp)
                    log("TLS6 GET", path, "port", dport,
                        "conn", st["id"])


# ---------------- IPv4 side ----------------------

def send_ip4(src4, dst4, dst_mac, proto, payload):
    hdr = struct.pack(">BBHHHBBH", 0x45, 0,
                      20 + len(payload), 0x1234, 0, 64,
                      proto, 0) + src4 + dst4
    hdr = hdr[:10] + struct.pack(">H", cksum(hdr)) + \
        hdr[12:]
    send_frame(dst_mac, 0x0800, hdr + payload)


def send_udp4(src4, dst4, dst_mac, sport, dport, data):
    udp = struct.pack(">HHHH", sport, dport,
                      8 + len(data), 0) + data
    send_ip4(src4, dst4, dst_mac, 17, udp)


def handle_arp(payload, src_mac):
    if len(payload) < 28:
        return
    op = struct.unpack(">H", payload[6:8])[0]
    tpa = payload[24:28]
    if op == 1 and tpa in PEER_V4:
        resp = struct.pack(">HHBBH", 1, 0x0800, 6, 4, 2) \
            + PEER_MAC + tpa + bytes(src_mac) + \
            payload[14:18]
        send_frame(src_mac, 0x0806, resp)
        log("ARP reply for", ".".join(str(b) for b in tpa))


def handle_dhcp(payload, src_mac):
    if len(payload) < 240:
        return
    xid = payload[4:8]
    chaddr = payload[28:44]
    opts = payload[240:]
    mtype = None
    i = 0
    while i + 1 < len(opts) and opts[i] != 255:
        if opts[i] == 53:
            mtype = opts[i + 2]
        i += 2 + (opts[i + 1] if i + 1 < len(opts) else 0)
    if mtype not in (1, 3):
        return
    rtype = 2 if mtype == 1 else 5
    log("DHCP", "DISCOVER" if mtype == 1 else "REQUEST",
        "->", "OFFER" if mtype == 1 else "ACK")
    body = struct.pack(">BBBBIHH", 2, 1, 6, 0,
                       struct.unpack(">I", xid)[0], 0, 0)
    body += b"\0" * 4          # ciaddr
    body += GUEST4             # yiaddr
    body += GW4                # siaddr
    body += b"\0" * 4          # giaddr
    body += chaddr
    body += b"\0" * 64         # sname
    body += b"\0" * 128        # file
    body += b"\x63\x82\x53\x63"
    o = bytes([53, 1, rtype])
    o += bytes([54, 4]) + GW4
    o += bytes([51, 4]) + struct.pack(">I", 86400)
    o += bytes([1, 4, 255, 255, 255, 0])
    o += bytes([3, 4]) + GW4
    o += bytes([6, 4]) + DNS4
    o += b"\xff"
    body += o
    send_udp4(GW4, b"\xff\xff\xff\xff", BC_MAC, 67, 68,
              body)


def send_tcp4_rst(src, dst, dst_mac, payload):
    if len(payload) < 20:
        return
    sport, dport, seq = struct.unpack(">HHI", payload[:8])
    flags = payload[13]
    if flags & 0x04:
        return
    hlen = (payload[12] >> 4) * 4
    ack = seq + len(payload) - hlen + (1 if flags & 0x02
                                       else 0)
    hdr = struct.pack(">HHIIBBHHH", dport, sport, 0, ack,
                      5 << 4, 0x14, 0, 0, 0)
    ph = src + dst + struct.pack(">BBH", 0, 6, len(hdr))
    hdr = hdr[:16] + struct.pack(">H", cksum(ph + hdr)) \
        + hdr[18:]
    send_ip4(dst, src, dst_mac, 6, hdr)


def send_tcp6_rst(src, dst, dst_mac, payload):
    if len(payload) < 20:
        return
    sport, dport, seq = struct.unpack(">HHI", payload[:8])
    flags = payload[13]
    if flags & 0x04:
        return
    hlen = (payload[12] >> 4) * 4
    ack = seq + len(payload) - hlen + (1 if flags & 0x02
                                       else 0)
    hdr = struct.pack(">HHIIBBHHH", dport, sport, 0, ack,
                      5 << 4, 0x14, 0, 0, 0)
    c = cksum6(dst, src, 6, hdr)
    hdr = hdr[:16] + struct.pack(">H", c) + hdr[18:]
    send_ip6(dst, src, dst_mac, 6, hdr)


def handle_ip4(src, dst, proto, payload, src_mac):
    if proto == 17 and len(payload) >= 8:
        sport, dport = struct.unpack(">HH", payload[:4])
        data = payload[8:]
        if dport == 67:
            handle_dhcp(data, src_mac)
        elif dport == 53 and dst == DNS4:
            name, qtype, resp = dns_reply(data)
            log("DNS4 qtype=%d name=%s -> %s" %
                (qtype, name,
                 "A 10.0.2.99" if qtype == 1 and
                 (name in DUAL_NAMES or
                  (DUAL and name == "example.com"))
                 else "NODATA"))
            send_udp4(DNS4, src, src_mac, 53, sport, resp)
    elif proto == 6:
        # NET-S3: the v4 server at 10.0.2.99 mirrors
        # the v6 services; everything else (the proxy
        # address included) is refused fast so the
        # guest's connect fails at once instead of
        # spinning through its retransmits
        if dst == PEER4 and len(payload) >= 4 and \
                struct.unpack(">H", payload[2:4])[0] in \
                SERVED_PORTS + TLS_PORTS:
            handle_tcp(4, src, dst, payload, src_mac)
        else:
            send_tcp4_rst(src, dst, src_mac, payload)
    elif proto == 1 and len(payload) >= 8:
        if payload[0] == 8:  # echo request
            icmp = b"\0\0\0\0" + payload[4:]
            icmp = icmp[:2] + struct.pack(
                ">H", cksum(icmp)) + icmp[4:]
            send_ip4(dst, src, src_mac, 1, icmp)
            log("ICMP4 echo ->", ".".join(
                str(b) for b in dst), "replied")


# ---------------- main loop ----------------------

def handle_frame(frame):
    if len(frame) < 14:
        return
    dst_mac = frame[0:6]
    src_mac = frame[6:12]
    etype = struct.unpack(">H", frame[12:14])[0]
    if src_mac != PEER_MAC and dst_mac != PEER_MAC:
        GUEST_MAC[:] = src_mac
    p = frame[14:]
    if etype == 0x0806:
        handle_arp(p, src_mac)
    elif etype == 0x0800 and len(p) >= 20:
        ihl = (p[0] & 0xF) * 4
        proto = p[9]
        handle_ip4(p[12:16], p[16:20], proto, p[ihl:],
                   src_mac)
    elif etype == 0x86DD and len(p) >= 40:
        src = p[8:24]
        dst = p[24:40]
        nh = p[6]
        pl = p[40:]
        if nh == 58:
            handle_icmp6(src, dst, pl, src_mac)
        elif nh == 17 and len(pl) >= 8:
            sport, dport = struct.unpack(">HH", pl[:4])
            if dport == 53 and dst in (PEER_G, PEER_LL):
                resp = handle_dns6(src, dst, pl[8:],
                                   src_mac)
                send_udp6(PEER_G, src, src_mac, 53,
                          sport, resp)
        elif nh == 6:
            if len(pl) >= 14:
                log("TCP6 frame dst", ip6_str(dst),
                    "dport",
                    struct.unpack(">H", pl[2:4])[0],
                    "flags", hex(pl[13]))
            if dst == PEER_G and len(pl) >= 4 and \
                    struct.unpack(">H", pl[2:4])[0] in \
                    SERVED_PORTS + TLS_PORTS:
                handle_tcp6(src, dst, pl, src_mac)
            else:
                send_tcp6_rst(src, dst, src_mac, pl)


def send_udp6(src, dst, dst_mac, sport, dport, data):
    udp = struct.pack(">HHHH", sport, dport,
                      8 + len(data), 0) + data
    c = cksum6(src, dst, 17, udp)
    if c == 0:
        c = 0xFFFF
    udp = udp[:6] + struct.pack(">H", c) + udp[8:]
    send_ip6(src, dst, dst_mac, 17, udp)


log("ipv6-peer up, qemu tcp port", qemu_port)
last_ra = 0.0
while True:
    if link is None:
        try:
            link_connect()
        except OSError:
            time.sleep(1.0)
            continue
    try:
        data = link.recv(65536)
        if not data:
            link = None
            log("link down")
            continue
        linkbuf += data
        while len(linkbuf) >= 4:
            n = struct.unpack(">I", linkbuf[:4])[0]
            if len(linkbuf) < 4 + n:
                break
            frame = bytes(linkbuf[4:4 + n])
            del linkbuf[:4 + n]
            handle_frame(frame)
    except socket.timeout:
        pass
    except OSError:
        link = None
    except Exception as e:  # never die on one bad frame
        log("peer error:", repr(e))
    now = time.time()
    for pd in list(pending_syn):
        if now >= pd["due"]:
            pending_syn.remove(pd)
            if pd["key"] not in conns:
                log("TCP SYNACK delayed fam", pd["fam"],
                    "port", pd["dport"])
                _accept(pd["fam"], pd["src"], pd["mac"],
                        pd["sport"], pd["dport"],
                        pd["ack"])
    if now - last_ra > 3.0:
        last_ra = now
        try:
            send_ra(ALLNODES, bytes.fromhex("333300000001"))
        except Exception as e:
            log("peer error (ra):", repr(e))
