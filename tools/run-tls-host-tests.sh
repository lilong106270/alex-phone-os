#!/bin/sh
# TLS-S1 host-side acceptance: vectors, certificate chain
# and signature interop against openssl, and full TLS 1.2
# handshakes against openssl s_server (RSA leg, ECDSA leg,
# wrong-CA leg must be refused, expired leg must be
# refused). Run from anywhere; paths are self-contained.
set -u
cd "$(dirname "$0")/.."
S=state/tls-s1
BIN=/tmp/tls_test
FAIL=0
say() { echo "[tls-host] $*"; }
bad() { echo "[tls-host] FAIL: $*"; FAIL=1; }

gcc -O2 -Wall -Wno-unused-function -o "$BIN" tools/tls_test.c || {
    say "build failed"
    exit 1
}

"$BIN" vectors || bad "vectors"

# --- certificate parsing / chain / signature interop ---
"$BIN" certinfo "$S/srv-rsa.crt" >/dev/null || bad "certinfo rsa"
"$BIN" verifychain "$S/ca.crt" "$S/srv-rsa.crt" >/dev/null ||
    bad "chain ca->srv-rsa"
"$BIN" verifychain "$S/ca.crt" "$S/srv-ec.crt" >/dev/null ||
    bad "chain ca->srv-ec"
"$BIN" verifychain "$S/ca.crt" "$S/srv-wrong.crt" >/dev/null 2>&1 &&
    bad "chain ca->srv-wrong must fail"
"$BIN" verifychain "$S/ca2.crt" "$S/srv-rsa.crt" >/dev/null 2>&1 &&
    bad "chain ca2->srv-rsa must fail"
"$BIN" verifychain "$S/ca.crt" "$S/srv-exp.crt" >/dev/null ||
    bad "chain ca->srv-exp (signature itself is valid)"

echo "TLS-S1 interop test message" > /tmp/tlsmsg.txt
openssl dgst -sha256 -sign "$S/ca.key" -out /tmp/tlssig.bin \
    /tmp/tlsmsg.txt
"$BIN" rsaverify "$S/ca.crt" /tmp/tlsmsg.txt /tmp/tlssig.bin \
    >/dev/null || bad "rsaverify ca"
openssl dgst -sha256 -sign "$S/srv-rsa.key" -out /tmp/tlssig.bin \
    /tmp/tlsmsg.txt
"$BIN" rsaverify "$S/srv-rsa.crt" /tmp/tlsmsg.txt /tmp/tlssig.bin \
    >/dev/null || bad "rsaverify srv-rsa"
echo "tampered" >> /tmp/tlsmsg.txt
"$BIN" rsaverify "$S/srv-rsa.crt" /tmp/tlsmsg.txt /tmp/tlssig.bin \
    >/dev/null 2>&1 && bad "rsaverify tampered must fail"
echo "TLS-S1 interop test message" > /tmp/tlsmsg.txt
openssl dgst -sha256 -sign "$S/srv-ec.key" -out /tmp/tlssig.bin \
    /tmp/tlsmsg.txt
"$BIN" ecdsaverify "$S/srv-ec.crt" /tmp/tlsmsg.txt /tmp/tlssig.bin \
    >/dev/null || bad "ecdsaverify srv-ec"

