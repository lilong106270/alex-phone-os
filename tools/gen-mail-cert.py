#!/usr/bin/env python3
"""gen-mail-cert.py - MAIL-S2 fixture certificate.

Issues one server leaf for the MAIL-S2 secure test servers
(tools/mail-secure-server.py), signed by the existing
TLS-S1 test CA (state/tls-s1/ca.crt + ca.key). The guest
already embeds that CA as its test anchor, so the mail TLS
legs verify against anchor=test with server name
mail.alex.local.

Signing goes through `openssl ca` with a private database
in state/mail-s2/ (the tls-s1 CA's own database is not
touched), because only `ca` honours an explicit validity
window: 2025..2035, matching the CA itself - the guest's
built-in base clock (2026-11-24) and its synced real clock
both fall inside.

SANs cover every name the guest may use for the test box:
  DNS:mail.alex.local, DNS:pop.alex.local,
  DNS:smtp.alex.local, DNS:localhost,
  IP:10.0.2.2 (the slirp host alias the guest dials),
  IP:127.0.0.1

Output: state/mail-s2/mail.crt + mail.key. TEST MATERIAL
ONLY, like the rest of the tls-s1 PKI. Idempotent: an
existing pair that verifies against the CA is left alone;
--force reissues.

Usage: gen-mail-cert.py [--force]
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PKI = os.path.join(ROOT, "state", "tls-s1")
OUT = os.path.join(ROOT, "state", "mail-s2")
CRT = os.path.join(OUT, "mail.crt")
KEY = os.path.join(OUT, "mail.key")

CNF = """\
[ ca ]
default_ca = mailca
[ mailca ]
database = index.txt
serial = serial.txt
new_certs_dir = .
private_key = %s
certificate = %s
default_md = sha256
policy = pol
unique_subject = no
copy_extensions = none
[ pol ]
commonName = supplied
[ req ]
distinguished_name = dn
[ dn ]
[ v3_mail ]
basicConstraints = critical,CA:FALSE
keyUsage = critical,digitalSignature,keyEncipherment
extendedKeyUsage = serverAuth
subjectAltName = DNS:mail.alex.local,DNS:pop.alex.local,DNS:smtp.alex.local,DNS:localhost,IP:10.0.2.2,IP:127.0.0.1
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid
""" % (os.path.join(PKI, "ca.key"), os.path.join(PKI, "ca.crt"))


def run(*args, **kw):
    subprocess.run(args, check=True, cwd=OUT,
                   stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL, **kw)


def ok_pair():
    if not (os.path.exists(CRT) and os.path.exists(KEY)):
        return False
    r = subprocess.run(
        ["openssl", "verify", "-CAfile",
         os.path.join(PKI, "ca.crt"), CRT],
        capture_output=True)
    return r.returncode == 0


def main():
    force = "--force" in sys.argv
    os.makedirs(OUT, exist_ok=True)
    if not force and ok_pair():
        print("mail-s2 cert present and verifies (no-op)")
        return 0
    cnf = os.path.join(OUT, "ca-mail.cnf")
    with open(cnf, "w") as f:
        f.write(CNF)
    open(os.path.join(OUT, "index.txt"), "w").close()
    with open(os.path.join(OUT, "index.txt.attr"), "w") as f:
        f.write("unique_subject = no\n")
    with open(os.path.join(OUT, "serial.txt"), "w") as f:
        f.write("2000\n")
    csr = os.path.join(OUT, "mail.csr")
    run("openssl", "genrsa", "-out", KEY, "2048")
    run("openssl", "req", "-new", "-key", KEY, "-out", csr,
        "-subj", "/CN=mail.alex.local")
    run("openssl", "ca", "-batch", "-config", cnf,
        "-in", csr, "-out", CRT,
        "-startdate", "20250101000000Z",
        "-enddate", "20350101000000Z",
        "-extensions", "v3_mail")
    if not ok_pair():
        print("generated cert does not verify", file=sys.stderr)
        return 1
    print("mail-s2 cert generated: %s" % CRT)
    return 0


if __name__ == "__main__":
    sys.exit(main())
