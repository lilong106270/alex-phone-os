#!/usr/bin/env python3
"""smtp-server.py - a small standard SMTP server for SMTP-S1.

The Alex Phone OS mail app speaks real SMTP over the guest's
own TCP stack; this server is the test endpoint it talks to.
It is NOT connected to any real account or relay: the only
mailbox it delivers to is the local MAIL-S1 test box (the
same maildir tools/pop3-server.py serves), and the only
sender/recipient domain it accepts is the fictional
alex.local.

Protocol surface (RFC 5321 subset): EHLO / HELO (multiline
250), MAIL FROM, RCPT TO, DATA (354, dot-unstuffing, "."
terminator), RSET, NOOP, QUIT. No AUTH, no TLS - the
SMTP-S1 scope, stated in CHECKPOINT.md.

Delivery topology (also in CHECKPOINT): an accepted message
is written TWICE from the same received bytes -
  * --outbox DIR: the verbatim copy the ui-drive verifies
    (headers + body, LF line endings on disk);
  * --maildir DIR: the POP3 test maildir, under the next
    free NNN.eml name, so the guest's POP3 inbox sees the
    message it just sent (the send/receive loop).
On-disk form matches pop3-server.py: LF endings throughout.

Recipient policy (deterministic, for the error-path test):
  * <anything>@alex.local is accepted, EXCEPT
    nobody@alex.local, which is rejected 550 5.1.1
    (no such user);
  * any other domain is rejected 550 5.7.1 (relay denied).

Usage:
  smtp-server.py --maildir DIR --outbox DIR [--port 8025]
"""
import os
import socketserver
import sys
import threading

DEFAULT_PORT = 8025
ACCEPT_DOMAIN = "alex.local"
REJECT_USER = "nobody"


def next_name(directory):
    """Next free NNN.eml name in a maildir-style directory."""
    n = 0
    if os.path.isdir(directory):
        for f in os.listdir(directory):
            if f.endswith(".eml") and f[:3].isdigit():
                n = max(n, int(f[:3]))
    return "%03d.eml" % (n + 1)


def extract_addr(text):
    """'<' addr '>' out of a MAIL FROM:/RCPT TO: argument."""
    text = text.strip()
    if "<" in text and ">" in text:
        return text[text.index("<") + 1:text.index(">")]
    return text.split(" ")[0] if text else ""


class SmtpHandler(socketserver.StreamRequestHandler):
    def log(self, msg):
        sys.stdout.write("SMTP %s\n" % msg)
        sys.stdout.flush()

    def send(self, text):
        self.wfile.write(text.encode("utf-8") + b"\r\n")

    def handle(self):
        maildir = self.server.maildir
        outbox = self.server.outbox
        mail_from = None
        rcpts = []
        self.send("220 alex.local Alex SMTP test server ready")
        while True:
            raw = self.rfile.readline()
            if not raw:
                return
            line = raw.decode("utf-8", "replace").rstrip("\r\n")
            parts = line.split(" ", 1)
            cmd = parts[0].upper() if parts and parts[0] else ""
            arg = parts[1] if len(parts) > 1 else ""
            self.log("cmd %s" % (cmd if cmd else "<empty>"))
            if cmd in ("EHLO", "HELO"):
                self.wfile.write(
                    b"250-alex.local greets the phone\r\n"
                    b"250 8BITMIME\r\n")
            elif cmd == "MAIL":
                mail_from = extract_addr(arg)
                rcpts = []
                self.log("mail from=%s" % mail_from)
                self.send("250 2.1.0 sender ok")
            elif cmd == "RCPT":
                addr = extract_addr(arg)
                user, _, dom = addr.partition("@")
                if mail_from is None:
                    self.send("503 5.5.1 need MAIL first")
                elif dom != ACCEPT_DOMAIN:
                    self.log("rcpt %s -> 550 relay" % addr)
                    self.send("550 5.7.1 relay denied")
                elif user == REJECT_USER:
                    self.log("rcpt %s -> 550 nouser" % addr)
                    self.send("550 5.1.1 no such user")
                else:
                    rcpts.append(addr)
                    self.log("rcpt %s -> 250" % addr)
                    self.send("250 2.1.5 recipient ok")
            elif cmd == "DATA":
                if not rcpts:
                    self.send("503 5.5.1 need RCPT first")
                    continue
                self.send("354 end with <CR><LF>.<CR><LF>")
                lines = []
                while True:
                    draw = self.rfile.readline()
                    if not draw:
                        return
                    dline = draw.decode(
                        "utf-8", "replace").rstrip("\r\n")
                    if dline == ".":
                        break
                    if dline.startswith("."):
                        dline = dline[1:]  # dot-unstuffing
                    lines.append(dline)
                blob = ("\n".join(lines) + "\n").encode("utf-8")
                names = []
                for dest in (outbox, maildir):
                    if dest is None:
                        continue
                    os.makedirs(dest, exist_ok=True)
                    name = next_name(dest)
                    with open(os.path.join(dest, name),
                              "wb") as f:
                        f.write(blob)
                    names.append("%s/%s" % (dest, name))
                self.log("data bytes=%d stored %s"
                         % (len(blob), " ".join(names)))
                self.send("250 2.0.0 queued")
                mail_from = None
                rcpts = []
            elif cmd == "RSET":
                mail_from = None
                rcpts = []
                self.send("250 2.0.0 reset ok")
            elif cmd == "NOOP":
                self.send("250 2.0.0 ok")
            elif cmd == "QUIT":
                self.send("221 2.0.0 bye")
                self.log("quit")
                return
            else:
                self.send("502 5.5.2 command not implemented")


class SmtpServer(socketserver.ThreadingTCPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, addr, maildir, outbox):
        self.maildir = maildir
        self.outbox = outbox
        self.lock = threading.Lock()
        super().__init__(addr, SmtpHandler)


def main(argv):
    maildir = None
    outbox = None
    port = DEFAULT_PORT
    if "--maildir" in argv:
        maildir = argv[argv.index("--maildir") + 1]
    if "--outbox" in argv:
        outbox = argv[argv.index("--outbox") + 1]
    if "--port" in argv:
        port = int(argv[argv.index("--port") + 1])
    srv = SmtpServer(("0.0.0.0", port), maildir, outbox)
    print("SMTP listening on %d maildir=%s outbox=%s"
          % (port, maildir, outbox), flush=True)
    srv.serve_forever()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
