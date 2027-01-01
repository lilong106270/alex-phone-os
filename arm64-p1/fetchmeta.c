/* fetchmeta.c - FETCHMETA-S1: Fetch Metadata +
 * Referrer Policy subset.
 *
 * Every browser request carries the metadata a real
 * browser sends: Sec-Fetch-Site (same-origin /
 * same-site / cross-site / none), Sec-Fetch-Mode
 * (navigate / nested-navigate / no-cors / cors /
 * same-origin / websocket), Sec-Fetch-Dest
 * (document / iframe / image / script / style /
 * font / audio / video / track / worker /
 * sharedworker / serviceworker / manifest / embed /
 * object / empty) and, for user-activated top-level
 * navigations, Sec-Fetch-User: ?1.  Sec-Fetch rides
 * only to potentially trustworthy targets (https /
 * wss, localhost, loopback), the Fetch Metadata
 * rule; plain-http public targets get no Sec-Fetch
 * headers at all.
 *
 * The Referer header follows the referrer policy in
 * force for the request: the element's
 * referrerpolicy attribute (rel=noreferrer forces
 * no-referrer) over the document policy, which the
 * Referrer-Policy response header sets and a
 * <meta name="referrer"> overrides.  All eight
 * policies are implemented (no-referrer,
 * no-referrer-when-downgrade, origin,
 * origin-when-cross-origin, same-origin,
 * strict-origin, strict-origin-when-cross-origin -
 * the default - and unsafe-url, plus the legacy
 * never / default / always meta values).  The
 * referrer URL is stripped of fragment and
 * credentials before any policy trims it further;
 * a redirect response's Referrer-Policy restates
 * the policy for the remaining hops.
 * document.referrer is the value actually sent for
 * the navigation that produced the document.
 *
 * Site computation is schemeful same-site over an
 * approximate registrable domain (last two labels,
 * with a small second-level list: co.uk, com.cn,
 * ...); IP literals and localhost are their own
 * site, so 127.0.0.1 and localhost are cross-site
 * to each other.  No public suffix list (stated).
 *
 * Request contexts (struct fm_ctx) are built by the
 * callers that know the initiator - navigation,
 * subresource loaders, the fetch/XHR record layer,
 * WebSocket, workers - and serialized here, so the
 * HTTP/1.1 builders, the HTTP/2 and HTTP/3 header
 * translators (which parse the same request text)
 * and the WebSocket handshake all emit identical
 * metadata.  Author script cannot forge any of it:
 * Sec-* and Referer are already forbidden request
 * headers in the CORS layer.
 *
 * ORIGIN-S2: the Origin header rides the same
 * contexts.  cors_origin (script/link crossorigin)
 * sends it only on cross-origin hops; origin_always
 * (form POST navigation top-level and iframe,
 * WebSocket handshake, manifest cors fetch) sends it
 * on every hop, same-origin included, kept across
 * the redirect walk (301/302/303 downgrade hops
 * included, stated).  GET navigations and GET
 * subresources arm neither flag and send no Origin.
 * sendBeacon's Origin comes from the jsrun.c CORS
 * plan (POST always sends it), not from here.
 *
 * Stated subset: no public suffix list; worker /
 * service-worker realms use the default policy
 * unless their script response stated one (the
 * script fetch records it); prerender / prefetch
 * destinations have no loader here; a same-document
 * navigation sends no request and so no metadata. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "fetchmeta.h"

extern void js_host_marker(const char *text);
extern int iframe_cur_frame(void); /* iframe.c */
extern void iframe_current_origin(char *out, int cap);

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
static char lower_c(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}
static int is_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\n' ||
           c == '\r' || c == '\f';
}

