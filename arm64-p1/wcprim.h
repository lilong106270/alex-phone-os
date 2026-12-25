/* wcprim.h - CRYPTO-S1 WebCrypto primitive core.
 *
 * Pure C, no allocation, no libc beyond string.h: the
 * same header is compiled into the guest (crypto.c,
 * BUILD_UI group) and into the host vector test
 * (state/crypto-s1/test-prim.c).  Randomness comes
 * from wc_rng(), supplied by the includer: in the
 * guest that is js_host_rtc_rng (virtio-rng pool,
 * counter-expansion fallback with a serial warning -
 * stated entropy口径), on the host a seeded PRNG so
 * key generation is reproducible under test.
 *
 * Contents: SHA-1/256/384/512, HMAC, PBKDF2, HKDF,
 * AES-128/192/256 (encrypt+decrypt) with GCM, CBC
 * (PKCS#7), CTR and RFC 3394 key wrap, a fixed-size
 * bignum (<= 4096 bit) with Montgomery modexp,
 * binary extended-GCD inverse and Miller-Rabin prime
 * generation for RSA (<= 2048 bit, stated cap), and
 * NIST P-256 (Jacobian point arithmetic, ECDSA with
 * RFC 6979 deterministic k, ECDH).  Padding schemes
 * (PKCS#1 v1.5, PSS, OAEP) and ASN.1/JWK live in the
 * embedded JS layer (state/crypto-s1/crypto.js).
 *
 * Nothing here is constant-time hardened beyond
 * data-independent loop counts in the bignum modexp
 * ladder shape; stated residual, real-device line
 * owns side-channel hardening.
 */
#ifndef WCPRIM_H
#define WCPRIM_H
#include <stdint.h>
#include <string.h>

typedef uint8_t wc_u8;
typedef uint16_t wc_u16;
typedef uint32_t wc_u32;
typedef uint64_t wc_u64;

extern void wc_rng(wc_u8 *buf, int len);

/* hash ids */
#define WC_SHA1 1
#define WC_SHA256 256
#define WC_SHA384 384
#define WC_SHA512 512
static int wc_hash_len(int alg)
{
    return alg == WC_SHA1 ? 20 : alg == WC_SHA256 ? 32
           : alg == WC_SHA384 ? 48 : alg == WC_SHA512 ? 64 : 0;
}
static int wc_hash_block(int alg)
{
    return (alg == WC_SHA384 || alg == WC_SHA512) ? 128 : 64;
}

