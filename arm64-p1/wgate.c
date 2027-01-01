/* wgate.c - WGATE-S1: worker / service-worker realm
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
 * CORS/PNA preflight when one is owed, then the
 * actual request with Origin injected, then the
 * final-response ACAO / opaque / COEP decision. */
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
 * a non-http(s) target is never gated (stated) */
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

/* one synchronous leg with the FETCHMETA context and
 * cookie switch armed; no_redirect for preflights
 * (a redirected preflight is a failed preflight) */
static int wg_leg(const struct wg_req *rq,
                  const char *method, const char *hdrtext,
                  const char *body, int blen,
                  const char *ctype, const char *fm_mode,
                  int suppress_cookies, int no_redirect,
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
    ui_net_no_redirect_set(no_redirect);
    rc = sw_host_net_fetch(rq->url, method,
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

int wg_fetch(const struct wg_req *rq, char *hdrs,
             int hdrcap, struct wg_out *out)
{
    char origin[320];
    char clean[2048], nonsafe[512], wire[2560];
    const char *method = rq->method ? rq->method : "GET";
    int xo, pna, simple, need_preflight, suppress;
    int send_origin, status = -1, hlen = 0, blen = 0, rc;
    char *body = 0;
    char final_url[512];

    memset(out, 0, sizeof *out);
    out->status = -1;
    if (rq->origin && rq->origin[0])
        wg_scopy(origin, rq->origin, (int)sizeof origin);
    else
        wg_origin_of(rq->worker_url, origin,
                     (int)sizeof origin);
    wg_scopy(out->origin, origin, (int)sizeof out->origin);
    wg_scopy(final_url, rq->url, (int)sizeof final_url);
    wg_scopy(out->final_url, rq->url,
             (int)sizeof out->final_url);
    if (hdrcap > 0)
        hdrs[0] = 0;

    /* CSP-S1/S2: connect-src gates the worker fetch.
     * The realm's own script-response policy governs
     * when one is installed; otherwise the creating
     * page's set (stated inheritance - see wgate.h) */
    {
        int realm = rq->csp_realm_url
                        ? csp_realm_allow_url(
                              rq->csp_realm_url,
                              CSPD_CONNECT, rq->url)
                        : -1;
        if (realm == 0 ||
            (realm < 0 &&
             !csp_allow_url(CSPD_CONNECT, rq->url))) {
            wg_marker("blocked csp", rq->url);
            return -1;
        }
    }

    xo = wg_is_xo(rq->url, origin);
    if (strcmp(origin, "null") == 0) {
        char to[320];
        wg_origin_of(rq->url, to, (int)sizeof to);
        xo = strcmp(to, "null") != 0;
    }
    out->xo = xo;
    if (xo && rq->mode == WG_MODE_SAMEORIGIN) {
        wg_marker("blocked same-origin-mode", rq->url);
        return -1;
    }

    /* PNA-S1 + PERMPOL-S1: a more-private target
     * forces the private-network preflight, and the
     * creating page's Permissions-Policy must allow
     * private-network-access at all */
    pna = rq->mode != WG_MODE_SAMEORIGIN &&
          pna_more_private(
              rq->origin && rq->origin[0] &&
                      strcmp(rq->origin, "null") != 0
                  ? rq->origin
                  : rq->worker_url,
              rq->url);
    if (pna && !pp_allows("private-network-access")) {
        wg_marker("blocked permpol", rq->url);
        return -1;
    }

    simple = wg_clean_headers(rq->hdrtext, rq->mode, clean,
                              (int)sizeof clean, nonsafe,
                              (int)sizeof nonsafe) &&
             wg_method_simple(method);
    if (rq->ctype && rq->ctype[0] &&
        !wg_ct_simple(rq->ctype, wg_slen(rq->ctype))) {
        simple = 0;
        if (!wg_list_has(nonsafe, "content-type")) {
            int cur = wg_slen(nonsafe);
            const char *ct = "content-type";
            if (cur > 0 && cur < (int)sizeof nonsafe - 2)
                nonsafe[cur++] = ',';
            while (*ct && cur < (int)sizeof nonsafe - 1)
                nonsafe[cur++] = *ct++;
            nonsafe[cur] = 0;
        }
    }
    need_preflight =
        (xo && rq->mode == WG_MODE_CORS && !simple) || pna;

    if (need_preflight) {
        static char phdrs[4096];
        char pre[1024], pfinal[512];
        int pstatus = -1, phlen = 0, pblen = 0, ok = 0;
        char *pbody = 0;
        snprintf(pre, sizeof pre,
                 "Origin: %s\r\n"
                 "Access-Control-Request-Method: %s\r\n"
                 "%s%s%s%s",
                 origin, method,
                 nonsafe[0]
                     ? "Access-Control-Request-Headers: "
                     : "",
                 nonsafe, nonsafe[0] ? "\r\n" : "",
                 pna ? "Access-Control-Request-"
                       "Private-Network: true\r\n"
                     : "");
        wg_marker(pna ? "pna preflight" : "preflight",
                  rq->url);
        rc = wg_leg(rq, "OPTIONS", pre, 0, 0, 0, "cors",
                    1 /* preflights never carry cookies */,
                    1 /* nor follow redirects */,
                    &pstatus, phdrs, (int)sizeof phdrs,
                    &phlen, &pbody, &pblen, pfinal,
                    (int)sizeof pfinal);
        free(pbody);
        if (rc == 0 && pstatus >= 200 && pstatus < 300 &&
            wg_acao_ok(phdrs, phlen,
                       rq->cred == WG_CRED_INCLUDE,
                       origin)) {
            char methods[512], headers[512];
            ok = 1;
            methods[0] = 0;
            headers[0] = 0;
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
                const char *p = nonsafe;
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
                          !wg_ci_eq(tok, "authorization")))
                        ok = 0;
                }
            }
        }
        if (!ok) {
            char buf[640];
            snprintf(buf, sizeof buf,
                     "wgate %s preflight blocked url=%s "
                     "status=%d",
                     pna ? "pna" : "cors", rq->url,
                     pstatus);
            js_host_marker(buf);
            return -1; /* the actual is never sent */
        }
        wg_marker(pna ? "pna preflight ok" : "preflight ok",
                  rq->url);
    }

    /* FETCHMETA-S1: Origin rides cross-origin
     * cors/no-cors requests and same-origin
     * non-GET/HEAD requests (the page rule) */
    send_origin =
        (xo && rq->mode != WG_MODE_SAMEORIGIN) ||
        (!xo && !wg_eq(method, "GET") &&
         !wg_eq(method, "HEAD"));
    if (send_origin)
        snprintf(wire, sizeof wire, "Origin: %s\r\n%s",
                 origin, clean);
    else
        wg_scopy(wire, clean, (int)sizeof wire);

    /* credentials: omit never carries the jar,
     * same-origin (the default) only same-origin;
     * COOPCOEP-S1 credentialless no-cors likewise */
    suppress = rq->cred == WG_CRED_OMIT ||
               (rq->cred == WG_CRED_SAMEORIGIN && xo) ||
               (rq->mode == WG_MODE_NOCORS && xo &&
                coop_credentialless());

    rc = wg_leg(rq, method, wire, rq->body, rq->blen,
                rq->ctype,
                rq->fm_mode ? rq->fm_mode
                            : wg_mode_name(rq->mode),
                suppress, 0, &status, hdrs, hdrcap, &hlen,
                &body, &blen, final_url,
                (int)sizeof final_url);
    if (rc != 0) {
        free(body);
        return -1;
    }
    out->status = status;
    out->hlen = hlen;
    out->body = body;
    out->blen = blen;
    wg_scopy(out->final_url, final_url,
             (int)sizeof out->final_url);

    /* the final URL re-decides cross-origin (redirect
     * hops are not re-gated one by one - stated) */
    xo = wg_is_xo(final_url, origin);
    out->xo = xo;
    if (xo && rq->mode == WG_MODE_SAMEORIGIN) {
        wg_marker("blocked same-origin-mode", rq->url);
        free(body);
        out->body = 0;
        out->blen = 0;
        return -1;
    }
    if (xo && rq->mode == WG_MODE_CORS &&
        !wg_acao_ok(hdrs, hlen,
                    rq->cred == WG_CRED_INCLUDE, origin)) {
        wg_marker("blocked cors", rq->url);
        free(body);
        out->body = 0;
        out->blen = 0;
        return -1;
    }
    if (xo && rq->mode == WG_MODE_NOCORS) {
        /* COOPCOEP-S1: CORP / COEP gate, as the page */
        if (!coop_subresource_allow("fetch", final_url,
                                    hdrs, hlen)) {
            wg_marker("blocked coop", rq->url);
            free(body);
            out->body = 0;
            out->blen = 0;
            return -1;
        }
        out->opaque = 1;
        wg_marker("opaque", rq->url);
    }
    return 0;
}
