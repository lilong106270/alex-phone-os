#!/usr/bin/env python3
"""apkg_phone — Alex Phone OS package tool (P6-S1).

Implements the phone profile of the Alex OS .apkg format, frozen in
~/workspace/alex-phone-os/PACKAGE-FORMAT.md. The container is byte-
compatible with the desktop developer-platform v1 format (APKG1, see
longos-419 tools/sdk/alexos-pack + API.md sections 7-8): the same
package bytes are produced for the same app directory, and the same
INDEX.TXT line and Ed25519 signing scheme are used. The phone
profile adds manifest target fields (target/arch/minapi/screen)
that the desktop registry ignores and this tool enforces.

  apkg_phone.py pack <appdir> [-o out.apkg] [--repo DIR] [--sign KEY.pem]
  apkg_phone.py verify <pkg.apkg> [--index INDEX.TXT] [--pubkey PUB.pem]

Validation mirrors the desktop guest rules (loud errors, exit 2):
manifest parses, name [A-Za-z0-9-_]{1,23} equals the directory name
case-insensitively and is a legal pkg name [a-z0-9-_]{1,31}, entry
present and covered by the package, loader native/lx if present,
at most 128 files, package at most 16 MiB, guest paths at most 159
chars without whitespace, no duplicate paths. Phone rules on top:
target must be "phone", arch must be "arm64", minapi (if present)
a positive integer, screen (if present) of the form <w>x<h>.
"""
import hashlib
import os
import re
import subprocess
import sys
import tempfile

PKG_MAX_FILES = 128
PKG_DL_CAP = 16 * 1024 * 1024
PKG_PATH_MAX = 159
PHONE_API = 1

NAME_RE = re.compile(r"^[A-Za-z0-9_-]{1,23}$")
PKG_NAME_RE = re.compile(r"^[a-z0-9_-]{1,31}$")
SCREEN_RE = re.compile(r"^[1-9][0-9]*x[1-9][0-9]*$")

KNOWN_KEYS = {"name", "title", "entry", "icon", "version",
              "category", "loader", "caps",
              "target", "arch", "minapi", "screen"}


def die(msg):
    sys.stderr.write("apkg_phone: error: %s\n" % msg)
    sys.exit(2)


def sha(b):
    return hashlib.sha256(b).hexdigest()


def parse_manifest(text):
    """Mirror desktop appreg.c/alexos-pack parse rules."""
    kv = {}
    for raw in text.split("\n"):
        line = raw.rstrip("\r \t")
        stripped = line.lstrip(" \t")
        if not stripped or stripped.startswith("#"):
            continue
        if "=" not in stripped:
            return None, "line without '=': %r" % raw
        key, _, val = stripped.partition("=")
        key = key.rstrip(" \t")
        val = val.lstrip(" \t")
        if len(key) >= 16:
            return None, "key too long: %r" % key
        kv[key] = val
    return kv, None


def check_manifest(kv, dirname, phone):
    """Shared desktop rules; phone=True adds the phone target rules."""
    for k in kv:
        if k not in KNOWN_KEYS:
            sys.stderr.write("apkg_phone: note: unknown manifest key "
                             "%r (registries will ignore it)\n" % k)
    name = kv.get("name", "")
    if not name:
        die("manifest: missing name")
    if not NAME_RE.match(name):
        die("manifest: bad name %r (want [A-Za-z0-9-_]{1,23})" % name)
    if dirname is not None and name.lower() != dirname.lower():
        die("manifest name %r != directory name %r" % (name, dirname))
    if not PKG_NAME_RE.match(name):
        die("name %r is not a legal pkg name ([a-z0-9-_]{1,31})" % name)
    loader = kv.get("loader", "")
    if loader and loader not in ("native", "lx"):
        die("manifest: bad loader %r (want 'native' or 'lx')" % loader)
    if not kv.get("entry", ""):
        die("manifest: missing entry")
    if phone:
        if kv.get("target", "") != "phone":
            die("manifest: target must be 'phone' for a phone package "
                "(got %r)" % kv.get("target", ""))
        if kv.get("arch", "") != "arm64":
            die("manifest: arch must be 'arm64' for target=phone "
                "(got %r)" % kv.get("arch", ""))
        minapi = kv.get("minapi", "")
        if minapi:
            if not minapi.isdigit() or int(minapi) < 1:
                die("manifest: minapi must be a positive integer "
                    "(got %r)" % minapi)
            if int(minapi) > PHONE_API:
                die("manifest: minapi %s exceeds this platform's "
                    "API %d" % (minapi, PHONE_API))
        screen = kv.get("screen", "")
        if screen and not SCREEN_RE.match(screen):
            die("manifest: screen must be <w>x<h> (got %r)" % screen)
    return name


