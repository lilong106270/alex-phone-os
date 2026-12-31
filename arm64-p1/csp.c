/* csp.c - CSP-S1: Content Security Policy subset.
 *
 * Compiled in the BUILD_UI float group (QuickJS cluster).
 *
 * Delivery: Content-Security-Policy and
 * Content-Security-Policy-Report-Only response headers
 * (installed by ui.c before web_parse, so an inline
 * <style> meets the policy as it enters the cascade)
 * plus <meta http-equiv="Content-Security-Policy">
 * (installed by the parser as it is met; report-only,
 * frame-ancestors and report-uri in meta are ignored,
 * the spec rule).  Several policies may be in force at
 * once; every enforcing policy must allow a load.
 *
 * Directives: default/script/style/img/connect/font/
 * media/frame/child/worker/object-src, base-uri,
 * form-action, frame-ancestors, report-uri.  Fallback
 * chains follow CSP3 (worker -> child -> script ->
 * default, frame -> child -> default, the rest ->
 * default; base-uri / form-action / frame-ancestors
 * have no fallback).  Source expressions: 'none',
 * 'self', 'unsafe-inline', 'unsafe-eval', 'nonce-...',
 * 'sha256-...' (sha384/sha512 parse but never match,
 * stated), scheme sources (https:, data:, blob:, ws:),
 * host sources with optional scheme / *. wildcard /
 * port / path prefix, and bare *.  When a nonce or
 * hash source is present 'unsafe-inline' is ignored
 * for inline script/style (CSP3).  'strict-dynamic'
 * parses but is not modelled (host sources still
 * apply, stated).  'unsafe-hashes' is not modelled.
 *
 * Enforcement hooks (ui.c / jsrun.c / iframe.c /
 * worker.c): external + inline script, external +
 * inline style and style attributes, images, media,
 * fetch/XHR/WebSocket (connect-src), worker and
 * service-worker scripts (worker-src), iframe loads
 * (frame-src), the child document's frame-ancestors,
 * <base href> (base-uri), form submission
 * (form-action), eval()/Function() ('unsafe-eval'),
 * @font-face src URLs (font-src; no webfont is ever
 * loaded - the check records the would-be load).
 * Inline event-handler attributes and javascript:
 * URLs are not gated (stated).
 *
 * A violation records a serial marker, queues a
 * securitypolicyviolation event for the document
 * (dispatched from the tick, so listeners registered
 * by an allowed script still see violations that
 * happened during the parse), and POSTs a
 * {"csp-report":{...}} body to the policy's
 * report-uri when one is named (cap 16 reports per
 * page, synchronous host fetch, stated).
 * SecurityPolicyViolationEvent carries the standard
 * fields subset (blockedURI is "inline"/"eval" for
 * those kinds, sample is the first 40 chars).
 *
 * Caps (stated): 4 policies, policy text 1024 chars,
 * per-directive source list 384 chars, 32 queued
 * violations.  Per-page state lives in g_csp, which
 * joins the TAB-S2 live-page blob via csp_live_table.
 * The iframe child-document scratch policy is not in
 * the blob (a kept background page re-runs frame
 * loads on restore, stated).
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "quickjs.h"
#include "csp.h"
#include "fetchmeta.h" /* FETCHMETA-S1 */

