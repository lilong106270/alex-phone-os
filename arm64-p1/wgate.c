/* wgate.c - WGATE-S1/S2: worker / service-worker realm
 * fetch gate. See wgate.h for the stated subset.
 *
 * Compiled in the BUILD_UI float group beside
 * worker.c / sw.c; plain C only, no QuickJS. The
 * synchronous host fetch (ui.c sw_host_net_fetch) is
 * the transport, exactly as the ungated worker fetch
 * used it; this layer decides what may ride it, arms
 * the FETCHMETA context and the cookie-suppression
 * switch around each leg, and validates what comes
 * back before the realm sees it.
 *
 * Gate order mirrors the page realm (jsrun.c): CSP
 * connect-src first, then mode same-origin refusal,
 * the Permissions-Policy private-network check, the
 * CORS/PNA preflight when one is owed (WGATE-S2:
 * cache first), then the actual request with Origin
 * injected, then the response ACAO / opaque / COEP
 * decision. WGATE-S2 walks redirects itself, so
 * that whole order re-runs on every hop. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "wgate.h"
#include "csp.h"      /* CSP-S1 */
#include "pna.h"      /* PNA-S1 */
#include "permpol.h"  /* PERMPOL-S1 */
#include "fetchmeta.h" /* FETCHMETA-S1 */
#include "coopcoep.h" /* COOPCOEP-S1 */

extern void *malloc(size_t);
extern void free(void *);
extern void js_host_marker(const char *text);
/* ui.c synchronous network + cookie suppression +
 * preflight no-redirect arm (WGATE-S1) */
extern int sw_host_net_fetch(const char *url,
                             const char *method,
                             const char *hdrtext,
                             const char *body, int blen,
                             const char *ctype, int *status,
                             char *hdrs, int hdrcap,
                             int *hlen, char **out_body,
                             int *out_len, char *final_url,
                             int final_cap);
extern void ui_ck_suppress_set(int v);
/* worker.c blob registry (WGATE-S11): bytes + type */
extern int wk_blob_url_lookup2(const char *url,
                               char **out, int *out_len,
                               char *type, int tcap);
extern void ui_net_no_redirect_set(int v);

/* ---------- small utils ---------- */
static void wg_scopy(char *dst, const char *src, int cap)
{
    int i = 0;
    if (cap <= 0)
        return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}
static int wg_slen(const char *s)
{
    int n = 0;
    while (s && s[n])
        n++;
    return n;
}
static int wg_lower(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}
static int wg_eq(const char *a, const char *b)
{
    return a && b && strcmp(a, b) == 0;
}
static int wg_ci_eq(const char *a, const char *b)
{
    while (*a && *b) {
        if (wg_lower((unsigned char)*a) !=
            wg_lower((unsigned char)*b))
            return 0;
        a++;
        b++;
    }
    return *a == *b;
}
static int wg_ci_eqn(const char *a, int an, const char *b)
{
    int i;
    for (i = 0; i < an; i++) {
        if (!b[i] ||
            wg_lower((unsigned char)a[i]) !=
                wg_lower((unsigned char)b[i]))
            return 0;
    }
    return b[an] == 0;
}
static void wg_marker(const char *what, const char *url)
{
    char buf[640];
    snprintf(buf, sizeof buf, "wgate %s url=%s", what,
             url ? url : "");
    js_host_marker(buf);
}

int wg_parse_mode(const char *s)
{
    if (wg_eq(s, "cors"))
        return WG_MODE_CORS;
    if (wg_eq(s, "no-cors"))
        return WG_MODE_NOCORS;
    if (wg_eq(s, "same-origin"))
        return WG_MODE_SAMEORIGIN;
    return -1;
}
int wg_parse_cred(const char *s)
{
    if (wg_eq(s, "same-origin"))
        return WG_CRED_SAMEORIGIN;
    if (wg_eq(s, "omit"))
        return WG_CRED_OMIT;
    if (wg_eq(s, "include"))
        return WG_CRED_INCLUDE;
    return -1;
}
int wg_parse_redir(const char *s)
{
    if (wg_eq(s, "follow"))
        return WG_REDIR_FOLLOW;
    if (wg_eq(s, "manual"))
        return WG_REDIR_MANUAL;
    if (wg_eq(s, "error"))
        return WG_REDIR_ERROR;
    return -1;
}
const char *wg_redir_name(int redir)
{
    return redir == WG_REDIR_MANUAL ? "manual"
           : redir == WG_REDIR_ERROR ? "error"
                                     : "follow";
}
const char *wg_mode_name(int mode)
{
    return mode == WG_MODE_NOCORS ? "no-cors"
           : mode == WG_MODE_SAMEORIGIN ? "same-origin"
                                        : "cors";
}
const char *wg_cred_name(int cred)
{
    return cred == WG_CRED_OMIT ? "omit"
           : cred == WG_CRED_INCLUDE ? "include"
                                     : "same-origin";
}

