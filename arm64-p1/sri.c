/* sri.c - SRI-S1: Subresource Integrity + Client
 * Hints subset.
 *
 * SRI: script/link integrity metadata (sha256 /
 * sha384 / sha512, several hashes, ?options suffix
 * ignored) with the strongest-algorithm rule - only
 * hashes of the strongest algorithm present are
 * eligible to match; no valid metadata means the
 * resource is eligible (the spec rule).  Digest
 * comparison is base64, padding-insensitive.
 * Cross-origin integrity requires a CORS mode:
 * without crossorigin the response is opaque and
 * the check fails; with crossorigin the response
 * must pass CORS (Access-Control-Allow-Origin "*"
 * or the initiator origin for anonymous, exact
 * origin + Allow-Credentials: true for
 * use-credentials).  A CORS-mode cross-origin
 * script/stylesheet without integrity is likewise
 * blocked when CORS fails.  Verification runs on
 * the exact response bytes before any pool
 * truncation in ui.c; a blocked script never
 * executes and a blocked sheet never applies, and
 * the element gets an error event (load on
 * success), queued until the page scripts have run.
 *
 * Client Hints: low-entropy Sec-CH-UA / -Mobile /
 * -Platform on requests to potentially trustworthy
 * targets; high-entropy hints (arch, bitness,
 * form-factors, full-version-list, model,
 * platform-version, wow64, full-version) only
 * after the target origin's Accept-CH opt-in and
 * only first-party.  navigator.userAgentData
 * mirrors the same values (secure context only).
 * The identity is truthful and minimal: one brand
 * (AlexBrowser 1 / 1.0.0.0), platform AlexPhoneOS,
 * mobile, arm/64, empty model - no borrowed
 * engine tokens, no GREASE brand.
 *
 * Caps (stated): integrity attribute captured at
 * 512 chars by the callers; event queue 32; Accept-
 * CH cache 16 origins, session-scoped, not
 * persisted.  Cross-origin high-entropy delegation
 * (Permissions-Policy ch-* / iframe allow) and
 * Critical-CH retry are not modelled, stated.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#ifndef SRI_NO_JS
#include "quickjs.h"
#endif
#include "sri.h"

typedef uint32_t u32;
typedef uint64_t u64;
extern void js_host_marker(const char *text);
extern void js_dom_resource_event(int node,
                                  const char *type);

/* ---------- small helpers ---------- */
static int ci_eq(const char *a, const char *b)
{
    while (*a && *b) {
        char x = *a++, y = *b++;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
    }
    return *a == *b;
}
static int ci_prefix_n(const char *s, const char *pre,
                       int n)
{
    int i;
    for (i = 0; i < n; i++) {
        char x = s[i], y = pre[i];
        if (!x || !y) return 0;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
    }
    return 1;
}
static void scopy(char *dst, const char *src, int cap)
{
    int i = 0;
    if (!src) src = "";
    while (src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}
static int is_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\n' ||
           c == '\r' || c == '\f';
}