/* ---------- policies ---------- */
static const char *fm_policy_names[] = {
    "no-referrer",
    "no-referrer-when-downgrade",
    "origin",
    "origin-when-cross-origin",
    "same-origin",
    "strict-origin",
    "strict-origin-when-cross-origin",
    "unsafe-url"
};
int fm_policy_parse(const char *s)
{
    char tok[48];
    int n = 0, i;
    if (!s) return FM_POL_NONE;
    while (*s && is_ws(*s)) s++;
    while (*s && !is_ws(*s) && *s != ',' && *s != ';' &&
           n < 47)
        tok[n++] = lower_c(*s++);
    tok[n] = 0;
    if (!tok[0]) return FM_POL_NONE;
    for (i = 0; i < 8; i++)
        if (ci_eq(tok, fm_policy_names[i])) return i;
    /* legacy meta values */
    if (ci_eq(tok, "never")) return FM_POL_NO_REFERRER;
    if (ci_eq(tok, "default"))
        return FM_POL_NO_REFERRER_WHEN_DOWNGRADE;
    if (ci_eq(tok, "always")) return FM_POL_UNSAFE_URL;
    return FM_POL_NONE;
}
const char *fm_policy_name(int policy)
{
    if (policy < 0 || policy > 7)
        return fm_policy_names[FM_POL_DEFAULT];
    return fm_policy_names[policy];
}
/* comma-separated policy list: the last valid token
 * wins (header and meta content alike) */
static int fm_policy_list(const char *s)
{
    int pol = FM_POL_NONE;
    if (!s) return pol;
    while (*s) {
        char tok[48];
        int n = 0, p;
        while (*s && (is_ws(*s) || *s == ',')) s++;
        if (!*s) break;
        while (*s && *s != ',' && n < 47)
            tok[n++] = *s++;
        tok[n] = 0;
        p = fm_policy_parse(tok);
        if (p != FM_POL_NONE) pol = p;
        while (*s && *s != ',') s++;
    }
    return pol;
}
int fm_override_policy(const char *attr, const char *rel)
{
    int p = fm_policy_parse(attr);
    if (p != FM_POL_NONE) return p;
    if (rel) {
        /* token scan for noreferrer */
        const char *s = rel;
        while (*s) {
            char tok[32];
            int n = 0;
            while (*s && is_ws(*s)) s++;
            while (*s && !is_ws(*s) && n < 31)
                tok[n++] = lower_c(*s++);
            tok[n] = 0;
            if (ci_eq(tok, "noreferrer"))
                return FM_POL_NO_REFERRER;
        }
    }
    return FM_POL_NONE;
}
/* one response header value, line-anchored and
 * case-insensitive (the HTTP-S1 discipline);
 * returns its length or -1 */
static int fm_hdr_get(const char *hdrs, int hlen,
                      const char *name, char *out,
                      int cap)
{
    int nl = (int)strlen(name), p = 0;
    if (!hdrs || hlen <= 0) return -1;
    while (p < hlen) {
        int eol = p, i, match = 1;
        while (eol < hlen && hdrs[eol] != '\n') eol++;
        if (eol - p > nl && hdrs[p + nl] == ':') {
            for (i = 0; i < nl; i++)
                if (lower_c(hdrs[p + i]) != name[i])
                    match = 0;
            if (match) {
                int v = p + nl + 1, n = 0;
                while (v < eol &&
                       (hdrs[v] == ' ' || hdrs[v] == '\t'))
                    v++;
                while (v < eol && hdrs[v] != '\r' &&
                       n < cap - 1)
                    out[n++] = hdrs[v++];
                while (n > 0 &&
                       (out[n - 1] == ' ' ||
                        out[n - 1] == '\t'))
                    n--;
                out[n] = 0;
                return n;
            }
        }
        p = eol + 1;
    }
    return -1;
}
int fm_header_policy(const char *hdrs, int hlen)
{
    char val[256];
    if (fm_hdr_get(hdrs, hlen, "referrer-policy",
                   val, (int)sizeof val) < 0)
        return FM_POL_NONE;
    return fm_policy_list(val);
}
void fm_redirect_policy(struct fm_ctx *ctx,
                        const char *hdrs, int hlen)
{
    int p;
    if (!ctx || !ctx->used) return;
    p = fm_header_policy(hdrs, hlen);
    if (p != FM_POL_NONE) ctx->policy = p;
}