/* identical rule to jsrun.c cors_origin_of */
void wg_origin_of(const char *url, char *out, int cap)
{
    const char *p = url, *auth;
    int n = 0, https = 0, alen;
    if (cap <= 0)
        return;
    out[0] = 0;
    if (!url) {
        wg_scopy(out, "null", cap);
        return;
    }
    /* WGATE-S11: blob: carries its creator origin */
    if (wg_lower((unsigned char)url[0]) == 'b' &&
        wg_lower((unsigned char)url[1]) == 'l' &&
        wg_lower((unsigned char)url[2]) == 'o' &&
        wg_lower((unsigned char)url[3]) == 'b' &&
        url[4] == ':') {
        wg_origin_of(url + 5, out, cap);
        return;
    }
    while (p[n] && p[n] != ':' && n < 8)
        n++;
    if (p[n] != ':' || p[n + 1] != '/' || p[n + 2] != '/' ||
        !(n == 4 || n == 5)) {
        wg_scopy(out, "null", cap);
        return;
    }
    {
        char sch[8];
        int i;
        for (i = 0; i < n; i++)
            sch[i] = (char)wg_lower((unsigned char)p[i]);
        sch[n] = 0;
        if (strcmp(sch, "http") == 0)
            https = 0;
        else if (strcmp(sch, "https") == 0)
            https = 1;
        else {
            wg_scopy(out, "null", cap);
            return;
        }
        auth = p + n + 3;
        alen = 0;
        while (auth[alen] && auth[alen] != '/' &&
               auth[alen] != '?' && auth[alen] != '#')
            alen++;
        {
            int at = -1, i2;
            for (i2 = 0; i2 < alen; i2++)
                if (auth[i2] == '@')
                    at = i2;
            if (at >= 0) {
                auth += at + 1;
                alen -= at + 1;
            }
        }
        if (!https && alen > 3 &&
            auth[alen - 3] == ':' && auth[alen - 2] == '8' &&
            auth[alen - 1] == '0')
            alen -= 3;
        if (https && alen > 4 && auth[alen - 4] == ':' &&
            auth[alen - 3] == '4' && auth[alen - 2] == '4' &&
            auth[alen - 1] == '3')
            alen -= 4;
        if (alen <= 0 || n + 3 + alen >= cap) {
            wg_scopy(out, "null", cap);
            return;
        }
        {
            int o = 0, i3;
            for (i3 = 0; i3 < n; i3++)
                out[o++] = sch[i3];
            out[o++] = ':';
            out[o++] = '/';
            out[o++] = '/';
            for (i3 = 0; i3 < alen; i3++)
                out[o++] =
                    (char)wg_lower((unsigned char)auth[i3]);
            out[o] = 0;
        }
    }
}
/* 1 when url's origin differs from the worker origin;
 * data:/other opaque schemes read same here - the
 * WGATE-S11 non-http gate decides them explicitly,
 * and blob: compares by its creator origin */
static int wg_is_xo(const char *url, const char *origin)
{
    char o[320];
    wg_origin_of(url, o, (int)sizeof o);
    if (strcmp(o, "null") == 0)
        return 0;
    return strcmp(o, origin) != 0;
}

/* ---------- header block helpers ---------- */
/* find a header value in a raw block (line-anchored,
 * case-insensitive); returns value length or -1 */
static int wg_hdr_find(const char *hdrs, int hlen,
                       const char *name, char *out,
                       int cap)
{
    int nl = wg_slen(name);
    int i = 0;
    if (!hdrs)
        return -1;
    while (i < hlen) {
        int ls = i, le;
        while (i < hlen && hdrs[i] != '\n')
            i++;
        le = i;
        if (i < hlen)
            i++;
        while (le > ls &&
               (hdrs[le - 1] == '\r' ||
                hdrs[le - 1] == '\n'))
            le--;
        if (le - ls > nl && hdrs[ls + nl] == ':' &&
            wg_ci_eqn(hdrs + ls, nl, name)) {
            int vs = ls + nl + 1, vl;
            while (vs < le &&
                   (hdrs[vs] == ' ' || hdrs[vs] == '\t'))
                vs++;
            vl = le - vs;
            if (vl >= cap)
                vl = cap - 1;
            memcpy(out, hdrs + vs, (size_t)vl);
            out[vl] = 0;
            return vl;
        }
    }
    return -1;
}
/* comma-separated header value contains token
 * (case-insensitive, blanks trimmed) */
static int wg_list_has(const char *list, const char *tok)
{
    int tl = wg_slen(tok);
    const char *p = list;
    if (!list)
        return 0;
    while (*p) {
        const char *e;
        int n, i, ok = 1;
        while (*p == ' ' || *p == '\t' || *p == ',')
            p++;
        e = p;
        while (*e && *e != ',')
            e++;
        n = (int)(e - p);
        while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t'))
            n--;
        if (n == tl) {
            for (i = 0; i < n; i++)
                if (wg_lower((unsigned char)p[i]) !=
                    wg_lower((unsigned char)tok[i]))
                    ok = 0;
            if (ok)
                return 1;
        }
        p = *e ? e + 1 : e;
    }
    return 0;
}

/* ---------- CORS classification (jsrun.c rules) --- */
static int wg_forbidden_req_hdr(const char *name, int nl)
{
    static const char *bad[] = {
        "accept-charset", "accept-encoding",
        "access-control-request-headers",
        "access-control-request-method",
        "access-control-request-private-network",
        "connection",
        "content-length", "cookie", "cookie2", "date",
        "dnt", "expect", "host", "keep-alive", "origin",
        "referer", "te", "trailer",
        "transfer-encoding", "upgrade", "via"
    };
    int i;
    if (nl > 6 && wg_ci_eqn(name, 6, "proxy-"))
        return 1;
    if (nl > 4 && wg_ci_eqn(name, 4, "sec-"))
        return 1;
    for (i = 0; i < (int)(sizeof bad / sizeof bad[0]); i++)
        if (wg_ci_eqn(name, nl, bad[i]))
            return 1;
    return 0;
}
static int wg_safe_val(const char *v, int vn)
{
    int i;
    for (i = 0; i < vn; i++) {
        unsigned char c = (unsigned char)v[i];
        if (c < 0x20 || c == 0x7f)
            return 0;
        if (c == '"' || c == '(' || c == ')' || c == ':' ||
            c == '<' || c == '>' || c == '?' || c == '@' ||
            c == '[' || c == '\\' || c == ']' || c == '^' ||
            c == '{' || c == '}')
            return 0;
    }
    return 1;
}
static int wg_ct_simple(const char *ct, int cn)
{
    char ess[128];
    int n = 0;
    while (n < cn && ct[n] != ';' && n < 127) {
        ess[n] = (char)wg_lower((unsigned char)ct[n]);
        n++;
    }
    while (n > 0 && (ess[n - 1] == ' ' || ess[n - 1] == '\t'))
        n--;
    ess[n] = 0;
    return strcmp(ess, "application/x-www-form-urlencoded") == 0 ||
           strcmp(ess, "multipart/form-data") == 0 ||
           strcmp(ess, "text/plain") == 0;
}
static int wg_range_simple(const char *v, int vn)
{
    /* single range: bytes=N- or bytes=N-M (stated) */
    int i = 6, digits = 0;
    if (vn < 8 ||
        !(wg_lower((unsigned char)v[0]) == 'b' &&
          wg_lower((unsigned char)v[1]) == 'y' &&
          wg_lower((unsigned char)v[2]) == 't' &&
          wg_lower((unsigned char)v[3]) == 'e' &&
          wg_lower((unsigned char)v[4]) == 's' &&
          v[5] == '='))
        return 0;
    while (i < vn && v[i] >= '0' && v[i] <= '9') {
        i++;
        digits++;
    }
    if (!digits || i >= vn || v[i] != '-')
        return 0;
    i++;
    while (i < vn && v[i] >= '0' && v[i] <= '9')
        i++;
    return i == vn;
}
static int wg_hdr_safelisted(const char *name, int nl,
                             const char *val, int vn)
{
    if (wg_ci_eqn(name, nl, "accept") ||
        wg_ci_eqn(name, nl, "accept-language") ||
        wg_ci_eqn(name, nl, "content-language"))
        return wg_safe_val(val, vn);
    if (wg_ci_eqn(name, nl, "content-type"))
        return wg_ct_simple(val, vn);
    if (wg_ci_eqn(name, nl, "range"))
        return wg_range_simple(val, vn);
    return 0;
}
static int wg_method_simple(const char *m)
{
    return wg_eq(m, "GET") || wg_eq(m, "HEAD") ||
           wg_eq(m, "POST");
}

