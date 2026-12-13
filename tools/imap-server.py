#!/usr/bin/env python3
"""imap-server.py - a small standard IMAP4rev1 server for MAIL-S4.

The Alex Phone OS mail app speaks real IMAP over the guest's own
TCP stack; this server is the test mailbox it talks to. It is NOT
connected to any real account: the account below is the same
throwaway test box as tools/pop3-server.py (MAIL-S1), and a
future real-account step replaces the endpoint + credentials on
the same protocol path.

Layout: --root DIR holds one subdirectory per folder (INBOX,
Archive, Sent, ...) with plain .eml files (LF endings on disk,
CRLF on the wire). Per-folder message state - UID assignment and
flags (\\Seen, \\Deleted, ...) - persists in <root>/imap-state.json
so flag write-back (STORE) and EXPUNGE are verifiable host-side
across sessions and server restarts. Files that appear in a
folder directory without state (e.g. an SMTP delivery into
INBOX) are adopted on the next SELECT with a fresh UID and no
flags, like a real server noticing new mail.

Protocol surface (RFC 3501 subset): CAPABILITY, STARTTLS (on the
plain listener), LOGIN, LIST, SELECT, EXAMINE, SEARCH (ALL /
SEEN / UNSEEN), FETCH (UID / FLAGS / ENVELOPE / BODY[] /
BODY.PEEK[] / RFC822), STORE (+FLAGS / -FLAGS / FLAGS, .SILENT
forms), EXPUNGE, CLOSE, NOOP, LOGOUT, plus the UID variants of
FETCH / STORE / SEARCH. BODY[] sets \\Seen, BODY.PEEK[] does not,
exactly as the RFC requires. ENVELOPE is generated from the
message headers (date, subject, from, sender, reply-to, to, cc,
bcc, in-reply-to, message-id) with NIL for absent fields.

Listeners: --port (plaintext + STARTTLS upgrade) and --tls-port
(implicit TLS), either may be 0 to disable. TLS uses the MAIL-S2
fixture certificate (state/mail-s2/mail.crt, see
tools/gen-mail-cert.py).

Seeds: seed_root() builds a deterministic three-folder box so the
ui-drive mail4 mode can import the same definitions and compare
the guest's rendering byte for byte:
  INBOX   the three MAIL-S1 seed messages (msg 1 \\Seen, msgs 2-3
          unseen), msg 2 carrying To+Cc headers for reply-all;
  Archive one older message (\\Seen);
  Sent    one sent message (\\Seen).

Test hook: IMAP_DENY=1 makes LOGIN always fail with NO.
The session log records command names and outcomes only - never
the LOGIN arguments (no password, in any form).

Usage:
  imap-server.py --root DIR [--port 8143] [--tls-port 8993]
                 [--cert CRT --key KEY] [--seed]
  imap-server.py --seed-only DIR
"""
import email
import email.policy
import email.utils
import importlib.util
import json
import os
import socketserver
import ssl
import sys
import threading

TEST_USER = "alex"
TEST_PASS = "phoneos-test"
DEFAULT_PORT = 8143
DEFAULT_TLS_PORT = 8993
HERE = os.path.dirname(os.path.abspath(__file__))