/* ---------- URL decomposition ---------- */
struct fm_url {
    int ok;          /* http/https/ws/wss with host */
    int secure;      /* https / wss */
    char scheme[8];  /* lowercased */
    char host[256];  /* lowercased, brackets kept */
    int port;        /* explicit or default */
    int explicit_port;
};
static void fm_parse_url(const char *url,
                         struct fm_url *u)
{
    const char *p, *auth, *end, *q;
    int n = 0;
    memset(u, 0, sizeof *u);
    if (!url) return;
    p = strstr(url, "://");
    if (!p || p == url || p - url > 7) return;
    for (q = url; q < p; q++)
        u->scheme[n++] = lower_c(*q);
    u->scheme[n] = 0;
    if (!ci_eq(u->scheme, "http") &&
        !ci_eq(u->scheme, "https") &&
        !ci_eq(u->scheme, "ws") &&
        !ci_eq(u->scheme, "wss"))
        return;
    u->secure = ci_eq(u->scheme, "https") ||
                ci_eq(u->scheme, "wss");
    auth = p + 3;
    end = auth;
    while (*end && *end != '/' && *end != '?' &&
           *end != '#')
        end++;
    {
        const char *at = 0;
        for (q = auth; q < end; q++)
            if (*q == '@') at = q;
        if (at) auth = at + 1;
    }
    if (auth >= end) return;
    u->port = u->secure ? 443 : 80;
    {
        const char *host_end = end;
        if (auth[0] == '[') {
            const char *rb = auth;
            while (rb < end && *rb != ']') rb++;
            if (rb < end) {
                host_end = rb + 1;
                if (host_end < end && *host_end == ':') {
                    int port = atoi(host_end + 1);
                    if (port > 0) {
                        u->port = port;
                        u->explicit_port = 1;
                    }
                }
            }
        } else {
            const char *pc = 0;
            for (q = auth; q < end; q++)
                if (*q == ':') pc = q;
            if (pc && pc + 1 < end) {
                int port = atoi(pc + 1);
                if (port > 0) {
                    u->port = port;
                    u->explicit_port = 1;
                    host_end = pc;
                }
            }
        }
        n = 0;
        for (q = auth; q < host_end && n < 255; q++)
            u->host[n++] = lower_c(*q);
        u->host[n] = 0;
        /* a trailing dot is the same host */
        if (n > 1 && u->host[n - 1] == '.')
            u->host[n - 1] = 0;
    }
    if (!u->host[0]) return;
    u->ok = 1;
}
static int fm_same_origin(const struct fm_url *a,
                          const struct fm_url *b)
{
    return a->ok && b->ok &&
           ci_eq(a->scheme, b->scheme) &&
           ci_eq(a->host, b->host) &&
           a->port == b->port;
}
static int fm_host_is_ip(const char *host)
{
    int i, dots = 0, digits = 0;
    if (host[0] == '[') return 1; /* IPv6 literal */
    for (i = 0; host[i]; i++) {
        if (host[i] == '.') dots++;
        else if (host[i] >= '0' && host[i] <= '9')
            digits++;
        else
            return 0;
    }
    return dots == 3 && digits >= 4;
}
/* approximate registrable domain: last two labels,
 * three under a known second-level suffix; IP
 * literals, localhost and single labels are their
 * own site */
static void fm_site_of(const struct fm_url *u,
                       char *out, int cap)
{
    static const char *sld[] = {
        "co.uk", "org.uk", "com.cn", "net.cn",
        "org.cn", "gov.cn", "com.au", "net.au",
        "co.jp", "com.br", "com.tw", "com.hk",
        "co.kr", "com.sg", "co.in", "com.mx", 0
    };
    const char *h = u->host;
    int len = (int)strlen(h), labels = 1, i, want, seen;
    if (fm_host_is_ip(h) || ci_eq(h, "localhost") ||
        !strchr(h, '.')) {
        scopy(out, h, cap);
        return;
    }
    want = 2;
    for (i = 0; sld[i]; i++) {
        int sl = (int)strlen(sld[i]);
        if (len > sl + 1 &&
            ci_eq(h + len - sl, sld[i]) &&
            h[len - sl - 1] == '.')
            want = 3;
    }
    seen = 1;
    for (i = len - 1; i >= 0; i--) {
        if (h[i] == '.') {
            labels++;
            if (labels == want) {
                scopy(out, h + i + 1, cap);
                return;
            }
        }
    }
    (void)seen;
    scopy(out, h, cap);
}
static int fm_trustworthy(const struct fm_url *u)
{
    if (!u->ok) return 0;
    if (u->secure) return 1;
    if (ci_eq(u->host, "localhost")) return 1;
    {
        int hl = (int)strlen(u->host);
        if (hl > 10 &&
            ci_eq(u->host + hl - 10, ".localhost"))
            return 1;
    }
    if (ci_prefix(u->host, "127.")) return 1;
    if (ci_eq(u->host, "[::1]")) return 1;
    return 0;
}

