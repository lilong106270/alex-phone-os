/* coopcoep.c - COOPCOEP-S1: cross-origin isolation
 * subset.
 *
 * Cross-Origin-Opener-Policy (unsafe-none /
 * same-origin / same-origin-allow-popups, plus the
 * report-only form), Cross-Origin-Embedder-Policy
 * (require-corp / credentialless, plus report-only),
 * Cross-Origin-Resource-Policy (same-origin /
 * same-site / cross-origin) on no-cors subresources
 * and iframe documents, a truthful
 * crossOriginIsolated (secure context + COOP
 * same-origin + COEP), SharedArrayBuffer exposure
 * gated on isolation (the constructor is removed on
 * non-isolated pages and worker realms; Atomics.wait
 * keeps the WORKER-S1 single-agent semantics), WASM
 * shared memory gated the same way (wasm.c), and
 * Reporting API reports (Reporting-Endpoints /
 * Report-To group subset, one JSON report per POST,
 * application/reports+json) for COOP severing and
 * COEP/CORP blocks, report-only included.
 *
 * window.open returns a WindowProxy-shaped object
 * (closed / opener / name / location / postMessage /
 * close / focus / blur).  The popup document is NOT
 * loaded and no tab is opened - the same stated rule
 * as _blank target navigation since IFRAME-S1.  COOP
 * same-origin severs a cross-origin popup (opener
 * null, restricted location), same-origin-allow-
 * popups keeps the opener relationship, noopener /
 * noreferrer return null.  The sever decision uses
 * the opener page's policy and the target origin
 * only; RESIDUAL-S2: a cross-origin popup target's
 * own COOP is probed with a header prefetch (the
 * document still does not load, stated) and severs
 * when the target itself is same-origin COOP.
 * Top-level navigation severing executes in
 * coop_page_begin: a cross-origin navigation where
 * either document is COOP same-origin severs every
 * live popup and reports before the state resets
 * (the top opener itself is always null here).
 *
 * Stated subset: first header wins when a policy
 * header repeats; invalid values fall back to
 * unsafe-none / none; same-site uses the last two
 * host labels (no public-suffix list); credentialless
 * omits cookies on cross-origin no-cors fetch, iframe
 * documents, worker scripts and the ui.c subresource
 * paths; RESIDUAL-S2: credentialless exempts CORP
 * (cookies are what it omits), @font-face loads are
 * fetched and gated like other subresources (the
 * font bytes are not used - no webfont rendering);
 * caps 4 report endpoints, 16 queued reports,
 * 8 popups, 8 queued fonts.
 * Per-page state lives in g_coop, which joins the
 * TAB-S2 live-page blob via coop_live_table. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "quickjs.h"
#include "coopcoep.h"
#include "fetchmeta.h" /* FETCHMETA-S1 */