/* Rebuild the author header block with forbidden
 * names stripped (and, for no-cors, every
 * non-safelisted header - the page rule), listing the
 * surviving non-safelisted names (lowercase,
 * comma-joined, insertion order - stated) into
 * nonsafe. Returns 1 when the request stays simple
 * on headers alone. out/nonsafe are caller buffers. */
static int wg_clean_headers(const char *hdrtext, int mode,
                            char *out, int cap,
                            char *nonsafe, int ncap)
{
    int simple = 1, o = 0, no = 0;
    const char *p = hdrtext;
    out[0] = 0;
    nonsafe[0] = 0;
    if (!p)
        return 1;
    while (*p) {
        const char *eol = strchr(p, '\n');
        int linelen = eol ? (int)(eol - p) : wg_slen(p);
        int ll = linelen, colon = -1, i;
        while (ll > 0 && p[ll - 1] == '\r')
            ll--;
        for (i = 0; i < ll; i++)
            if (p[i] == ':') {
                colon = i;
                break;
            }
        if (colon > 0) {
            const char *val = p + colon + 1;
            int vn = ll - colon - 1;
            int safe;
            while (vn > 0 && (*val == ' ' || *val == '\t')) {
                val++;
                vn--;
            }
            safe = wg_hdr_safelisted(p, colon, val, vn);
            if (wg_forbidden_req_hdr(p, colon) ||
                (mode == WG_MODE_NOCORS && !safe)) {
                /* stripped: never reaches the wire */
            } else {
                if (o + ll + 3 < cap) {
                    memcpy(out + o, p, (size_t)ll);
                    o += ll;
                    out[o++] = '\r';
                    out[o++] = '\n';
                    out[o] = 0;
                }
                if (!safe) {
                    simple = 0;
                    if (no > 0 && no < ncap - 2)
                        nonsafe[no++] = ',';
                    for (i = 0; i < colon && no < ncap - 1;
                         i++)
                        nonsafe[no++] = (char)wg_lower(
                            (unsigned char)p[i]);
                    nonsafe[no] = 0;
                }
            }
        }
        if (!eol)
            break;
        p = eol + 1;
    }
    return simple;
}

/* the CORS check on a response header block:
 * Allow-Origin must be * (non-credentialed only) or
 * the exact worker origin; credentialed also needs
 * Allow-Credentials: true (jsrun.c cors_acao_ok) */
static int wg_acao_ok(const char *hdrs, int hlen,
                      int cred_include,
                      const char *origin)
{
    char acao[512], acac[64];
    if (wg_hdr_find(hdrs, hlen,
                    "access-control-allow-origin", acao,
                    (int)sizeof acao) < 0)
        return 0;
    if (strcmp(acao, "*") == 0) {
        if (cred_include)
            return 0;
    } else if (strcmp(acao, origin) != 0) {
        return 0;
    }
    if (cred_include) {
        if (wg_hdr_find(hdrs, hlen,
                        "access-control-allow-credentials",
                        acac, (int)sizeof acac) < 0 ||
            !wg_ci_eq(acac, "true"))
            return 0;
    }
    return 1;
}

int wg_filter_headers(const char *hdrs, int hlen,
                      int xo, int cred, int opaque,
                      char *out, int cap)
{
    static const char *safe[] = {
        "cache-control", "content-language",
        "content-length", "content-type", "expires",
        "last-modified", "pragma"
    };
    char aceh[512];
    int have_aceh = 0, o = 0, i = 0;
    if (cap <= 0)
        return 0;
    out[0] = 0;
    if (!hdrs || opaque)
        return 0;
    if (xo)
        have_aceh =
            wg_hdr_find(hdrs, hlen,
                        "access-control-expose-headers",
                        aceh, (int)sizeof aceh) >= 0;
    while (i < hlen) {
        int ls = i, le, colon = -1, k, vis;
        while (i < hlen && hdrs[i] != '\n')
            i++;
        le = i;
        if (i < hlen)
            i++;
        while (le > ls &&
               (hdrs[le - 1] == '\r' ||
                hdrs[le - 1] == '\n'))
            le--;
        for (k = ls; k < le; k++)
            if (hdrs[k] == ':') {
                colon = k;
                break;
            }
        if (colon <= ls)
            continue;
        if (wg_ci_eqn(hdrs + ls, colon - ls, "set-cookie") ||
            wg_ci_eqn(hdrs + ls, colon - ls, "set-cookie2"))
            continue; /* never script-visible */
        vis = !xo;
        if (xo) {
            char name[64];
            int nl = colon - ls;
            if (nl > 63)
                nl = 63;
            memcpy(name, hdrs + ls, (size_t)nl);
            name[nl] = 0;
            for (k = 0;
                 k < (int)(sizeof safe / sizeof safe[0]);
                 k++)
                if (wg_ci_eq(name, safe[k]))
                    vis = 1;
            if (!vis && have_aceh &&
                (wg_list_has(aceh, name) ||
                 (cred != WG_CRED_INCLUDE &&
                  wg_list_has(aceh, "*"))))
                vis = 1;
        }
        if (vis && o + (le - ls) + 3 < cap) {
            memcpy(out + o, hdrs + ls, (size_t)(le - ls));
            o += le - ls;
            out[o++] = '\r';
            out[o++] = '\n';
            out[o] = 0;
        }
    }
    return o;
}