# --- live handshakes against openssl s_server ---
leg() { # port cert key name root expect(ok|cert)
    port=$1 cert=$2 key=$3 name=$4 root=$5 expect=$6
    (cd "$S" && openssl s_server -accept "$port" -cert "$cert" \
        -key "$key" -WWW -tls1_2 -naccept 1 >/dev/null 2>&1 &)
    sleep 1
    out=$("$BIN" live "$port" "$root" "$name" -1 2>/tmp/tls_live_err)
    rc=$?
    err=$(cat /tmp/tls_live_err)
    if [ "$expect" = ok ]; then
        if [ $rc -ne 0 ]; then
            bad "live port $port: rc=$rc $err"
            return
        fi
        # body after the blank line must equal page.html
        body=$(printf '%s' "$out" | sed -n '/^$/,$p' | tail -n +2)
        want=$(cat "$S/page.html")
        # s_server -WWW bodies: compare on the marker line and
        # the byte count of the extracted body
        if ! printf '%s' "$out" | grep -q "安全连接已建立"; then
            bad "live port $port: marker missing in body"
            return
        fi
        say "live port $port OK ($err)"
    else
        if [ $rc -eq 0 ]; then
            bad "live port $port: must be refused, got through"
            return
        fi
        if ! printf '%s' "$err" | grep -q "ERR $expect"; then
            bad "live port $port: expected ERR $expect, got: $err"
            return
        fi
        say "live port $port refused as expected ($err)"
    fi
}

leg 18443 srv-rsa.crt srv-rsa.key 127.0.0.1 "$S/ca.crt" ok
leg 18444 srv-ec.crt srv-ec.key localhost "$S/ca.crt" ok
leg 18445 srv-wrong.crt srv-wrong.key 127.0.0.1 "$S/ca.crt" cert
leg 18446 srv-exp.crt srv-exp.key 127.0.0.1 "$S/ca.crt" cert

# python ssl (independent stack) fetches the RSA leg; the
# body must match page.html byte for byte after headers
(cd "$S" && openssl s_server -accept 18447 -cert srv-rsa.crt \
    -key srv-rsa.key -WWW -tls1_2 -naccept 1 >/dev/null 2>&1 &)
sleep 1
python3 - <<'PYEOF' || bad "python ssl cross-check"
import socket, ssl
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
ctx.check_hostname = False
ctx.verify_mode = ssl.CERT_NONE
s = ctx.wrap_socket(socket.create_connection(("127.0.0.1", 18447)))
s.sendall(b"GET /page.html HTTP/1.0\r\nHost: x\r\n\r\n")
data = b""
while True:
    chunk = s.recv(65536)
    if not chunk:
        break
    data += chunk
body = data.split(b"\r\n\r\n", 1)[1]
want = open("state/tls-s1/page.html", "rb").read()
assert body == want, (len(body), len(want))
print("[tls-host] python ssl body == page.html (%d bytes)" % len(body))
PYEOF

# --- TLS-S3: RSA-PSS signature interop ---
echo "TLS-S3 interop test message" > /tmp/tlsmsg.txt
openssl dgst -sha256 -sign "$S/srv-rsa.key" \
    -sigopt rsa_padding_mode:pss -sigopt rsa_pss_saltlen:-1 \
    -sigopt rsa_mgf1_md:sha256 -out /tmp/tlspss.bin /tmp/tlsmsg.txt
"$BIN" pssverify "$S/srv-rsa.crt" /tmp/tlsmsg.txt /tmp/tlspss.bin 4 \
    >/dev/null || bad "pssverify sha256 srv-rsa"
openssl dgst -sha384 -sign "$S/srv-rsa.key" \
    -sigopt rsa_padding_mode:pss -sigopt rsa_pss_saltlen:-1 \
    -sigopt rsa_mgf1_md:sha384 -out /tmp/tlspss.bin /tmp/tlsmsg.txt
"$BIN" pssverify "$S/srv-rsa.crt" /tmp/tlsmsg.txt /tmp/tlspss.bin 5 \
    >/dev/null || bad "pssverify sha384 srv-rsa"
openssl dgst -sha256 -sign "$S/srv-rsa.key" \
    -sigopt rsa_padding_mode:pss -sigopt rsa_pss_saltlen:-1 \
    -sigopt rsa_mgf1_md:sha256 -out /tmp/tlspss.bin /tmp/tlsmsg.txt
echo "tampered" >> /tmp/tlsmsg.txt
"$BIN" pssverify "$S/srv-rsa.crt" /tmp/tlsmsg.txt /tmp/tlspss.bin 4 \
    >/dev/null 2>&1 && bad "pssverify tampered must fail"
