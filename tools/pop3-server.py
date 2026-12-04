#!/usr/bin/env python3
"""pop3-server.py - a small standard POP3 server for MAIL-S1.

The Alex Phone OS mail app speaks real POP3 over the guest's
own TCP stack; this server is the test mailbox it talks to.
It is NOT connected to any real account: the account below is
a throwaway test box, created for this step and documented in
CHECKPOINT.md (MAIL-S1). A future real-account step replaces
the endpoint + credentials on the same protocol path.

Protocol surface (RFC 1939): USER / PASS / STAT / LIST /
RETR / DELE / RSET / NOOP / QUIT. Deletions are marked during
the session and applied to the maildir files at QUIT, exactly
like a real server. Messages live as plain .eml files
(001.eml, 002.eml, ...) in the maildir; their on-disk line
endings are LF, the wire format is CRLF with dot-stuffing,
as the RFC requires.

Seeds: three messages, generated deterministically by
seed_messages() so the ui-drive mail mode can import the very
same definitions and compare the guest's rendering byte for
byte:
  1. Chinese subject (RFC2047 =?UTF-8?B?= encoded word) and
     Chinese body;
  2. plain English;
  3. a long (>4 KB) multi-paragraph body containing a lone
     "." line and dot-leading lines (dot-stuffing exercise),
     with a =?UTF-8?Q?= encoded word in the subject.

Test hooks: POP3_DENY=1 in the environment makes PASS always
fail with -ERR (the guest must surface an honest auth error).

Usage:
  pop3-server.py --maildir DIR [--port 8110] [--seed]
  pop3-server.py --seed-only DIR
"""
import base64
import os
import socketserver
import sys
import threading

TEST_USER = "alex"
TEST_PASS = "phoneos-test"
DEFAULT_PORT = 8110


def _b64_word(text):
    return "=?UTF-8?B?%s?=" % base64.b64encode(
        text.encode("utf-8")).decode("ascii")


def _long_body():
    lines = []
    for i in range(1, 25):
        lines.append(
            "Paragraph %02d: the quick brown fox jumps over the "
            "lazy dog, then counts 0123456789." % i)
        lines.append(
            "第%02d段：这是长邮件正文的中文行，用来验证滚动与逐字回读。"
            % i)
        lines.append("")
    # dot-stuffing exercises in the middle of the body
    lines.insert(10, ".")
    lines.insert(20, ". a line that starts with a dot")
    lines.insert(30, ".. two leading dots")
    lines.append("End of the long message.")
    return "\n".join(lines) + "\n"


def seed_messages():
    """The three seed messages as dicts: raw header values,
    the decoded values a correct client must display, and the
    body in canonical LF form (what the guest must reproduce
    byte for byte after CRLF normalisation + dot-unstuffing).
    """
    return [
        {
            "from_raw": "%s <team@alex.local>" % _b64_word("测试组"),
            "from_decoded": "测试组 <team@alex.local>",
            "subject_raw": _b64_word("中文标题测试"),
            "subject_decoded": "中文标题测试",
            "date": "Mon, 01 Dec 2026 10:00:00 +0800",
            "body": ("你好：\n"
                     "这是一封中文测试邮件。\n"
                     "邮箱应用第一次说真 POP3，正文逐字对拍。\n"),
        },
        {
            "from_raw": "Alice Example <alice@example.com>",
            "from_decoded": "Alice Example <alice@example.com>",
            "subject_raw": "Weekly sync notes",
            "subject_decoded": "Weekly sync notes",
            "date": "Tue, 02 Dec 2026 09:30:00 +0800",
            "body": ("Hi Alex,\n"
                     "\n"
                     "The weekly sync moved to Friday 10:00.\n"
                     "Bring the test report and the build hashes.\n"
                     "\n"
                     "- Alice\n"),
        },
        {
            "from_raw": "Bob Long <bob@example.com>",
            "from_decoded": "Bob Long <bob@example.com>",
            "subject_raw": "=?UTF-8?Q?Long_read_=E6=B5=8B=E8=AF=95?= digest",
            "subject_decoded": "Long read 测试 digest",
            "date": "Wed, 03 Dec 2026 21:15:00 +0800",
            "body": _long_body(),
        },
    ]


def message_bytes(msg):
    head = ("From: %s\r\n"
            "To: %s@alex.local\r\n"
            "Subject: %s\r\n"
            "Date: %s\r\n"
            "MIME-Version: 1.0\r\n"
            "Content-Type: text/plain; charset=utf-8\r\n"
            "\r\n") % (msg["from_raw"], TEST_USER,
                       msg["subject_raw"], msg["date"])
    # on disk the file uses LF endings throughout; the wire
    # form (CRLF) is produced by the RETR path
    return (head.replace("\r\n", "\n") +
            msg["body"]).encode("utf-8")


def seed_maildir(maildir):
    os.makedirs(maildir, exist_ok=True)
    for old in os.listdir(maildir):
        if old.endswith(".eml"):
            os.unlink(os.path.join(maildir, old))
    names = []
    for i, msg in enumerate(seed_messages()):
        name = "%03d.eml" % (i + 1)
        with open(os.path.join(maildir, name), "wb") as f:
            f.write(message_bytes(msg))
        names.append(name)
    return names


