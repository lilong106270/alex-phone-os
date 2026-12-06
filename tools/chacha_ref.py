#!/usr/bin/env python3
"""TLS-S5 reference: ChaCha20-Poly1305 transcribed directly
from RFC 8439 (ChaCha block per 2.3, Poly1305 per 2.5 with
plain big-integer arithmetic mod 2^130 - 5, AEAD per 2.8).

Deliberately written in the RFC's own terms - no limb
tricks - so it is an independent implementation path from
arm64-p1/tls.h's 26-bit-limb Poly1305. Used by
tools/run-tls-host-tests.sh to cross-check the C AEAD
over randomized cases, and anchored here against the
RFC's published test vectors.
"""


def _rotl32(x, n):
    return ((x << n) | (x >> (32 - n))) & 0xFFFFFFFF


def _qr(s, a, b, c, d):
    s[a] = (s[a] + s[b]) & 0xFFFFFFFF
    s[d] = _rotl32(s[d] ^ s[a], 16)
    s[c] = (s[c] + s[d]) & 0xFFFFFFFF
    s[b] = _rotl32(s[b] ^ s[c], 12)
    s[a] = (s[a] + s[b]) & 0xFFFFFFFF
    s[d] = _rotl32(s[d] ^ s[a], 8)
    s[c] = (s[c] + s[d]) & 0xFFFFFFFF
    s[b] = _rotl32(s[b] ^ s[c], 7)


def chacha20_block(key, counter, nonce):
    consts = b"expand 32-byte k"
    words = lambda b: [int.from_bytes(b[i:i + 4], "little")
                       for i in range(0, len(b), 4)]
    state = words(consts) + words(key) + [counter] + \
        words(nonce)
    work = list(state)
    for _ in range(10):
        _qr(work, 0, 4, 8, 12)
        _qr(work, 1, 5, 9, 13)
        _qr(work, 2, 6, 10, 14)
        _qr(work, 3, 7, 11, 15)
        _qr(work, 0, 5, 10, 15)
        _qr(work, 1, 6, 11, 12)
        _qr(work, 2, 7, 8, 13)
        _qr(work, 3, 4, 9, 14)
    out = [(work[i] + state[i]) & 0xFFFFFFFF for i in range(16)]
    return b"".join(w.to_bytes(4, "little") for w in out)


def chacha20_xor(key, counter, nonce, data):
    out = bytearray()
    ctr = counter
    for off in range(0, len(data), 64):
        block = chacha20_block(key, ctr, nonce)
        chunk = data[off:off + 64]
        out += bytes(x ^ y for x, y in zip(chunk, block))
        ctr += 1
    return bytes(out)


def poly1305_mac(key, msg):
    r = int.from_bytes(key[:16], "little") & \
        0x0ffffffc0ffffffc0ffffffc0fffffff
    s = int.from_bytes(key[16:], "little")
    p = (1 << 130) - 5
    acc = 0
    for off in range(0, len(msg), 16):
        block = msg[off:off + 16]
        n = int.from_bytes(block, "little") + (1 << (8 * len(block)))
        acc = ((acc + n) * r) % p
    acc = (acc + s) % (1 << 128)
    return acc.to_bytes(16, "little")


def _pad16(x):
    if len(x) % 16 == 0:
        return b""
    return b"\x00" * (16 - (len(x) % 16))


def aead_encrypt(key, nonce, aad, plaintext):
    poly_key = chacha20_block(key, 0, nonce)[:32]
    ciphertext = chacha20_xor(key, 1, nonce, plaintext)
    mac_data = (aad + _pad16(aad) + ciphertext +
                _pad16(ciphertext) +
                len(aad).to_bytes(8, "little") +
                len(ciphertext).to_bytes(8, "little"))
    tag = poly1305_mac(poly_key, mac_data)
    return ciphertext, tag


def _hx(b):
    return " ".join("%02x" % x for x in b)


if __name__ == "__main__":
    fails = 0

    def check(name, ok):
        global fails
        print(("PASS " if ok else "FAIL ") + name)
        if not ok:
            fails += 1

    # RFC 8439 2.3.2 block function vector
    key = bytes(range(32))
    nonce = bytes.fromhex("000000090000004a00000000")
    blk = chacha20_block(key, 1, nonce)
    check("ref block 2.3.2 head",
          blk[:16].hex() == "10f1e7e4d13b5915500fdd1fa32071c4")
    check("ref block 2.3.2 tail",
          blk[-3:].hex() == "503c4e")

    # RFC 8439 2.5.2 Poly1305 one-time authenticator
    pkey = bytes.fromhex(
        "85d6be7857556d337f4452fe42d506a80103808afb0db2fd"
        "4abff6af4149f51b")
    tag = poly1305_mac(pkey, b"Cryptographic Forum Research Group")
    check("ref poly1305 2.5.2",
          tag.hex() == "a8061dc1305136c6c22b8baf0c0127a9")

    # RFC 8439 A.5 AEAD vector
    akey = bytes(range(0x80, 0xA0))
    anonce = bytes.fromhex("070000004041424344454647")
    aad = bytes.fromhex("50515253c0c1c2c3c4c5c6c7")
    pt = (b"Ladies and Gentlemen of the class of '99: If I "
          b"could offer you only one tip for the future, "
          b"sunscreen would be it.")
    ct, atag = aead_encrypt(akey, anonce, aad, pt)
    check("ref aead A.5 ciphertext head",
          ct[:16].hex() == "d31a8d34648e60db7b86afbc53ef7ec2")
    check("ref aead A.5 ciphertext tail",
          ct[-4:].hex() == "c64b6116")
    check("ref aead A.5 tag",
          atag.hex() == "1ae10b594f09e26a7e902ecbd0600691")
    print("chacha_ref vectors:", "ALL PASS" if fails == 0
          else f"{fails} FAIL")
    raise SystemExit(1 if fails else 0)