typedef unsigned long long u64;
extern void js_host_marker(const char *text);
extern int sw_host_resolve(const char *base,
                           const char *ref, char *out,
                           int cap);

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
static int ci_prefix(const char *s, const char *pre)
{
    while (*pre) {
        char x = *s++, y = *pre++;
        if (!x) return 0;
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

/* ---------- SHA-256 (own copy; hash sources) ---------- */
typedef uint32_t u32;
static const u32 sha_k[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,
    0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
    0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,
    0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,
    0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
    0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,
    0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,
    0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
    0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};
#define ROR(x,n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha256_block(u32 h[8], const unsigned char *p)
{
    u32 w[64];
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((u32)p[i*4] << 24) | ((u32)p[i*4+1] << 16) |
               ((u32)p[i*4+2] << 8) | (u32)p[i*4+3];
    for (i = 16; i < 64; i++) {
        u32 s0 = ROR(w[i-15],7) ^ ROR(w[i-15],18) ^
                 (w[i-15] >> 3);
        u32 s1 = ROR(w[i-2],17) ^ ROR(w[i-2],19) ^
                 (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    {
        u32 a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],
            g=h[6],hh=h[7];
        for (i = 0; i < 64; i++) {
            u32 S1 = ROR(e,6) ^ ROR(e,11) ^ ROR(e,25);
            u32 ch = (e & f) ^ (~e & g);
            u32 t1 = hh + S1 + ch + sha_k[i] + w[i];
            u32 S0 = ROR(a,2) ^ ROR(a,13) ^ ROR(a,22);
            u32 mj = (a & b) ^ (a & c) ^ (b & c);
            u32 t2 = S0 + mj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a;
            a=t1+t2;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d;
        h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
    }
}
static void sha256(const unsigned char *p, int len,
                   unsigned char out[32])
{
    u32 h[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,
                 0xa54ff53a,0x510e527f,0x9b05688c,
                 0x1f83d9ab,0x5be0cd19 };
    unsigned char tail[128];
    int off = 0, tl;
    u64 bits = (u64)len * 8;
    while (off + 64 <= len) {
        sha256_block(h, p + off);
        off += 64;
    }
    tl = len - off;
    memcpy(tail, p + off, (size_t)tl);
    tail[tl++] = 0x80;
    if (tl > 56) {
        while (tl < 64) tail[tl++] = 0;
        sha256_block(h, tail);
        tl = 0;
    }
    while (tl < 56) tail[tl++] = 0;
    {
        int i;
        for (i = 0; i < 8; i++)
            tail[56 + i] =
                (unsigned char)(bits >> (56 - i * 8));
    }
    sha256_block(h, tail);
    {
        int i;
        for (i = 0; i < 8; i++) {
            out[i*4] = (unsigned char)(h[i] >> 24);
            out[i*4+1] = (unsigned char)(h[i] >> 16);
            out[i*4+2] = (unsigned char)(h[i] >> 8);
            out[i*4+3] = (unsigned char)h[i];
        }
    }
}
static void b64_encode(const unsigned char *in, int len,
                       char *out, int cap)
{
    static const char *T =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "abcdefghijklmnopqrstuvwxyz0123456789+/";
    int i, o = 0;
    for (i = 0; i < len; i += 3) {
        int n = len - i < 3 ? len - i : 3;
        u32 v = (u32)in[i] << 16;
        if (n > 1) v |= (u32)in[i+1] << 8;
        if (n > 2) v |= in[i+2];
        if (o + 5 > cap) break;
        out[o++] = T[(v >> 18) & 63];
        out[o++] = T[(v >> 12) & 63];
        out[o++] = n > 1 ? T[(v >> 6) & 63] : '=';
        out[o++] = n > 2 ? T[v & 63] : '=';
    }
    out[o] = 0;
}

/* ---------- URL parts ---------- */
struct url_parts {
    char scheme[16];
    char host[128];
    int port;          /* -1 = none stated */
    char path[256];
    int opaque;        /* data:/blob:/about: etc */
};
static int default_port(const char *scheme)
{
    if (ci_eq(scheme, "http") || ci_eq(scheme, "ws"))
        return 80;
    if (ci_eq(scheme, "https") || ci_eq(scheme, "wss"))
        return 443;
    return -1;
}
static void url_parse(const char *url,
                      struct url_parts *u)
{
    const char *p = url, *colon, *auth, *end;
    int i, n;
    memset(u, 0, sizeof *u);
    u->port = -1;
    scopy(u->path, "/", (int)sizeof u->path);
    if (!url || !url[0]) {
        u->opaque = 1;
        return;
    }
    colon = strchr(url, ':');
    if (!colon || colon == url) {
        u->opaque = 1;
        return;
    }
    n = (int)(colon - url);
    if (n >= (int)sizeof u->scheme)
        n = (int)sizeof u->scheme - 1;
    for (i = 0; i < n; i++) {
        char c = url[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        u->scheme[i] = c;
    }
    u->scheme[n] = 0;
    p = colon + 1;
    if (!(p[0] == '/' && p[1] == '/')) {
        u->opaque = 1;
        scopy(u->path, p, (int)sizeof u->path);
        return;
    }
    auth = p + 2;
    end = auth;
    while (*end && *end != '/' && *end != '?' &&
           *end != '#')
        end++;
    /* strip userinfo */
    {
        const char *at = 0, *q;
        for (q = auth; q < end; q++)
            if (*q == '@') at = q;
        if (at) auth = at + 1;
    }
    /* host[:port], IPv6 literal in brackets */
    if (auth < end && *auth == '[') {
        const char *rb = auth;
        while (rb < end && *rb != ']') rb++;
        n = (int)(rb - auth + 1);
        if (n >= (int)sizeof u->host)
            n = (int)sizeof u->host - 1;
        for (i = 0; i < n; i++) {
            char c = auth[i];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            u->host[i] = c;
        }
        u->host[n] = 0;
        if (rb + 1 < end && rb[1] == ':')
            u->port = atoi(rb + 2);
    } else {
        const char *pc = 0, *q;
        for (q = auth; q < end; q++)
            if (*q == ':') pc = q;
        n = (int)((pc ? pc : end) - auth);
        if (n >= (int)sizeof u->host)
            n = (int)sizeof u->host - 1;
        for (i = 0; i < n; i++) {
            char c = auth[i];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            u->host[i] = c;
        }
        u->host[n] = 0;
        if (pc && pc + 1 < end)
            u->port = atoi(pc + 1);
    }
    if (*end == '/') {
        const char *pe = end;
        while (*pe && *pe != '?' && *pe != '#') pe++;
        n = (int)(pe - end);
        if (n >= (int)sizeof u->path)
            n = (int)sizeof u->path - 1;
        memcpy(u->path, end, (size_t)n);
        u->path[n] = 0;
    }
}
static int eff_port(const struct url_parts *u)
{
    return u->port >= 0 ? u->port
                        : default_port(u->scheme);
}

/* ---------- policies ---------- */
#define CSP_MAX_POLICIES 4
#define CSP_SRC_CAP 384
#define CSP_POL_CAP 1024
struct csp_policy {
    int report_only;
    char text[CSP_POL_CAP];
    char report_uri[256];
    char src[CSPD_N][CSP_SRC_CAP];
    unsigned char present[CSPD_N];
};
static const char *const csp_dir_names[CSPD_N] = {
    "default-src", "script-src", "style-src", "img-src",
    "connect-src", "font-src", "media-src", "frame-src",
    "child-src", "worker-src", "object-src", "base-uri",
    "form-action", "frame-ancestors",
    "require-trusted-types-for", "trusted-types"
};
static int dir_of_name(const char *name)
{
    int i;
    /* element-specific aliases fold onto the base
       directive (stated subset) */
    if (ci_eq(name, "script-src-elem") ||
        ci_eq(name, "script-src-attr"))
        return CSPD_SCRIPT;
    if (ci_eq(name, "style-src-elem") ||
        ci_eq(name, "style-src-attr"))
        return CSPD_STYLE;
    for (i = 0; i < CSPD_N; i++)
        if (ci_eq(name, csp_dir_names[i]))
            return i;
    return -1;
}
/* fallback chain, -1 terminated */
static const signed char csp_fallback[CSPD_N][4] = {
    { -1, -1, -1, -1 },                       /* default */
    { CSPD_DEFAULT, -1, -1, -1 },             /* script */
    { CSPD_DEFAULT, -1, -1, -1 },             /* style */
    { CSPD_DEFAULT, -1, -1, -1 },             /* img */
    { CSPD_DEFAULT, -1, -1, -1 },             /* connect */
    { CSPD_DEFAULT, -1, -1, -1 },             /* font */
    { CSPD_DEFAULT, -1, -1, -1 },             /* media */
    { CSPD_CHILD, CSPD_DEFAULT, -1, -1 },     /* frame */
    { CSPD_DEFAULT, -1, -1, -1 },             /* child */
    { CSPD_CHILD, CSPD_SCRIPT, CSPD_DEFAULT, -1 },
    { CSPD_DEFAULT, -1, -1, -1 },             /* object */
    { -1, -1, -1, -1 },                       /* base-uri */
    { -1, -1, -1, -1 },                       /* form */
    { -1, -1, -1, -1 },                       /* ancestors */
    { -1, -1, -1, -1 },                       /* require-tt */
    { -1, -1, -1, -1 }                        /* trusted-types */
};
/* effective source list for dir in one policy; returns
   the directive that supplied it, or -1 (no rule) */
static int eff_src(const struct csp_policy *pol, int dir,
                   const char **src_out)
{
    int i;
    if (pol->present[dir]) {
        *src_out = pol->src[dir];
        return dir;
    }
    for (i = 0; i < 4; i++) {
        int f = csp_fallback[dir][i];
        if (f < 0) break;
        if (pol->present[f]) {
            *src_out = pol->src[f];
            return f;
        }
    }
    return -1;
}

static void policy_parse(struct csp_policy *pol,
                         const char *text, int report_only,
                         int from_meta)
{
    const char *p = text;
    memset(pol, 0, sizeof *pol);
    pol->report_only = report_only;
    scopy(pol->text, text, CSP_POL_CAP);
    while (*p) {
        char name[48];
        int nl = 0, dir;
        const char *vs, *ve;
        while (*p && (is_ws(*p) || *p == ';')) p++;
        if (!*p) break;
        while (*p && !is_ws(*p) && *p != ';') {
            if (nl < (int)sizeof name - 1)
                name[nl++] = *p;
            p++;
        }
        name[nl] = 0;
        while (*p && is_ws(*p)) p++;
        vs = p;
        while (*p && *p != ';') p++;
        ve = p;
        while (ve > vs && is_ws(ve[-1])) ve--;
        if (ci_eq(name, "report-uri")) {
            if (!from_meta && ve > vs) {
                int n = (int)(ve - vs);
                /* first URI only (stated) */
                int i = 0;
                while (i < n && !is_ws(vs[i])) i++;
                n = i;
                if (n >= (int)sizeof pol->report_uri)
                    n = (int)sizeof pol->report_uri - 1;
                memcpy(pol->report_uri, vs, (size_t)n);
                pol->report_uri[n] = 0;
            }
            continue;
        }
        dir = dir_of_name(name);
        if (dir < 0) continue;   /* unknown: ignored */
        if (from_meta && dir == CSPD_FRAME_ANCESTORS)
            continue;            /* spec: meta cannot */
        if (pol->present[dir]) continue; /* first wins */
        {
            int n = (int)(ve - vs);
            if (n >= CSP_SRC_CAP) n = CSP_SRC_CAP - 1;
            memcpy(pol->src[dir], vs, (size_t)n);
            pol->src[dir][n] = 0;
            pol->present[dir] = 1;
        }
    }
}

/* iterate whitespace-separated source tokens; cb
   returns nonzero to stop */
typedef int (*src_cb)(const char *tok, int len,
                      void *arg);
static int src_each(const char *src, src_cb cb, void *arg)
{
    const char *p = src;
    while (*p) {
        const char *s;
        while (*p && is_ws(*p)) p++;
        if (!*p) break;
        s = p;
        while (*p && !is_ws(*p)) p++;
        if (cb(s, (int)(p - s), arg))
            return 1;
    }
    return 0;
}
static int tok_eq(const char *tok, int len,
                  const char *word)
{
    int i;
    for (i = 0; i < len; i++) {
        char x = tok[i], y = word[i];
        if (!y) return 0;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
    }
    return word[len] == 0;
}
struct has_arg { const char *word; int found; };
static int has_cb(const char *tok, int len, void *arg)
{
    struct has_arg *a = arg;
    if (tok_eq(tok, len, a->word)) {
        a->found = 1;
        return 1;
    }
    return 0;
}
static int src_has(const char *src, const char *word)
{
    struct has_arg a;
    a.word = word;
    a.found = 0;
    src_each(src, has_cb, &a);
    return a.found;
}
struct prefix_arg { const char *pre; int found; };
static int prefix_cb(const char *tok, int len, void *arg)
{
    struct prefix_arg *a = arg;
    int pl = (int)strlen(a->pre);
    if (len > pl) {
        char buf[24];
        int n = pl < 23 ? pl : 23;
        memcpy(buf, tok, (size_t)n);
        buf[n] = 0;
        if (ci_eq(buf, a->pre)) {
            a->found = 1;
            return 1;
        }
    }
    return 0;
}
static int src_has_prefix(const char *src,
                          const char *pre)
{
    struct prefix_arg a;
    a.pre = pre;
    a.found = 0;
    src_each(src, prefix_cb, &a);
    return a.found;
}
static int src_count(const char *src)
{
    int n = 0;
    const char *p = src;
    while (*p) {
        while (*p && is_ws(*p)) p++;
        if (!*p) break;
        n++;
        while (*p && !is_ws(*p)) p++;
    }
    return n;
}

/* ---------- source matching ---------- */
struct match_arg {
    const struct url_parts *u;
    const struct url_parts *page;
    int found;
};
static int host_source_match(const char *tok, int len,
                             const struct url_parts *u,
                             const struct url_parts *page)
{
    /* [scheme://]host[:port][/path] | *.host | * */
    char buf[320];
    char *p, *slash, *colon;
    const char *scheme = 0, *host, *path = 0;
    int port = -1, n = len;
    if (n >= (int)sizeof buf) n = (int)sizeof buf - 1;
    memcpy(buf, tok, (size_t)n);
    buf[n] = 0;
    p = buf;
    {
        char *sep = strstr(p, "://");
        if (sep) {
            *sep = 0;
            scheme = p;
            p = sep + 3;
        }
    }
    slash = strchr(p, '/');
    if (slash) {
        *slash = 0;
        path = slash + 1;   /* path without leading / */
    }
    host = p;
    colon = strrchr(p, ':');
    if (colon && colon[1]) {
        /* port (or * for any port) */
        if (strcmp(colon + 1, "*") == 0)
            port = -2;
        else
            port = atoi(colon + 1);
        *colon = 0;
    }
    if (scheme) {
        if (!ci_eq(scheme, u->scheme)) {
            /* http source also matches https URL and
               ws matches wss (CSP upgrade rule) */
            int up = (ci_eq(scheme, "http") &&
                      ci_eq(u->scheme, "https")) ||
                     (ci_eq(scheme, "ws") &&
                      ci_eq(u->scheme, "wss"));
            if (!up) return 0;
        }
    } else {
        /* no scheme: URL scheme must match the page
           scheme (with the same upgrade allowance) */
        if (!ci_eq(page->scheme, u->scheme)) {
            int up = (ci_eq(page->scheme, "http") &&
                      ci_eq(u->scheme, "https")) ||
                     (ci_eq(page->scheme, "ws") &&
                      ci_eq(u->scheme, "wss"));
            if (!up) return 0;
        }
    }
    if (strcmp(host, "*") == 0) {
        /* any host */
    } else if (host[0] == '*' && host[1] == '.') {
        /* *.example.com matches subdomains only */
        const char *suffix = host + 1; /* .example.com */
        int hl = (int)strlen(u->host);
        int sl = (int)strlen(suffix);
        if (hl <= sl) return 0;
        if (!ci_eq(u->host + hl - sl, suffix))
            return 0;
    } else {
        if (!ci_eq(host, u->host)) return 0;
    }
    if (port == -1) {
        /* no port in source: URL must be on the
           default port for its scheme */
        if (eff_port(u) != default_port(u->scheme))
            return 0;
    } else if (port >= 0) {
        if (eff_port(u) != port) return 0;
    }
    if (path && path[0]) {
        /* path prefix match on /path */
        char want[300];
        int wl;
        snprintf(want, sizeof want, "/%s", path);
        wl = (int)strlen(want);
        if (strncmp(u->path, want, (size_t)wl) != 0)
            return 0;
        /* exact, or prefix ending at a / boundary,
           or source path itself ends with / */
        if (u->path[wl] && u->path[wl] != '/' &&
            want[wl - 1] != '/')
            return 0;
    }
    return 1;
}
static int match_cb(const char *tok, int len, void *arg)
{
    struct match_arg *a = arg;
    const struct url_parts *u = a->u;
    if (tok_eq(tok, len, "'none'") ||
        tok_eq(tok, len, "'unsafe-inline'") ||
        tok_eq(tok, len, "'unsafe-eval'") ||
        tok_eq(tok, len, "'unsafe-hashes'") ||
        tok_eq(tok, len, "'strict-dynamic'") ||
        tok_eq(tok, len, "'report-sample'"))
        return 0;
    if (len > 7 && tok[0] == '\'') {
        /* 'nonce-...' / 'sha256-...' never match a URL */
        return 0;
    }
    if (tok_eq(tok, len, "'self'")) {
        if (!u->opaque && u->host[0] &&
            ci_eq(u->scheme, a->page->scheme) &&
            ci_eq(u->host, a->page->host) &&
            eff_port(u) == eff_port(a->page)) {
            a->found = 1;
            return 1;
        }
        return 0;
    }
    if (len == 1 && tok[0] == '*') {
        /* * matches http/https/ws/wss only, never
           data:/blob:/filesystem: */
        if (!u->opaque &&
            (ci_eq(u->scheme, "http") ||
             ci_eq(u->scheme, "https") ||
             ci_eq(u->scheme, "ws") ||
             ci_eq(u->scheme, "wss"))) {
            a->found = 1;
            return 1;
        }
        return 0;
    }
    /* scheme source: token ends with ':' */
    if (len > 1 && tok[len - 1] == ':' &&
        !strchr(tok, '/')) {
        char sch[16];
        int n = len - 1;
        if (n >= (int)sizeof sch)
            n = (int)sizeof sch - 1;
        memcpy(sch, tok, (size_t)n);
        sch[n] = 0;
        if (ci_eq(sch, u->scheme) ||
            (ci_eq(sch, "http") &&
             ci_eq(u->scheme, "https")) ||
            (ci_eq(sch, "ws") &&
             ci_eq(u->scheme, "wss"))) {
            a->found = 1;
            return 1;
        }
        return 0;
    }
    if (u->opaque) return 0;
    if (host_source_match(tok, len, u, a->page)) {
        a->found = 1;
        return 1;
    }
    return 0;
}
static int src_allows_url(const char *src,
                          const struct url_parts *u,
                          const struct url_parts *page)
{
    struct match_arg a;
    if (src_count(src) == 1 && src_has(src, "'none'"))
        return 0;
    a.u = u;
    a.page = page;
    a.found = 0;
    src_each(src, match_cb, &a);
    return a.found;
}
/* inline script/style: unsafe-inline (ignored when a
   nonce/hash source is present), nonce, sha256 hash */
struct nonce_arg { const char *nonce; int found; };
static int nonce_cb(const char *tok, int len, void *arg)
{
    struct nonce_arg *a = arg;
    /* 'nonce-VALUE' */
    if (len > 8 && tok[0] == '\'' &&
        ci_prefix(tok + 1, "nonce-")) {
        int vl = len - 8;   /* strip 'nonce- and ' */
        if (tok[len - 1] == '\'' && a->nonce &&
            (int)strlen(a->nonce) == vl &&
            strncmp(tok + 7, a->nonce, (size_t)vl) == 0) {
            a->found = 1;
            return 1;
        }
    }
    return 0;
}
struct hash_arg { char want[64]; int found; };
static int hash_cb(const char *tok, int len, void *arg)
{
    struct hash_arg *a = arg;
    /* 'sha256-BASE64' (padding-insensitive) */
    if (len > 9 && tok[0] == '\'' &&
        ci_prefix(tok + 1, "sha256-")) {
        int vl = len - 9;
        char have[64];
        int hl;
        if (tok[len - 1] != '\'') return 0;
        if (vl >= (int)sizeof have)
            vl = (int)sizeof have - 1;
        memcpy(have, tok + 8, (size_t)vl);
        have[vl] = 0;
        hl = (int)strlen(have);
        while (hl > 0 && have[hl - 1] == '=')
            have[--hl] = 0;
        if (strcmp(have, a->want) == 0) {
            a->found = 1;
            return 1;
        }
    }
    return 0;
}
static int src_allows_inline(const char *src,
                             const char *nonce,
                             const char *text, int len)
{
    int has_nonce_src =
        src_has_prefix(src, "'nonce-");
    int has_hash_src =
        src_has_prefix(src, "'sha256-") ||
        src_has_prefix(src, "'sha384-") ||
        src_has_prefix(src, "'sha512-");
    if (nonce && nonce[0] && has_nonce_src) {
        struct nonce_arg a;
        a.nonce = nonce;
        a.found = 0;
        src_each(src, nonce_cb, &a);
        if (a.found) return 1;
    }
    if (text && has_hash_src) {
        unsigned char dig[32];
        struct hash_arg a;
        int wl;
        sha256((const unsigned char *)text, len, dig);
        b64_encode(dig, 32, a.want, (int)sizeof a.want);
        wl = (int)strlen(a.want);
        while (wl > 0 && a.want[wl - 1] == '=')
            a.want[--wl] = 0;
        a.found = 0;
        src_each(src, hash_cb, &a);
        if (a.found) return 1;
    }
    if (!has_nonce_src && !has_hash_src &&
        src_has(src, "'unsafe-inline'"))
        return 1;
    return 0;
}

static int src_allows_nonce(const char *src,
                            const char *nonce)
{
    struct nonce_arg a;
    if (!nonce || !nonce[0])
        return 0;
    a.nonce = nonce;
    a.found = 0;
    src_each(src, nonce_cb, &a);
    return a.found;
}

/* ---------- page state + violations ---------- */
#define CSP_MAX_VIOLATIONS 32
#define CSP_MAX_REPORTS 16
struct csp_violation {
    char directive[32];     /* effective directive */
    char blocked[320];      /* URI or inline/eval */
    char policy[CSP_POL_CAP];
    char report_uri[256];
    char sample[48];
    int report_only;
    int reported;
};
static struct {
    char page_url[512];
    struct url_parts page;
    struct csp_policy pol[CSP_MAX_POLICIES];
    int npol;
    struct csp_violation vio[CSP_MAX_VIOLATIONS];
    int nvio;        /* queued, not yet dispatched */
    int nreports;    /* reports already POSTed */
    int total_vio;   /* all violations this page */
    unsigned int dedupe[32]; /* blocked inline hashes */
    int ndedupe;
    /* JS surface state (rides the live blob with the
       rest of g_csp, the iframe_state pattern) */
    JSContext *js_ctx;
    JSValue ctor, proto, orig_eval, orig_func;
    int eval_wrapped;
} g_csp;
/* iframe child scratch policy (not in the live blob) */
static struct {
    char url[512];
    struct url_parts page;
    struct csp_policy pol;
    int active;
} g_csp_child;

static void record_violation(const struct csp_policy *pol,
                             int eff_dir,
                             const char *blocked,
                             const char *sample)
{
    char buf[640];
    g_csp.total_vio++;
    snprintf(buf, sizeof buf,
             "CSP %s directive=%s uri=%s",
             pol->report_only ? "report" : "blocked",
             csp_dir_names[eff_dir],
             blocked ? blocked : "");
    js_host_marker(buf);
    if (g_csp.nvio < CSP_MAX_VIOLATIONS) {
        struct csp_violation *v = &g_csp.vio[g_csp.nvio++];
        memset(v, 0, sizeof *v);
        scopy(v->directive, csp_dir_names[eff_dir],
              (int)sizeof v->directive);
        scopy(v->blocked, blocked,
              (int)sizeof v->blocked);
        scopy(v->policy, pol->text, CSP_POL_CAP);
        scopy(v->report_uri, pol->report_uri,
              (int)sizeof v->report_uri);
        if (sample) {
            int i = 0;
            while (sample[i] && i < 40 &&
                   i < (int)sizeof v->sample - 1) {
                char c = sample[i];
                v->sample[i] =
                    (c == '\n' || c == '\r' || c == '\t')
                        ? ' ' : c;
                i++;
            }
            v->sample[i] = 0;
        }
        v->report_only = pol->report_only;
    }
}

/* generic check over all page policies.
   kind: 0 = URL, 1 = inline, 2 = eval,
   3 = URL-or-nonce (external script/style element).
   record=0 probes without recording (dedupe path);
   *nvio_out counts policies that objected. */
static int csp_check2(int dir, int kind, const char *url,
                      const char *nonce, const char *text,
                      int len, int record, int *nvio_out)
{
    int i, allowed = 1, nvio = 0;
    struct url_parts u;
    if (nvio_out) *nvio_out = 0;
    if (g_csp.npol == 0) return 1;
    if (kind == 0 || kind == 3) url_parse(url, &u);
    for (i = 0; i < g_csp.npol; i++) {
        const struct csp_policy *pol = &g_csp.pol[i];
        const char *src;
        int eff = eff_src(pol, dir, &src);
        int ok;
        if (eff < 0) continue;
        if (kind == 0)
            ok = src_allows_url(src, &u, &g_csp.page);
        else if (kind == 3)
            ok = src_allows_url(src, &u, &g_csp.page) ||
                 src_allows_nonce(src, nonce);
        else if (kind == 1)
            ok = src_allows_inline(src, nonce, text, len);
        else
            ok = src_has(src, "'unsafe-eval'");
        if (!ok) {
            nvio++;
            if (record)
                record_violation(
                    pol, eff,
                    (kind == 0 || kind == 3)
                        ? url
                        : (kind == 1 ? "inline" : "eval"),
                    kind == 1 ? text : 0);
            if (!pol->report_only)
                allowed = 0;
        }
    }
    if (nvio_out) *nvio_out = nvio;
    return allowed;
}
static int csp_check(int dir, int kind, const char *url,
                     const char *nonce, const char *text,
                     int len)
{
    return csp_check2(dir, kind, url, nonce, text, len,
                      1, 0);
}
int csp_allow_url(int dir, const char *url)
{
    if (!url || !url[0]) return 1;
    return csp_check(dir, 0, url, 0, 0, 0);
}
int csp_allow_url_nonce(int dir, const char *url,
                        const char *nonce)
{
    if (!url || !url[0]) return 1;
    return csp_check(dir, 3, url, nonce, 0, 0);
}
int csp_allow_inline(int dir, const char *nonce,
                     const char *text, int len)
{
    return csp_check(dir, 1, 0, nonce, text, len);
}
int csp_allow_inline_dedupe(int dir, const char *nonce,
                            const char *text, int len)
{
    unsigned int h = 2166136261u;
    int i, nvio = 0, allowed;
    if (g_csp.npol == 0) return 1;
    allowed = csp_check2(dir, 1, 0, nonce, text, len,
                         0, &nvio);
    if (nvio == 0) return allowed;
    h = (h ^ (unsigned int)(dir + 1)) * 16777619u;
    if (nonce)
        for (i = 0; nonce[i]; i++)
            h = (h ^ (unsigned char)nonce[i]) *
                16777619u;
    if (text)
        for (i = 0; i < len; i++)
            h = (h ^ (unsigned char)text[i]) *
                16777619u;
    for (i = 0; i < g_csp.ndedupe; i++)
        if (g_csp.dedupe[i] == h)
            return allowed; /* already recorded once */
    if (g_csp.ndedupe < 32)
        g_csp.dedupe[g_csp.ndedupe++] = h;
    return csp_check(dir, 1, 0, nonce, text, len);
}
int csp_allow_url_dedupe(int dir, const char *url)
{
    unsigned int h = 2166136261u;
    int i, nvio = 0, allowed;
    if (!url || !url[0] || g_csp.npol == 0) return 1;
    allowed = csp_check2(dir, 0, url, 0, 0, 0, 0, &nvio);
    if (nvio == 0) return allowed;
    h = (h ^ (unsigned int)(dir + 101)) * 16777619u;
    for (i = 0; url[i]; i++)
        h = (h ^ (unsigned char)url[i]) * 16777619u;
    for (i = 0; i < g_csp.ndedupe; i++)
        if (g_csp.dedupe[i] == h)
            return allowed;
    if (g_csp.ndedupe < 32)
        g_csp.dedupe[g_csp.ndedupe++] = h;
    return csp_check(dir, 0, url, 0, 0, 0);
}
int csp_allow_eval(void)
{
    return csp_check(CSPD_SCRIPT, 2, 0, 0, 0, 0);
}
int csp_has_policy(void)
{
    return g_csp.npol > 0;
}

/* install every CSP header line in a raw header block */
static void install_headers(const char *hdrs, int hlen,
                            struct csp_policy *out,
                            int *nout, int max)
{
    int p = 0;
    if (!hdrs || hlen <= 0) return;
    while (p < hlen) {
        int ls = p, le = p;
        while (le < hlen && hdrs[le] != '\n') le++;
        /* line is [ls, le), strip CR */
        {
            int e = le;
            const char *val = 0;
            int report_only = 0, vlen = 0;
            if (e > ls && hdrs[e - 1] == '\r') e--;
            if (e - ls > 24 &&
                ci_prefix(hdrs + ls,
                          "content-security-policy:")) {
                val = hdrs + ls + 24;
                vlen = e - (ls + 24);
            } else if (e - ls > 36 &&
                       ci_prefix(
                           hdrs + ls,
                           "content-security-policy-"
                           "report-only:")) {
                val = hdrs + ls + 36;
                vlen = e - (ls + 36);
                report_only = 1;
            }
            if (val && *nout < max) {
                char text[CSP_POL_CAP];
                int n = vlen;
                while (n > 0 && is_ws(val[0])) {
                    val++;
                    n--;
                }
                if (n >= CSP_POL_CAP)
                    n = CSP_POL_CAP - 1;
                memcpy(text, val, (size_t)n);
                text[n] = 0;
                policy_parse(&out[*nout], text,
                             report_only, 0);
                (*nout)++;
            }
        }
        p = le + 1;
    }
}

void csp_page_begin(const char *url, const char *hdrs,
                    int hlen)
{
    char buf[160];
    memset(&g_csp, 0, sizeof g_csp);
    scopy(g_csp.page_url, url,
          (int)sizeof g_csp.page_url);
    url_parse(url, &g_csp.page);
    install_headers(hdrs, hlen, g_csp.pol, &g_csp.npol,
                    CSP_MAX_POLICIES);
    if (g_csp.npol > 0) {
        snprintf(buf, sizeof buf,
                 "CSP policy n=%d url=%s", g_csp.npol,
                 url ? url : "");
        js_host_marker(buf);
    }
}
void csp_add_meta(const char *content)
{
    if (!content || !content[0]) return;
    if (g_csp.npol >= CSP_MAX_POLICIES) return;
    policy_parse(&g_csp.pol[g_csp.npol], content, 0, 1);
    g_csp.npol++;
    js_host_marker("CSP meta policy installed");
}

/* frame-ancestors: the child's own header policy
   decides whether the embedding origin may frame it.
   No directive = allowed (X-Frame-Options is not
   modelled, stated). */
int csp_check_frame_ancestors(const char *hdrs, int hlen,
                              const char *child_url,
                              const char *parent_origin)
{
    struct csp_policy pols[CSP_MAX_POLICIES];
    int n = 0, i;
    struct url_parts parent, child;
    install_headers(hdrs, hlen, pols, &n,
                    CSP_MAX_POLICIES);
    if (n == 0) return 1;
    url_parse(parent_origin, &parent);
    url_parse(child_url, &child);
    for (i = 0; i < n; i++) {
        const char *src;
        if (!pols[i].present[CSPD_FRAME_ANCESTORS])
            continue;
        src = pols[i].src[CSPD_FRAME_ANCESTORS];
        /* 'self' is relative to the child origin */
        if (!src_allows_url(src, &parent, &child)) {
            record_violation(&pols[i],
                             CSPD_FRAME_ANCESTORS,
                             child_url, 0);
            if (!pols[i].report_only)
                return 0;
        }
    }
    return 1;
}

/* child-document own policy for script gating */
void csp_child_begin(const char *url, const char *hdrs,
                     int hlen)
{
    int n = 0;
    memset(&g_csp_child, 0, sizeof g_csp_child);
    scopy(g_csp_child.url, url,
          (int)sizeof g_csp_child.url);
    url_parse(url, &g_csp_child.page);
    install_headers(hdrs, hlen, &g_csp_child.pol, &n, 1);
    g_csp_child.active = n > 0;
}
int csp_child_allow_script(const char *url,
                           const char *nonce,
                           const char *text, int len)
{
    const char *src;
    int eff, ok;
    if (!g_csp_child.active) return 1;
    eff = eff_src(&g_csp_child.pol, CSPD_SCRIPT, &src);
    if (eff < 0) return 1;
    if (url) {
        struct url_parts u;
        url_parse(url, &u);
        ok = src_allows_url(src, &u, &g_csp_child.page) ||
             src_allows_nonce(src, nonce);
    } else {
        ok = src_allows_inline(src, nonce, text, len);
    }
    if (!ok) {
        record_violation(&g_csp_child.pol, eff,
                         url ? url : "inline",
                         url ? 0 : text);
        if (!g_csp_child.pol.report_only)
            return 0;
    }
    return 1;
}
void csp_child_end(void)
{
    g_csp_child.active = 0;
}

/* ---------- JS surface: event + reports ---------- */
extern void js_dispatch_document(JSContext *ctx,
                                 JSValue ev);
extern int sw_host_net_fetch(const char *url,
                             const char *method,
                             const char *hdrtext,
                             const char *body, int blen,
                             const char *ctype,
                             int *status, char *hdrs,
                             int hdrcap, int *hlen,
                             char **out_body, int *out_len,
                             char *final_url,
                             int final_cap);

static JSValue csp_event_ctor(JSContext *ctx,
                              JSValueConst this_val,
                              int argc,
                              JSValueConst *argv)
{
    JSValue o, init;
    (void)this_val;
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "type",
                      JS_NewString(
                          ctx,
                          "securitypolicyviolation"));
    JS_SetPropertyStr(ctx, o, "bubbles", JS_TRUE);
    JS_SetPropertyStr(ctx, o, "cancelable", JS_FALSE);
    JS_SetPropertyStr(ctx, o, "blockedURI",
                      JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, o, "violatedDirective",
                      JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, o, "effectiveDirective",
                      JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, o, "originalPolicy",
                      JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, o, "disposition",
                      JS_NewString(ctx, "enforce"));
    JS_SetPropertyStr(ctx, o, "documentURI",
                      JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, o, "referrer",
                      JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, o, "sourceFile",
                      JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, o, "sample",
                      JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, o, "statusCode",
                      JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, o, "lineNumber",
                      JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, o, "columnNumber",
                      JS_NewInt32(ctx, 0));
    if (argc > 1 && JS_IsObject(argv[1])) {
        static const char *const fields[] = {
            "blockedURI", "violatedDirective",
            "effectiveDirective", "originalPolicy",
            "disposition", "documentURI", "referrer",
            "sourceFile", "sample", "statusCode",
            "lineNumber", "columnNumber", 0
        };
        int i;
        init = argv[1];
        for (i = 0; fields[i]; i++) {
            JSValue v = JS_GetPropertyStr(ctx, init,
                                          fields[i]);
            if (!JS_IsUndefined(v))
                JS_SetPropertyStr(ctx, o, fields[i], v);
            else
                JS_FreeValue(ctx, v);
        }
    }
    if (!JS_IsUndefined(g_csp.proto))
        JS_SetPrototype(ctx, o, g_csp.proto);
    (void)argc;
    return o;
}

/* eval()/Function() gate: installed only on pages that
   carry a policy, so policy-free pages keep the native
   eval identity (direct-eval scope included). On a
   policy page the wrapper is an indirect eval - a
   stated subset deviation. Blocked: EvalError-shaped
   throw, the browser behaviour. */
static JSValue csp_eval_error(JSContext *ctx)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, "EvalError"));
    JS_SetPropertyStr(
        ctx, e, "message",
        JS_NewString(ctx,
                     "eval blocked by Content "
                     "Security Policy"));
    return JS_Throw(ctx, e);
}
static JSValue csp_eval_fn(JSContext *ctx,
                           JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    if (!csp_allow_eval())
        return csp_eval_error(ctx);
    return JS_Call(ctx, g_csp.orig_eval, this_val, argc,
                   argv);
}
static JSValue csp_function_fn(JSContext *ctx,
                               JSValueConst this_val,
                               int argc,
                               JSValueConst *argv)
{
    (void)this_val;
    if (!csp_allow_eval())
        return csp_eval_error(ctx);
    /* Function(...) and new Function(...) both land
       here; calling the native constructor as a
       function builds the same function object */
    return JS_Call(ctx, g_csp.orig_func, JS_UNDEFINED,
                   argc, argv);
}

void csp_install(JSContext *ctx, JSRuntime *rt,
                 JSValue glob, const char *url)
{
    (void)rt;
    (void)url;
    g_csp.js_ctx = ctx;
    g_csp.ctor = JS_NewCFunction2(
        ctx, csp_event_ctor, "SecurityPolicyViolationEvent",
        2, JS_CFUNC_constructor, 0);
    g_csp.proto = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, g_csp.proto, "constructor",
                      JS_DupValue(ctx, g_csp.ctor));
    JS_SetPropertyStr(ctx, g_csp.ctor, "prototype",
                      JS_DupValue(ctx, g_csp.proto));
    JS_SetPropertyStr(ctx, glob,
                      "SecurityPolicyViolationEvent",
                      JS_DupValue(ctx, g_csp.ctor));
    g_csp.orig_eval = JS_UNDEFINED;
    g_csp.orig_func = JS_UNDEFINED;
    g_csp.eval_wrapped = 0;
    if (g_csp.npol > 0) {
        JSValue ev = JS_GetPropertyStr(ctx, glob, "eval");
        JSValue fn =
            JS_GetPropertyStr(ctx, glob, "Function");
        if (JS_IsFunction(ctx, ev) &&
            JS_IsFunction(ctx, fn)) {
            g_csp.orig_eval = ev;
            g_csp.orig_func = fn;
            JS_SetPropertyStr(
                ctx, glob, "eval",
                JS_NewCFunction(ctx, csp_eval_fn, "eval",
                                1));
            JS_SetPropertyStr(
                ctx, glob, "Function",
                JS_NewCFunction2(ctx, csp_function_fn,
                                 "Function", 1,
                                 JS_CFUNC_constructor, 0));
            g_csp.eval_wrapped = 1;
        } else {
            JS_FreeValue(ctx, ev);
            JS_FreeValue(ctx, fn);
        }
    }
}
void csp_end_page(void)
{
    JSContext *ctx = g_csp.js_ctx;
    if (ctx) {
        if (!JS_IsUndefined(g_csp.ctor))
            JS_FreeValue(ctx, g_csp.ctor);
        if (!JS_IsUndefined(g_csp.proto))
            JS_FreeValue(ctx, g_csp.proto);
        if (!JS_IsUndefined(g_csp.orig_eval))
            JS_FreeValue(ctx, g_csp.orig_eval);
        if (!JS_IsUndefined(g_csp.orig_func))
            JS_FreeValue(ctx, g_csp.orig_func);
    }
    g_csp.ctor = JS_UNDEFINED;
    g_csp.proto = JS_UNDEFINED;
    g_csp.orig_eval = JS_UNDEFINED;
    g_csp.orig_func = JS_UNDEFINED;
    g_csp.eval_wrapped = 0;
    g_csp.js_ctx = 0;
}
void *csp_live_table(int *size)
{
    *size = (int)sizeof g_csp;
    return &g_csp;
}