void fm_site_value(const struct fm_ctx *ctx,
                   const char *target, char *out,
                   int cap)
{
    struct fm_url a, b;
    char sa[256], sb[256];
    if (!ctx || !ctx->used || ctx->site_none ||
        !ctx->initiator[0]) {
        scopy(out, "none", cap);
        return;
    }
    fm_parse_url(ctx->initiator, &a);
    fm_parse_url(target, &b);
    if (!a.ok || !b.ok) {
        scopy(out, "cross-site", cap);
        return;
    }
    if (fm_same_origin(&a, &b)) {
        scopy(out, "same-origin", cap);
        return;
    }
    fm_site_of(&a, sa, (int)sizeof sa);
    fm_site_of(&b, sb, (int)sizeof sb);
    /* schemeful same-site: an http -> https upgrade
     * stays same-site, a downgrade does not */
    if (ci_eq(sa, sb) &&
        (ci_eq(a.scheme, b.scheme) ||
         (!a.secure && b.secure)))
        scopy(out, "same-site", cap);
    else
        scopy(out, "cross-site", cap);
}

/* the initiator URL with fragment and credentials
 * stripped (the referrer source serialization) */
static void fm_stripped(const char *url, char *out,
                        int cap)
{
    const char *p = url ? strstr(url, "://") : 0;
    const char *auth, *end, *q, *at = 0;
    int n = 0;
    out[0] = 0;
    if (!p) return;
    auth = p + 3;
    end = auth;
    while (*end && *end != '/' && *end != '?' &&
           *end != '#')
        end++;
    for (q = auth; q < end; q++)
        if (*q == '@') at = q;
    for (q = url; q < p + 3 && n < cap - 1; q++)
        out[n++] = lower_c(*q);
    for (q = at ? at + 1 : auth; *q && *q != '#' &&
         n < cap - 1; q++)
        out[n++] = (q < end) ? lower_c(*q) : *q;
    out[n] = 0;
}
static void fm_origin_value(const struct fm_url *u,
                            char *out, int cap)
{
    /* origin serialization with the trailing slash
     * the Referer header carries */
    if (u->explicit_port &&
        u->port != (u->secure ? 443 : 80))
        snprintf(out, (size_t)cap, "%s://%s:%d/",
                 u->scheme, u->host, u->port);
    else
        snprintf(out, (size_t)cap, "%s://%s/",
                 u->scheme, u->host);
}
void fm_referrer_value(const char *initiator,
                       int policy, const char *target,
                       char *out, int cap)
{
    struct fm_url a, b;
    int same, downgrade;
    out[0] = 0;
    if (!initiator || !initiator[0]) return;
    if (policy == FM_POL_NONE) policy = FM_POL_DEFAULT;
    fm_parse_url(initiator, &a);
    fm_parse_url(target, &b);
    if (!a.ok || !b.ok) return;
    /* a referrer is only ever an http(s) URL */
    if (!ci_eq(a.scheme, "http") &&
        !ci_eq(a.scheme, "https"))
        return;
    same = fm_same_origin(&a, &b);
    downgrade = a.secure && !b.secure;
    switch (policy) {
    case FM_POL_NO_REFERRER:
        return;
    case FM_POL_NO_REFERRER_WHEN_DOWNGRADE:
        if (!downgrade) fm_stripped(initiator, out, cap);
        return;
    case FM_POL_ORIGIN:
        fm_origin_value(&a, out, cap);
        return;
    case FM_POL_ORIGIN_WHEN_CROSS_ORIGIN:
        if (same) fm_stripped(initiator, out, cap);
        else fm_origin_value(&a, out, cap);
        return;
    case FM_POL_SAME_ORIGIN:
        if (same) fm_stripped(initiator, out, cap);
        return;
    case FM_POL_STRICT_ORIGIN:
        if (!downgrade) fm_origin_value(&a, out, cap);
        return;
    case FM_POL_STRICT_ORIGIN_WHEN_CROSS_ORIGIN:
        if (same) fm_stripped(initiator, out, cap);
        else if (!downgrade)
            fm_origin_value(&a, out, cap);
        return;
    case FM_POL_UNSAFE_URL:
        fm_stripped(initiator, out, cap);
        return;
    }
}