/* ---------------- SHA-1 / SHA-256 ---------------- */
static wc_u32 wc_rotr32(wc_u32 x, int n)
{
    return (x >> n) | (x << (32 - n));
}
static wc_u32 wc_rotl32(wc_u32 x, int n)
{
    return (x << n) | (x >> (32 - n));
}
static void wc_sha1_block(wc_u32 h[5], const wc_u8 *blk)
{
    wc_u32 w[80];
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((wc_u32)blk[4 * i] << 24) |
               ((wc_u32)blk[4 * i + 1] << 16) |
               ((wc_u32)blk[4 * i + 2] << 8) | blk[4 * i + 3];
    for (i = 16; i < 80; i++)
        w[i] = wc_rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^
                             w[i - 16],
                         1);
    {
        wc_u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (i = 0; i < 80; i++) {
            wc_u32 f, k, t;
            if (i < 20) {
                f = (b & c) | (~b & d);
                k = 0x5A827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }
            t = wc_rotl32(a, 5) + f + e + k + w[i];
            e = d; d = c; c = wc_rotl32(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
}
static void wc_sha1(const wc_u8 *p, int len, wc_u8 out[20])
{
    wc_u32 h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu,
                   0x10325476u, 0xC3D2E1F0u};
    wc_u64 bits = (wc_u64)(unsigned)len * 8;
    int off = 0, i;
    while (len - off >= 64) {
        wc_sha1_block(h, p + off);
        off += 64;
    }
    {
        wc_u8 blk[128];
        int rem = len - off;
        memset(blk, 0, sizeof blk);
        if (rem > 0)
            memcpy(blk, p + off, rem);
        blk[rem] = 0x80;
        if (rem >= 56) {
            wc_sha1_block(h, blk);
            memset(blk, 0, 64);
        }
        for (i = 0; i < 8; i++)
            blk[63 - i] = (wc_u8)(bits >> (8 * i));
        wc_sha1_block(h, blk);
    }
    for (i = 0; i < 5; i++) {
        out[4 * i] = (wc_u8)(h[i] >> 24);
        out[4 * i + 1] = (wc_u8)(h[i] >> 16);
        out[4 * i + 2] = (wc_u8)(h[i] >> 8);
        out[4 * i + 3] = (wc_u8)h[i];
    }
}

static const wc_u32 wc_sha256_k[64] = {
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
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};
static void wc_sha256_block(wc_u32 h[8], const wc_u8 *blk)
{
    wc_u32 w[64];
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((wc_u32)blk[4 * i] << 24) |
               ((wc_u32)blk[4 * i + 1] << 16) |
               ((wc_u32)blk[4 * i + 2] << 8) | blk[4 * i + 3];
    for (i = 16; i < 64; i++) {
        wc_u32 s0 = wc_rotr32(w[i - 15], 7) ^
                    wc_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        wc_u32 s1 = wc_rotr32(w[i - 2], 17) ^
                    wc_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    {
        wc_u32 a = h[0], b = h[1], c = h[2], d = h[3],
               e = h[4], f = h[5], g = h[6], hh = h[7];
        for (i = 0; i < 64; i++) {
            wc_u32 S1 = wc_rotr32(e, 6) ^ wc_rotr32(e, 11) ^
                        wc_rotr32(e, 25);
            wc_u32 ch = (e & f) ^ (~e & g);
            wc_u32 t1 = hh + S1 + ch + wc_sha256_k[i] + w[i];
            wc_u32 S0 = wc_rotr32(a, 2) ^ wc_rotr32(a, 13) ^
                        wc_rotr32(a, 22);
            wc_u32 mj = (a & b) ^ (a & c) ^ (b & c);
            wc_u32 t2 = S0 + mj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
}
static void wc_sha256(const wc_u8 *p, int len, wc_u8 out[32])
{
    wc_u32 h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u,
                   0xa54ff53au, 0x510e527fu, 0x9b05688cu,
                   0x1f83d9abu, 0x5be0cd19u};
    wc_u64 bits = (wc_u64)(unsigned)len * 8;
    int off = 0, i;
    while (len - off >= 64) {
        wc_sha256_block(h, p + off);
        off += 64;
    }
    {
        wc_u8 blk[128];
        int rem = len - off;
        memset(blk, 0, sizeof blk);
        if (rem > 0)
            memcpy(blk, p + off, rem);
        blk[rem] = 0x80;
        if (rem >= 56) {
            wc_sha256_block(h, blk);
            memset(blk, 0, 64);
        }
        for (i = 0; i < 8; i++)
            blk[63 - i] = (wc_u8)(bits >> (8 * i));
        wc_sha256_block(h, blk);
    }
    for (i = 0; i < 8; i++) {
        out[4 * i] = (wc_u8)(h[i] >> 24);
        out[4 * i + 1] = (wc_u8)(h[i] >> 16);
        out[4 * i + 2] = (wc_u8)(h[i] >> 8);
        out[4 * i + 3] = (wc_u8)h[i];
    }
}

/* ---------------- SHA-512 / SHA-384 ---------------- */
static wc_u64 wc_rotr64(wc_u64 x, int n)
{
    return (x >> n) | (x << (64 - n));
}
static const wc_u64 wc_sha512_k[80] = {
    0x428a2f98d728ae22ull, 0x7137449123ef65cdull,
    0xb5c0fbcfec4d3b2full, 0xe9b5dba58189dbbcull,
    0x3956c25bf348b538ull, 0x59f111f1b605d019ull,
    0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull,
    0xd807aa98a3030242ull, 0x12835b0145706fbeull,
    0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull,
    0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull,
    0x9bdc06a725c71235ull, 0xc19bf174cf692694ull,
    0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull,
    0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull,
    0x2de92c6f592b0275ull, 0x4a7484aa6ea6e483ull,
    0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull,
    0x983e5152ee66dfabull, 0xa831c66d2db43210ull,
    0xb00327c898fb213full, 0xbf597fc7beef0ee4ull,
    0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull,
    0x06ca6351e003826full, 0x142929670a0e6e70ull,
    0x27b70a8546d22ffcull, 0x2e1b21385c26c926ull,
    0x4d2c6dfc5ac42aedull, 0x53380d139d95b3dfull,
    0x650a73548baf63deull, 0x766a0abb3c77b2a8ull,
    0x81c2c92e47edaee6ull, 0x92722c851482353bull,
    0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull,
    0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull,
    0xd192e819d6ef5218ull, 0xd69906245565a910ull,
    0xf40e35855771202aull, 0x106aa07032bbd1b8ull,
    0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull,
    0x2748774cdf8eeb99ull, 0x34b0bcb5e19b48a8ull,
    0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull,
    0x5b9cca4f7763e373ull, 0x682e6ff3d6b2b8a3ull,
    0x748f82ee5defb2fcull, 0x78a5636f43172f60ull,
    0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
    0x90befffa23631e28ull, 0xa4506cebde82bde9ull,
    0xbef9a3f7b2c67915ull, 0xc67178f2e372532bull,
    0xca273eceea26619cull, 0xd186b8c721c0c207ull,
    0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull,
    0x06f067aa72176fbaull, 0x0a637dc5a2c898a6ull,
    0x113f9804bef90daeull, 0x1b710b35131c471bull,
    0x28db77f523047d84ull, 0x32caab7b40c72493ull,
    0x3c9ebe0a15c9bebcull, 0x431d67c49c100d4cull,
    0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull,
    0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull
};
static void wc_sha512_block(wc_u64 h[8], const wc_u8 *blk)
{
    wc_u64 w[80];
    int i;
    for (i = 0; i < 16; i++) {
        wc_u64 v = 0;
        int j;
        for (j = 0; j < 8; j++)
            v = (v << 8) | blk[8 * i + j];
        w[i] = v;
    }
    for (i = 16; i < 80; i++) {
        wc_u64 s0 = wc_rotr64(w[i - 15], 1) ^
                    wc_rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        wc_u64 s1 = wc_rotr64(w[i - 2], 19) ^
                    wc_rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    {
        wc_u64 a = h[0], b = h[1], c = h[2], d = h[3],
               e = h[4], f = h[5], g = h[6], hh = h[7];
        for (i = 0; i < 80; i++) {
            wc_u64 S1 = wc_rotr64(e, 14) ^ wc_rotr64(e, 18) ^
                        wc_rotr64(e, 41);
            wc_u64 ch = (e & f) ^ (~e & g);
            wc_u64 t1 = hh + S1 + ch + wc_sha512_k[i] + w[i];
            wc_u64 S0 = wc_rotr64(a, 28) ^ wc_rotr64(a, 34) ^
                        wc_rotr64(a, 39);
            wc_u64 mj = (a & b) ^ (a & c) ^ (b & c);
            wc_u64 t2 = S0 + mj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
}
static void wc_sha512(const wc_u8 *p, int len, wc_u8 *out,
                      int is384)
{
    static const wc_u64 h512[8] = {
        0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull,
        0x3c6ef372fe94f82bull, 0xa54ff53a5f1d36f1ull,
        0x510e527fade682d1ull, 0x9b05688c2b3e6c1full,
        0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull
    };
    static const wc_u64 h384[8] = {
        0xcbbb9d5dc1059ed8ull, 0x629a292a367cd507ull,
        0x9159015a3070dd17ull, 0x152fecd8f70e5939ull,
        0x67332667ffc00b31ull, 0x8eb44a8768581511ull,
        0xdb0c2e0d64f98fa7ull, 0x47b5481dbefa4fa4ull
    };
    wc_u64 h[8];
    wc_u64 bits = (wc_u64)(unsigned)len * 8;
    int off = 0, i, outlen = is384 ? 48 : 64;
    memcpy(h, is384 ? h384 : h512, sizeof h);
    while (len - off >= 128) {
        wc_sha512_block(h, p + off);
        off += 128;
    }
    {
        wc_u8 blk[256];
        int rem = len - off;
        memset(blk, 0, sizeof blk);
        if (rem > 0)
            memcpy(blk, p + off, rem);
        blk[rem] = 0x80;
        if (rem >= 112) {
            wc_sha512_block(h, blk);
            memset(blk, 0, 128);
        }
        for (i = 0; i < 8; i++)
            blk[127 - i] = (wc_u8)(bits >> (8 * i));
        wc_sha512_block(h, blk);
    }
    for (i = 0; i < outlen; i++)
        out[i] = (wc_u8)(h[i / 8] >> (56 - 8 * (i % 8)));
}
static void wc_digest(int alg, const wc_u8 *p, int len,
                      wc_u8 *out)
{
    if (alg == WC_SHA1)
        wc_sha1(p, len, out);
    else if (alg == WC_SHA256)
        wc_sha256(p, len, out);
    else
        wc_sha512(p, len, out, alg == WC_SHA384);
}
/* two-part digest for HMAC without a big scratch copy:
   caller guarantees total fits the stack buffer path
   below via chunked re-hash of concatenated parts is
   NOT possible with one-shot API, so HMAC builds the
   inner message in a bounded static-size buffer and
   the JS layer caps data at WC_DATA_CAP. */
#define WC_DATA_CAP (1 << 20)
static wc_u8 wc_scratch[WC_DATA_CAP + 256];

static void wc_hmac(int alg, const wc_u8 *key, int klen,
                    const wc_u8 *msg, int mlen, wc_u8 *out)
{
    int bs = wc_hash_block(alg), hl = wc_hash_len(alg);
    wc_u8 k[128], inner[64];
    int i;
    memset(k, 0, sizeof k);
    if (klen > bs)
        wc_digest(alg, key, klen, k);
    else if (klen > 0)
        memcpy(k, key, klen);
    for (i = 0; i < bs; i++)
        wc_scratch[i] = (wc_u8)(k[i] ^ 0x36);
    if (mlen > 0)
        memcpy(wc_scratch + bs, msg, mlen);
    wc_digest(alg, wc_scratch, bs + mlen, inner);
    for (i = 0; i < bs; i++)
        wc_scratch[i] = (wc_u8)(k[i] ^ 0x5c);
    memcpy(wc_scratch + bs, inner, hl);
    wc_digest(alg, wc_scratch, bs + hl, out);
}
static void wc_pbkdf2(int alg, const wc_u8 *pass, int plen,
                      const wc_u8 *salt, int slen, int iter,
                      wc_u8 *out, int outlen)
{
    int hl = wc_hash_len(alg), done = 0, block = 1;
    while (done < outlen) {
        wc_u8 u[64], t[64];
        int i, j, take;
        /* U1 = HMAC(pass, salt || INT32_BE(block)) */
        if (slen > 0)
            memcpy(wc_scratch, salt, slen);
        wc_scratch[slen] = (wc_u8)(block >> 24);
        wc_scratch[slen + 1] = (wc_u8)(block >> 16);
        wc_scratch[slen + 2] = (wc_u8)(block >> 8);
        wc_scratch[slen + 3] = (wc_u8)block;
        /* wc_hmac uses wc_scratch itself: copy salt msg
           aside first via a second region */
        {
            static wc_u8 msg[8192];
            int ml = slen + 4;
            if (ml > (int)sizeof msg)
                ml = (int)sizeof msg;
            memcpy(msg, wc_scratch, ml);
            wc_hmac(alg, pass, plen, msg, ml, u);
        }
        memcpy(t, u, hl);
        for (i = 1; i < iter; i++) {
            wc_u8 prev[64];
            memcpy(prev, u, hl);
            wc_hmac(alg, pass, plen, prev, hl, u);
            for (j = 0; j < hl; j++)
                t[j] ^= u[j];
        }
        take = outlen - done < hl ? outlen - done : hl;
        memcpy(out + done, t, take);
        done += take;
        block++;
    }
}
static void wc_hkdf(int alg, const wc_u8 *ikm, int ikmlen,
                    const wc_u8 *salt, int slen,
                    const wc_u8 *info, int ilen, wc_u8 *out,
                    int outlen)
{
    int hl = wc_hash_len(alg), done = 0;
    wc_u8 prk[64], t[64], zeros[128];
    int tlen = 0, counter = 1;
    memset(zeros, 0, sizeof zeros);
    if (!salt || slen == 0) {
        salt = zeros;
        slen = hl;
    }
    wc_hmac(alg, salt, slen, ikm, ikmlen, prk);
    while (done < outlen) {
        static wc_u8 msg[8192 + 64];
        int ml = 0, take;
        if (tlen > 0) {
            memcpy(msg, t, tlen);
            ml += tlen;
        }
        if (ilen > 0) {
            int cp = ilen;
            if (ml + cp > (int)sizeof msg - 1)
                cp = (int)sizeof msg - 1 - ml;
            memcpy(msg + ml, info, cp);
            ml += cp;
        }
        msg[ml++] = (wc_u8)counter;
        wc_hmac(alg, prk, hl, msg, ml, t);
        tlen = hl;
        take = outlen - done < hl ? outlen - done : hl;
        memcpy(out + done, t, take);
        done += take;
        counter++;
    }
}

/* ---------------- AES ---------------- */
static wc_u8 wc_aes_sbox[256], wc_aes_inv_sbox[256];
static int wc_aes_ready;
static wc_u8 wc_xtime(wc_u8 a)
{
    return (wc_u8)((a << 1) ^ ((a & 0x80) ? 0x1b : 0));
}
static wc_u8 wc_gf_mul(wc_u8 a, wc_u8 b)
{
    wc_u8 r = 0;
    while (b) {
        if (b & 1)
            r ^= a;
        a = wc_xtime(a);
        b >>= 1;
    }
    return r;
}
static void wc_aes_init(void)
{
    int i, j;
    if (wc_aes_ready)
        return;
    for (i = 0; i < 256; i++) {
        wc_u8 inv = 0;
        if (i != 0)
            for (j = 1; j < 256; j++)
                if (wc_gf_mul((wc_u8)i, (wc_u8)j) == 1) {
                    inv = (wc_u8)j;
                    break;
                }
        {
            wc_u8 x = inv, s = inv;
            for (j = 0; j < 4; j++) {
                x = (wc_u8)((x << 1) | (x >> 7));
                s ^= x;
            }
            wc_aes_sbox[i] = (wc_u8)(s ^ 0x63);
            wc_aes_inv_sbox[wc_aes_sbox[i]] = (wc_u8)i;
        }
    }
    wc_aes_ready = 1;
}
typedef struct {
    wc_u8 rk[240];
    int rounds;
} wc_aes_ctx;
static void wc_aes_expand(wc_aes_ctx *c, const wc_u8 *key,
                          int klen)
{
    static const wc_u8 rcon[10] = {0x01, 0x02, 0x04, 0x08,
                                   0x10, 0x20, 0x40, 0x80,
                                   0x1b, 0x36};
    int nk = klen / 4, nr = nk + 6, i, j;
    wc_aes_init();
    memcpy(c->rk, key, klen);
    for (i = nk; i < 4 * (nr + 1); i++) {
        wc_u8 t[4];
        for (j = 0; j < 4; j++)
            t[j] = c->rk[4 * (i - 1) + j];
        if (i % nk == 0) {
            wc_u8 x = t[0];
            t[0] = (wc_u8)(wc_aes_sbox[t[1]] ^ rcon[i / nk - 1]);
            t[1] = wc_aes_sbox[t[2]];
            t[2] = wc_aes_sbox[t[3]];
            t[3] = wc_aes_sbox[x];
        } else if (nk > 6 && i % nk == 4) {
            for (j = 0; j < 4; j++)
                t[j] = wc_aes_sbox[t[j]];
        }
        for (j = 0; j < 4; j++)
            c->rk[4 * i + j] =
                (wc_u8)(c->rk[4 * (i - nk) + j] ^ t[j]);
    }
    c->rounds = nr;
}
static void wc_aes_encrypt(const wc_aes_ctx *c,
                           const wc_u8 in[16], wc_u8 out[16])
{
    wc_u8 s[16];
    int i, r;
    for (i = 0; i < 16; i++)
        s[i] = (wc_u8)(in[i] ^ c->rk[i]);
    for (r = 1; r <= c->rounds; r++) {
        wc_u8 t[16];
        for (i = 0; i < 16; i++)
            s[i] = wc_aes_sbox[s[i]];
        for (i = 0; i < 16; i++) {
            int row = i % 4, col = i / 4;
            t[i] = s[4 * ((col + row) % 4) + row];
        }
        memcpy(s, t, 16);
        if (r < c->rounds) {
            for (i = 0; i < 4; i++) {
                wc_u8 *x = s + 4 * i;
                wc_u8 a0 = x[0], a1 = x[1], a2 = x[2],
                      a3 = x[3];
                x[0] = (wc_u8)(wc_gf_mul(a0, 2) ^
                               wc_gf_mul(a1, 3) ^ a2 ^ a3);
                x[1] = (wc_u8)(a0 ^ wc_gf_mul(a1, 2) ^
                               wc_gf_mul(a2, 3) ^ a3);
                x[2] = (wc_u8)(a0 ^ a1 ^ wc_gf_mul(a2, 2) ^
                               wc_gf_mul(a3, 3));
                x[3] = (wc_u8)(wc_gf_mul(a0, 3) ^ a1 ^ a2 ^
                               wc_gf_mul(a3, 2));
            }
        }
        for (i = 0; i < 16; i++)
            s[i] ^= c->rk[16 * r + i];
    }
    memcpy(out, s, 16);
}
static void wc_aes_decrypt(const wc_aes_ctx *c,
                           const wc_u8 in[16], wc_u8 out[16])
{
    wc_u8 s[16];
    int i, r;
    for (i = 0; i < 16; i++)
        s[i] = (wc_u8)(in[i] ^ c->rk[16 * c->rounds + i]);
    for (r = c->rounds - 1; r >= 0; r--) {
        wc_u8 t[16];
        /* InvShiftRows */
        for (i = 0; i < 16; i++) {
            int row = i % 4, col = i / 4;
            t[i] = s[4 * ((col - row + 4) % 4) + row];
        }
        for (i = 0; i < 16; i++)
            s[i] = wc_aes_inv_sbox[t[i]];
        for (i = 0; i < 16; i++)
            s[i] ^= c->rk[16 * r + i];
        if (r > 0) {
            for (i = 0; i < 4; i++) {
                wc_u8 *x = s + 4 * i;
                wc_u8 a0 = x[0], a1 = x[1], a2 = x[2],
                      a3 = x[3];
                x[0] = (wc_u8)(wc_gf_mul(a0, 14) ^
                               wc_gf_mul(a1, 11) ^
                               wc_gf_mul(a2, 13) ^
                               wc_gf_mul(a3, 9));
                x[1] = (wc_u8)(wc_gf_mul(a0, 9) ^
                               wc_gf_mul(a1, 14) ^
                               wc_gf_mul(a2, 11) ^
                               wc_gf_mul(a3, 13));
                x[2] = (wc_u8)(wc_gf_mul(a0, 13) ^
                               wc_gf_mul(a1, 9) ^
                               wc_gf_mul(a2, 14) ^
                               wc_gf_mul(a3, 11));
                x[3] = (wc_u8)(wc_gf_mul(a0, 11) ^
                               wc_gf_mul(a1, 13) ^
                               wc_gf_mul(a2, 9) ^
                               wc_gf_mul(a3, 14));
            }
        }
    }
    memcpy(out, s, 16);
}
/* AES-CTR: counter is the full 128-bit block, only the
   low length_bits increment (WebCrypto AES-CTR). */
static void wc_aes_ctr(const wc_u8 *key, int klen,
                       const wc_u8 counter[16], int length_bits,
                       const wc_u8 *in, int len, wc_u8 *out)
{
    wc_aes_ctx c;
    wc_u8 ctr[16], ks[16];
    int off = 0, i;
    wc_aes_expand(&c, key, klen);
    memcpy(ctr, counter, 16);
    while (off < len) {
        int take = len - off < 16 ? len - off : 16;
        wc_aes_encrypt(&c, ctr, ks);
        for (i = 0; i < take; i++)
            out[off + i] = (wc_u8)(in[off + i] ^ ks[i]);
        off += take;
        /* increment low length_bits as big-endian counter */
        {
            int bits = length_bits;
            for (i = 15; i >= 0 && bits > 0; i--) {
                int takebits = bits > 8 ? 8 : bits;
                wc_u8 mask = takebits == 8
                                 ? 0xff
                                 : (wc_u8)((1 << takebits) - 1);
                wc_u8 v = (wc_u8)((ctr[i] & mask) + 1);
                ctr[i] = (wc_u8)((ctr[i] & ~mask) | (v & mask));
                if (v & ~mask)
                    bits -= takebits;
                else
                    break;
            }
        }
    }
}
/* AES-CBC with PKCS#7.  Encrypt: out len = len+pad,
   returns out length.  Decrypt: in len must be a
   multiple of 16; returns plaintext length or -1 on
   bad padding. */
static int wc_aes_cbc(int enc, const wc_u8 *key, int klen,
                      const wc_u8 iv[16], const wc_u8 *in,
                      int len, wc_u8 *out)
{
    wc_aes_ctx c;
    wc_u8 prev[16];
    int off = 0, i;
    wc_aes_expand(&c, key, klen);
    memcpy(prev, iv, 16);
    if (enc) {
        int pad = 16 - (len % 16);
        while (off < len) {
            wc_u8 blk[16];
            int take = len - off < 16 ? len - off : 16;
            for (i = 0; i < 16; i++)
                blk[i] = (wc_u8)(prev[i] ^
                                 (i < take ? in[off + i] : pad));
            wc_aes_encrypt(&c, blk, out + off);
            memcpy(prev, out + off, 16);
            off += 16;
            if (take < 16)
                break;
        }
        if (len % 16 == 0) {
            wc_u8 blk[16];
            for (i = 0; i < 16; i++)
                blk[i] = (wc_u8)(prev[i] ^ 16);
            wc_aes_encrypt(&c, blk, out + off);
            off += 16;
        }
        return off;
    }
    if (len == 0 || len % 16 != 0)
        return -1;
    while (off < len) {
        wc_u8 blk[16], saved[16];
        memcpy(saved, in + off, 16);
        wc_aes_decrypt(&c, in + off, blk);
        for (i = 0; i < 16; i++)
            out[off + i] = (wc_u8)(blk[i] ^ prev[i]);
        memcpy(prev, saved, 16);
        off += 16;
    }
    {
        int pad = out[len - 1], bad = 0;
        if (pad < 1 || pad > 16)
            return -1;
        for (i = 0; i < pad; i++)
            if (out[len - 1 - i] != pad)
                bad = 1;
        if (bad)
            return -1;
        return len - pad;
    }
}
/* AES-GCM (SP 800-38D), arbitrary IV length (GHASH
   derived J0 for non-96-bit), tag 32..128 bits.
   Encrypt writes ct||tag, returns len+taglen.
   Decrypt takes ct||tag, returns plaintext len or -1. */
static void wc_gf128_mul(wc_u8 x[16], const wc_u8 y[16])
{
    wc_u8 z[16], v[16];
    int i, j;
    memset(z, 0, 16);
    memcpy(v, y, 16);
    for (i = 0; i < 128; i++) {
        if ((x[i / 8] >> (7 - i % 8)) & 1)
            for (j = 0; j < 16; j++)
                z[j] ^= v[j];
        {
            int lsb = v[15] & 1;
            for (j = 15; j > 0; j--)
                v[j] = (wc_u8)((v[j] >> 1) | (v[j - 1] << 7));
            v[0] >>= 1;
            if (lsb)
                v[0] ^= 0xe1;
        }
    }
    memcpy(x, z, 16);
}
static void wc_ghash(const wc_u8 h[16], const wc_u8 *aad,
                     int alen, const wc_u8 *ct, int clen,
                     wc_u8 out[16])
{
    wc_u8 y[16], blk[16];
    int off, i;
    memset(y, 0, 16);
    for (off = 0; off < alen; off += 16) {
        int take = alen - off < 16 ? alen - off : 16;
        memset(blk, 0, 16);
        memcpy(blk, aad + off, take);
        for (i = 0; i < 16; i++)
            y[i] ^= blk[i];
        wc_gf128_mul(y, h);
    }
    for (off = 0; off < clen; off += 16) {
        int take = clen - off < 16 ? clen - off : 16;
        memset(blk, 0, 16);
        memcpy(blk, ct + off, take);
        for (i = 0; i < 16; i++)
            y[i] ^= blk[i];
        wc_gf128_mul(y, h);
    }
    memset(blk, 0, 16);
    {
        wc_u64 ab = (wc_u64)(unsigned)alen * 8;
        wc_u64 cb = (wc_u64)(unsigned)clen * 8;
        for (i = 0; i < 8; i++) {
            blk[7 - i] = (wc_u8)(ab >> (8 * i));
            blk[15 - i] = (wc_u8)(cb >> (8 * i));
        }
    }
    for (i = 0; i < 16; i++)
        y[i] ^= blk[i];
    wc_gf128_mul(y, h);
    memcpy(out, y, 16);
}
static int wc_aes_gcm(int enc, const wc_u8 *key, int klen,
                      const wc_u8 *iv, int ivlen,
                      const wc_u8 *aad, int alen,
                      const wc_u8 *in, int len, wc_u8 *out,
                      int tag_bits)
{
    wc_aes_ctx c;
    wc_u8 h[16], j0[16], s[16], ej0[16], tag[16];
    int taglen = tag_bits / 8, clen, i;
    wc_aes_expand(&c, key, klen);
    memset(h, 0, 16);
    wc_aes_encrypt(&c, h, h);
    if (ivlen == 12) {
        memcpy(j0, iv, 12);
        j0[12] = j0[13] = j0[14] = 0;
        j0[15] = 1;
    } else {
        /* J0 = GHASH_H(IV || pad || [len(IV)]64) */
        wc_u8 y[16], blk[16];
        int off;
        memset(y, 0, 16);
        for (off = 0; off < ivlen; off += 16) {
            int take = ivlen - off < 16 ? ivlen - off : 16;
            memset(blk, 0, 16);
            memcpy(blk, iv + off, take);
            for (i = 0; i < 16; i++)
                y[i] ^= blk[i];
            wc_gf128_mul(y, h);
        }
        memset(blk, 0, 16);
        {
            wc_u64 ib = (wc_u64)(unsigned)ivlen * 8;
            for (i = 0; i < 8; i++)
                blk[15 - i] = (wc_u8)(ib >> (8 * i));
        }
        for (i = 0; i < 16; i++)
            y[i] ^= blk[i];
        wc_gf128_mul(y, h);
        memcpy(j0, y, 16);
    }
    clen = enc ? len : len - taglen;
    if (clen < 0)
        return -1;
    if (!enc) {
        wc_ghash(h, aad, alen, in, clen, s);
        wc_aes_encrypt(&c, j0, ej0);
        for (i = 0; i < 16; i++)
            tag[i] = (wc_u8)(s[i] ^ ej0[i]);
        {
            int diff = 0;
            for (i = 0; i < taglen; i++)
                diff |= tag[i] ^ in[clen + i];
            if (diff)
                return -1;
        }
    }
    /* CTR starting at inc32(J0) */
    {
        wc_u8 ctr[16];
        memcpy(ctr, j0, 16);
        /* inc32 then stream */
        {
            wc_u32 v = ((wc_u32)ctr[12] << 24) |
                       ((wc_u32)ctr[13] << 16) |
                       ((wc_u32)ctr[14] << 8) | ctr[15];
            v += 1;
            ctr[12] = (wc_u8)(v >> 24);
            ctr[13] = (wc_u8)(v >> 16);
            ctr[14] = (wc_u8)(v >> 8);
            ctr[15] = (wc_u8)v;
        }
        wc_aes_ctr(key, klen, ctr, 32, in, clen, out);
    }
    if (enc) {
        wc_ghash(h, aad, alen, out, clen, s);
        wc_aes_encrypt(&c, j0, ej0);
        for (i = 0; i < taglen; i++)
            out[clen + i] = (wc_u8)(s[i] ^ ej0[i]);
        return clen + taglen;
    }
    return clen;
}
/* RFC 3394 AES key wrap.  Wrap: in len multiple of 8,
   >= 16; out len+8.  Unwrap returns len-8 or -1. */
static int wc_aes_kw(int wrap, const wc_u8 *kek, int klen,
                     const wc_u8 *in, int len, wc_u8 *out)
{
    wc_aes_ctx c;
    static wc_u8 r[WC_DATA_CAP + 8];
    int n, i, j;
    wc_aes_expand(&c, kek, klen);
    if (wrap) {
        if (len < 16 || len % 8 != 0)
            return -1;
        n = len / 8;
        memset(r, 0xa6, 8);
        memcpy(r + 8, in, len);
        for (j = 0; j < 6; j++)
            for (i = 1; i <= n; i++) {
                wc_u8 blk[16];
                wc_u64 t = (wc_u64)n * j + i;
                int k;
                memcpy(blk, r, 8);
                memcpy(blk + 8, r + 8 * i, 8);
                wc_aes_encrypt(&c, blk, blk);
                memcpy(r, blk, 8);
                for (k = 0; k < 8; k++)
                    r[7 - k] ^= (wc_u8)(t >> (8 * k));
                memcpy(r + 8 * i, blk + 8, 8);
            }
        memcpy(out, r, len + 8);
        return len + 8;
    }
    if (len < 24 || len % 8 != 0)
        return -1;
    n = len / 8 - 1;
    memcpy(r, in, len);
    for (j = 5; j >= 0; j--)
        for (i = n; i >= 1; i--) {
            wc_u8 blk[16];
            wc_u64 t = (wc_u64)n * j + i;
            int k;
            memcpy(blk, r, 8);
            for (k = 0; k < 8; k++)
                blk[7 - k] ^= (wc_u8)(t >> (8 * k));
            memcpy(blk + 8, r + 8 * i, 8);
            wc_aes_decrypt(&c, blk, blk);
            memcpy(r, blk, 8);
            memcpy(r + 8 * i, blk + 8, 8);
        }
    for (i = 0; i < 8; i++)
        if (r[i] != 0xa6)
            return -1;
    memcpy(out, r + 8, len - 8);
    return len - 8;
}

/* ---------------- bignum (<= 4096 bit) ----------------
   Little-endian u32 limbs.  Modulus-sized operations
   take an explicit limb count n (<= 64 for RSA-2048,
   8 for P-256).  Scratch is static: single-threaded
   guest, stated. */
#define WC_BN_MAX 128
typedef wc_u32 wc_bn[WC_BN_MAX];

static void wc_bn_zero(wc_bn a, int n)
{
    int i;
    for (i = 0; i < n; i++)
        a[i] = 0;
}
static void wc_bn_copy(wc_bn d, const wc_bn s, int n)
{
    int i;
    for (i = 0; i < n; i++)
        d[i] = s[i];
}
static int wc_bn_is_zero(const wc_u32 *a, int n)
{
    int i, z = 0;
    for (i = 0; i < n; i++)
        z |= (int)a[i];
    return z == 0;
}
static int wc_bn_cmp(const wc_bn a, const wc_bn b, int n)
{
    int i;
    for (i = n - 1; i >= 0; i--) {
        if (a[i] != b[i])
            return a[i] > b[i] ? 1 : -1;
    }
    return 0;
}
static int wc_bn_bitlen(const wc_bn a, int n)
{
    int i, b;
    for (i = n - 1; i >= 0; i--)
        if (a[i]) {
            for (b = 31; b >= 0; b--)
                if (a[i] & (1u << b))
                    return i * 32 + b + 1;
        }
    return 0;
}
static int wc_bn_bit(const wc_bn a, int bit)
{
    return (a[bit / 32] >> (bit % 32)) & 1;
}
/* r = a + b (n limbs), returns carry */
static wc_u32 wc_bn_add(wc_bn r, const wc_bn a, const wc_bn b,
                        int n)
{
    wc_u64 carry = 0;
    int i;
    for (i = 0; i < n; i++) {
        wc_u64 s = (wc_u64)a[i] + b[i] + carry;
        r[i] = (wc_u32)s;
        carry = s >> 32;
    }
    return (wc_u32)carry;
}
/* r = a - b (n limbs), assumes a >= b */
static void wc_bn_sub(wc_bn r, const wc_bn a, const wc_bn b,
                      int n)
{
    wc_u64 borrow = 0;
    int i;
    for (i = 0; i < n; i++) {
        wc_u64 s = (wc_u64)a[i] - b[i] - borrow;
        r[i] = (wc_u32)s;
        borrow = (s >> 63) & 1;
    }
}
static void wc_bn_from_bytes(wc_bn a, const wc_u8 *p, int len)
{
    int i;
    wc_bn_zero(a, WC_BN_MAX);
    for (i = 0; i < len; i++) {
        int bit = (len - 1 - i) * 8;
        a[bit / 32] |= (wc_u32)p[i] << (bit % 32);
    }
}
static void wc_bn_to_bytes(const wc_bn a, wc_u8 *p, int len)
{
    int i;
    for (i = 0; i < len; i++) {
        int bit = (len - 1 - i) * 8;
        p[i] = (wc_u8)(a[bit / 32] >> (bit % 32));
    }
}
/* r = a mod m, a has na limbs, m n limbs (bit long
   division; setup paths only, not per-multiply) */
static void wc_bn_mod(wc_bn r, const wc_bn a, int na,
                      const wc_bn m, int n)
{
    wc_bn rem;
    int i, top;
    wc_bn_zero(rem, WC_BN_MAX);
    top = wc_bn_bitlen(a, na);
    for (i = top - 1; i >= 0; i--) {
        int j;
        wc_u32 carry = (wc_u32)wc_bn_bit(a, i);
        for (j = 0; j < n; j++) {
            wc_u32 nc = rem[j] >> 31;
            rem[j] = (rem[j] << 1) | carry;
            carry = nc;
        }
        /* rem may have grown to n+1 limbs conceptually;
           carry out means rem >= 2^n > m, subtract */
        if (carry || wc_bn_cmp(rem, m, n) >= 0) {
            wc_bn t;
            wc_bn_sub(t, rem, m, n);
            wc_bn_copy(rem, t, n);
        }
    }
    wc_bn_copy(r, rem, n);
}
/* full multiply r(na+nb) = a * b */
static void wc_bn_mul(wc_bn r, const wc_bn a, int na,
                      const wc_bn b, int nb)
{
    int i, j;
    wc_bn_zero(r, na + nb);
    for (i = 0; i < na; i++) {
        wc_u64 carry = 0;
        for (j = 0; j < nb; j++) {
            wc_u64 s = (wc_u64)a[i] * b[j] + r[i + j] + carry;
            r[i + j] = (wc_u32)s;
            carry = s >> 32;
        }
        r[i + nb] = (wc_u32)carry;
    }
}
/* Montgomery context for odd modulus m (n limbs) */
typedef struct {
    wc_bn m;
    int n;
    wc_u32 n0inv; /* -m^-1 mod 2^32 */
    wc_bn r2;     /* R^2 mod m, R = 2^(32n) */
} wc_mont;
static void wc_mont_init(wc_mont *c, const wc_bn m, int n)
{
    wc_u32 inv = 1;
    int i;
    wc_bn_copy(c->m, m, n);
    c->n = n;
    for (i = 0; i < 5; i++)
        inv = inv * (2 - m[0] * inv);
    c->n0inv = 0 - inv;
    /* r2 = 2^(64n) mod m via repeated doubling */
    wc_bn_zero(c->r2, WC_BN_MAX);
    c->r2[0] = 1;
    for (i = 0; i < 64 * n; i++) {
        wc_u32 carry = 0;
        int j;
        for (j = 0; j < n; j++) {
            wc_u32 nc = c->r2[j] >> 31;
            c->r2[j] = (c->r2[j] << 1) | carry;
            carry = nc;
        }
        if (carry || wc_bn_cmp(c->r2, m, n) >= 0) {
            wc_bn t;
            wc_bn_sub(t, c->r2, m, n);
            wc_bn_copy(c->r2, t, n);
        }
    }
}
/* r = a*b*R^-1 mod m (CIOS), a,b < m */
static void wc_mont_mul(const wc_mont *c, wc_bn r,
                        const wc_bn a, const wc_bn b)
{
    static wc_bn t;
    int n = c->n, i, j;
    wc_bn_zero(t, n + 2);
    for (i = 0; i < n; i++) {
        wc_u64 carry = 0;
        wc_u32 mm;
        for (j = 0; j < n; j++) {
            wc_u64 s = (wc_u64)a[j] * b[i] + t[j] + carry;
            t[j] = (wc_u32)s;
            carry = s >> 32;
        }
        {
            wc_u64 s = (wc_u64)t[n] + carry;
            t[n] = (wc_u32)s;
            t[n + 1] = (wc_u32)(s >> 32);
        }
        mm = t[0] * c->n0inv;
        carry = 0;
        for (j = 0; j < n; j++) {
            wc_u64 s = (wc_u64)mm * c->m[j] + t[j] + carry;
            if (j > 0)
                t[j - 1] = (wc_u32)s;
            carry = s >> 32;
        }
        {
            wc_u64 s = (wc_u64)t[n] + carry;
            t[n - 1] = (wc_u32)s;
            t[n] = t[n + 1] + (wc_u32)(s >> 32);
        }
    }
    if (t[n] || wc_bn_cmp(t, c->m, n) >= 0) {
        wc_bn u;
        wc_bn_sub(u, t, c->m, n);
        wc_bn_copy(r, u, n);
    } else {
        wc_bn_copy(r, t, n);
    }
}
static void wc_mont_to(const wc_mont *c, wc_bn r, const wc_bn a)
{
    wc_mont_mul(c, r, a, c->r2);
}
static void wc_mont_from(const wc_mont *c, wc_bn r,
                         const wc_bn a)
{
    static wc_bn one;
    wc_bn_zero(one, c->n);
    one[0] = 1;
    wc_mont_mul(c, r, a, one);
}
/* r = base^exp mod m; exp as big-endian bytes */
static void wc_mont_modpow(const wc_mont *c, wc_bn r,
                           const wc_bn base,
                           const wc_u8 *exp, int elen)
{
    static wc_bn acc, b, tmp;
    int i, started = 0;
    wc_bn_zero(acc, c->n);
    acc[0] = 1;
    wc_mont_to(c, acc, acc);
    wc_mont_to(c, b, base);
    for (i = 0; i < elen * 8; i++) {
        int bit = (exp[i / 8] >> (7 - i % 8)) & 1;
        if (!started && !bit)
            continue;
        if (started) {
            wc_mont_mul(c, tmp, acc, acc);
            wc_bn_copy(acc, tmp, c->n);
        }
        started = 1;
        if (bit) {
            wc_mont_mul(c, tmp, acc, b);
            wc_bn_copy(acc, tmp, c->n);
        }
    }
    if (!started) { /* exp == 0 */
        wc_bn_zero(r, c->n);
        r[0] = 1;
        return;
    }
    wc_mont_from(c, r, acc);
}
/* signed bignum for inverse: sign + magnitude */
typedef struct {
    int neg;
    wc_bn v;
} wc_sbn;
static void wc_sbn_add(wc_sbn *r, const wc_sbn *a,
                       const wc_sbn *b, int n)
{
    if (a->neg == b->neg) {
        wc_bn_add(r->v, a->v, b->v, n);
        r->neg = a->neg;
    } else if (wc_bn_cmp(a->v, b->v, n) >= 0) {
        wc_bn_sub(r->v, a->v, b->v, n);
        r->neg = a->neg;
    } else {
        wc_bn_sub(r->v, b->v, a->v, n);
        r->neg = b->neg;
    }
    if (wc_bn_is_zero(r->v, n))
        r->neg = 0;
}
static void wc_sbn_sub(wc_sbn *r, const wc_sbn *a,
                       const wc_sbn *b, int n)
{
    wc_sbn nb = *b;
    nb.neg = !nb.neg && !wc_bn_is_zero(nb.v, n);
    wc_sbn_add(r, a, &nb, n);
}
/* r = a^-1 mod m (m odd), returns 0 ok, -1 if none.
   Binary extended GCD (HAC 14.61). */
/* q = a / b, r = a % b; a na limbs, b n limbs
   (bit long division; setup paths only) */
static void wc_bn_divmod(wc_bn q, wc_bn r, const wc_bn a,
                         int na, const wc_bn b, int n)
{
    wc_bn rem;
    int i, top;
    wc_bn_zero(q, na);
    wc_bn_zero(rem, WC_BN_MAX);
    top = wc_bn_bitlen(a, na);
    for (i = top - 1; i >= 0; i--) {
        int j;
        wc_u32 carry = (wc_u32)wc_bn_bit(a, i);
        for (j = 0; j < n; j++) {
            wc_u32 nc = rem[j] >> 31;
            rem[j] = (rem[j] << 1) | carry;
            carry = nc;
        }
        if (carry || wc_bn_cmp(rem, b, n) >= 0) {
            wc_bn t;
            wc_bn_sub(t, rem, b, n);
            wc_bn_copy(rem, t, n);
            q[i / 32] |= 1u << (i % 32);
        }
    }
    wc_bn_copy(r, rem, n);
}
/* r = a^-1 mod m (any m, gcd(a,m) must be 1),
   returns 0 ok, -1 if none.  Extended Euclid;
   coefficients tracked signed at n+2 limbs (their
   magnitudes stay <= m, q*s <= ~2m). */
static int wc_bn_modinv(wc_bn r, const wc_bn a, const wc_bn m,
                        int n)
{
    static wc_bn old_r, rr, q, t;
    static wc_sbn old_s, s, qs, tmp;
    int xn = n + 2, guard = 0;
    wc_bn_mod(old_r, a, n, m, n);
    wc_bn_copy(rr, m, n);
    memset(&old_s, 0, sizeof old_s);
    memset(&s, 0, sizeof s);
    old_s.v[0] = 1;
    if (wc_bn_is_zero(old_r, n))
        return -1;
    while (!wc_bn_is_zero(rr, n)) {
        if (++guard > 10000)
            return -1;
        wc_bn_divmod(q, t, old_r, n, rr, n);
        wc_bn_copy(old_r, rr, n);
        wc_bn_copy(rr, t, n);
        /* tmp = old_s - q*s */
        memset(&qs, 0, sizeof qs);
        {
            /* multiply only significant limbs: the
               product is <= ~2m so na+nb <= n+2 */
            int na = n, nb = xn;
            while (na > 1 && q[na - 1] == 0)
                na--;
            while (nb > 1 && s.v[nb - 1] == 0)
                nb--;
            wc_bn_mul(qs.v, q, na, s.v, nb);
        }
        qs.neg = s.neg;
        wc_sbn_sub(&tmp, &old_s, &qs, xn);
        old_s = s;
        s = tmp;
    }
    if (!(old_r[0] == 1 && wc_bn_is_zero(old_r + 1, n - 1)))
        return -1;
    wc_bn_mod(t, old_s.v, xn, m, n);
    if (old_s.neg && !wc_bn_is_zero(t, n))
        wc_bn_sub(r, m, t, n);
    else
        wc_bn_copy(r, t, n);
    return 0;
}
/* small-prime trial division + Miller-Rabin */
static const wc_u16 wc_small_primes[] = {
    3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37, 41, 43, 47,
    53, 59, 61, 67, 71, 73, 79, 83, 89, 97, 101, 103, 107,
    109, 113, 127, 131, 137, 139, 149, 151, 157, 163, 167,
    173, 179, 181, 191, 193, 197, 199, 211, 223, 227, 229,
    233, 239, 241, 251, 257, 263, 269, 271, 277, 281, 283,
    293, 307, 311, 313, 317, 331, 337, 347, 349, 353, 359,
    367, 373, 379, 383, 389, 397, 401, 409, 419, 421, 431,
    433, 439, 443, 449, 457, 461, 463, 467, 479, 487, 491,
    499, 503, 509, 521, 523, 541, 547, 557, 563, 569, 571,
    577, 587, 593, 599, 601, 607, 613, 617, 619, 631, 641,
    643, 647, 653, 659, 661, 673, 677, 683, 691, 701, 709,
    719, 727, 733, 739, 743, 751, 757, 761, 769, 773, 787,
    797, 809, 811, 821, 823, 827, 829, 839, 853, 857, 859,
    863, 877, 881, 883, 887, 907, 911, 919, 929, 937, 941,
    947, 953, 967, 971, 977, 983, 991, 997
};
static wc_u32 wc_bn_mod_small(const wc_bn a, int n, wc_u32 p)
{
    wc_u64 rem = 0;
    int i;
    for (i = n - 1; i >= 0; i--)
        rem = ((rem << 32) | a[i]) % p;
    return (wc_u32)rem;
}
static int wc_is_probable_prime(const wc_bn a, int n)
{
    static wc_bn nm1, d, x, base, tmp;
    wc_mont mont;
    wc_u8 dbytes[256];
    int i, s = 0, nbytes = n * 4;
    if ((a[0] & 1) == 0)
        return 0;
    for (i = 0;
         i < (int)(sizeof wc_small_primes /
                   sizeof wc_small_primes[0]);
         i++) {
        wc_u32 p = wc_small_primes[i];
        if (wc_bn_bitlen(a, n) <= 32 && a[0] == p)
            return 1;
        if (wc_bn_mod_small(a, n, p) == 0)
            return 0;
    }
    /* n-1 = 2^s * d */
    wc_bn_copy(nm1, a, n);
    {
        wc_bn one;
        wc_bn_zero(one, n);
        one[0] = 1;
        wc_bn_sub(d, nm1, one, n);
        wc_bn_copy(nm1, d, n);
    }
    while ((d[0] & 1) == 0) {
        int j;
        wc_u32 carry = 0;
        for (j = n - 1; j >= 0; j--) {
            wc_u32 nc = d[j] & 1;
            d[j] = (d[j] >> 1) | (carry << 31);
            carry = nc;
        }
        s++;
    }
    wc_mont_init(&mont, a, n);
    wc_bn_to_bytes(d, dbytes, nbytes);
    /* first 12 prime bases: error < 4^-12 for random
       odd candidates surviving trial division, stated */
    for (i = 0; i < 12; i++) {
        int j, ok = 0;
        wc_bn_zero(base, n);
        base[0] = wc_small_primes[i];
        wc_mont_modpow(&mont, x, base, dbytes, nbytes);
        if ((x[0] == 1 && wc_bn_is_zero(x + 1, n - 1)) ||
            wc_bn_cmp(x, nm1, n) == 0)
            continue;
        for (j = 1; j < s; j++) {
            wc_bn xm;
            wc_mont_to(&mont, xm, x);
            wc_mont_mul(&mont, tmp, xm, xm);
            wc_mont_from(&mont, x, tmp);
            if (wc_bn_cmp(x, nm1, n) == 0) {
                ok = 1;
                break;
            }
        }
        if (!ok)
            return 0;
    }
    return 1;
}
/* generate a prime of exactly bits bits (top two bits
   set so an RSA modulus of two such primes has full
   bit length) */
static void wc_gen_prime(wc_bn r, int bits)
{
    int n = bits / 32, nbytes = bits / 8;
    wc_u8 buf[128];
    for (;;) {
        wc_rng(buf, nbytes);
        buf[0] |= 0xc0;
        buf[nbytes - 1] |= 1;
        wc_bn_from_bytes(r, buf, nbytes);
        if (wc_is_probable_prime(r, n))
            return;
    }
}
/* ---------------- RSA raw ops ----------------
   Component buffers are big-endian, sized by the
   modulus byte length (halved for CRT parts). */
static int wc_rsa_keygen(int bits, const wc_u8 *e, int elen,
                         wc_u8 *n_out, wc_u8 *d_out,
                         wc_u8 *p_out, wc_u8 *q_out,
                         wc_u8 *dp_out, wc_u8 *dq_out,
                         wc_u8 *qi_out)
{
    static wc_bn p, q, n, phi, pm1, qm1, d, dp, dq, qi, eb, t;
    int hn = bits / 64, nlimbs = bits / 32;
    int tries;
    wc_bn_from_bytes(eb, e, elen);
    for (tries = 0; tries < 64; tries++) {
        wc_gen_prime(p, bits / 2);
        wc_gen_prime(q, bits / 2);
        if (wc_bn_cmp(p, q, hn) == 0)
            continue;
        if (wc_bn_cmp(p, q, hn) < 0) {
            wc_bn_copy(t, p, hn);
            wc_bn_copy(p, q, hn);
            wc_bn_copy(q, t, hn);
        }
        wc_bn_mul(n, p, hn, q, hn);
        if (wc_bn_bitlen(n, nlimbs) != bits)
            continue;
        /* phi = (p-1)(q-1) */
        wc_bn_copy(pm1, p, hn);
        pm1[0] -= 1;
        wc_bn_copy(qm1, q, hn);
        qm1[0] -= 1;
        wc_bn_mul(phi, pm1, hn, qm1, hn);
        if (wc_bn_modinv(d, eb, phi, nlimbs) != 0)
            continue;
        if (wc_bn_modinv(qi, q, p, hn) != 0)
            continue;
        wc_bn_mod(dp, d, nlimbs, pm1, hn);
        wc_bn_mod(dq, d, nlimbs, qm1, hn);
        wc_bn_to_bytes(n, n_out, bits / 8);
        wc_bn_to_bytes(d, d_out, bits / 8);
        wc_bn_to_bytes(p, p_out, bits / 16);
        wc_bn_to_bytes(q, q_out, bits / 16);
        wc_bn_to_bytes(dp, dp_out, bits / 16);
        wc_bn_to_bytes(dq, dq_out, bits / 16);
        wc_bn_to_bytes(qi, qi_out, bits / 16);
        return 0;
    }
    return -1;
}
static int wc_rsa_public(const wc_u8 *n_b, int nlen,
                         const wc_u8 *e, int elen,
                         const wc_u8 *in, wc_u8 *out)
{
    static wc_bn n, base, r;
    wc_mont mont;
    int nlimbs = nlen / 4;
    if (nlen % 4 || nlimbs > 64)
        return -1;
    wc_bn_from_bytes(n, n_b, nlen);
    wc_bn_from_bytes(base, in, nlen);
    if (wc_bn_cmp(base, n, nlimbs) >= 0)
        return -1;
    wc_mont_init(&mont, n, nlimbs);
    wc_mont_modpow(&mont, r, base, e, elen);
    wc_bn_to_bytes(r, out, nlen);
    return 0;
}
/* private op: CRT when p/q/dp/dq/qi given (each
   nlen/2 bytes), else plain d. */
static int wc_rsa_private(const wc_u8 *n_b, int nlen,
                          const wc_u8 *d_b,
                          const wc_u8 *p_b, const wc_u8 *q_b,
                          const wc_u8 *dp_b,
                          const wc_u8 *dq_b,
                          const wc_u8 *qi_b,
                          const wc_u8 *in, wc_u8 *out)
{
    static wc_bn n, base, r;
    int nlimbs = nlen / 4;
    if (nlen % 4 || nlimbs > 64)
        return -1;
    wc_bn_from_bytes(n, n_b, nlen);
    wc_bn_from_bytes(base, in, nlen);
    if (wc_bn_cmp(base, n, nlimbs) >= 0)
        return -1;
    if (p_b && q_b && dp_b && dq_b && qi_b) {
        static wc_bn p, q, c, m1, m2, h, t1, t2;
        wc_mont mont;
        int hn = nlimbs / 2, hlen = nlen / 2;
        wc_bn_from_bytes(p, p_b, hlen);
        wc_bn_from_bytes(q, q_b, hlen);
        wc_bn_mod(c, base, nlimbs, p, hn);
        wc_mont_init(&mont, p, hn);
        wc_mont_modpow(&mont, m1, c, dp_b, hlen);
        wc_bn_mod(c, base, nlimbs, q, hn);
        wc_mont_init(&mont, q, hn);
        wc_mont_modpow(&mont, m2, c, dq_b, hlen);
        /* h = qi * (m1 - m2) mod p */
        if (wc_bn_cmp(m1, m2, hn) >= 0) {
            wc_bn_sub(t1, m1, m2, hn);
        } else {
            wc_bn_sub(t1, m2, m1, hn);
            wc_bn_sub(t1, p, t1, hn);
        }
        wc_bn_from_bytes(t2, qi_b, hlen);
        wc_mont_init(&mont, p, hn);
        wc_mont_to(&mont, h, t1);
        wc_mont_to(&mont, t1, t2);
        wc_mont_mul(&mont, t2, h, t1);
        wc_mont_from(&mont, h, t2);
        /* r = m2 + h*q */
        wc_bn_mul(t1, h, hn, q, hn);
        wc_bn_zero(t2, WC_BN_MAX);
        wc_bn_copy(t2, m2, hn);
        wc_bn_add(r, t1, t2, nlimbs);
    } else if (d_b) {
        wc_mont mont;
        wc_mont_init(&mont, n, nlimbs);
        wc_mont_modpow(&mont, r, base, d_b, nlen);
    } else {
        return -1;
    }
    wc_bn_to_bytes(r, out, nlen);
    return 0;
}

/* ---------------- NIST P-256 ----------------
   Field arithmetic over the generic bignum with a
   Montgomery context for p; scalar arithmetic mod n
   likewise.  Jacobian coordinates, one inversion at
   the end. */
static const wc_u8 wc_p256_p[32] = {
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x01,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff
};
static const wc_u8 wc_p256_n[32] = {
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xbc, 0xe6, 0xfa, 0xad, 0xa7, 0x17, 0x9e, 0x84,
    0xf3, 0xb9, 0xca, 0xc2, 0xfc, 0x63, 0x25, 0x51
};
static const wc_u8 wc_p256_b[32] = {
    0x5a, 0xc6, 0x35, 0xd8, 0xaa, 0x3a, 0x93, 0xe7,
    0xb3, 0xeb, 0xbd, 0x55, 0x76, 0x98, 0x86, 0xbc,
    0x65, 0x1d, 0x06, 0xb0, 0xcc, 0x53, 0xb0, 0xf6,
    0x3b, 0xce, 0x3c, 0x3e, 0x27, 0xd2, 0x60, 0x4b
};
static const wc_u8 wc_p256_gx[32] = {
    0x6b, 0x17, 0xd1, 0xf2, 0xe1, 0x2c, 0x42, 0x47,
    0xf8, 0xbc, 0xe6, 0xe5, 0x63, 0xa4, 0x40, 0xf2,
    0x77, 0x03, 0x7d, 0x81, 0x2d, 0xeb, 0x33, 0xa0,
    0xf4, 0xa1, 0x39, 0x45, 0xd8, 0x98, 0xc2, 0x96
};
static const wc_u8 wc_p256_gy[32] = {
    0x4f, 0xe3, 0x42, 0xe2, 0xfe, 0x1a, 0x7f, 0x9b,
    0x8e, 0xe7, 0xeb, 0x4a, 0x7c, 0x0f, 0x9e, 0x16,
    0x2b, 0xce, 0x33, 0x57, 0x6b, 0x31, 0x5e, 0xce,
    0xcb, 0xb6, 0x40, 0x68, 0x37, 0xbf, 0x51, 0xf5
};
typedef struct {
    wc_bn x, y, z; /* Jacobian; z==0 = infinity.
                      Values in Montgomery form. */
} wc_ec_point;
static wc_mont wc_p256_mont_p, wc_p256_mont_n;
static int wc_p256_ready;
static wc_bn wc_p256_pb, wc_p256_nb;
static void wc_p256_init(void)
{
    if (wc_p256_ready)
        return;
    wc_bn_from_bytes(wc_p256_pb, wc_p256_p, 32);
    wc_bn_from_bytes(wc_p256_nb, wc_p256_n, 32);
    wc_mont_init(&wc_p256_mont_p, wc_p256_pb, 8);
    wc_mont_init(&wc_p256_mont_n, wc_p256_nb, 8);
    wc_p256_ready = 1;
}
/* field ops, Montgomery form, mod p */
static void wc_fp_add(wc_bn r, const wc_bn a, const wc_bn b)
{
    wc_u32 carry = wc_bn_add(r, a, b, 8);
    if (carry || wc_bn_cmp(r, wc_p256_pb, 8) >= 0) {
        wc_bn t;
        wc_bn_sub(t, r, wc_p256_pb, 8);
        wc_bn_copy(r, t, 8);
    }
}
static void wc_fp_sub(wc_bn r, const wc_bn a, const wc_bn b)
{
    if (wc_bn_cmp(a, b, 8) >= 0) {
        wc_bn_sub(r, a, b, 8);
    } else {
        wc_bn t;
        wc_bn_sub(t, b, a, 8);
        wc_bn_sub(r, wc_p256_pb, t, 8);
    }
}
static void wc_fp_mul(wc_bn r, const wc_bn a, const wc_bn b)
{
    wc_mont_mul(&wc_p256_mont_p, r, a, b);
}
static void wc_fp_sqr(wc_bn r, const wc_bn a)
{
    wc_mont_mul(&wc_p256_mont_p, r, a, a);
}
static void wc_fp_from_bytes(wc_bn r, const wc_u8 *p)
{
    wc_bn t;
    wc_bn_from_bytes(t, p, 32);
    wc_mont_to(&wc_p256_mont_p, r, t);
}
static void wc_fp_to_bytes(const wc_bn a, wc_u8 *p)
{
    wc_bn t;
    wc_mont_from(&wc_p256_mont_p, t, a);
    wc_bn_to_bytes(t, p, 32);
}
static int wc_fp_is_zero(const wc_bn a)
{
    return wc_bn_is_zero(a, 8);
}
static void wc_ec_double(wc_ec_point *r, const wc_ec_point *a)
{
    /* a = -3 curve: alpha = 3(X-Z^2)(X+Z^2) */
    static wc_bn s, m, t1, t2, x3, y3, z3;
    if (wc_fp_is_zero(a->z) || wc_fp_is_zero(a->y)) {
        wc_bn_zero(r->x, 8);
        wc_bn_zero(r->y, 8);
        wc_bn_zero(r->z, 8);
        return;
    }
    wc_fp_sqr(t1, a->z);          /* Z^2 */
    wc_fp_sub(t2, a->x, t1);      /* X-Z^2 */
    wc_fp_add(t1, a->x, t1);      /* X+Z^2 */
    wc_fp_mul(m, t2, t1);
    wc_fp_add(t1, m, m);
    wc_fp_add(m, t1, m);          /* M = 3(...) */
    wc_fp_sqr(t1, a->y);          /* Y^2 */
    wc_fp_mul(s, a->x, t1);
    wc_fp_add(s, s, s);
    wc_fp_add(s, s, s);           /* S = 4XY^2 */
    wc_fp_sqr(x3, m);
    wc_fp_sub(x3, x3, s);
    wc_fp_sub(x3, x3, s);         /* X3 = M^2 - 2S */
    wc_fp_sub(t2, s, x3);
    wc_fp_mul(y3, m, t2);
    wc_fp_sqr(t1, t1);            /* Y^4 */
    wc_fp_add(t1, t1, t1);
    wc_fp_add(t1, t1, t1);
    wc_fp_add(t1, t1, t1);        /* 8Y^4 */
    wc_fp_sub(y3, y3, t1);
    wc_fp_mul(z3, a->y, a->z);
    wc_fp_add(z3, z3, z3);        /* Z3 = 2YZ */
    wc_bn_copy(r->x, x3, 8);
    wc_bn_copy(r->y, y3, 8);
    wc_bn_copy(r->z, z3, 8);
}
static void wc_ec_add(wc_ec_point *r, const wc_ec_point *a,
                      const wc_ec_point *b)
{
    static wc_bn z1z1, z2z2, u1, u2, s1, s2, h, i_, j, rr, v;
    static wc_bn x3, y3, z3, t;
    if (wc_fp_is_zero(a->z)) {
        *r = *b;
        return;
    }
    if (wc_fp_is_zero(b->z)) {
        *r = *a;
        return;
    }
    wc_fp_sqr(z1z1, a->z);
    wc_fp_sqr(z2z2, b->z);
    wc_fp_mul(u1, a->x, z2z2);
    wc_fp_mul(u2, b->x, z1z1);
    wc_fp_mul(s1, a->y, b->z);
    wc_fp_mul(s1, s1, z2z2);
    wc_fp_mul(s2, b->y, a->z);
    wc_fp_mul(s2, s2, z1z1);
    if (wc_bn_cmp(u1, u2, 8) == 0) {
        if (wc_bn_cmp(s1, s2, 8) != 0) {
            wc_bn_zero(r->x, 8);
            wc_bn_zero(r->y, 8);
            wc_bn_zero(r->z, 8);
            return;
        }
        wc_ec_double(r, a);
        return;
    }
    wc_fp_sub(h, u2, u1);
    wc_fp_add(t, h, h);
    wc_fp_sqr(i_, t);             /* I = (2H)^2 */
    wc_fp_mul(j, h, i_);
    wc_fp_sub(rr, s2, s1);
    wc_fp_add(rr, rr, rr);        /* r = 2(S2-S1) */
    wc_fp_mul(v, u1, i_);
    wc_fp_sqr(x3, rr);
    wc_fp_sub(x3, x3, j);
    wc_fp_sub(x3, x3, v);
    wc_fp_sub(x3, x3, v);         /* X3 = r^2-J-2V */
    wc_fp_sub(t, v, x3);
    wc_fp_mul(y3, rr, t);
    wc_fp_mul(t, s1, j);
    wc_fp_add(t, t, t);
    wc_fp_sub(y3, y3, t);         /* Y3 = r(V-X3)-2S1J */
    wc_fp_add(t, a->z, b->z);
    wc_fp_sqr(z3, t);
    wc_fp_sub(z3, z3, z1z1);
    wc_fp_sub(z3, z3, z2z2);
    wc_fp_mul(z3, z3, h);         /* Z3 = ((Z1+Z2)^2-...)H */
    wc_bn_copy(r->x, x3, 8);
    wc_bn_copy(r->y, y3, 8);
    wc_bn_copy(r->z, z3, 8);
}
/* r = k * P, k big-endian 32 bytes, P affine bytes */
static void wc_ec_mul(wc_ec_point *r, const wc_u8 k[32],
                      const wc_u8 px[32], const wc_u8 py[32])
{
    static wc_ec_point acc, base, tmp;
    int i;
    wc_fp_from_bytes(base.x, px);
    wc_fp_from_bytes(base.y, py);
    wc_bn_zero(base.z, 8);
    wc_mont_to(&wc_p256_mont_p, base.z, base.z);
    /* z = 1 in Montgomery form: */
    {
        wc_bn one;
        wc_bn_zero(one, 8);
        one[0] = 1;
        wc_mont_to(&wc_p256_mont_p, base.z, one);
    }
    wc_bn_zero(acc.x, 8);
    wc_bn_zero(acc.y, 8);
    wc_bn_zero(acc.z, 8);
    for (i = 0; i < 256; i++) {
        int bit = (k[i / 8] >> (7 - i % 8)) & 1;
        wc_ec_double(&tmp, &acc);
        acc = tmp;
        if (bit) {
            wc_ec_add(&tmp, &acc, &base);
            acc = tmp;
        }
    }
    *r = acc;
}
/* affine bytes from Jacobian; -1 if infinity */
static int wc_ec_affine(const wc_ec_point *a, wc_u8 x[32],
                        wc_u8 y[32])
{
    static wc_bn zinv, zinv2, zinv3, ax, ay, zplain;
    if (wc_fp_is_zero(a->z))
        return -1;
    wc_mont_from(&wc_p256_mont_p, zplain, a->z);
    if (wc_bn_modinv(zinv, zplain, wc_p256_pb, 8) != 0)
        return -1;
    wc_mont_to(&wc_p256_mont_p, zinv, zinv);
    wc_fp_sqr(zinv2, zinv);
    wc_fp_mul(zinv3, zinv2, zinv);
    wc_fp_mul(ax, a->x, zinv2);
    wc_fp_mul(ay, a->y, zinv3);
    wc_fp_to_bytes(ax, x);
    wc_fp_to_bytes(ay, y);
    return 0;
}
static int wc_p256_on_curve(const wc_u8 x[32],
                            const wc_u8 y[32])
{
    static wc_bn xb, yb, lhs, rhs, t;
    wc_p256_init();
    wc_bn_from_bytes(xb, x, 32);
    wc_bn_from_bytes(yb, y, 32);
    if (wc_bn_cmp(xb, wc_p256_pb, 8) >= 0 ||
        wc_bn_cmp(yb, wc_p256_pb, 8) >= 0)
        return 0;
    wc_fp_from_bytes(xb, x);
    wc_fp_from_bytes(yb, y);
    wc_fp_sqr(lhs, yb);
    wc_fp_sqr(rhs, xb);
    wc_fp_mul(rhs, rhs, xb);
    /* rhs += a*x, a = p-3 */
    wc_fp_add(t, xb, xb);
    wc_fp_add(t, t, xb);
    wc_fp_sub(rhs, rhs, t);
    wc_fp_from_bytes(t, wc_p256_b);
    wc_fp_add(rhs, rhs, t);
    return wc_bn_cmp(lhs, rhs, 8) == 0;
}
/* private scalar valid: 1 <= d < n */
static int wc_p256_priv_ok(const wc_u8 d[32])
{
    wc_bn db;
    wc_p256_init();
    wc_bn_from_bytes(db, d, 32);
    return !wc_bn_is_zero(db, 8) &&
           wc_bn_cmp(db, wc_p256_nb, 8) < 0;
}
static int wc_p256_pub(const wc_u8 d[32], wc_u8 x[32],
                       wc_u8 y[32])
{
    static wc_ec_point r;
    wc_p256_init();
    if (!wc_p256_priv_ok(d))
        return -1;
    wc_ec_mul(&r, d, wc_p256_gx, wc_p256_gy);
    return wc_ec_affine(&r, x, y);
}
static void wc_p256_keygen(wc_u8 d[32], wc_u8 x[32],
                           wc_u8 y[32])
{
    for (;;) {
        wc_rng(d, 32);
        if (wc_p256_pub(d, x, y) == 0)
            return;
    }
}
static int wc_p256_ecdh(const wc_u8 d[32], const wc_u8 x[32],
                        const wc_u8 y[32], wc_u8 out[32])
{
    static wc_ec_point r;
    wc_u8 ay[32];
    wc_p256_init();
    if (!wc_p256_priv_ok(d) || !wc_p256_on_curve(x, y))
        return -1;
    wc_ec_mul(&r, d, x, y);
    return wc_ec_affine(&r, out, ay);
}
/* scalar ops mod n (plain, via Montgomery ctx n) */
static void wc_sn_mul(wc_bn r, const wc_bn a, const wc_bn b)
{
    static wc_bn am, bm, rm;
    wc_mont_to(&wc_p256_mont_n, am, a);
    wc_mont_to(&wc_p256_mont_n, bm, b);
    wc_mont_mul(&wc_p256_mont_n, rm, am, bm);
    wc_mont_from(&wc_p256_mont_n, r, rm);
}
static void wc_sn_add(wc_bn r, const wc_bn a, const wc_bn b)
{
    wc_u32 carry = wc_bn_add(r, a, b, 8);
    if (carry || wc_bn_cmp(r, wc_p256_nb, 8) >= 0) {
        wc_bn t;
        wc_bn_sub(t, r, wc_p256_nb, 8);
        wc_bn_copy(r, t, 8);
    }
}
/* ECDSA sign, RFC 6979 deterministic k (HMAC with the
   message hash algorithm).  sig = r||s, low-s
   normalized.  Returns 0 ok. */
static int wc_p256_ecdsa_sign(int hashalg, const wc_u8 d[32],
                              const wc_u8 *msg, int mlen,
                              wc_u8 sig[64])
{
    wc_u8 h[64], bx[64], v[64], k_[64], cand[32];
    int hl = wc_hash_len(hashalg), i;
    static wc_bn zb, rb, sb, db, kb, kinv, t1, t2;
    wc_p256_init();
    if (!wc_p256_priv_ok(d))
        return -1;
    wc_digest(hashalg, msg, mlen, h);
    /* z = leftmost 256 bits of hash, mod n */
    {
        wc_u8 zb32[32];
        memset(zb32, 0, 32);
        memcpy(zb32, h, hl < 32 ? hl : 32);
        wc_bn_from_bytes(zb, zb32, 32);
        if (wc_bn_cmp(zb, wc_p256_nb, 8) >= 0) {
            wc_bn t;
            wc_bn_sub(t, zb, wc_p256_nb, 8);
            wc_bn_copy(zb, t, 8);
        }
    }
    /* RFC 6979: bx = d || bits2octets(h) */
    memcpy(bx, d, 32);
    wc_bn_to_bytes(zb, bx + 32, 32);
    memset(v, 0x01, hl);
    memset(k_, 0x00, hl);
    {
        wc_u8 buf[64 + 1 + 64];
        memcpy(buf, v, hl);
        buf[hl] = 0x00;
        memcpy(buf + hl + 1, bx, 64);
        wc_hmac(hashalg, k_, hl, buf, hl + 1 + 64, k_);
        wc_hmac(hashalg, k_, hl, v, hl, v);
        memcpy(buf, v, hl);
        buf[hl] = 0x01;
        memcpy(buf + hl + 1, bx, 64);
        wc_hmac(hashalg, k_, hl, buf, hl + 1 + 64, k_);
        wc_hmac(hashalg, k_, hl, v, hl, v);
    }
    for (;;) {
        /* generate candidate k */
        int off = 0;
        while (off < 32) {
            wc_hmac(hashalg, k_, hl, v, hl, v);
            {
                int take = 32 - off < hl ? 32 - off : hl;
                memcpy(cand + off, v, take);
                off += take;
            }
        }
        wc_bn_from_bytes(kb, cand, 32);
        if (!wc_bn_is_zero(kb, 8) &&
            wc_bn_cmp(kb, wc_p256_nb, 8) < 0) {
            wc_u8 rx[32], ry[32];
            static wc_ec_point rp;
            wc_ec_mul(&rp, cand, wc_p256_gx, wc_p256_gy);
            if (wc_ec_affine(&rp, rx, ry) == 0) {
                wc_bn_from_bytes(rb, rx, 32);
                if (wc_bn_cmp(rb, wc_p256_nb, 8) >= 0) {
                    wc_bn t;
                    wc_bn_sub(t, rb, wc_p256_nb, 8);
                    wc_bn_copy(rb, t, 8);
                }
                if (!wc_bn_is_zero(rb, 8)) {
                    /* s = k^-1 (z + r d) mod n */
                    wc_bn_from_bytes(db, d, 32);
                    wc_sn_mul(t1, rb, db);
                    wc_sn_add(t1, t1, zb);
                    if (wc_bn_modinv(kinv, kb, wc_p256_nb,
                                     8) == 0) {
                        wc_sn_mul(sb, kinv, t1);
                        if (!wc_bn_is_zero(sb, 8)) {
                            /* low-s */
                            wc_bn half;
                            wc_bn_copy(half, wc_p256_nb, 8);
                            {
                                wc_u32 carry = 0;
                                for (i = 7; i >= 0; i--) {
                                    wc_u32 nc = half[i] & 1;
                                    half[i] = (half[i] >> 1) |
                                              (carry << 31);
                                    carry = nc;
                                }
                            }
                            if (wc_bn_cmp(sb, half, 8) > 0) {
                                wc_bn t;
                                wc_bn_sub(t, wc_p256_nb, sb, 8);
                                wc_bn_copy(sb, t, 8);
                            }
                            wc_bn_to_bytes(rb, sig, 32);
                            wc_bn_to_bytes(sb, sig + 32, 32);
                            return 0;
                        }
                    }
                }
            }
        }
        /* retry: K = HMAC(K, V||0x00), V = HMAC(K, V) */
        {
            wc_u8 buf[65];
            memcpy(buf, v, hl);
            buf[hl] = 0x00;
            wc_hmac(hashalg, k_, hl, buf, hl + 1, k_);
            wc_hmac(hashalg, k_, hl, v, hl, v);
        }
        (void)t2;
    }
}
static int wc_p256_ecdsa_verify(int hashalg,
                                const wc_u8 x[32],
                                const wc_u8 y[32],
                                const wc_u8 *msg, int mlen,
                                const wc_u8 sig[64])
{
    wc_u8 h[64];
    int hl = wc_hash_len(hashalg);
    static wc_bn zb, rb, sb, w, u1, u2;
    static wc_ec_point p1, p2, sum;
    wc_u8 u1b[32], u2b[32], rx[32], ry[32];
    wc_p256_init();
    if (!wc_p256_on_curve(x, y))
        return 0;
    wc_bn_from_bytes(rb, sig, 32);
    wc_bn_from_bytes(sb, sig + 32, 32);
    if (wc_bn_is_zero(rb, 8) || wc_bn_is_zero(sb, 8) ||
        wc_bn_cmp(rb, wc_p256_nb, 8) >= 0 ||
        wc_bn_cmp(sb, wc_p256_nb, 8) >= 0)
        return 0;
    wc_digest(hashalg, msg, mlen, h);
    {
        wc_u8 zb32[32];
        memset(zb32, 0, 32);
        memcpy(zb32, h, hl < 32 ? hl : 32);
        wc_bn_from_bytes(zb, zb32, 32);
        if (wc_bn_cmp(zb, wc_p256_nb, 8) >= 0) {
            wc_bn t;
            wc_bn_sub(t, zb, wc_p256_nb, 8);
            wc_bn_copy(zb, t, 8);
        }
    }
    if (wc_bn_modinv(w, sb, wc_p256_nb, 8) != 0)
        return 0;
    wc_sn_mul(u1, zb, w);
    wc_sn_mul(u2, rb, w);
    wc_bn_to_bytes(u1, u1b, 32);
    wc_bn_to_bytes(u2, u2b, 32);
    wc_ec_mul(&p1, u1b, wc_p256_gx, wc_p256_gy);
    wc_ec_mul(&p2, u2b, x, y);
    wc_ec_add(&sum, &p1, &p2);
    if (wc_ec_affine(&sum, rx, ry) != 0)
        return 0;
    wc_bn_from_bytes(u1, rx, 32);
    if (wc_bn_cmp(u1, wc_p256_nb, 8) >= 0) {
        wc_bn t;
        wc_bn_sub(t, u1, wc_p256_nb, 8);
        wc_bn_copy(u1, t, 8);
    }
    return wc_bn_cmp(u1, rb, 8) == 0;
}
#endif /* WCPRIM_H */