/* ---------- WGATE-S2/S4: preflight cache ----------
 * origin+URL+credentials keyed, 16 entries, PNA
 * answers flagged; Access-Control-Max-Age default
 * 5 s clamped to 86400 s, expiry inclusive so
 * Max-Age: 0 never covers, and a "*" allow-headers
 * answer never covers authorization. Shared by
 * all three realms: worker/SW call directly, the
 * page realm delegates from jsrun.c (WGATE-S4) -
 * one cache, one semantics. */
#define WG_PCACHE_MAX 16
struct wg_pcache_ent {
    int used;
    int cred;
    int pna;
    char origin[320];
    char url[512];
    char methods[256];
    char headers[512];
    uint64_t expiry; /* host millis */
    uint64_t expiry_epoch; /* WGATE-S9: wall epoch ms */
};
static struct wg_pcache_ent g_wg_pcache[WG_PCACHE_MAX];
extern uint64_t js_host_millis(void);
extern uint64_t js_host_epoch_ms(void);
extern int sw_host_kv_put(const char *key,
                          const unsigned char *data,
                          int len);
extern int sw_host_kv_get(const char *key,
                          unsigned char *buf, int cap);
/* WGATE-S9: the cache persists under KV "wgpc"
   (8176 B quota, entries that do not fit stay
   session-only); expiry rides the wall epoch so a
   restart keeps unexpired entries and drops the
   rest. Loaded lazily on first use. */
static int g_wg_pcache_loaded;
static void wg_pcache_persist(void)
{
    static unsigned char buf[8176];
    int n = 0, i;
    buf[n++] = 1;
    buf[n++] = 0; /* count patched below */
    for (i = 0; i < WG_PCACHE_MAX; i++) {
        struct wg_pcache_ent *e = &g_wg_pcache[i];
        const char *fields[4];
        int need = 2 + 8, j;
        if (!e->used)
            continue;
        fields[0] = e->origin;
        fields[1] = e->url;
        fields[2] = e->methods;
        fields[3] = e->headers;
        for (j = 0; j < 4; j++)
            need += 2 + (int)strlen(fields[j]);
        if (n + need > 8176)
            continue;
        buf[n++] = (unsigned char)e->cred;
        buf[n++] = (unsigned char)e->pna;
        for (j = 0; j < 8; j++)
            buf[n++] = (unsigned char)
                (e->expiry_epoch >> (8 * j));
        for (j = 0; j < 4; j++) {
            int len = (int)strlen(fields[j]);
            buf[n++] = (unsigned char)(len & 255);
            buf[n++] = (unsigned char)(len >> 8);
            memcpy(buf + n, fields[j], (size_t)len);
            n += len;
        }
        buf[1]++;
    }
    sw_host_kv_put("wgpc", buf, n);
}
static void wg_pcache_load(void)
{
    static unsigned char buf[8176];
    int len, pos, count, i;
    uint64_t epoch_now, millis_now;
    if (g_wg_pcache_loaded)
        return;
    g_wg_pcache_loaded = 1;
    len = sw_host_kv_get("wgpc", buf, 8176);
    if (len < 2 || buf[0] != 1)
        return;
    count = buf[1];
    pos = 2;
    epoch_now = js_host_epoch_ms();
    millis_now = js_host_millis();
    for (i = 0; i < count && i < WG_PCACHE_MAX; i++) {
        struct wg_pcache_ent *e = &g_wg_pcache[i];
        char *fields[4];
        int caps[4], j;
        uint64_t exp = 0;
        if (pos + 10 > len)
            return;
        e->cred = buf[pos++];
        e->pna = buf[pos++];
        for (j = 0; j < 8; j++)
            exp |= (uint64_t)buf[pos++] << (8 * j);
        fields[0] = e->origin; caps[0] = 320;
        fields[1] = e->url; caps[1] = 512;
        fields[2] = e->methods; caps[2] = 256;
        fields[3] = e->headers; caps[3] = 512;
        for (j = 0; j < 4; j++) {
            int flen, k;
            if (pos + 2 > len)
                return;
            flen = buf[pos] | (buf[pos + 1] << 8);
            pos += 2;
            if (pos + flen > len)
                return;
            for (k = 0; k < flen && k < caps[j] - 1; k++)
                fields[j][k] = (char)buf[pos + k];
            fields[j][k] = 0;
            pos += flen;
        }
        if (exp <= epoch_now)
            continue; /* expired while off */
        e->used = 1;
        e->expiry_epoch = exp;
        e->expiry = millis_now + (exp - epoch_now);
    }
}
extern int sw_host_resolve(const char *base,
                           const char *ref, char *out,
                           int cap);

int wg_pcache_covers(const char *origin,
                            const char *url, int cred,
                            const char *method,
                            const char *nonsafe, int pna)
{
    int i;
    uint64_t now;
    wg_pcache_load();
    now = js_host_millis();
    for (i = 0; i < WG_PCACHE_MAX; i++) {
        struct wg_pcache_ent *e = &g_wg_pcache[i];
        const char *p;
        if (!e->used || e->cred != cred ||
            (pna && !e->pna) ||
            strcmp(e->origin, origin) != 0 ||
            strcmp(e->url, url) != 0)
            continue;
        if (now >= e->expiry) {
            e->used = 0;
            continue;
        }
        if (!wg_method_simple(method) &&
            !wg_list_has(e->methods, method) &&
            !(cred != WG_CRED_INCLUDE &&
              wg_list_has(e->methods, "*")))
            return 0;
        p = nonsafe;
        while (*p) {
            char tok[64];
            int n = 0;
            while (*p == ',' || *p == ' ')
                p++;
            while (*p && *p != ',' && n < 63)
                tok[n++] = *p++;
            tok[n] = 0;
            if (!n)
                break;
            if (!wg_list_has(e->headers, tok) &&
                !(cred != WG_CRED_INCLUDE &&
                  wg_list_has(e->headers, "*") &&
                  !wg_ci_eq(tok, "authorization")))
                return 0;
        }
        return 1;
    }
    return 0;
}
void wg_pcache_store(const char *origin,
                            const char *url, int cred,
                            const char *methods,
                            const char *headers,
                            const char *hdrs, int hlen,
                            int pna)
{
    char ma[64];
    long secs = 5;
    int i, slot = -1;
    uint64_t now;
    wg_pcache_load();
    now = js_host_millis();
    if (hdrs &&
        wg_hdr_find(hdrs, hlen,
                    "access-control-max-age", ma,
                    (int)sizeof ma) >= 0) {
        long v = 0;
        int any = 0;
        const char *p = ma;
        while (*p == ' ' || *p == '\t')
            p++;
        while (*p >= '0' && *p <= '9') {
            v = v * 10 + (*p - '0');
            if (v > 86400)
                v = 86400;
            p++;
            any = 1;
        }
        if (any)
            secs = v;
    }
    for (i = 0; i < WG_PCACHE_MAX; i++) {
        struct wg_pcache_ent *e = &g_wg_pcache[i];
        if (e->used && e->cred == cred &&
            strcmp(e->origin, origin) == 0 &&
            strcmp(e->url, url) == 0) {
            slot = i;
            break;
        }
        if (!e->used && slot < 0)
            slot = i;
    }
    if (slot < 0)
        slot = 0; /* full: evict the first (stated cap) */
    {
        struct wg_pcache_ent *e = &g_wg_pcache[slot];
        e->used = 1;
        e->cred = cred;
        e->pna = pna;
        wg_scopy(e->origin, origin, (int)sizeof e->origin);
        wg_scopy(e->url, url, (int)sizeof e->url);
        wg_scopy(e->methods, methods ? methods : "",
                 (int)sizeof e->methods);
        wg_scopy(e->headers, headers ? headers : "",
                 (int)sizeof e->headers);
        e->expiry = now + (uint64_t)secs * 1000;
        e->expiry_epoch = js_host_epoch_ms() +
                          (uint64_t)secs * 1000;
    }
    wg_pcache_persist();
}

