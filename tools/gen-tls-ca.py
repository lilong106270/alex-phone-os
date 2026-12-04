#!/usr/bin/env python3
"""gen-tls-ca.py - TLS-S1 test PKI generator.

Creates the throwaway test certificate authority and server
certificates the guest's TLS 1.2 client is validated against,
plus the C header (arm64-p1/tls_root_ca.h) that embeds the CA
certificate (DER) as the guest's single built-in root.

Everything lives in state/tls-s1/ and is TEST MATERIAL ONLY:
the CA key sits on the host next to its certificate and must
never be trusted outside this sandbox exercise - the guest
embeds it precisely because the acceptance target is the
openssl test server below, not the public web (public roots
are a later step; see CHECKPOINT.md TLS-S1).

Material produced:
  ca.crt / ca.key          test CA (RSA-2048), 2025..2035 -
                           the window deliberately covers
                           both the guest's real synced clock
                           and its built-in 2026-11-24 base,
                           so the https drive needs no time
                           sync leg to pass validity checks
  ca2.crt / ca2.key        a second, unrelated CA ("wrong CA")
  srv-rsa.crt/.key         leaf, RSA-2048 key, CA-signed,
                           SAN IP:127.0.0.1 + DNS:localhost
  srv-ec.crt/.key          leaf, EC P-256 key, CA-signed
  srv-exp.crt/.key         leaf, CA-signed but validity
                           2020..2021 - always expired
  srv-wrong.crt/.key       leaf signed by ca2 - the guest's
                           chain walk must reject it
  page.html                the page openssl s_server -WWW
                           serves for every leg

Idempotent: if ca.crt and tls_root_ca.h already agree, the
script leaves everything untouched (the guest image embeds
the CA, so regenerating it casually would silently change
what the guest trusts). --force rebuilds from scratch.

Usage: gen-tls-ca.py [--force]
"""
import hashlib
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
OUT = os.path.join(ROOT, "state", "tls-s1")
HDR = os.path.join(ROOT, "arm64-p1", "tls_root_ca.h")

CA_CNF = """\
[ ca ]
default_ca = myca
[ myca ]
database = index.txt
serial = serial.txt
new_certs_dir = .
private_key = ca.key
certificate = ca.crt
default_md = sha256
policy = pol
unique_subject = no
[ pol ]
commonName = supplied
[ req ]
distinguished_name = dn
[ dn ]
[ v3_ca ]
basicConstraints = critical,CA:TRUE
keyUsage = critical,keyCertSign,cRLSign
subjectKeyIdentifier = hash
[ v3_leaf ]
basicConstraints = critical,CA:FALSE
keyUsage = critical,digitalSignature,keyEncipherment
extendedKeyUsage = serverAuth
subjectAltName = IP:127.0.0.1,DNS:localhost
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid
"""

# the page every s_server leg serves; the drive compares the
# guest's text dump against a host-side extraction of the
# same bytes fetched over python ssl. Keep every glyph inside
# the guest font (audited: TLS-S1 adds no glyphs) and include
# one https link and one http link so link classification is
# exercised on an https page too.
PAGE = """<!DOCTYPE html>
<html>
<head><title>HTTPS 测试页</title></head>
<body>
<h1>安全连接已建立</h1>
<p>这是一页通过 TLS 1.2 加密传输的测试内容。</p>
<p>客机内部完成安全连接与证书验证，转发方只见密文字节。</p>
<p>第二段正文用于逐段对拍，包含数字 12345 与标点。</p>
<p><a href="page2.html">站内相对链接</a></p>
<p><a href="http://127.0.0.1:8130/index.html">明文站链接</a></p>
</body>
</html>
"""

PAGE2 = """<!DOCTYPE html>
<html>
<head><title>HTTPS 第二页</title></head>
<body>
<h1>第二页由相对链接打开</h1>
<p>这一页同样经 TLS 加密传输，内容与第一页逐段对拍。</p>
<p><a href="page.html">回到第一页</a></p>
</body>
</html>
"""

VALID = ("20250101000000Z", "20350101000000Z")
EXPIRED = ("20200101000000Z", "20210101000000Z")


def run(*args, cwd=OUT):
    subprocess.run(args, cwd=cwd, check=True,
                   stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)