static void json_escape(char *dst, int cap,
                        const char *src)
{
    int o = 0;
    const char *p;
    for (p = src; *p && o < cap - 8; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            dst[o++] = '\\';
            dst[o++] = (char)c;
        } else if (c < 0x20) {
            o += snprintf(dst + o, (size_t)(cap - o),
                          "\\u%04x", c);
        } else {
            dst[o++] = (char)c;
        }
    }
    dst[o] = 0;
}
static void send_report(struct csp_violation *v)
{
    char abs_url[512], body[4096];
    char e_doc[600], e_blocked[700], e_pol[1200],
        e_sample[128];
    int status = 0, hlen = 0, out_len = 0;
    char hdrs[64], final_url[512];
    char *out_body = 0;
    if (!v->report_uri[0]) return;
    if (g_csp.nreports >= CSP_MAX_REPORTS) return;
    if (sw_host_resolve(g_csp.page_url, v->report_uri,
                        abs_url,
                        (int)sizeof abs_url) != 0)
        return;
    json_escape(e_doc, (int)sizeof e_doc,
                g_csp.page_url);
    json_escape(e_blocked, (int)sizeof e_blocked,
                v->blocked);
    json_escape(e_pol, (int)sizeof e_pol, v->policy);
    json_escape(e_sample, (int)sizeof e_sample,
                v->sample);
    snprintf(body, sizeof body,
             "{\"csp-report\":{"
             "\"document-uri\":\"%s\","
             "\"referrer\":\"\","
             "\"violated-directive\":\"%s\","
             "\"effective-directive\":\"%s\","
             "\"original-policy\":\"%s\","
             "\"disposition\":\"%s\","
             "\"blocked-uri\":\"%s\","
             "\"status-code\":0,"
             "\"script-sample\":\"%s\"}}",
             e_doc, v->directive, v->directive, e_pol,
             v->report_only ? "report" : "enforce",
             e_blocked, e_sample);
    g_csp.nreports++;
    {
        struct fm_ctx fctx;
        fm_ctx_init(&fctx, g_csp.page_url,
                    fm_page_policy(), "no-cors", "empty",
                    0);
        fm_arm(&fctx);
    }
    if (sw_host_net_fetch(abs_url, "POST", 0, body,
                          (int)strlen(body),
                          "application/csp-report",
                          &status, hdrs,
                          (int)sizeof hdrs, &hlen,
                          &out_body, &out_len,
                          final_url,
                          (int)sizeof final_url) == 0) {
        char buf[160];
        snprintf(buf, sizeof buf,
                 "CSP report-sent directive=%s "
                 "status=%d",
                 v->directive, status);
        js_host_marker(buf);
    } else {
        js_host_marker("CSP report-send-failed");
    }
    fm_disarm();
    if (out_body) free(out_body);
    v->reported = 1;
}