/* CSP connect-src for one hop URL: the realm's own
 * script-response policy governs when installed,
 * else the creating page's set (stated inheritance) */
static int wg_csp_connect_ok(const struct wg_req *rq,
                             const char *url)
{
    int realm = rq->csp_realm_url
                    ? csp_realm_allow_url(
                          rq->csp_realm_url,
                          CSPD_CONNECT, url)
                    : -1;
    if (realm == 0)
        return 0;
    if (realm < 0 && !csp_allow_url(CSPD_CONNECT, url))
        return 0;
    return 1;
}

/* after a redirect downgrade the content headers
 * leave the author block (fetch spec subset) */
static void wg_strip_content_headers(char *clean)
{
    static const char *drop[] = {
        "content-encoding", "content-language",
        "content-location", "content-type"
    };
    char tmp[2048];
    int o = 0;
    const char *p = clean;
    tmp[0] = 0;
    while (*p) {
        const char *eol = strchr(p, '\n');
        int linelen = eol ? (int)(eol - p) : wg_slen(p);
        int ll = linelen, colon = -1, i, gone = 0;
        while (ll > 0 && p[ll - 1] == '\r')
            ll--;
        for (i = 0; i < ll; i++)
            if (p[i] == ':') {
                colon = i;
                break;
            }
        if (colon > 0)
            for (i = 0;
                 i < (int)(sizeof drop / sizeof drop[0]);
                 i++)
                if (wg_ci_eqn(p, colon, drop[i]))
                    gone = 1;
        if (!gone && o + ll + 3 < (int)sizeof tmp) {
            memcpy(tmp + o, p, (size_t)ll);
            o += ll;
            tmp[o++] = '\r';
            tmp[o++] = '\n';
            tmp[o] = 0;
        }
        if (!eol)
            break;
        p = eol + 1;
    }
    wg_scopy(clean, tmp, 2048);
}
/* recompute the non-safelisted list from an already
 * cleaned author block; returns header-simple */
static int wg_list_nonsafe(const char *clean,
                           char *nonsafe, int ncap)
{
    int simple = 1, no = 0;
    const char *p = clean;
    nonsafe[0] = 0;
    while (p && *p) {
        const char *eol = strchr(p, '\n');
        int linelen = eol ? (int)(eol - p) : wg_slen(p);
        int ll = linelen, colon = -1, i;
        while (ll > 0 && p[ll - 1] == '\r')
            ll--;
        for (i = 0; i < ll; i++)
            if (p[i] == ':') {
                colon = i;
                break;
            }
        if (colon > 0) {
            const char *val = p + colon + 1;
            int vn = ll - colon - 1;
            while (vn > 0 && (*val == ' ' || *val == '\t')) {
                val++;
                vn--;
            }
            if (!wg_hdr_safelisted(p, colon, val, vn)) {
                simple = 0;
                if (no > 0 && no < ncap - 2)
                    nonsafe[no++] = ',';
                for (i = 0; i < colon && no < ncap - 1; i++)
                    nonsafe[no++] = (char)wg_lower(
                        (unsigned char)p[i]);
                nonsafe[no] = 0;
            }
        }
        if (!eol)
            break;
        p = eol + 1;
    }
    return simple;
}

/* one synchronous leg with the FETCHMETA context and
 * cookie switch armed; the transport never follows
 * redirects here - wg_fetch walks hops itself so
 * every hop is re-gated (WGATE-S2), and a redirected
 * preflight is a failed preflight as before */
static int wg_leg(const struct wg_req *rq, const char *url,
                  const char *method, const char *hdrtext,
                  const char *body, int blen,
                  const char *ctype, const char *fm_mode,
                  int suppress_cookies,
                  int *status, char *hdrs, int hdrcap,
                  int *hlen, char **out_body, int *out_len,
                  char *final_url, int final_cap)
{
    struct fm_ctx fctx;
    int rc;
    fm_ctx_init(&fctx,
                rq->fm_init && rq->fm_init[0]
                    ? rq->fm_init
                    : rq->worker_url,
                rq->fm_pol, fm_mode,
                rq->fm_dest ? rq->fm_dest : "empty", 0);
    fctx.no_referrer = rq->fm_no_ref;
    fm_arm(&fctx);
    ui_ck_suppress_set(suppress_cookies);
    ui_net_no_redirect_set(1);
    rc = sw_host_net_fetch(url, method,
                           hdrtext && hdrtext[0] ? hdrtext
                                                 : 0,
                           body, blen, ctype, status, hdrs,
                           hdrcap, hlen, out_body, out_len,
                           final_url, final_cap);
    ui_net_no_redirect_set(0);
    ui_ck_suppress_set(0);
    fm_disarm();
    return rc;
}

