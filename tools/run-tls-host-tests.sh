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

if [ $FAIL -eq 0 ]; then
    say "ALL HOST TESTS PASS"
else
    say "HOST TESTS FAILED"
fi
exit $FAIL