def cmd_pack(argv):
    appdir = None
    out = None
    repo = None
    signkey = None
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == "-o" and i + 1 < len(argv):
            out = argv[i + 1]; i += 2
        elif a == "--repo" and i + 1 < len(argv):
            repo = argv[i + 1]; i += 2
        elif a == "--sign" and i + 1 < len(argv):
            signkey = argv[i + 1]; i += 2
        elif a.startswith("-"):
            die("unknown option %r" % a)
        elif appdir is None:
            appdir = a; i += 1
        else:
            die("unexpected extra argument %r" % a)
    if appdir is None:
        die("missing <appdir>")
    appdir = appdir.rstrip("/")
    if not os.path.isdir(appdir):
        die("%s is not a directory" % appdir)
    dirname = os.path.basename(appdir)
    mf_path = os.path.join(appdir, "MANIFEST.TXT")
    if not os.path.isfile(mf_path):
        die("%s has no MANIFEST.TXT" % appdir)
    with open(mf_path, "r", encoding="utf-8", errors="replace") as fh:
        kv, err = parse_manifest(fh.read())
    if err:
        die("%s: bad manifest: %s" % (mf_path, err))
    name = check_manifest(kv, dirname, phone=True)
    entry = kv["entry"]
    if entry.startswith("/"):
        die("phone packages v1 require a relative entry inside the "
            "app directory (got %r)" % entry)

    files = []
    seen = {}
    for root, dirs, fnames in os.walk(appdir):
        dirs.sort()
        for fn in sorted(fnames):
            hp = os.path.join(root, fn)
            rel = os.path.relpath(hp, appdir).replace(os.sep, "/")
            gp = "/APPS/%s/%s" % (name, rel)
            files.append((gp, hp))
    for gp, hp in files:
        if len(gp) > PKG_PATH_MAX:
            die("guest path too long (%d > %d): %s"
                % (len(gp), PKG_PATH_MAX, gp))
        if any(c in gp for c in " \t\r\n"):
            die("guest path contains whitespace: %s" % gp)
        if gp in seen:
            die("duplicate guest path: %s" % gp)
        seen[gp] = hp
    if len(files) > PKG_MAX_FILES:
        die("too many files: %d > %d" % (len(files), PKG_MAX_FILES))
    if not files:
        die("nothing to pack")
    if "/APPS/%s/%s" % (name, entry) not in seen:
        die("entry %r not found in the app directory" % entry)

    blobs = []
    hdr = b"APKG1\n"
    total = 0
    for gp, hp in files:
        with open(hp, "rb") as fh:
            data = fh.read()
        blobs.append(data)
        total += len(data)
        hdr += ("file %s %d %s\n" % (gp, len(data), sha(data))).encode()
    hdr += b"DATA\n"
    pkg = hdr + b"".join(blobs)
    if len(pkg) > PKG_DL_CAP:
        die("package too large: %d bytes > %d" % (len(pkg), PKG_DL_CAP))

    sighex = None
    if signkey:
        if not os.path.isfile(signkey):
            die("--sign key not found: %s" % signkey)
        with tempfile.NamedTemporaryFile(delete=False) as tf:
            tf.write(pkg)
            tmpf = tf.name
        try:
            sig = subprocess.run(
                ["openssl", "pkeyutl", "-sign", "-inkey", signkey,
                 "-rawin", "-in", tmpf],
                capture_output=True, check=True).stdout
        finally:
            os.unlink(tmpf)
        if len(sig) != 64:
            die("signing produced %d bytes, expected 64" % len(sig))
        sighex = sig.hex()

    ver = kv.get("version") or "1.0"
    fname = "%s.apkg" % name
    if repo:
        os.makedirs(repo, exist_ok=True)
        out = os.path.join(repo, fname)
    elif out is None:
        out = fname
    with open(out, "wb") as fh:
        fh.write(pkg)
    print("apkg_phone: %s: %d files, %d bytes, sha256 %s"
          % (out, len(files), len(pkg), sha(pkg)))
    if sighex:
        print("apkg_phone: signature %s" % sighex)

    if repo:
        idx_path = os.path.join(repo, "INDEX.TXT")
        lines = []
        if os.path.exists(idx_path):
            with open(idx_path, "r", encoding="utf-8",
                      errors="replace") as fh:
                lines = [ln.rstrip("\n") for ln in fh if ln.strip()]
        newline = "pkg %s %s %s %d %s" % (name, ver, fname,
                                          len(pkg), sha(pkg))
        if sighex:
            newline += " " + sighex
        lines = [ln for ln in lines
                 if not (ln.startswith("pkg ")
                         and ln.split(" ")[1:2] == [name])]
        lines.append(newline)
        with open(idx_path, "w", encoding="utf-8") as fh:
            fh.write("\n".join(lines) + "\n")
        print("apkg_phone: %s updated: %s" % (idx_path, newline))
    return 0


