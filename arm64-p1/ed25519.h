/* ed25519.h - Ed25519 signature verification (RFC 8032) and
   SHA-512 (FIPS 180-4), written from the specifications for
   SEC-S1: the in-kernel whole-package signature check that
   closes the .apkg trust chain inside the guest (previously
   the Ed25519 signature in INDEX.TXT field 7 was verified
   host-side only).
 *
 * Verify-only: no secret material is ever handled, so the
 * straightforward double-and-add scalar multiplication (not
 * constant-time) is appropriate here. Integer arithmetic
 * only: field elements are radix-2^51 limbs in u64 and
 * products use unsigned __int128 (a mul/umulh pair on
 * aarch64 - no libgcc calls, no division anywhere), so the
 * code builds under -mgeneral-regs-only like the rest of
 * ui.c.
 *
 * The includer must typedef u8/u32/u64 before including this
 * header, and include it exactly once. The same file is
 * compiled by the host-side test (tools/ed25519_test.c) so
 * the kernel runs bit-identical code to the one that passed
 * the RFC 8032 vectors on the host. */

/* ---------------- SHA-512 (FIPS 180-4) ---------------- */

typedef struct {
    u64 h[8];
    u64 total; /* message bytes fed so far */
    unsigned char buf[128];
    int buflen;
} sha512_ctx;