/* ---------- contexts + serialization ---------- */
void fm_ctx_init(struct fm_ctx *ctx,
                 const char *initiator, int policy,
                 const char *mode, const char *dest,
                 int user)
{
    memset(ctx, 0, sizeof *ctx);
    ctx->used = 1;
    scopy(ctx->initiator, initiator,
          (int)sizeof ctx->initiator);
    ctx->policy = policy == FM_POL_NONE
                      ? FM_POL_DEFAULT
                      : policy;
    scopy(ctx->mode, mode && mode[0] ? mode : "no-cors",
          (int)sizeof ctx->mode);
    scopy(ctx->dest, dest && dest[0] ? dest : "empty",
          (int)sizeof ctx->dest);
    ctx->user = user ? 1 : 0;
}
void fm_ctx_nav_ui(struct fm_ctx *ctx, int user)
{
    fm_ctx_init(ctx, "", FM_POL_DEFAULT, "navigate",
                "document", user);
    ctx->site_none = 1;
}
int fm_headers(const struct fm_ctx *ctx,
               const char *target, char *out, int cap)
{
    struct fm_url b;
    char ref[560], site[24];
    int n = 0;
    if (cap > 0) out[0] = 0;
    if (!ctx || !ctx->used || !target) return 0;
    fm_parse_url(target, &b);
    if (!b.ok) return 0;
    if (ctx->origin_always && n < cap) {
        /* ORIGIN-S2: Origin on every hop, same-origin
           included.  A captured effective origin wins
           (opaque "null", document.domain relaxed);
           otherwise derive from the initiator URL -
           only an http(s) initiator has a serialized
           origin, anything else (opaque, data:, empty)
           is "null".  No trailing slash (ORIGIN-S1:
           that form is Referer-only). */
        char origin[560];
        if (ctx->origin_value[0]) {
            scopy(origin, ctx->origin_value,
                  (int)sizeof origin);
        } else {
            struct fm_url ia;
            fm_parse_url(ctx->initiator, &ia);
            if (ia.ok && (ci_eq(ia.scheme, "http") ||
                          ci_eq(ia.scheme, "https"))) {
                fm_origin_value(&ia, origin,
                                (int)sizeof origin);
                {
                    int ol = (int)strlen(origin);
                    if (ol > 0 && origin[ol - 1] == '/')
                        origin[ol - 1] = 0;
                }
            } else
                scopy(origin, "null",
                      (int)sizeof origin);
        }
        n += snprintf(out + n, (size_t)(cap - n),
                      "Origin: %s\r\n", origin);
    } else if (ctx->cors_origin && ctx->initiator[0] &&
        n < cap) {
        /* SRI-S1: Origin names the initiator, sent
           only when the hop is cross-origin */
        struct fm_url ia;
        char origin[560];
        fm_parse_url(ctx->initiator, &ia);
        if (ia.ok && !fm_same_origin(&ia, &b)) {
            /* ORIGIN-S1: the Origin header is the
               serialized origin, no trailing slash
               (that form is Referer-only) */
            fm_origin_value(&ia, origin,
                            (int)sizeof origin);
            {
                int ol = (int)strlen(origin);
                if (ol > 0 && origin[ol - 1] == '/')
                    origin[ol - 1] = 0;
            }
            n += snprintf(out + n, (size_t)(cap - n),
                          "Origin: %s\r\n", origin);
        }
    }
    if (!ctx->site_none && !ctx->no_referrer) {
        fm_referrer_value(ctx->initiator, ctx->policy,
                          target, ref,
                          (int)sizeof ref);
        if (ref[0])
            n += snprintf(out + n, (size_t)(cap - n),
                          "Referer: %s\r\n", ref);
    }
    if (fm_trustworthy(&b) && n < cap) {
        const char *mode = ctx->mode;
        fm_site_value(ctx, target, site,
                      (int)sizeof site);
        /* WGATE-S10: an importScripts classic-script
           fetch derives its mode from each hop's
           origin relation to the realm, so a redirect
           crossing the boundary flips same-origin <->
           no-cors on the wire (the host builders call
           here per hop, like Site/Referer above).
           Fetch/XHR modes are the request's own and
           never flip - mode_hop is armed only by the
           importScripts callers. */
        if (ctx->mode_hop && ctx->initiator[0]) {
            struct fm_url ia;
            fm_parse_url(ctx->initiator, &ia);
            if (ia.ok)
                mode = fm_same_origin(&ia, &b)
                           ? "same-origin"
                           : "no-cors";
        }
        n += snprintf(out + n, (size_t)(cap - n),
                      "Sec-Fetch-Dest: %s\r\n"
                      "Sec-Fetch-Mode: %s\r\n"
                      "Sec-Fetch-Site: %s\r\n",
                      ctx->dest, mode, site);
        if (ctx->user && n < cap &&
            ci_eq(ctx->mode, "navigate"))
            n += snprintf(out + n, (size_t)(cap - n),
                          "Sec-Fetch-User: ?1\r\n");
    }
    if (n >= cap) n = cap - 1;
    out[n] = 0;
    return n;
}

