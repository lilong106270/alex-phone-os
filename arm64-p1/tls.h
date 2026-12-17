/* tls.h - TLS 1.2 (RFC 5246) + TLS 1.3 (RFC 8446) client
   with its own integer-only cryptography, written from the
   specifications for TLS-S1 (1.2) and TLS-S3 (1.3): the
   guest browser's HTTPS support. The client speaks TLS
   end-to-end: the web proxy only opens a CONNECT byte
   tunnel, the handshake, certificate verification and
   record encryption all happen here, inside the guest -
   the exact opposite split from the map tiles, where the
   proxy terminates TLS (MAP-S4). Do not confuse the two in
   prose.
 *
 * Coverage (deliberately minimal, stated not hidden):
 *   - TLS 1.2 and TLS 1.3 (one ClientHello offers both; the
 *     server picks). No renegotiation, no client
 *     certificates (an empty Certificate is sent if asked),
 *     no 0-RTT. Session resumption since TLS-S6 (1.3
 *     tickets + 1.2 session ids, caller-cached). ALPN
 *     since HTTP2-S1: cfg.alpn_offer offers "h2" then
 *     "http/1.1"; the selection lands in conn.alpn
 *     (1 = h2, 2 = http/1.1, 0 = none selected). SNI is
 *     sent for DNS host
 *     names (an IP literal gets none, per RFC 6066). The
 *     1.2 -> 1.3 downgrade sentinel in ServerHello.random
 *     is checked and aborts the handshake (RFC 8446 4.1.3).
 *   - Cipher suites: TLS 1.3 TLS_AES_128_GCM_SHA256
 *     (0x1301), TLS_CHACHA20_POLY1305_SHA256 (0x1303,
 *     TLS-S5) and TLS_AES_256_GCM_SHA384 (0x1302); TLS 1.2
 *     TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256 (0xC02F),
 *     TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256 (0xC02B) and,
 *     since TLS-S7, the RFC 7905 pair
 *     TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256 (0xCCA8)
 *     and TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256
 *     (0xCCA9) - the 1.2 ChaCha record shape differs from
 *     1.3's (see tls12_install_keys and the record layer).
 *     Key exchange: X25519 and ECDHE over secp256r1 (the
 *     ClientHello carries both key shares; a
 *     HelloRetryRequest for either group is answered once).
 *   - Certificate verification: X.509 chain walk to a trust
 *     anchor, signature checks (RSA PKCS#1 v1.5 with
 *     SHA-256/384/512, RSA-PSS with SHA-256/384/512 - the
 *     latter also covers TLS 1.3 CertificateVerify -
 *     ECDSA P-256 with SHA-256/384/512), validity window
 *     against the caller's clock, and a SAN check
 *     (dNSName exact or single-label wildcard, or
 *     iPAddress) on the leaf.
 *   - Trust anchors come in two separately-labelled sets
 *     (TLS-S2): the single caller-supplied root
 *     (root_der - in the guest this is the TLS-S1 test CA,
 *     tls_root_ca.h, anchor id -1 in tls_conn.anchor) and
 *     the public root bundle (roots_blob/off/len/count -
 *     in the guest tls_roots_pub.h, mechanically converted
 *     from the host ca-certificates bundle; anchor id >= 0
 *     is the bundle index). A chain may anchor at either
 *     set; the two are never merged in prose or logs.
 *
 * Transport, randomness and time are caller-supplied
 * callbacks, so the identical code runs in the guest (over
 * the NET-S1 TCP client) and in the host test
 * (tools/tls_test.c, over POSIX sockets), which validated
 * every primitive against published vectors and the full
 * handshake against openssl s_server before the guest ran
 * any of it. The read callback returns >0 bytes read,
 * 0 for "nothing yet, poll again", -1 for closed/failed;
 * the client gives up after cfg->max_empty empty polls and
 * reports TLS_E_TIMEOUT. Not constant-time (the ephemeral
 * ECDHE scalar uses double-and-add); acceptable for this
 * step's scope and stated here rather than implied away.
 *
 * The includer must typedef u8/u16/u32/u64 before including
 * this header, and include it exactly once. All symbols are
 * tls_-prefixed: ui.c already has sha512_* (ed25519.h) and
 * its own one-shot sha256. */

#define TLS_OK           0
#define TLS_E_IO        -1 /* transport write/read failed   */
#define TLS_E_TIMEOUT   -2 /* peer went silent               */
#define TLS_E_PROTO     -3 /* malformed record/message,
                              bad Finished, bad GCM tag      */
#define TLS_E_CERT      -4 /* chain, validity, SAN, or a
                              signature over credentials     */
#define TLS_E_HANDSHAKE -5 /* no common suite/version, or a
                              fatal alert from the server    */
#define TLS_E_TOOBIG    -6 /* message over the size caps     */

#define TLS_SUITE_ECDHE_RSA_GCM    0xC02F
#define TLS_SUITE_ECDHE_ECDSA_GCM  0xC02B
#define TLS_SUITE_ECDHE_RSA_CHACHA   0xCCA8
#define TLS_SUITE_ECDHE_ECDSA_CHACHA 0xCCA9

/* TLS-S7: the two RFC 7905 ChaCha suites share their
   TLS 1.2 handshake shape with the two GCM suites -
   0xCCA8 signs like 0xC02F (RSA), 0xCCA9 like 0xC02B
   (ECDSA); only the record AEAD and the key block
   differ. These two predicates carry that split. */
static int tls12_suite_is_chacha(int suite)
{
    return suite == TLS_SUITE_ECDHE_RSA_CHACHA ||
           suite == TLS_SUITE_ECDHE_ECDSA_CHACHA;
}

static int tls12_suite_is_rsa(int suite)
{
    return suite == TLS_SUITE_ECDHE_RSA_GCM ||
           suite == TLS_SUITE_ECDHE_RSA_CHACHA;
}

/* ---------------- SHA-256 (FIPS 180-4) ---------------- */

typedef struct {
    u32 h[8];
    u64 total;
    u8 buf[64];
    int buflen;
} tls_sha256_ctx;

static const u32 TLS_SHA256_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