def _load_pop3():
    spec = importlib.util.spec_from_file_location(
        "pop3_server", os.path.join(HERE, "pop3-server.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def seed_folders():
    """The deterministic seed box: folder -> list of dicts with
    the raw .eml bytes (LF form), initial flags and the decoded
    header values a correct client must display."""
    pop3 = _load_pop3()
    seeds = pop3.seed_messages()
    inbox = []
    for i, s in enumerate(seeds):
        raw = pop3.message_bytes(s)
        if i == 1:
            # msg 2 gets a Cc so reply-all has something to
            # keep, and its sender moves into the test domain
            # so a reply-all actually delivers (the SMTP
            # fixture accepts *@alex.local only)
            raw = raw.replace(
                b"To: alex@alex.local\n",
                b"To: alex@alex.local, carol@alex.local\n"
                b"Cc: dave@alex.local\n", 1)
            raw = raw.replace(b"alice@example.com",
                              b"alice@alex.local", 1)
        inbox.append({
            "raw": raw,
            "flags": ["\\Seen"] if i == 0 else [],
            "from_decoded": (s["from_decoded"].replace(
                "alice@example.com", "alice@alex.local")
                if i == 1 else s["from_decoded"]),
            "subject_decoded": s["subject_decoded"],
            "date": s["date"],
            "body": s["body"],
        })
    archive_raw = (
        "From: Archive Bot <bot@alex.local>\n"
        "To: alex@alex.local\n"
        "Subject: Old report archived\n"
        "Date: Fri, 28 Nov 2026 08:00:00 +0800\n"
        "MIME-Version: 1.0\n"
        "Content-Type: text/plain; charset=utf-8\n"
        "\n"
        "This message lives in the Archive folder.\n"
        "Folder switching must find it here, not in INBOX.\n"
    ).encode("utf-8")
    sent_raw = (
        "From: alex@alex.local\n"
        "To: alice@example.com\n"
        "Subject: Sent copy example\n"
        "Date: Sat, 29 Nov 2026 09:00:00 +0800\n"
        "MIME-Version: 1.0\n"
        "Content-Type: text/plain; charset=utf-8\n"
        "\n"
        "A copy kept in the Sent folder.\n"
    ).encode("utf-8")
    return {
        "INBOX": inbox,
        "Archive": [{
            "raw": archive_raw, "flags": ["\\Seen"],
            "from_decoded": "Archive Bot <bot@alex.local>",
            "subject_decoded": "Old report archived",
            "date": "Fri, 28 Nov 2026 08:00:00 +0800",
            "body": ("This message lives in the Archive "
                     "folder.\nFolder switching must find it "
                     "here, not in INBOX.\n"),
        }],
        "Sent": [{
            "raw": sent_raw, "flags": ["\\Seen"],
            "from_decoded": "alex@alex.local",
            "subject_decoded": "Sent copy example",
            "date": "Sat, 29 Nov 2026 09:00:00 +0800",
            "body": "A copy kept in the Sent folder.\n",
        }],
    }


def seed_root(root):
    """(Re)build the seed box under root; returns folder names."""
    os.makedirs(root, exist_ok=True)
    state = {}
    for folder, msgs in seed_folders().items():
        fdir = os.path.join(root, folder)
        os.makedirs(fdir, exist_ok=True)
        for old in os.listdir(fdir):
            if old.endswith(".eml"):
                os.unlink(os.path.join(fdir, old))
        fstate = {"uidvalidity": 20261213, "uidnext": 1,
                  "msgs": {}}
        for i, m in enumerate(msgs):
            name = "%03d.eml" % (i + 1)
            with open(os.path.join(fdir, name), "wb") as f:
                f.write(m["raw"])
            fstate["msgs"][name] = {
                "uid": fstate["uidnext"],
                "flags": list(m["flags"])}
            fstate["uidnext"] += 1
        state[folder] = fstate
    with open(os.path.join(root, "imap-state.json"), "w") as f:
        json.dump(state, f, indent=1, sort_keys=True)
    return sorted(state)


class Store:
    """Folder/message state with disk persistence. One lock for
    the whole store: the fixture is small and correctness (flag
    write-back visible to the next session) beats concurrency."""

    def __init__(self, root):
        self.root = root
        self.lock = threading.Lock()
        self.state_path = os.path.join(root, "imap-state.json")
        if os.path.exists(self.state_path):
            with open(self.state_path) as f:
                self.state = json.load(f)
        else:
            self.state = {}
        # adopt any folder directories already on disk
        if os.path.isdir(root):
            for name in sorted(os.listdir(root)):
                if os.path.isdir(os.path.join(root, name)):
                    self._folder_state(name)
        self._save()

    def _folder_state(self, folder):
        fs = self.state.get(folder)
        if fs is None:
            fs = {"uidvalidity": 20261213, "uidnext": 1,
                  "msgs": {}}
            self.state[folder] = fs
        return fs

    def _save(self):
        tmp = self.state_path + ".tmp"
        with open(tmp, "w") as f:
            json.dump(self.state, f, indent=1, sort_keys=True)
        os.replace(tmp, self.state_path)

    def folders(self):
        with self.lock:
            names = [n for n in sorted(os.listdir(self.root))
                     if os.path.isdir(os.path.join(self.root, n))]
            for n in names:
                self._folder_state(n)
            return names

    def snapshot(self, folder):
        """[(name, uid, flags)] in seq order; adopts new files,
        drops state for vanished ones. Caller holds no lock."""
        with self.lock:
            fs = self._folder_state(folder)
            fdir = os.path.join(self.root, folder)
            files = sorted(f for f in os.listdir(fdir)
                           if f.endswith(".eml"))
            changed = False
            for name in files:
                if name not in fs["msgs"]:
                    fs["msgs"][name] = {
                        "uid": fs["uidnext"], "flags": []}
                    fs["uidnext"] += 1
                    changed = True
            for name in list(fs["msgs"]):
                if name not in files:
                    del fs["msgs"][name]
                    changed = True
            if changed:
                self._save()
            return fs, [(name, fs["msgs"][name]["uid"],
                         list(fs["msgs"][name]["flags"]))
                        for name in files]

    def read(self, folder, name):
        with open(os.path.join(self.root, folder, name),
                  "rb") as f:
            return f.read()

    def set_flags(self, folder, name, add, remove):
        with self.lock:
            fs = self._folder_state(folder)
            ent = fs["msgs"].get(name)
            if ent is None:
                return None
            flags = ent["flags"]
            for fl in add:
                if fl not in flags:
                    flags.append(fl)
            for fl in remove:
                if fl in flags:
                    flags.remove(fl)
            self._save()
            return list(flags)

    def replace_flags(self, folder, name, flags):
        with self.lock:
            fs = self._folder_state(folder)
            ent = fs["msgs"].get(name)
            if ent is None:
                return None
            ent["flags"] = list(flags)
            self._save()
            return list(flags)

    def expunge(self, folder):
        """Remove \\Deleted messages; returns the seq numbers
        expunged, in the order the untagged responses must be
        sent (each removal renumbers the rest)."""
        with self.lock:
            fs = self._folder_state(folder)
            fdir = os.path.join(self.root, folder)
            files = sorted(f for f in os.listdir(fdir)
                           if f.endswith(".eml"))
            gone = []
            seq = 1
            for name in files:
                ent = fs["msgs"].get(name, {})
                if "\\Deleted" in ent.get("flags", []):
                    os.unlink(os.path.join(fdir, name))
                    fs["msgs"].pop(name, None)
                    gone.append(seq)
                    # seq stays: the next message slides down
                else:
                    seq += 1
            if gone:
                self._save()
            return gone


def _q(text):
    """IMAP quoted string."""
    return '"' + text.replace("\\", "\\\\").replace(
        '"', '\\"') + '"'


def _addr_list(header_value):
    if not header_value:
        return "NIL"
    pairs = email.utils.getaddresses([header_value])
    if not pairs:
        return "NIL"
    out = []
    for name, addr in pairs:
        user, _, host = addr.partition("@")
        out.append("(%s NIL %s %s)" % (
            _q(name) if name else "NIL",
            _q(user) if user else "NIL",
            _q(host) if host else "NIL"))
    return "(" + "".join(out) + ")"


def envelope_of(raw):
    msg = email.message_from_bytes(
        raw, policy=email.policy.compat32)

    def hdr(name):
        v = msg.get(name)
        return _q(" ".join(str(v).split())) if v else "NIL"

    return "(%s %s %s %s %s %s %s %s %s %s)" % (
        hdr("Date"), hdr("Subject"),
        _addr_list(msg.get("From")),
        _addr_list(msg.get("Sender") or msg.get("From")),
        _addr_list(msg.get("Reply-To") or msg.get("From")),
        _addr_list(msg.get("To")),
        _addr_list(msg.get("Cc")),
        _addr_list(msg.get("Bcc")),
        hdr("In-Reply-To"), hdr("Message-ID"))


def _parse_args(text):
    """Split an IMAP command tail into atoms / quoted strings /
    parenthesised groups (kept as raw inner text)."""
    out = []
    i, n = 0, len(text)
    while i < n:
        while i < n and text[i] == " ":
            i += 1
        if i >= n:
            break
        if text[i] == '"':
            j = i + 1
            buf = []
            while j < n and text[j] != '"':
                if text[j] == "\\" and j + 1 < n:
                    j += 1
                buf.append(text[j])
                j += 1
            out.append("".join(buf))
            i = j + 1
        elif text[i] == "(":
            depth = 0
            j = i
            while j < n:
                if text[j] == "(":
                    depth += 1
                elif text[j] == ")":
                    depth -= 1
                    if depth == 0:
                        break
                j += 1
            out.append(text[i:j + 1])
            i = j + 1
        else:
            j = i
            while j < n and text[j] != " ":
                j += 1
            out.append(text[i:j])
            i = j
    return out


class LineIO:
    """Buffered line I/O over a socket that can be wrapped in
    TLS mid-session (STARTTLS)."""

    def __init__(self, sock):
        self.sock = sock
        self.buf = b""

    def readline(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(65536)
            if not chunk:
                if self.buf:
                    line, self.buf = self.buf, b""
                    return line
                return b""
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return line + b"\n"

    def send(self, text):
        self.sock.sendall(text.encode("utf-8") + b"\r\n")

    def send_raw(self, data):
        self.sock.sendall(data)

    def wrap(self, ctx):
        self.sock = ctx.wrap_socket(self.sock, server_side=True)
        self.buf = b""


CAPS_PLAIN = "IMAP4rev1 STARTTLS AUTH=PLAIN"
CAPS_TLS = "IMAP4rev1 AUTH=PLAIN"


class Session:
    def __init__(self, io, store, ctx, tls):
        self.io = io
        self.store = store
        self.ctx = ctx
        self.tls = tls
        self.user = None
        self.folder = None
        self.readonly = False

    def log(self, msg):
        sys.stdout.write("IMAP %s\n" % msg)
        sys.stdout.flush()

    def caps(self):
        return CAPS_TLS if self.tls else CAPS_PLAIN

    def run(self):
        self.io.send("* OK [CAPABILITY %s] Alex IMAP test "
                     "server ready" % self.caps())
        while True:
            raw = self.io.readline()
            if not raw:
                return
            line = raw.decode("utf-8", "replace").strip()
            if not line:
                continue
            parts = line.split(" ", 2)
            tag = parts[0]
            cmd = parts[1].upper() if len(parts) > 1 else ""
            rest = parts[2] if len(parts) > 2 else ""
            # never log the LOGIN arguments (password)
            self.log("cmd %s" % (cmd if cmd else "<empty>"))
            if cmd == "CAPABILITY":
                self.io.send("* CAPABILITY %s" % self.caps())
                self.io.send("%s OK capability completed" % tag)
            elif cmd == "STARTTLS":
                if self.tls or self.ctx is None:
                    self.io.send("%s BAD TLS not available" % tag)
                    continue
                self.io.send("%s OK begin TLS negotiation" % tag)
                try:
                    self.io.wrap(self.ctx)
                except (ssl.SSLError, ConnectionError, OSError):
                    self.log("starttls failed")
                    return
                self.tls = True
                self.user = None
                self.folder = None
                self.log("starttls ok")
            elif cmd == "LOGIN":
                args = _parse_args(rest)
                deny = os.environ.get("IMAP_DENY") == "1"
                if (not deny and len(args) >= 2 and
                        args[0] == TEST_USER and
                        args[1] == TEST_PASS):
                    self.user = args[0]
                    self.log("login %s -> ok" % args[0])
                    self.io.send(
                        "%s OK [CAPABILITY %s] login completed"
                        % (tag, self.caps()))
                else:
                    self.log("login -> NO")
                    self.io.send(
                        "%s NO [AUTHENTICATIONFAILED] "
                        "invalid credentials" % tag)
            elif cmd == "LOGOUT":
                self.io.send("* BYE logging out")
                self.io.send("%s OK logout completed" % tag)
                self.log("logout")
                return
            elif cmd == "NOOP":
                self.io.send("%s OK noop completed" % tag)
            elif self.user is None:
                self.io.send("%s NO not authenticated" % tag)
            elif cmd == "LIST":
                args = _parse_args(rest)
                pattern = args[1] if len(args) > 1 else "*"
                for name in self.store.folders():
                    if pattern in ("*", "%", name):
                        self.io.send(
                            '* LIST (\\HasNoChildren) "/" %s'
                            % _q(name))
                self.io.send("%s OK list completed" % tag)
            elif cmd in ("SELECT", "EXAMINE"):
                args = _parse_args(rest)
                folder = args[0] if args else ""
                # INBOX is case-insensitive per RFC
                match = None
                for name in self.store.folders():
                    if name.lower() == folder.lower():
                        match = name
                if match is None:
                    self.io.send("%s NO no such folder" % tag)
                    continue
                self.folder = match
                self.readonly = cmd == "EXAMINE"
                fs, msgs = self.store.snapshot(match)
                unseen = sum(1 for _, _, fl in msgs
                             if "\\Seen" not in fl)
                self.io.send("* %d EXISTS" % len(msgs))
                self.io.send("* 0 RECENT")
                self.io.send("* OK [UNSEEN %d] unseen count"
                             % unseen)
                self.io.send("* OK [UIDVALIDITY %d] uids valid"
                             % fs["uidvalidity"])
                self.io.send("* OK [UIDNEXT %d] next uid"
                             % fs["uidnext"])
                self.io.send("* FLAGS (\\Seen \\Deleted "
                             "\\Flagged \\Answered \\Draft)")
                self.io.send(
                    "%s OK [%s] %s completed" % (
                        tag,
                        "READ-ONLY" if self.readonly
                        else "READ-WRITE",
                        cmd.lower()))
                self.log("select folder=%s exists=%d unseen=%d"
                         % (match, len(msgs), unseen))
            elif cmd == "CLOSE":
                if self.folder and not self.readonly:
                    gone = self.store.expunge(self.folder)
                    if gone:
                        self.log("close expunged %s" % gone)
                self.folder = None
                self.io.send("%s OK close completed" % tag)
            elif cmd == "EXPUNGE":
                if not self.folder:
                    self.io.send("%s NO no folder selected" % tag)
                    continue
                gone = self.store.expunge(self.folder)
                for seq in gone:
                    self.io.send("* %d EXPUNGE" % seq)
                self.io.send("%s OK expunge completed" % tag)
                self.log("expunge folder=%s gone=%s"
                         % (self.folder, gone))
            elif cmd in ("SEARCH", "FETCH", "STORE"):
                self._mailbox_cmd(tag, cmd, rest, uid=False)
            elif cmd == "UID":
                sub = rest.split(" ", 1)
                subcmd = sub[0].upper() if sub else ""
                subrest = sub[1] if len(sub) > 1 else ""
                if subcmd in ("SEARCH", "FETCH", "STORE"):
                    self._mailbox_cmd(tag, subcmd, subrest,
                                      uid=True)
                else:
                    self.io.send("%s BAD unknown UID command"
                                 % tag)
            else:
                self.io.send("%s BAD unknown command" % tag)

    def _resolve(self, spec, msgs, uid):
        """seq-set / uid-set -> [indices into msgs]."""
        out = []
        for part in spec.split(","):
            if ":" in part:
                a, _, b = part.partition(":")
                lo = self._num(a, msgs, uid)
                hi = self._num(b, msgs, uid)
                if lo is None or hi is None:
                    continue
                if lo > hi:
                    lo, hi = hi, lo
                cand = range(lo, hi + 1)
            else:
                v = self._num(part, msgs, uid)
                cand = [v] if v is not None else []
            for v in cand:
                for i, (_, muid, _) in enumerate(msgs):
                    key = muid if uid else i + 1
                    if key == v and i not in out:
                        out.append(i)
        return sorted(out)

    def _num(self, tok, msgs, uid):
        if tok == "*":
            if not msgs:
                return None
            return msgs[-1][1] if uid else len(msgs)
        try:
            return int(tok)
        except ValueError:
            return None

    def _mailbox_cmd(self, tag, cmd, rest, uid):
        if not self.folder:
            self.io.send("%s NO no folder selected" % tag)
            return
        fs, msgs = self.store.snapshot(self.folder)
        if cmd == "SEARCH":
            crit = rest.upper()
            hits = []
            for i, (_, muid, flags) in enumerate(msgs):
                if "UNSEEN" in crit and "\\Seen" in flags:
                    continue
                if ("SEEN" in crit and "UNSEEN" not in crit
                        and "\\Seen" not in flags):
                    continue
                hits.append(str(muid if uid else i + 1))
            self.io.send("* SEARCH" +
                         (" " + " ".join(hits) if hits else ""))
            self.io.send("%s OK search completed" % tag)
            self.log("search folder=%s crit=%s hits=%s"
                     % (self.folder, crit.strip(),
                        ",".join(hits)))
            return
        args = _parse_args(rest)
        if len(args) < 2:
            self.io.send("%s BAD malformed %s" % (tag, cmd))
            return
        idxs = self._resolve(args[0], msgs, uid)
        if cmd == "FETCH":
            items = args[1].strip()
            if items.startswith("("):
                items = items[1:-1]
            want = [w.upper() for w in
                    items.replace("BODY.PEEK[]", "BODYPEEK")
                    .replace("BODY[]", "BODYFULL")
                    .split()]
            for i in idxs:
                name, muid, flags = msgs[i]
                raw = self.store.read(self.folder, name)
                wire = raw.replace(b"\n", b"\r\n")
                fields = []
                literal = None
                for w in want:
                    if w == "UID":
                        fields.append("UID %d" % muid)
                    elif w == "FLAGS":
                        fields.append("FLAGS (%s)"
                                      % " ".join(flags))
                    elif w == "ENVELOPE":
                        fields.append("ENVELOPE %s"
                                      % envelope_of(raw))
                    elif w in ("BODYFULL", "RFC822"):
                        fields.append("BODY[] {%d}" % len(wire))
                        literal = wire
                        if "\\Seen" not in flags:
                            flags = self.store.set_flags(
                                self.folder, name,
                                ["\\Seen"], []) or flags
                    elif w == "BODYPEEK":
                        fields.append("BODY[] {%d}" % len(wire))
                        literal = wire
                    elif w == "RFC822.SIZE":
                        fields.append("RFC822.SIZE %d"
                                      % len(wire))
                head = "* %d FETCH (%s" % (i + 1,
                                           " ".join(fields))
                if literal is not None:
                    self.io.send(head)
                    self.io.send_raw(literal)
                    self.io.send(")")
                else:
                    self.io.send(head + ")")
            self.io.send("%s OK fetch completed" % tag)
            self.log("fetch folder=%s seqs=%s items=%s"
                     % (self.folder,
                        ",".join(str(i + 1) for i in idxs),
                        items))
            return
        # STORE
        mode = args[1].upper()
        silent = mode.endswith(".SILENT")
        mode = mode.replace(".SILENT", "")
        flaglist = []
        if len(args) > 2:
            inner = args[2].strip()
            if inner.startswith("("):
                inner = inner[1:-1]
            flaglist = inner.split()
        for i in idxs:
            name, muid, flags = msgs[i]
            if mode == "+FLAGS":
                new = self.store.set_flags(
                    self.folder, name, flaglist, [])
            elif mode == "-FLAGS":
                new = self.store.set_flags(
                    self.folder, name, [], flaglist)
            else:
                new = self.store.replace_flags(
                    self.folder, name, flaglist)
            if new is None:
                new = flags
            if not silent:
                self.io.send("* %d FETCH (FLAGS (%s))"
                             % (i + 1, " ".join(new)))
            self.log("store folder=%s seq=%d uid=%d mode=%s "
                     "flags=%s" % (self.folder, i + 1, muid,
                                   mode, ",".join(new)))
        self.io.send("%s OK store completed" % tag)


class Handler(socketserver.BaseRequestHandler):
    def handle(self):
        io = LineIO(self.request)
        tls = self.server.implicit_tls
        if tls:
            try:
                io.wrap(self.server.ctx)
            except (ssl.SSLError, ConnectionError, OSError):
                return
        try:
            Session(io, self.server.store, self.server.ctx,
                    tls).run()
        except (ConnectionError, OSError):
            pass


class Server(socketserver.ThreadingTCPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, addr, store, ctx, implicit_tls):
        self.store = store
        self.ctx = ctx
        self.implicit_tls = implicit_tls
        super().__init__(addr, Handler)


def main(argv):
    if "--seed-only" in argv:
        root = argv[argv.index("--seed-only") + 1]
        names = seed_root(root)
        print("seeded %s: %s" % (root, " ".join(names)))
        return 0

    def opt(name, default=None):
        if name in argv:
            return argv[argv.index(name) + 1]
        return default

    root = opt("--root", ".")
    port = int(opt("--port", str(DEFAULT_PORT)))
    tls_port = int(opt("--tls-port", str(DEFAULT_TLS_PORT)))
    if "--seed" in argv:
        seed_root(root)
    os.makedirs(root, exist_ok=True)
    store = Store(root)
    cert = opt("--cert", os.path.join(
        HERE, "..", "state", "mail-s2", "mail.crt"))
    key = opt("--key", os.path.join(
        HERE, "..", "state", "mail-s2", "mail.key"))
    ctx = None
    if os.path.exists(cert) and os.path.exists(key):
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.minimum_version = ssl.TLSVersion.TLSv1_2
        ctx.load_cert_chain(cert, key)
    servers = []
    if port:
        servers.append(Server(("0.0.0.0", port), store, ctx,
                              False))
        print("IMAP listening on %d root=%s" % (port, root),
              flush=True)
    if tls_port and ctx is not None:
        servers.append(Server(("0.0.0.0", tls_port), store, ctx,
                              True))
        print("IMAPS listening on %d root=%s" % (tls_port, root),
              flush=True)
    if not servers:
        print("no listeners", file=sys.stderr)
        return 1
    for srv in servers[1:]:
        threading.Thread(target=srv.serve_forever,
                         daemon=True).start()
    servers[0].serve_forever()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