/* armed stack for the serial builders */
#define FM_ARM_MAX 8
static struct fm_ctx g_fm_arm[FM_ARM_MAX];
static int g_fm_arm_n;
void fm_arm(const struct fm_ctx *ctx)
{
    if (g_fm_arm_n >= FM_ARM_MAX) return;
    if (ctx)
        g_fm_arm[g_fm_arm_n] = *ctx;
    else
        memset(&g_fm_arm[g_fm_arm_n], 0,
               sizeof(struct fm_ctx));
    g_fm_arm_n++;
}
void fm_disarm(void)
{
    if (g_fm_arm_n > 0) g_fm_arm_n--;
}
struct fm_ctx *fm_armed_ctx(void)
{
    return g_fm_arm_n > 0 ? &g_fm_arm[g_fm_arm_n - 1]
                          : 0;
}
int fm_armed_headers(const char *target, char *out,
                     int cap)
{
    struct fm_ctx *ctx = fm_armed_ctx();
    if (!ctx) {
        if (cap > 0) out[0] = 0;
        return 0;
    }
    return fm_headers(ctx, target, out, cap);
}

/* ---------- document state (live blob) ---------- */
#define FM_MAX_FRAMES 8
static struct {
    char page_url[512];
    int page_policy;
    char doc_referrer[560];
    struct {
        int used;
        char url[512];
        int policy;
        char referrer[560];
    } frames[FM_MAX_FRAMES];
} g_fm;