#define TLS_R32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void tls_sha256_block(u32 h[8], const u8 *p)
{
    u32 w[64];
    u32 a, b, c, d, e, f, g, hh;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((u32)p[4 * i] << 24) | ((u32)p[4 * i + 1] << 16) |
               ((u32)p[4 * i + 2] << 8) | (u32)p[4 * i + 3];
    for (i = 16; i < 64; i++) {
        u32 s0 = TLS_R32(w[i - 15], 7) ^ TLS_R32(w[i - 15], 18) ^
                 (w[i - 15] >> 3);
        u32 s1 = TLS_R32(w[i - 2], 17) ^ TLS_R32(w[i - 2], 19) ^
                 (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = h[0]; b = h[1]; c = h[2]; d = h[3];
    e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (i = 0; i < 64; i++) {
        u32 S1 = TLS_R32(e, 6) ^ TLS_R32(e, 11) ^ TLS_R32(e, 25);
        u32 ch = (e & f) ^ (~e & g);
        u32 t1 = hh + S1 + ch + TLS_SHA256_K[i] + w[i];
        u32 S0 = TLS_R32(a, 2) ^ TLS_R32(a, 13) ^ TLS_R32(a, 22);
        u32 mj = (a & b) ^ (a & c) ^ (b & c);
        u32 t2 = S0 + mj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

/* explicit copies everywhere below: the guest is a
   freestanding build with no memcpy, and gcc turns large
   struct assignments into memcpy calls */
static void tls_sha256_copy(tls_sha256_ctx *d,
                            const tls_sha256_ctx *s)
{
    int i;
    for (i = 0; i < 8; i++)
        d->h[i] = s->h[i];
    d->total = s->total;
    for (i = 0; i < 64; i++)
        d->buf[i] = s->buf[i];
    d->buflen = s->buflen;
}

static void tls_sha256_init(tls_sha256_ctx *c)
{
    static const u32 iv[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    int i;
    for (i = 0; i < 8; i++)
        c->h[i] = iv[i];
    c->total = 0;
    c->buflen = 0;
}

static void tls_sha256_update(tls_sha256_ctx *c, const u8 *p,
                              int len)
{
    c->total += (u64)len;
    while (len > 0) {
        int take = 64 - c->buflen;
        int i;
        if (take > len)
            take = len;
        for (i = 0; i < take; i++)
            c->buf[c->buflen + i] = p[i];
        c->buflen += take;
        p += take;
        len -= take;
        if (c->buflen == 64) {
            tls_sha256_block(c->h, c->buf);
            c->buflen = 0;
        }
    }
}

static void tls_sha256_final(tls_sha256_ctx *c, u8 out[32])
{
    u64 bits = c->total * 8;
    int i;
    c->buf[c->buflen++] = 0x80;
    if (c->buflen > 56) {
        while (c->buflen < 64)
            c->buf[c->buflen++] = 0;
        tls_sha256_block(c->h, c->buf);
        c->buflen = 0;
    }
    while (c->buflen < 56)
        c->buf[c->buflen++] = 0;
    for (i = 0; i < 8; i++)
        c->buf[56 + i] = (u8)(bits >> (56 - 8 * i));
    tls_sha256_block(c->h, c->buf);
    for (i = 0; i < 8; i++) {
        out[4 * i] = (u8)(c->h[i] >> 24);
        out[4 * i + 1] = (u8)(c->h[i] >> 16);
        out[4 * i + 2] = (u8)(c->h[i] >> 8);
        out[4 * i + 3] = (u8)c->h[i];
    }
}

static void tls_sha256(const u8 *p, int len, u8 out[32])
{
    tls_sha256_ctx c;
    tls_sha256_init(&c);
    tls_sha256_update(&c, p, len);
    tls_sha256_final(&c, out);
}

/* ---------------- SHA-512 / SHA-384 (FIPS 180-4) ----------
   Needed only as signature hashes (RSA PKCS#1 v1.5 and
   ECDSA with SHA-384/512 in certificate chains and the
   ServerKeyExchange). Same compression function, two IVs,
   two output lengths. */

typedef struct {
    u64 h[8];
    u64 total;
    u8 buf[128];
    int buflen;
    int outlen; /* 64 for SHA-512, 48 for SHA-384 */
} tls_sha512_ctx;

static const u64 TLS_SHA512_K[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL,
    0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL,
    0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL,
    0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL,
    0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL,
    0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL,
    0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL,
    0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
    0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL,
    0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL,
    0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL,
    0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL,
    0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL,
    0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL,
    0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL,
    0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL,
    0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL,
    0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL,
    0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL,
    0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL,
    0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

#define TLS_R64(x, n) (((x) >> (n)) | ((x) << (64 - (n))))

static void tls_sha512_block(u64 h[8], const u8 *p)
{
    u64 w[80];
    u64 a, b, c, d, e, f, g, hh;
    int i;
    for (i = 0; i < 16; i++) {
        u64 v = 0;
        int j;
        for (j = 0; j < 8; j++)
            v = (v << 8) | p[8 * i + j];
        w[i] = v;
    }
    for (i = 16; i < 80; i++) {
        u64 s0 = TLS_R64(w[i - 15], 1) ^ TLS_R64(w[i - 15], 8) ^
                 (w[i - 15] >> 7);
        u64 s1 = TLS_R64(w[i - 2], 19) ^ TLS_R64(w[i - 2], 61) ^
                 (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = h[0]; b = h[1]; c = h[2]; d = h[3];
    e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (i = 0; i < 80; i++) {
        u64 S1 = TLS_R64(e, 14) ^ TLS_R64(e, 18) ^ TLS_R64(e, 41);
        u64 ch = (e & f) ^ (~e & g);
        u64 t1 = hh + S1 + ch + TLS_SHA512_K[i] + w[i];
        u64 S0 = TLS_R64(a, 28) ^ TLS_R64(a, 34) ^ TLS_R64(a, 39);
        u64 mj = (a & b) ^ (a & c) ^ (b & c);
        u64 t2 = S0 + mj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

static void tls_sha512_init(tls_sha512_ctx *c, int is384)
{
    static const u64 iv512[8] = {
        0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL,
        0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
        0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL,
        0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL,
    };
    static const u64 iv384[8] = {
        0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL,
        0x9159015a3070dd17ULL, 0x152fecd8f70e5939ULL,
        0x67332667ffc00b31ULL, 0x8eb44a8768581511ULL,
        0xdb0c2e0d64f98fa7ULL, 0x47b5481dbefa4fa4ULL,
    };
    int i;
    for (i = 0; i < 8; i++)
        c->h[i] = is384 ? iv384[i] : iv512[i];
    c->total = 0;
    c->buflen = 0;
    c->outlen = is384 ? 48 : 64;
}

static void tls_sha512_update(tls_sha512_ctx *c, const u8 *p,
                              int len)
{
    c->total += (u64)len;
    while (len > 0) {
        int take = 128 - c->buflen;
        int i;
        if (take > len)
            take = len;
        for (i = 0; i < take; i++)
            c->buf[c->buflen + i] = p[i];
        c->buflen += take;
        p += take;
        len -= take;
        if (c->buflen == 128) {
            tls_sha512_block(c->h, c->buf);
            c->buflen = 0;
        }
    }
}

static void tls_sha512_final(tls_sha512_ctx *c, u8 *out)
{
    u64 bits = c->total * 8;
    int i;
    c->buf[c->buflen++] = 0x80;
    if (c->buflen > 112) {
        while (c->buflen < 128)
            c->buf[c->buflen++] = 0;
        tls_sha512_block(c->h, c->buf);
        c->buflen = 0;
    }
    while (c->buflen < 112)
        c->buf[c->buflen++] = 0;
    for (i = 0; i < 8; i++)
        c->buf[112 + i] = 0;
    for (i = 0; i < 8; i++)
        c->buf[120 + i] = (u8)(bits >> (56 - 8 * i));
    tls_sha512_block(c->h, c->buf);
    for (i = 0; i < c->outlen; i++)
        out[i] = (u8)(c->h[i / 8] >> (56 - 8 * (i % 8)));
}

static void tls_sha512_copy(tls_sha512_ctx *d,
                            const tls_sha512_ctx *s)
{
    int i;
    for (i = 0; i < 8; i++)
        d->h[i] = s->h[i];
    d->total = s->total;
    for (i = 0; i < 128; i++)
        d->buf[i] = s->buf[i];
    d->buflen = s->buflen;
    d->outlen = s->outlen;
}

/* hash by TLS hash-algorithm id: 4=SHA-256, 5=SHA-384,
   6=SHA-512 (the signature_algorithms registry values) */
static int tls_hash(int alg, const u8 *p, int len, u8 *out)
{
    if (alg == 4) {
        tls_sha256(p, len, out);
        return 32;
    }
    if (alg == 5 || alg == 6) {
        tls_sha512_ctx c;
        tls_sha512_init(&c, alg == 5);
        tls_sha512_update(&c, p, len);
        tls_sha512_final(&c, out);
        return alg == 5 ? 48 : 64;
    }
    return -1;
}

/* ---------------- HMAC-SHA256 / HKDF / TLS PRF ------------ */

static void tls_hmac_sha256(const u8 *key, int klen,
                            const u8 *msg, int mlen, u8 out[32])
{
    u8 k0[64], pad[64], inner[32];
    tls_sha256_ctx c;
    int i;
    for (i = 0; i < 64; i++)
        k0[i] = 0;
    if (klen > 64)
        tls_sha256(key, klen, k0);
    else
        for (i = 0; i < klen; i++)
            k0[i] = key[i];
    for (i = 0; i < 64; i++)
        pad[i] = (u8)(k0[i] ^ 0x36);
    tls_sha256_init(&c);
    tls_sha256_update(&c, pad, 64);
    tls_sha256_update(&c, msg, mlen);
    tls_sha256_final(&c, inner);
    for (i = 0; i < 64; i++)
        pad[i] = (u8)(k0[i] ^ 0x5c);
    tls_sha256_init(&c);
    tls_sha256_update(&c, pad, 64);
    tls_sha256_update(&c, inner, 32);
    tls_sha256_final(&c, out);
}

/* two-segment variant: HMAC over a||b without copying */
static void tls_hmac_sha256_2(const u8 *key, int klen,
                              const u8 *a, int alen,
                              const u8 *b, int blen, u8 out[32])
{
    u8 k0[64], pad[64], inner[32];
    tls_sha256_ctx c;
    int i;
    for (i = 0; i < 64; i++)
        k0[i] = 0;
    if (klen > 64)
        tls_sha256(key, klen, k0);
    else
        for (i = 0; i < klen; i++)
            k0[i] = key[i];
    for (i = 0; i < 64; i++)
        pad[i] = (u8)(k0[i] ^ 0x36);
    tls_sha256_init(&c);
    tls_sha256_update(&c, pad, 64);
    if (a)
        tls_sha256_update(&c, a, alen);
    if (b)
        tls_sha256_update(&c, b, blen);
    tls_sha256_final(&c, inner);
    for (i = 0; i < 64; i++)
        pad[i] = (u8)(k0[i] ^ 0x5c);
    tls_sha256_init(&c);
    tls_sha256_update(&c, pad, 64);
    tls_sha256_update(&c, inner, 32);
    tls_sha256_final(&c, out);
}

/* HKDF (RFC 5869) over HMAC-SHA256 */
static void tls_hkdf(const u8 *salt, int slen, const u8 *ikm,
                     int ilen, const u8 *info, int infolen,
                     u8 *out, int outlen)
{
    u8 prk[32], t[32];
    int tlen = 0, done = 0;
    u8 ctr = 1;
    if (!salt) {
        static const u8 zero[32] = {0};
        salt = zero;
        slen = 32;
    }
    tls_hmac_sha256(salt, slen, ikm, ilen, prk);
    while (done < outlen) {
        /* T(i) = HMAC(prk, T(i-1) || info || i) */
        u8 k0[64], pad[64], inner[32];
        tls_sha256_ctx c;
        int i;
        for (i = 0; i < 64; i++)
            k0[i] = 0;
        for (i = 0; i < 32; i++)
            k0[i] = prk[i];
        for (i = 0; i < 64; i++)
            pad[i] = (u8)(k0[i] ^ 0x36);
        tls_sha256_init(&c);
        tls_sha256_update(&c, pad, 64);
        if (tlen)
            tls_sha256_update(&c, t, tlen);
        if (info)
            tls_sha256_update(&c, info, infolen);
        tls_sha256_update(&c, &ctr, 1);
        tls_sha256_final(&c, inner);
        for (i = 0; i < 64; i++)
            pad[i] = (u8)(k0[i] ^ 0x5c);
        tls_sha256_init(&c);
        tls_sha256_update(&c, pad, 64);
        tls_sha256_update(&c, inner, 32);
        tls_sha256_final(&c, t);
        tlen = 32;
        ctr++;
        {
            int take = outlen - done < 32 ? outlen - done : 32;
            int i2;
            for (i2 = 0; i2 < take; i2++)
                out[done + i2] = t[i2];
            done += take;
        }
    }
}

static int tls_slen(const char *s)
{
    int n = 0;
    while (s[n])
        n++;
    return n;
}

/* TLS 1.2 PRF with SHA-256 (RFC 5246 section 5):
   PRF(secret, label, seed) = P_SHA256(secret, label || seed) */
static void tls_prf(const u8 *secret, int slen, const char *label,
                    const u8 *seed, int seedlen, u8 *out,
                    int outlen)
{
    u8 a[32];
    int done = 0;
    /* A(1) = HMAC(secret, label || seed) */
    tls_hmac_sha256_2(secret, slen, (const u8 *)label,
                      (int)tls_slen(label), seed, seedlen, a);
    while (done < outlen) {
        u8 o[32];
        /* out block = HMAC(secret, A(i) || label || seed) */
        u8 k0[64], pad[64], inner[32];
        tls_sha256_ctx c;
        int i;
        for (i = 0; i < 64; i++)
            k0[i] = 0;
        if (slen > 64)
            tls_sha256(secret, slen, k0);
        else
            for (i = 0; i < slen; i++)
                k0[i] = secret[i];
        for (i = 0; i < 64; i++)
            pad[i] = (u8)(k0[i] ^ 0x36);
        tls_sha256_init(&c);
        tls_sha256_update(&c, pad, 64);
        tls_sha256_update(&c, a, 32);
        tls_sha256_update(&c, (const u8 *)label,
                          (int)tls_slen(label));
        if (seed)
            tls_sha256_update(&c, seed, seedlen);
        tls_sha256_final(&c, inner);
        for (i = 0; i < 64; i++)
            pad[i] = (u8)(k0[i] ^ 0x5c);
        tls_sha256_init(&c);
        tls_sha256_update(&c, pad, 64);
        tls_sha256_update(&c, inner, 32);
        tls_sha256_final(&c, o);
        {
            int take = outlen - done < 32 ? outlen - done : 32;
            int i2;
            for (i2 = 0; i2 < take; i2++)
                out[done + i2] = o[i2];
            done += take;
        }
        if (done < outlen)
            tls_hmac_sha256(secret, slen, a, 32, a);
    }
}

/* ---------------- TLS 1.3 key schedule (RFC 8446) -------
   Hash-generic over SHA-256 (alg 4, suite 0x1301) and
   SHA-384 (alg 5, suite 0x1302): HMAC, HKDF-Extract,
   HKDF-Expand, HKDF-Expand-Label and Derive-Secret. */

static int tls13_hlen(int alg)
{
    return alg == 5 ? 48 : 32;
}

/* one-shot HMAC-SHA384 over up to three segments */
static void tls_hmac384(const u8 *key, int klen, const u8 *a,
                        int alen, const u8 *b, int blen,
                        const u8 *m, int mlen, u8 out[48])
{
    u8 k0[128], pad[128], inner[48];
    tls_sha512_ctx c;
    int i;
    for (i = 0; i < 128; i++)
        k0[i] = 0;
    if (klen > 128) {
        tls_sha512_ctx h;
        tls_sha512_init(&h, 1);
        tls_sha512_update(&h, key, klen);
        tls_sha512_final(&h, k0);
    } else {
        for (i = 0; i < klen; i++)
            k0[i] = key[i];
    }
    for (i = 0; i < 128; i++)
        pad[i] = (u8)(k0[i] ^ 0x36);
    tls_sha512_init(&c, 1);
    tls_sha512_update(&c, pad, 128);
    if (a)
        tls_sha512_update(&c, a, alen);
    if (b)
        tls_sha512_update(&c, b, blen);
    if (m)
        tls_sha512_update(&c, m, mlen);
    tls_sha512_final(&c, inner);
    for (i = 0; i < 128; i++)
        pad[i] = (u8)(k0[i] ^ 0x5c);
    tls_sha512_init(&c, 1);
    tls_sha512_update(&c, pad, 128);
    tls_sha512_update(&c, inner, 48);
    tls_sha512_final(&c, out);
}

/* HMAC with the suite hash over a single segment */
static void tls13_hmac(int alg, const u8 *key, int klen,
                       const u8 *msg, int mlen, u8 *out)
{
    if (alg == 5)
        tls_hmac384(key, klen, msg, mlen, 0, 0, 0, 0, out);
    else
        tls_hmac_sha256(key, klen, msg, mlen, out);
}

/* HKDF-Extract (RFC 5869) with the suite hash; a NULL salt
   means a string of Hash.length zeros */
static void tls13_extract(int alg, const u8 *salt, int slen,
                          const u8 *ikm, int ilen, u8 *out)
{
    u8 zero[48];
    int i, hl = tls13_hlen(alg);
    if (!salt) {
        for (i = 0; i < hl; i++)
            zero[i] = 0;
        salt = zero;
        slen = hl;
    }
    tls13_hmac(alg, salt, slen, ikm, ilen, out);
}

/* HKDF-Expand (RFC 5869) with the suite hash */
static void tls13_expand(int alg, const u8 *prk,
                         const u8 *info, int infolen, u8 *out,
                         int outlen)
{
    u8 t[48], msg[48 + 96 + 1];
    int tlen = 0, done = 0, hl = tls13_hlen(alg);
    u8 ctr = 1;
    while (done < outlen) {
        int ml = 0, i, take;
        for (i = 0; i < tlen; i++)
            msg[ml++] = t[i];
        for (i = 0; i < infolen; i++)
            msg[ml++] = info[i];
        msg[ml++] = ctr;
        tls13_hmac(alg, prk, hl, msg, ml, t);
        tlen = hl;
        ctr++;
        take = outlen - done < hl ? outlen - done : hl;
        for (i = 0; i < take; i++)
            out[done + i] = t[i];
        done += take;
    }
}

/* HKDF-Expand-Label (RFC 8446 7.1):
   HkdfLabel = uint16 length || "tls13 " + label ||
   context, the two variable fields length-prefixed */
static void tls13_expand_label(int alg, const u8 *secret,
                               const char *label,
                               const u8 *ctx, int ctxlen,
                               u8 *out, int outlen)
{
    u8 info[96];
    int n = 0, i, ll = tls_slen(label);
    info[n++] = (u8)(outlen >> 8);
    info[n++] = (u8)outlen;
    info[n++] = (u8)(6 + ll);
    {
        static const char pre[6] = {'t', 'l', 's', '1', '3', ' '};
        for (i = 0; i < 6; i++)
            info[n++] = (u8)pre[i];
    }
    for (i = 0; i < ll; i++)
        info[n++] = (u8)label[i];
    info[n++] = (u8)ctxlen;
    for (i = 0; i < ctxlen; i++)
        info[n++] = ctx[i];
    tls13_expand(alg, secret, info, n, out, outlen);
}

/* Derive-Secret (RFC 8446 7.1): the context is a transcript
   hash (Hash.length bytes) */
static void tls13_derive_secret(int alg, const u8 *secret,
                                const char *label,
                                const u8 *thash, u8 *out)
{
    tls13_expand_label(alg, secret, label, thash,
                       tls13_hlen(alg), out, tls13_hlen(alg));
}

/* ---------------- AES (FIPS-197), encrypt only -------------
   GCM never decrypts blocks, so only the forward cipher is
   implemented. Tables are generated once from the GF(2^8)
   definition, the same approach as the vault's AES in ui.c. */

static u8 tls_sbox[256];
static int tls_sbox_ready;

static u8 tls_xtime(u8 x)
{
    return (u8)((x << 1) ^ ((x & 0x80) ? 0x1b : 0x00));
}

static u8 tls_gf_mul(u8 a, u8 b)
{
    u8 r = 0;
    while (b) {
        if (b & 1)
            r ^= a;
        a = tls_xtime(a);
        b >>= 1;
    }
    return r;
}

static void tls_aes_init(void)
{
    int i, j;
    if (tls_sbox_ready)
        return;
    for (i = 0; i < 256; i++) {
        u8 inv = 0;
        if (i != 0) {
            /* multiplicative inverse by brute force - once,
               at first use, 256x256 worst case */
            for (j = 1; j < 256; j++)
                if (tls_gf_mul((u8)i, (u8)j) == 1) {
                    inv = (u8)j;
                    break;
                }
        }
        {
            u8 x = inv, s = inv;
            for (j = 0; j < 4; j++) {
                x = (u8)((x << 1) | (x >> 7));
                s ^= x;
            }
            tls_sbox[i] = (u8)(s ^ 0x63);
        }
    }
    tls_sbox_ready = 1;
}

typedef struct {
    u8 rk[240]; /* up to AES-256: 15 round keys */
    int rounds; /* 10 or 14 */
} tls_aes_ctx;

static void tls_aes_expand(tls_aes_ctx *c, const u8 *key,
                           int klen)
{
    static const u8 rcon[10] = {0x01, 0x02, 0x04, 0x08, 0x10,
                                0x20, 0x40, 0x80, 0x1b, 0x36};
    int nk = klen / 4, nr = nk + 6, i, j;
    tls_aes_init();
    for (i = 0; i < klen; i++)
        c->rk[i] = key[i];
    for (i = nk; i < 4 * (nr + 1); i++) {
        u8 t[4];
        for (j = 0; j < 4; j++)
            t[j] = c->rk[4 * (i - 1) + j];
        if (i % nk == 0) {
            u8 x = t[0];
            t[0] = (u8)(tls_sbox[t[1]] ^ rcon[i / nk - 1]);
            t[1] = tls_sbox[t[2]];
            t[2] = tls_sbox[t[3]];
            t[3] = tls_sbox[x];
        } else if (nk > 6 && i % nk == 4) {
            for (j = 0; j < 4; j++)
                t[j] = tls_sbox[t[j]];
        }
        for (j = 0; j < 4; j++)
            c->rk[4 * i + j] = (u8)(c->rk[4 * (i - nk) + j] ^ t[j]);
    }
    c->rounds = nr;
}

static void tls_aes_encrypt(const tls_aes_ctx *c, const u8 in[16],
                            u8 out[16])
{
    u8 s[16];
    int i, r;
    for (i = 0; i < 16; i++)
        s[i] = (u8)(in[i] ^ c->rk[i]);
    for (r = 1; r <= c->rounds; r++) {
        u8 t[16];
        for (i = 0; i < 16; i++)
            s[i] = tls_sbox[s[i]];
        /* ShiftRows: state is column-major, s[4*col + row] */
        for (i = 0; i < 16; i++) {
            int row = i % 4, col = i / 4;
            t[i] = s[4 * ((col + row) % 4) + row];
        }
        for (i = 0; i < 16; i++)
            s[i] = t[i];
        if (r < c->rounds) {
            for (i = 0; i < 4; i++) { /* per column */
                u8 *x = s + 4 * i;
                u8 a0 = x[0], a1 = x[1], a2 = x[2], a3 = x[3];
                x[0] = (u8)(tls_gf_mul(a0, 2) ^ tls_gf_mul(a1, 3) ^
                            a2 ^ a3);
                x[1] = (u8)(a0 ^ tls_gf_mul(a1, 2) ^
                            tls_gf_mul(a2, 3) ^ a3);
                x[2] = (u8)(a0 ^ a1 ^ tls_gf_mul(a2, 2) ^
                            tls_gf_mul(a3, 3));
                x[3] = (u8)(tls_gf_mul(a0, 3) ^ a1 ^ a2 ^
                            tls_gf_mul(a3, 2));
            }
        }
        for (i = 0; i < 16; i++)
            s[i] ^= c->rk[16 * r + i];
    }
    for (i = 0; i < 16; i++)
        out[i] = s[i];
}

/* ---------------- AES-GCM (SP 800-38D) -------------------- */

static void tls_gf128_mul(u8 x[16], const u8 y[16])
{
    u8 z[16], v[16];
    int i, j;
    for (i = 0; i < 16; i++) {
        z[i] = 0;
        v[i] = y[i];
    }
    for (i = 0; i < 128; i++) {
        if ((x[i / 8] >> (7 - i % 8)) & 1) {
            for (j = 0; j < 16; j++)
                z[j] ^= v[j];
        }
        {
            int lsb = v[15] & 1;
            for (j = 15; j > 0; j--)
                v[j] = (u8)((v[j] >> 1) | (v[j - 1] << 7));
            v[0] >>= 1;
            if (lsb)
                v[0] ^= 0xe1;
        }
    }
    for (i = 0; i < 16; i++)
        x[i] = z[i];
}

typedef struct {
    tls_aes_ctx aes;
    u8 h[16];
} tls_gcm_ctx;

static void tls_gcm_init(tls_gcm_ctx *g, const u8 *key, int klen)
{
    static const u8 zero[16] = {0};
    tls_aes_expand(&g->aes, key, klen);
    tls_aes_encrypt(&g->aes, zero, g->h);
}

static void tls_ghash(tls_gcm_ctx *g, const u8 *aad, int alen,
                      const u8 *ct, int clen, u8 tag[16])
{
    u8 y[16];
    int i, n;
    for (i = 0; i < 16; i++)
        y[i] = 0;
    for (n = 0; n < alen; n += 16) {
        int take = alen - n < 16 ? alen - n : 16;
        for (i = 0; i < take; i++)
            y[i] ^= aad[n + i];
        tls_gf128_mul(y, g->h);
    }
    for (n = 0; n < clen; n += 16) {
        int take = clen - n < 16 ? clen - n : 16;
        for (i = 0; i < take; i++)
            y[i] ^= ct[n + i];
        tls_gf128_mul(y, g->h);
    }
    {
        u8 lb[16];
        u64 ab = (u64)alen * 8, cb = (u64)clen * 8;
        for (i = 0; i < 8; i++) {
            lb[i] = (u8)(ab >> (56 - 8 * i));
            lb[8 + i] = (u8)(cb >> (56 - 8 * i));
        }
        for (i = 0; i < 16; i++)
            y[i] ^= lb[i];
        tls_gf128_mul(y, g->h);
    }
    for (i = 0; i < 16; i++)
        tag[i] = y[i];
}

/* one GCM operation with a 12-byte nonce: encrypt or decrypt
   (the same CTR pass), and produce/consume the 16-byte tag.
   Returns 0 on success; on decrypt, -1 when the tag differs. */
static int tls_gcm_crypt(tls_gcm_ctx *g, const u8 nonce[12],
                         const u8 *aad, int alen, const u8 *in,
                         int len, u8 *out, u8 tag[16], int enc)
{
    u8 j0[16], ctr[16], s[16], ks[16];
    int i, n;
    for (i = 0; i < 12; i++) {
        j0[i] = nonce[i];
        ctr[i] = nonce[i];
    }
    j0[12] = 0; j0[13] = 0; j0[14] = 0; j0[15] = 1;
    ctr[12] = 0; ctr[13] = 0; ctr[14] = 0; ctr[15] = 1;
    tls_aes_encrypt(&g->aes, j0, s);
    if (!enc) {
        u8 want[16];
        tls_ghash(g, aad, alen, in, len, want);
        for (i = 0; i < 16; i++)
            want[i] ^= s[i];
        for (i = 0; i < 16; i++)
            if (want[i] != tag[i])
                return -1;
    }
    for (n = 0; n < len; n += 16) {
        int take = len - n < 16 ? len - n : 16;
        u32 c;
        /* increment the low 32 bits of the counter */
        c = ((u32)ctr[12] << 24) | ((u32)ctr[13] << 16) |
            ((u32)ctr[14] << 8) | ctr[15];
        c++;
        ctr[12] = (u8)(c >> 24);
        ctr[13] = (u8)(c >> 16);
        ctr[14] = (u8)(c >> 8);
        ctr[15] = (u8)c;
        tls_aes_encrypt(&g->aes, ctr, ks);
        for (i = 0; i < take; i++)
            out[n + i] = (u8)(in[n + i] ^ ks[i]);
    }
    if (enc) {
        tls_ghash(g, aad, alen, out, len, tag);
        for (i = 0; i < 16; i++)
            tag[i] ^= s[i];
    }
    return 0;
}

/* ---------------- 256-bit modular arithmetic ---------------
   Little-endian u32 limbs. The modulus is a parameter
   throughout: the same code serves the P-256 field prime
   and the group order. Multiplication is schoolbook into
   512 bits followed by a Barrett reduction (TLS-S4: the
   original bit-serial reduction cost ~20k limb ops per
   mulmod and made a guest handshake ~650 ms under TCG,
   ~400 ms of it in the two P-256/X25519 scalar
   multiplications; Barrett brings a mulmod to ~600 limb
   ops. Validated against the bit-serial reference by a
   host fuzz over all three moduli plus the usual vector
   and live-handshake suites). */

/* ------------- ChaCha20-Poly1305 (RFC 8439) --------------
   TLS-S5: the third TLS 1.3 AEAD (suite 0x1303). ChaCha20
   stream cipher (2.3/2.4), Poly1305 one-time authenticator
   (2.5, 26-bit limb form), combined per the AEAD
   construction of 2.8: the Poly1305 one-time key is the
   first 32 bytes of the counter-0 ChaCha20 block, the
   stream starts at counter 1, and the MAC covers
   aad || pad16 || ciphertext || pad16 || le64 lengths.
   Host-validated before guest use against the RFC 8439
   published vectors, a from-the-RFC pure-python reference
   over randomized cases, and openssl interop (s_server
   forcing TLS_CHACHA20_POLY1305_SHA256). */

static u32 tls_load32_le(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
           ((u32)p[3] << 24);
}

static void tls_store32_le(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

static void tls_store64_le(u8 *p, u64 v)
{
    int i;
    for (i = 0; i < 8; i++)
        p[i] = (u8)(v >> (8 * i));
}

#define TLS_CHACHA_QR(s, a, b, c, d)                              \
    do {                                                          \
        s[a] += s[b];                                             \
        s[d] ^= s[a];                                             \
        s[d] = (s[d] << 16) | (s[d] >> 16);                       \
        s[c] += s[d];                                             \
        s[b] ^= s[c];                                             \
        s[b] = (s[b] << 12) | (s[b] >> 20);                       \
        s[a] += s[b];                                             \
        s[d] ^= s[a];                                             \
        s[d] = (s[d] << 8) | (s[d] >> 24);                        \
        s[c] += s[d];                                             \
        s[b] ^= s[c];                                             \
        s[b] = (s[b] << 7) | (s[b] >> 25);                        \
    } while (0)

static void tls_chacha20_block(const u8 key[32], u32 counter,
                               const u8 nonce[12], u8 out[64])
{
    /* "expand 32-byte k" */
    static const u8 sigma[16] = {
        0x65, 0x78, 0x70, 0x61, 0x6e, 0x64, 0x20, 0x33,
        0x32, 0x2d, 0x62, 0x79, 0x74, 0x65, 0x20, 0x6b,
    };
    u32 st[16], w[16];
    int i;
    for (i = 0; i < 4; i++)
        st[i] = tls_load32_le(sigma + 4 * i);
    for (i = 0; i < 8; i++)
        st[4 + i] = tls_load32_le(key + 4 * i);
    st[12] = counter;
    for (i = 0; i < 3; i++)
        st[13 + i] = tls_load32_le(nonce + 4 * i);
    for (i = 0; i < 16; i++)
        w[i] = st[i];
    for (i = 0; i < 10; i++) {
        TLS_CHACHA_QR(w, 0, 4, 8, 12);
        TLS_CHACHA_QR(w, 1, 5, 9, 13);
        TLS_CHACHA_QR(w, 2, 6, 10, 14);
        TLS_CHACHA_QR(w, 3, 7, 11, 15);
        TLS_CHACHA_QR(w, 0, 5, 10, 15);
        TLS_CHACHA_QR(w, 1, 6, 11, 12);
        TLS_CHACHA_QR(w, 2, 7, 8, 13);
        TLS_CHACHA_QR(w, 3, 4, 9, 14);
    }
    for (i = 0; i < 16; i++)
        tls_store32_le(out + 4 * i, w[i] + st[i]);
}

static void tls_chacha20_xor(const u8 key[32], u32 counter,
                             const u8 nonce[12], const u8 *in,
                             int len, u8 *out)
{
    u8 block[64];
    int i, n;
    for (n = 0; n < len; n += 64) {
        int take = len - n < 64 ? len - n : 64;
        tls_chacha20_block(key, counter++, nonce, block);
        for (i = 0; i < take; i++)
            out[n + i] = (u8)(in[n + i] ^ block[i]);
    }
}

/* Poly1305 (RFC 8439 2.5) in 26-bit limbs: r is clamped at
   load time by the limb masks, the accumulator runs mod
   2^130 - 5 via the *5 wrap on the top limb's carry. */
typedef struct {
    u32 r[5];
    u32 h[5];
    u32 pad[4]; /* the s half of the key, as LE words */
    u8 buf[16];
    int buflen;
} tls_poly1305_ctx;

static void tls_poly1305_init(tls_poly1305_ctx *p,
                              const u8 key[32])
{
    u32 t0 = tls_load32_le(key + 0);
    u32 t1 = tls_load32_le(key + 4);
    u32 t2 = tls_load32_le(key + 8);
    u32 t3 = tls_load32_le(key + 12);
    int i;
    p->r[0] = t0 & 0x3ffffff;
    p->r[1] = ((t0 >> 26) | (t1 << 6)) & 0x3ffff03;
    p->r[2] = ((t1 >> 20) | (t2 << 12)) & 0x3ffc0ff;
    p->r[3] = ((t2 >> 14) | (t3 << 18)) & 0x3f03fff;
    p->r[4] = (t3 >> 8) & 0x00fffff;
    for (i = 0; i < 5; i++)
        p->h[i] = 0;
    for (i = 0; i < 4; i++)
        p->pad[i] = tls_load32_le(key + 16 + 4 * i);
    p->buflen = 0;
}

/* absorb one 16-byte block; full = the block carries its
   implicit 2^128 bit (a whole input block), otherwise the
   block is the final partial one and already holds the
   appended 0x01 byte inside data */
static void tls_poly1305_block(tls_poly1305_ctx *p,
                               const u8 *data, int full)
{
    u32 t0 = tls_load32_le(data + 0);
    u32 t1 = tls_load32_le(data + 4);
    u32 t2 = tls_load32_le(data + 8);
    u32 t3 = tls_load32_le(data + 12);
    u32 s1 = p->r[1] * 5, s2 = p->r[2] * 5;
    u32 s3 = p->r[3] * 5, s4 = p->r[4] * 5;
    u64 d0, d1, d2, d3, d4;
    u32 c;
    p->h[0] += t0 & 0x3ffffff;
    p->h[1] += ((t0 >> 26) | (t1 << 6)) & 0x3ffffff;
    p->h[2] += ((t1 >> 20) | (t2 << 12)) & 0x3ffffff;
    p->h[3] += ((t2 >> 14) | (t3 << 18)) & 0x3ffffff;
    p->h[4] += (t3 >> 8) + (full ? (1u << 24) : 0);
    d0 = (u64)p->h[0] * p->r[0] + (u64)p->h[1] * s4 +
         (u64)p->h[2] * s3 + (u64)p->h[3] * s2 +
         (u64)p->h[4] * s1;
    d1 = (u64)p->h[0] * p->r[1] + (u64)p->h[1] * p->r[0] +
         (u64)p->h[2] * s4 + (u64)p->h[3] * s3 +
         (u64)p->h[4] * s2;
    d2 = (u64)p->h[0] * p->r[2] + (u64)p->h[1] * p->r[1] +
         (u64)p->h[2] * p->r[0] + (u64)p->h[3] * s4 +
         (u64)p->h[4] * s3;
    d3 = (u64)p->h[0] * p->r[3] + (u64)p->h[1] * p->r[2] +
         (u64)p->h[2] * p->r[1] + (u64)p->h[3] * p->r[0] +
         (u64)p->h[4] * s4;
    d4 = (u64)p->h[0] * p->r[4] + (u64)p->h[1] * p->r[3] +
         (u64)p->h[2] * p->r[2] + (u64)p->h[3] * p->r[1] +
         (u64)p->h[4] * p->r[0];
    c = (u32)(d0 >> 26);
    p->h[0] = (u32)d0 & 0x3ffffff;
    d1 += c;
    c = (u32)(d1 >> 26);
    p->h[1] = (u32)d1 & 0x3ffffff;
    d2 += c;
    c = (u32)(d2 >> 26);
    p->h[2] = (u32)d2 & 0x3ffffff;
    d3 += c;
    c = (u32)(d3 >> 26);
    p->h[3] = (u32)d3 & 0x3ffffff;
    d4 += c;
    c = (u32)(d4 >> 26);
    p->h[4] = (u32)d4 & 0x3ffffff;
    p->h[0] += c * 5;
    c = p->h[0] >> 26;
    p->h[0] &= 0x3ffffff;
    p->h[1] += c;
}

static void tls_poly1305_update(tls_poly1305_ctx *p,
                                const u8 *msg, int len)
{
    int i;
    while (len > 0) {
        int take = 16 - p->buflen;
        if (take > len)
            take = len;
        for (i = 0; i < take; i++)
            p->buf[p->buflen + i] = msg[i];
        p->buflen += take;
        msg += take;
        len -= take;
        if (p->buflen == 16) {
            tls_poly1305_block(p, p->buf, 1);
            p->buflen = 0;
        }
    }
}

static void tls_poly1305_final(tls_poly1305_ctx *p, u8 tag[16])
{
    u32 g0, g1, g2, g3, g4, mask, c;
    u64 f;
    int i;
    if (p->buflen > 0) {
        p->buf[p->buflen] = 1;
        for (i = p->buflen + 1; i < 16; i++)
            p->buf[i] = 0;
        tls_poly1305_block(p, p->buf, 0);
        p->buflen = 0;
    }
    /* fully carry the accumulator */
    c = p->h[1] >> 26;
    p->h[1] &= 0x3ffffff;
    p->h[2] += c;
    c = p->h[2] >> 26;
    p->h[2] &= 0x3ffffff;
    p->h[3] += c;
    c = p->h[3] >> 26;
    p->h[3] &= 0x3ffffff;
    p->h[4] += c;
    c = p->h[4] >> 26;
    p->h[4] &= 0x3ffffff;
    p->h[0] += c * 5;
    c = p->h[0] >> 26;
    p->h[0] &= 0x3ffffff;
    p->h[1] += c;
    /* g = h + 5 - 2^130; take g instead of h iff h >= p
       (i.e. g did not borrow, g4's top bit clear) */
    g0 = p->h[0] + 5;
    c = g0 >> 26;
    g0 &= 0x3ffffff;
    g1 = p->h[1] + c;
    c = g1 >> 26;
    g1 &= 0x3ffffff;
    g2 = p->h[2] + c;
    c = g2 >> 26;
    g2 &= 0x3ffffff;
    g3 = p->h[3] + c;
    c = g3 >> 26;
    g3 &= 0x3ffffff;
    g4 = p->h[4] + c - (1u << 26);
    mask = (g4 >> 31) - 1; /* h >= p: all ones; h < p: 0 */
    g0 &= mask;
    g1 &= mask;
    g2 &= mask;
    g3 &= mask;
    g4 &= mask;
    mask = ~mask;
    p->h[0] = (p->h[0] & mask) | g0;
    p->h[1] = (p->h[1] & mask) | g1;
    p->h[2] = (p->h[2] & mask) | g2;
    p->h[3] = (p->h[3] & mask) | g3;
    p->h[4] = (p->h[4] & mask) | g4;
    /* serialize h little-endian and add the pad (s) */
    f = (u64)(p->h[0] | ((p->h[1] & 0x3f) << 26)) + p->pad[0];
    tls_store32_le(tag + 0, (u32)f);
    f = (u64)((p->h[1] >> 6) | ((p->h[2] & 0xfff) << 20)) +
        p->pad[1] + (f >> 32);
    tls_store32_le(tag + 4, (u32)f);
    f = (u64)((p->h[2] >> 12) | ((p->h[3] & 0x3ffff) << 14)) +
        p->pad[2] + (f >> 32);
    tls_store32_le(tag + 8, (u32)f);
    f = (u64)((p->h[3] >> 18) | ((p->h[4] & 0xffffff) << 8)) +
        p->pad[3] + (f >> 32);
    tls_store32_le(tag + 12, (u32)f);
}

static void tls_poly1305_mac(const u8 key[32], const u8 *msg,
                             int len, u8 tag[16])
{
    tls_poly1305_ctx p;
    tls_poly1305_init(&p, key);
    tls_poly1305_update(&p, msg, len);
    tls_poly1305_final(&p, tag);
}

/* the AEAD MAC input of RFC 8439 2.8, fed incrementally:
   aad || pad16 || ct || pad16 || le64(|aad|) || le64(|ct|) */
static void tls_chacha_aead_tag(const u8 pkey[32],
                                const u8 *aad, int alen,
                                const u8 *ct, int clen,
                                u8 tag[16])
{
    static const u8 zero16[16] = {0};
    u8 lens[16];
    tls_poly1305_ctx p;
    int pad;
    tls_poly1305_init(&p, pkey);
    tls_poly1305_update(&p, aad, alen);
    pad = (16 - (alen & 15)) & 15;
    if (pad)
        tls_poly1305_update(&p, zero16, pad);
    tls_poly1305_update(&p, ct, clen);
    pad = (16 - (clen & 15)) & 15;
    if (pad)
        tls_poly1305_update(&p, zero16, pad);
    tls_store64_le(lens, (u64)alen);
    tls_store64_le(lens + 8, (u64)clen);
    tls_poly1305_update(&p, lens, 16);
    tls_poly1305_final(&p, tag);
}

/* one ChaCha20-Poly1305 AEAD operation (RFC 8439 2.8):
   encrypt or decrypt in place-capable buffers, producing
   or consuming the 16-byte tag. Returns 0 on success; on
   decrypt, -1 when the tag differs (nothing is decrypted
   in that case, matching tls_gcm_crypt's discipline). */
static int tls_chacha_aead_crypt(const u8 key[32],
                                 const u8 nonce[12],
                                 const u8 *aad, int alen,
                                 const u8 *in, int len,
                                 u8 *out, u8 tag[16],
                                 int enc)
{
    u8 block[64], pkey[32];
    int i;
    tls_chacha20_block(key, 0, nonce, block);
    for (i = 0; i < 32; i++)
        pkey[i] = block[i];
    if (!enc) {
        u8 want[16];
        tls_chacha_aead_tag(pkey, aad, alen, in, len, want);
        for (i = 0; i < 16; i++)
            if (want[i] != tag[i])
                return -1;
        tls_chacha20_xor(key, 1, nonce, in, len, out);
        return 0;
    }
    tls_chacha20_xor(key, 1, nonce, in, len, out);
    tls_chacha_aead_tag(pkey, aad, alen, out, len, tag);
    return 0;
}

typedef struct {
    u32 v[8];
} tls_u256;

static void tls_u256_zero(tls_u256 *r)
{
    int i;
    for (i = 0; i < 8; i++)
        r->v[i] = 0;
}

static void tls_u256_copy(tls_u256 *d, const tls_u256 *s)
{
    int i;
    for (i = 0; i < 8; i++)
        d->v[i] = s->v[i];
}

static int tls_u256_iszero(const tls_u256 *a)
{
    u32 s = 0;
    int i;
    for (i = 0; i < 8; i++)
        s |= a->v[i];
    return s == 0;
}

static int tls_u256_cmp(const tls_u256 *a, const tls_u256 *b)
{
    int i;
    for (i = 7; i >= 0; i--) {
        if (a->v[i] != b->v[i])
            return a->v[i] > b->v[i] ? 1 : -1;
    }
    return 0;
}

static void tls_u256_from_bytes(tls_u256 *r, const u8 *be)
{
    int i;
    for (i = 0; i < 8; i++)
        r->v[i] = ((u32)be[28 - 4 * i] << 24) |
                  ((u32)be[29 - 4 * i] << 16) |
                  ((u32)be[30 - 4 * i] << 8) |
                  (u32)be[31 - 4 * i];
}

static void tls_u256_to_bytes(const tls_u256 *a, u8 *be)
{
    int i;
    for (i = 0; i < 8; i++) {
        be[28 - 4 * i] = (u8)(a->v[i] >> 24);
        be[29 - 4 * i] = (u8)(a->v[i] >> 16);
        be[30 - 4 * i] = (u8)(a->v[i] >> 8);
        be[31 - 4 * i] = (u8)a->v[i];
    }
}

/* r = a + b (mod m), inputs < m */
static void tls_u256_addmod(tls_u256 *r, const tls_u256 *a,
                            const tls_u256 *b, const tls_u256 *m)
{
    u64 carry = 0;
    u32 t[8];
    int i;
    for (i = 0; i < 8; i++) {
        u64 s = (u64)a->v[i] + b->v[i] + carry;
        t[i] = (u32)s;
        carry = s >> 32;
    }
    if (carry || tls_u256_cmp((const tls_u256 *)t, m) >= 0) {
        u64 bor = 0;
        for (i = 0; i < 8; i++) {
            u64 d = (u64)t[i] - m->v[i] - bor;
            t[i] = (u32)d;
            bor = (d >> 63) & 1;
        }
    }
    for (i = 0; i < 8; i++)
        r->v[i] = t[i];
}

/* r = a - b (mod m), inputs < m */
static void tls_u256_submod(tls_u256 *r, const tls_u256 *a,
                            const tls_u256 *b, const tls_u256 *m)
{
    u64 bor = 0;
    u32 t[8];
    int i;
    for (i = 0; i < 8; i++) {
        u64 d = (u64)a->v[i] - b->v[i] - bor;
        t[i] = (u32)d;
        bor = (d >> 63) & 1;
    }
    if (bor) {
        u64 carry = 0;
        for (i = 0; i < 8; i++) {
            u64 s = (u64)t[i] + m->v[i] + carry;
            t[i] = (u32)s;
            carry = s >> 32;
        }
    }
    for (i = 0; i < 8; i++)
        r->v[i] = t[i];
}

/* ---- Barrett reduction (TLS-S4) ----
   mu = floor(2^512 / m), computed once per modulus by a
   bit-serial division (513 steps, cached; only three
   moduli exist in this file: the P-256 prime, the P-256
   group order and the Curve25519 prime, all > 2^224 as
   HAC 14.42 requires). The cache is keyed by the full
   modulus value, so a miss only ever costs a recompute,
   never a wrong result. */
typedef struct {
    tls_u256 m;
    u32 mu[9]; /* 257 bits */
    int used;
} tls_barrett_ctx;
static tls_barrett_ctx g_barrett[4];

static void tls_barrett_compute(const tls_u256 *m, u32 mu[9])
{
    u32 r[9];
    int i, bit;
    for (i = 0; i < 9; i++) {
        r[i] = 0;
        mu[i] = 0;
    }
    for (bit = 512; bit >= 0; bit--) {
        u32 carry = (bit == 512) ? 1u : 0u;
        int ge, k;
        for (i = 0; i < 9; i++) {
            u32 nc = r[i] >> 31;
            r[i] = (r[i] << 1) | carry;
            carry = nc;
        }
        if (r[8]) {
            ge = 1;
        } else {
            ge = 1;
            for (k = 7; k >= 0; k--) {
                if (r[k] != m->v[k]) {
                    ge = r[k] > m->v[k];
                    break;
                }
            }
        }
        if (ge) {
            u64 bor = 0;
            for (i = 0; i < 8; i++) {
                u64 d = (u64)r[i] - m->v[i] - bor;
                r[i] = (u32)d;
                bor = (d >> 63) & 1;
            }
            r[8] -= (u32)bor;
            mu[bit / 32] |= 1u << (bit % 32);
        }
    }
}

static const u32 *tls_barrett_mu(const tls_u256 *m)
{
    int i, j;
    for (i = 0; i < 4; i++) {
        if (g_barrett[i].used) {
            int same = 1;
            for (j = 0; j < 8; j++)
                if (g_barrett[i].m.v[j] != m->v[j])
                    same = 0;
            if (same)
                return g_barrett[i].mu;
        }
    }
    for (i = 0; i < 4; i++)
        if (!g_barrett[i].used)
            break;
    if (i == 4)
        i = 0; /* full: evict slot 0 (recompute is safe) */
    g_barrett[i].m = *m;
    tls_barrett_compute(m, g_barrett[i].mu);
    g_barrett[i].used = 1;
    return g_barrett[i].mu;
}

/* r = a * b (mod m), inputs < m. Schoolbook product into
   512 bits, then Barrett (HAC 14.42, b = 2^32, k = 8):
   q3 = ((x >> 7 limbs) * mu) >> 9 limbs approximates
   x / m with an error of at most 2, absorbed by the
   final conditional subtractions. */
static void tls_u256_mulmod(tls_u256 *r, const tls_u256 *a,
                            const tls_u256 *b, const tls_u256 *m)
{
    u32 p[16];
    u32 q2[18];
    u32 t[9];
    const u32 *mu;
    int i, j;
    for (i = 0; i < 16; i++)
        p[i] = 0;
    for (i = 0; i < 8; i++) {
        u64 carry = 0;
        for (j = 0; j < 8; j++) {
            u64 s = (u64)a->v[i] * b->v[j] + p[i + j] + carry;
            p[i + j] = (u32)s;
            carry = s >> 32;
        }
        p[i + 8] = (u32)carry;
    }
    mu = tls_barrett_mu(m);
    /* q2 = (p >> 7 limbs) * mu; only limbs >= 9 of q2 are
       needed (q3), but the low limbs feed the carries of
       the high ones, so compute the full 9x9 product */
    for (i = 0; i < 18; i++)
        q2[i] = 0;
    for (i = 0; i < 9; i++) {
        u64 carry = 0;
        for (j = 0; j < 9; j++) {
            u64 s = (u64)p[7 + i] * mu[j] + q2[i + j] + carry;
            q2[i + j] = (u32)s;
            carry = s >> 32;
        }
        q2[i + 9] = (u32)carry;
    }
    /* t = p mod 2^288 - (q3 * m) mod 2^288, in 9 limbs;
       q3 occupies q2[9..17]. First the low 9 limbs of
       q3 * m by schoolbook (one product at a time, so the
       u64 accumulator cannot overflow). The subtraction
       is done modulo 2^288: when it underflows, the true
       value's +2^288 correction (HAC step 5) only affects
       limb 9, so the low 9 limbs are correct either way. */
    {
        u32 r2[9];
        u64 bor = 0;
        for (i = 0; i < 9; i++)
            r2[i] = 0;
        for (i = 0; i < 9; i++) {
            u64 carry = 0;
            for (j = 0; j < 8 && i + j < 9; j++) {
                u64 s = (u64)q2[9 + i] * m->v[j] + r2[i + j] +
                        carry;
                r2[i + j] = (u32)s;
                carry = s >> 32;
            }
            /* the row's final carry lands at limb i + 8:
               kept when it is limb 8 (i == 0), beyond the
               window otherwise */
            if (i + 8 < 9)
                r2[i + 8] += (u32)carry;
        }
        for (i = 0; i < 9; i++) {
            u64 d = (u64)p[i] - r2[i] - bor;
            t[i] = (u32)d;
            bor = (d >> 63) & 1;
        }
    }
    /* while t >= m (as a 9-limb value), subtract m */
    for (;;) {
        int ge;
        if (t[8]) {
            ge = 1;
        } else {
            ge = 1;
            for (i = 7; i >= 0; i--) {
                if (t[i] != m->v[i]) {
                    ge = t[i] > m->v[i];
                    break;
                }
            }
        }
        if (!ge)
            break;
        {
            u64 bor = 0;
            for (i = 0; i < 8; i++) {
                u64 d = (u64)t[i] - m->v[i] - bor;
                t[i] = (u32)d;
                bor = (d >> 63) & 1;
            }
            t[8] -= (u32)bor;
        }
    }
    for (i = 0; i < 8; i++)
        r->v[i] = t[i];
}

/* r = a^(m-2) (mod m); m must be prime (both P-256 moduli
   are). a must be nonzero. */
static void tls_u256_invmod(tls_u256 *r, const tls_u256 *a,
                            const tls_u256 *m)
{
    tls_u256 e, res, base;
    int i, bit;
    /* e = m - 2 */
    {
        u64 bor = 2;
        for (i = 0; i < 8; i++) {
            u64 d = (u64)m->v[i] - bor;
            e.v[i] = (u32)d;
            bor = (d >> 63) & 1;
        }
    }
    tls_u256_zero(&res);
    res.v[0] = 1;
    tls_u256_copy(&base, a);
    for (bit = 0; bit < 256; bit++) {
        if ((e.v[bit / 32] >> (bit % 32)) & 1) {
            tls_u256 tmp;
            tls_u256_mulmod(&tmp, &res, &base, m);
            tls_u256_copy(&res, &tmp);
        }
        {
            tls_u256 tmp;
            tls_u256_mulmod(&tmp, &base, &base, m);
            tls_u256_copy(&base, &tmp);
        }
    }
    *r = res;
}

/* ---------------- big integers for RSA ---------------------
   Fixed capacity 4096 bits. modexp by double-and-add over
   the exponent bits with addmod/dblmod steps - again small
   and obviously correct over fast; a verify exponent is
   tiny (3 or 65537 in practice), so the cost is a dozen
   mulmods of the modulus size. */

#define TLS_BIG_LIMBS 128 /* 4096 bits */

typedef struct {
    u32 v[TLS_BIG_LIMBS];
    int n; /* limbs in use */
} tls_big;

static void tls_big_copy(tls_big *d, const tls_big *s)
{
    int i;
    for (i = 0; i < TLS_BIG_LIMBS; i++)
        d->v[i] = s->v[i];
    d->n = s->n;
}

static void tls_big_from_bytes(tls_big *r, const u8 *be, int len)
{
    int i;
    for (i = 0; i < TLS_BIG_LIMBS; i++)
        r->v[i] = 0;
    r->n = (len + 3) / 4;
    if (r->n > TLS_BIG_LIMBS)
        r->n = TLS_BIG_LIMBS;
    for (i = 0; i < len; i++) {
        int limb = i / 4;
        if (limb >= TLS_BIG_LIMBS)
            break;
        r->v[limb] |= (u32)be[len - 1 - i] << (8 * (i % 4));
    }
    while (r->n > 1 && r->v[r->n - 1] == 0)
        r->n--;
}

static void tls_big_to_bytes(const tls_big *a, u8 *be, int len)
{
    int i;
    for (i = 0; i < len; i++) {
        int limb = i / 4;
        be[len - 1 - i] = limb < a->n
                              ? (u8)(a->v[limb] >> (8 * (i % 4)))
                              : 0;
    }
}

static int tls_big_cmp(const tls_big *a, const tls_big *b)
{
    int i, n = a->n > b->n ? a->n : b->n;
    for (i = n - 1; i >= 0; i--) {
        u32 av = i < a->n ? a->v[i] : 0;
        u32 bv = i < b->n ? b->v[i] : 0;
        if (av != bv)
            return av > bv ? 1 : -1;
    }
    return 0;
}

/* r = a - b; requires a >= b (values viewed at n limbs) */
static void tls_big_sub(tls_big *r, const tls_big *a,
                        const tls_big *b, int n)
{
    u64 bor = 0;
    int i;
    for (i = 0; i < n; i++) {
        u64 av = i < a->n ? a->v[i] : 0;
        u64 bv = i < b->n ? b->v[i] : 0;
        u64 d = av - bv - bor;
        r->v[i] = (u32)d;
        bor = (d >> 63) & 1;
    }
    r->n = n;
    while (r->n > 1 && r->v[r->n - 1] == 0)
        r->n--;
}

/* r = (a + b) mod m, inputs < m */
static void tls_big_addmod(tls_big *r, const tls_big *a,
                           const tls_big *b, const tls_big *m)
{
    int n = m->n, i;
    u64 carry = 0;
    u32 t[TLS_BIG_LIMBS + 1];
    for (i = 0; i < n; i++) {
        u64 av = i < a->n ? a->v[i] : 0;
        u64 bv = i < b->n ? b->v[i] : 0;
        u64 s = av + bv + carry;
        t[i] = (u32)s;
        carry = s >> 32;
    }
    t[n] = (u32)carry;
    if (carry) {
        tls_big tmp, sub;
        int j;
        for (j = 0; j < n; j++)
            tmp.v[j] = t[j];
        tmp.n = n;
        tls_big_sub(&sub, &tmp, m, n);
        for (j = 0; j < n; j++)
            r->v[j] = sub.v[j];
        r->n = sub.n;
    } else {
        tls_big tmp;
        int j;
        for (j = 0; j < n; j++)
            tmp.v[j] = t[j];
        tmp.n = n;
        if (tls_big_cmp(&tmp, m) >= 0) {
            tls_big sub;
            tls_big_sub(&sub, &tmp, m, n);
            for (j = 0; j < n; j++)
                r->v[j] = sub.v[j];
            r->n = sub.n;
        } else {
            for (j = 0; j < n; j++)
                r->v[j] = tmp.v[j];
            r->n = tmp.n;
        }
    }
    while (r->n > 1 && r->v[r->n - 1] == 0)
        r->n--;
}

/* r = (2a) mod m, a < m */
static void tls_big_dblmod(tls_big *r, const tls_big *a,
                           const tls_big *m)
{
    tls_big_addmod(r, a, a, m);
}

/* r = a * b mod m, inputs < m, via double-and-add over the
   bits of b */
static void tls_big_mulmod(tls_big *r, const tls_big *a,
                           const tls_big *b, const tls_big *m)
{
    tls_big acc, aa;
    int bit, top = b->n * 32 - 1;
    while (top > 0 && !((b->v[top / 32] >> (top % 32)) & 1))
        top--;
    acc.n = 1;
    acc.v[0] = 0;
    tls_big_copy(&aa, a);
    for (bit = 0; bit <= top; bit++) {
        if ((b->v[bit / 32] >> (bit % 32)) & 1) {
            tls_big t;
            tls_big_addmod(&t, &acc, &aa, m);
            tls_big_copy(&acc, &t);
        }
        if (bit < top) {
            tls_big t;
            tls_big_dblmod(&t, &aa, m);
            tls_big_copy(&aa, &t);
        }
    }
    tls_big_copy(r, &acc);
}

/* ---- Montgomery multiplication (TLS-S4) ----
   For odd moduli (every RSA modulus), modexp below runs
   in the Montgomery domain: with R = 2^(32n) (n = limb
   count of m), a product costs one schoolbook multiply
   plus one schoolbook reduction pass - about 9k limb ops
   for a 2048-bit modulus, against ~700k for the
   double-and-add tls_big_mulmod it replaces. The slow
   path is kept for setup (one multiply) and as the
   fallback for even moduli. Validated by host fuzz
   against python pow() and by the RSA/PSS verify vectors
   and live handshakes of the host suite. */

/* r = a * b * R^-1 mod m; inputs < m, m odd */
static void tls_big_montmul(tls_big *r, const tls_big *a,
                            const tls_big *b, const tls_big *m,
                            u32 minv)
{
    int n = m->n, i, j;
    u32 t[2 * TLS_BIG_LIMBS + 2];
    for (i = 0; i < 2 * n + 2; i++)
        t[i] = 0;
    for (i = 0; i < n; i++) {
        u64 carry = 0;
        u32 av = i < a->n ? a->v[i] : 0;
        for (j = 0; j < n; j++) {
            u64 s = (u64)av * (j < b->n ? b->v[j] : 0) +
                    t[i + j] + carry;
            t[i + j] = (u32)s;
            carry = s >> 32;
        }
        t[i + n] = (u32)carry;
    }
    for (i = 0; i < n; i++) {
        u32 u = t[i] * minv;
        u64 carry = 0;
        int k;
        for (j = 0; j < n; j++) {
            u64 s = (u64)u * m->v[j] + t[i + j] + carry;
            t[i + j] = (u32)s;
            carry = s >> 32;
        }
        k = i + n;
        while (carry) {
            u64 s = (u64)t[k] + carry;
            t[k] = (u32)s;
            carry = s >> 32;
            k++;
        }
    }
    /* result in t[n..2n]; it is < 2m */
    r->n = n + 1;
    for (i = 0; i <= n; i++)
        r->v[i] = t[n + i];
    for (i = n + 1; i < TLS_BIG_LIMBS; i++)
        r->v[i] = 0;
    while (r->n > 1 && r->v[r->n - 1] == 0)
        r->n--;
    while (tls_big_cmp(r, m) >= 0) {
        tls_big sub;
        tls_big_sub(&sub, r, m, r->n);
        tls_big_copy(r, &sub);
    }
}

/* -m^-1 mod 2^32 for odd m (Newton, 5 doublings of the
   precision: 1 -> 2 -> 4 -> 8 -> 16 -> 32 bits) */
static u32 tls_big_minv(const tls_big *m)
{
    u32 x = 1;
    int i;
    for (i = 0; i < 5; i++)
        x = x * (2 - m->v[0] * x);
    return 0u - x; /* -x mod 2^32, unsigned wrap */
}

/* r = base^e mod m; e given as bytes (any length up to the
   modulus size), scanned MSB-first */
static void tls_big_modexp(tls_big *r, const tls_big *base,
                           const u8 *e, int elen,
                           const tls_big *m)
{
    tls_big acc, b;
    int i, bit, started = 0;
    int mont = (m->v[0] & 1) != 0;
    u32 minv = 0;
    if (mont) {
        tls_big rm, t;
        int k;
        minv = tls_big_minv(m);
        /* rm = R mod m, by doubling 1 exactly 32n times */
        rm.n = 1;
        rm.v[0] = 1;
        for (i = 1; i < TLS_BIG_LIMBS; i++)
            rm.v[i] = 0;
        for (k = 0; k < 32 * m->n; k++) {
            tls_big_dblmod(&t, &rm, m);
            tls_big_copy(&rm, &t);
        }
        /* acc = mont(1) = R mod m; b = mont(base) via one
           slow-path multiply by rm */
        tls_big_copy(&acc, &rm);
        tls_big_mulmod(&t, base, &rm, m);
        tls_big_copy(&b, &t);
    } else {
        acc.n = 1;
        acc.v[0] = 1;
        for (i = 1; i < TLS_BIG_LIMBS; i++)
            acc.v[i] = 0;
        tls_big_copy(&b, base);
    }
    for (i = 0; i < elen; i++) {
        for (bit = 7; bit >= 0; bit--) {
            int set = (e[i] >> bit) & 1;
            if (!started && !set)
                continue;
            if (started) {
                tls_big t;
                if (mont)
                    tls_big_montmul(&t, &acc, &acc, m, minv);
                else
                    tls_big_mulmod(&t, &acc, &acc, m);
                tls_big_copy(&acc, &t);
            }
            started = 1;
            if (set) {
                tls_big t;
                if (mont)
                    tls_big_montmul(&t, &acc, &b, m, minv);
                else
                    tls_big_mulmod(&t, &acc, &b, m);
                tls_big_copy(&acc, &t);
            }
        }
    }
    if (!started) { /* e == 0 */
        acc.n = 1;
        acc.v[0] = 1;
        for (i = 1; i < TLS_BIG_LIMBS; i++)
            acc.v[i] = 0;
    } else if (mont) {
        tls_big one, t;
        one.n = 1;
        one.v[0] = 1;
        for (i = 1; i < TLS_BIG_LIMBS; i++)
            one.v[i] = 0;
        tls_big_montmul(&t, &acc, &one, m, minv);
        tls_big_copy(&acc, &t);
    }
    tls_big_copy(r, &acc);
}

static int tls_rsa_verify_digest(const u8 *mod, int modlen,
                                 const u8 *exp, int explen,
                                 int hashalg, const u8 *digest,
                                 const u8 *sig)
{
    static const struct {
        int alg;
        u8 pre[19];
        int prelen, hlen;
    } dinfo[3] = {
        {4,
         {0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48,
          0x01, 0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04,
          0x20},
         19, 32},
        {5,
         {0x30, 0x41, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48,
          0x01, 0x65, 0x03, 0x04, 0x02, 0x02, 0x05, 0x00, 0x04,
          0x30},
         19, 48},
        {6,
         {0x30, 0x51, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48,
          0x01, 0x65, 0x03, 0x04, 0x02, 0x03, 0x05, 0x00, 0x04,
          0x40},
         19, 64},
    };
    const u8 *pre = 0;
    int prelen = 0, hlen = 0, i, k;
    tls_big n, s, m;
    u8 em[512];
    if (modlen <= 0 || modlen > 512)
        return -1;
    for (k = 0; k < 3; k++)
        if (dinfo[k].alg == hashalg) {
            pre = dinfo[k].pre;
            prelen = dinfo[k].prelen;
            hlen = dinfo[k].hlen;
        }
    if (!pre)
        return -1;
    tls_big_from_bytes(&n, mod, modlen);
    tls_big_from_bytes(&s, sig, modlen);
    if (tls_big_cmp(&s, &n) >= 0)
        return -1;
    tls_big_modexp(&m, &s, exp, explen, &n);
    tls_big_to_bytes(&m, em, modlen);
    if (em[0] != 0x00 || em[1] != 0x01)
        return -1;
    i = 2;
    while (i < modlen && em[i] == 0xFF)
        i++;
    if (i < 10 || i >= modlen || em[i] != 0x00)
        return -1;
    i++;
    if (modlen - i != prelen + hlen)
        return -1;
    for (k = 0; k < prelen; k++)
        if (em[i + k] != pre[k])
            return -1;
    for (k = 0; k < hlen; k++)
        if (em[i + prelen + k] != digest[k])
            return -1;
    return 0;
}

/* ---------------- MGF1 + RSA-PSS (RFC 8017) --------------
   Needed by TLS 1.3: CertificateVerify with an RSA key is
   rsa_pss_rsae_*, and public chains may also carry PSS
   certificate signatures. Verification only. */

/* MGF1 with hash alg 4/5/6 over a seed of up to 512 bytes */
static void tls_mgf1(int alg, const u8 *seed, int slen, u8 *out,
                     int outlen)
{
    u8 buf[516 + 4], h[64];
    int done = 0, i, hl = alg == 4 ? 32 : alg == 5 ? 48 : 64;
    u32 ctr = 0;
    if (slen > 516)
        return;
    for (i = 0; i < slen; i++)
        buf[i] = seed[i];
    while (done < outlen) {
        int take;
        buf[slen] = (u8)(ctr >> 24);
        buf[slen + 1] = (u8)(ctr >> 16);
        buf[slen + 2] = (u8)(ctr >> 8);
        buf[slen + 3] = (u8)ctr;
        tls_hash(alg, buf, slen + 4, h);
        take = outlen - done < hl ? outlen - done : hl;
        for (i = 0; i < take; i++)
            out[done + i] = h[i];
        done += take;
        ctr++;
    }
}

/* RSA-PSS verification against a caller-supplied digest.
   hashalg is the PSS content hash, mgfalg the MGF1 hash
   (the rsa_pss_rsae_* schemes and openssl's PSS certificate
   signatures use the same hash for both). The salt length
   is recovered from the encoded message, as verification
   prescribes. Returns 0 on a valid signature. */
static int tls_rsa_pss_verify_digest(const u8 *mod, int modlen,
                                     const u8 *exp, int explen,
                                     int hashalg, int mgfalg,
                                     const u8 *digest,
                                     const u8 *sig)
{
    tls_big n, s, m;
    u8 em[512], db[512], h[64];
    int hlen = hashalg == 4 ? 32 : hashalg == 5 ? 48 : 64;
    int modbits = 0, emlen, dblen, i, pos;
    if (modlen <= 0 || modlen > 512)
        return -1;
    if (hashalg != 4 && hashalg != 5 && hashalg != 6)
        return -1;
    /* bit length of the modulus */
    {
        u8 top = mod[0];
        modbits = (modlen - 1) * 8;
        while (top) {
            modbits++;
            top >>= 1;
        }
    }
    emlen = (modbits - 1 + 7) / 8;
    if (emlen < hlen + 2 || emlen > modlen)
        return -1;
    tls_big_from_bytes(&n, mod, modlen);
    tls_big_from_bytes(&s, sig, modlen);
    if (tls_big_cmp(&s, &n) >= 0)
        return -1;
    tls_big_modexp(&m, &s, exp, explen, &n);
    tls_big_to_bytes(&m, em, emlen);
    if (em[emlen - 1] != 0xbc)
        return -1;
    dblen = emlen - hlen - 1;
    for (i = 0; i < hlen; i++)
        h[i] = em[dblen + i];
    /* the (8*emlen - (modbits-1)) leftmost bits of the
       masked DB must be zero */
    {
        int excess = 8 * emlen - (modbits - 1);
        if (excess > 0 && (em[0] & (u8)(0xFF << (8 - excess))))
            return -1;
        tls_mgf1(mgfalg, h, hlen, db, dblen);
        for (i = 0; i < dblen; i++)
            db[i] ^= em[i];
        if (excess > 0)
            db[0] &= (u8)(0xFF >> excess);
    }
    /* DB = PS (zeros) || 0x01 || salt */
    pos = 0;
    while (pos < dblen && db[pos] == 0)
        pos++;
    if (pos >= dblen || db[pos] != 0x01)
        return -1;
    pos++;
    /* M' = 8 zero bytes || digest || salt; H' must equal H */
    {
        u8 mbuf[8 + 64 + 512], h2[64];
        int ml = 0, sl = dblen - pos;
        for (i = 0; i < 8; i++)
            mbuf[ml++] = 0;
        for (i = 0; i < hlen; i++)
            mbuf[ml++] = digest[i];
        for (i = 0; i < sl; i++)
            mbuf[ml++] = db[pos + i];
        if (tls_hash(hashalg, mbuf, ml, h2) != hlen)
            return -1;
        for (i = 0; i < hlen; i++)
            if (h2[i] != h[i])
                return -1;
    }
    return 0;
}

/* ---------------- secp256r1 (P-256) ----------------------- */

static const u8 TLS_P256_P[32] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x01,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
};
static const u8 TLS_P256_N[32] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xBC, 0xE6, 0xFA, 0xAD, 0xA7, 0x17, 0x9E, 0x84,
    0xF3, 0xB9, 0xCA, 0xC2, 0xFC, 0x63, 0x25, 0x51,
};
static const u8 TLS_P256_B[32] = {
    0x5A, 0xC6, 0x35, 0xD8, 0xAA, 0x3A, 0x93, 0xE7,
    0xB3, 0xEB, 0xBD, 0x55, 0x76, 0x98, 0x86, 0xBC,
    0x65, 0x1D, 0x06, 0xB0, 0xCC, 0x53, 0xB0, 0xF6,
    0x3B, 0xCE, 0x3C, 0x3E, 0x27, 0xD2, 0x60, 0x4B,
};
static const u8 TLS_P256_GX[32] = {
    0x6B, 0x17, 0xD1, 0xF2, 0xE1, 0x2C, 0x42, 0x47,
    0xF8, 0xBC, 0xE6, 0xE5, 0x63, 0xA4, 0x40, 0xF2,
    0x77, 0x03, 0x7D, 0x81, 0x2D, 0xEB, 0x33, 0xA0,
    0xF4, 0xA1, 0x39, 0x45, 0xD8, 0x98, 0xC2, 0x96,
};
static const u8 TLS_P256_GY[32] = {
    0x4F, 0xE3, 0x42, 0xE2, 0xFE, 0x1A, 0x7F, 0x9B,
    0x8E, 0xE7, 0xEB, 0x4A, 0x7C, 0x0F, 0x9E, 0x16,
    0x2B, 0xCE, 0x33, 0x57, 0x6B, 0x31, 0x5E, 0xCE,
    0xCB, 0xB6, 0x40, 0x68, 0x37, 0xBF, 0x51, 0xF5,
};

typedef struct {
    tls_u256 x, y, z; /* Jacobian */
    int inf;
} tls_ec_point;

static void tls_ec_copy(tls_ec_point *d, const tls_ec_point *s)
{
    tls_u256_copy(&d->x, &s->x);
    tls_u256_copy(&d->y, &s->y);
    tls_u256_copy(&d->z, &s->z);
    d->inf = s->inf;
}

static void tls_p256_mod(tls_u256 *m)
{
    tls_u256_from_bytes(m, TLS_P256_P);
}
static void tls_p256_ord(tls_u256 *m)
{
    tls_u256_from_bytes(m, TLS_P256_N);
}

static void tls_ec_set_g(tls_ec_point *P)
{
    tls_u256_from_bytes(&P->x, TLS_P256_GX);
    tls_u256_from_bytes(&P->y, TLS_P256_GY);
    tls_u256_zero(&P->z);
    P->z.v[0] = 1;
    P->inf = 0;
}

static void tls_ec_double(tls_ec_point *R, const tls_ec_point *P)
{
    tls_u256 p, delta, gamma, beta, alpha, t1, t2;
    if (P->inf || tls_u256_iszero(&P->y)) {
        R->inf = 1;
        return;
    }
    tls_p256_mod(&p);
    tls_u256_mulmod(&delta, &P->z, &P->z, &p);
    tls_u256_mulmod(&gamma, &P->y, &P->y, &p);
    tls_u256_mulmod(&beta, &P->x, &gamma, &p);
    /* alpha = 3 (X - delta)(X + delta) */
    tls_u256_submod(&t1, &P->x, &delta, &p);
    tls_u256_addmod(&t2, &P->x, &delta, &p);
    tls_u256_mulmod(&alpha, &t1, &t2, &p);
    tls_u256_addmod(&t1, &alpha, &alpha, &p);
    tls_u256_addmod(&alpha, &t1, &alpha, &p);
    /* X' = alpha^2 - 8 beta */
    tls_u256_mulmod(&t1, &alpha, &alpha, &p);
    tls_u256_addmod(&t2, &beta, &beta, &p);
    tls_u256_addmod(&t2, &t2, &t2, &p);
    tls_u256_addmod(&t2, &t2, &t2, &p);
    tls_u256_submod(&R->x, &t1, &t2, &p);
    /* Z' = (Y + Z)^2 - gamma - delta */
    tls_u256_addmod(&t1, &P->y, &P->z, &p);
    tls_u256_mulmod(&t1, &t1, &t1, &p);
    tls_u256_submod(&t1, &t1, &gamma, &p);
    tls_u256_submod(&R->z, &t1, &delta, &p);
    /* Y' = alpha (4 beta - X') - 8 gamma^2 */
    tls_u256_addmod(&t1, &beta, &beta, &p);
    tls_u256_addmod(&t1, &t1, &t1, &p);
    tls_u256_submod(&t1, &t1, &R->x, &p);
    tls_u256_mulmod(&t1, &alpha, &t1, &p);
    tls_u256_mulmod(&t2, &gamma, &gamma, &p);
    tls_u256_addmod(&t2, &t2, &t2, &p);
    tls_u256_addmod(&t2, &t2, &t2, &p);
    tls_u256_addmod(&t2, &t2, &t2, &p);
    tls_u256_submod(&R->y, &t1, &t2, &p);
    R->inf = 0;
}

static void tls_ec_add(tls_ec_point *R, const tls_ec_point *P,
                       const tls_ec_point *Q)
{
    tls_u256 p, z1z1, z2z2, u1, u2, s1, s2, h, hh, hhh, v, t1, t2;
    if (P->inf) {
        tls_ec_copy(R, Q);
        return;
    }
    if (Q->inf) {
        tls_ec_copy(R, P);
        return;
    }
    tls_p256_mod(&p);
    tls_u256_mulmod(&z1z1, &P->z, &P->z, &p);
    tls_u256_mulmod(&z2z2, &Q->z, &Q->z, &p);
    tls_u256_mulmod(&u1, &P->x, &z2z2, &p);
    tls_u256_mulmod(&u2, &Q->x, &z1z1, &p);
    tls_u256_mulmod(&t1, &Q->z, &z2z2, &p);
    tls_u256_mulmod(&s1, &P->y, &t1, &p);
    tls_u256_mulmod(&t1, &P->z, &z1z1, &p);
    tls_u256_mulmod(&s2, &Q->y, &t1, &p);
    if (tls_u256_cmp(&u1, &u2) == 0) {
        if (tls_u256_cmp(&s1, &s2) != 0) {
            R->inf = 1;
            return;
        }
        tls_ec_double(R, P);
        return;
    }
    tls_u256_submod(&h, &u2, &u1, &p);
    tls_u256_mulmod(&hh, &h, &h, &p);
    /* add-2007-bl: I = (2H)^2 = 4 HH, J = H * I = 4 H^3,
       V = U1 * I (the factors of 4 are load-bearing) */
    tls_u256_addmod(&hhh, &hh, &hh, &p);
    tls_u256_addmod(&hhh, &hhh, &hhh, &p); /* I = 4 HH */
    tls_u256_mulmod(&v, &u1, &hhh, &p);    /* V = U1 * I */
    tls_u256_mulmod(&hhh, &h, &hhh, &p);   /* J = H * I */
    /* X3 = r^2 - J - 2V, r = 2(S2-S1) */
    tls_u256_submod(&t1, &s2, &s1, &p);
    tls_u256_addmod(&t1, &t1, &t1, &p); /* r */
    tls_u256_mulmod(&t2, &t1, &t1, &p);
    tls_u256_submod(&t2, &t2, &hhh, &p);
    tls_u256_addmod(&R->x, &v, &v, &p);
    tls_u256_submod(&R->x, &t2, &R->x, &p);
    /* Y3 = r (V - X3) - 2 S1 J */
    tls_u256_submod(&t2, &v, &R->x, &p);
    tls_u256_mulmod(&t2, &t1, &t2, &p);
    tls_u256_mulmod(&R->y, &s1, &hhh, &p);
    tls_u256_addmod(&R->y, &R->y, &R->y, &p);
    tls_u256_submod(&R->y, &t2, &R->y, &p);
    /* Z3 = ((Z1+Z2)^2 - Z1Z1 - Z2Z2) * H */
    tls_u256_addmod(&t2, &P->z, &Q->z, &p);
    tls_u256_mulmod(&t2, &t2, &t2, &p);
    tls_u256_submod(&t2, &t2, &z1z1, &p);
    tls_u256_submod(&t2, &t2, &z2z2, &p);
    tls_u256_mulmod(&R->z, &t2, &h, &p);
    R->inf = 0;
}

static void tls_ec_scalarmult(tls_ec_point *R,
                              const tls_u256 *k,
                              const tls_ec_point *P)
{
    tls_ec_point acc, base;
    int bit;
    acc.inf = 1;
    tls_u256_zero(&acc.x);
    tls_u256_zero(&acc.y);
    tls_u256_zero(&acc.z);
    tls_ec_copy(&base, P);
    for (bit = 0; bit < 256; bit++) {
        if ((k->v[bit / 32] >> (bit % 32)) & 1) {
            tls_ec_point t;
            tls_ec_add(&t, &acc, &base);
            tls_ec_copy(&acc, &t);
        }
        {
            tls_ec_point t;
            tls_ec_double(&t, &base);
            tls_ec_copy(&base, &t);
        }
    }
    tls_ec_copy(R, &acc);
}

/* affine coordinates out; -1 when the point is infinity */
static int tls_ec_affine(const tls_ec_point *P, u8 xy[64])
{
    tls_u256 p, zi, zi2, zi3, t;
    if (P->inf)
        return -1;
    tls_p256_mod(&p);
    tls_u256_invmod(&zi, &P->z, &p);
    tls_u256_mulmod(&zi2, &zi, &zi, &p);
    tls_u256_mulmod(&zi3, &zi2, &zi, &p);
    tls_u256_mulmod(&t, &P->x, &zi2, &p);
    tls_u256_to_bytes(&t, xy);
    tls_u256_mulmod(&t, &P->y, &zi3, &p);
    tls_u256_to_bytes(&t, xy + 32);
    return 0;
}

/* is the affine point (x,y) on the curve? */
static int tls_p256_on_curve(const u8 xy[64])
{
    tls_u256 p, x, y, lhs, rhs, t;
    tls_p256_mod(&p);
    tls_u256_from_bytes(&x, xy);
    tls_u256_from_bytes(&y, xy + 32);
    if (tls_u256_cmp(&x, &p) >= 0 || tls_u256_cmp(&y, &p) >= 0)
        return 0;
    tls_u256_mulmod(&lhs, &y, &y, &p);
    tls_u256_mulmod(&rhs, &x, &x, &p);
    tls_u256_mulmod(&rhs, &rhs, &x, &p);
    /* rhs += -3x + b */
    tls_u256_addmod(&t, &x, &x, &p);
    tls_u256_addmod(&t, &t, &x, &p);
    tls_u256_submod(&rhs, &rhs, &t, &p);
    tls_u256_from_bytes(&t, TLS_P256_B);
    tls_u256_addmod(&rhs, &rhs, &t, &p);
    return tls_u256_cmp(&lhs, &rhs) == 0;
}

/* ECDH: out = x-coordinate of d*Q (Q = 65-byte uncompressed) */
static int tls_p256_ecdh(const u8 priv[32], const u8 pub[65],
                         u8 out[32])
{
    tls_ec_point Q, R;
    tls_u256 d;
    u8 xy[64];
    if (pub[0] != 4 || !tls_p256_on_curve(pub + 1))
        return -1;
    tls_u256_from_bytes(&Q.x, pub + 1);
    tls_u256_from_bytes(&Q.y, pub + 33);
    tls_u256_zero(&Q.z);
    Q.z.v[0] = 1;
    Q.inf = 0;
    tls_u256_from_bytes(&d, priv);
    tls_ec_scalarmult(&R, &d, &Q);
    if (tls_ec_affine(&R, xy) != 0)
        return -1;
    {
        int i;
        for (i = 0; i < 32; i++)
            out[i] = xy[i];
    }
    return 0;
}

/* keypair from 32 random bytes: the scalar is reduced mod
   (n-1) + 1 so it lands in [1, n-1]; pub = 65-byte point */
static void tls_p256_keypair(const u8 rand32[32], u8 priv[32],
                             u8 pub[65])
{
    tls_u256 n, d;
    tls_ec_point G, R;
    u8 xy[64];
    int i;
    tls_p256_ord(&n);
    tls_u256_from_bytes(&d, rand32);
    /* d mod (n-1): subtract n-1 while >= n-1; rand < 2^256
       and n-1 > 2^255, so at most one subtraction is needed
       beyond the possible equal case - loop anyway */
    {
        tls_u256 nm1;
        u64 bor = 1;
        for (i = 0; i < 8; i++) {
            u64 dd = (u64)n.v[i] - bor;
            nm1.v[i] = (u32)dd;
            bor = (dd >> 63) & 1;
        }
        while (tls_u256_cmp(&d, &nm1) >= 0) {
            tls_u256 t;
            u64 b2 = 0;
            int j;
            for (j = 0; j < 8; j++) {
                u64 dd = (u64)d.v[j] - nm1.v[j] - b2;
                t.v[j] = (u32)dd;
                b2 = (dd >> 63) & 1;
            }
            tls_u256_copy(&d, &t);
        }
    }
    /* +1 */
    {
        u64 carry = 1;
        for (i = 0; i < 8; i++) {
            u64 s = (u64)d.v[i] + carry;
            d.v[i] = (u32)s;
            carry = s >> 32;
        }
    }
    tls_u256_to_bytes(&d, priv);
    tls_ec_set_g(&G);
    tls_ec_scalarmult(&R, &d, &G);
    tls_ec_affine(&R, xy);
    pub[0] = 4;
    for (i = 0; i < 64; i++)
        pub[1 + i] = xy[i];
}

/* ECDSA verify over a caller-supplied digest (truncated to
   the leftmost 32 bytes when longer, per FIPS 186-4).
   pub = 65-byte uncompressed point; r/s are 32-byte values. */
static int tls_p256_ecdsa_verify(const u8 pub[65], int hashalg,
                                 const u8 *digest, const u8 r[32],
                                 const u8 s[32])
{
    tls_u256 n, rv, sv, e, w, u1, u2;
    tls_ec_point Q, G, P1, P2, P;
    u8 eb[32], xy[64];
    int i, hlen = hashalg == 4 ? 32 : hashalg == 5 ? 48 : 64;
    (void)hlen;
    if (pub[0] != 4 || !tls_p256_on_curve(pub + 1))
        return -1;
    tls_p256_ord(&n);
    tls_u256_from_bytes(&rv, r);
    tls_u256_from_bytes(&sv, s);
    if (tls_u256_iszero(&rv) || tls_u256_iszero(&sv) ||
        tls_u256_cmp(&rv, &n) >= 0 || tls_u256_cmp(&sv, &n) >= 0)
        return -1;
    for (i = 0; i < 32; i++)
        eb[i] = digest[i];
    tls_u256_from_bytes(&e, eb);
    tls_u256_invmod(&w, &sv, &n);
    tls_u256_mulmod(&u1, &e, &w, &n);
    tls_u256_mulmod(&u2, &rv, &w, &n);
    tls_u256_from_bytes(&Q.x, pub + 1);
    tls_u256_from_bytes(&Q.y, pub + 33);
    tls_u256_zero(&Q.z);
    Q.z.v[0] = 1;
    Q.inf = 0;
    tls_ec_set_g(&G);
    tls_ec_scalarmult(&P1, &u1, &G);
    tls_ec_scalarmult(&P2, &u2, &Q);
    tls_ec_add(&P, &P1, &P2);
    if (tls_ec_affine(&P, xy) != 0)
        return -1;
    {
        tls_u256 x;
        tls_u256_from_bytes(&x, xy);
        if (tls_u256_cmp(&x, &n) >= 0) {
            tls_u256 t;
            u64 bor = 0;
            int j;
            for (j = 0; j < 8; j++) {
                u64 dd = (u64)x.v[j] - n.v[j] - bor;
                t.v[j] = (u32)dd;
                bor = (dd >> 63) & 1;
            }
            tls_u256_copy(&x, &t);
        }
        return tls_u256_cmp(&x, &rv) == 0 ? 0 : -1;
    }
}

/* ---------------- X25519 (RFC 7748) ----------------------
   TLS 1.3's usual key share. Field arithmetic reuses the
   generic tls_u256 modular code with the Curve25519 prime
   p = 2^255 - 19; the Montgomery ladder runs over the
   clamped scalar's bits (not constant-time, like the rest
   of this file). Validated against the RFC 7748 vectors
   and openssl on the host before the guest ran it. */

static const u8 TLS_P25519_P[32] = {
    0x7F, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xED,
};

static void tls_u256_from_le(tls_u256 *r, const u8 *b)
{
    int i;
    for (i = 0; i < 8; i++)
        r->v[i] = (u32)b[4 * i] | ((u32)b[4 * i + 1] << 8) |
                  ((u32)b[4 * i + 2] << 16) |
                  ((u32)b[4 * i + 3] << 24);
}

static void tls_u256_to_le(const tls_u256 *a, u8 *b)
{
    int i;
    for (i = 0; i < 8; i++) {
        b[4 * i] = (u8)a->v[i];
        b[4 * i + 1] = (u8)(a->v[i] >> 8);
        b[4 * i + 2] = (u8)(a->v[i] >> 16);
        b[4 * i + 3] = (u8)(a->v[i] >> 24);
    }
}

/* load a u-coordinate: little-endian, top bit masked (RFC
   7748), reduced once (the value is < 2^255 < 2p) */
static void tls25519_load(tls_u256 *r, const u8 *b,
                          const tls_u256 *p)
{
    u8 t[32];
    int i;
    for (i = 0; i < 32; i++)
        t[i] = b[i];
    t[31] &= 0x7F;
    tls_u256_from_le(r, t);
    if (tls_u256_cmp(r, p) >= 0) {
        u64 bor = 0;
        for (i = 0; i < 8; i++) {
            u64 d = (u64)r->v[i] - p->v[i] - bor;
            r->v[i] = (u32)d;
            bor = (d >> 63) & 1;
        }
    }
}

static void tls_u256_swap(tls_u256 *a, tls_u256 *b)
{
    tls_u256 t;
    tls_u256_copy(&t, a);
    tls_u256_copy(a, b);
    tls_u256_copy(b, &t);
}

/* X25519(priv, ucoord) -> out; -1 when the result is the
   all-zero value (a small-order peer share, RFC 8446
   7.4.2 requires the abort) */
static int tls_x25519(const u8 priv[32], const u8 ucoord[32],
                      u8 out[32])
{
    u8 k[32];
    tls_u256 p, a24, x1, x2, z2, x3, z3;
    int i, swap = 0, t;
    for (i = 0; i < 32; i++)
        k[i] = priv[i];
    k[0] &= 248;
    k[31] &= 127;
    k[31] |= 64;
    tls_u256_from_bytes(&p, TLS_P25519_P);
    tls_u256_zero(&a24);
    a24.v[0] = 121665; /* (486662 - 2) / 4 */
    tls25519_load(&x1, ucoord, &p);
    tls_u256_zero(&x2);
    x2.v[0] = 1;
    tls_u256_zero(&z2);
    tls_u256_copy(&x3, &x1);
    tls_u256_zero(&z3);
    z3.v[0] = 1;
    for (t = 254; t >= 0; t--) {
        int bit = (k[t / 8] >> (t % 8)) & 1;
        tls_u256 A, AA, B, BB, E, C, D, DA, CB, s, d;
        swap ^= bit;
        if (swap) {
            tls_u256_swap(&x2, &x3);
            tls_u256_swap(&z2, &z3);
        }
        swap = bit;
        tls_u256_addmod(&A, &x2, &z2, &p);
        tls_u256_mulmod(&AA, &A, &A, &p);
        tls_u256_submod(&B, &x2, &z2, &p);
        tls_u256_mulmod(&BB, &B, &B, &p);
        tls_u256_submod(&E, &AA, &BB, &p);
        tls_u256_addmod(&C, &x3, &z3, &p);
        tls_u256_submod(&D, &x3, &z3, &p);
        tls_u256_mulmod(&DA, &D, &A, &p);
        tls_u256_mulmod(&CB, &C, &B, &p);
        tls_u256_addmod(&s, &DA, &CB, &p);
        tls_u256_mulmod(&x3, &s, &s, &p);
        tls_u256_submod(&d, &DA, &CB, &p);
        tls_u256_mulmod(&s, &d, &d, &p);
        tls_u256_mulmod(&z3, &x1, &s, &p);
        tls_u256_mulmod(&x2, &AA, &BB, &p);
        tls_u256_mulmod(&s, &a24, &E, &p);
        tls_u256_addmod(&s, &AA, &s, &p);
        tls_u256_mulmod(&z2, &E, &s, &p);
    }
    if (swap) {
        tls_u256_swap(&x2, &x3);
        tls_u256_swap(&z2, &z3);
    }
    {
        tls_u256 inv, res;
        int nz = 0;
        tls_u256_invmod(&inv, &z2, &p);
        tls_u256_mulmod(&res, &x2, &inv, &p);
        tls_u256_to_le(&res, out);
        for (i = 0; i < 32; i++)
            nz |= out[i];
        if (!nz)
            return -1;
    }
    return 0;
}

/* keypair: priv is the caller's 32 random bytes (clamping
   happens inside tls_x25519), pub = X25519(priv, 9) */
static void tls_x25519_keypair(const u8 rand32[32], u8 priv[32],
                               u8 pub[32])
{
    static const u8 base[32] = {9};
    int i;
    for (i = 0; i < 32; i++)
        priv[i] = rand32[i];
    tls_x25519(priv, base, pub);
}

/* ---------------- DER / X.509 (RFC 5280, minimal) ----------
   Just enough of the certificate profile to walk a chain to
   the built-in root and answer: who issued this, is the
   signature over it valid, is it inside its validity window,
   what key does it carry, and does its SAN cover the name
   we dialed. Anything outside that profile is rejected,
   not skipped. */

typedef struct {
    const u8 *p;
    int len;
} tls_der;

/* read one TLV; on success d advances past it and the
   outputs describe the value. -1 on malformed input. */
static int tls_der_read(tls_der *d, int *tag, const u8 **val,
                        int *vlen, const u8 **raw, int *rawlen)
{
    int t, l, hdr;
    if (d->len < 2)
        return -1;
    t = d->p[0];
    if ((t & 0x1F) == 0x1F)
        return -1; /* multi-byte tags: not in this profile */
    l = d->p[1];
    hdr = 2;
    if (l & 0x80) {
        int nb = l & 0x7F, i;
        if (nb == 0 || nb > 2 || d->len < 2 + nb)
            return -1;
        l = 0;
        for (i = 0; i < nb; i++)
            l = (l << 8) | d->p[2 + i];
        hdr = 2 + nb;
    }
    if (l < 0 || hdr + l > d->len)
        return -1;
    *tag = t;
    *val = d->p + hdr;
    *vlen = l;
    *raw = d->p;
    *rawlen = hdr + l;
    d->p += hdr + l;
    d->len -= hdr + l;
    return 0;
}

/* expect a specific tag */
static int tls_der_expect(tls_der *d, int want, const u8 **val,
                          int *vlen)
{
    int tag, rawlen;
    const u8 *raw;
    if (tls_der_read(d, &tag, val, vlen, &raw, &rawlen) != 0 ||
        tag != want)
        return -1;
    return 0;
}

/* OID comparison against a dotted string's encoded bytes */
static int tls_oid_eq(const u8 *val, int vlen, const u8 *oid,
                      int olen)
{
    int i;
    if (vlen != olen)
        return 0;
    for (i = 0; i < olen; i++)
        if (val[i] != oid[i])
            return 0;
    return 1;
}

/* signature algorithm OIDs (the value bytes) */
static const u8 TLS_OID_SHA256_RSA[9] = {
    0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x0B};
static const u8 TLS_OID_SHA384_RSA[9] = {
    0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x0C};
static const u8 TLS_OID_SHA512_RSA[9] = {
    0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x0D};
static const u8 TLS_OID_ECDSA_SHA256[8] = {
    0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x04, 0x03, 0x02};
static const u8 TLS_OID_ECDSA_SHA384[8] = {
    0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x04, 0x03, 0x03};
static const u8 TLS_OID_ECDSA_SHA512[8] = {
    0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x04, 0x03, 0x04};
static const u8 TLS_OID_PSS[9] = {
    0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x0A};
static const u8 TLS_OID_MGF1[9] = {
    0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x08};
static const u8 TLS_OID_SHA256[9] = {
    0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01};
static const u8 TLS_OID_SHA384[9] = {
    0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x02};
static const u8 TLS_OID_SHA512[9] = {
    0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x03};
static const u8 TLS_OID_RSA_KEY[9] = {
    0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x01};
static const u8 TLS_OID_EC_KEY[7] = {
    0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x02, 0x01};
static const u8 TLS_OID_P256[8] = {
    0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07};
static const u8 TLS_OID_SAN[3] = {0x55, 0x1D, 0x11};

/* map a signature AlgorithmIdentifier OID to
   {kind: 1=RSA, 2=ECDSA; hash: 4/5/6}; -1 when unknown */
static int tls_sig_alg(const u8 *oid, int olen, int *kind,
                       int *hash)
{
    if (tls_oid_eq(oid, olen, TLS_OID_SHA256_RSA, 9)) {
        *kind = 1; *hash = 4; return 0;
    }
    if (tls_oid_eq(oid, olen, TLS_OID_SHA384_RSA, 9)) {
        *kind = 1; *hash = 5; return 0;
    }
    if (tls_oid_eq(oid, olen, TLS_OID_SHA512_RSA, 9)) {
        *kind = 1; *hash = 6; return 0;
    }
    if (tls_oid_eq(oid, olen, TLS_OID_ECDSA_SHA256, 8)) {
        *kind = 2; *hash = 4; return 0;
    }
    if (tls_oid_eq(oid, olen, TLS_OID_ECDSA_SHA384, 8)) {
        *kind = 2; *hash = 5; return 0;
    }
    if (tls_oid_eq(oid, olen, TLS_OID_ECDSA_SHA512, 8)) {
        *kind = 2; *hash = 6; return 0;
    }
    return -1;
}

/* hash OID (2.16.840.1.101.3.4.2.x) -> alg id 4/5/6 */
static int tls_hash_oid(const u8 *oid, int olen)
{
    if (tls_oid_eq(oid, olen, TLS_OID_SHA256, 9))
        return 4;
    if (tls_oid_eq(oid, olen, TLS_OID_SHA384, 9))
        return 5;
    if (tls_oid_eq(oid, olen, TLS_OID_SHA512, 9))
        return 6;
    return -1;
}

/* parse a signature AlgorithmIdentifier (its SEQUENCE
   value bytes): fills kind (1=RSA PKCS#1, 2=ECDSA,
   3=RSA-PSS), hash, and for PSS the MGF1 hash. PSS
   parameters with absent fields take RFC 8017 SHA-1
   defaults, which this stack cannot verify - refused,
   not guessed. */
static int tls_parse_sig_alg(const u8 *val, int vlen,
                             int *kind, int *hash, int *mgf)
{
    tls_der a;
    int tag, ovl, rawlen;
    const u8 *ov, *raw;
    a.p = val;
    a.len = vlen;
    *mgf = 0;
    if (tls_der_read(&a, &tag, &ov, &ovl, &raw, &rawlen) != 0 ||
        tag != 0x06)
        return -1;
    if (!tls_oid_eq(ov, ovl, TLS_OID_PSS, 9))
        return tls_sig_alg(ov, ovl, kind, hash);
    {
        const u8 *pv;
        int pvl;
        tls_der prm;
        *kind = 3;
        *hash = 0;
        *mgf = 0;
        if (tls_der_read(&a, &tag, &pv, &pvl, &raw, &rawlen) != 0 ||
            tag != 0x30)
            return -1;
        prm.p = pv;
        prm.len = pvl;
        while (prm.len > 0) {
            int ctag;
            const u8 *cv;
            int cvl;
            tls_der inner;
            if (tls_der_read(&prm, &ctag, &cv, &cvl, &raw,
                             &rawlen) != 0)
                return -1;
            inner.p = cv;
            inner.len = cvl;
            if (ctag == 0xA0 || ctag == 0xA1) {
                /* [0] hash alg / [1] mask gen alg: a SEQUENCE
                   whose first element is an OID */
                const u8 *sv, *hv;
                int svl, hvl;
                tls_der seq;
                if (tls_der_read(&inner, &tag, &sv, &svl, &raw,
                                 &rawlen) != 0 ||
                    tag != 0x30)
                    return -1;
                seq.p = sv;
                seq.len = svl;
                if (tls_der_read(&seq, &tag, &hv, &hvl, &raw,
                                 &rawlen) != 0 ||
                    tag != 0x06)
                    return -1;
                if (ctag == 0xA0) {
                    *hash = tls_hash_oid(hv, hvl);
                } else {
                    /* MGF1: its parameter is the hash
                       AlgorithmIdentifier */
                    const u8 *mv;
                    int mvl;
                    tls_der mseq;
                    if (!tls_oid_eq(hv, hvl, TLS_OID_MGF1, 9))
                        return -1;
                    if (tls_der_read(&seq, &tag, &mv, &mvl, &raw,
                                     &rawlen) != 0 ||
                        tag != 0x30)
                        return -1;
                    mseq.p = mv;
                    mseq.len = mvl;
                    if (tls_der_read(&mseq, &tag, &hv, &hvl, &raw,
                                     &rawlen) != 0 ||
                        tag != 0x06)
                        return -1;
                    *mgf = tls_hash_oid(hv, hvl);
                }
            }
            /* [2] salt length: verification recovers the
               salt from the encoded message; no need to
               read the declared value */
        }
        if (*hash < 0 || *mgf < 0 || *hash == 0 || *mgf == 0)
            return -1;
        return 0;
    }
}

typedef struct {
    const u8 *tbs;      /* TBSCertificate raw TLV */
    int tbs_len;
    const u8 *issuer;   /* Name raw TLV bytes */
    int issuer_len;
    const u8 *subject;
    int subject_len;
    long long not_before, not_after; /* epoch seconds */
    int sig_kind, sig_hash;          /* outer signature alg */
    int sig_mgf;                     /* PSS: MGF1 hash alg */
    const u8 *sig;                   /* signature BIT STRING */
    int sig_len;
    /* subject public key */
    int key_kind; /* 1=RSA, 2=EC P-256 */
    const u8 *rsa_mod;
    int rsa_mod_len;
    const u8 *rsa_exp;
    int rsa_exp_len;
    u8 ec_pub[65];
    /* SAN extension raw value (OCTET STRING contents = the
       GeneralNames SEQUENCE bytes), 0 when absent */
    const u8 *san;
    int san_len;
} tls_cert;

/* UTCTime / GeneralizedTime -> epoch seconds (UTC only;
   both formats end in 'Z' in this profile) */
static long long tls_parse_time(int tag, const u8 *v, int len)
{
    int y, mo, d, h, mi, s, i;
    int digs[14], nd = 0;
    static const int mdays[12] = {31, 28, 31, 30, 31, 30,
                                  31, 31, 30, 31, 30, 31};
    long long days;
    for (i = 0; i < len && nd < 14; i++) {
        if (v[i] >= '0' && v[i] <= '9')
            digs[nd++] = v[i] - '0';
        else
            break;
    }
    if (tag == 0x17) { /* UTCTime YYMMDDHHMMSS */
        if (nd < 12)
            return -1;
        y = digs[0] * 10 + digs[1];
        y += y >= 50 ? 1900 : 2000;
        mo = digs[2] * 10 + digs[3];
        d = digs[4] * 10 + digs[5];
        h = digs[6] * 10 + digs[7];
        mi = digs[8] * 10 + digs[9];
        s = digs[10] * 10 + digs[11];
    } else if (tag == 0x18) { /* GeneralizedTime YYYYMMDDHHMMSS */
        if (nd < 14)
            return -1;
        y = digs[0] * 1000 + digs[1] * 100 + digs[2] * 10 + digs[3];
        mo = digs[4] * 10 + digs[5];
        d = digs[6] * 10 + digs[7];
        h = digs[8] * 10 + digs[9];
        mi = digs[10] * 10 + digs[11];
        s = digs[12] * 10 + digs[13];
    } else {
        return -1;
    }
    if (mo < 1 || mo > 12 || d < 1 || d > 31)
        return -1;
    /* days since 1970-01-01 */
    days = 0;
    {
        int yy;
        for (yy = 1970; yy < y; yy++)
            days += (yy % 4 == 0 && (yy % 100 != 0 || yy % 400 == 0))
                        ? 366
                        : 365;
    }
    {
        int mm;
        for (mm = 1; mm < mo; mm++) {
            days += mdays[mm - 1];
            if (mm == 2 &&
                (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0)))
                days += 1;
        }
    }
    days += d - 1;
    return days * 86400 + h * 3600 + mi * 60 + s;
}

/* parse the SubjectPublicKeyInfo inside a TBS slice */
static int tls_parse_spki(tls_der *d, tls_cert *c)
{
    int tag, vlen, rawlen;
    const u8 *val, *raw;
    tls_der alg, bits;
    const u8 *oid;
    int olen;
    if (tls_der_read(d, &tag, &val, &vlen, &raw, &rawlen) != 0 ||
        tag != 0x30)
        return -1;
    alg.p = val;
    alg.len = vlen;
    /* algorithm SEQUENCE is the first element; the BIT
       STRING follows it in the outer value - re-walk */
    {
        tls_der outer;
        const u8 *av;
        int avl;
        outer.p = val;
        outer.len = vlen;
        if (tls_der_read(&outer, &tag, &av, &avl, &raw, &rawlen) != 0 ||
            tag != 0x30)
            return -1;
        alg.p = av;
        alg.len = avl;
        if (tls_der_read(&outer, &tag, &av, &avl, &raw, &rawlen) != 0 ||
            tag != 0x03 || avl < 1 || av[0] != 0)
            return -1;
        bits.p = av + 1;
        bits.len = avl - 1;
    }
    if (tls_der_read(&alg, &tag, &oid, &olen, &raw, &rawlen) != 0 ||
        tag != 0x06)
        return -1;
    if (tls_oid_eq(oid, olen, TLS_OID_RSA_KEY, 9)) {
        tls_der seq, one;
        const u8 *sv;
        int svl;
        c->key_kind = 1;
        seq.p = bits.p;
        seq.len = bits.len;
        if (tls_der_read(&seq, &tag, &sv, &svl, &raw, &rawlen) != 0 ||
            tag != 0x30)
            return -1;
        one.p = sv;
        one.len = svl;
        if (tls_der_read(&one, &tag, &sv, &svl, &raw, &rawlen) != 0 ||
            tag != 0x02)
            return -1;
        /* strip a single leading zero */
        if (svl > 1 && sv[0] == 0) {
            sv++;
            svl--;
        }
        c->rsa_mod = sv;
        c->rsa_mod_len = svl;
        if (tls_der_read(&one, &tag, &sv, &svl, &raw, &rawlen) != 0 ||
            tag != 0x02)
            return -1;
        if (svl > 1 && sv[0] == 0) {
            sv++;
            svl--;
        }
        c->rsa_exp = sv;
        c->rsa_exp_len = svl;
        return 0;
    }
    if (tls_oid_eq(oid, olen, TLS_OID_EC_KEY, 7)) {
        const u8 *cv;
        int cvl;
        c->key_kind = 2;
        if (tls_der_read(&alg, &tag, &cv, &cvl, &raw, &rawlen) != 0 ||
            tag != 0x06 ||
            !tls_oid_eq(cv, cvl, TLS_OID_P256, 8))
            return -1;
        if (bits.len != 65 || bits.p[0] != 4)
            return -1;
        {
            int i;
            for (i = 0; i < 65; i++)
                c->ec_pub[i] = bits.p[i];
        }
        return 0;
    }
    return -1;
}

/* parse one certificate (DER). 0 on success. */
static int tls_cert_parse(const u8 *der, int derlen, tls_cert *c)
{
    tls_der d, cert, tbs, inner;
    int tag, vlen, rawlen;
    const u8 *val, *raw;
    c->san = 0;
    c->san_len = 0;
    d.p = der;
    d.len = derlen;
    if (tls_der_read(&d, &tag, &val, &vlen, &raw, &rawlen) != 0 ||
        tag != 0x30)
        return -1;
    cert.p = val;
    cert.len = vlen;
    /* TBSCertificate */
    if (tls_der_read(&cert, &tag, &val, &vlen, &raw, &rawlen) != 0 ||
        tag != 0x30)
        return -1;
    c->tbs = raw;
    c->tbs_len = rawlen;
    tbs.p = val;
    tbs.len = vlen;
    /* [0] version (optional) */
    {
        tls_der peek = tbs;
        const u8 *pv;
        int pvl, prl;
        const u8 *pr;
        if (tls_der_read(&peek, &tag, &pv, &pvl, &pr, &prl) == 0 &&
            tag == 0xA0) {
            tbs.p = peek.p;
            tbs.len = peek.len;
        }
    }
    /* serialNumber */
    if (tls_der_expect(&tbs, 0x02, &val, &vlen) != 0)
        return -1;
    /* signature AlgorithmIdentifier (inner) */
    {
        if (tls_der_read(&tbs, &tag, &val, &vlen, &raw, &rawlen) != 0 ||
            tag != 0x30)
            return -1;
        if (tls_parse_sig_alg(val, vlen, &c->sig_kind,
                              &c->sig_hash, &c->sig_mgf) != 0)
            return -1;
    }
    /* issuer Name (keep raw) */
    if (tls_der_read(&tbs, &tag, &val, &vlen, &raw, &rawlen) != 0 ||
        tag != 0x30)
        return -1;
    c->issuer = raw;
    c->issuer_len = rawlen;
    /* validity SEQUENCE { notBefore, notAfter } */
    if (tls_der_read(&tbs, &tag, &val, &vlen, &raw, &rawlen) != 0 ||
        tag != 0x30)
        return -1;
    inner.p = val;
    inner.len = vlen;
    {
        int t1, t2, l1, l2;
        const u8 *v1, *v2, *r1, *r2;
        int rl1, rl2;
        if (tls_der_read(&inner, &t1, &v1, &l1, &r1, &rl1) != 0 ||
            tls_der_read(&inner, &t2, &v2, &l2, &r2, &rl2) != 0)
            return -1;
        c->not_before = tls_parse_time(t1, v1, l1);
        c->not_after = tls_parse_time(t2, v2, l2);
        if (c->not_before < 0 || c->not_after < 0)
            return -1;
    }
    /* subject Name (keep raw) */
    if (tls_der_read(&tbs, &tag, &val, &vlen, &raw, &rawlen) != 0 ||
        tag != 0x30)
        return -1;
    c->subject = raw;
    c->subject_len = rawlen;
    /* subjectPublicKeyInfo */
    if (tls_parse_spki(&tbs, c) != 0)
        return -1;
    /* remaining TBS elements: walk to the [3] extensions */
    while (tbs.len > 0) {
        if (tls_der_read(&tbs, &tag, &val, &vlen, &raw, &rawlen) != 0)
            return -1;
        if (tag == 0xA3) {
            tls_der ext, seq;
            const u8 *ev;
            int evl;
            if (vlen < 1)
                return -1;
            ext.p = val;
            ext.len = vlen;
            if (tls_der_read(&ext, &tag, &ev, &evl, &raw, &rawlen) != 0 ||
                tag != 0x30)
                return -1;
            seq.p = ev;
            seq.len = evl;
            while (seq.len > 0) {
                tls_der one, eoid;
                const u8 *xv;
                int xvl;
                if (tls_der_read(&seq, &tag, &xv, &xvl, &raw, &rawlen) != 0 ||
                    tag != 0x30)
                    return -1;
                one.p = xv;
                one.len = xvl;
                if (tls_der_read(&one, &tag, &xv, &xvl, &raw, &rawlen) != 0 ||
                    tag != 0x06)
                    return -1;
                eoid.p = xv;
                eoid.len = xvl;
                /* optional critical BOOLEAN, then the value
                   OCTET STRING */
                if (tls_der_read(&one, &tag, &xv, &xvl, &raw, &rawlen) != 0)
                    return -1;
                if (tag == 0x01) {
                    if (tls_der_read(&one, &tag, &xv, &xvl, &raw, &rawlen) != 0)
                        return -1;
                }
                if (tag != 0x04)
                    return -1;
                if (tls_oid_eq(eoid.p, eoid.len, TLS_OID_SAN, 3)) {
                    c->san = xv;
                    c->san_len = xvl;
                }
            }
        }
    }
    /* outer signatureAlgorithm: must match the inner one */
    {
        int k2, h2, m2;
        if (tls_der_read(&cert, &tag, &val, &vlen, &raw, &rawlen) != 0 ||
            tag != 0x30)
            return -1;
        if (tls_parse_sig_alg(val, vlen, &k2, &h2, &m2) != 0 ||
            k2 != c->sig_kind || h2 != c->sig_hash ||
            m2 != c->sig_mgf)
            return -1;
    }
    /* signatureValue BIT STRING */
    if (tls_der_read(&cert, &tag, &val, &vlen, &raw, &rawlen) != 0 ||
        tag != 0x03 || vlen < 1 || val[0] != 0)
        return -1;
    c->sig = val + 1;
    c->sig_len = vlen - 1;
    return 0;
}

/* verify child was signed by parent (parent supplies the
   key; the algorithm comes from the child's own fields) */
static int tls_cert_verify_sig(const tls_cert *child,
                               const tls_cert *parent)
{
    u8 digest[64];
    int hlen = tls_hash(child->sig_hash, child->tbs,
                        child->tbs_len, digest);
    if (hlen < 0)
        return -1;
    if (child->sig_kind == 3) {
        if (parent->key_kind != 1)
            return -1;
        return tls_rsa_pss_verify_digest(parent->rsa_mod,
                                         parent->rsa_mod_len,
                                         parent->rsa_exp,
                                         parent->rsa_exp_len,
                                         child->sig_hash,
                                         child->sig_mgf,
                                         digest, child->sig);
    }
    if (child->sig_kind == 1) {
        if (parent->key_kind != 1)
            return -1;
        return tls_rsa_verify_digest(parent->rsa_mod,
                                     parent->rsa_mod_len,
                                     parent->rsa_exp,
                                     parent->rsa_exp_len,
                                     child->sig_hash, digest,
                                     child->sig);
    }
    if (child->sig_kind == 2) {
        /* ECDSA signature value: SEQUENCE of two INTEGERs */
        tls_der d, seq;
        int tag, vlen, rawlen;
        const u8 *val, *raw;
        u8 r[32], s[32];
        int i;
        if (parent->key_kind != 2)
            return -1;
        d.p = child->sig;
        d.len = child->sig_len;
        if (tls_der_read(&d, &tag, &val, &vlen, &raw, &rawlen) != 0 ||
            tag != 0x30)
            return -1;
        seq.p = val;
        seq.len = vlen;
        for (i = 0; i < 32; i++)
            r[i] = s[i] = 0;
        {
            const u8 *iv;
            int ivl, k;
            if (tls_der_read(&seq, &tag, &iv, &ivl, &raw, &rawlen) != 0 ||
                tag != 0x02)
                return -1;
            if (ivl > 1 && iv[0] == 0) {
                iv++;
                ivl--;
            }
            if (ivl > 32)
                return -1;
            for (k = 0; k < ivl; k++)
                r[32 - ivl + k] = iv[k];
            if (tls_der_read(&seq, &tag, &iv, &ivl, &raw, &rawlen) != 0 ||
                tag != 0x02)
                return -1;
            if (ivl > 1 && iv[0] == 0) {
                iv++;
                ivl--;
            }
            if (ivl > 32)
                return -1;
            for (k = 0; k < ivl; k++)
                s[32 - ivl + k] = iv[k];
        }
        return tls_p256_ecdsa_verify(parent->ec_pub,
                                     child->sig_hash, digest, r, s);
    }
    return -1;
}

static int tls_bytes_eq(const u8 *a, int alen, const u8 *b,
                        int blen)
{
    int i;
    if (alen != blen)
        return 0;
    for (i = 0; i < alen; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

/* IPV6-S2: parse an IPv6 literal (full or ::-compressed
   form) into 16 bytes; 0 ok, -1 not an IPv6 literal.
   (No embedded-IPv4 tail: the URL layer's literals are
   pure hex groups.) */
static int tls_parse_ip6(const char *s, int len, u8 *out)
{
    u16 g[8];
    int n = 0, i, dbl = -1, j;
    const char *p = s, *end = s + len;
    if (len < 2)
        return -1;
    if (p[0] == ':') {
        if (p[1] != ':')
            return -1;
        dbl = 0;
        p += 2;
        if (p == end) { /* "::" */
            for (i = 0; i < 16; i++)
                out[i] = 0;
            return 0;
        }
    }
    while (p < end) {
        unsigned v = 0;
        int nd = 0;
        if (n >= 8)
            return -1;
        while (p < end && *p != ':') {
            char c = *p;
            int dgt;
            if (c >= '0' && c <= '9')
                dgt = c - '0';
            else if (c >= 'a' && c <= 'f')
                dgt = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F')
                dgt = c - 'A' + 10;
            else
                return -1;
            v = v * 16 + (unsigned)dgt;
            if (v > 0xffff)
                return -1;
            nd++;
            p++;
        }
        if (nd == 0)
            return -1;
        g[n++] = (u16)v;
        if (p < end) { /* sitting on ':' */
            if (p + 1 < end && p[1] == ':') {
                if (dbl >= 0)
                    return -1;
                dbl = n;
                p += 2;
                if (p == end)
                    break; /* trailing "::" */
            } else {
                p++;
                if (p == end)
                    return -1; /* trailing single ':' */
            }
        }
    }
    if (dbl < 0) {
        if (n != 8)
            return -1;
        dbl = 8;
    }
    j = 0;
    for (i = 0; i < dbl; i++) {
        out[j++] = (u8)(g[i] >> 8);
        out[j++] = (u8)g[i];
    }
    for (i = 0; i < 8 - n; i++) {
        out[j++] = 0;
        out[j++] = 0;
    }
    for (i = dbl; i < n; i++) {
        out[j++] = (u8)(g[i] >> 8);
        out[j++] = (u8)g[i];
    }
    return 0;
}

/* does the leaf's SAN cover host? host is either a DNS name
   (exact or single-label wildcard match) or an IP literal
   (iPAddress entry, 4 or 16 bytes - IPV6-S2 added the v6
   form). CN fallback is deliberately NOT done:
   every certificate in this profile carries a SAN. */
static int tls_cert_san_match(const tls_cert *leaf,
                              const char *host, int hostlen)
{
    tls_der d, seq;
    int tag, vlen, rawlen;
    const u8 *val, *raw;
    int is_ip = 1, i;
    u8 ipb[4] = {0, 0, 0, 0};
    u8 ipb6[16];
    int is_ip6 = 0;
    /* parse the IPv4 literal, if it is one */
    {
        int part = 0, val_acc = 0, ndig = 0;
        for (i = 0; i <= hostlen; i++) {
            char ch = i < hostlen ? host[i] : '.';
            if (ch == '.') {
                if (ndig == 0 || val_acc > 255 || part > 3) {
                    is_ip = 0;
                    break;
                }
                ipb[part++] = (u8)val_acc;
                val_acc = 0;
                ndig = 0;
            } else if (ch >= '0' && ch <= '9') {
                val_acc = val_acc * 10 + (ch - '0');
                ndig++;
            } else {
                is_ip = 0;
                break;
            }
        }
        if (part != 4)
            is_ip = 0;
    }
    /* IPV6-S2: an IPv6 literal host (a ':' gives it
       away - a DNS name in this profile has none) */
    if (!is_ip) {
        int has_colon = 0;
        for (i = 0; i < hostlen; i++)
            if (host[i] == ':')
                has_colon = 1;
        if (has_colon &&
            tls_parse_ip6(host, hostlen, ipb6) == 0)
            is_ip6 = 1;
    }
    if (!leaf->san)
        return 0;
    d.p = leaf->san;
    d.len = leaf->san_len;
    if (tls_der_read(&d, &tag, &val, &vlen, &raw, &rawlen) != 0 ||
        tag != 0x30)
        return 0;
    seq.p = val;
    seq.len = vlen;
    while (seq.len > 0) {
        if (tls_der_read(&seq, &tag, &val, &vlen, &raw, &rawlen) != 0)
            return 0;
        if (tag == 0x87 && is_ip && vlen == 4) { /* iPAddress */
            if (val[0] == ipb[0] && val[1] == ipb[1] &&
                val[2] == ipb[2] && val[3] == ipb[3])
                return 1;
        } else if (tag == 0x87 && is_ip6 && vlen == 16) {
            /* IPV6-S2: iPAddress, IPv6 form */
            if (tls_bytes_eq(val, 16, ipb6, 16))
                return 1;
        } else if (tag == 0x82 && !is_ip && !is_ip6) { /* dNSName */
            /* exact */
            if (vlen == hostlen &&
                tls_bytes_eq(val, vlen, (const u8 *)host, hostlen))
                return 1;
            /* wildcard: "*.example.com" covers exactly one
               left-most label */
            if (vlen > 2 && val[0] == '*' && val[1] == '.') {
                int dot = -1;
                for (i = 0; i < hostlen; i++)
                    if (host[i] == '.') {
                        dot = i;
                        break;
                    }
                if (dot > 0 && hostlen - dot == vlen - 1 &&
                    tls_bytes_eq(val + 1, vlen - 1,
                                 (const u8 *)host + dot,
                                 hostlen - dot))
                    return 1;
            }
        }
    }
    return 0;
}

/* ---------------- TLS client (1.2 RFC 5246 + 1.3 RFC 8446) */

typedef struct {
    void *io;
    /* write everything; 0 ok, -1 failed */
    int (*write_all)(void *io, const u8 *buf, int len);
    /* >0 bytes read, 0 = nothing yet (poll again),
       -1 = closed / failed */
    int (*read_some)(void *io, u8 *buf, int cap);
    void *rng_ctx;
    void (*rand_bytes)(void *ctx, u8 *buf, int len);
    void *time_ctx;
    long long (*now)(void *ctx); /* epoch seconds */
    const u8 *root_der;          /* single trust anchor (DER):
                                    the TLS-S1 test root */
    int root_der_len;
    /* TLS-S2 public root bundle: a chain may anchor at any
       entry (DER slice of roots_blob). May be NULL/0. */
    const u8 *roots_blob;
    const unsigned int *roots_off;
    const unsigned int *roots_len;
    int roots_count;
    const char *server_name;     /* SAN target + SNI */
    int max_empty;               /* empty polls -> timeout */
    int alpn_offer;              /* HTTP2-S1: 1 = offer
                                    ALPN "h2", "http/1.1"
                                    (in that order);
                                    0 = no ALPN extension,
                                    the pre-HTTP2-S1 hello
                                    byte for byte. Mail /
                                    WebSocket callers keep
                                    0: their protocols are
                                    not ALPN-negotiated
                                    here. */
    int force_group;             /* TLS-S3 test knob: 0 =
                                    offer both key shares
                                    (X25519 + secp256r1), else
                                    offer only this group's
                                    share (0x001D / 0x0017).
                                    Production callers set 0. */
    /* TLS-S6: session resumption offers. psk/psk_ticket:
       a TLS 1.3 resumption PSK and its ticket bytes,
       captured from a NewSessionTicket on an earlier
       connection to this same server (the caller binds
       them to server_name - a ticket is never offered
       to a different name). psk_hash is the issuing
       suite's hash (4 = SHA-256, 5 = SHA-384);
       psk_obtained / psk_expiry are now() epochs and
       the offer is suppressed once now >= psk_expiry.
       sid12/master12: a TLS 1.2 session id and master
       secret from an earlier full handshake with this
       server, offered in the legacy session-id field.
       All zero/NULL (the memset case) = no offer: the
       pre-TLS-S6 behaviour, byte for byte. */
    const u8 *psk;
    int psk_len;
    const u8 *psk_ticket;
    int psk_ticket_len;
    int psk_hash;
    unsigned int psk_age_add;
    long long psk_obtained;
    long long psk_expiry;
    const u8 *sid12;
    int sid12_len;
    const u8 *master12; /* 48 bytes when sid12_len > 0 */
} tls_config;

#define TLS_MAX_CERTS 4
#define TLS_CERTSTORE 6144
#define TLS_HS_CAP 8192

typedef struct {
    const tls_config *cfg;
    u8 *raw;
    int raw_cap, raw_len, raw_off;
    u8 *app;
    int app_cap, app_len, app_off;
    int wenc, renc;
    tls_gcm_ctx wgc, rgc;
    u8 wiv[4], riv[4];
    u8 wck12[32], rck12[32]; /* TLS-S7: TLS 1.2 ChaCha20-
                                Poly1305 record keys and
                                fixed IVs (suites
                                0xCCA8/0xCCA9 only) */
    u8 wiv12[12], riv12[12];
    u64 wseq, rseq;
    u8 hs[TLS_HS_CAP];
    int hs_len;
    tls_sha256_ctx hs_hash;
    u8 certstore[TLS_CERTSTORE];
    int cert_off[TLS_MAX_CERTS];
    int cert_len[TLS_MAX_CERTS];
    int ncerts;
    int suite;
    int anchor; /* TLS-S2: which trust anchor verified the
                   chain: -1 = the single root_der (test root),
                   >= 0 = public bundle index, -2 = none yet */
    int closed;
    u8 master[48];
    u8 crand[32], srand[32];
    /* TLS-S3 (TLS 1.3) state. ver: 0 = undecided,
       12 / 13 = negotiated. The 1.3 record layer has its
       own key/IV pairs (no explicit nonce on the wire);
       wgc/rgc above stay the TLS 1.2 pair. */
    int ver;
    int hash13; /* negotiated 1.3 suite hash: 4 = SHA-256
                   (0x1301), 5 = SHA-384 (0x1302) */
    tls_sha512_ctx hs_hash13; /* SHA-384 transcript, run in
                                 parallel with hs_hash until
                                 the suite is known */
    tls_gcm_ctx wgc13, rgc13;
    u8 wiv13[12], riv13[12];
    u8 wck13[32], rck13[32]; /* TLS-S5: ChaCha20-Poly1305
                                traffic keys (suite 0x1303
                                only; the GCM contexts stay
                                unused on that suite) */
    u8 c_ap13[48], s_ap13[48]; /* application traffic
                                  secrets (KeyUpdate input) */
    /* TLS-S6: session resumption. resumed: the server
       accepted our offer (1.3: PSK selected; 1.2:
       session id echoed) and this connection ran the
       abbreviated handshake. res_master: the TLS 1.3
       resumption master secret, kept so a
       NewSessionTicket arriving in tls_read_app can be
       turned into the next PSK. early_psk / psk_offered
       / psk_hash: the offered PSK's early secret and
       hash, computed when the ClientHello went out;
       tls13_rest consumes them only if the server
       selected the PSK. */
    int resumed;
    u8 res_master[48];
    int res_master_ok;
    u8 early_psk[48];
    int psk_offered;
    int psk_hash;
    /* TLS-S6: the newest NewSessionTicket captured on
       this connection (filled by tls_read_app; the
       caller persists it per server). nst_psk is the
       resumption PSK derived from res_master and the
       ticket nonce. Tickets over 256 bytes and nonces
       over 64 are not stored - the connection is
       unaffected, that server just gets no cache
       entry. */
    int nst_valid;
    u8 nst_psk[48];
    int nst_psk_len;
    int nst_hash;
    int nst_suite;
    u8 nst_ticket[256];
    int nst_ticket_len;
    unsigned int nst_lifetime;
    unsigned int nst_age_add;
    /* TLS-S6: the session id a TLS 1.2 server assigned
       on a full handshake (c->master then holds the
       matching master secret); the caller caches the
       pair for the abbreviated offer. */
    int sid12_valid;
    u8 sid12[32];
    int sid12_len;
    /* HTTP2-S1: ALPN selection - 0 = none (not offered
       or server declined), 1 = "h2", 2 = "http/1.1".
       TLS 1.2 carries it in the ServerHello, TLS 1.3
       in EncryptedExtensions; a selection we did not
       offer, or an unknown protocol id, fails the
       handshake (RFC 7301 3.2). */
    int alpn;
} tls_conn;

static void tls_init_conn(tls_conn *c, const tls_config *cfg)
{
    int i;
    c->cfg = cfg;
    c->raw = 0;
    c->raw_len = c->raw_off = 0;
    c->app = 0;
    c->app_len = c->app_off = 0;
    c->wenc = c->renc = 0;
    c->wseq = c->rseq = 0;
    c->hs_len = 0;
    c->ncerts = 0;
    c->suite = 0;
    c->anchor = -2;
    c->closed = 0;
    for (i = 0; i < 48; i++)
        c->master[i] = 0;
    c->ver = 0;
    c->hash13 = 4;
    for (i = 0; i < 12; i++)
        c->wiv13[i] = c->riv13[i] = 0;
    for (i = 0; i < 48; i++)
        c->c_ap13[i] = c->s_ap13[i] = 0;
    c->resumed = 0;
    c->res_master_ok = 0;
    c->psk_offered = 0;
    c->psk_hash = 0;
    c->nst_valid = 0;
    c->nst_psk_len = 0;
    c->nst_ticket_len = 0;
    c->sid12_valid = 0;
    c->sid12_len = 0;
    c->alpn = 0;
    tls_sha256_init(&c->hs_hash);
    tls_sha512_init(&c->hs_hash13, 1);
}

static void tls_set_buffers(tls_conn *c, u8 *raw, int raw_cap,
                            u8 *app, int app_cap)
{
    c->raw = raw;
    c->raw_cap = raw_cap;
    c->app = app;
    c->app_cap = app_cap;
}

/* pull more bytes into the raw buffer; 1 = got some,
   0 = empty poll, -1 = transport failed */
static int tls_fill(tls_conn *c)
{
    int n;
    if (c->raw_off > 0) {
        int left = c->raw_len - c->raw_off;
        int i;
        for (i = 0; i < left; i++)
            c->raw[i] = c->raw[c->raw_off + i];
        c->raw_len = left;
        c->raw_off = 0;
    }
    if (c->raw_len >= c->raw_cap)
        return -1;
    n = c->cfg->read_some(c->cfg->io, c->raw + c->raw_len,
                          c->raw_cap - c->raw_len);
    if (n > 0) {
        c->raw_len += n;
        return 1;
    }
    return n == 0 ? 0 : -1;
}

/* one TLS 1.3 record AEAD operation on the negotiated
   suite (RFC 8446 5.2/5.3: the nonce is the traffic IV
   XOR the record sequence, the AAD is the 5-byte record
   header - both suite-independent): AES-GCM for
   0x1301/0x1302, ChaCha20-Poly1305 for 0x1303. wr selects
   the write (1) or read (0) key set. Returns 0 or -1. */
static int tls13_aead_crypt(tls_conn *c, int wr,
                            const u8 nonce[12], const u8 *aad,
                            int alen, const u8 *in, int len,
                            u8 *out, u8 tag[16], int enc)
{
    if (c->suite == 0x1303)
        return tls_chacha_aead_crypt(wr ? c->wck13 : c->rck13,
                                     nonce, aad, alen, in,
                                     len, out, tag, enc);
    return tls_gcm_crypt(wr ? &c->wgc13 : &c->rgc13, nonce,
                         aad, alen, in, len, out, tag, enc);
}

/* read one record. Payload lands in out (cap bytes); the
   payload length is returned via *outlen. Record type via
   *type. Returns TLS_OK or an error code. */
static int tls_read_record(tls_conn *c, int *type, u8 *out,
                           int cap, int *outlen)
{
    int empty = 0, rlen, paylen;
    const u8 *pay;
    while (c->raw_len - c->raw_off < 5) {
        int r = tls_fill(c);
        if (r < 0)
            return TLS_E_IO;
        if (r == 0 && ++empty > c->cfg->max_empty)
            return TLS_E_TIMEOUT;
    }
    *type = c->raw[c->raw_off];
    rlen = (c->raw[c->raw_off + 3] << 8) | c->raw[c->raw_off + 4];
    if (rlen > c->raw_cap - 5)
        return TLS_E_TOOBIG;
    empty = 0;
    while (c->raw_len - c->raw_off < 5 + rlen) {
        int r = tls_fill(c);
        if (r < 0)
            return TLS_E_IO;
        if (r == 0 && ++empty > c->cfg->max_empty)
            return TLS_E_TIMEOUT;
    }
    pay = c->raw + c->raw_off + 5;
    paylen = rlen;
    if (!c->renc) {
        if (paylen > cap)
            return TLS_E_TOOBIG;
        {
            int i;
            for (i = 0; i < paylen; i++)
                out[i] = pay[i];
        }
        *outlen = paylen;
    } else if (c->ver == 13) {
        /* TLS 1.3 protected record: the wire type is always
           application_data (23); the real type is the last
           non-padding byte of the plaintext. A plaintext
           ChangeCipherSpec (middlebox compatibility) may
           still arrive and is passed through untouched. */
        if (*type == 20) {
            if (paylen > cap)
                return TLS_E_TOOBIG;
            {
                int i;
                for (i = 0; i < paylen; i++)
                    out[i] = pay[i];
            }
            *outlen = paylen;
        } else if (*type != 23) {
            return TLS_E_PROTO;
        } else {
            u8 nonce[12], aad[5], tag[16];
            int i, ctlen = paylen - 16;
            if (ctlen < 1)
                return TLS_E_PROTO;
            if (ctlen > cap)
                return TLS_E_TOOBIG;
            for (i = 0; i < 12; i++)
                nonce[i] = c->riv13[i];
            for (i = 0; i < 8; i++)
                nonce[4 + i] ^=
                    (u8)(c->rseq >> (56 - 8 * i));
            for (i = 0; i < 5; i++)
                aad[i] = c->raw[c->raw_off + i];
            for (i = 0; i < 16; i++)
                tag[i] = pay[ctlen + i];
            if (tls13_aead_crypt(c, 0, nonce, aad, 5, pay,
                                 ctlen, out, tag, 0) != 0)
                return TLS_E_PROTO;
            c->rseq++;
            {
                int pl = ctlen;
                while (pl > 0 && out[pl - 1] == 0)
                    pl--;
                if (pl == 0)
                    return TLS_E_PROTO;
                *type = out[pl - 1];
                *outlen = pl - 1;
            }
        }
    } else if (tls12_suite_is_chacha(c->suite)) {
        /* TLS-S7, RFC 7905 section 2: the ChaCha record
           carries NO explicit nonce - the payload is
           ciphertext || tag (16). The nonce is the full
           12-byte fixed IV from the key block XORed
           with the 8-byte record sequence number (the
           sequence occupies the last 8 nonce bytes) -
           pinned empirically against OpenSSL: its
           Finished only verifies under this
           construction, NOT under a 4-byte salt
           concatenated with the sequence. The AAD is
           the stock RFC 5246 additional_data: seq ||
           type || 0x0303 || plaintext length. */
        u8 nonce[12], aad[13], tag[16];
        int i, ctlen;
        if (*type != 21 && *type != 22 && *type != 23)
            return TLS_E_PROTO;
        if (paylen < 16)
            return TLS_E_PROTO;
        ctlen = paylen - 16;
        if (ctlen > cap)
            return TLS_E_TOOBIG;
        for (i = 0; i < 12; i++)
            nonce[i] = c->riv12[i];
        for (i = 0; i < 8; i++)
            nonce[4 + i] ^=
                (u8)(c->rseq >> (56 - 8 * i));
        for (i = 0; i < 8; i++)
            aad[i] = (u8)(c->rseq >> (56 - 8 * i));
        aad[8] = (u8)*type;
        aad[9] = 0x03;
        aad[10] = 0x03;
        aad[11] = (u8)(ctlen >> 8);
        aad[12] = (u8)ctlen;
        for (i = 0; i < 16; i++)
            tag[i] = pay[ctlen + i];
        if (tls_chacha_aead_crypt(c->rck12, nonce, aad, 13,
                                  pay, ctlen, out, tag,
                                  0) != 0)
            return TLS_E_PROTO;
        c->rseq++;
        *outlen = ctlen;
    } else {
        u8 nonce[12], aad[13], tag[16];
        int i, ctlen;
        if (*type != 21 && *type != 22 && *type != 23)
            return TLS_E_PROTO;
        if (paylen < 24)
            return TLS_E_PROTO;
        ctlen = paylen - 24;
        if (ctlen > cap)
            return TLS_E_TOOBIG;
        for (i = 0; i < 4; i++)
            nonce[i] = c->riv[i];
        for (i = 0; i < 8; i++)
            nonce[4 + i] = pay[i];
        for (i = 0; i < 8; i++)
            aad[i] = (u8)(c->rseq >> (56 - 8 * i));
        aad[8] = (u8)*type;
        aad[9] = 0x03;
        aad[10] = 0x03;
        /* RFC 5246 6.2.3.3: the AAD length is the
           TLSCompressed (plaintext) length, NOT the
           ciphertext record length */
        aad[11] = (u8)(ctlen >> 8);
        aad[12] = (u8)ctlen;
        for (i = 0; i < 16; i++)
            tag[i] = pay[8 + ctlen + i];
        if (tls_gcm_crypt(&c->rgc, nonce, aad, 13, pay + 8,
                          ctlen, out, tag, 0) != 0)
            return TLS_E_PROTO;
        c->rseq++;
        *outlen = ctlen;
    }
    c->raw_off += 5 + rlen;
    if (c->raw_off == c->raw_len) {
        c->raw_off = 0;
        c->raw_len = 0;
    }
    return TLS_OK;
}

static int tls_write_record(tls_conn *c, int type,
                            const u8 *data, int len)
{
    u8 hdr[5];
    if (!c->wenc || type == 20) {
        /* ChangeCipherSpec is never encrypted: in TLS 1.2
           it is sent before the keys switch on, in TLS 1.3
           it is a plaintext compatibility dummy. */
        hdr[0] = (u8)type;
        hdr[1] = 0x03;
        hdr[2] = 0x03;
        hdr[3] = (u8)(len >> 8);
        hdr[4] = (u8)len;
        if (c->cfg->write_all(c->cfg->io, hdr, 5) != 0 ||
            (len > 0 &&
             c->cfg->write_all(c->cfg->io, data, len) != 0))
            return TLS_E_IO;
        return TLS_OK;
    }
    if (c->ver == 13) {
        /* TLS 1.3: inner plaintext = content || type (no
           padding), nonce = iv XOR sequence, AAD = the
           record header itself */
        static u8 enc_buf[16416 + 24];
        u8 nonce[12], aad[5], tag[16];
        int i, paylen = len + 1 + 16;
        u64 seq = c->wseq;
        if (len + 1 > 16384)
            return TLS_E_TOOBIG;
        for (i = 0; i < len; i++)
            enc_buf[i] = data[i];
        enc_buf[len] = (u8)type;
        for (i = 0; i < 12; i++)
            nonce[i] = c->wiv13[i];
        for (i = 0; i < 8; i++)
            nonce[4 + i] ^= (u8)(seq >> (56 - 8 * i));
        aad[0] = 23;
        aad[1] = 0x03;
        aad[2] = 0x03;
        aad[3] = (u8)(paylen >> 8);
        aad[4] = (u8)paylen;
        if (tls13_aead_crypt(c, 1, nonce, aad, 5, enc_buf,
                             len + 1, enc_buf, tag, 1) != 0)
            return TLS_E_PROTO;
        for (i = 0; i < 16; i++)
            enc_buf[len + 1 + i] = tag[i];
        hdr[0] = 23;
        hdr[1] = 0x03;
        hdr[2] = 0x03;
        hdr[3] = (u8)(paylen >> 8);
        hdr[4] = (u8)paylen;
        if (c->cfg->write_all(c->cfg->io, hdr, 5) != 0 ||
            c->cfg->write_all(c->cfg->io, enc_buf, paylen) != 0)
            return TLS_E_IO;
        c->wseq++;
        return TLS_OK;
    }
    if (tls12_suite_is_chacha(c->suite)) {
        /* TLS-S7, RFC 7905 section 2: payload is
           ciphertext || tag (16) - no explicit nonce
           on the wire; nonce = the 12-byte fixed IV
           XOR the sequence, AAD as on the read side. */
        static u8 enc_buf[16416 + 16];
        u8 nonce[12], aad[13], tag[16];
        int i, paylen = len + 16;
        u64 seq = c->wseq;
        if (len > 16384)
            return TLS_E_TOOBIG;
        for (i = 0; i < 12; i++)
            nonce[i] = c->wiv12[i];
        for (i = 0; i < 8; i++)
            nonce[4 + i] ^=
                (u8)(seq >> (56 - 8 * i));
        for (i = 0; i < 8; i++)
            aad[i] = (u8)(seq >> (56 - 8 * i));
        aad[8] = (u8)type;
        aad[9] = 0x03;
        aad[10] = 0x03;
        aad[11] = (u8)(len >> 8); /* plaintext length */
        aad[12] = (u8)len;
        if (tls_chacha_aead_crypt(c->wck12, nonce, aad,
                                  13, data, len, enc_buf,
                                  tag, 1) != 0)
            return TLS_E_PROTO;
        for (i = 0; i < 16; i++)
            enc_buf[len + i] = tag[i];
        hdr[0] = (u8)type;
        hdr[1] = 0x03;
        hdr[2] = 0x03;
        hdr[3] = (u8)(paylen >> 8);
        hdr[4] = (u8)paylen;
        if (c->cfg->write_all(c->cfg->io, hdr, 5) != 0 ||
            c->cfg->write_all(c->cfg->io, enc_buf,
                              paylen) != 0)
            return TLS_E_IO;
        c->wseq++;
        return TLS_OK;
    }
    {
        /* payload: explicit nonce (8) || ct || tag (16) */
        static u8 enc_buf[16416 + 24];
        u8 nonce[12], aad[13], tag[16];
        int i, paylen = len + 24;
        u64 seq = c->wseq;
        if (len > 16384)
            return TLS_E_TOOBIG;
        for (i = 0; i < 4; i++)
            nonce[i] = c->wiv[i];
        for (i = 0; i < 8; i++)
            nonce[4 + i] = (u8)(seq >> (56 - 8 * i));
        for (i = 0; i < 8; i++)
            aad[i] = (u8)(seq >> (56 - 8 * i));
        aad[8] = (u8)type;
        aad[9] = 0x03;
        aad[10] = 0x03;
        aad[11] = (u8)(len >> 8); /* plaintext length, as above */
        aad[12] = (u8)len;
        for (i = 0; i < 8; i++)
            enc_buf[i] = nonce[4 + i];
        if (tls_gcm_crypt(&c->wgc, nonce, aad, 13, data, len,
                          enc_buf + 8, tag, 1) != 0)
            return TLS_E_PROTO;
        for (i = 0; i < 16; i++)
            enc_buf[8 + len + i] = tag[i];
        hdr[0] = (u8)type;
        hdr[1] = 0x03;
        hdr[2] = 0x03;
        hdr[3] = (u8)(paylen >> 8);
        hdr[4] = (u8)paylen;
        if (c->cfg->write_all(c->cfg->io, hdr, 5) != 0 ||
            c->cfg->write_all(c->cfg->io, enc_buf, paylen) != 0)
            return TLS_E_IO;
        c->wseq++;
        return TLS_OK;
    }
}

/* hash one handshake message (header + body) */
static void tls_hash_msg(tls_conn *c, int mtype, const u8 *body,
                         int blen)
{
    u8 hdr[4];
    hdr[0] = (u8)mtype;
    hdr[1] = (u8)(blen >> 16);
    hdr[2] = (u8)(blen >> 8);
    hdr[3] = (u8)blen;
    tls_sha256_update(&c->hs_hash, hdr, 4);
    if (blen > 0)
        tls_sha256_update(&c->hs_hash, body, blen);
}

static int tls_send_hs(tls_conn *c, int mtype, const u8 *body,
                       int blen)
{
    static u8 msg[8200];
    if (blen + 4 > (int)sizeof msg)
        return TLS_E_TOOBIG;
    msg[0] = (u8)mtype;
    msg[1] = (u8)(blen >> 16);
    msg[2] = (u8)(blen >> 8);
    msg[3] = (u8)blen;
    {
        int i;
        for (i = 0; i < blen; i++)
            msg[4 + i] = body[i];
    }
    tls_hash_msg(c, mtype, body, blen);
    return tls_write_record(c, 22, msg, blen + 4);
}

/* Read the next handshake message into c->hs reassembly.
   Returns TLS_OK with mtype, body and blen set, -20 when a
   ChangeCipherSpec arrived, or an error code (alerts are
   mapped to the error taxonomy here). */
static int tls_next_hs(tls_conn *c, int *mtype, const u8 **body,
                       int *blen)
{
    for (;;) {
        if (c->hs_len >= 4) {
            int need = ((c->hs[1] << 16) | (c->hs[2] << 8) |
                        c->hs[3]) +
                       4;
            if (need > TLS_HS_CAP)
                return TLS_E_TOOBIG;
            if (c->hs_len >= need) {
                int i;
                *mtype = c->hs[0];
                *body = c->hs + 4;
                *blen = need - 4;
                /* consume after the caller has copied what
                   it needs: caller calls tls_hs_consume() */
                (void)i;
                return TLS_OK;
            }
        }
        {
            int type, outlen, r;
            r = tls_read_record(c, &type, c->hs + c->hs_len,
                                TLS_HS_CAP - c->hs_len, &outlen);
            if (r != TLS_OK)
                return r;
            if (type == 20) {
                if (outlen != 1 || c->hs[c->hs_len] != 1)
                    return TLS_E_PROTO;
                return -20;
            }
            if (type == 21) {
                const u8 *al = c->hs + c->hs_len;
                if (outlen >= 2) {
                    int desc = al[1];
                    if (desc == 0)
                        return TLS_E_IO; /* close_notify */
                    if (al[0] == 2) {
                        if (desc == 42 || desc == 43 ||
                            desc == 44 || desc == 45 ||
                            desc == 46 || desc == 48)
                            return TLS_E_CERT;
                        if (desc == 10)
                            return TLS_E_PROTO;
                        return TLS_E_HANDSHAKE;
                    }
                }
                return TLS_E_HANDSHAKE;
            }
            if (type != 22)
                return TLS_E_PROTO;
            c->hs_len += outlen;
        }
    }
}

/* consume the message tls_next_hs just returned and fold it
   into the handshake hash */
static void tls_hs_consume(tls_conn *c, int mtype, int blen)
{
    int need = blen + 4, i;
    tls_hash_msg(c, mtype, c->hs + 4, blen);
    for (i = 0; i + need < c->hs_len; i++)
        c->hs[i] = c->hs[i + need];
    c->hs_len -= need;
}

/* one anchor candidate: does this root (DER) close the
   chain at `top` - subject match, root inside its validity
   window, and the top certificate's signature verifying
   under the root's key? 1 = anchored, 0 = not this root. */
static int tls_try_anchor(tls_cert *top, const u8 *der,
                          int der_len, long long now)
{
    tls_cert root;
    if (tls_cert_parse(der, der_len, &root) != 0)
        return 0;
    if (now < root.not_before || now > root.not_after)
        return 0;
    if (!tls_bytes_eq(top->issuer, top->issuer_len,
                      root.subject, root.subject_len))
        return 0;
    return tls_cert_verify_sig(top, &root) == 0;
}

/* verify the peer's certificate chain against the trust
   anchors (the single test root first, then every entry of
   the public bundle - TLS-S2), the clock, and the dialed
   name. c->anchor records which set closed the chain. */
static int tls_verify_chain(tls_conn *c)
{
    tls_cert certs[TLS_MAX_CERTS];
    long long now = c->cfg->now(c->cfg->time_ctx);
    int i;
    if (c->ncerts < 1)
        return TLS_E_CERT;
    for (i = 0; i < c->ncerts; i++) {
        if (tls_cert_parse(c->certstore + c->cert_off[i],
                           c->cert_len[i], &certs[i]) != 0)
            return TLS_E_CERT;
        if (now < certs[i].not_before || now > certs[i].not_after)
            return TLS_E_CERT;
    }
    for (i = 0; i + 1 < c->ncerts; i++) {
        if (!tls_bytes_eq(certs[i].issuer, certs[i].issuer_len,
                          certs[i + 1].subject,
                          certs[i + 1].subject_len))
            return TLS_E_CERT;
        if (tls_cert_verify_sig(&certs[i], &certs[i + 1]) != 0)
            return TLS_E_CERT;
    }
    {
        tls_cert *top = &certs[c->ncerts - 1];
        c->anchor = -2;
        if (c->cfg->root_der &&
            tls_try_anchor(top, c->cfg->root_der,
                           c->cfg->root_der_len, now))
            c->anchor = -1; /* the single (test) root */
        for (i = 0; c->anchor == -2 &&
                    i < c->cfg->roots_count; i++) {
            if (tls_try_anchor(
                    top,
                    c->cfg->roots_blob + c->cfg->roots_off[i],
                    (int)c->cfg->roots_len[i], now))
                c->anchor = i; /* public bundle index */
        }
        if (c->anchor == -2)
            return TLS_E_CERT;
    }
    {
        int nl = tls_slen(c->cfg->server_name);
        if (!tls_cert_san_match(&certs[0], c->cfg->server_name,
                                nl))
            return TLS_E_CERT;
    }
    /* stash the leaf back for the SKE check */
    (void)certs;
    return TLS_OK;
}

/* parse + keep the leaf certificate (index 0) for SKE */
static int tls_leaf(tls_conn *c, tls_cert *leaf)
{
    if (c->ncerts < 1)
        return -1;
    return tls_cert_parse(c->certstore + c->cert_off[0],
                          c->cert_len[0], leaf);
}

static int tls_is_ip_literal(const char *s)
{
    int dots = 0, digs = 0;
    for (; *s; s++) {
        if (*s == '.') {
            dots++;
            digs = 0;
        } else if (*s >= '0' && *s <= '9') {
            digs++;
        } else {
            return 0;
        }
    }
    return dots == 3 && digs > 0;
}

/* ---------------- TLS 1.3 handshake helpers --------------
   The 1.3 transcript is kept in two hashes in parallel
   (SHA-256 in hs_hash, SHA-384 in hs_hash13) from the
   ClientHello until the ServerHello picks the suite; from
   then on only the suite's hash matters. */

/* hash one handshake message into BOTH transcript hashes */
static void tls13_hash_msg(tls_conn *c, int mtype,
                           const u8 *body, int blen)
{
    u8 hdr[4];
    tls_hash_msg(c, mtype, body, blen); /* the SHA-256 side */
    hdr[0] = (u8)mtype;
    hdr[1] = (u8)(blen >> 16);
    hdr[2] = (u8)(blen >> 8);
    hdr[3] = (u8)blen;
    tls_sha512_update(&c->hs_hash13, hdr, 4);
    if (blen > 0)
        tls_sha512_update(&c->hs_hash13, body, blen);
}

/* tls_hs_consume for the dual-hash transcript */
static void tls13_consume(tls_conn *c, int mtype, int blen)
{
    int need = blen + 4, i;
    tls13_hash_msg(c, mtype, c->hs + 4, blen);
    for (i = 0; i + need < c->hs_len; i++)
        c->hs[i] = c->hs[i + need];
    c->hs_len -= need;
}

/* send a handshake message, hashing it into both
   transcripts (the 1.2 path keeps using tls_send_hs) */
static int tls13_send_hs(tls_conn *c, int mtype,
                         const u8 *body, int blen)
{
    static u8 msg[8200];
    if (blen + 4 > (int)sizeof msg)
        return TLS_E_TOOBIG;
    msg[0] = (u8)mtype;
    msg[1] = (u8)(blen >> 16);
    msg[2] = (u8)(blen >> 8);
    msg[3] = (u8)blen;
    {
        int i;
        for (i = 0; i < blen; i++)
            msg[4 + i] = body[i];
    }
    tls13_hash_msg(c, mtype, body, blen);
    return tls_write_record(c, 22, msg, blen + 4);
}

/* snapshot of the negotiated suite's transcript hash */
static int tls13_transcript(tls_conn *c, u8 *out)
{
    if (c->hash13 == 5) {
        tls_sha512_ctx t;
        tls_sha512_copy(&t, &c->hs_hash13);
        tls_sha512_final(&t, out);
        return 48;
    }
    {
        tls_sha256_ctx t;
        tls_sha256_copy(&t, &c->hs_hash);
        tls_sha256_final(&t, out);
        return 32;
    }
}

/* HelloRetryRequest transcript surgery (RFC 8446 4.4.1):
   replace the first ClientHello in both transcripts by
   its message_hash synthetic form */
static void tls13_hrr_rehash(tls_conn *c)
{
    u8 h[48];
    {
        tls_sha256_ctx t;
        tls_sha256_copy(&t, &c->hs_hash);
        tls_sha256_final(&t, h);
    }
    tls_sha256_init(&c->hs_hash);
    tls_hash_msg(c, 0xFE, h, 32);
    {
        tls_sha512_ctx t;
        tls_sha512_copy(&t, &c->hs_hash13);
        tls_sha512_final(&t, h);
    }
    tls_sha512_init(&c->hs_hash13, 1);
    {
        u8 hdr[4];
        hdr[0] = 0xFE;
        hdr[1] = 0;
        hdr[2] = 0;
        hdr[3] = 48;
        tls_sha512_update(&c->hs_hash13, hdr, 4);
        tls_sha512_update(&c->hs_hash13, h, 48);
    }
}

/* install a TLS 1.3 traffic key/IV pair from a traffic
   secret (RFC 8446 7.3). ck receives the ChaCha20 key when
   the negotiated suite is 0x1303 (the GCM context is then
   left untouched); otherwise the key lands in g. The key
   schedule itself is suite-generic: 0x1303 hashes with
   SHA-256 exactly like 0x1301, only the record AEAD and
   its 32-byte key differ. */
static void tls13_install(tls_conn *c, const u8 *secret,
                          tls_gcm_ctx *g, u8 iv[12], u8 *ck)
{
    u8 key[32];
    int klen = c->suite == 0x1302 ? 32 : 16;
    if (c->suite == 0x1303) {
        tls13_expand_label(c->hash13, secret, "key", 0, 0,
                           ck, 32);
        tls13_expand_label(c->hash13, secret, "iv", 0, 0,
                           iv, 12);
        return;
    }
    tls13_expand_label(c->hash13, secret, "key", 0, 0, key,
                       klen);
    tls13_expand_label(c->hash13, secret, "iv", 0, 0, iv, 12);
    tls_gcm_init(g, key, klen);
}

/* TLS-S6: a resumption offer for tls_build_ch - the
   ticket identity to place in a pre_shared_key
   extension, built in its binder-less partial form
   (tls13_send_ch computes the binder over this form,
   appends the binders vector and grows the extension
   length field at ext_len_at by the same amount). */
typedef struct {
    const u8 *ticket;
    int ticket_len;
    unsigned int obf_age; /* obfuscated ticket age */
    int ext_len_at;       /* out: offset of the PSK
                             extension's length field */
    int ext_total_at;     /* out: offset of the whole
                             extensions block's length
                             field (the binders grow it
                             too) */
} tls_psk_offer;

/* Build the ClientHello body (shared by the 1.2 and 1.3
   flows: one hello offers both). group_filter: 0 = key
   shares for both groups, else only that group (the
   HelloRetryRequest answer, or the host test knob).
   cookie/cookie_len echo a HelloRetryRequest cookie.
   sid/sid_len are the legacy session id (middlebox
   compatibility mode: 32 random bytes - or, TLS-S6, a
   cached TLS 1.2 session id offered for abbreviation).
   offer, when non-NULL, appends the resumption
   extensions (psk_key_exchange_modes, then
   pre_shared_key LAST, as the RFC requires). Returns
   the body length. */
static int tls_build_ch(tls_conn *c, int group_filter,
                        const u8 *cookie, int cookie_len,
                        const u8 *sid, int sid_len,
                        const u8 xpub[32],
                        const u8 ppub[65],
                        tls_psk_offer *offer, u8 *ch)
{
    const tls_config *cfg = c->cfg;
    int n = 0, i;
    ch[n++] = 0x03;
    ch[n++] = 0x03; /* legacy_version */
    for (i = 0; i < 32; i++)
        ch[n++] = c->crand[i];
    ch[n++] = (u8)sid_len; /* legacy session id */
    for (i = 0; i < sid_len; i++)
        ch[n++] = sid[i];
    ch[n++] = 0;
    ch[n++] = 14; /* cipher suites length */
    /* TLS 1.3 preference order (TLS-S5): AES-128-GCM
       first (the suite every 1.3 server has and the one
       hardware AES makes cheapest), then
       ChaCha20-Poly1305 (the best software-only AEAD;
       preferred over AES-256-GCM, whose wider key
       schedule buys no practical margin at these record
       sizes), then AES-256-GCM; the TLS 1.2 ECDHE
       suites trail. Same order Firefox offers.
       TLS-S7: within the trailing 1.2 group the RFC
       7905 ChaCha pair (0xCCA8/0xCCA9) now leads the
       AES-GCM pair (0xC02F/0xC02B) - nothing in this
       stack has AES hardware, so on the 1.2 side the
       software-cheapest AEAD goes first (the same
       reason 0x1303 outranks 0x1302 above); the GCM
       pair stays offered behind it for servers that
       only speak AES-GCM. RSA-signed before
       ECDSA-signed inside each pair, as before. */
    ch[n++] = 0x13;
    ch[n++] = 0x01; /* TLS_AES_128_GCM_SHA256 */
    ch[n++] = 0x13;
    ch[n++] = 0x03; /* TLS_CHACHA20_POLY1305_SHA256 */
    ch[n++] = 0x13;
    ch[n++] = 0x02; /* TLS_AES_256_GCM_SHA384 */
    ch[n++] = 0xCC;
    ch[n++] = 0xA8; /* ECDHE-RSA-CHACHA20-POLY1305 */
    ch[n++] = 0xCC;
    ch[n++] = 0xA9; /* ECDHE-ECDSA-CHACHA20-POLY1305 */
    ch[n++] = 0xC0;
    ch[n++] = 0x2F;
    ch[n++] = 0xC0;
    ch[n++] = 0x2B;
    ch[n++] = 1; /* compression: null only */
    ch[n++] = 0;
    {
        int ext_at = n;
        n += 2; /* extensions length placeholder */
        if (offer)
            offer->ext_total_at = ext_at;
        if (!tls_is_ip_literal(cfg->server_name)) {
            int nl = tls_slen(cfg->server_name);
            ch[n++] = 0x00;
            ch[n++] = 0x00; /* server_name */
            ch[n++] = (u8)((nl + 5) >> 8);
            ch[n++] = (u8)(nl + 5);
            ch[n++] = (u8)((nl + 3) >> 8);
            ch[n++] = (u8)(nl + 3);
            ch[n++] = 0; /* host_name */
            ch[n++] = (u8)(nl >> 8);
            ch[n++] = (u8)nl;
            for (i = 0; i < nl; i++)
                ch[n++] = (u8)cfg->server_name[i];
        }
        /* supported_groups: x25519, secp256r1 */
        ch[n++] = 0x00;
        ch[n++] = 0x0A;
        ch[n++] = 0x00;
        ch[n++] = 0x06;
        ch[n++] = 0x00;
        ch[n++] = 0x04;
        ch[n++] = 0x00;
        ch[n++] = 0x1D;
        ch[n++] = 0x00;
        ch[n++] = 0x17;
        /* ec_point_formats: uncompressed */
        ch[n++] = 0x00;
        ch[n++] = 0x0B;
        ch[n++] = 0x00;
        ch[n++] = 0x02;
        ch[n++] = 0x01;
        ch[n++] = 0x00;
        /* signature_algorithms: the TLS 1.3 scheme list
           (PSS first); read as 1.2 (hash, sig) pairs it is
           ecdsa/rsa with SHA-256/384/512, which is exactly
           the 1.2 subset this stack verifies */
        ch[n++] = 0x00;
        ch[n++] = 0x0D;
        ch[n++] = 0x00;
        ch[n++] = 0x10;
        ch[n++] = 0x00;
        ch[n++] = 0x0E;
        {
            static const u8 schemes[14] = {
                0x08, 0x04, 0x08, 0x05, 0x08, 0x06,
                0x04, 0x03, 0x04, 0x01, 0x05, 0x01,
                0x06, 0x01,
            };
            for (i = 0; i < 14; i++)
                ch[n++] = schemes[i];
        }
        /* supported_versions: TLS 1.3, TLS 1.2 */
        ch[n++] = 0x00;
        ch[n++] = 0x2B;
        ch[n++] = 0x00;
        ch[n++] = 0x05;
        ch[n++] = 0x04;
        ch[n++] = 0x03;
        ch[n++] = 0x04;
        ch[n++] = 0x03;
        ch[n++] = 0x03;
        /* key_share: entries for the selected group(s) */
        {
            int ks_at, len_at;
            ch[n++] = 0x00;
            ch[n++] = 0x33;
            len_at = n;
            n += 2; /* extension length placeholder */
            ks_at = n;
            n += 2; /* client_shares length placeholder */
            if (group_filter == 0 || group_filter == 0x1D) {
                ch[n++] = 0x00;
                ch[n++] = 0x1D;
                ch[n++] = 0x00;
                ch[n++] = 0x20;
                for (i = 0; i < 32; i++)
                    ch[n++] = xpub[i];
            }
            if (group_filter == 0 || group_filter == 0x17) {
                ch[n++] = 0x00;
                ch[n++] = 0x17;
                ch[n++] = 0x00;
                ch[n++] = 0x41;
                for (i = 0; i < 65; i++)
                    ch[n++] = ppub[i];
            }
            ch[ks_at] = (u8)((n - ks_at - 2) >> 8);
            ch[ks_at + 1] = (u8)(n - ks_at - 2);
            ch[len_at] = (u8)((n - len_at - 2) >> 8);
            ch[len_at + 1] = (u8)(n - len_at - 2);
        }
        if (cookie && cookie_len > 0) {
            ch[n++] = 0x00;
            ch[n++] = 0x2F; /* cookie */
            ch[n++] = (u8)((cookie_len + 2) >> 8);
            ch[n++] = (u8)(cookie_len + 2);
            ch[n++] = (u8)(cookie_len >> 8);
            ch[n++] = (u8)cookie_len;
            for (i = 0; i < cookie_len; i++)
                ch[n++] = cookie[i];
        }
        if (cfg->alpn_offer) {
            /* application_layer_protocol_negotiation
               (RFC 7301): "h2" first, "http/1.1" as
               the fallback every origin speaks */
            static const u8 alpn_ext[] = {
                0x00, 0x10, 0x00, 0x0e, 0x00, 0x0c,
                0x02, 'h', '2',
                0x08, 'h', 't', 't', 'p', '/', '1', '.',
                '1',
            };
            for (i = 0; i < (int)sizeof(alpn_ext); i++)
                ch[n++] = alpn_ext[i];
        }
        /* renegotiation_info: empty */
        ch[n++] = 0xFF;
        ch[n++] = 0x01;
        ch[n++] = 0x00;
        ch[n++] = 0x01;
        ch[n++] = 0x00;
        if (offer) {
            /* psk_key_exchange_modes: psk_dhe_ke only
               (the DHE share still goes out, so a
               resumed session keeps forward secrecy) */
            ch[n++] = 0x00;
            ch[n++] = 0x2D;
            ch[n++] = 0x00;
            ch[n++] = 0x02;
            ch[n++] = 0x01;
            ch[n++] = 0x01;
            /* pre_shared_key - MUST be the last
               extension. Only the identities vector is
               written here; tls13_send_ch lays down the
               binders vector, grows this length and the
               extensions total to their final values,
               and computes the binder over the truncated
               prefix (RFC 8446 4.2.11.2: length fields
               stay at their as-if-binders-present
               values). */
            ch[n++] = 0x00;
            ch[n++] = 0x29;
            offer->ext_len_at = n;
            n += 2; /* extension length placeholder */
            {
                int idl = 2 + offer->ticket_len + 4;
                ch[n++] = (u8)(idl >> 8);
                ch[n++] = (u8)idl;
                ch[n++] = (u8)(offer->ticket_len >> 8);
                ch[n++] = (u8)offer->ticket_len;
                for (i = 0; i < offer->ticket_len; i++)
                    ch[n++] = offer->ticket[i];
                ch[n++] = (u8)(offer->obf_age >> 24);
                ch[n++] = (u8)(offer->obf_age >> 16);
                ch[n++] = (u8)(offer->obf_age >> 8);
                ch[n++] = (u8)offer->obf_age;
            }
            ch[offer->ext_len_at] =
                (u8)((n - offer->ext_len_at - 2) >> 8);
            ch[offer->ext_len_at + 1] =
                (u8)(n - offer->ext_len_at - 2);
        }
        ch[ext_at] = (u8)((n - ext_at - 2) >> 8);
        ch[ext_at + 1] = (u8)(n - ext_at - 2);
    }
    return n;
}

/* parse an ALPN extension body (ProtocolNameList):
   1 = "h2", 2 = "http/1.1", -1 = malformed or a
   protocol we did not offer */
static int tls_alpn_parse(const u8 *e, int el)
{
    int list_len, p;
    if (el < 3)
        return -1;
    list_len = (e[0] << 8) | e[1];
    if (list_len != el - 2)
        return -1;
    p = 2;
    if (p >= el)
        return -1;
    {
        int nl = e[p++];
        if (nl == 0 || p + nl != el)
            return -1; /* exactly one selection */
        if (nl == 2 && e[p] == 'h' && e[p + 1] == '2')
            return 1;
        if (nl == 8 && e[p] == 'h' && e[p + 1] == 't' &&
            e[p + 2] == 't' && e[p + 3] == 'p' &&
            e[p + 4] == '/' && e[p + 5] == '1' &&
            e[p + 6] == '.' && e[p + 7] == '1')
            return 2;
    }
    return -1;
}

typedef struct {
    int is_hrr;
    int selver; /* from supported_versions: 0x0304 / 0x0303,
                   0 when the extension is absent (TLS 1.2) */
    int suite;
    int ks_group; /* ServerHello: the share's group;
                     HelloRetryRequest: the selected group */
    const u8 *ks_data;
    int ks_len;
    const u8 *cookie;
    int cookie_len;
    int alpn;    /* HTTP2-S1: ALPN selection from the
                    ServerHello (TLS 1.2 shape): 0 absent,
                    1 h2, 2 http/1.1, -1 invalid */
    int psk_sel; /* TLS-S6: the pre_shared_key extension's
                    selected identity index, -1 when the
                    extension is absent (the server declined
                    resumption and a full handshake follows) */
} tls_sh_info;

static const u8 TLS_HRR_MAGIC[32] = {
    0xCF, 0x21, 0xAD, 0x74, 0xE5, 0x9A, 0x61, 0x11,
    0xBE, 0x1D, 0x8C, 0x02, 0x1E, 0x65, 0xB8, 0x91,
    0xC2, 0xA2, 0x11, 0x16, 0x7A, 0xBB, 0x8C, 0x5E,
    0x07, 0x9E, 0x09, 0xE2, 0xC8, 0xA8, 0x33, 0x9C,
};

/* scan a ServerHello / HelloRetryRequest body for the
   fields the version decision needs. 0 on success. */
static int tls_scan_sh(const u8 *body, int blen,
                       tls_sh_info *si)
{
    int p, extlen;
    si->is_hrr = 1;
    {
        int i;
        for (i = 0; i < 32; i++)
            if (body[2 + i] != TLS_HRR_MAGIC[i])
                si->is_hrr = 0;
    }
    si->selver = 0;
    si->suite = 0;
    si->ks_group = 0;
    si->ks_data = 0;
    si->ks_len = 0;
    si->cookie = 0;
    si->cookie_len = 0;
    si->alpn = 0;
    si->psk_sel = -1;
    if (blen < 35)
        return -1;
    p = 34;
    p += 1 + body[p]; /* session id echo */
    if (p + 3 > blen)
        return -1;
    si->suite = (body[p] << 8) | body[p + 1];
    p += 2;
    p += 1; /* compression */
    if (p + 2 > blen)
        return -1;
    extlen = (body[p] << 8) | body[p + 1];
    p += 2;
    if (p + extlen > blen)
        extlen = blen - p;
    {
        int end = p + extlen;
        while (p + 4 <= end) {
            int et = (body[p] << 8) | body[p + 1];
            int el = (body[p + 2] << 8) | body[p + 3];
            const u8 *e;
            if (p + 4 + el > end)
                return -1;
            e = body + p + 4;
            if (et == 43 && el >= 2) { /* supported_versions */
                si->selver = (e[0] << 8) | e[1];
            } else if (et == 51) { /* key_share */
                if (si->is_hrr) {
                    if (el >= 2)
                        si->ks_group = (e[0] << 8) | e[1];
                } else if (el >= 4) {
                    si->ks_group = (e[0] << 8) | e[1];
                    si->ks_len = (e[2] << 8) | e[3];
                    si->ks_data = e + 4;
                    if (si->ks_len > el - 4)
                        return -1;
                }
            } else if (et == 47 && el >= 2) { /* cookie */
                si->cookie_len = (e[0] << 8) | e[1];
                si->cookie = e + 2;
                if (si->cookie_len > el - 2)
                    return -1;
            } else if (et == 16) { /* ALPN (HTTP2-S1) */
                si->alpn = tls_alpn_parse(e, el);
            } else if (et == 41 && el >= 2) {
                /* pre_shared_key in a ServerHello carries
                   only the selected identity index
                   (TLS-S6) */
                si->psk_sel = (e[0] << 8) | e[1];
            }
            p += 4 + el;
        }
    }
    return 0;
}

/* TLS 1.2 record keys from c->master and the two
   randoms (PRF "key expansion"): AES-128-GCM key block
   client key || server key || client IV || server IV.
   Shared by the full handshake and the TLS-S6
   abbreviated (session-id resumed) one. TLS-S7: the
   ChaCha suites take an 88-byte key block instead
   (RFC 7905 section 3: client key 32 || server key 32
   || client IV 12 || server IV 12) under the same
   PRF and label - only the AEAD and the split
   differ. */
static void tls12_install_keys(tls_conn *c)
{
    u8 seed[64], kb[88];
    int i;
    for (i = 0; i < 32; i++) {
        seed[i] = c->srand[i];
        seed[32 + i] = c->crand[i];
    }
    if (tls12_suite_is_chacha(c->suite)) {
        tls_prf(c->master, 48, "key expansion", seed, 64,
                kb, 88);
        for (i = 0; i < 32; i++) {
            c->wck12[i] = kb[i];
            c->rck12[i] = kb[32 + i];
        }
        for (i = 0; i < 12; i++) {
            c->wiv12[i] = kb[64 + i];
            c->riv12[i] = kb[76 + i];
        }
        return;
    }
    tls_prf(c->master, 48, "key expansion", seed, 64, kb,
            40);
    tls_gcm_init(&c->wgc, kb, 16);
    tls_gcm_init(&c->rgc, kb + 16, 16);
    for (i = 0; i < 4; i++) {
        c->wiv[i] = kb[32 + i];
        c->riv[i] = kb[36 + i];
    }
}

/* the TLS 1.2 handshake from the server flight on. The
   ClientHello (which offered both versions) has already
   been sent by tls_handshake; eph_* are the secp256r1
   key-share keypair from that hello. */
static int tls12_rest(tls_conn *c, const u8 *eph_priv_in,
                      const u8 *eph_pub_in,
                      const u8 *xpriv_in, const u8 *xpub_in)
{
    const tls_config *cfg = c->cfg;
    int r, i;
    int got_sh = 0, got_cert = 0, got_ske = 0, cert_req = 0;
    int resumed12 = 0, ccs12 = 0;
    u8 ske_pub[65];
    int ske_hash_alg = 0, ske_sig_alg = 0, ske_curve = 0;
    u8 ske_params[70];
    int ske_params_len = 0;
    u8 ske_sig_buf[520];
    int ske_sig_len = 0;
    u8 eph_priv[32], eph_pub[65];
    u8 eph_xpriv[32], eph_xpub[32];
    u8 premaster[32];
    for (i = 0; i < 32; i++) {
        eph_priv[i] = eph_priv_in[i];
        eph_xpriv[i] = xpriv_in[i];
        eph_xpub[i] = xpub_in[i];
    }
    for (i = 0; i < 65; i++)
        eph_pub[i] = eph_pub_in[i];

    /* ---- server flight ---- */
    for (;;) {
        int mtype, blen;
        const u8 *body;
        r = tls_next_hs(c, &mtype, &body, &blen);
        if (r == -20 && resumed12) {
            /* TLS-S6: the server's ChangeCipherSpec in
               an abbreviated flight - the next record
               is its Finished under the resumed keys */
            ccs12 = 1;
            break;
        }
        if (r != TLS_OK)
            return r;
        if (resumed12)
            /* the session-id echo promised the
               abbreviated flight (ServerHello, CCS,
               Finished); any other message after the
               hello is a protocol violation */
            return TLS_E_PROTO;
        if (mtype == 2) { /* ServerHello */
            if (blen < 38)
                return TLS_E_PROTO;
            if (body[0] != 0x03 || body[1] != 0x03)
                return TLS_E_HANDSHAKE;
            for (i = 0; i < 32; i++)
                c->srand[i] = body[2 + i];
            /* TLS-S6: session-id resumption. If the
               hello's session id comes back byte-equal,
               the server resumed our cached session and
               the abbreviated flight follows. Otherwise
               the id in this hello is the server's fresh
               assignment: capture it (with the master
               secret this handshake is about to derive)
               for the caller to cache. */
            {
                int sl = body[34];
                if (35 + sl > blen)
                    return TLS_E_PROTO;
                if (cfg->sid12 && cfg->master12 &&
                    sl > 0 && sl == cfg->sid12_len) {
                    int same = 1;
                    for (i = 0; i < sl; i++)
                        if (body[35 + i] != cfg->sid12[i])
                            same = 0;
                    if (same)
                        resumed12 = 1;
                }
                if (!resumed12 && sl > 0 && sl <= 32) {
                    for (i = 0; i < sl; i++)
                        c->sid12[i] = body[35 + i];
                    c->sid12_len = sl;
                    c->sid12_valid = 1;
                }
            }
            /* RFC 8446 4.1.3 downgrade sentinel: the hello
               offered TLS 1.3, so a server that supports it
               must not land us on 1.2 with the sentinel in
               its random - that is a downgrade attempt */
            {
                static const u8 dg[7] = {'D', 'O', 'W', 'N',
                                         'G', 'R', 'D'};
                int k, isdg = 1;
                for (k = 0; k < 7; k++)
                    if (c->srand[24 + k] != dg[k])
                        isdg = 0;
                if (isdg &&
                    (c->srand[31] == 1 || c->srand[31] == 0))
                    return TLS_E_HANDSHAKE;
            }
            {
                int p = 34 + 1 + body[34];
                if (p + 3 > blen)
                    return TLS_E_PROTO;
                c->suite = (body[p] << 8) | body[p + 1];
                if (c->suite != TLS_SUITE_ECDHE_RSA_GCM &&
                    c->suite != TLS_SUITE_ECDHE_ECDSA_GCM &&
                    !tls12_suite_is_chacha(c->suite))
                    return TLS_E_HANDSHAKE;
                if (body[p + 2] != 0)
                    return TLS_E_HANDSHAKE;
            }
            got_sh = 1;
            tls_hs_consume(c, mtype, blen);
        } else if (mtype == 11) { /* Certificate */
            int p = 3, total, off = 0;
            if (blen < 3)
                return TLS_E_PROTO;
            total = (body[0] << 16) | (body[1] << 8) | body[2];
            if (total > blen - 3)
                return TLS_E_PROTO;
            c->ncerts = 0;
            while (p < 3 + total) {
                int cl;
                if (p + 3 > 3 + total)
                    return TLS_E_PROTO;
                cl = (body[p] << 16) | (body[p + 1] << 8) |
                     body[p + 2];
                p += 3;
                if (p + cl > 3 + total || cl <= 0)
                    return TLS_E_PROTO;
                if (c->ncerts >= TLS_MAX_CERTS ||
                    off + cl > TLS_CERTSTORE)
                    return TLS_E_TOOBIG;
                c->cert_off[c->ncerts] = off;
                c->cert_len[c->ncerts] = cl;
                for (i = 0; i < cl; i++)
                    c->certstore[off + i] = body[p + i];
                off += cl;
                c->ncerts++;
                p += cl;
            }
            got_cert = 1;
            tls_hs_consume(c, mtype, blen);
            r = tls_verify_chain(c);
            if (r != TLS_OK)
                return r;
        } else if (mtype == 12) { /* ServerKeyExchange */
            int p = 0, sl;
            if (blen < 4)
                return TLS_E_PROTO;
            if (body[0] != 3) /* named_curve */
                return TLS_E_HANDSHAKE;
            ske_curve = (body[1] << 8) | body[2];
            if (ske_curve != 0x17 && ske_curve != 0x1D)
                return TLS_E_HANDSHAKE;
            sl = body[3];
            /* secp256r1: a 65-byte uncompressed point;
               x25519 (advertised in the hello since TLS-S3,
               and 1.3-capable servers pick it for 1.2 too):
               a bare 32-byte u-coordinate */
            if (ske_curve == 0x17) {
                if (sl != 65 || 4 + sl > blen || body[4] != 4)
                    return TLS_E_PROTO;
            } else {
                if (sl != 32 || 4 + sl > blen)
                    return TLS_E_PROTO;
            }
            ske_params_len = 4 + sl;
            for (i = 0; i < ske_params_len; i++)
                ske_params[i] = body[i];
            for (i = 0; i < sl; i++)
                ske_pub[i] = body[4 + i];
            p = 4 + sl;
            if (p + 4 > blen)
                return TLS_E_PROTO;
            ske_hash_alg = body[p];
            ske_sig_alg = body[p + 1];
            ske_sig_len = (body[p + 2] << 8) | body[p + 3];
            if (p + 4 + ske_sig_len > blen ||
                ske_sig_len > (int)sizeof ske_sig_buf)
                return TLS_E_PROTO;
            {
                int k;
                for (k = 0; k < ske_sig_len; k++)
                    ske_sig_buf[k] = body[p + 4 + k];
            }
            got_ske = 1;
            tls_hs_consume(c, mtype, blen);
            /* verify the signature over
               client_random || server_random || params with
               the leaf key */
            {
                tls_cert leaf;
                u8 signed_buf[32 + 32 + 70];
                u8 digest[64];
                int hlen;
                if (!got_cert || tls_leaf(c, &leaf) != 0)
                    return TLS_E_CERT;
                for (i = 0; i < 32; i++) {
                    signed_buf[i] = c->crand[i];
                    signed_buf[32 + i] = c->srand[i];
                }
                for (i = 0; i < ske_params_len; i++)
                    signed_buf[64 + i] = ske_params[i];
                if (tls12_suite_is_rsa(c->suite) &&
                    ske_hash_alg == 8) {
                    /* rsa_pss_rsae_sha256/384/512 (0x0804/5/6):
                       now that the hello advertises the PSS
                       schemes, a server may sign the TLS 1.2
                       key exchange with one; the scheme byte
                       implies the hash for both the digest
                       and MGF1 */
                    int halg = ske_sig_alg == 4 ? 4 :
                               ske_sig_alg == 5 ? 5 :
                               ske_sig_alg == 6 ? 6 : 0;
                    if (!halg || leaf.key_kind != 1)
                        return TLS_E_CERT;
                    if (tls_hash(halg, signed_buf,
                                 64 + ske_params_len, digest) < 0)
                        return TLS_E_HANDSHAKE;
                    if (tls_rsa_pss_verify_digest(
                            leaf.rsa_mod, leaf.rsa_mod_len,
                            leaf.rsa_exp, leaf.rsa_exp_len,
                            halg, halg, digest, ske_sig_buf) != 0)
                        return TLS_E_CERT;
                } else if (tls12_suite_is_rsa(c->suite)) {
                    hlen = tls_hash(ske_hash_alg, signed_buf,
                                    64 + ske_params_len, digest);
                    if (hlen < 0)
                        return TLS_E_HANDSHAKE;
                    if (ske_sig_alg != 1 || leaf.key_kind != 1)
                        return TLS_E_CERT;
                    if (tls_rsa_verify_digest(
                            leaf.rsa_mod, leaf.rsa_mod_len,
                            leaf.rsa_exp, leaf.rsa_exp_len,
                            ske_hash_alg, digest, ske_sig_buf) != 0)
                        return TLS_E_CERT;
                } else {
                    tls_der d, seq;
                    int tag, vlen, rawlen;
                    const u8 *val, *raw;
                    u8 rr[32], ss[32];
                    int k;
                    if (ske_sig_alg != 3 || leaf.key_kind != 2)
                        return TLS_E_CERT;
                    hlen = tls_hash(ske_hash_alg, signed_buf,
                                    64 + ske_params_len, digest);
                    if (hlen < 0)
                        return TLS_E_HANDSHAKE;
                    d.p = ske_sig_buf;
                    d.len = ske_sig_len;
                    if (tls_der_read(&d, &tag, &val, &vlen, &raw,
                                     &rawlen) != 0 ||
                        tag != 0x30)
                        return TLS_E_CERT;
                    seq.p = val;
                    seq.len = vlen;
                    for (k = 0; k < 32; k++)
                        rr[k] = ss[k] = 0;
                    {
                        const u8 *iv;
                        int ivl;
                        if (tls_der_read(&seq, &tag, &iv, &ivl,
                                         &raw, &rawlen) != 0 ||
                            tag != 0x02)
                            return TLS_E_CERT;
                        if (ivl > 1 && iv[0] == 0) {
                            iv++;
                            ivl--;
                        }
                        if (ivl > 32)
                            return TLS_E_CERT;
                        for (k = 0; k < ivl; k++)
                            rr[32 - ivl + k] = iv[k];
                        if (tls_der_read(&seq, &tag, &iv, &ivl,
                                         &raw, &rawlen) != 0 ||
                            tag != 0x02)
                            return TLS_E_CERT;
                        if (ivl > 1 && iv[0] == 0) {
                            iv++;
                            ivl--;
                        }
                        if (ivl > 32)
                            return TLS_E_CERT;
                        for (k = 0; k < ivl; k++)
                            ss[32 - ivl + k] = iv[k];
                    }
                    if (tls_p256_ecdsa_verify(leaf.ec_pub,
                                              ske_hash_alg,
                                              digest, rr, ss) != 0)
                        return TLS_E_CERT;
                }
            }
        } else if (mtype == 13) { /* CertificateRequest */
            cert_req = 1;
            tls_hs_consume(c, mtype, blen);
        } else if (mtype == 14) { /* ServerHelloDone */
            tls_hs_consume(c, mtype, blen);
            break;
        } else if (mtype == 0) { /* HelloRequest: ignore */
            tls_hs_consume(c, mtype, blen);
        } else {
            return TLS_E_PROTO;
        }
    }
    if (resumed12) {
        /* TLS-S6 abbreviated flight: the CCS is in and
           the server Finished is next, encrypted under
           keys expanded from the CACHED master secret
           and this hello's fresh randoms. */
        if (!got_sh || !ccs12)
            return TLS_E_HANDSHAKE;
        for (i = 0; i < 48; i++)
            c->master[i] = cfg->master12[i];
        tls12_install_keys(c);
        c->renc = 1;
        {
            int mtype, blen;
            const u8 *body;
            u8 hfin[32], vd[12];
            tls_sha256_ctx tmp;
            r = tls_next_hs(c, &mtype, &body, &blen);
            if (r != TLS_OK)
                return r;
            if (mtype != 20 || blen != 12)
                return TLS_E_PROTO;
            tls_sha256_copy(&tmp, &c->hs_hash);
            tls_sha256_final(&tmp, hfin);
            tls_prf(c->master, 48, "server finished",
                    hfin, 32, vd, 12);
            for (i = 0; i < 12; i++)
                if (body[i] != vd[i])
                    return TLS_E_PROTO;
            tls_hs_consume(c, mtype, blen);
        }
        {
            static const u8 ccs[1] = {1};
            r = tls_write_record(c, 20, ccs, 1);
            if (r != TLS_OK)
                return r;
        }
        c->wenc = 1;
        {
            u8 hfin[32], vd[12];
            tls_sha256_ctx tmp;
            tls_sha256_copy(&tmp, &c->hs_hash);
            tls_sha256_final(&tmp, hfin);
            tls_prf(c->master, 48, "client finished",
                    hfin, 32, vd, 12);
            r = tls_send_hs(c, 20, vd, 12);
            if (r != TLS_OK)
                return r;
        }
        c->ver = 12;
        c->resumed = 1;
        return TLS_OK;
    }
    if (!got_sh || !got_cert || !got_ske)
        return TLS_E_HANDSHAKE;

    /* ---- key schedule ---- */
    if (ske_curve == 0x1D) {
        if (tls_x25519(eph_xpriv, ske_pub, premaster) != 0)
            return TLS_E_HANDSHAKE;
    } else if (tls_p256_ecdh(eph_priv, ske_pub, premaster) != 0) {
        return TLS_E_HANDSHAKE;
    }
    {
        u8 seed[64];
        int i2;
        for (i2 = 0; i2 < 32; i2++) {
            seed[i2] = c->crand[i2];
            seed[32 + i2] = c->srand[i2];
        }
        tls_prf(premaster, 32, "master secret", seed, 64,
                c->master, 48);
        tls12_install_keys(c);
    }

    /* ---- client flight ---- */
    if (cert_req) {
        static const u8 empty_list[3] = {0, 0, 0};
        r = tls_send_hs(c, 11, empty_list, 3);
        if (r != TLS_OK)
            return r;
    }
    {
        u8 cke[70];
        int cn = 0;
        if (ske_curve == 0x1D) {
            cke[cn++] = 32;
            for (i = 0; i < 32; i++)
                cke[cn++] = eph_xpub[i];
        } else {
            cke[cn++] = 65;
            for (i = 0; i < 65; i++)
                cke[cn++] = eph_pub[i];
        }
        r = tls_send_hs(c, 16, cke, cn);
        if (r != TLS_OK)
            return r;
    }
    {
        static const u8 ccs[1] = {1};
        r = tls_write_record(c, 20, ccs, 1);
        if (r != TLS_OK)
            return r;
    }
    c->wenc = 1;
    {
        u8 hfin[32], vd[12];
        tls_sha256_ctx tmp;
        tls_sha256_copy(&tmp, &c->hs_hash);
        tls_sha256_final(&tmp, hfin);
        tls_prf(c->master, 48, "client finished", hfin, 32, vd,
                12);
        r = tls_send_hs(c, 20, vd, 12);
        if (r != TLS_OK)
            return r;
    }
    /* ---- server CCS + Finished ---- */
    {
        int mtype, blen;
        const u8 *body;
        r = tls_next_hs(c, &mtype, &body, &blen);
        if (r != -20)
            return r == TLS_OK ? TLS_E_PROTO : r;
    }
    c->renc = 1;
    {
        int mtype, blen;
        const u8 *body;
        u8 hfin[32], vd[12];
        tls_sha256_ctx tmp;
        r = tls_next_hs(c, &mtype, &body, &blen);
        if (r != TLS_OK)
            return r;
        if (mtype != 20 || blen != 12)
            return TLS_E_PROTO;
        tls_sha256_copy(&tmp, &c->hs_hash);
        tls_sha256_final(&tmp, hfin);
        tls_prf(c->master, 48, "server finished", hfin, 32, vd,
                12);
        for (i = 0; i < 12; i++)
            if (body[i] != vd[i])
                return TLS_E_PROTO;
        tls_hs_consume(c, mtype, blen);
    }
    c->ver = 12;
    return TLS_OK;
}

/* verify a TLS 1.3 CertificateVerify (RFC 8446 4.4.3):
   the signature covers 64 spaces || the context string ||
   0x00 || the transcript hash through Certificate, under
   the leaf key and the negotiated scheme. Only the
   schemes this stack can check are accepted:
   rsa_pss_rsae_sha256/384/512 and
   ecdsa_secp256r1_sha256; the rsa_pkcs1_* schemes are
   refused here (RFC forbids them in CertificateVerify). */
static int tls13_verify_cv(tls_conn *c, int scheme,
                           const u8 *sig, int siglen,
                           const u8 *thash)
{
    tls_cert leaf;
    u8 content[64 + 34 + 48], digest[64];
    int n = 0, i, halg;
    if (tls_leaf(c, &leaf) != 0)
        return TLS_E_CERT;
    for (i = 0; i < 64; i++)
        content[n++] = 0x20;
    {
        static const char ctxs[] =
            "TLS 1.3, server CertificateVerify";
        for (i = 0; ctxs[i]; i++)
            content[n++] = (u8)ctxs[i];
    }
    content[n++] = 0;
    for (i = 0; i < tls13_hlen(c->hash13); i++)
        content[n++] = thash[i];
    if (scheme == 0x0804 || scheme == 0x0805 ||
        scheme == 0x0806) {
        if (leaf.key_kind != 1)
            return TLS_E_CERT;
        halg = scheme == 0x0804 ? 4 : scheme == 0x0805 ? 5 : 6;
        if (tls_hash(halg, content, n, digest) < 0)
            return TLS_E_CERT;
        return tls_rsa_pss_verify_digest(
                   leaf.rsa_mod, leaf.rsa_mod_len, leaf.rsa_exp,
                   leaf.rsa_exp_len, halg, halg, digest, sig) == 0
                   ? TLS_OK
                   : TLS_E_CERT;
    }
    if (scheme == 0x0403) {
        tls_der d, seq;
        int tag, vlen, rawlen;
        const u8 *val, *raw;
        u8 rr[32], ss[32];
        int k;
        if (leaf.key_kind != 2)
            return TLS_E_CERT;
        if (tls_hash(4, content, n, digest) < 0)
            return TLS_E_CERT;
        d.p = sig;
        d.len = siglen;
        if (tls_der_read(&d, &tag, &val, &vlen, &raw, &rawlen) != 0 ||
            tag != 0x30)
            return TLS_E_CERT;
        seq.p = val;
        seq.len = vlen;
        for (k = 0; k < 32; k++)
            rr[k] = ss[k] = 0;
        for (k = 0; k < 2; k++) {
            const u8 *iv;
            int ivl, j;
            u8 *dst = k == 0 ? rr : ss;
            if (tls_der_read(&seq, &tag, &iv, &ivl, &raw,
                             &rawlen) != 0 ||
                tag != 0x02)
                return TLS_E_CERT;
            if (ivl > 1 && iv[0] == 0) {
                iv++;
                ivl--;
            }
            if (ivl > 32)
                return TLS_E_CERT;
            for (j = 0; j < ivl; j++)
                dst[32 - ivl + j] = iv[j];
        }
        return tls_p256_ecdsa_verify(leaf.ec_pub, 4, digest, rr,
                                     ss) == 0
                   ? TLS_OK
                   : TLS_E_CERT;
    }
    return TLS_E_CERT;
}

/* the TLS 1.3 handshake from the (already scanned, still
   unconsumed) ServerHello on. si describes that hello;
   xpriv/ppriv are the two key-share private keys from the
   ClientHello. */
static int tls13_rest(tls_conn *c, tls_sh_info *si, int ccs_sent,
                      const u8 *xpriv, const u8 *ppriv)
{
    int r, i, hl;
    u8 shared[32];
    u8 early[48], derived[48], hssec[48];
    u8 chs[48], shs[48], master[48];
    u8 th[48], fkey[48], want[48];
    int got_cert = 0, got_cv = 0, cert_req = 0;
    u8 cr_ctx[256];
    int cr_ctx_len = 0;
    int sh_blen;
    int psk_sel = 0;

    if (si->suite != 0x1301 && si->suite != 0x1302 &&
        si->suite != 0x1303)
        return TLS_E_HANDSHAKE;
    c->suite = si->suite;
    /* 0x1303 hashes with SHA-256, exactly like 0x1301;
       only 0x1302 switches the schedule to SHA-384 */
    c->hash13 = si->suite == 0x1302 ? 5 : 4;
    hl = tls13_hlen(c->hash13);

    /* TLS-S6: the server selected our resumption PSK
       (pre_shared_key in the ServerHello). We offer
       exactly one identity, so only index 0 is legal;
       the negotiated suite's hash must be the PSK's
       hash (a ticket is bound to its issuing hash).
       A selection runs the abbreviated flight: no
       Certificate / CertificateVerify follows. */
    if (si->psk_sel >= 0) {
        if (!c->psk_offered || si->psk_sel != 0 ||
            c->psk_hash != c->hash13)
            return TLS_E_HANDSHAKE;
        psk_sel = 1;
        c->resumed = 1;
    }

    /* (EC)DHE with the server's key share */
    if (si->ks_group == 0x1D) {
        if (!si->ks_data || si->ks_len != 32)
            return TLS_E_HANDSHAKE;
        if (tls_x25519(xpriv, si->ks_data, shared) != 0)
            return TLS_E_HANDSHAKE;
    } else if (si->ks_group == 0x17) {
        u8 pub[65];
        if (!si->ks_data || si->ks_len != 65)
            return TLS_E_HANDSHAKE;
        for (i = 0; i < 65; i++)
            pub[i] = si->ks_data[i];
        if (tls_p256_ecdh(ppriv, pub, shared) != 0)
            return TLS_E_HANDSHAKE;
    } else {
        return TLS_E_HANDSHAKE;
    }

    sh_blen = (c->hs[1] << 16) | (c->hs[2] << 8) | c->hs[3];
    tls13_consume(c, 2, sh_blen);

    /* key schedule down to the handshake traffic secrets
       (no PSK selected: the early secret's IKM is all
       zeros; TLS-S6: with a PSK selected, the early
       secret parked by tls13_send_ch - extracted from
       the PSK itself - takes its place) */
    {
        u8 zero[48], eh[48];
        if (psk_sel) {
            for (i = 0; i < hl; i++)
                early[i] = c->early_psk[i];
        } else {
            for (i = 0; i < 48; i++)
                zero[i] = 0;
            tls13_extract(c->hash13, 0, 0, zero, hl,
                          early);
        }
        tls_hash(c->hash13, (const u8 *)"", 0, eh);
        tls13_derive_secret(c->hash13, early, "derived", eh,
                            derived);
        tls13_extract(c->hash13, derived, hl, shared, 32,
                      hssec);
        tls13_transcript(c, th);
        tls13_derive_secret(c->hash13, hssec, "c hs traffic",
                            th, chs);
        tls13_derive_secret(c->hash13, hssec, "s hs traffic",
                            th, shs);
    }
    tls13_install(c, shs, &c->rgc13, c->riv13, c->rck13);
    tls13_install(c, chs, &c->wgc13, c->wiv13, c->wck13);
    c->ver = 13;
    c->rseq = 0;
    c->wseq = 0;
    c->renc = 1;
    c->wenc = 1;
    if (!ccs_sent) {
        /* the middlebox-compatibility dummy CCS */
        static const u8 ccs[1] = {1};
        r = tls_write_record(c, 20, ccs, 1);
        if (r != TLS_OK)
            return r;
    }

    /* ---- encrypted server flight ---- */
    for (;;) {
        int mtype, blen;
        const u8 *body;
        r = tls_next_hs(c, &mtype, &body, &blen);
        if (r == -20)
            continue; /* the server's compat CCS: drop it */
        if (r != TLS_OK)
            return r;
        if (mtype == 8) {
            /* EncryptedExtensions: ALPN lives here in
               TLS 1.3 (HTTP2-S1); anything else we do
               not negotiate is skipped */
            int p = 0, extlen;
            if (blen < 2)
                return TLS_E_PROTO;
            extlen = (body[0] << 8) | body[1];
            if (extlen > blen - 2)
                return TLS_E_PROTO;
            p = 2;
            while (p + 4 <= 2 + extlen) {
                int et = (body[p] << 8) | body[p + 1];
                int el = (body[p + 2] << 8) | body[p + 3];
                if (p + 4 + el > 2 + extlen)
                    return TLS_E_PROTO;
                if (et == 16) {
                    int a = tls_alpn_parse(body + p + 4,
                                           el);
                    if (a < 0 || !c->cfg->alpn_offer)
                        return TLS_E_HANDSHAKE;
                    c->alpn = a;
                }
                p += 4 + el;
            }
            tls13_consume(c, mtype, blen);
        } else if (mtype == 11) {
            /* Certificate, TLS 1.3 form: request context,
               then per-entry cert + extensions. A resumed
               session (TLS-S6) never carries one - the
               server already proved itself via the PSK. */
            int p = 0, total, off = 0, ctxlen;
            if (psk_sel)
                return TLS_E_PROTO;
            if (blen < 1)
                return TLS_E_PROTO;
            ctxlen = body[p++];
            p += ctxlen;
            if (p + 3 > blen)
                return TLS_E_PROTO;
            total = (body[p] << 16) | (body[p + 1] << 8) |
                    body[p + 2];
            p += 3;
            if (total > blen - p)
                return TLS_E_PROTO;
            c->ncerts = 0;
            {
                int end = p + total;
                while (p < end) {
                    int cl, xl;
                    if (p + 3 > end)
                        return TLS_E_PROTO;
                    cl = (body[p] << 16) |
                         (body[p + 1] << 8) | body[p + 2];
                    p += 3;
                    if (cl <= 0 || p + cl + 2 > end)
                        return TLS_E_PROTO;
                    if (c->ncerts >= TLS_MAX_CERTS ||
                        off + cl > TLS_CERTSTORE)
                        return TLS_E_TOOBIG;
                    c->cert_off[c->ncerts] = off;
                    c->cert_len[c->ncerts] = cl;
                    for (i = 0; i < cl; i++)
                        c->certstore[off + i] = body[p + i];
                    off += cl;
                    c->ncerts++;
                    p += cl;
                    xl = (body[p] << 8) | body[p + 1];
                    p += 2 + xl;
                    if (p > end)
                        return TLS_E_PROTO;
                }
            }
            got_cert = 1;
            tls13_consume(c, mtype, blen);
            r = tls_verify_chain(c);
            if (r != TLS_OK)
                return r;
        } else if (mtype == 13) { /* CertificateRequest */
            if (blen < 1)
                return TLS_E_PROTO;
            cr_ctx_len = body[0];
            if (cr_ctx_len > blen - 1 ||
                cr_ctx_len > (int)sizeof cr_ctx)
                return TLS_E_PROTO;
            for (i = 0; i < cr_ctx_len; i++)
                cr_ctx[i] = body[1 + i];
            cert_req = 1;
            tls13_consume(c, mtype, blen);
        } else if (mtype == 15) { /* CertificateVerify */
            int scheme, slen;
            u8 thcv[48];
            if (psk_sel || !got_cert)
                return TLS_E_PROTO;
            if (blen < 4)
                return TLS_E_PROTO;
            scheme = (body[0] << 8) | body[1];
            slen = (body[2] << 8) | body[3];
            if (4 + slen > blen)
                return TLS_E_PROTO;
            /* the CV transcript is the hash state through
               Certificate - i.e. now, before this message
               is folded in */
            tls13_transcript(c, thcv);
            r = tls13_verify_cv(c, scheme, body + 4, slen,
                                thcv);
            if (r != TLS_OK)
                return r;
            got_cv = 1;
            tls13_consume(c, mtype, blen);
        } else if (mtype == 20) { /* Finished */
            /* a full handshake must have shown a
               certificate and its verify; a resumed one
               (TLS-S6) shows neither, by design */
            if (!psk_sel && (!got_cert || !got_cv))
                return TLS_E_PROTO;
            if (blen != hl)
                return TLS_E_PROTO;
            tls13_transcript(c, th);
            tls13_expand_label(c->hash13, shs, "finished", 0,
                               0, fkey, hl);
            tls13_hmac(c->hash13, fkey, hl, th, hl, want);
            for (i = 0; i < hl; i++)
                if (body[i] != want[i])
                    return TLS_E_PROTO;
            tls13_consume(c, mtype, blen);
            break;
        } else {
            return TLS_E_PROTO;
        }
    }

    /* master secret + application traffic secrets on the
       transcript through the server Finished */
    {
        u8 zero[48], eh[48];
        for (i = 0; i < 48; i++)
            zero[i] = 0;
        tls_hash(c->hash13, (const u8 *)"", 0, eh);
        tls13_derive_secret(c->hash13, hssec, "derived", eh,
                            derived);
        tls13_extract(c->hash13, derived, hl, zero, hl,
                      master);
        tls13_transcript(c, th);
        tls13_derive_secret(c->hash13, master, "c ap traffic",
                            th, c->c_ap13);
        tls13_derive_secret(c->hash13, master, "s ap traffic",
                            th, c->s_ap13);
    }

    /* ---- client flight (still under handshake keys) ---- */
    if (cert_req) {
        /* no client certificate: an empty list echoing
           the request context */
        u8 cb[300];
        int cn = 0;
        cb[cn++] = (u8)cr_ctx_len;
        for (i = 0; i < cr_ctx_len; i++)
            cb[cn++] = cr_ctx[i];
        cb[cn++] = 0;
        cb[cn++] = 0;
        cb[cn++] = 0;
        r = tls13_send_hs(c, 11, cb, cn);
        if (r != TLS_OK)
            return r;
    }
    {
        u8 thf[48];
        tls13_transcript(c, thf);
        tls13_expand_label(c->hash13, chs, "finished", 0, 0,
                           fkey, hl);
        tls13_hmac(c->hash13, fkey, hl, thf, hl, want);
        r = tls13_send_hs(c, 20, want, hl);
        if (r != TLS_OK)
            return r;
    }
    /* TLS-S6: the resumption master secret rides the
       transcript through the client Finished (just
       sent); park it in the conn so a NewSessionTicket
       arriving later in tls_read_app can be turned
       into the next connection's PSK. Computed on
       full and resumed handshakes alike - a resumed
       session earns fresh tickets the same way. */
    {
        u8 thr[48];
        tls13_transcript(c, thr);
        tls13_derive_secret(c->hash13, master,
                            "res master", thr,
                            c->res_master);
        c->res_master_ok = 1;
#ifdef TLS_DBG_BINDER
        {
            extern u8 tls_dbg_thr[48];
            extern u8 tls_dbg_master[48];
            int k;
            for (k = 0; k < 48; k++) {
                tls_dbg_thr[k] = thr[k];
                tls_dbg_master[k] = master[k];
            }
        }
#endif
    }
    /* switch both directions to the application keys */
    tls13_install(c, c->c_ap13, &c->wgc13, c->wiv13, c->wck13);
    c->wseq = 0;
    tls13_install(c, c->s_ap13, &c->rgc13, c->riv13, c->rck13);
    c->rseq = 0;
    return TLS_OK;
}

/* TLS-S6: send the ClientHello (the first flight, or
   the HelloRetryRequest answer). When the config
   carries a live resumption PSK for this server, the
   hello offers it: tls_build_ch appends
   psk_key_exchange_modes and a binder-less
   pre_shared_key (partial form), the binder is
   computed over the partial hello's transcript hash
   (RFC 8446 4.4.1 + 4.2.11.2: binder_key =
   Derive-Secret(Early Secret, "ext binder", Hash("")),
   binder = HMAC(Expand-Label(binder_key, "finished"),
   partial hash)), then the binders vector is appended,
   both length fields grow by its size, and the message
   goes out whole - the running transcripts therefore
   see the full hello, exactly as the server does. The
   offered PSK's early secret is parked in the conn;
   tls13_rest consumes it only when the server selects
   the PSK. An expired ticket is never offered (the
   caller checks too - this is the second gate, on the
   same now() clock the caller stamped it with). */
#ifdef TLS_DBG_BINDER
/* host-test instrumentation: the binder pipeline's
   intermediate values from the last tls13_send_ch, for
   cross-checking against an independent implementation.
   Never defined in the guest build. */
u8 tls_dbg_th[48], tls_dbg_bk[48], tls_dbg_fk[48],
   tls_dbg_binder[48], tls_dbg_early[48], tls_dbg_thr[48],
   tls_dbg_master[48];
int tls_dbg_hl;
#endif

static int tls13_send_ch(tls_conn *c, int group_filter,
                         const u8 *cookie, int cookie_len,
                         const u8 *sid, int sid_len,
                         const u8 *xpub, const u8 *ppub)
{
    const tls_config *cfg = c->cfg;
    static u8 ch[1600];
    tls_psk_offer off;
    int offer = 0, n, i, hl = 0;

    if (cfg->psk && cfg->psk_ticket && cfg->psk_len > 0 &&
        cfg->psk_ticket_len > 0 &&
        cfg->psk_ticket_len <= 256 &&
        (cfg->psk_hash == 4 || cfg->psk_hash == 5) &&
        cfg->psk_len == tls13_hlen(cfg->psk_hash)) {
        long long now = cfg->now ? cfg->now(cfg->time_ctx)
                                  : 0;
        if (!cfg->now || cfg->psk_expiry == 0 ||
            now < cfg->psk_expiry) {
            long long age_ms =
                (now - cfg->psk_obtained) * 1000;
            if (age_ms < 0)
                age_ms = 0;
            off.ticket = cfg->psk_ticket;
            off.ticket_len = cfg->psk_ticket_len;
            off.obf_age = (unsigned int)(
                (unsigned long long)age_ms +
                cfg->psk_age_add);
            off.ext_len_at = 0;
            off.ext_total_at = 0;
            hl = tls13_hlen(cfg->psk_hash);
            tls13_extract(cfg->psk_hash, 0, 0, cfg->psk,
                          cfg->psk_len, c->early_psk);
            c->psk_offered = 1;
            c->psk_hash = cfg->psk_hash;
            offer = 1;
        }
    }
    n = tls_build_ch(c, group_filter, cookie, cookie_len,
                     sid, sid_len, xpub, ppub,
                     offer ? &off : 0, ch);
    if (offer) {
        int halg = cfg->psk_hash;
        int npart = n, grow = 2 + 1 + hl, el;
        u8 th[48], eh[48], bkey[48], fkey[48], binder[48];
        u8 hdr[4];
        /* RFC 8446 4.2.11.2: the binder is an HMAC over
           the transcript hash of the ClientHello
           truncated right after the PSK identities, but
           with every length field (message, extensions
           block, pre_shared_key extension) set AS IF
           binders of the correct length were present.
           So: lay down the binders vector placeholder
           first, grow both length fields to their final
           values, hash only the truncated prefix under
           the full-length header, then write the binder
           into its slot. */
        ch[n++] = (u8)((1 + hl) >> 8);
        ch[n++] = (u8)(1 + hl);
        ch[n++] = (u8)hl;
        for (i = 0; i < hl; i++)
            ch[n++] = 0;
        el = ((ch[off.ext_len_at] << 8) |
              ch[off.ext_len_at + 1]) + grow;
        ch[off.ext_len_at] = (u8)(el >> 8);
        ch[off.ext_len_at + 1] = (u8)el;
        el = ((ch[off.ext_total_at] << 8) |
              ch[off.ext_total_at + 1]) + grow;
        ch[off.ext_total_at] = (u8)(el >> 8);
        ch[off.ext_total_at + 1] = (u8)el;
        hdr[0] = 1;
        hdr[1] = (u8)(n >> 16);
        hdr[2] = (u8)(n >> 8);
        hdr[3] = (u8)n;
        if (halg == 5) {
            tls_sha512_ctx t;
            tls_sha512_copy(&t, &c->hs_hash13);
            tls_sha512_update(&t, hdr, 4);
            tls_sha512_update(&t, ch, npart);
            tls_sha512_final(&t, th);
        } else {
            tls_sha256_ctx t;
            tls_sha256_copy(&t, &c->hs_hash);
            tls_sha256_update(&t, hdr, 4);
            tls_sha256_update(&t, ch, npart);
            tls_sha256_final(&t, th);
        }
        tls_hash(halg, (const u8 *)"", 0, eh);
        /* a resumption PSK's binder key takes the
           "res binder" label (RFC 8446 7.1); "ext
           binder" is only for externally provisioned
           PSKs, which this client never offers */
        tls13_derive_secret(halg, c->early_psk,
                            "res binder", eh, bkey);
        tls13_expand_label(halg, bkey, "finished", 0, 0,
                           fkey, hl);
        tls13_hmac(halg, fkey, hl, th, hl, binder);
        for (i = 0; i < hl; i++)
            ch[npart + 3 + i] = binder[i];
#ifdef TLS_DBG_BINDER
        tls_dbg_hl = hl;
        for (i = 0; i < hl; i++) {
            tls_dbg_th[i] = th[i];
            tls_dbg_bk[i] = bkey[i];
            tls_dbg_fk[i] = fkey[i];
            tls_dbg_binder[i] = binder[i];
            tls_dbg_early[i] = c->early_psk[i];
        }
#endif
    }
    return tls13_send_hs(c, 1, ch, n);
}

/* handshake entry: one ClientHello offering TLS 1.3 and
   1.2, then the version fork - a HelloRetryRequest is
   answered once, a 1.3 ServerHello runs tls13_rest, and a
   1.2 ServerHello (still unconsumed in the reassembly
   buffer) hands over to the RFC 5246 flow. */
static int tls_handshake(tls_conn *c)
{
    const tls_config *cfg = c->cfg;
    u8 xpriv[32], xpub[32], ppriv[32], ppub[65];
    u8 sid[32], rnd[32];
    int r, ccs_sent = 0, hrr_done = 0, sid_len = 32, i;
    tls_sh_info si;

    cfg->rand_bytes(cfg->rng_ctx, c->crand, 32);
    /* TLS-S6: a cached TLS 1.2 session id for this
       server rides in the legacy session-id field (it
       doubles as the 1.3 compatibility id - a 1.3
       server simply echoes it back). Without one, a
       fresh random compatibility id, as before. */
    if (cfg->sid12 && cfg->master12 &&
        cfg->sid12_len > 0 && cfg->sid12_len <= 32) {
        for (i = 0; i < cfg->sid12_len; i++)
            sid[i] = cfg->sid12[i];
        sid_len = cfg->sid12_len;
    } else {
        cfg->rand_bytes(cfg->rng_ctx, sid, 32);
    }
    cfg->rand_bytes(cfg->rng_ctx, rnd, 32);
    tls_x25519_keypair(rnd, xpriv, xpub);
    cfg->rand_bytes(cfg->rng_ctx, rnd, 32);
    tls_p256_keypair(rnd, ppriv, ppub);

    r = tls13_send_ch(c, cfg->force_group, 0, 0, sid,
                      sid_len, xpub, ppub);
    if (r != TLS_OK)
        return r;

    for (;;) {
        int mtype, blen;
        const u8 *body;
        r = tls_next_hs(c, &mtype, &body, &blen);
        if (r == -20)
            continue; /* a compatibility CCS may precede the
                         hello (openssl sends one right after
                         a HelloRetryRequest) */
        if (r != TLS_OK)
            return r;
        if (mtype != 2)
            return TLS_E_PROTO;
        if (tls_scan_sh(body, blen, &si) != 0)
            return TLS_E_PROTO;
        if (!si.is_hrr)
            break;
        if (hrr_done)
            return TLS_E_HANDSHAKE;
        hrr_done = 1;
        if (si.selver != 0x0304)
            return TLS_E_HANDSHAKE;
        if (si.ks_group != 0x1D && si.ks_group != 0x17)
            return TLS_E_HANDSHAKE;
        tls13_hrr_rehash(c);
        tls13_consume(c, 2, blen);
        {
            static const u8 ccs[1] = {1};
            r = tls_write_record(c, 20, ccs, 1);
            if (r != TLS_OK)
                return r;
        }
        ccs_sent = 1;
        /* TLS-S6: the second hello re-offers the PSK;
           tls13_send_ch recomputes the binder over the
           post-HRR transcript (message_hash(CH1) || HRR
           || partial CH2), as the RFC requires */
        r = tls13_send_ch(c, si.ks_group, si.cookie,
                          si.cookie_len, sid, sid_len,
                          xpub, ppub);
        if (r != TLS_OK)
            return r;
    }
    if (si.alpn < 0 ||
        (si.alpn > 0 && !cfg->alpn_offer))
        return TLS_E_HANDSHAKE;
    if (si.alpn > 0)
        c->alpn = si.alpn; /* TLS 1.2 shape; a 1.3
                              server repeats it in
                              EncryptedExtensions,
                              which overwrites with
                              the same value */
    if (si.selver == 0x0304)
        return tls13_rest(c, &si, ccs_sent, xpriv, ppriv);
    if (si.selver != 0 && si.selver != 0x0303)
        return TLS_E_HANDSHAKE;
    /* TLS 1.2: the ServerHello is still sitting unconsumed
       in the reassembly buffer; the 1.2 flow re-reads it
       from there */
    return tls12_rest(c, ppriv, ppub, xpriv, xpub);
}

/* application data: >0 bytes read, 0 = orderly close
   (close_notify or transport EOF), negative = error */
static int tls_read_app(tls_conn *c, u8 *buf, int cap)
{
    if (c->app_off < c->app_len) {
        int left = c->app_len - c->app_off;
        int take = left < cap ? left : cap;
        int i;
        for (i = 0; i < take; i++)
            buf[i] = c->app[c->app_off + i];
        c->app_off += take;
        if (c->app_off == c->app_len) {
            c->app_off = 0;
            c->app_len = 0;
        }
        return take;
    }
    if (c->closed)
        return 0;
    for (;;) {
        int type, outlen, r;
        r = tls_read_record(c, &type, c->app, c->app_cap,
                            &outlen);
        if (r == TLS_E_IO) {
            c->closed = 1;
            return 0;
        }
        if (r != TLS_OK)
            return r;
        if (type == 23) {
            c->app_len = outlen;
            c->app_off = 0;
            if (outlen == 0)
                continue;
            return tls_read_app(c, buf, cap);
        }
        if (type == 21) {
            if (outlen >= 2 && c->app[1] == 0) {
                c->closed = 1;
                return 0;
            }
            return TLS_E_HANDSHAKE;
        }
        if (type == 22) {
            /* post-handshake handshake messages: a TLS 1.2
               HelloRequest is ignored. TLS 1.3 carries
               NewSessionTicket (TLS-S6: parsed and turned
               into a resumption PSK for the caller to
               cache - see the mt == 4 branch below) and
               KeyUpdate (honored: the read
               secret rolls at once, and a requested
               reciprocal update is answered under the
               current write keys before ours roll too) */
            if (c->ver == 13) {
                int off = 0;
                while (off + 4 <= outlen) {
                    int mt = c->app[off];
                    int ml = (c->app[off + 1] << 16) |
                             (c->app[off + 2] << 8) |
                             c->app[off + 3];
                    const u8 *bd = c->app + off + 4;
                    if (off + 4 + ml > outlen)
                        return TLS_E_PROTO;
                    if (mt == 4) {
#ifdef TLS_DBG_BINDER
                        {
                            extern void tls_dbg_nst(
                                const u8 *p, int n2);
                            tls_dbg_nst(bd, ml);
                        }
#endif
                        /* NewSessionTicket (TLS-S6): parse
                           it and derive the resumption PSK
                           (HKDF-Expand-Label over the
                           resumption master secret with
                           the ticket nonce) for the caller
                           to cache per server. A malformed
                           or oversize ticket is dropped
                           exactly like before - the
                           connection itself is unaffected,
                           that server just earns no cache
                           entry. The trailing extensions
                           (e.g. max_early_data_size) are
                           ignored: this client sends no
                           early data. */
                        if (c->res_master_ok && ml >= 11) {
                            int p = 0, nl, tl, ok = 1;
                            u32 life, ageadd;
                            u8 nonce[64];
                            life = ((u32)bd[0] << 24) |
                                   ((u32)bd[1] << 16) |
                                   ((u32)bd[2] << 8) |
                                   (u32)bd[3];
                            ageadd = ((u32)bd[4] << 24) |
                                     ((u32)bd[5] << 16) |
                                     ((u32)bd[6] << 8) |
                                     (u32)bd[7];
                            p = 8;
                            nl = bd[p++];
                            if (nl > 64 || p + nl + 2 > ml)
                                ok = 0;
                            if (ok) {
                                int k;
                                for (k = 0; k < nl; k++)
                                    nonce[k] = bd[p + k];
                                p += nl;
                                tl = (bd[p] << 8) | bd[p + 1];
                                p += 2;
                                if (tl <= 0 || tl > 256 ||
                                    p + tl > ml)
                                    ok = 0;
                            }
                            if (ok) {
                                int hl2 =
                                    tls13_hlen(c->hash13);
                                int k;
                                tls13_expand_label(
                                    c->hash13, c->res_master,
                                    "resumption", nonce, nl,
                                    c->nst_psk, hl2);
                                c->nst_psk_len = hl2;
                                for (k = 0; k < tl; k++)
                                    c->nst_ticket[k] =
                                        bd[p + k];
                                c->nst_ticket_len = tl;
                                c->nst_lifetime = life;
                                c->nst_age_add = ageadd;
                                c->nst_hash = c->hash13;
                                c->nst_suite = c->suite;
                                c->nst_valid = 1;
                            }
                        }
                    } else if (mt == 24) {
                        int req, i, hl = tls13_hlen(c->hash13);
                        u8 nx[48];
                        if (ml < 1 || bd[0] > 1)
                            return TLS_E_PROTO;
                        req = bd[0];
                        tls13_expand_label(c->hash13,
                                           c->s_ap13,
                                           "traffic upd", 0, 0,
                                           nx, hl);
                        for (i = 0; i < 48; i++)
                            c->s_ap13[i] = nx[i];
                        tls13_install(c, c->s_ap13, &c->rgc13,
                                      c->riv13, c->rck13);
                        c->rseq = 0;
                        if (req == 1) {
                            u8 kum[5];
                            kum[0] = 24;
                            kum[1] = 0;
                            kum[2] = 0;
                            kum[3] = 1;
                            kum[4] = 0; /* not requested */
                            r = tls_write_record(c, 22, kum, 5);
                            if (r != TLS_OK)
                                return r;
                            tls13_expand_label(c->hash13,
                                               c->c_ap13,
                                               "traffic upd",
                                               0, 0, nx, hl);
                            for (i = 0; i < 48; i++)
                                c->c_ap13[i] = nx[i];
                            tls13_install(c, c->c_ap13,
                                          &c->wgc13, c->wiv13,
                                          c->wck13);
                            c->wseq = 0;
                        }
                    } else {
                        return TLS_E_PROTO;
                    }
                    off += 4 + ml;
                }
            }
            continue;
        }
        return TLS_E_PROTO;
    }
}

static int tls_write_app(tls_conn *c, const u8 *buf, int len)
{
    while (len > 0) {
        int take = len > 16384 ? 16384 : len;
        int r = tls_write_record(c, 23, buf, take);
        if (r != TLS_OK)
            return r;
        buf += take;
        len -= take;
    }
    return TLS_OK;
}

static void tls_close(tls_conn *c)
{
    static const u8 alert[2] = {1, 0}; /* warning close_notify */
    if (!c->closed)
        tls_write_record(c, 21, alert, 2);
    c->closed = 1;
}