def ca_init(name, keyfile, crtfile, cn):
    """Create one CA (key + self-signed cert) in OUT, using
    its own openssl-ca database files suffixed by name."""
    cnf = f"ca-{name}.cnf"
    with open(os.path.join(OUT, cnf), "w") as f:
        f.write(CA_CNF.replace("ca.key", keyfile)
                .replace("ca.crt", crtfile)
                .replace("index.txt", f"index-{name}.txt")
                .replace("serial.txt", f"serial-{name}.txt"))
    open(os.path.join(OUT, f"index-{name}.txt"), "w").close()
    with open(os.path.join(OUT, f"index-{name}.txt.attr"),
              "w") as f:
        f.write("unique_subject = no\n")
    with open(os.path.join(OUT, f"serial-{name}.txt"),
              "w") as f:
        f.write("1000\n")
    run("openssl", "genrsa", "-out", keyfile, "2048")
    run("openssl", "req", "-new", "-key", keyfile,
        "-out", f"ca-{name}.csr", "-subj", f"/CN={cn}",
        "-config", cnf)
    run("openssl", "ca", "-batch", "-selfsign",
        "-config", cnf, "-in", f"ca-{name}.csr",
        "-out", crtfile,
        "-startdate", VALID[0], "-enddate", VALID[1],
        "-extensions", "v3_ca")
    return cnf


def leaf(cnf, name, keygen, dates):
    key, csr, crt = f"{name}.key", f"{name}.csr", f"{name}.crt"
    run("openssl", *keygen, "-out", key)
    run("openssl", "req", "-new", "-key", key, "-out", csr,
        "-subj", "/CN=localhost", "-config", cnf)
    run("openssl", "ca", "-batch", "-config", cnf,
        "-in", csr, "-out", crt,
        "-startdate", dates[0], "-enddate", dates[1],
        "-extensions", "v3_leaf")


def der_of(pem_path):
    return subprocess.run(
        ["openssl", "x509", "-in", pem_path, "-outform", "DER"],
        check=True, capture_output=True).stdout


def write_header(der):
    lines = [
        "/* tls_root_ca.h - the TLS-S1 test root CA certificate",
        "   (DER), generated by tools/gen-tls-ca.py. TEST",
        "   MATERIAL ONLY: this CA exists so the guest's TLS 1.2",
        "   client can be validated end-to-end against a local",
        "   openssl server; its private key lives in",
        "   state/tls-s1/ and it must never be trusted outside",
        "   this exercise. Public roots are a later step. */",
        "",
        f"#define TLS_ROOT_CA_LEN {len(der)}",
        "static const unsigned char TLS_ROOT_CA_DER["
        "TLS_ROOT_CA_LEN] = {",
    ]
    for i in range(0, len(der), 12):
        chunk = ", ".join(f"0x{b:02x}" for b in der[i:i + 12])
        lines.append("    " + chunk + ",")
    lines.append("};")
    with open(HDR, "w") as f:
        f.write("\n".join(lines) + "\n")


def main():
    force = "--force" in sys.argv
    os.makedirs(OUT, exist_ok=True)
    if not force and os.path.exists(os.path.join(OUT, "ca.crt")) \
            and os.path.exists(HDR):
        der = der_of(os.path.join(OUT, "ca.crt"))
        with open(HDR) as f:
            hdr = f.read()
        flat = "".join(f"0x{b:02x}" for b in der)
        got = "".join(w for w in hdr.replace(",", " ").split()
                      if w.startswith("0x"))
        if got == flat:
            # pages are cheap fixtures: refresh them even
            # on the no-op path so a new page lands without
            # a CA regeneration
            with open(os.path.join(OUT, "page.html"), "w") as f:
                f.write(PAGE)
            with open(os.path.join(OUT, "page2.html"),
                      "w") as f:
                f.write(PAGE2)
            print("tls-s1 material present and consistent "
                  "(no-op)")
            return
        print("CA/header mismatch - regenerating")
    cnf = ca_init("main", "ca.key", "ca.crt",
                  "Alex Phone OS Test CA")
    ca_init("wrong", "ca2.key", "ca2.crt",
            "Unrelated Wrong CA")
    leaf(cnf, "srv-rsa", ["genrsa"], VALID)
    leaf(cnf, "srv-ec",
         ["ecparam", "-genkey", "-name", "prime256v1",
          "-noout"], VALID)
    leaf(cnf, "srv-exp", ["genrsa"], EXPIRED)
    # the wrong-CA leaf is issued by ca2's database/config
    cnf2 = "ca-wrong.cnf"
    key, csr = "srv-wrong.key", "srv-wrong.csr"
    run("openssl", "genrsa", "-out", key, "2048")
    run("openssl", "req", "-new", "-key", key, "-out", csr,
        "-subj", "/CN=localhost", "-config", cnf2)
    run("openssl", "ca", "-batch", "-config", cnf2,
        "-in", csr, "-out", "srv-wrong.crt",
        "-startdate", VALID[0], "-enddate", VALID[1],
        "-extensions", "v3_leaf")
    with open(os.path.join(OUT, "page.html"), "w") as f:
        f.write(PAGE)
    with open(os.path.join(OUT, "page2.html"), "w") as f:
        f.write(PAGE2)
    der = der_of(os.path.join(OUT, "ca.crt"))
    write_header(der)
    print(f"tls-s1 material generated: CA DER {len(der)} bytes, "
          f"sha256 {hashlib.sha256(der).hexdigest()[:16]}")


if __name__ == "__main__":
    main()