def parse_package(data):
    """Parse APKG1 bytes -> (entries, manifest_kv, manifest_seg).
    entries: list of (guest_path, size, sha256hex, blob)."""
    if not data.startswith(b"APKG1\n"):
        die("bad magic: not an APKG1 package")
    pos = len(b"APKG1\n")
    entries = []
    while True:
        nl = data.find(b"\n", pos)
        if nl < 0:
            die("truncated header")
        line = data[pos:nl].decode("utf-8", "replace")
        pos = nl + 1
        if line == "DATA":
            break
        parts = line.split(" ")
        if len(parts) != 4 or parts[0] != "file":
            die("bad header line: %r" % line)
        _, gp, size_s, fsha = parts
        if not size_s.isdigit():
            die("bad size in header line: %r" % line)
        entries.append([gp, int(size_s), fsha, None])
    if len(entries) > PKG_MAX_FILES:
        die("too many files: %d > %d" % (len(entries), PKG_MAX_FILES))
    for e in entries:
        blob = data[pos:pos + e[1]]
        if len(blob) != e[1]:
            die("truncated data for %s" % e[0])
        e[3] = blob
        pos += e[1]
    if pos != len(data):
        die("trailing bytes after data section: %d" % (len(data) - pos))
    seg = None
    mkv = None
    for gp, size, fsha, blob in entries:
        m = re.match(r"^/APPS/([^/]+)/MANIFEST\.TXT$", gp)
        if m:
            seg = m.group(1)
            mkv, err = parse_manifest(blob.decode("utf-8", "replace"))
            if err:
                die("package manifest does not parse: %s" % err)
    return entries, mkv, seg


def cmd_verify(argv):
    pkgfile = None
    index = None
    pubkey = None
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == "--index" and i + 1 < len(argv):
            index = argv[i + 1]; i += 2
        elif a == "--pubkey" and i + 1 < len(argv):
            pubkey = argv[i + 1]; i += 2
        elif a.startswith("-"):
            die("unknown option %r" % a)
        elif pkgfile is None:
            pkgfile = a; i += 1
        else:
            die("unexpected extra argument %r" % a)
    if pkgfile is None:
        die("missing <pkg.apkg>")
    with open(pkgfile, "rb") as fh:
        data = fh.read()
    if len(data) > PKG_DL_CAP:
        die("package too large: %d bytes" % len(data))
    entries, mkv, seg = parse_package(data)
    print("apkg_phone: structure ok: %d files, %d bytes"
          % (len(entries), len(data)))
    for gp, size, fsha, blob in entries:
        if sha(blob) != fsha:
            die("sha256 mismatch for %s" % gp)
    print("apkg_phone: per-file sha256 ok")
    if mkv is None:
        die("package has no app manifest (/APPS/<name>/MANIFEST.TXT)")
    name = check_manifest(mkv, seg, phone=True)
    print("apkg_phone: manifest ok: name=%s target=%s arch=%s "
          "minapi=%s entry=%s"
          % (name, mkv.get("target"), mkv.get("arch"),
             mkv.get("minapi", "-"), mkv.get("entry")))
    entry = mkv["entry"]
    paths = {e[0] for e in entries}
    if "/APPS/%s/%s" % (name, entry) not in paths:
        die("entry %r not covered by the package" % entry)
    print("apkg_phone: entry covered: %s" % entry)

    sighex = None
    if index:
        base = os.path.basename(pkgfile)
        found = None
        with open(index, "r", encoding="utf-8", errors="replace") as fh:
            for ln in fh:
                parts = ln.split()
                if len(parts) >= 6 and parts[0] == "pkg" \
                        and parts[3] == base:
                    found = parts
        if found is None:
            die("no INDEX.TXT line for %s" % base)
        if found[1] != name:
            die("INDEX name %r != manifest name %r" % (found[1], name))
        if int(found[4]) != len(data):
            die("INDEX size %s != actual %d" % (found[4], len(data)))
        if found[5] != sha(data):
            die("INDEX sha256 does not match the package bytes")
        print("apkg_phone: INDEX.TXT line ok (size + sha256 match)")
        if len(found) >= 7:
            sighex = found[6]
    if sighex:
        if not re.fullmatch(r"[0-9a-fA-F]{128}", sighex):
            die("INDEX signature field is not 128 hex chars")
        if pubkey:
            sigbin = bytes.fromhex(sighex)
            with tempfile.NamedTemporaryFile(delete=False) as tf:
                tf.write(sigbin)
                sigf = tf.name
            try:
                r = subprocess.run(
                    ["openssl", "pkeyutl", "-verify", "-pubin",
                     "-inkey", pubkey, "-rawin", "-in", pkgfile,
                     "-sigfile", sigf],
                    capture_output=True)
            finally:
                os.unlink(sigf)
            if r.returncode != 0:
                die("Ed25519 signature verification FAILED: %s"
                    % r.stderr.decode("utf-8", "replace").strip())
            print("apkg_phone: Ed25519 signature ok (publisher key)")
        else:
            print("apkg_phone: signature present, not verified "
                  "(no --pubkey given)")
    else:
        print("apkg_phone: no signature (unsigned package)")
    print("APKG VERIFY PASS %s" % os.path.basename(pkgfile))
    return 0


def main(argv):
    if len(argv) < 2 or argv[1] not in ("pack", "verify"):
        sys.stderr.write(__doc__)
        return 2
    if argv[1] == "pack":
        return cmd_pack(argv[2:])
    return cmd_verify(argv[2:])


if __name__ == "__main__":
    sys.exit(main(sys.argv))