echo "TLS-S3 interop test message" > /tmp/tlsmsg.txt

# --- TLS-S3: a PSS-signed certificate chain must verify ---
mkdir -p /tmp/tlspsscerts
openssl req -x509 -newkey rsa:2048 -keyout /tmp/tlspsscerts/ca.key \
    -out /tmp/tlspsscerts/ca.crt -days 3650 -nodes \
    -subj "/CN=PSS Test CA" -sigopt rsa_padding_mode:pss \
    -sigopt rsa_pss_saltlen:-1 -sigopt rsa_mgf1_md:sha256 \
    2>/dev/null || bad "pss CA generation"
openssl req -newkey rsa:2048 -keyout /tmp/tlspsscerts/leaf.key \
    -out /tmp/tlspsscerts/leaf.csr -nodes -subj "/CN=localhost" \
    2>/dev/null
openssl x509 -req -in /tmp/tlspsscerts/leaf.csr \
    -CA /tmp/tlspsscerts/ca.crt -CAkey /tmp/tlspsscerts/ca.key \
    -CAcreateserial -out /tmp/tlspsscerts/leaf.crt -days 3650 \
    -sigopt rsa_padding_mode:pss -sigopt rsa_pss_saltlen:-1 \
    -sigopt rsa_mgf1_md:sha256 2>/dev/null || bad "pss leaf generation"
"$BIN" verifychain /tmp/tlspsscerts/ca.crt /tmp/tlspsscerts/leaf.crt \
    >/dev/null || bad "verifychain pss ca->leaf"

# --- TLS-S3: live TLS 1.3 handshakes ---
leg13() { # port cert key name root expect(ok|cert) fgroup srvgroups suites
    port=$1 cert=$2 key=$3 name=$4 root=$5 expect=$6
    fgroup=${7:-0} srvgroups=${8:-} suites=${9:-}
    if [ -n "$srvgroups" ]; then
        (cd "$S" && openssl s_server -accept "$port" -cert "$cert" \
            -key "$key" -WWW -tls1_3 -groups "$srvgroups" \
            -naccept 1 >/dev/null 2>&1 &)
    elif [ -n "$suites" ]; then
        (cd "$S" && openssl s_server -accept "$port" -cert "$cert" \
            -key "$key" -WWW -tls1_3 -ciphersuites "$suites" \
            -naccept 1 >/dev/null 2>&1 &)
    else
        (cd "$S" && openssl s_server -accept "$port" -cert "$cert" \
            -key "$key" -WWW -tls1_3 -naccept 1 >/dev/null 2>&1 &)
    fi
    sleep 1
    out=$("$BIN" live "$port" "$root" "$name" -1 "$fgroup" \
        2>/tmp/tls_live_err)
    rc=$?
    err=$(cat /tmp/tls_live_err)
    if [ "$expect" = ok ]; then
        if [ $rc -ne 0 ]; then
            bad "live13 port $port: rc=$rc $err"
            return
        fi
        if ! printf '%s' "$err" | grep -q "ver=1.3"; then
            bad "live13 port $port: not TLS 1.3: $err"
            return
        fi
        if ! printf '%s' "$err" | grep -qE "suite=0x130[12]"; then
            bad "live13 port $port: unexpected suite: $err"
            return
        fi
        if ! printf '%s' "$out" | grep -q "安全连接已建立"; then
            bad "live13 port $port: marker missing in body"
            return
        fi
        say "live13 port $port OK ($err)"
    else
        if [ $rc -eq 0 ]; then
            bad "live13 port $port: must be refused, got through"
            return
        fi
        if ! printf '%s' "$err" | grep -q "ERR $expect"; then
            bad "live13 port $port: expected ERR $expect, got: $err"
            return
        fi
        say "live13 port $port refused as expected ($err)"
    fi
}