extern void js_host_marker(const char *text);
extern void ui_ck_suppress_set(int v);
extern int sw_host_resolve(const char *base,
                           const char *ref, char *out,
                           int cap);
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
static char lower_c(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

/* ---------- URL parts (own copy, csp.c shape) ---------- */
struct url_parts {
    char scheme[16];
    char host[160];
    int port;          /* -1 = none stated */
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
    const char *p, *colon, *auth, *end;
    int i, n;
    memset(u, 0, sizeof *u);
    u->port = -1;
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
    for (i = 0; i < n; i++)
        u->scheme[i] = lower_c(url[i]);
    u->scheme[n] = 0;
    p = colon + 1;
    if (!(p[0] == '/' && p[1] == '/')) {
        u->opaque = 1;
        return;
    }
    auth = p + 2;
    end = auth;
    while (*end && *end != '/' && *end != '?' &&
           *end != '#')
        end++;
    {
        const char *at = 0, *q;
        for (q = auth; q < end; q++)
            if (*q == '@') at = q;
        if (at) auth = at + 1;
    }
    if (auth < end && *auth == '[') {
        const char *rb = auth;
        while (rb < end && *rb != ']') rb++;
        n = (int)(rb - auth + 1);
        if (n >= (int)sizeof u->host)
            n = (int)sizeof u->host - 1;
        for (i = 0; i < n; i++)
            u->host[i] = lower_c(auth[i]);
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
        for (i = 0; i < n; i++)
            u->host[i] = lower_c(auth[i]);
        u->host[n] = 0;
        if (pc && pc + 1 < end)
            u->port = atoi(pc + 1);
    }
    if (!u->host[0])
        u->opaque = 1;
}
static int eff_port(const struct url_parts *u)
{
    return u->port >= 0 ? u->port
                        : default_port(u->scheme);
}
static int same_origin_parts(const struct url_parts *a,
                             const struct url_parts *b)
{
    if (a->opaque || b->opaque) return 0;
    return ci_eq(a->scheme, b->scheme) &&
           ci_eq(a->host, b->host) &&
           eff_port(a) == eff_port(b);
}
/* registrable domain approximation: last two labels;
   IPs, localhost and single labels are their own site
   (no public-suffix list - stated) */
static void site_of(const char *host, char *out, int cap)
{
    int len = (int)strlen(host);
    int dots = 0, i, start = 0, numeric = 1;
    for (i = 0; i < len; i++) {
        if (host[i] == '.') dots++;
        else if (host[i] < '0' || host[i] > '9')
            numeric = 0;
    }
    if (numeric || dots < 2 || host[0] == '[') {
        scopy(out, host, cap);
        return;
    }
    /* start of the last two labels */
    {
        int seen = 0;
        for (i = len - 1; i >= 0; i--) {
            if (host[i] == '.') {
                seen++;
                if (seen == 2) {
                    start = i + 1;
                    break;
                }
            }
        }
    }
    scopy(out, host + start, cap);
}
static int same_site_parts(const struct url_parts *a,
                           const struct url_parts *b)
{
    char sa[160], sb[160];
    if (a->opaque || b->opaque) return 0;
    if (!ci_eq(a->scheme, b->scheme)) return 0;
    site_of(a->host, sa, (int)sizeof sa);
    site_of(b->host, sb, (int)sizeof sb);
    return ci_eq(sa, sb);
}
static int secure_parts(const struct url_parts *u)
{
    int len;
    if (u->opaque) return 0;
    if (ci_eq(u->scheme, "https") ||
        ci_eq(u->scheme, "wss"))
        return 1;
    if (!ci_eq(u->scheme, "http") &&
        !ci_eq(u->scheme, "ws"))
        return 0;
    if (ci_eq(u->host, "localhost") ||
        ci_eq(u->host, "127.0.0.1") ||
        ci_eq(u->host, "[::1]"))
        return 1;
    len = (int)strlen(u->host);
    if (len > 10 &&
        ci_eq(u->host + len - 10, ".localhost"))
        return 1;
    return 0;
}
static void origin_str(const struct url_parts *u,
                       char *out, int cap)
{
    if (u->opaque) {
        scopy(out, "null", cap);
        return;
    }
    if (u->port >= 0 &&
        u->port != default_port(u->scheme))
        snprintf(out, (size_t)cap, "%s://%s:%d",
                 u->scheme, u->host, u->port);
    else
        snprintf(out, (size_t)cap, "%s://%s",
                 u->scheme, u->host);
}

/* ---------- page state ---------- */
#define COOP_MAX_ENDPOINTS 4
#define COOP_MAX_REPORTS 16
#define COOP_MAX_POPUPS 8
struct coop_report {
    char type[8];        /* "coop" / "coep" */
    char endpoint[64];
    char blocked[320];
    char disposition[12]; /* "enforce" / "report" */
    char policy[48];      /* effective policy value */
    char dest[24];        /* subresource kind */
    int sent;
};
struct coop_popup {
    int used;
    int severed;
    int closed;
    char url[384];
    char name[64];
    JSValue obj, loc;
};
static struct {
    char page_url[512];
    struct url_parts page;
    char origin[320];
    int secure;
    int coop, coop_ro;
    int coep, coep_ro;
    char coop_report_to[64], coop_ro_report_to[64];
    char coep_report_to[64], coep_ro_report_to[64];
    struct {
        char name[64];
        char url[384];
    } endpoints[COOP_MAX_ENDPOINTS];
    int nendpoints;
    struct coop_report reports[COOP_MAX_REPORTS];
    int nreports;
    int isolated;
    /* JS surface state (rides the live blob) */
    JSContext *js_ctx;
    JSValue glob;
    struct coop_popup popups[COOP_MAX_POPUPS];
    /* RESIDUAL-S2: @font-face loads queued at CSS
       parse time, fetched + gated on the tick (the
       parser cannot fetch mid-document) */
    struct {
        char url[384];
        int done;
    } fonts[8];
    int nfonts;
} g_coop;

static const char *coop_name(int v)
{
    return v == COOP_SAME_ORIGIN ? "same-origin" :
           v == COOP_ALLOW_POPUPS
               ? "same-origin-allow-popups"
               : "unsafe-none";
}
static const char *coep_name(int v)
{
    return v == COEP_REQUIRE_CORP ? "require-corp" :
           v == COEP_CREDENTIALLESS ? "credentialless"
                                    : "unsafe-none";
}

/* ---------- header parsing ---------- */
/* find a header value in a raw block; returns length
   copied into out, or -1 when absent.  First wins. */
static int hdr_get(const char *hdrs, int hlen,
                   const char *name, char *out, int cap)
{
    int p = 0, nl = (int)strlen(name);
    if (!hdrs || hlen <= 0) return -1;
    while (p < hlen) {
        int ls = p, le = p, e;
        while (le < hlen && hdrs[le] != '\n') le++;
        e = le;
        if (e > ls && hdrs[e - 1] == '\r') e--;
        if (e - ls > nl && hdrs[ls + nl] == ':' &&
            ci_prefix(hdrs + ls, name)) {
            const char *v = hdrs + ls + nl + 1;
            int n = e - (ls + nl + 1);
            while (n > 0 && is_ws(v[0])) {
                v++;
                n--;
            }
            while (n > 0 && is_ws(v[n - 1])) n--;
            if (n >= cap) n = cap - 1;
            memcpy(out, v, (size_t)n);
            out[n] = 0;
            return n;
        }
        p = le + 1;
    }
    return -1;
}
/* policy value: first token + report-to parameter */
static void policy_value(const char *val, char *tok,
                         int tokcap, char *report_to,
                         int rtcap)
{
    const char *p = val;
    int n = 0;
    tok[0] = 0;
    report_to[0] = 0;
    while (*p && is_ws(*p)) p++;
    while (*p && !is_ws(*p) && *p != ';' &&
           n < tokcap - 1)
        tok[n++] = lower_c(*p++);
    tok[n] = 0;
    while (*p && *p != ';') p++;
    while (*p == ';') {
        p++;
        while (*p && is_ws(*p)) p++;
        if (ci_prefix(p, "report-to")) {
            p += 9;
            while (*p && is_ws(*p)) p++;
            if (*p == '=') {
                int m = 0;
                p++;
                while (*p && is_ws(*p)) p++;
                if (*p == '"') p++;
                while (*p && *p != '"' && *p != ';' &&
                       !is_ws(*p) && m < rtcap - 1)
                    report_to[m++] = *p++;
                report_to[m] = 0;
            }
        }
        while (*p && *p != ';') p++;
    }
}
static int parse_coop(const char *tok)
{
    if (ci_eq(tok, "same-origin"))
        return COOP_SAME_ORIGIN;
    if (ci_eq(tok, "same-origin-allow-popups"))
        return COOP_ALLOW_POPUPS;
    return COOP_UNSAFE_NONE;
}
static int parse_coep(const char *tok)
{
    if (ci_eq(tok, "require-corp"))
        return COEP_REQUIRE_CORP;
    if (ci_eq(tok, "credentialless"))
        return COEP_CREDENTIALLESS;
    return COEP_NONE;
}
static void endpoint_add(const char *name,
                         const char *url)
{
    int i;
    if (!name[0] || !url[0]) return;
    for (i = 0; i < g_coop.nendpoints; i++)
        if (ci_eq(g_coop.endpoints[i].name, name))
            return; /* first wins */
    if (g_coop.nendpoints >= COOP_MAX_ENDPOINTS)
        return;
    scopy(g_coop.endpoints[g_coop.nendpoints].name,
          name, 64);
    scopy(g_coop.endpoints[g_coop.nendpoints].url,
          url, 384);
    g_coop.nendpoints++;
}
/* Reporting-Endpoints: name="url", name2="url2" */
static void parse_reporting_endpoints(const char *val)
{
    const char *p = val;
    while (*p) {
        char name[64], url[384];
        int n = 0, m = 0;
        while (*p && (is_ws(*p) || *p == ',')) p++;
        while (*p && *p != '=' && !is_ws(*p) &&
               *p != ',' && n < 63)
            name[n++] = *p++;
        name[n] = 0;
        while (*p && is_ws(*p)) p++;
        if (*p != '=') break;
        p++;
        while (*p && is_ws(*p)) p++;
        if (*p == '"') p++;
        while (*p && *p != '"' && *p != ',' &&
               m < 383)
            url[m++] = *p++;
        url[m] = 0;
        if (*p == '"') p++;
        endpoint_add(name, url);
        while (*p && *p != ',') p++;
    }
}
/* Report-To JSON subset: first "group" + first "url"
   string values (stated) */
static int json_str_after(const char *json,
                          const char *key, char *out,
                          int cap)
{
    const char *p = json;
    int kl = (int)strlen(key);
    while ((p = strstr(p, key)) != 0) {
        const char *q = p + kl;
        while (*q && is_ws(*q)) q++;
        if (*q == ':') {
            int n = 0;
            q++;
            while (*q && is_ws(*q)) q++;
            if (*q != '"') return -1;
            q++;
            while (*q && *q != '"' && n < cap - 1) {
                if (*q == '\\' && q[1]) q++;
                out[n++] = *q++;
            }
            out[n] = 0;
            return n;
        }
        p += kl;
    }
    return -1;
}
static void parse_report_to(const char *val)
{
    char group[64], url[384];
    if (json_str_after(val, "\"group\"", group,
                       (int)sizeof group) < 0)
        scopy(group, "default", (int)sizeof group);
    if (json_str_after(val, "\"url\"", url,
                       (int)sizeof url) >= 0)
        endpoint_add(group, url);
}

/* RESIDUAL-S2: COOP navigation severing. Runs at the
   top of coop_page_begin while the previous page's
   state (popups, endpoints) is still live: a
   cross-origin top-level navigation severs the
   opener relationship when either document carries
   COOP same-origin (same-origin-allow-popups on the
   previous page keeps it unless the new document is
   itself same-origin). The report cannot POST here
   (the document body buffer is still being read), so
   it rides a carry slot sent on the next tick. */
static struct {
    int pending;
    char endpoint_url[512];
    char page_url[512];
    char blocked[384];
    char disposition[12];
} g_nav_report;
static void coop_nav_sever(const char *url,
                           const char *hdrs, int hlen)
{
    struct url_parts nu;
    char val[512], tok[64], rt[64], buf[768];
    int new_coop = COOP_UNSAFE_NONE;
    int new_ro = COOP_UNSAFE_NONE;
    int sever, report_only, i;
    const char *ep_name = 0;
    if (!g_coop.page_url[0] || !url || !url[0])
        return;
    url_parse(url, &nu);
    if (nu.opaque ||
        same_origin_parts(&nu, &g_coop.page))
        return;
    if (hdr_get(hdrs, hlen,
                "cross-origin-opener-policy",
                val, (int)sizeof val) >= 0) {
        policy_value(val, tok, (int)sizeof tok, rt,
                     (int)sizeof rt);
        new_coop = parse_coop(tok);
    }
    if (hdr_get(hdrs, hlen,
                "cross-origin-opener-policy-report-only",
                val, (int)sizeof val) >= 0) {
        policy_value(val, tok, (int)sizeof tok, rt,
                     (int)sizeof rt);
        new_ro = parse_coop(tok);
    }
    sever = g_coop.coop == COOP_SAME_ORIGIN ||
            new_coop == COOP_SAME_ORIGIN;
    report_only = !sever &&
                  (g_coop.coop_ro == COOP_SAME_ORIGIN ||
                   new_ro == COOP_SAME_ORIGIN);
    if (!sever && !report_only)
        return;
    if (sever) {
        for (i = 0; i < COOP_MAX_POPUPS; i++)
            if (g_coop.popups[i].used)
                g_coop.popups[i].severed = 1;
        snprintf(buf, sizeof buf,
                 "COOP nav-severed from=%s to=%s "
                 "prev-coop=%s new-coop=%s",
                 g_coop.page_url, url,
                 coop_name(g_coop.coop),
                 coop_name(new_coop));
        ep_name = g_coop.coop_report_to;
    } else {
        snprintf(buf, sizeof buf,
                 "COOP nav-report from=%s to=%s",
                 g_coop.page_url, url);
        ep_name = g_coop.coop_ro_report_to;
    }
    js_host_marker(buf);
    if (ep_name && ep_name[0]) {
        for (i = 0; i < g_coop.nendpoints; i++) {
            if (!ci_eq(g_coop.endpoints[i].name,
                       ep_name))
                continue;
            if (sw_host_resolve(
                    g_coop.page_url,
                    g_coop.endpoints[i].url,
                    g_nav_report.endpoint_url,
                    (int)sizeof
                        g_nav_report.endpoint_url) != 0)
                return;
            scopy(g_nav_report.page_url,
                  g_coop.page_url,
                  (int)sizeof g_nav_report.page_url);
            scopy(g_nav_report.blocked, url,
                  (int)sizeof g_nav_report.blocked);
            scopy(g_nav_report.disposition,
                  sever ? "enforce" : "report",
                  (int)sizeof
                      g_nav_report.disposition);
            g_nav_report.pending = 1;
            return;
        }
    }
}

void coop_page_begin(const char *url, const char *hdrs,
                     int hlen)
{
    char val[1024], tok[64];
    coop_nav_sever(url, hdrs, hlen);
    memset(&g_coop, 0, sizeof g_coop);
    scopy(g_coop.page_url, url,
          (int)sizeof g_coop.page_url);
    url_parse(url, &g_coop.page);
    origin_str(&g_coop.page, g_coop.origin,
               (int)sizeof g_coop.origin);
    g_coop.secure = secure_parts(&g_coop.page);
    if (hdr_get(hdrs, hlen,
                "cross-origin-opener-policy",
                val, (int)sizeof val) >= 0) {
        policy_value(val, tok, (int)sizeof tok,
                     g_coop.coop_report_to, 64);
        g_coop.coop = parse_coop(tok);
    }
    if (hdr_get(hdrs, hlen,
                "cross-origin-opener-policy-report-only",
                val, (int)sizeof val) >= 0) {
        policy_value(val, tok, (int)sizeof tok,
                     g_coop.coop_ro_report_to, 64);
        g_coop.coop_ro = parse_coop(tok);
    }
    if (hdr_get(hdrs, hlen,
                "cross-origin-embedder-policy",
                val, (int)sizeof val) >= 0) {
        policy_value(val, tok, (int)sizeof tok,
                     g_coop.coep_report_to, 64);
        g_coop.coep = parse_coep(tok);
    }
    if (hdr_get(hdrs, hlen,
                "cross-origin-embedder-policy-report-only",
                val, (int)sizeof val) >= 0) {
        policy_value(val, tok, (int)sizeof tok,
                     g_coop.coep_ro_report_to, 64);
        g_coop.coep_ro = parse_coep(tok);
    }
    if (hdr_get(hdrs, hlen, "reporting-endpoints",
                val, (int)sizeof val) >= 0)
        parse_reporting_endpoints(val);
    if (hdr_get(hdrs, hlen, "report-to",
                val, (int)sizeof val) >= 0)
        parse_report_to(val);
    g_coop.isolated = g_coop.secure &&
                      g_coop.coop == COOP_SAME_ORIGIN &&
                      g_coop.coep != COEP_NONE;
    if (g_coop.coop || g_coop.coop_ro || g_coop.coep ||
        g_coop.coep_ro) {
        char buf[384];
        snprintf(buf, sizeof buf,
                 "COOPCOEP policy coop=%s coop-ro=%s "
                 "coep=%s coep-ro=%s isolated=%d url=%s",
                 coop_name(g_coop.coop),
                 coop_name(g_coop.coop_ro),
                 coep_name(g_coop.coep),
                 coep_name(g_coop.coep_ro),
                 g_coop.isolated, url ? url : "");
        js_host_marker(buf);
    }
}
int coop_isolated(void)
{
    return g_coop.isolated;
}
int coop_coep_mode(void)
{
    return g_coop.coep;
}
int coop_credentialless(void)
{
    return g_coop.coep == COEP_CREDENTIALLESS;
}
int coop_url_cross_origin(const char *url)
{
    struct url_parts u;
    url_parse(url, &u);
    if (u.opaque) return 0;
    return !same_origin_parts(&u, &g_coop.page);
}

/* ---------- reports ---------- */
static void record_report(const char *type,
                          const char *endpoint,
                          const char *blocked,
                          const char *disposition,
                          const char *policy,
                          const char *dest)
{
    struct coop_report *r;
    if (!endpoint || !endpoint[0]) return;
    if (g_coop.nreports >= COOP_MAX_REPORTS) return;
    r = &g_coop.reports[g_coop.nreports++];
    memset(r, 0, sizeof *r);
    scopy(r->type, type, (int)sizeof r->type);
    scopy(r->endpoint, endpoint,
          (int)sizeof r->endpoint);
    scopy(r->blocked, blocked, (int)sizeof r->blocked);
    scopy(r->disposition, disposition,
          (int)sizeof r->disposition);
    scopy(r->policy, policy, (int)sizeof r->policy);
    scopy(r->dest, dest ? dest : "",
          (int)sizeof r->dest);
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
static void send_report(struct coop_report *r)
{
    char abs_url[512], body[2048];
    char e_page[700], e_blocked[700];
    int status = 0, hlen = 0, out_len = 0, i;
    char hdrs[64], final_url[512];
    char *out_body = 0;
    const char *ep_url = 0;
    r->sent = 1;
    for (i = 0; i < g_coop.nendpoints; i++)
        if (ci_eq(g_coop.endpoints[i].name,
                  r->endpoint))
            ep_url = g_coop.endpoints[i].url;
    if (!ep_url) return;
    if (sw_host_resolve(g_coop.page_url, ep_url,
                        abs_url,
                        (int)sizeof abs_url) != 0)
        return;
    json_escape(e_page, (int)sizeof e_page,
                g_coop.page_url);
    json_escape(e_blocked, (int)sizeof e_blocked,
                r->blocked);
    if (ci_eq(r->type, "coop"))
        snprintf(body, sizeof body,
                 "[{\"type\":\"coop\",\"age\":0,"
                 "\"url\":\"%s\","
                 "\"user_agent\":\"Mozilla/5.0 "
                 "(compatible; AlexPhoneOS/1.0; "
                 "ARM64) AlexBrowser/1.0\","
                 "\"body\":{\"disposition\":\"%s\","
                 "\"effectivePolicy\":\"%s\","
                 "\"previousResponseURL\":\"\","
                 "\"nextResponseURL\":\"%s\","
                 "\"property\":\"window.open\"}}]",
                 e_page, r->disposition, r->policy,
                 e_blocked);
    else
        snprintf(body, sizeof body,
                 "[{\"type\":\"coep\",\"age\":0,"
                 "\"url\":\"%s\","
                 "\"user_agent\":\"Mozilla/5.0 "
                 "(compatible; AlexPhoneOS/1.0; "
                 "ARM64) AlexBrowser/1.0\","
                 "\"body\":{\"blockedURL\":\"%s\","
                 "\"destination\":\"%s\","
                 "\"disposition\":\"%s\","
                 "\"effectivePolicy\":\"%s\"}}]",
                 e_page, e_blocked, r->dest,
                 r->disposition, r->policy);
    {
        struct fm_ctx fctx;
        fm_ctx_init(&fctx, g_coop.page_url,
                    fm_page_policy(), "no-cors", "empty",
                    0);
        fm_arm(&fctx);
    }
    if (sw_host_net_fetch(abs_url, "POST", 0, body,
                          (int)strlen(body),
                          "application/reports+json",
                          &status, hdrs,
                          (int)sizeof hdrs, &hlen,
                          &out_body, &out_len,
                          final_url,
                          (int)sizeof final_url) == 0) {
        char buf[160];
        snprintf(buf, sizeof buf,
                 "COOPCOEP report-sent type=%s "
                 "status=%d",
                 r->type, status);
        js_host_marker(buf);
    } else {
        js_host_marker("COOPCOEP report-send-failed");
    }
    fm_disarm();
    if (out_body) free(out_body);
}
/* RESIDUAL-S2: @font-face load gate. The CSS parser
   queues the resolved URL; the tick fetches it
   (no-cors shape, credentialless cookie omission)
   and runs the same CORP/COEP gate as other
   subresources. Font bytes are discarded - this
   engine renders no webfonts (stated), but the load
   and its gate are real. */
void coop_font_queue(const char *url)
{
    int i;
    if (!url || !url[0])
        return;
    for (i = 0; i < g_coop.nfonts; i++)
        if (ci_eq(g_coop.fonts[i].url, url))
            return;
    if (g_coop.nfonts >= 8)
        return;
    scopy(g_coop.fonts[g_coop.nfonts].url, url, 384);
    g_coop.fonts[g_coop.nfonts].done = 0;
    g_coop.nfonts++;
}
static void coop_font_fetch(int i)
{
    char *url = g_coop.fonts[i].url;
    char hdrs[2048], final_url[512], buf[640];
    char *body = 0;
    int status = 0, hlen = 0, blen = 0, rc, ok;
    g_coop.fonts[i].done = 1;
    ui_ck_suppress_set(coop_credentialless() &&
                       coop_url_cross_origin(url));
    {
        struct fm_ctx fctx;
        fm_ctx_init(&fctx, g_coop.page_url,
                    fm_page_policy(), "no-cors",
                    "font", 0);
        fm_arm(&fctx);
    }
    rc = sw_host_net_fetch(url, "GET", 0, 0, 0, 0,
                           &status, hdrs,
                           (int)sizeof hdrs, &hlen,
                           &body, &blen, final_url,
                           (int)sizeof final_url);
    fm_disarm();
    ui_ck_suppress_set(0);
    if (rc != 0 || status < 200 || status >= 400) {
        snprintf(buf, sizeof buf,
                 "COOPCOEP font fetch-failed url=%s "
                 "status=%d", url, status);
        js_host_marker(buf);
        free(body);
        return;
    }
    ok = coop_subresource_allow(
        "font", final_url[0] ? final_url : url,
        hdrs, hlen);
    snprintf(buf, sizeof buf,
             "COOPCOEP font %s url=%s status=%d",
             ok ? "allowed" : "blocked", url, status);
    js_host_marker(buf);
    free(body);
}
static void coop_nav_report_send(void)
{
    char body[2048], e_page[700], e_blocked[700];
    char hdrs[64], final_url[512], buf[160];
    char *out_body = 0;
    int status = 0, hlen = 0, out_len = 0;
    if (!g_nav_report.pending)
        return;
    g_nav_report.pending = 0;
    json_escape(e_page, (int)sizeof e_page,
                g_nav_report.page_url);
    json_escape(e_blocked, (int)sizeof e_blocked,
                g_nav_report.blocked);
    snprintf(body, sizeof body,
             "[{\"type\":\"coop\",\"age\":0,"
             "\"url\":\"%s\","
             "\"user_agent\":\"Mozilla/5.0 "
             "(compatible; AlexPhoneOS/1.0; "
             "ARM64) AlexBrowser/1.0\","
             "\"body\":{\"disposition\":\"%s\","
             "\"effectivePolicy\":\"same-origin\","
             "\"previousResponseURL\":\"%s\","
             "\"nextResponseURL\":\"%s\","
             "\"property\":\"navigation\"}}]",
             e_page, g_nav_report.disposition,
             e_page, e_blocked);
    {
        struct fm_ctx fctx;
        fm_ctx_init(&fctx, g_nav_report.page_url,
                    fm_page_policy(), "no-cors",
                    "empty", 0);
        fm_arm(&fctx);
    }
    if (sw_host_net_fetch(g_nav_report.endpoint_url,
                          "POST", 0, body,
                          (int)strlen(body),
                          "application/reports+json",
                          &status, hdrs,
                          (int)sizeof hdrs, &hlen,
                          &out_body, &out_len,
                          final_url,
                          (int)sizeof final_url) == 0) {
        snprintf(buf, sizeof buf,
                 "COOPCOEP report-sent type=coop "
                 "status=%d", status);
        js_host_marker(buf);
    }
    fm_disarm();
    free(out_body);
}
void coop_tick(void)
{
    int i;
    coop_nav_report_send();
    for (i = 0; i < g_coop.nfonts; i++)
        if (!g_coop.fonts[i].done)
            coop_font_fetch(i);
    for (i = 0; i < g_coop.nreports; i++)
        if (!g_coop.reports[i].sent)
            send_report(&g_coop.reports[i]);
}

/* ---------- CORP / COEP gates ---------- */
/* CORP value from response headers: 0 absent/invalid,
   1 same-origin, 2 same-site, 3 cross-origin */
static int corp_of(const char *hdrs, int hlen)
{
    char val[128], tok[64], rt[64];
    if (hdr_get(hdrs, hlen,
                "cross-origin-resource-policy",
                val, (int)sizeof val) < 0)
        return 0;
    policy_value(val, tok, (int)sizeof tok, rt,
                 (int)sizeof rt);
    if (ci_eq(tok, "same-origin")) return 1;
    if (ci_eq(tok, "same-site")) return 2;
    if (ci_eq(tok, "cross-origin")) return 3;
    return 0;
}
static int acao_ok(const char *hdrs, int hlen)
{
    char val[384];
    if (hdr_get(hdrs, hlen,
                "access-control-allow-origin",
                val, (int)sizeof val) < 0)
        return 0;
    return ci_eq(val, "*") ||
           ci_eq(val, g_coop.origin);
}
/* does CORP permit this cross-origin embed?
   1 = permitted, 0 = blocked by CORP itself,
   -1 = no CORP header (no opt-in) */
static int corp_permits(int corp,
                        const struct url_parts *u)
{
    if (corp == 3) return 1;
    if (corp == 2)
        return same_site_parts(u, &g_coop.page)
                   ? 1 : 0;
    if (corp == 1) return 0;
    return -1;
}

int coop_subresource_allow(const char *kind,
                           const char *url,
                           const char *hdrs, int hlen)
{
    struct url_parts u;
    int corp, permits;
    char buf[640];
    url_parse(url, &u);
    if (u.opaque) return 1;
    if (same_origin_parts(&u, &g_coop.page))
        return 1;
    corp = corp_of(hdrs, hlen);
    permits = corp_permits(corp, &u);
    if (permits == 0 &&
        g_coop.coep == COEP_CREDENTIALLESS) {
        /* RESIDUAL-S2: credentialless exempts CORP -
           the load rides without cookies instead */
        snprintf(buf, sizeof buf,
                 "COEP credentialless corp-exempt "
                 "kind=%s url=%s", kind, url);
        js_host_marker(buf);
        return 1;
    }
    if (permits == 0) {
        /* CORP enforces on its own, COEP or not */
        snprintf(buf, sizeof buf,
                 "CORP blocked kind=%s url=%s",
                 kind, url);
        js_host_marker(buf);
        if (g_coop.coep != COEP_NONE)
            record_report("coep",
                          g_coop.coep_report_to, url,
                          "enforce",
                          coep_name(g_coop.coep), kind);
        else if (g_coop.coep_ro != COEP_NONE)
            record_report("coep",
                          g_coop.coep_ro_report_to,
                          url, "report",
                          coep_name(g_coop.coep_ro),
                          kind);
        return 0;
    }
    if (permits == 1 || acao_ok(hdrs, hlen))
        return 1;
    /* cross-origin, no CORP opt-in, no CORS */
    if (g_coop.coep == COEP_REQUIRE_CORP) {
        snprintf(buf, sizeof buf,
                 "COEP blocked kind=%s url=%s",
                 kind, url);
        js_host_marker(buf);
        record_report("coep", g_coop.coep_report_to,
                      url, "enforce", "require-corp",
                      kind);
        return 0;
    }
    if (g_coop.coep_ro == COEP_REQUIRE_CORP) {
        snprintf(buf, sizeof buf,
                 "COEP report kind=%s url=%s",
                 kind, url);
        js_host_marker(buf);
        record_report("coep",
                      g_coop.coep_ro_report_to, url,
                      "report", "require-corp", kind);
    }
    return 1;
}

int coop_frame_allow(const char *url, const char *hdrs,
                     int hlen, int *child_isolated)
{
    struct url_parts u;
    int corp, permits, child_coep = COEP_NONE;
    char val[512], tok[64], rt[64], buf[640];
    url_parse(url, &u);
    if (child_isolated) *child_isolated = 0;
    if (u.opaque) return 1;
    if (hdr_get(hdrs, hlen,
                "cross-origin-embedder-policy",
                val, (int)sizeof val) >= 0) {
        policy_value(val, tok, (int)sizeof tok, rt,
                     (int)sizeof rt);
        child_coep = parse_coep(tok);
    }
    if (same_origin_parts(&u, &g_coop.page)) {
        if (child_isolated)
            *child_isolated = g_coop.isolated;
        return 1;
    }
    corp = corp_of(hdrs, hlen);
    permits = corp_permits(corp, &u);
    if (permits == 0 &&
        g_coop.coep == COEP_CREDENTIALLESS) {
        /* RESIDUAL-S2: credentialless frame loads
           without cookies; CORP does not block it */
        snprintf(buf, sizeof buf,
                 "COEP credentialless corp-exempt "
                 "kind=iframe url=%s", url);
        js_host_marker(buf);
        permits = 1;
    }
    if (permits == 0) {
        snprintf(buf, sizeof buf,
                 "CORP blocked kind=iframe url=%s",
                 url);
        js_host_marker(buf);
        if (g_coop.coep != COEP_NONE)
            record_report("coep",
                          g_coop.coep_report_to, url,
                          "enforce",
                          coep_name(g_coop.coep),
                          "iframe");
        return 0;
    }
    if (g_coop.coep == COEP_REQUIRE_CORP &&
        permits != 1 && child_coep == COEP_NONE) {
        snprintf(buf, sizeof buf,
                 "COEP blocked kind=iframe url=%s",
                 url);
        js_host_marker(buf);
        record_report("coep", g_coop.coep_report_to,
                      url, "enforce", "require-corp",
                      "iframe");
        return 0;
    }
    if (g_coop.coep_ro == COEP_REQUIRE_CORP &&
        g_coop.coep != COEP_REQUIRE_CORP &&
        permits != 1 && child_coep == COEP_NONE) {
        snprintf(buf, sizeof buf,
                 "COEP report kind=iframe url=%s",
                 url);
        js_host_marker(buf);
        record_report("coep",
                      g_coop.coep_ro_report_to, url,
                      "report", "require-corp",
                      "iframe");
    }
    if (child_isolated)
        *child_isolated = g_coop.isolated &&
                          child_coep != COEP_NONE;
    return 1;
}

/* ---------- JS surface: window.open proxy ---------- */
static int coop_probe_target_coop(const char *url);
static JSValue security_error(JSContext *ctx,
                              const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx,
                                   "SecurityError"));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return JS_Throw(ctx, e);
}
static struct coop_popup *popup_of(int magic)
{
    if (magic < 0 || magic >= COOP_MAX_POPUPS)
        return 0;
    if (!g_coop.popups[magic].used) return 0;
    return &g_coop.popups[magic];
}
static JSValue pop_closed_get(JSContext *ctx,
                              JSValueConst t, int magic)
{
    struct coop_popup *P = popup_of(magic);
    (void)t;
    return JS_NewBool(ctx, !P || P->closed);
}
static JSValue pop_opener_get(JSContext *ctx,
                              JSValueConst t, int magic)
{
    struct coop_popup *P = popup_of(magic);
    (void)t;
    if (!P || P->severed || P->closed)
        return JS_NULL;
    return JS_DupValue(ctx, g_coop.glob);
}
static JSValue pop_name_get(JSContext *ctx,
                            JSValueConst t, int magic)
{
    struct coop_popup *P = popup_of(magic);
    (void)t;
    if (!P || P->severed)
        return JS_NewString(ctx, "");
    return JS_NewString(ctx, P->name);
}
static JSValue pop_loc_get(JSContext *ctx,
                           JSValueConst t, int magic)
{
    struct coop_popup *P = popup_of(magic);
    (void)t;
    if (!P) return JS_NULL;
    return JS_DupValue(ctx, P->loc);
}
static JSValue pop_href_get(JSContext *ctx,
                            JSValueConst t, int magic)
{
    struct coop_popup *P = popup_of(magic);
    (void)t;
    if (!P) return JS_NewString(ctx, "about:blank");
    if (P->severed)
        return security_error(
            ctx,
            "Blocked a frame with origin "
            "\"null\" from accessing a "
            "cross-origin frame.");
    return JS_NewString(ctx,
                        P->url[0] ? P->url
                                  : "about:blank");
}
static JSValue pop_href_set(JSContext *ctx,
                            JSValueConst t,
                            JSValueConst val, int magic)
{
    struct coop_popup *P = popup_of(magic);
    const char *s;
    (void)t;
    if (!P || P->closed) return JS_UNDEFINED;
    s = JS_ToCString(ctx, val);
    if (s) {
        char abs[512], buf[640];
        if (sw_host_resolve(g_coop.page_url, s, abs,
                            (int)sizeof abs) == 0)
            scopy(P->url, abs, (int)sizeof P->url);
        else
            scopy(P->url, s, (int)sizeof P->url);
        snprintf(buf, sizeof buf,
                 "COOP popup-navigate url=%s "
                 "(document not loaded, stated)",
                 P->url);
        js_host_marker(buf);
        /* RESIDUAL-S2: navigating the popup to a
           cross-origin COOP same-origin document
           severs the opener relationship */
        if (coop_url_cross_origin(P->url) &&
            (g_coop.coop == COOP_SAME_ORIGIN ||
             coop_probe_target_coop(P->url) ==
                 COOP_SAME_ORIGIN)) {
            P->severed = 1;
            snprintf(buf, sizeof buf,
                     "COOP severed-by-navigation "
                     "url=%s", P->url);
            js_host_marker(buf);
        }
        JS_FreeCString(ctx, s);
    }
    return JS_UNDEFINED;
}
static JSValue pop_close(JSContext *ctx,
                         JSValueConst t, int argc,
                         JSValueConst *argv,
                         int magic)
{
    struct coop_popup *P = popup_of(magic);
    (void)t; (void)argc; (void)argv;
    if (P) P->closed = 1;
    return JS_UNDEFINED;
}
static JSValue pop_noop(JSContext *ctx, JSValueConst t,
                        int argc, JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    return JS_UNDEFINED;
}
static JSValue pop_post_message(JSContext *ctx,
                                JSValueConst t,
                                int argc,
                                JSValueConst *argv,
                                int magic)
{
    struct coop_popup *P = popup_of(magic);
    char buf[512];
    (void)t; (void)argc; (void)argv;
    /* the popup document never loads, so there is no
       listener to deliver to (stated) */
    snprintf(buf, sizeof buf,
             "COOP popup-postMessage url=%s "
             "severed=%d (not delivered, stated)",
             P ? P->url : "", P ? P->severed : 0);
    js_host_marker(buf);
    return JS_UNDEFINED;
}
static void def_getset(JSContext *ctx, JSValue obj,
                       const char *name,
                       void *get, void *set, int magic)
{
    JSAtom at = JS_NewAtom(ctx, name);
    JS_DefinePropertyGetSet(
        ctx, obj, at,
        get ? JS_NewCFunctionMagic(
                  ctx, (JSCFunctionMagic *)get,
                  "get", 0, JS_CFUNC_getter_magic,
                  magic)
            : JS_UNDEFINED,
        set ? JS_NewCFunctionMagic(
                  ctx, (JSCFunctionMagic *)set,
                  "set", 1, JS_CFUNC_setter_magic,
                  magic)
            : JS_UNDEFINED,
        JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
}
static JSValue build_popup(JSContext *ctx, int idx)
{
    struct coop_popup *P = &g_coop.popups[idx];
    JSValue obj = JS_NewObject(ctx);
    JSValue loc = JS_NewObject(ctx);
    P->obj = obj;
    P->loc = loc;
    def_getset(ctx, loc, "href", pop_href_get,
               pop_href_set, idx);
    JS_SetPropertyStr(
        ctx, loc, "assign",
        JS_NewCFunctionMagic(ctx, pop_post_message,
                             "assign", 1,
                             JS_CFUNC_generic_magic,
                             idx));
    def_getset(ctx, obj, "closed", pop_closed_get, 0,
               idx);
    def_getset(ctx, obj, "opener", pop_opener_get, 0,
               idx);
    def_getset(ctx, obj, "name", pop_name_get, 0, idx);
    def_getset(ctx, obj, "location", pop_loc_get, 0,
               idx);
    JS_SetPropertyStr(
        ctx, obj, "close",
        JS_NewCFunctionMagic(ctx, pop_close, "close",
                             0, JS_CFUNC_generic_magic,
                             idx));
    JS_SetPropertyStr(
        ctx, obj, "postMessage",
        JS_NewCFunctionMagic(ctx, pop_post_message,
                             "postMessage", 1,
                             JS_CFUNC_generic_magic,
                             idx));
    JS_SetPropertyStr(ctx, obj, "focus",
                      JS_NewCFunction(ctx, pop_noop,
                                      "focus", 0));
    JS_SetPropertyStr(ctx, obj, "blur",
                      JS_NewCFunction(ctx, pop_noop,
                                      "blur", 0));
    JS_SetPropertyStr(ctx, obj, "window",
                      JS_DupValue(ctx, obj));
    JS_SetPropertyStr(ctx, obj, "self",
                      JS_DupValue(ctx, obj));
    JS_SetPropertyStr(ctx, obj, "frames",
                      JS_DupValue(ctx, obj));
    JS_SetPropertyStr(ctx, obj, "length",
                      JS_NewInt32(ctx, 0));
    return obj;
}

/* RESIDUAL-S2: probe a cross-origin popup target's
   own COOP with a header prefetch (body discarded,
   document not loaded - stated). Returns the COOP_*
   value, or -1 when the probe failed (the opener
   policy alone then decides, as before). */
static int coop_probe_target_coop(const char *url)
{
    char hdrs[2048], final_url[512], val[512];
    char tok[64], rt[64], buf[640];
    char *body = 0;
    int status = 0, hlen = 0, blen = 0, rc;
    int target = COOP_UNSAFE_NONE;
    {
        struct fm_ctx fctx;
        fm_ctx_init(&fctx, g_coop.page_url,
                    fm_page_policy(), "no-cors",
                    "empty", 0);
        fm_arm(&fctx);
    }
    rc = sw_host_net_fetch(url, "GET", 0, 0, 0, 0,
                           &status, hdrs,
                           (int)sizeof hdrs, &hlen,
                           &body, &blen, final_url,
                           (int)sizeof final_url);
    fm_disarm();
    free(body);
    if (rc != 0 || status < 200 || status >= 400) {
        snprintf(buf, sizeof buf,
                 "COOP probe-failed url=%s status=%d",
                 url, status);
        js_host_marker(buf);
        return -1;
    }
    if (hdr_get(hdrs, hlen,
                "cross-origin-opener-policy",
                val, (int)sizeof val) >= 0) {
        policy_value(val, tok, (int)sizeof tok, rt,
                     (int)sizeof rt);
        target = parse_coop(tok);
    }
    snprintf(buf, sizeof buf,
             "COOP probe url=%s target-coop=%s",
             url, coop_name(target));
    js_host_marker(buf);
    return target;
}
static JSValue coop_open(JSContext *ctx,
                         JSValueConst t, int argc,
                         JSValueConst *argv)
{
    char url[512], name[64], features[256];
    const char *s;
    int i, idx = -1, noopener = 0, xo, severed = 0;
    int target_coop = -1;
    struct coop_popup *P;
    char buf[768];
    (void)t;
    url[0] = 0;
    scopy(name, "_blank", (int)sizeof name);
    features[0] = 0;
    if (argc > 0 && !JS_IsUndefined(argv[0]) &&
        !JS_IsNull(argv[0])) {
        s = JS_ToCString(ctx, argv[0]);
        if (s) {
            scopy(url, s, (int)sizeof url);
            JS_FreeCString(ctx, s);
        }
    }
    if (argc > 1 && !JS_IsUndefined(argv[1]) &&
        !JS_IsNull(argv[1])) {
        s = JS_ToCString(ctx, argv[1]);
        if (s) {
            if (s[0]) scopy(name, s, (int)sizeof name);
            JS_FreeCString(ctx, s);
        }
    }
    if (argc > 2 && !JS_IsUndefined(argv[2]) &&
        !JS_IsNull(argv[2])) {
        s = JS_ToCString(ctx, argv[2]);
        if (s) {
            scopy(features, s, (int)sizeof features);
            JS_FreeCString(ctx, s);
        }
    }
    if (ci_eq(name, "_self") || ci_eq(name, "_top") ||
        ci_eq(name, "_parent")) {
        snprintf(buf, sizeof buf,
                 "COOP open-self url=%s "
                 "(no navigation, stated)", url);
        js_host_marker(buf);
        return JS_DupValue(ctx, g_coop.glob);
    }
    /* features: comma/space separated tokens, some
       with =value; noopener/noreferrer sever and the
       return value is null (spec) */
    {
        const char *p = features;
        while (*p) {
            char tok[64];
            int n = 0;
            while (*p && (is_ws(*p) || *p == ','))
                p++;
            while (*p && !is_ws(*p) && *p != ',' &&
                   *p != '=' && n < 63)
                tok[n++] = *p++;
            tok[n] = 0;
            while (*p && !is_ws(*p) && *p != ',')
                p++;
            if (ci_eq(tok, "noopener") ||
                ci_eq(tok, "noreferrer"))
                noopener = 1;
        }
    }
    /* resolve the target for the origin decision */
    {
        char abs[512];
        if (url[0] &&
            sw_host_resolve(g_coop.page_url, url, abs,
                            (int)sizeof abs) == 0)
            scopy(url, abs, (int)sizeof url);
    }
    xo = url[0] && coop_url_cross_origin(url);
    if (xo && !noopener)
        target_coop = coop_probe_target_coop(url);
    /* named-window reuse */
    if (!ci_eq(name, "_blank")) {
        for (i = 0; i < COOP_MAX_POPUPS; i++) {
            P = &g_coop.popups[i];
            if (P->used && !P->closed &&
                ci_eq(P->name, name)) {
                if (url[0])
                    scopy(P->url, url,
                          (int)sizeof P->url);
                if (xo &&
                    (g_coop.coop == COOP_SAME_ORIGIN ||
                     target_coop == COOP_SAME_ORIGIN))
                    P->severed = 1;
                snprintf(buf, sizeof buf,
                         "COOP open-reuse name=%s "
                         "url=%s", name, P->url);
                js_host_marker(buf);
                return JS_DupValue(ctx, P->obj);
            }
        }
    }
    for (i = 0; i < COOP_MAX_POPUPS; i++)
        if (!g_coop.popups[i].used ||
            g_coop.popups[i].closed) {
            idx = i;
            break;
        }
    if (idx < 0) {
        js_host_marker("COOP open-cap");
        return JS_NULL;
    }
    P = &g_coop.popups[idx];
    if (P->used) {
        JS_FreeValue(ctx, P->obj);
        JS_FreeValue(ctx, P->loc);
    }
    memset(P, 0, sizeof *P);
    P->used = 1;
    P->obj = JS_UNDEFINED;
    P->loc = JS_UNDEFINED;
    scopy(P->url, url, (int)sizeof P->url);
    scopy(P->name, ci_eq(name, "_blank") ? "" : name,
          (int)sizeof P->name);
    if (noopener)
        severed = 1;
    else if (xo && g_coop.coop == COOP_SAME_ORIGIN)
        severed = 1;
    else if (xo && target_coop == COOP_SAME_ORIGIN)
        severed = 1; /* target's own COOP severs,
                        allow-popups included */
    P->severed = severed;
    build_popup(ctx, idx);
    snprintf(buf, sizeof buf,
             "COOP open url=%s name=%s xo=%d "
             "severed=%d noopener=%d",
             url, name, xo, severed, noopener);
    js_host_marker(buf);
    if (xo && g_coop.coop == COOP_SAME_ORIGIN) {
        record_report("coop", g_coop.coop_report_to,
                      url, "enforce", "same-origin",
                      "window.open");
        snprintf(buf, sizeof buf,
                 "COOP severed url=%s", url);
        js_host_marker(buf);
    } else if (xo &&
               target_coop == COOP_SAME_ORIGIN) {
        record_report("coop", g_coop.coop_report_to,
                      url, "enforce", "same-origin",
                      "window.open");
        snprintf(buf, sizeof buf,
                 "COOP severed-by-target url=%s", url);
        js_host_marker(buf);
    } else if (xo &&
               g_coop.coop_ro == COOP_SAME_ORIGIN) {
        record_report("coop",
                      g_coop.coop_ro_report_to, url,
                      "report", "same-origin",
                      "window.open");
        snprintf(buf, sizeof buf,
                 "COOP report url=%s", url);
        js_host_marker(buf);
    }
    if (noopener)
        return JS_NULL;
    return JS_DupValue(ctx, P->obj);
}

void coop_install(JSContext *ctx, JSRuntime *rt,
                  JSValue glob, const char *url)
{
    (void)rt;
    (void)url;
    g_coop.js_ctx = ctx;
    g_coop.glob = JS_DupValue(ctx, glob);
    /* truthful isolation (worker.c installed a
       hardcoded true before this step) */
    JS_SetPropertyStr(ctx, glob, "crossOriginIsolated",
                      JS_NewBool(ctx,
                                 g_coop.isolated));
    if (!g_coop.isolated) {
        /* SharedArrayBuffer is only exposed to
           cross-origin isolated agents */
        JSAtom at = JS_NewAtom(ctx,
                               "SharedArrayBuffer");
        JS_DeleteProperty(ctx, glob, at, 0);
        JS_FreeAtom(ctx, at);
    }
    JS_SetPropertyStr(ctx, glob, "open",
                      JS_NewCFunction(ctx, coop_open,
                                      "open", 1));
    JS_SetPropertyStr(ctx, glob, "opener", JS_NULL);
}
void coop_end_page(void)
{
    JSContext *ctx = g_coop.js_ctx;
    int i;
    if (ctx) {
        for (i = 0; i < COOP_MAX_POPUPS; i++) {
            struct coop_popup *P = &g_coop.popups[i];
            if (!P->used) continue;
            JS_FreeValue(ctx, P->obj);
            JS_FreeValue(ctx, P->loc);
            P->used = 0;
            P->obj = JS_UNDEFINED;
            P->loc = JS_UNDEFINED;
        }
        if (!JS_IsUndefined(g_coop.glob))
            JS_FreeValue(ctx, g_coop.glob);
    }
    g_coop.glob = JS_UNDEFINED;
    g_coop.js_ctx = 0;
}
void *coop_live_table(int *size)
{
    *size = (int)sizeof g_coop;
    return &g_coop;
}