static const u64 SHA512_K[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

static u64 rotr64(u64 x, int n) { return (x >> n) | (x << (64 - n)); }

static void sha512_block(u64 h[8], const unsigned char *p)
{
    u64 w[80];
    u64 a, b, c, d, e, f, g, hh;
    int i, t;
    for (t = 0; t < 16; t++) {
        u64 v = 0;
        for (i = 0; i < 8; i++)
            v = (v << 8) | (u64)p[8 * t + i];
        w[t] = v;
    }
    for (t = 16; t < 80; t++) {
        u64 s0 = rotr64(w[t - 15], 1) ^ rotr64(w[t - 15], 8) ^
                 (w[t - 15] >> 7);
        u64 s1 = rotr64(w[t - 2], 19) ^ rotr64(w[t - 2], 61) ^
                 (w[t - 2] >> 6);
        w[t] = w[t - 16] + s0 + w[t - 7] + s1;
    }
    a = h[0]; b = h[1]; c = h[2]; d = h[3];
    e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (t = 0; t < 80; t++) {
        u64 S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
        u64 ch = (e & f) ^ (~e & g);
        u64 t1 = hh + S1 + ch + SHA512_K[t] + w[t];
        u64 S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
        u64 mj = (a & b) ^ (a & c) ^ (b & c);
        u64 t2 = S0 + mj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

static void sha512_init(sha512_ctx *c)
{
    static const u64 H0[8] = {
        0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL,
        0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
        0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL,
        0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL
    };
    int i;
    for (i = 0; i < 8; i++)
        c->h[i] = H0[i];
    c->total = 0;
    c->buflen = 0;
}

static void sha512_update(sha512_ctx *c, const unsigned char *data,
                          long len)
{
    long i = 0;
    c->total += (u64)len;
    if (c->buflen) {
        while (i < len && c->buflen < 128)
            c->buf[c->buflen++] = data[i++];
        if (c->buflen == 128) {
            sha512_block(c->h, c->buf);
            c->buflen = 0;
        }
    }
    while (len - i >= 128) {
        sha512_block(c->h, data + i);
        i += 128;
    }
    while (i < len)
        c->buf[c->buflen++] = data[i++];
}

static void sha512_final(sha512_ctx *c, unsigned char out[64])
{
    u64 bits = c->total * 8;
    int i;
    c->buf[c->buflen++] = 0x80;
    if (c->buflen > 112) {
        while (c->buflen < 128)
            c->buf[c->buflen++] = 0;
        sha512_block(c->h, c->buf);
        c->buflen = 0;
    }
    while (c->buflen < 112)
        c->buf[c->buflen++] = 0;
    /* 128-bit big-endian bit length; the high half is zero for
       any message this kernel will ever hash */
    for (i = 0; i < 8; i++)
        c->buf[112 + i] = 0;
    for (i = 0; i < 8; i++)
        c->buf[120 + i] = (unsigned char)(bits >> (56 - 8 * i));
    sha512_block(c->h, c->buf);
    for (i = 0; i < 8; i++) {
        u64 v = c->h[i];
        int j;
        for (j = 0; j < 8; j++)
            out[8 * i + j] = (unsigned char)(v >> (56 - 8 * j));
    }
}

static void sha512(const unsigned char *data, long len,
                   unsigned char out[64])
{
    sha512_ctx c;
    sha512_init(&c);
    sha512_update(&c, data, len);
    sha512_final(&c, out);
}

/* ---------- field arithmetic mod p = 2^255 - 19 ----------
   Radix-2^51: five u64 limbs, limb i holds bits [51i, 51i+51).
   Invariant: every fe_* output has all limbs < 2^52 (fe_carry
   runs at the end of add/sub/neg; mul leaves limbs < 2^52 by
   construction), so fe_mul inputs are < 2^52, products are
   < 2^104 and the 19x-weighted sums stay < 2^112 - far inside
   unsigned __int128. */

typedef u64 fe[5];

#define FE_MASK51 0x0007ffffffffffffULL

static void fe_carry(u64 h[5])
{
    u64 c;
    c = h[0] >> 51; h[0] &= FE_MASK51; h[1] += c;
    c = h[1] >> 51; h[1] &= FE_MASK51; h[2] += c;
    c = h[2] >> 51; h[2] &= FE_MASK51; h[3] += c;
    c = h[3] >> 51; h[3] &= FE_MASK51; h[4] += c;
    c = h[4] >> 51; h[4] &= FE_MASK51; h[0] += c * 19;
    c = h[0] >> 51; h[0] &= FE_MASK51; h[1] += c;
}

static void fe_copy(u64 r[5], const u64 a[5])
{
    int i;
    for (i = 0; i < 5; i++)
        r[i] = a[i];
}

static void fe_zero(u64 r[5])
{
    int i;
    for (i = 0; i < 5; i++)
        r[i] = 0;
}

static void fe_one(u64 r[5])
{
    r[0] = 1;
    r[1] = r[2] = r[3] = r[4] = 0;
}

static void fe_add(u64 r[5], const u64 a[5], const u64 b[5])
{
    int i;
    for (i = 0; i < 5; i++)
        r[i] = a[i] + b[i];
    fe_carry(r);
}

/* subtraction/negation bias by 4p (limbs of 4p below) so no
   limb can underflow in u64: limb i of a + 4p - b is at least
   (2^53 - 76) - (2^52 - 1) > 0 for limb 0 and likewise above */
static const u64 FE_4P[5] = {
    0x001fffffffffffb4ULL, /* 4*(2^51-19) = 2^53-76 */
    0x001ffffffffffffcULL, /* 4*(2^51-1)  = 2^53-4  */
    0x001ffffffffffffcULL,
    0x001ffffffffffffcULL,
    0x001ffffffffffffcULL
};

static void fe_sub(u64 r[5], const u64 a[5], const u64 b[5])
{
    int i;
    for (i = 0; i < 5; i++)
        r[i] = a[i] + FE_4P[i] - b[i];
    fe_carry(r);
}

static void fe_neg(u64 r[5], const u64 a[5])
{
    int i;
    for (i = 0; i < 5; i++)
        r[i] = FE_4P[i] - a[i];
    fe_carry(r);
}

static void fe_mul(u64 r[5], const u64 a[5], const u64 b[5])
{
    unsigned __int128 s0, s1, s2, s3, s4, c;
    u64 m = FE_MASK51;
#define M128(x, y) ((unsigned __int128)(x) * (unsigned __int128)(y))
    s0 = M128(a[0], b[0]) + 19 * (M128(a[1], b[4]) + M128(a[2], b[3]) +
                                 M128(a[3], b[2]) + M128(a[4], b[1]));
    s1 = M128(a[0], b[1]) + M128(a[1], b[0]) +
         19 * (M128(a[2], b[4]) + M128(a[3], b[3]) + M128(a[4], b[2]));
    s2 = M128(a[0], b[2]) + M128(a[1], b[1]) + M128(a[2], b[0]) +
         19 * (M128(a[3], b[4]) + M128(a[4], b[3]));
    s3 = M128(a[0], b[3]) + M128(a[1], b[2]) + M128(a[2], b[1]) +
         M128(a[3], b[0]) + 19 * M128(a[4], b[4]);
    s4 = M128(a[0], b[4]) + M128(a[1], b[3]) + M128(a[2], b[2]) +
         M128(a[3], b[1]) + M128(a[4], b[0]);
#undef M128
    c = s0 >> 51; r[0] = (u64)s0 & m; s1 += c;
    c = s1 >> 51; r[1] = (u64)s1 & m; s2 += c;
    c = s2 >> 51; r[2] = (u64)s2 & m; s3 += c;
    c = s3 >> 51; r[3] = (u64)s3 & m; s4 += c;
    c = s4 >> 51; r[4] = (u64)s4 & m; r[0] += (u64)c * 19;
    c = (unsigned __int128)(r[0] >> 51); r[0] &= m; r[1] += (u64)c;
}

static void fe_sq(u64 r[5], const u64 a[5])
{
    fe_mul(r, a, a);
}

/* serialize canonically: fully carry, conditionally subtract
   p (at most twice - the value is < 2^255 + 2^206 after
   carries), then extract bytes across the 51-bit limbs */
static void fe_tobytes(unsigned char out[32], const u64 a[5])
{
    u64 h[5], t[5];
    int i, rep;
    fe_copy(h, a);
    fe_carry(h);
    fe_carry(h);
    for (rep = 0; rep < 2; rep++) {
        /* t = h - p in signed limbs; p limbs are
           {2^51-19, 2^51-1, 2^51-1, 2^51-1, 2^51-1} */
        long borrow = 0;
        for (i = 0; i < 5; i++) {
            long pl = (i == 0) ? (long)(FE_MASK51 - 18)
                               : (long)FE_MASK51;
            long d = (long)h[i] - pl - borrow;
            if (d < 0) {
                d += (long)1 << 51;
                borrow = 1;
            } else
                borrow = 0;
            t[i] = (u64)d;
        }
        if (borrow)
            break; /* h < p: already canonical */
        fe_copy(h, t);
    }
    for (i = 0; i < 32; i++) {
        int limb = (8 * i) / 51, off = (8 * i) % 51;
        u64 v = h[limb] >> off;
        if (off > 43 && limb < 4)
            v |= h[limb + 1] << (51 - off);
        out[i] = (unsigned char)(v & 0xff);
    }
}

static void fe_frombytes(u64 r[5], const unsigned char s[32])
{
    int i;
    for (i = 0; i < 5; i++) {
        u64 v = 0;
        int bit = 51 * i, j;
        for (j = 0; j < 51; j++) {
            int b = bit + j;
            if (b < 256)
                v |= (u64)((s[b >> 3] >> (b & 7)) & 1) << j;
        }
        r[i] = v;
    }
}

static int fe_eq(const u64 a[5], const u64 b[5])
{
    unsigned char x[32], y[32];
    int i, d = 0;
    fe_tobytes(x, a);
    fe_tobytes(y, b);
    for (i = 0; i < 32; i++)
        d |= x[i] ^ y[i];
    return d == 0;
}

static int fe_iszero(const u64 a[5])
{
    unsigned char x[32];
    int i, d = 0;
    fe_tobytes(x, a);
    for (i = 0; i < 32; i++)
        d |= x[i];
    return d == 0;
}

/* square-and-multiply over a 255-bit little-endian exponent */
static void fe_pow(u64 r[5], const u64 a[5],
                   const unsigned char exp[32])
{
    u64 res[5], base[5];
    int i;
    fe_one(res);
    fe_copy(base, a);
    for (i = 254; i >= 0; i--) {
        fe_sq(res, res);
        if ((exp[i >> 3] >> (i & 7)) & 1)
            fe_mul(res, res, base);
    }
    fe_copy(r, res);
}

static const unsigned char FE_EXP_PM2[32] = { /* p - 2 */
    0xeb, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f
};
static const unsigned char FE_EXP_P38[32] = { /* (p + 3) / 8 */
    0xfe, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x0f
};

static void fe_invert(u64 r[5], const u64 a[5])
{
    fe_pow(r, a, FE_EXP_PM2);
}

/* ---------- twisted Edwards curve -x^2 + y^2 = 1 + d x^2 y^2
   Extended coordinates (X, Y, Z, T) with x = X/Z, y = Y/Z,
   T = XY/Z; addition/doubling are the complete HWCD formulas
   for a = -1 (add-2008-hwcd / dbl-2008-hwcd). ---------- */

typedef struct {
    fe X, Y, Z, T;
} epoint;

/* d = -121665/121666 mod p and sqrt(-1) = 2^((p-1)/4) mod p,
   little-endian (computed from the definitions and checked
   against the curve equation when this file was written) */
static const unsigned char ED_D_BYTES[32] = {
    0xa3, 0x78, 0x59, 0x13, 0xca, 0x4d, 0xeb, 0x75,
    0xab, 0xd8, 0x41, 0x41, 0x4d, 0x0a, 0x70, 0x00,
    0x98, 0xe8, 0x79, 0x77, 0x79, 0x40, 0xc7, 0x8c,
    0x73, 0xfe, 0x6f, 0x2b, 0xee, 0x6c, 0x03, 0x52
};
static const unsigned char ED_I_BYTES[32] = {
    0xb0, 0xa0, 0x0e, 0x4a, 0x27, 0x1b, 0xee, 0xc4,
    0x78, 0xe4, 0x2f, 0xad, 0x06, 0x18, 0x43, 0x2f,
    0xa7, 0xd7, 0xfb, 0x3d, 0x99, 0x00, 0x4d, 0x2b,
    0x0b, 0xdf, 0xc1, 0x4f, 0x80, 0x24, 0x83, 0x2b
};
/* the compressed base point (y = 4/5, x even) */
static const unsigned char ED_B_BYTES[32] = {
    0x58, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
    0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
    0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
    0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66
};

static fe g_ed_d, g_ed_2d, g_ed_i;
static epoint g_ed_B;
static int g_ed_ready;

static int point_decode(epoint *P, const unsigned char s[32]);

static void ed_init(void)
{
    if (g_ed_ready)
        return;
    fe_frombytes(g_ed_d, ED_D_BYTES);
    fe_add(g_ed_2d, g_ed_d, g_ed_d);
    fe_frombytes(g_ed_i, ED_I_BYTES);
    /* the base point comes up through the same decoder every
       other point uses; it cannot fail for this constant.
       g_ed_ready is set first so the decoder's own ed_init()
       call does not recurse - the constants it needs (d, 2d,
       sqrt(-1)) are already loaded above. */
    g_ed_ready = 1;
    point_decode(&g_ed_B, ED_B_BYTES);
}

/* decode a compressed point; returns 0 on success */
static int point_decode(epoint *P, const unsigned char s[32])
{
    unsigned char t[32], chk[32];
    int sign, i;
    fe y, y2, u, v, vinv, xx, x, xsq;
    ed_init();
    for (i = 0; i < 32; i++)
        t[i] = s[i];
    sign = t[31] >> 7;
    t[31] &= 0x7f;
    fe_frombytes(y, t);
    fe_tobytes(chk, y);
    for (i = 0; i < 32; i++)
        if (chk[i] != t[i])
            return -1; /* y not canonical (y >= p) */
    fe_sq(y2, y);
    fe_one(u);
    fe_sub(u, y2, u);            /* u = y^2 - 1 */
    fe_mul(v, g_ed_d, y2);
    fe_one(vinv);
    fe_add(v, v, vinv);          /* v = d*y^2 + 1 */
    fe_invert(vinv, v);
    fe_mul(xx, u, vinv);         /* xx = u / v */
    fe_pow(x, xx, FE_EXP_P38);   /* x = xx^((p+3)/8) */
    fe_sq(xsq, x);
    if (!fe_eq(xsq, xx)) {
        fe_mul(x, x, g_ed_i);
        fe_sq(xsq, x);
        if (!fe_eq(xsq, xx))
            return -1;           /* no square root: not a point */
    }
    if (fe_iszero(x) && sign)
        return -1;
    if ((int)(x[0] & 1) != sign)
        fe_neg(x, x);
    fe_copy(P->X, x);
    fe_copy(P->Y, y);
    fe_one(P->Z);
    fe_mul(P->T, x, y);
    return 0;
}

static void point_add(epoint *R, const epoint *P, const epoint *Q)
{
    fe a, b, c, d, e, f, g, h, t1, t2;
    fe_sub(t1, P->Y, P->X);
    fe_sub(t2, Q->Y, Q->X);
    fe_mul(a, t1, t2);                       /* A = (Y1-X1)(Y2-X2) */
    fe_add(t1, P->Y, P->X);
    fe_add(t2, Q->Y, Q->X);
    fe_mul(b, t1, t2);                       /* B = (Y1+X1)(Y2+X2) */
    fe_mul(c, P->T, g_ed_2d);
    fe_mul(c, c, Q->T);                      /* C = T1*2d*T2 */
    fe_add(d, P->Z, P->Z);
    fe_mul(d, d, Q->Z);                      /* D = 2*Z1*Z2 */
    fe_sub(e, b, a);                         /* E = B - A */
    fe_sub(f, d, c);                         /* F = D - C */
    fe_add(g, d, c);                         /* G = D + C */
    fe_add(h, b, a);                         /* H = B + A */
    fe_mul(R->X, e, f);
    fe_mul(R->Y, g, h);
    fe_mul(R->T, e, h);
    fe_mul(R->Z, f, g);
}

static void point_dbl(epoint *R, const epoint *P)
{
    fe a, b, c, d, e, f, g, h, t1;
    fe_sq(a, P->X);                          /* A = X^2 */
    fe_sq(b, P->Y);                          /* B = Y^2 */
    fe_sq(c, P->Z);
    fe_add(c, c, c);                         /* C = 2 Z^2 */
    fe_neg(d, a);                            /* D = -A */
    fe_add(t1, P->X, P->Y);
    fe_sq(t1, t1);
    fe_sub(t1, t1, a);
    fe_sub(e, t1, b);                        /* E = (X+Y)^2-A-B */
    fe_add(g, d, b);                         /* G = D + B */
    fe_sub(f, g, c);                         /* F = G - C */
    fe_sub(h, d, b);                         /* H = D - B */
    fe_mul(R->X, e, f);
    fe_mul(R->Y, g, h);
    fe_mul(R->T, e, h);
    fe_mul(R->Z, f, g);
}

/* [s]P by double-and-add over bits 252..0 (s < l < 2^253).
   Verify-only code: s is public data in every use here. */
static void point_scalarmult(epoint *R, const epoint *P,
                             const unsigned char s[32])
{
    epoint r;
    int i;
    fe_zero(r.X);
    fe_one(r.Y);
    fe_one(r.Z);
    fe_zero(r.T);
    for (i = 252; i >= 0; i--) {
        point_dbl(&r, &r);
        if ((s[i >> 3] >> (i & 7)) & 1)
            point_add(&r, &r, P);
    }
    *R = r;
}

/* ---------- scalar arithmetic mod l ----------
   l = 2^252 + 27742317777372353535851937790883648493 */
static const u64 SC_L[4] = {
    0x5812631a5cf5d3edULL, 0x14def9dea2f79cd6ULL,
    0x0000000000000000ULL, 0x1000000000000000ULL
};

static int sc_ge_l(const u64 r[4])
{
    int i;
    for (i = 3; i >= 0; i--) {
        if (r[i] > SC_L[i])
            return 1;
        if (r[i] < SC_L[i])
            return 0;
    }
    return 1; /* equal counts as >= */
}

/* reduce a 64-byte little-endian value mod l by shift-and-
   subtract over its 512 bits (one conditional subtraction
   per bit suffices: the running value stays < 2l) */
static void sc_reduce(unsigned char out[32], const unsigned char h[64])
{
    u64 r[4] = {0, 0, 0, 0};
    int i, j;
    for (i = 511; i >= 0; i--) {
        u64 carry = 0;
        for (j = 0; j < 4; j++) {
            u64 nc = r[j] >> 63;
            r[j] = (r[j] << 1) | carry;
            carry = nc;
        }
        r[0] |= (u64)((h[i >> 3] >> (i & 7)) & 1);
        if (sc_ge_l(r)) {
            u64 borrow = 0;
            for (j = 0; j < 4; j++) {
                u64 before = r[j];
                r[j] = before - SC_L[j] - borrow;
                borrow = (before < SC_L[j] + borrow) ? 1 : 0;
            }
        }
    }
    for (i = 0; i < 4; i++)
        for (j = 0; j < 8; j++)
            out[8 * i + j] = (unsigned char)(r[i] >> (8 * j));
}

/* ---------- Ed25519 verification (RFC 8032 section 5.1.7)
   Checks [S]B == R + [H]A with H = SHA-512(R || A || M) mod l.
   Returns 0 when the signature is valid, -1 otherwise. */
static int ed25519_verify(const unsigned char sig[64],
                          const unsigned char pk[32],
                          const unsigned char *msg, long len)
{
    epoint A, R, lhs, rhs, hA;
    sha512_ctx c;
    unsigned char h[64], hs[32];
    u64 s[4];
    int i, j;
    ed_init();
    if (point_decode(&A, pk) != 0)
        return -1;
    if (point_decode(&R, sig) != 0)
        return -1;
    for (i = 0; i < 4; i++) {
        u64 v = 0;
        for (j = 0; j < 8; j++)
            v |= (u64)sig[32 + 8 * i + j] << (8 * j);
        s[i] = v;
    }
    if (sc_ge_l(s))
        return -1; /* S out of range */
    sha512_init(&c);
    sha512_update(&c, sig, 32);
    sha512_update(&c, pk, 32);
    sha512_update(&c, msg, len);
    sha512_final(&c, h);
    sc_reduce(hs, h);
    point_scalarmult(&lhs, &g_ed_B, sig + 32);
    point_scalarmult(&hA, &A, hs);
    point_add(&rhs, &R, &hA);
    {
        fe t1, t2;
        fe_mul(t1, lhs.X, rhs.Z);
        fe_mul(t2, rhs.X, lhs.Z);
        if (!fe_eq(t1, t2))
            return -1;
        fe_mul(t1, lhs.Y, rhs.Z);
        fe_mul(t2, rhs.Y, lhs.Z);
        if (!fe_eq(t1, t2))
            return -1;
    }
    return 0;
}

/* ---------- self-test: RFC 8032 section 7.1 vectors ----------
   Positive vectors must verify; every negative mutation must
   be rejected. The same routine runs in the host test and in
   the guest at boot (SEC-S1), so a pass here is a pass there. */

static const u8 ED_V1_PK[32] = {
    0xd7, 0x5a, 0x98, 0x01, 0x82, 0xb1, 0x0a, 0xb7, 0xd5, 0x4b, 0xfe, 0xd3, 0xc9, 0x64, 0x07, 0x3a,
    0x0e, 0xe1, 0x72, 0xf3, 0xda, 0xa6, 0x23, 0x25, 0xaf, 0x02, 0x1a, 0x68, 0xf7, 0x07, 0x51, 0x1a
};
static const u8 ED_V1_SIG[64] = {
    0xe5, 0x56, 0x43, 0x00, 0xc3, 0x60, 0xac, 0x72, 0x90, 0x86, 0xe2, 0xcc, 0x80, 0x6e, 0x82, 0x8a,
    0x84, 0x87, 0x7f, 0x1e, 0xb8, 0xe5, 0xd9, 0x74, 0xd8, 0x73, 0xe0, 0x65, 0x22, 0x49, 0x01, 0x55,
    0x5f, 0xb8, 0x82, 0x15, 0x90, 0xa3, 0x3b, 0xac, 0xc6, 0x1e, 0x39, 0x70, 0x1c, 0xf9, 0xb4, 0x6b,
    0xd2, 0x5b, 0xf5, 0xf0, 0x59, 0x5b, 0xbe, 0x24, 0x65, 0x51, 0x41, 0x43, 0x8e, 0x7a, 0x10, 0x0b
};
static const u8 ED_V2_PK[32] = {
    0x3d, 0x40, 0x17, 0xc3, 0xe8, 0x43, 0x89, 0x5a, 0x92, 0xb7, 0x0a, 0xa7, 0x4d, 0x1b, 0x7e, 0xbc,
    0x9c, 0x98, 0x2c, 0xcf, 0x2e, 0xc4, 0x96, 0x8c, 0xc0, 0xcd, 0x55, 0xf1, 0x2a, 0xf4, 0x66, 0x0c
};
static const u8 ED_V2_MSG[1] = { 0x72 };
static const u8 ED_V2_SIG[64] = {
    0x92, 0xa0, 0x09, 0xa9, 0xf0, 0xd4, 0xca, 0xb8, 0x72, 0x0e, 0x82, 0x0b, 0x5f, 0x64, 0x25, 0x40,
    0xa2, 0xb2, 0x7b, 0x54, 0x16, 0x50, 0x3f, 0x8f, 0xb3, 0x76, 0x22, 0x23, 0xeb, 0xdb, 0x69, 0xda,
    0x08, 0x5a, 0xc1, 0xe4, 0x3e, 0x15, 0x99, 0x6e, 0x45, 0x8f, 0x36, 0x13, 0xd0, 0xf1, 0x1d, 0x8c,
    0x38, 0x7b, 0x2e, 0xae, 0xb4, 0x30, 0x2a, 0xee, 0xb0, 0x0d, 0x29, 0x16, 0x12, 0xbb, 0x0c, 0x00
};
static const u8 ED_V3_PK[32] = {
    0xfc, 0x51, 0xcd, 0x8e, 0x62, 0x18, 0xa1, 0xa3, 0x8d, 0xa4, 0x7e, 0xd0, 0x02, 0x30, 0xf0, 0x58,
    0x08, 0x16, 0xed, 0x13, 0xba, 0x33, 0x03, 0xac, 0x5d, 0xeb, 0x91, 0x15, 0x48, 0x90, 0x80, 0x25
};
static const u8 ED_V3_MSG[2] = { 0xaf, 0x82 };
static const u8 ED_V3_SIG[64] = {
    0x62, 0x91, 0xd6, 0x57, 0xde, 0xec, 0x24, 0x02, 0x48, 0x27, 0xe6, 0x9c, 0x3a, 0xbe, 0x01, 0xa3,
    0x0c, 0xe5, 0x48, 0xa2, 0x84, 0x74, 0x3a, 0x44, 0x5e, 0x36, 0x80, 0xd7, 0xdb, 0x5a, 0xc3, 0xac,
    0x18, 0xff, 0x9b, 0x53, 0x8d, 0x16, 0xf2, 0x90, 0xae, 0x67, 0xf7, 0x60, 0x98, 0x4d, 0xc6, 0x59,
    0x4a, 0x7c, 0x15, 0xe9, 0x71, 0x6e, 0xd2, 0x8d, 0xc0, 0x27, 0xbe, 0xce, 0xea, 0x1e, 0xc4, 0x0a
};
static const u8 ED_V4_PK[32] = {
    0xec, 0x17, 0x2b, 0x93, 0xad, 0x5e, 0x56, 0x3b, 0xf4, 0x93, 0x2c, 0x70, 0xe1, 0x24, 0x50, 0x34,
    0xc3, 0x54, 0x67, 0xef, 0x2e, 0xfd, 0x4d, 0x64, 0xeb, 0xf8, 0x19, 0x68, 0x34, 0x67, 0xe2, 0xbf
};
static const u8 ED_V4_MSG[64] = {
    0xdd, 0xaf, 0x35, 0xa1, 0x93, 0x61, 0x7a, 0xba, 0xcc, 0x41, 0x73, 0x49, 0xae, 0x20, 0x41, 0x31,
    0x12, 0xe6, 0xfa, 0x4e, 0x89, 0xa9, 0x7e, 0xa2, 0x0a, 0x9e, 0xee, 0xe6, 0x4b, 0x55, 0xd3, 0x9a,
    0x21, 0x92, 0x99, 0x2a, 0x27, 0x4f, 0xc1, 0xa8, 0x36, 0xba, 0x3c, 0x23, 0xa3, 0xfe, 0xeb, 0xbd,
    0x45, 0x4d, 0x44, 0x23, 0x64, 0x3c, 0xe8, 0x0e, 0x2a, 0x9a, 0xc9, 0x4f, 0xa5, 0x4c, 0xa4, 0x9f
};
static const u8 ED_V4_SIG[64] = {
    0xdc, 0x2a, 0x44, 0x59, 0xe7, 0x36, 0x96, 0x33, 0xa5, 0x2b, 0x1b, 0xf2, 0x77, 0x83, 0x9a, 0x00,
    0x20, 0x10, 0x09, 0xa3, 0xef, 0xbf, 0x3e, 0xcb, 0x69, 0xbe, 0xa2, 0x18, 0x6c, 0x26, 0xb5, 0x89,
    0x09, 0x35, 0x1f, 0xc9, 0xac, 0x90, 0xb3, 0xec, 0xfd, 0xfb, 0xc7, 0xc6, 0x64, 0x31, 0xe0, 0x30,
    0x3d, 0xca, 0x17, 0x9c, 0x13, 0x8a, 0xc1, 0x7a, 0xd9, 0xbe, 0xf1, 0x17, 0x73, 0x31, 0xa7, 0x04
};

static void ed25519_selftest(int *pass, int *fail)
{
    unsigned char buf[64];
    int i;
    *pass = 0;
    *fail = 0;
#define ED_CHECK_OK(sig, pk, msg, len)                                     \
    do {                                                                   \
        if (ed25519_verify((sig), (pk), (msg), (len)) == 0)                \
            (*pass)++;                                                     \
        else                                                               \
            (*fail)++;                                                     \
    } while (0)
#define ED_CHECK_BAD(sig, pk, msg, len)                                    \
    do {                                                                   \
        if (ed25519_verify((sig), (pk), (msg), (len)) != 0)                \
            (*pass)++;                                                     \
        else                                                               \
            (*fail)++;                                                     \
    } while (0)
    /* the four RFC 8032 positives */
    ED_CHECK_OK(ED_V1_SIG, ED_V1_PK, ED_V1_SIG, 0);
    ED_CHECK_OK(ED_V2_SIG, ED_V2_PK, ED_V2_MSG, 1);
    ED_CHECK_OK(ED_V3_SIG, ED_V3_PK, ED_V3_MSG, 2);
    ED_CHECK_OK(ED_V4_SIG, ED_V4_PK, ED_V4_MSG, 64);
    /* negatives: flipped R byte */
    for (i = 0; i < 64; i++)
        buf[i] = ED_V1_SIG[i];
    buf[0] ^= 0x01;
    ED_CHECK_BAD(buf, ED_V1_PK, ED_V1_SIG, 0);
    /* negatives: flipped S byte */
    for (i = 0; i < 64; i++)
        buf[i] = ED_V1_SIG[i];
    buf[63] ^= 0x01;
    ED_CHECK_BAD(buf, ED_V1_PK, ED_V1_SIG, 0);
    /* negatives: right signature, wrong message */
    buf[0] = 0x00;
    ED_CHECK_BAD(ED_V1_SIG, ED_V1_PK, buf, 1);
    /* negatives: signature from another key */
    ED_CHECK_BAD(ED_V2_SIG, ED_V1_PK, ED_V1_SIG, 0);
    /* negatives: S replaced by l itself (out of range) */
    for (i = 0; i < 64; i++)
        buf[i] = ED_V1_SIG[i];
    for (i = 0; i < 4; i++) {
        u64 v = SC_L[i];
        int j;
        for (j = 0; j < 8; j++)
            buf[32 + 8 * i + j] = (unsigned char)(v >> (8 * j));
    }
    ED_CHECK_BAD(buf, ED_V1_PK, ED_V1_SIG, 0);
    /* negatives: R replaced by the identity encoding */
    for (i = 0; i < 64; i++)
        buf[i] = ED_V1_SIG[i];
    buf[0] = 0x01;
    for (i = 1; i < 32; i++)
        buf[i] = 0x00;
    ED_CHECK_BAD(buf, ED_V1_PK, ED_V1_SIG, 0);
#undef ED_CHECK_OK
#undef ED_CHECK_BAD
}