class Mailbox:
    """A snapshot of the maildir taken at PASS time."""

    def __init__(self, maildir):
        self.maildir = maildir
        self.lock = threading.Lock()
        self.files = sorted(
            f for f in os.listdir(maildir) if f.endswith(".eml"))

    def read(self, idx):
        with open(os.path.join(self.maildir, self.files[idx]),
                  "rb") as f:
            return f.read()

    def apply_deletions(self, deleted):
        with self.lock:
            for idx in sorted(deleted, reverse=True):
                path = os.path.join(self.maildir, self.files[idx])
                if os.path.exists(path):
                    os.unlink(path)


class Pop3Handler(socketserver.StreamRequestHandler):
    def log(self, msg):
        sys.stdout.write("POP3 %s\n" % msg)
        sys.stdout.flush()

    def send(self, text):
        self.wfile.write(text.encode("utf-8") + b"\r\n")

    def handle(self):
        maildir = self.server.maildir
        deny = os.environ.get("POP3_DENY") == "1"
        user = None
        box = None
        deleted = set()
        self.send("+OK Alex POP3 test server ready")
        while True:
            raw = self.rfile.readline()
            if not raw:
                return
            line = raw.decode("utf-8", "replace").strip()
            parts = line.split(" ", 1)
            cmd = parts[0].upper() if parts and parts[0] else ""
            arg = parts[1] if len(parts) > 1 else ""
            self.log("cmd %s" % (cmd if cmd else "<empty>"))
            if cmd == "USER":
                user = arg
                self.send("+OK user accepted")
            elif cmd == "PASS":
                if (not deny and user == TEST_USER and
                        arg == TEST_PASS):
                    box = Mailbox(maildir)
                    self.send("+OK mailbox locked and ready")
                else:
                    self.send("-ERR authentication failed")
            elif box is None:
                self.send("-ERR not authenticated")
            elif cmd == "STAT":
                n, total = 0, 0
                for i in range(len(box.files)):
                    if i not in deleted:
                        n += 1
                        total += len(box.read(i))
                self.send("+OK %d %d" % (n, total))
            elif cmd == "LIST":
                if arg:
                    i = int(arg) - 1
                    if 0 <= i < len(box.files) and i not in deleted:
                        self.send("+OK %d %d" % (i + 1,
                                                 len(box.read(i))))
                    else:
                        self.send("-ERR no such message")
                else:
                    alive = [i for i in range(len(box.files))
                             if i not in deleted]
                    self.send("+OK %d messages" % len(alive))
                    for i in alive:
                        self.wfile.write(
                            ("%d %d\r\n" % (i + 1,
                                            len(box.read(i))))
                            .encode("utf-8"))
                    self.wfile.write(b".\r\n")
            elif cmd == "RETR":
                i = int(arg) - 1 if arg else -1
                if not (0 <= i < len(box.files)) or i in deleted:
                    self.send("-ERR no such message")
                else:
                    data = box.read(i)
                    lines = data.decode("utf-8").split("\n")
                    if lines and lines[-1] == "":
                        lines.pop()
                    wire = sum(len(l.encode("utf-8")) + 2
                               for l in lines)
                    self.send("+OK %d octets" % wire)
                    for l in lines:
                        if l.startswith("."):
                            l = "." + l
                        self.wfile.write(
                            l.encode("utf-8") + b"\r\n")
                    self.wfile.write(b".\r\n")
            elif cmd == "DELE":
                i = int(arg) - 1 if arg else -1
                if 0 <= i < len(box.files) and i not in deleted:
                    deleted.add(i)
                    self.send("+OK message %d deleted" % (i + 1))
                else:
                    self.send("-ERR no such message")
            elif cmd == "RSET":
                deleted.clear()
                self.send("+OK deletions reset")
            elif cmd == "NOOP":
                self.send("+OK")
            elif cmd == "QUIT":
                if box is not None:
                    box.apply_deletions(deleted)
                self.send("+OK bye")
                self.log("quit deleted=%d" % len(deleted))
                return
            else:
                self.send("-ERR unknown command")


class Pop3Server(socketserver.ThreadingTCPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, addr, maildir):
        self.maildir = maildir
        super().__init__(addr, Pop3Handler)


def main(argv):
    if "--seed-only" in argv:
        maildir = argv[argv.index("--seed-only") + 1]
        names = seed_maildir(maildir)
        print("seeded %s: %s" % (maildir, " ".join(names)))
        return 0
    maildir = "."
    port = DEFAULT_PORT
    if "--maildir" in argv:
        maildir = argv[argv.index("--maildir") + 1]
    if "--port" in argv:
        port = int(argv[argv.index("--port") + 1])
    if "--seed" in argv:
        seed_maildir(maildir)
    srv = Pop3Server(("0.0.0.0", port), maildir)
    print("POP3 listening on %d maildir=%s" % (port, maildir),
          flush=True)
    srv.serve_forever()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
