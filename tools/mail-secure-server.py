#!/usr/bin/env python3
"""mail-secure-server.py - MAIL-S2 secure test mail servers.

One process, four listeners, all serving the same MAIL-S1
test mailbox (the maildir of tools/pop3-server.py) and the
same throwaway account (alex / phoneos-test - a test
credential, not a real account):

  SMTP + STARTTLS   :8587   EHLO advertises STARTTLS and
                            AUTH PLAIN LOGIN; after the
                            upgrade a fresh EHLO is required
                            (RFC 3207 state reset). MAIL is
                            refused 530 until AUTH succeeds -
                            a client that skips or fails
                            authentication cannot send.
  SMTPS (implicit)  :8465   TLS from the first byte, then
                            the same SMTP surface.
  POP3 + STLS       :8112   CAPA advertises STLS; the
                            upgrade resets auth state
                            (RFC 2595), then USER/PASS and
                            the usual command set.
  POP3S (implicit)  :8995   TLS from the first byte, then
                            the same POP3 surface.

The server certificate is state/mail-s2/mail.crt (see
tools/gen-mail-cert.py), signed by the TLS-S1 test CA the
guest already trusts as anchor=test.

Recipient/delivery policy is inherited from
tools/smtp-server.py: *@alex.local accepted except
nobody@alex.local (550), other domains 550 relay; an
accepted message is written to the outbox (verbatim) and
to the POP3 maildir (next NNN.eml).

Logging discipline: command NAMES and auth outcomes only -
never a password, never a base64 credential blob. The
ui-drive asserts the guest's serial log is equally clean.

Test hook: MAILSEC_DENY=1 makes every PASS / AUTH fail.

Usage:
  mail-secure-server.py --maildir DIR --outbox DIR
      [--cert state/mail-s2/mail.crt] [--key ...]
      [--smtp-port 8587] [--smtps-port 8465]
      [--pop3-port 8112] [--pop3s-port 8995]
"""
import base64
import importlib.util
import os
import socketserver
import ssl
import sys
import threading

HERE = os.path.dirname(os.path.abspath(__file__))


def _load(name, fname):
    spec = importlib.util.spec_from_file_location(
        name, os.path.join(HERE, fname))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


pop3mod = _load("pop3_server", "pop3-server.py")
smtpmod = _load("smtp_server", "smtp-server.py")
TEST_USER = pop3mod.TEST_USER
TEST_PASS = pop3mod.TEST_PASS


def log(tag, msg):
    sys.stdout.write("%s %s\n" % (tag, msg))
    sys.stdout.flush()