/* ---------- URL origin ---------- */
struct sri_url {
    char scheme[16];
    char host[160];
    int port;   /* effective port, -1 = none */
    int ok;     /* http/https/ws/wss with a host */
};
static int default_port(const char *scheme)
{
    if (ci_eq(scheme, "http") || ci_eq(scheme, "ws"))
        return 80;
    if (ci_eq(scheme, "https") ||
        ci_eq(scheme, "wss"))
        return 443;
    return -1;
}
static void url_parse(const char *url,
                      struct sri_url *u)
{
    const char *p, *auth, *end, *colon;
    int i, n;
    memset(u, 0, sizeof *u);
    u->port = -1;
    if (!url || !url[0]) return;
    colon = strchr(url, ':');
    if (!colon || colon == url ||
        colon[1] != '/' || colon[2] != '/')
        return;
    n = (int)(colon - url);
    if (n >= (int)sizeof u->scheme) return;
    for (i = 0; i < n; i++) {
        char c = url[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        u->scheme[i] = c;
    }
    u->scheme[n] = 0;
    if (default_port(u->scheme) < 0) return;
    auth = colon + 3;
    end = auth;
    while (*end && *end != '/' && *end != '?' &&
           *end != '#')
        end++;
    /* userinfo, if any, is not part of the origin */
    p = auth;
    {
        const char *at = 0, *q;
        for (q = auth; q < end; q++)
            if (*q == '@') at = q;
        if (at) p = at + 1;
    }
    if (p < end && *p == '[') {
        /* IPv6 literal: host keeps the brackets */
        const char *close = p;
        while (close < end && *close != ']')
            close++;
        if (close >= end) return;
        n = (int)(close - p) + 1;
        if (n >= (int)sizeof u->host) return;
        for (i = 0; i < n; i++) {
            char c = p[i];
            if (c >= 'A' && c <= 'Z')
                c = (char)(c + 32);
            u->host[i] = c;
        }
        u->host[n] = 0;
        p = close + 1;
    } else {
        const char *h = p;
        while (h < end && *h != ':') h++;
        n = (int)(h - p);
        if (n <= 0 || n >= (int)sizeof u->host)
            return;
        for (i = 0; i < n; i++) {
            char c = p[i];
            if (c >= 'A' && c <= 'Z')
                c = (char)(c + 32);
            u->host[i] = c;
        }
        u->host[n] = 0;
        p = h;
    }
    u->port = default_port(u->scheme);
    if (p < end && *p == ':') {
        int port = 0, digits = 0;
        p++;
        while (p < end && *p >= '0' && *p <= '9') {
            port = port * 10 + (*p - '0');
            if (port > 65535) return;
            p++;
            digits++;
        }
        if (digits) u->port = port;
    }
    u->ok = u->host[0] != 0;
}
int sri_same_origin(const char *a, const char *b)
{
    struct sri_url ua, ub;
    url_parse(a, &ua);
    url_parse(b, &ub);
    if (!ua.ok || !ub.ok) return 0;
    return ci_eq(ua.scheme, ub.scheme) &&
           ci_eq(ua.host, ub.host) &&
           ua.port == ub.port;
}
void sri_origin(const char *url, char *out, int cap)
{
    struct sri_url u;
    url_parse(url, &u);
    if (!u.ok) {
        scopy(out, "null", cap);
        return;
    }
    if (u.port == default_port(u.scheme))
        snprintf(out, (size_t)cap, "%s://%s",
                 u.scheme, u.host);
    else
        snprintf(out, (size_t)cap, "%s://%s:%d",
                 u.scheme, u.host, u.port);
}
int sri_trustworthy(const char *url)
{
    struct sri_url u;
    url_parse(url, &u);
    if (!u.ok) return 0;
    if (ci_eq(u.scheme, "https") ||
        ci_eq(u.scheme, "wss"))
        return 1;
    /* potentially trustworthy loopback */
    if (ci_eq(u.host, "localhost") ||
        ci_eq(u.host, "[::1]"))
        return 1;
    if (ci_prefix_n(u.host, "127.", 4))
        return 1;
    {
        int n = (int)strlen(u.host);
        if (n > 10 &&
            ci_eq(u.host + n - 10, ".localhost"))
            return 1;
    }
    return 0;
}
int sri_crossorigin_mode(const char *attr)
{
    if (!attr) return SRI_CORS_ABSENT;
    if (ci_eq(attr, "use-credentials"))
        return SRI_CORS_CREDS;
    return SRI_CORS_ANON;
}

/* ---------- SHA-256 / SHA-384 / SHA-512 ---------- */
typedef unsigned char u8;
#define R32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
#define R64(x, n) (((x) >> (n)) | ((x) << (64 - (n))))

static const u32 SRI_K256[64] = {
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
static void sha256_block(u32 h[8], const u8 *p)
{
    u32 w[64], a, b, c, d, e, f, g, hh;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((u32)p[4 * i] << 24) |
               ((u32)p[4 * i + 1] << 16) |
               ((u32)p[4 * i + 2] << 8) |
               (u32)p[4 * i + 3];
    for (i = 16; i < 64; i++) {
        u32 s0 = R32(w[i - 15], 7) ^
                 R32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        u32 s1 = R32(w[i - 2], 17) ^
                 R32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = h[0]; b = h[1]; c = h[2]; d = h[3];
    e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (i = 0; i < 64; i++) {
        u32 S1 = R32(e, 6) ^ R32(e, 11) ^ R32(e, 25);
        u32 ch = (e & f) ^ (~e & g);
        u32 t1 = hh + S1 + ch + SRI_K256[i] + w[i];
        u32 S0 = R32(a, 2) ^ R32(a, 13) ^ R32(a, 22);
        u32 mj = (a & b) ^ (a & c) ^ (b & c);
        u32 t2 = S0 + mj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}
static void sha256(const u8 *p, int len, u8 out[32])
{
    u32 h[8] = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u,
                 0xa54ff53au, 0x510e527fu, 0x9b05688cu,
                 0x1f83d9abu, 0x5be0cd19u };
    u8 tail[128];
    int full = len & ~63, rem = len - full, i, tl;
    u64 bits = (u64)len * 8;
    for (i = 0; i < full; i += 64)
        sha256_block(h, p + i);
    for (i = 0; i < rem; i++) tail[i] = p[full + i];
    tail[rem] = 0x80;
    tl = rem < 56 ? 64 : 128;
    for (i = rem + 1; i < tl - 8; i++) tail[i] = 0;
    for (i = 0; i < 8; i++)
        tail[tl - 8 + i] =
            (u8)(bits >> (56 - 8 * i));
    sha256_block(h, tail);
    if (tl == 128) sha256_block(h, tail + 64);
    for (i = 0; i < 8; i++) {
        out[4 * i] = (u8)(h[i] >> 24);
        out[4 * i + 1] = (u8)(h[i] >> 16);
        out[4 * i + 2] = (u8)(h[i] >> 8);
        out[4 * i + 3] = (u8)h[i];
    }
}

static const u64 SRI_K512[80] = {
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
static void sha512_block(u64 h[8], const u8 *p)
{
    u64 w[80], a, b, c, d, e, f, g, hh;
    int i, j;
    for (i = 0; i < 16; i++) {
        u64 v = 0;
        for (j = 0; j < 8; j++)
            v = (v << 8) | p[8 * i + j];
        w[i] = v;
    }
    for (i = 16; i < 80; i++) {
        u64 s0 = R64(w[i - 15], 1) ^
                 R64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        u64 s1 = R64(w[i - 2], 19) ^
                 R64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = h[0]; b = h[1]; c = h[2]; d = h[3];
    e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (i = 0; i < 80; i++) {
        u64 S1 = R64(e, 14) ^ R64(e, 18) ^ R64(e, 41);
        u64 ch = (e & f) ^ (~e & g);
        u64 t1 = hh + S1 + ch + SRI_K512[i] + w[i];
        u64 S0 = R64(a, 28) ^ R64(a, 34) ^ R64(a, 39);
        u64 mj = (a & b) ^ (a & c) ^ (b & c);
        u64 t2 = S0 + mj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}
/* alg 384 or 512; returns digest length */
static int sha512fam(int alg, const u8 *p, int len,
                     u8 out[64])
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
    u64 h[8];
    u8 tail[256];
    int full = len & ~127, rem = len - full, i, tl;
    int outlen = alg == 384 ? 48 : 64;
    u64 bits = (u64)len * 8;
    for (i = 0; i < 8; i++)
        h[i] = alg == 384 ? iv384[i] : iv512[i];
    for (i = 0; i < full; i += 128)
        sha512_block(h, p + i);
    for (i = 0; i < rem; i++) tail[i] = p[full + i];
    tail[rem] = 0x80;
    tl = rem < 112 ? 128 : 256;
    for (i = rem + 1; i < tl - 16; i++) tail[i] = 0;
    for (i = 0; i < 8; i++)
        tail[tl - 16 + i] = 0;
    for (i = 0; i < 8; i++)
        tail[tl - 8 + i] =
            (u8)(bits >> (56 - 8 * i));
    sha512_block(h, tail);
    if (tl == 256) sha512_block(h, tail + 128);
    for (i = 0; i < outlen; i++)
        out[i] =
            (u8)(h[i / 8] >> (56 - 8 * (i % 8)));
    return outlen;
}
static void b64_encode(const u8 *in, int len,
                       char *out, int cap)
{
    static const char t[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "abcdefghijklmnopqrstuvwxyz0123456789+/";
    int i = 0, n = 0;
    while (i + 3 <= len && n + 4 < cap) {
        u32 v = ((u32)in[i] << 16) |
                ((u32)in[i + 1] << 8) | in[i + 2];
        out[n++] = t[(v >> 18) & 63];
        out[n++] = t[(v >> 12) & 63];
        out[n++] = t[(v >> 6) & 63];
        out[n++] = t[v & 63];
        i += 3;
    }
    if (i < len && n + 4 < cap) {
        u32 v = (u32)in[i] << 16;
        out[n++] = t[(v >> 18) & 63];
        if (i + 1 < len) {
            v |= (u32)in[i + 1] << 8;
            out[n++] = t[(v >> 12) & 63];
            out[n++] = t[(v >> 6) & 63];
            out[n++] = '=';
        } else {
            out[n++] = t[(v >> 12) & 63];
            out[n++] = '=';
            out[n++] = '=';
        }
    }
    out[n] = 0;
}
/* padding-insensitive base64 equality: token hash
 * text [s, s+len) against the canonical encoding */
static int b64_eq(const char *s, int len,
                  const char *canon)
{
    int i = 0, j = 0;
    while (i < len && canon[j]) {
        if (s[i] == '=') { i++; continue; }
        if (canon[j] == '=') { j++; continue; }
        if (s[i] != canon[j]) return 0;
        i++;
        j++;
    }
    while (i < len && s[i] == '=') i++;
    while (canon[j] == '=') j++;
    return i >= len && canon[j] == 0;
}
static int b64_char(char c)
{
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '+' || c == '/' || c == '=';
}

/* ---------- integrity metadata ---------- */
struct sri_token {
    int alg;            /* 256 / 384 / 512 */
    const char *hash;   /* into the attribute text */
    int hlen;
};
#define SRI_MAXTOKENS 16
/* Parse whitespace-separated alg-base64[?options]
 * tokens.  Unknown algorithms and malformed tokens
 * are dropped (the spec parse); returns the token
 * count kept. */
static int sri_parse(const char *meta,
                     struct sri_token *tok, int cap)
{
    int n = 0;
    const char *p = meta;
    if (!meta) return 0;
    while (*p && n < cap) {
        const char *start, *dash, *q, *hash;
        int alg = 0, ok = 1, i;
        while (*p && is_ws(*p)) p++;
        if (!*p) break;
        start = p;
        while (*p && !is_ws(*p)) p++;
        dash = 0;
        for (q = start; q < p; q++)
            if (*q == '-') { dash = q; break; }
        if (!dash || dash == start) continue;
        if ((int)(dash - start) == 6 &&
            ci_prefix_n(start, "sha256", 6))
            alg = 256;
        else if ((int)(dash - start) == 6 &&
                 ci_prefix_n(start, "sha384", 6))
            alg = 384;
        else if ((int)(dash - start) == 6 &&
                 ci_prefix_n(start, "sha512", 6))
            alg = 512;
        else
            continue;
        hash = dash + 1;
        q = hash;
        while (q < p && *q != '?') q++;
        if (q == hash) continue;
        for (i = 0; i < (int)(q - hash); i++)
            if (!b64_char(hash[i])) ok = 0;
        if (!ok) continue;
        tok[n].alg = alg;
        tok[n].hash = hash;
        tok[n].hlen = (int)(q - hash);
        n++;
    }
    return n;
}
/* response header lookup: value of the first header
 * named `name`, trimmed, into out; 1 when found.
 * hdrs is the raw header block (status line first). */
static int hdr_value(const char *hdrs, int hlen,
                     const char *name, char *out,
                     int cap)
{
    int nl = (int)strlen(name), i = 0;
    out[0] = 0;
    if (!hdrs || hlen <= 0) return 0;
    while (i < hlen) {
        int ls = i, le;
        while (i < hlen && hdrs[i] != '\n') i++;
        le = i;
        if (i < hlen) i++;
        while (le > ls &&
               (hdrs[le - 1] == '\r' ||
                hdrs[le - 1] == '\n'))
            le--;
        if (le - ls > nl && hdrs[ls + nl] == ':' &&
            ci_prefix_n(hdrs + ls, name, nl)) {
            int vs = ls + nl + 1, ve = le, k = 0;
            while (vs < ve &&
                   (hdrs[vs] == ' ' ||
                    hdrs[vs] == '\t'))
                vs++;
            while (ve > vs &&
                   (hdrs[ve - 1] == ' ' ||
                    hdrs[ve - 1] == '\t'))
                ve--;
            while (vs + k < ve && k < cap - 1) {
                out[k] = hdrs[vs + k];
                k++;
            }
            out[k] = 0;
            return 1;
        }
    }
    return 0;
}
static void sri_marker(const char *verdict,
                       const char *kind, int alg,
                       const char *reason,
                       const char *url)
{
    char buf[640];
    snprintf(buf, sizeof buf,
             "SRI %s kind=%s alg=sha%d reason=%s "
             "url=%s",
             verdict, kind, alg, reason,
             url ? url : "");
    js_host_marker(buf);
}
int sri_check(const char *kind, const char *initiator,
              const char *final_url,
              const char *integrity, int cors_mode,
              const char *hdrs, int hlen,
              const unsigned char *body, int len)
{
    struct sri_token tok[SRI_MAXTOKENS];
    int ntok = sri_parse(integrity, tok,
                         SRI_MAXTOKENS);
    int cross = !sri_same_origin(initiator,
                                 final_url);
    int strongest = 0, i;
    if (cross && cors_mode != SRI_CORS_ABSENT) {
        /* CORS mode: the response must pass CORS
         * whether or not integrity is present */
        char acao[320], acc[64], origin[320];
        int ok = 0;
        sri_origin(initiator, origin,
                   (int)sizeof origin);
        if (hdr_value(hdrs, hlen,
                      "Access-Control-Allow-Origin",
                      acao, (int)sizeof acao)) {
            if (cors_mode == SRI_CORS_CREDS) {
                if (strcmp(acao, origin) == 0 &&
                    hdr_value(
                        hdrs, hlen,
                        "Access-Control-Allow-"
                        "Credentials",
                        acc, (int)sizeof acc) &&
                    ci_eq(acc, "true"))
                    ok = 1;
            } else if (strcmp(acao, "*") == 0 ||
                       strcmp(acao, origin) == 0) {
                ok = 1;
            }
        }
        if (!ok) {
            sri_marker("blocked", kind,
                       ntok ? tok[0].alg : 0, "cors",
                       final_url);
            return 0;
        }
    }
    if (!ntok) return 1; /* no valid metadata */
    if (cross && cors_mode == SRI_CORS_ABSENT) {
        /* opaque response: integrity cannot pass */
        sri_marker("blocked", kind, tok[0].alg,
                   "opaque", final_url);
        return 0;
    }
    for (i = 0; i < ntok; i++)
        if (tok[i].alg > strongest)
            strongest = tok[i].alg;
    {
        u8 digest[64];
        char canon[96];
        int dlen;
        if (strongest == 256) {
            sha256(body, len, digest);
            dlen = 32;
        } else {
            dlen = sha512fam(strongest, body, len,
                             digest);
        }
        b64_encode(digest, dlen, canon,
                   (int)sizeof canon);
        for (i = 0; i < ntok; i++) {
            if (tok[i].alg != strongest) continue;
            if (b64_eq(tok[i].hash, tok[i].hlen,
                       canon)) {
                sri_marker("ok", kind, strongest,
                           "match", final_url);
                return 1;
            }
        }
    }
    sri_marker("blocked", kind, strongest,
               "mismatch", final_url);
    return 0;
}

/* ---------- element load/error event queue ---------- */
#define SRI_EV_MAX 32
static struct {
    int node;
    int is_error;
} g_sri_ev[SRI_EV_MAX];
static int g_sri_ev_n;
void sri_queue_event(int node, int is_error)
{
    if (node < 0) return;
    if (g_sri_ev_n >= SRI_EV_MAX) return;
    g_sri_ev[g_sri_ev_n].node = node;
    g_sri_ev[g_sri_ev_n].is_error = is_error ? 1 : 0;
    g_sri_ev_n++;
}
int sri_pending_events(void)
{
    return g_sri_ev_n;
}
void sri_clear_events(void)
{
    g_sri_ev_n = 0;
}
void sri_dispatch_events(void)
{
    int i, n = g_sri_ev_n;
    g_sri_ev_n = 0;
    for (i = 0; i < n; i++)
        js_dom_resource_event(
            g_sri_ev[i].node,
            g_sri_ev[i].is_error ? "error" : "load");
}

/* ---------- Client Hints ---------- */
enum {
    CH_ARCH = 1, CH_BITNESS = 2, CH_FORM = 4,
    CH_FVL = 8, CH_MODEL = 16, CH_PLATVER = 32,
    CH_WOW64 = 64, CH_FULLVER = 128
};
static const struct {
    const char *accept_name; /* in Accept-CH */
    const char *header;      /* request header */
    const char *value;
    int bit;
} CH_HIGH[] = {
    { "sec-ch-ua-arch", "Sec-CH-UA-Arch",
      "\"arm\"", CH_ARCH },
    { "sec-ch-ua-bitness", "Sec-CH-UA-Bitness",
      "\"64\"", CH_BITNESS },
    { "sec-ch-ua-form-factors",
      "Sec-CH-UA-Form-Factors", "\"Mobile\"",
      CH_FORM },
    { "sec-ch-ua-full-version-list",
      "Sec-CH-UA-Full-Version-List",
      "\"AlexBrowser\";v=\"1.0.0.0\"", CH_FVL },
    { "sec-ch-ua-model", "Sec-CH-UA-Model",
      "\"\"", CH_MODEL },
    { "sec-ch-ua-platform-version",
      "Sec-CH-UA-Platform-Version", "\"1.0.0\"",
      CH_PLATVER },
    { "sec-ch-ua-wow64", "Sec-CH-UA-WoW64",
      "?0", CH_WOW64 },
    { "sec-ch-ua-full-version",
      "Sec-CH-UA-Full-Version", "\"1.0.0.0\"",
      CH_FULLVER },
};
#define CH_NHIGH 8
#define CH_CACHE_MAX 16
static struct {
    char origin[320];
    int mask;
} g_ch_cache[CH_CACHE_MAX];
static int g_ch_cache_n;
static int ch_mask_for(const char *url)
{
    char origin[320];
    int i;
    sri_origin(url, origin, (int)sizeof origin);
    for (i = 0; i < g_ch_cache_n; i++)
        if (strcmp(g_ch_cache[i].origin, origin) == 0)
            return g_ch_cache[i].mask;
    return 0;
}
static void ch_store(const char *url, int mask)
{
    char origin[320];
    int i;
    if (!mask) return;
    sri_origin(url, origin, (int)sizeof origin);
    for (i = 0; i < g_ch_cache_n; i++) {
        if (strcmp(g_ch_cache[i].origin, origin) == 0) {
            g_ch_cache[i].mask |= mask;
            return;
        }
    }
    if (g_ch_cache_n >= CH_CACHE_MAX) return;
    scopy(g_ch_cache[g_ch_cache_n].origin, origin,
          (int)sizeof g_ch_cache[0].origin);
    g_ch_cache[g_ch_cache_n].mask = mask;
    g_ch_cache_n++;
}
/* one Accept-CH / Critical-CH header value: comma-
 * separated hint names, possibly quoted */
static int ch_parse_accept(const char *value)
{
    int mask = 0;
    const char *p = value;
    while (*p) {
        const char *s;
        int len, i;
        while (*p == ' ' || *p == '\t' || *p == ',' ||
               *p == '"')
            p++;
        s = p;
        while (*p && *p != ',' && *p != ' ' &&
               *p != '\t' && *p != '"')
            p++;
        len = (int)(p - s);
        if (!len) continue;
        for (i = 0; i < CH_NHIGH; i++) {
            const char *nm = CH_HIGH[i].accept_name;
            if ((int)strlen(nm) == len &&
                ci_prefix_n(s, nm, len))
                mask |= CH_HIGH[i].bit;
        }
    }
    return mask;
}
void ch_observe(const char *url, const char *hdrs,
                int hlen)
{
    char value[1024];
    int mask = 0;
    if (!url || !sri_trustworthy(url)) return;
    if (hdr_value(hdrs, hlen, "Accept-CH", value,
                  (int)sizeof value))
        mask |= ch_parse_accept(value);
    if (hdr_value(hdrs, hlen, "Critical-CH", value,
                  (int)sizeof value))
        mask |= ch_parse_accept(value);
    if (mask) {
        char buf[480], origin[320];
        ch_store(url, mask);
        sri_origin(url, origin, (int)sizeof origin);
        snprintf(buf, sizeof buf,
                 "CH accept origin=%s mask=%d", origin,
                 mask);
        js_host_marker(buf);
    }
}
int ch_headers(const char *target,
               const char *initiator, int nav_ui,
               char *out, int cap)
{
    int n = 0, mask, i;
    if (cap > 0) out[0] = 0;
    if (!target || !sri_trustworthy(target))
        return 0;
    n += snprintf(out + n, (size_t)(cap - n),
                  "Sec-CH-UA: \"AlexBrowser\";v=\"1\"\r\n"
                  "Sec-CH-UA-Mobile: ?1\r\n"
                  "Sec-CH-UA-Platform: "
                  "\"AlexPhoneOS\"\r\n");
    mask = ch_mask_for(target);
    /* high entropy is first-party only in this
     * subset: a browser-UI navigation, or an
     * initiator same-origin with the target */
    if (mask && !nav_ui &&
        !sri_same_origin(initiator, target))
        mask = 0;
    for (i = 0; i < CH_NHIGH && n < cap; i++) {
        if (!(mask & CH_HIGH[i].bit)) continue;
        n += snprintf(out + n, (size_t)(cap - n),
                      "%s: %s\r\n", CH_HIGH[i].header,
                      CH_HIGH[i].value);
    }
    if (n >= cap) n = cap - 1;
    out[n] = 0;
    return n;
}

#ifndef SRI_NO_JS
/* ---------- navigator.userAgentData ---------- */
static JSValue uadata_brands(JSContext *ctx,
                             int full)
{
    JSValue arr = JS_NewArray(ctx);
    JSValue b = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, b, "brand",
                      JS_NewString(ctx,
                                   "AlexBrowser"));
    JS_SetPropertyStr(
        ctx, b, "version",
        JS_NewString(ctx, full ? "1.0.0.0" : "1"));
    JS_SetPropertyUint32(ctx, arr, 0, b);
    return arr;
}
static JSValue uadata_low(JSContext *ctx)
{
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "brands",
                      uadata_brands(ctx, 0));
    JS_SetPropertyStr(ctx, o, "mobile",
                      JS_NewBool(ctx, 1));
    JS_SetPropertyStr(ctx, o, "platform",
                      JS_NewString(ctx,
                                   "AlexPhoneOS"));
    return o;
}
static JSValue js_uadata_tojson(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return uadata_low(ctx);
}
static JSValue js_uadata_high(JSContext *ctx,
                              JSValueConst this_val,
                              int argc,
                              JSValueConst *argv)
{
    JSValue o, prom, funcs[2];
    int i;
    (void)this_val;
    o = uadata_low(ctx);
    if (argc >= 1 && JS_IsArray(ctx, argv[0])) {
        JSValue lenv = JS_GetPropertyStr(
            ctx, argv[0], "length");
        int32_t len = 0;
        JS_ToInt32(ctx, &len, lenv);
        JS_FreeValue(ctx, lenv);
        for (i = 0; i < len && i < 32; i++) {
            JSValue hv = JS_GetPropertyUint32(
                ctx, argv[0], (uint32_t)i);
            const char *hint = JS_ToCString(ctx, hv);
            if (hint) {
                if (strcmp(hint, "architecture") == 0)
                    JS_SetPropertyStr(
                        ctx, o, "architecture",
                        JS_NewString(ctx, "arm"));
                else if (strcmp(hint, "bitness") == 0)
                    JS_SetPropertyStr(
                        ctx, o, "bitness",
                        JS_NewString(ctx, "64"));
                else if (strcmp(hint,
                                "formFactors") == 0) {
                    JSValue a = JS_NewArray(ctx);
                    JS_SetPropertyUint32(
                        ctx, a, 0,
                        JS_NewString(ctx, "Mobile"));
                    JS_SetPropertyStr(ctx, o,
                                      "formFactors", a);
                } else if (strcmp(
                               hint,
                               "fullVersionList") == 0)
                    JS_SetPropertyStr(
                        ctx, o, "fullVersionList",
                        uadata_brands(ctx, 1));
                else if (strcmp(hint, "model") == 0)
                    JS_SetPropertyStr(
                        ctx, o, "model",
                        JS_NewString(ctx, ""));
                else if (strcmp(hint,
                                "platformVersion") == 0)
                    JS_SetPropertyStr(
                        ctx, o, "platformVersion",
                        JS_NewString(ctx, "1.0.0"));
                else if (strcmp(hint,
                                "uaFullVersion") == 0)
                    JS_SetPropertyStr(
                        ctx, o, "uaFullVersion",
                        JS_NewString(ctx, "1.0.0.0"));
                else if (strcmp(hint, "wow64") == 0)
                    JS_SetPropertyStr(
                        ctx, o, "wow64",
                        JS_NewBool(ctx, 0));
                /* unknown hints are ignored */
                JS_FreeCString(ctx, hint);
            }
            JS_FreeValue(ctx, hv);
        }
    }
    prom = JS_NewPromiseCapability(ctx, funcs);
    {
        JSValue r = JS_Call(ctx, funcs[0],
                            JS_UNDEFINED, 1, &o);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, funcs[0]);
    JS_FreeValue(ctx, funcs[1]);
    JS_FreeValue(ctx, o);
    return prom;
}
void sri_install_uadata(JSContext *ctx, JSValue nav,
                        const char *url)
{
    JSValue o;
    if (!url || !sri_trustworthy(url)) return;
    o = uadata_low(ctx);
    JS_SetPropertyStr(
        ctx, o, "getHighEntropyValues",
        JS_NewCFunction(ctx, js_uadata_high,
                        "getHighEntropyValues", 1));
    JS_SetPropertyStr(
        ctx, o, "toJSON",
        JS_NewCFunction(ctx, js_uadata_tojson,
                        "toJSON", 0));
    JS_SetPropertyStr(ctx, nav, "userAgentData", o);
}
#endif /* SRI_NO_JS */