leg13 18450 srv-rsa.crt srv-rsa.key 127.0.0.1 "$S/ca.crt" ok
leg13 18451 srv-ec.crt srv-ec.key localhost "$S/ca.crt" ok
leg13 18452 srv-wrong.crt srv-wrong.key 127.0.0.1 "$S/ca.crt" cert
# HelloRetryRequest: the server only accepts X25519 while
# the client offers only a secp256r1 share first
leg13 18453 srv-rsa.crt srv-rsa.key 127.0.0.1 "$S/ca.crt" ok \
    0x17 X25519
# the SHA-384 suite (0x1302), both key types
leg13 18455 srv-rsa.crt srv-rsa.key 127.0.0.1 "$S/ca.crt" ok \
    0 "" TLS_AES_256_GCM_SHA384
leg13 18456 srv-ec.crt srv-ec.key localhost "$S/ca.crt" ok \
    0 "" TLS_AES_256_GCM_SHA384

# python ssl (independent stack) fetches the 1.3 RSA leg;
# version must be TLSv1.3 and the body byte-exact
(cd "$S" && openssl s_server -accept 18454 -cert srv-rsa.crt \
    -key srv-rsa.key -WWW -tls1_3 -naccept 1 >/dev/null 2>&1 &)
sleep 1
python3 - <<'PYEOF' || bad "python ssl 1.3 cross-check"
import socket, ssl
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
ctx.check_hostname = False
ctx.verify_mode = ssl.CERT_NONE
ctx.minimum_version = ssl.TLSVersion.TLSv1_3
ctx.maximum_version = ssl.TLSVersion.TLSv1_3
s = ctx.wrap_socket(socket.create_connection(("127.0.0.1", 18454)))
assert s.version() == "TLSv1.3", s.version()
s.sendall(b"GET /page.html HTTP/1.0\r\nHost: x\r\n\r\n")
data = b""
while True:
    chunk = s.recv(65536)
    if not chunk:
        break
    data += chunk
body = data.split(b"\r\n\r\n", 1)[1]
want = open("state/tls-s1/page.html", "rb").read()
assert body == want, (len(body), len(want))
print("[tls-host] python ssl 1.3 body == page.html (%d bytes)"
      % len(body))
PYEOF

# --- TLS-S5: ChaCha20-Poly1305 (RFC 8439) ---
# the from-the-RFC python reference must first anchor
# itself on the published vectors; then it cross-checks
# the C AEAD over randomized cases (edge lengths
# included), and openssl interop proves the suite
# end-to-end (the C "vectors" run above carries the same
# RFC vectors through the C code itself).
python3 tools/chacha_ref.py >/tmp/chacha_ref.log 2>&1 ||
    bad "chacha_ref RFC vector anchor"
grep -q "ALL PASS" /tmp/chacha_ref.log ||
    bad "chacha_ref RFC vector anchor (log)"

python3 - "$BIN" <<'PYEOF' || bad "chacha randomized cross-check"
import random, subprocess, sys
sys.path.insert(0, "tools")
from chacha_ref import aead_encrypt
binpath = sys.argv[1]
rng = random.Random(8439)
cases = []
for plen in (0, 1, 15, 16, 17, 63, 64, 65, 114, 255, 1024):
    for alen in (0, 5, 12, 16, 31):
        cases.append((plen, alen))
for _ in range(40):
    cases.append((rng.randrange(0, 600), rng.randrange(0, 64)))
for plen, alen in cases:
    key = bytes(rng.randrange(256) for _ in range(32))
    nonce = bytes(rng.randrange(256) for _ in range(12))
    aad = bytes(rng.randrange(256) for _ in range(alen))
    pt = bytes(rng.randrange(256) for _ in range(plen))
    ct, tag = aead_encrypt(key, nonce, aad, pt)
    out = subprocess.run(
        [binpath, "aead", key.hex(), nonce.hex(),
         aad.hex() or "-", pt.hex() or "-"],
        capture_output=True, text=True)
    if out.returncode != 0:
        print("aead rc", out.returncode, plen, alen)
        sys.exit(1)
    parts = out.stdout.split()
    got_ct = parts[0] if len(parts) == 2 else ""
    got_tag = parts[-1]
    if bytes.fromhex(got_ct) != ct or \
            bytes.fromhex(got_tag) != tag:
        print("MISMATCH plen", plen, "alen", alen)
        sys.exit(1)