void fm_page_begin(const char *url, const char *hdrs,
                   int hlen,
                   const struct fm_ctx *nav)
{
    int hp;
    memset(&g_fm, 0, sizeof g_fm);
    scopy(g_fm.page_url, url,
          (int)sizeof g_fm.page_url);
    hp = fm_header_policy(hdrs, hlen);
    g_fm.page_policy = hp == FM_POL_NONE
                           ? FM_POL_DEFAULT
                           : hp;
    g_fm.doc_referrer[0] = 0;
    if (nav && nav->used && !nav->site_none)
        fm_referrer_value(nav->initiator, nav->policy,
                          url, g_fm.doc_referrer,
                          (int)sizeof g_fm.doc_referrer);
    if (hp != FM_POL_NONE || g_fm.doc_referrer[0]) {
        char buf[900];
        snprintf(buf, sizeof buf,
                 "FETCHMETA policy=%s referrer=%s url=%s",
                 fm_policy_name(g_fm.page_policy),
                 g_fm.doc_referrer[0]
                     ? g_fm.doc_referrer
                     : "-",
                 url ? url : "");
        js_host_marker(buf);
    }
}
void fm_meta_referrer(const char *content)
{
    int p = fm_policy_list(content);
    if (p == FM_POL_NONE) return;
    g_fm.page_policy = p;
    {
        char buf[160];
        snprintf(buf, sizeof buf,
                 "FETCHMETA meta policy=%s",
                 fm_policy_name(p));
        js_host_marker(buf);
    }
}
int fm_page_policy(void)
{
    /* before the first document installs (or on a
     * zeroed live restore) the default policy holds,
     * never the zero enum value */
    return g_fm.page_url[0] ? g_fm.page_policy
                            : FM_POL_DEFAULT;
}
const char *fm_document_referrer(void)
{
    return g_fm.doc_referrer;
}
const char *fm_page_url(void)
{
    return g_fm.page_url;
}
void fm_frame_begin(int idx, const char *child_url,
                    const char *hdrs, int hlen,
                    const struct fm_ctx *nav)
{
    int hp;
    if (idx < 0 || idx >= FM_MAX_FRAMES) return;
    memset(&g_fm.frames[idx], 0,
           sizeof g_fm.frames[idx]);
    g_fm.frames[idx].used = 1;
    scopy(g_fm.frames[idx].url, child_url,
          (int)sizeof g_fm.frames[idx].url);
    hp = fm_header_policy(hdrs, hlen);
    /* a srcdoc / about:blank child inherits the
     * parent document policy (its URL is the
     * parent's, so the header check is empty) */
    g_fm.frames[idx].policy =
        hp == FM_POL_NONE
            ? (nav && nav->used &&
                       (!child_url ||
                        ci_eq(child_url, "about:blank") ||
                        ci_eq(child_url, g_fm.page_url))
                   ? g_fm.page_policy
                   : FM_POL_DEFAULT)
            : hp;
    g_fm.frames[idx].referrer[0] = 0;
    if (nav && nav->used && !nav->site_none)
        fm_referrer_value(
            nav->initiator, nav->policy, child_url,
            g_fm.frames[idx].referrer,
            (int)sizeof g_fm.frames[idx].referrer);
}
const char *fm_frame_referrer(int idx)
{
    if (idx < 0 || idx >= FM_MAX_FRAMES ||
        !g_fm.frames[idx].used)
        return "";
    return g_fm.frames[idx].referrer;
}
void fm_frame_url(int idx, char *out, int cap)
{
    if (idx < 0 || idx >= FM_MAX_FRAMES ||
        !g_fm.frames[idx].used) {
        if (cap > 0) out[0] = 0;
        return;
    }
    scopy(out, g_fm.frames[idx].url, cap);
}
int fm_frame_policy(int idx)
{
    if (idx < 0 || idx >= FM_MAX_FRAMES ||
        !g_fm.frames[idx].used)
        return FM_POL_DEFAULT;
    return g_fm.frames[idx].policy;
}
int fm_current_policy(void)
{
    int f = iframe_cur_frame();
    if (f >= 0 && f < FM_MAX_FRAMES &&
        g_fm.frames[f].used)
        return g_fm.frames[f].policy;
    return fm_page_policy();
}
void fm_current_initiator(char *out, int cap)
{
    int f = iframe_cur_frame();
    /* ORIGIN-S1: an opaque-origin initiator (sandbox
       without allow-same-origin, data:) has no
       referrer source at all */
    {
        char org[320];
        iframe_current_origin(org, (int)sizeof org);
        if (ci_eq(org, "null")) {
            if (cap > 0)
                out[0] = 0;
            return;
        }
    }
    if (f >= 0 && f < FM_MAX_FRAMES &&
        g_fm.frames[f].used &&
        g_fm.frames[f].url[0] &&
        !ci_eq(g_fm.frames[f].url, "about:blank") &&
        !ci_eq(g_fm.frames[f].url, "about:srcdoc")) {
        /* ORIGIN-S1: a data: child is opaque - no
           referrer source (empty initiator); srcdoc /
           about:blank inherit the parent document as
           referrer source, below */
        if (ci_prefix(g_fm.frames[f].url, "data:") ||
            ci_prefix(g_fm.frames[f].url, "blob:null/")) {
            if (cap > 0)
                out[0] = 0;
            return;
        }
        scopy(out, g_fm.frames[f].url, cap);
        return;
    }
    scopy(out, g_fm.page_url, cap);
}
void *fm_live_table(int *size)
{
    *size = (int)sizeof g_fm;
    return &g_fm;
}