class LineIO:
    """Buffered CRLF line I/O over a raw socket that can be
    swapped for its TLS-wrapped self mid-session (STARTTLS /
    STLS). At a legal upgrade point the plaintext buffer is
    empty by protocol (the client pipelines nothing past the
    upgrade command); wrap() drops it on the floor anyway."""

    def __init__(self, sock):
        self.sock = sock
        self.buf = b""

    def readline(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                return None
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return line.rstrip(b"\r").decode("utf-8", "replace")

    def send(self, text):
        self.sock.sendall(text.encode("utf-8") + b"\r\n")

    def send_raw(self, data):
        self.sock.sendall(data)

    def wrap(self, ctx):
        self.sock = ctx.wrap_socket(self.sock, server_side=True)
        self.buf = b""


def b64dec(text):
    try:
        return base64.b64decode(text.strip(), validate=False)
    except Exception:
        return b""


# ---------------- SMTP ----------------

def check_plain(blob):
    parts = b64dec(blob).split(b"\x00")
    if len(parts) != 3:
        return False, "?"
    user = parts[1].decode("utf-8", "replace")
    ok = (user == TEST_USER and
          parts[2].decode("utf-8", "replace") == TEST_PASS)
    return ok, user


def smtp_session(io, ctx, tls, maildir, outbox):
    deny = os.environ.get("MAILSEC_DENY") == "1"
    authed = None
    ehlo = False
    mail_from = None
    rcpts = []
    io.send("220 mail.alex.local Alex secure SMTP test server")
    while True:
        line = io.readline()
        if line is None:
            return
        parts = line.split(" ", 1)
        cmd = parts[0].upper() if parts and parts[0] else ""
        arg = parts[1] if len(parts) > 1 else ""
        log("SMTP", "cmd %s" % (cmd if cmd else "<empty>"))
        if cmd in ("EHLO", "HELO"):
            ehlo = True
            io.send("250-mail.alex.local greets the phone")
            if not tls:
                io.send("250-STARTTLS")
            io.send("250-AUTH PLAIN LOGIN")
            io.send("250 SIZE 1048576")
        elif cmd == "STARTTLS":
            if tls:
                io.send("503 5.5.1 TLS already active")
            else:
                io.send("220 2.0.0 ready to start TLS")
                io.wrap(ctx)
                tls = True
                ehlo = False
                authed = None
                mail_from = None
                rcpts = []
                log("SMTP", "starttls ok")
        elif cmd == "AUTH":
            mech, _, rest = arg.partition(" ")
            mech = mech.upper()
            if mech == "PLAIN":
                blob = rest
                if not blob:
                    io.send("334 ")
                    blob = io.readline()
                    if blob is None:
                        return
                ok, user = check_plain(blob)
                if deny:
                    ok = False
                log("SMTP", "auth PLAIN user=%s -> %s"
                    % (user, "235" if ok else "535"))
                if ok:
                    authed = user
                    io.send("235 2.7.0 authenticated")
                else:
                    io.send("535 5.7.8 authentication failed")
            elif mech == "LOGIN":
                if rest:
                    io.send("501 5.5.4 LOGIN takes no initial "
                            "response here")
                    continue
                io.send("334 " + base64.b64encode(
                    b"Username:").decode())
                uline = io.readline()
                if uline is None:
                    return
                io.send("334 " + base64.b64encode(
                    b"Password:").decode())
                pline = io.readline()
                if pline is None:
                    return
                user = b64dec(uline).decode("utf-8", "replace")
                ok = (not deny and user == TEST_USER and
                      b64dec(pline).decode(
                          "utf-8", "replace") == TEST_PASS)
                log("SMTP", "auth LOGIN user=%s -> %s"
                    % (user, "235" if ok else "535"))
                if ok:
                    authed = user
                    io.send("235 2.7.0 authenticated")
                else:
                    io.send("535 5.7.8 authentication failed")
            else:
                io.send("504 5.5.4 mechanism not supported")
        elif cmd == "MAIL":
            if not ehlo:
                io.send("503 5.5.1 need EHLO first")
            elif authed is None:
                log("SMTP", "mail without auth -> 530")
                io.send("530 5.7.0 authentication required")
            else:
                mail_from = smtpmod.extract_addr(arg)
                rcpts = []
                log("SMTP", "mail from=%s" % mail_from)
                io.send("250 2.1.0 sender ok")
        elif cmd == "RCPT":
            addr = smtpmod.extract_addr(arg)
            user, _, dom = addr.partition("@")
            if mail_from is None:
                io.send("503 5.5.1 need MAIL first")
            elif dom != smtpmod.ACCEPT_DOMAIN:
                log("SMTP", "rcpt %s -> 550 relay" % addr)
                io.send("550 5.7.1 relay denied")
            elif user == smtpmod.REJECT_USER:
                log("SMTP", "rcpt %s -> 550 nouser" % addr)
                io.send("550 5.1.1 no such user")
            else:
                rcpts.append(addr)
                log("SMTP", "rcpt %s -> 250" % addr)
                io.send("250 2.1.5 recipient ok")
        elif cmd == "DATA":
            if not rcpts:
                io.send("503 5.5.1 need RCPT first")
                continue
            io.send("354 end with <CR><LF>.<CR><LF>")
            lines = []
            while True:
                dline = io.readline()
                if dline is None:
                    return
                if dline == ".":
                    break
                if dline.startswith("."):
                    dline = dline[1:]
                lines.append(dline)
            blob = ("\n".join(lines) + "\n").encode("utf-8")
            names = []
            for dest in (outbox, maildir):
                if dest is None:
                    continue
                os.makedirs(dest, exist_ok=True)
                name = smtpmod.next_name(dest)
                with open(os.path.join(dest, name), "wb") as f:
                    f.write(blob)
                names.append("%s/%s" % (dest, name))
            log("SMTP", "data bytes=%d stored %s"
                % (len(blob), " ".join(names)))
            io.send("250 2.0.0 queued")
            mail_from = None
            rcpts = []
        elif cmd == "RSET":
            mail_from = None
            rcpts = []
            io.send("250 2.0.0 reset ok")
        elif cmd == "NOOP":
            io.send("250 2.0.0 ok")
        elif cmd == "QUIT":
            io.send("221 2.0.0 bye")
            log("SMTP", "quit")
            return
        else:
            io.send("502 5.5.2 command not implemented")


# ---------------- POP3 ----------------

def pop3_session(io, ctx, tls, maildir):
    deny = os.environ.get("MAILSEC_DENY") == "1"
    user = None
    box = None
    deleted = set()
    io.send("+OK Alex secure POP3 test server ready")
    while True:
        line = io.readline()
        if line is None:
            return
        parts = line.split(" ", 1)
        cmd = parts[0].upper() if parts and parts[0] else ""
        arg = parts[1] if len(parts) > 1 else ""
        log("POP3", "cmd %s" % (cmd if cmd else "<empty>"))
        if cmd == "CAPA":
            io.send("+OK capability list follows")
            if not tls:
                io.send("STLS")
            io.send("USER")
            io.send(".")
        elif cmd == "STLS":
            if tls:
                io.send("-ERR TLS already active")
            else:
                io.send("+OK begin TLS negotiation")
                io.wrap(ctx)
                tls = True
                user = None
                box = None
                deleted = set()
                log("POP3", "stls ok")
        elif cmd == "USER":
            user = arg
            io.send("+OK user accepted")
        elif cmd == "PASS":
            if (not deny and user == TEST_USER and
                    arg == TEST_PASS):
                box = pop3mod.Mailbox(maildir)
                io.send("+OK mailbox locked and ready")
            else:
                io.send("-ERR authentication failed")
        elif box is None:
            io.send("-ERR not authenticated")
        elif cmd == "STAT":
            n, total = 0, 0
            for i in range(len(box.files)):
                if i not in deleted:
                    n += 1
                    total += len(box.read(i))
            io.send("+OK %d %d" % (n, total))
        elif cmd == "LIST":
            if arg:
                i = int(arg) - 1
                if 0 <= i < len(box.files) and i not in deleted:
                    io.send("+OK %d %d" % (i + 1, len(box.read(i))))
                else:
                    io.send("-ERR no such message")
            else:
                alive = [i for i in range(len(box.files))
                         if i not in deleted]
                io.send("+OK %d messages" % len(alive))
                for i in alive:
                    io.send("%d %d" % (i + 1, len(box.read(i))))
                io.send(".")
        elif cmd == "RETR":
            i = int(arg) - 1 if arg else -1
            if not (0 <= i < len(box.files)) or i in deleted:
                io.send("-ERR no such message")
            else:
                data = box.read(i)
                lines = data.decode("utf-8").split("\n")
                if lines and lines[-1] == "":
                    lines.pop()
                wire = sum(len(l.encode("utf-8")) + 2
                           for l in lines)
                io.send("+OK %d octets" % wire)
                for l in lines:
                    if l.startswith("."):
                        l = "." + l
                    io.send_raw(l.encode("utf-8") + b"\r\n")
                io.send_raw(b".\r\n")
        elif cmd == "DELE":
            i = int(arg) - 1 if arg else -1
            if 0 <= i < len(box.files) and i not in deleted:
                deleted.add(i)
                io.send("+OK message %d deleted" % (i + 1))
            else:
                io.send("-ERR no such message")
        elif cmd == "RSET":
            deleted.clear()
            io.send("+OK deletions reset")
        elif cmd == "NOOP":
            io.send("+OK")
        elif cmd == "QUIT":
            if box is not None:
                box.apply_deletions(deleted)
            io.send("+OK bye")
            log("POP3", "quit deleted=%d" % len(deleted))
            return
        else:
            io.send("-ERR unknown command")


# ---------------- listeners ----------------

class Handler(socketserver.BaseRequestHandler):
    def handle(self):
        kind, ctx, maildir, outbox = self.server.spec
        try:
            io = LineIO(self.request)
            if kind.endswith("s"):  # implicit TLS kinds
                io.wrap(ctx)
            if kind.startswith("smtp"):
                smtp_session(io, ctx, kind.endswith("s"),
                             maildir, outbox)
            else:
                pop3_session(io, ctx, kind.endswith("s"),
                             maildir)
        except (ssl.SSLError, ConnectionError, OSError) as e:
            log("SRV", "%s session ended: %s"
                % (kind, type(e).__name__))


class Server(socketserver.ThreadingTCPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, addr, spec):
        self.spec = spec
        super().__init__(addr, Handler)


def main(argv):
    def opt(name, default=None):
        return argv[argv.index(name) + 1] if name in argv \
            else default

    maildir = opt("--maildir", ".")
    outbox = opt("--outbox")
    cert = opt("--cert", os.path.join(
        HERE, "..", "state", "mail-s2", "mail.crt"))
    key = opt("--key", os.path.join(
        HERE, "..", "state", "mail-s2", "mail.key"))
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.load_cert_chain(cert, key)
    ports = [
        ("smtp", int(opt("--smtp-port", "8587"))),
        ("smtps", int(opt("--smtps-port", "8465"))),
        ("pop3", int(opt("--pop3-port", "8112"))),
        ("pop3s", int(opt("--pop3s-port", "8995"))),
    ]
    servers = []
    for kind, port in ports:
        srv = Server(("0.0.0.0", port),
                     (kind, ctx, maildir, outbox))
        t = threading.Thread(target=srv.serve_forever,
                             daemon=True)
        t.start()
        servers.append(srv)
        print("SECURE %s listening on %d" % (kind, port),
              flush=True)
    try:
        threading.Event().wait()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