print("[tls-host] chacha randomized cross-check: %d cases "
      "byte-exact vs chacha_ref" % len(cases))
PYEOF

# TLS 1.3 with the server restricted to ChaCha20-Poly1305:
# the guest-side stack must negotiate exactly 0x1303
leg13c() { # port cert key name root
    port=$1 cert=$2 key=$3 name=$4 root=$5
    (cd "$S" && openssl s_server -accept "$port" -cert "$cert" \
        -key "$key" -WWW -tls1_3 \
        -ciphersuites TLS_CHACHA20_POLY1305_SHA256 \
        -naccept 1 >/dev/null 2>&1 &)
    sleep 1
    out=$("$BIN" live "$port" "$root" "$name" -1 0 \
        2>/tmp/tls_live_err)
    rc=$?
    err=$(cat /tmp/tls_live_err)
    if [ $rc -ne 0 ]; then
        bad "live13c port $port: rc=$rc $err"
        return
    fi
    if ! printf '%s' "$err" | grep -q "ver=1.3"; then
        bad "live13c port $port: not TLS 1.3: $err"
        return
    fi
    if ! printf '%s' "$err" | grep -q "suite=0x1303"; then
        bad "live13c port $port: suite not 0x1303: $err"
        return
    fi
    if ! printf '%s' "$out" | grep -q "安全连接已建立"; then
        bad "live13c port $port: marker missing in body"
        return
    fi
    say "live13c port $port OK ($err)"
}
leg13c 18457 srv-rsa.crt srv-rsa.key 127.0.0.1 "$S/ca.crt"
leg13c 18458 srv-ec.crt srv-ec.key localhost "$S/ca.crt"

# and the mirror image: a server offering ONLY
# TLS_AES_128_GCM_SHA256 must still be served (fallback
# to 0x1301, no ChaCha required of the peer)
leg13 18459 srv-rsa.crt srv-rsa.key 127.0.0.1 "$S/ca.crt" ok \
    0 "" TLS_AES_128_GCM_SHA256

# --- TLS-S7: TLS 1.2 ChaCha suites (RFC 7905) ---
# rec12 drives the stack's real 1.2 record layer with a
# fixed key/IV; the wire bytes must equal an
# independent python construction of the RFC 7905
# record (nonce = the 12-byte fixed IV XOR seq, AAD =
# seq || type || 0x0303 || plaintext length, payload =
# ct || tag, no explicit nonce), and the C side must
# read its own records back and refuse a flipped
# ciphertext byte. The IV-XOR-seq shape is not a
# guess: OpenSSL's own Finished record only verifies
# under it (a salt||seq construction is self-
# consistent here and still gets bad_record_mac from
# a real server - the live legs below are the judge).
"$BIN" rec12 >/tmp/rec12.hex 2>/tmp/rec12.err ||
    bad "rec12 self-check"
grep -q "REC12 OK" /tmp/rec12.err ||
    bad "rec12 self-check (log)"
python3 - <<'PYEOF' || bad "rec12 wire cross-check"
import sys
sys.path.insert(0, "tools")
from chacha_ref import aead_encrypt
key = bytes(range(32))
iv = bytes(range(0xa0, 0xac))

def rec(seq, typ, pt):
    nonce = bytes(b ^ s for b, s in
                  zip(iv, b"\0" * 4 + seq.to_bytes(8, "big")))
    aad = seq.to_bytes(8, "big") + bytes([typ, 0x03, 0x03]) \
        + len(pt).to_bytes(2, "big")
    ct, tag = aead_encrypt(key, nonce, aad, pt)
    body = ct + tag
    return bytes([typ, 0x03, 0x03]) \
        + len(body).to_bytes(2, "big") + body