/* ---------- TT-S1 hooks ---------- */
int csp_tt_mode(void)
{
    int i, mode = 0;
    for (i = 0; i < g_csp.npol; i++) {
        const struct csp_policy *pol = &g_csp.pol[i];
        if (!pol->present[CSPD_REQUIRE_TT])
            continue;
        if (!src_has(pol->src[CSPD_REQUIRE_TT],
                     "'script'"))
            continue;
        if (!pol->report_only)
            return 1;
        mode = 2;
    }
    return mode;
}
int csp_tt_policy_allowed(const char *name,
                          int *allow_dup)
{
    int i;
    *allow_dup = 0;
    for (i = 0; i < g_csp.npol; i++) {
        const struct csp_policy *pol = &g_csp.pol[i];
        const char *src;
        if (!pol->present[CSPD_TRUSTED_TYPES])
            continue;
        src = pol->src[CSPD_TRUSTED_TYPES];
        if (src_has(src, "'allow-duplicates'"))
            *allow_dup = 1;
        if (pol->report_only)
            continue;
        if (src_count(src) == 1 &&
            src_has(src, "'none'"))
            return 0;
        if (!src_has(src, name))
            return 0;
    }
    return 1;
}
void csp_tt_violation(const char *sink,
                      const char *sample)
{
    int i;
    char smp[160];
    snprintf(smp, sizeof smp, "%s %s", sink,
             sample ? sample : "");
    for (i = 0; i < g_csp.npol; i++) {
        const struct csp_policy *pol = &g_csp.pol[i];
        if (!pol->present[CSPD_REQUIRE_TT])
            continue;
        if (!src_has(pol->src[CSPD_REQUIRE_TT],
                     "'script'"))
            continue;
        record_violation(pol, CSPD_REQUIRE_TT,
                         "trusted-types-sink", smp);
    }
}