/* ---------- WGATE-S11: non-http(s) fetch gate ----------
 * data:/blob: resolve locally after the caller's CSP
 * connect-src check; every other scheme refuses.
 * See wgate.h for the stated rules. */
static int wg_scheme_len(const char *url)
{
    int i;
    if (!url || !((url[0] >= 'a' && url[0] <= 'z') ||
                  (url[0] >= 'A' && url[0] <= 'Z')))
        return 0;
    for (i = 1; url[i]; i++) {
        char c = url[i];
        if (c == ':')
            return i;
        if (!((c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '+' ||
              c == '-' || c == '.'))
            return 0;
    }
    return 0;
}
int wg_is_http_url(const char *url)
{
    int n = wg_scheme_len(url);
    return (n == 4 && wg_ci_eqn(url, 4, "http")) ||
           (n == 5 && wg_ci_eqn(url, 5, "https"));
}
static int wg_b64_val(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}
static int wg_hex_val(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
/* data:[mime][;base64],data - mime out (default
 * text/plain;charset=US-ASCII; a bare ;param keeps
 * the default type with the parameter, RFC 2397) */
static int wg_data_decode(const char *url, char **out,
                          int *out_len, char *mime,
                          int mcap)
{
    const char *comma = strchr(url, ',');
    const char *meta, *data;
    int mlen, is_b64 = 0, n, i, o;
    char *buf;
    if (!comma)
        return -1;
    meta = url + 5;
    mlen = (int)(comma - meta);
    if (mlen >= 7 &&
        wg_ci_eqn(comma - 7, 7, ";base64")) {
        is_b64 = 1;
        mlen -= 7;
    }
    if (mlen <= 0)
        wg_scopy(mime, "text/plain;charset=US-ASCII",
                 mcap);
    else if (meta[0] == ';')
        snprintf(mime, (size_t)mcap, "text/plain%.*s",
                 mlen, meta);
    else
        snprintf(mime, (size_t)mcap, "%.*s", mlen,
                 meta);
    data = comma + 1;
    n = wg_slen(data);
    buf = (char *)malloc((size_t)n + 1);
    if (!buf)
        return -1;
    o = 0;
    if (is_b64) {
        int acc = 0, nbits = 0;
        for (i = 0; i < n; i++) {
            int v;
            if (data[i] == '=')
                break;
            v = wg_b64_val((unsigned char)data[i]);
            if (v < 0)
                continue;
            acc = (acc << 6) | v;
            nbits += 6;
            if (nbits >= 8) {
                nbits -= 8;
                buf[o++] = (char)(acc >> nbits);
            }
        }
    } else {
        for (i = 0; i < n; i++) {
            if (data[i] == '%' && i + 2 < n) {
                int a = wg_hex_val(
                        (unsigned char)data[i + 1]);
                int b = wg_hex_val(
                        (unsigned char)data[i + 2]);
                if (a >= 0 && b >= 0) {
                    buf[o++] = (char)(a * 16 + b);
                    i += 2;
                    continue;
                }
            }
            buf[o++] = data[i];
        }
    }
    buf[o] = 0;
    *out = buf;
    *out_len = o;
    return 0;
}
int wg_nonhttp_fetch(const char *url,
                     const char *origin,
                     const char *method, int mode,
                     char *hdrs, int hdrcap,
                     struct wg_out *out)
{
    int n = wg_scheme_len(url);
    int is_data = n == 4 && wg_ci_eqn(url, 4, "data");
    int is_blob = n == 4 && wg_ci_eqn(url, 4, "blob");
    char mime[160];
    char *body = 0;
    int blen = 0;
    memset(out, 0, sizeof *out);
    out->status = -1;
    wg_scopy(out->origin, origin ? origin : "null",
             (int)sizeof out->origin);
    wg_scopy(out->final_url, url,
             (int)sizeof out->final_url);
    if (hdrcap > 0)
        hdrs[0] = 0;
    if (!is_data && !is_blob) {
        wg_marker("blocked scheme", url);
        return -1;
    }
    if (!wg_eq(method, "GET") &&
        !wg_eq(method, "HEAD")) {
        wg_marker("blocked scheme-method", url);
        return -1;
    }
    mime[0] = 0;
    if (is_data) {
        /* data: origin is opaque: mode same-origin
           refuses it like a cross-origin target */
        if (mode == WG_MODE_SAMEORIGIN) {
            wg_marker("blocked same-origin-mode",
                      url);
            return -1;
        }
        if (wg_data_decode(url, &body, &blen, mime,
                           (int)sizeof mime) != 0) {
            wg_marker("blocked scheme", url);
            return -1;
        }
    } else {
        char creator[320];
        wg_origin_of(url, creator,
                     (int)sizeof creator);
        /* a blob: is readable only by its creator
           origin, in every mode (legacy URLs with
           no embedded origin keep the old parse) */
        if (strcmp(creator, "null") != 0 &&
            strcmp(creator,
                   origin ? origin : "null") != 0) {
            wg_marker("blocked blob-origin", url);
            return -1;
        }
        if (wk_blob_url_lookup2(url, &body, &blen,
                                mime,
                                (int)sizeof mime) != 0) {
            wg_marker("blocked blob-missing", url);
            return -1;
        }
    }
    out->status = 200;
    out->xo = 0;
    out->opaque = 0;
    if (wg_eq(method, "HEAD")) {
        free(body);
        body = (char *)malloc(1);
        if (body)
            body[0] = 0;
        /* Content-Length still reports the GET size */
        snprintf(hdrs, (size_t)hdrcap,
                 "Content-Type: %s\r\n"
                 "Content-Length: %d\r\n",
                 mime[0] ? mime
                         : "application/octet-stream",
                 blen);
        out->blen = 0;
    } else {
        snprintf(hdrs, (size_t)hdrcap,
                 "Content-Type: %s\r\n"
                 "Content-Length: %d\r\n",
                 mime[0] ? mime
                         : "application/octet-stream",
                 blen);
        out->blen = blen;
    }
    out->hlen = wg_slen(hdrs);
    out->body = body;
    wg_marker(is_data ? "data" : "blob", url);
    return 0;
}

int wg_fetch(const struct wg_req *rq, char *hdrs,
             int hdrcap, struct wg_out *out)
{
    char origin[320];
    char clean[2048], nonsafe[512], wire[2560];
    char cur[512], method[16];
    const char *body_in = rq->body;
    const char *ctype = rq->ctype;
    int blen_in = rq->blen;
    int hdr_simple, xo = 0, hops = 0, tainted = 0;
    int status = -1, hlen = 0, blen = 0;
    char *body = 0;
    const char *initiator;

    memset(out, 0, sizeof *out);
    out->status = -1;
    if (rq->origin && rq->origin[0])
        wg_scopy(origin, rq->origin, (int)sizeof origin);
    else
        wg_origin_of(rq->worker_url, origin,
                     (int)sizeof origin);
    wg_scopy(out->origin, origin, (int)sizeof out->origin);
    wg_scopy(cur, rq->url, (int)sizeof cur);
    wg_scopy(out->final_url, rq->url,
             (int)sizeof out->final_url);
    wg_scopy(method, rq->method ? rq->method : "GET",
             (int)sizeof method);
    if (hdrcap > 0)
        hdrs[0] = 0;
    initiator = rq->origin && rq->origin[0] &&
                        strcmp(rq->origin, "null") != 0
                    ? rq->origin
                    : rq->worker_url;

    hdr_simple = wg_clean_headers(rq->hdrtext, rq->mode,
                                  clean, (int)sizeof clean,
                                  nonsafe,
                                  (int)sizeof nonsafe);

    for (;;) {
        char nonsafe_hop[512];
        int pna, simple, need_preflight, suppress;
        int send_origin, rc, is_redir = 0;
        char loc[512], leg_final[512];

        /* CSP-S1/S2 + WGATE-S2: connect-src gates
           every hop, redirect targets included */
        if (!wg_csp_connect_ok(rq, cur)) {
            wg_marker("blocked csp", cur);
            free(body);
            return -1;
        }
        /* WGATE-S11: a non-http(s) start settles
           locally (data:/blob:) or refuses (any
           other scheme) behind the CSP check above;
           redirect hops never land here - a redirect
           to a non-http(s) URL already refused */
        if (!wg_is_http_url(cur)) {
            int rc2 = wg_nonhttp_fetch(
                cur, origin, method, rq->mode, hdrs,
                hdrcap, out);
            free(body);
            return rc2;
        }

        xo = wg_is_xo(cur, origin);
        if (strcmp(origin, "null") == 0) {
            char to[320];
            wg_origin_of(cur, to, (int)sizeof to);
            xo = strcmp(to, "null") != 0;
        }
        if (xo && rq->mode == WG_MODE_SAMEORIGIN) {
            wg_marker("blocked same-origin-mode", cur);
            free(body);
            return -1;
        }

        /* PNA-S1 + PERMPOL-S1, per hop: a more-private
           hop target forces the private-network
           preflight, and the creating page's
           Permissions-Policy must allow it at all */
        pna = rq->mode != WG_MODE_SAMEORIGIN &&
              pna_more_private(initiator, cur);
        if (pna && !pp_allows("private-network-access")) {
            wg_marker("blocked permpol", cur);
            free(body);
            return -1;
        }

        wg_scopy(nonsafe_hop, nonsafe,
                 (int)sizeof nonsafe_hop);
        simple = hdr_simple && wg_method_simple(method);
        if (ctype && ctype[0] &&
            !wg_ct_simple(ctype, wg_slen(ctype))) {
            simple = 0;
            if (!wg_list_has(nonsafe_hop, "content-type")) {
                int cur_n = wg_slen(nonsafe_hop);
                const char *ct = "content-type";
                if (cur_n > 0 &&
                    cur_n < (int)sizeof nonsafe_hop - 2)
                    nonsafe_hop[cur_n++] = ',';
                while (*ct &&
                       cur_n < (int)sizeof nonsafe_hop - 1)
                    nonsafe_hop[cur_n++] = *ct++;
                nonsafe_hop[cur_n] = 0;
            }
        }
        need_preflight =
            (xo && rq->mode == WG_MODE_CORS && !simple) ||
            pna;

        if (need_preflight &&
            wg_pcache_covers(origin, cur, rq->cred, method,
                             nonsafe_hop, pna)) {
            /* WGATE-S2: covering cache hit - the
               OPTIONS leg is skipped entirely */
            wg_marker(pna ? "pna preflight cache-hit"
                          : "preflight cache-hit",
                      cur);
            need_preflight = 0;
        }
        if (need_preflight) {
            static char phdrs[4096];
            char pre[1024], pfinal[512];
            int pstatus = -1, phlen = 0, pblen = 0, ok = 0;
            char *pbody = 0;
            char methods[512], headers[512];
            methods[0] = 0;
            headers[0] = 0;
            snprintf(pre, sizeof pre,
                     "Origin: %s\r\n"
                     "Access-Control-Request-Method: %s\r\n"
                     "%s%s%s%s",
                     origin, method,
                     nonsafe_hop[0]
                         ? "Access-Control-Request-"
                           "Headers: "
                         : "",
                     nonsafe_hop, nonsafe_hop[0] ? "\r\n" : "",
                     pna ? "Access-Control-Request-"
                           "Private-Network: true\r\n"
                         : "");
            wg_marker(pna ? "pna preflight" : "preflight",
                      cur);
            rc = wg_leg(rq, cur, "OPTIONS", pre, 0, 0, 0,
                        "cors",
                        1 /* preflights never carry
                             cookies */,
                        &pstatus, phdrs,
                        (int)sizeof phdrs, &phlen, &pbody,
                        &pblen, pfinal, (int)sizeof pfinal);
            free(pbody);
            if (rc == 0 && pstatus >= 200 &&
                pstatus < 300 &&
                wg_acao_ok(phdrs, phlen,
                           rq->cred == WG_CRED_INCLUDE,
                           origin)) {
                ok = 1;
                wg_hdr_find(phdrs, phlen,
                            "access-control-allow-methods",
                            methods, (int)sizeof methods);
                wg_hdr_find(phdrs, phlen,
                            "access-control-allow-headers",
                            headers, (int)sizeof headers);
                if (!wg_method_simple(method) &&
                    !wg_list_has(methods, method) &&
                    !(rq->cred != WG_CRED_INCLUDE &&
                      wg_list_has(methods, "*")))
                    ok = 0;
                if (pna && !pna_header_allow(phdrs, phlen))
                    ok = 0;
                {
                    const char *p = nonsafe_hop;
                    while (ok && *p) {
                        char tok[64];
                        int n = 0;
                        while (*p == ',' || *p == ' ')
                            p++;
                        while (*p && *p != ',' && n < 63)
                            tok[n++] = *p++;
                        tok[n] = 0;
                        if (!n)
                            break;
                        if (!wg_list_has(headers, tok) &&
                            !(rq->cred != WG_CRED_INCLUDE &&
                              wg_list_has(headers, "*") &&
                              !wg_ci_eq(tok,
                                        "authorization")))
                            ok = 0;
                    }
                }
            }
            if (!ok) {
                char buf[640];
                snprintf(buf, sizeof buf,
                         "wgate %s preflight blocked "
                         "url=%s status=%d",
                         pna ? "pna" : "cors", cur, pstatus);
                js_host_marker(buf);
                free(body);
                return -1; /* the hop is never sent */
            }
            wg_pcache_store(origin, cur, rq->cred, methods,
                            headers, phdrs, phlen, pna);
            wg_marker(pna ? "pna preflight ok"
                          : "preflight ok",
                      cur);
        }

        /* FETCHMETA-S1 + WGATE-S2: Origin recomputed
           per hop - cross-origin cors/no-cors hops
           and same-origin non-GET/HEAD hops carry
           it, a downgraded same-origin GET/HEAD
           drops it; cors keeps the realm value, a
           tainted no-cors chain sends "null" */
        send_origin =
            (xo && rq->mode != WG_MODE_SAMEORIGIN) ||
            (!xo && !wg_eq(method, "GET") &&
             !wg_eq(method, "HEAD"));
        if (send_origin)
            snprintf(wire, sizeof wire, "Origin: %s\r\n%s",
                     tainted && rq->mode != WG_MODE_CORS
                         ? "null"
                         : origin,
                     clean);
        else
            wg_scopy(wire, clean, (int)sizeof wire);

        /* credentials, per hop: omit never carries
           the jar, same-origin (the default) only
           same-origin hops; COOPCOEP-S1
           credentialless no-cors likewise */
        suppress = rq->cred == WG_CRED_OMIT ||
                   (rq->cred == WG_CRED_SAMEORIGIN && xo) ||
                   (rq->mode == WG_MODE_NOCORS && xo &&
                    coop_credentialless());

        free(body);
        body = 0;
        blen = 0;
        rc = wg_leg(rq, cur, method, wire, body_in,
                    blen_in, ctype,
                    rq->fm_mode ? rq->fm_mode
                                : wg_mode_name(rq->mode),
                    suppress, &status, hdrs, hdrcap, &hlen,
                    &body, &blen, leg_final,
                    (int)sizeof leg_final);
        if (rc != 0) {
            free(body);
            return -1;
        }
        loc[0] = 0;
        if ((status == 301 || status == 302 ||
             status == 303 || status == 307 ||
             status == 308) &&
            wg_hdr_find(hdrs, hlen, "location", loc,
                        (int)sizeof loc) > 0)
            is_redir = 1;

        /* CORS check on every hop response, redirect
           responses included (WGATE-S2) */
        if (xo && rq->mode == WG_MODE_CORS &&
            !wg_acao_ok(hdrs, hlen,
                        rq->cred == WG_CRED_INCLUDE,
                        origin)) {
            wg_marker("blocked cors", cur);
            free(body);
            return -1;
        }
        if (xo && rq->mode == WG_MODE_NOCORS &&
            !coop_subresource_allow("fetch", cur, hdrs,
                                    hlen)) {
            wg_marker("blocked coop", cur);
            free(body);
            return -1;
        }
        if (!is_redir)
            break;
        /* WGATE-S7: redirect manual/error - the
           redirect response itself was checked above
           (ACAO/COEP); error refuses it, manual
           returns it as opaqueredirect (masked by
           the caller, never followed) */
        if (rq->redir == WG_REDIR_ERROR) {
            wg_marker("blocked redirect-error", cur);
            free(body);
            return -1;
        }
        if (rq->redir == WG_REDIR_MANUAL) {
            out->opaqueredir = 1;
            wg_marker("opaqueredirect", cur);
            break;
        }

        if (hops >= 20) {
            wg_marker("blocked redirect-limit", cur);
            free(body);
            return -1;
        }
        {
            char next[512], cur_o[320], next_o[320];
            char buf[640];
            if (sw_host_resolve(cur, loc, next,
                                (int)sizeof next) != 0) {
                wg_marker("blocked redirect", cur);
                free(body);
                return -1;
            }
            wg_origin_of(next, next_o, (int)sizeof next_o);
            if (strcmp(next_o, "null") == 0) {
                /* redirect to a non-http(s) URL is a
                   network error (fetch subset) */
                wg_marker("blocked redirect", next);
                free(body);
                return -1;
            }
            wg_origin_of(cur, cur_o, (int)sizeof cur_o);
            if (strcmp(cur_o, next_o) != 0)
                tainted = 1;
            /* downgrade rules: 303 any non-GET/HEAD,
               301/302 POST only; 307/308 preserve */
            if ((status == 303 && !wg_eq(method, "GET") &&
                 !wg_eq(method, "HEAD")) ||
                ((status == 301 || status == 302) &&
                 wg_eq(method, "POST"))) {
                wg_scopy(method, "GET", (int)sizeof method);
                body_in = 0;
                blen_in = 0;
                ctype = 0;
                wg_strip_content_headers(clean);
                hdr_simple = wg_list_nonsafe(
                    clean, nonsafe, (int)sizeof nonsafe);
            }
            snprintf(buf, sizeof buf,
                     "wgate redirect status=%d url=%s",
                     status, next);
            js_host_marker(buf);
            wg_scopy(cur, next, (int)sizeof cur);
            hops++;
        }
    }

    out->status = status;
    out->hlen = hlen;
    out->body = body;
    out->blen = blen;
    out->xo = xo;
    out->redirected = hops > 0;
    wg_scopy(out->final_url, cur,
             (int)sizeof out->final_url);
    if (out->opaqueredir)
        out->opaque = 1; /* masking twin; type differs */
    else if (xo && rq->mode == WG_MODE_NOCORS) {
        out->opaque = 1;
        wg_marker("opaque", cur);
    }
    return 0;
}