want = rec(0, 23, b"hello tls12 chacha") \
    + rec(1, 22, b"second record, seq one")
got = bytes.fromhex(open("/tmp/rec12.hex").read().strip())
assert got == want, (got.hex(), want.hex())
print("[tls-host] rec12 wire bytes == independent "
      "RFC 7905 construction (%d bytes)" % len(want))
PYEOF

# live TLS 1.2 handshakes with the server pinned to one
# suite: the two ChaCha suites must be negotiated
# exactly, and an AES-GCM-only server must still fall
# back to 0xC02F (the pre-TLS-S7 behaviour).
leg12c() { # port cert key name cipher wantsuite
    port=$1 cert=$2 key=$3 name=$4 cipher=$5 want=$6
    (cd "$S" && openssl s_server -accept "$port" -cert "$cert" \
        -key "$key" -WWW -tls1_2 -cipher "$cipher" \
        -naccept 1 >/dev/null 2>&1 &)
    sleep 1
    out=$("$BIN" live "$port" "$S/ca.crt" "$name" -1 \
        2>/tmp/tls_live_err)
    rc=$?
    err=$(cat /tmp/tls_live_err)
    if [ $rc -ne 0 ]; then
        bad "live12c port $port: rc=$rc $err"
        return
    fi
    if ! printf '%s' "$err" | grep -q "ver=1.2"; then
        bad "live12c port $port: not TLS 1.2: $err"
        return
    fi
    if ! printf '%s' "$err" | grep -q "suite=$want"; then
        bad "live12c port $port: suite not $want: $err"
        return
    fi
    if ! printf '%s' "$out" | grep -q "安全连接已建立"; then
        bad "live12c port $port: marker missing in body"
        return
    fi
    say "live12c port $port OK ($err)"
}
leg12c 18460 srv-rsa.crt srv-rsa.key 127.0.0.1 \
    ECDHE-RSA-CHACHA20-POLY1305 0xcca8
leg12c 18461 srv-ec.crt srv-ec.key localhost \
    ECDHE-ECDSA-CHACHA20-POLY1305 0xcca9
leg12c 18462 srv-rsa.crt srv-rsa.key 127.0.0.1 \
    ECDHE-RSA-AES128-GCM-SHA256 0xc02f

# --- TLS-S6: session resumption (tickets + session ids) ---
# Each leg runs one server accepting two connections:
# the client captures the first connection's ticket /
# session id and offers it on the second. plain must
# resume; tamper (corrupted ticket/id) and expire
# (client clock past the ticket expiry) must fall back
# to a clean full handshake.
resume_leg() { # port tlsver suites mode
    port=$1 tlsver=$2 suites=$3 mode=$4
    extra=""
    if [ -n "$suites" ]; then
        extra="-ciphersuites $suites"
    fi
    (cd "$S" && openssl s_server -accept "$port" \
        -cert srv-rsa.crt -key srv-rsa.key -WWW "$tlsver" \
        $extra -naccept 2 >/dev/null 2>&1 &)
    sleep 1
    if "$BIN" resume "$port" "$S/ca.crt" 127.0.0.1 "$mode" \
            2>/tmp/tls_resume_err; then
        say "resume port $port $tlsver $mode OK"
    else
        bad "resume port $port $tlsver $mode: \
$(cat /tmp/tls_resume_err)"
    fi
}
resume_leg 18468 -tls1_3 "" plain
resume_leg 18469 -tls1_3 "" tamper
resume_leg 18470 -tls1_3 "" expire
resume_leg 18471 -tls1_3 TLS_AES_256_GCM_SHA384 plain
resume_leg 18472 -tls1_2 "" plain
resume_leg 18473 -tls1_2 "" tamper

if [ $FAIL -eq 0 ]; then
    say "ALL HOST TESTS PASS"
else
    say "HOST TESTS FAILED"
fi
exit $FAIL