/* tick: dispatch queued violation events to the
   document and POST pending reports.  Runs on the JS
   stack via jsrun's tick pump. */
void csp_tick(void)
{
    int i, n;
    if (!g_csp.js_ctx) return;
    n = g_csp.nvio;
    for (i = 0; i < n; i++) {
        struct csp_violation *v = &g_csp.vio[i];
        JSValue ev = JS_NewObject(g_csp.js_ctx);
        if (!JS_IsUndefined(g_csp.proto))
            JS_SetPrototype(g_csp.js_ctx, ev,
                            g_csp.proto);
        JS_SetPropertyStr(
            g_csp.js_ctx, ev, "type",
            JS_NewString(g_csp.js_ctx,
                         "securitypolicyviolation"));
        JS_SetPropertyStr(g_csp.js_ctx, ev, "bubbles",
                          JS_TRUE);
        JS_SetPropertyStr(g_csp.js_ctx, ev, "cancelable",
                          JS_FALSE);
        JS_SetPropertyStr(
            g_csp.js_ctx, ev, "blockedURI",
            JS_NewString(g_csp.js_ctx, v->blocked));
        JS_SetPropertyStr(
            g_csp.js_ctx, ev, "violatedDirective",
            JS_NewString(g_csp.js_ctx, v->directive));
        JS_SetPropertyStr(
            g_csp.js_ctx, ev, "effectiveDirective",
            JS_NewString(g_csp.js_ctx, v->directive));
        JS_SetPropertyStr(
            g_csp.js_ctx, ev, "originalPolicy",
            JS_NewString(g_csp.js_ctx, v->policy));
        JS_SetPropertyStr(
            g_csp.js_ctx, ev, "disposition",
            JS_NewString(g_csp.js_ctx,
                         v->report_only ? "report"
                                        : "enforce"));
        JS_SetPropertyStr(
            g_csp.js_ctx, ev, "documentURI",
            JS_NewString(g_csp.js_ctx, g_csp.page_url));
        JS_SetPropertyStr(g_csp.js_ctx, ev, "referrer",
                          JS_NewString(g_csp.js_ctx, ""));
        JS_SetPropertyStr(g_csp.js_ctx, ev, "sourceFile",
                          JS_NewString(g_csp.js_ctx, ""));
        JS_SetPropertyStr(g_csp.js_ctx, ev, "sample",
                          JS_NewString(g_csp.js_ctx,
                                       v->sample));
        JS_SetPropertyStr(g_csp.js_ctx, ev, "statusCode",
                          JS_NewInt32(g_csp.js_ctx, 0));
        JS_SetPropertyStr(g_csp.js_ctx, ev, "lineNumber",
                          JS_NewInt32(g_csp.js_ctx, 0));
        JS_SetPropertyStr(g_csp.js_ctx, ev, "columnNumber",
                          JS_NewInt32(g_csp.js_ctx, 0));
        js_dispatch_document(g_csp.js_ctx, ev);
        JS_FreeValue(g_csp.js_ctx, ev);
        if (!v->reported)
            send_report(v);
    }
    if (n > 0) {
        /* shift out dispatched (all of them) */
        g_csp.nvio = 0;
    }
}
