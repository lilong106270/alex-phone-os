/* pna.c - PNA-S1: Private Network Access subset.
 *
 * Address-space classification (public / private /
 * local) from the URL host, the fetch/XHR private-
 * network preflight (in jsrun.c, riding the CORS-S1
 * preflight machinery: Access-Control-Request-Private-
 * Network: true on the OPTIONS, Access-Control-Allow-
 * Private-Network: true required on the answer, even
 * for simple requests), the no-cors embed gate below
 * (img/script/style/media/poster to a more-private
 * target are refused before any request is sent),
 * the iframe rule (in iframe.c: a more-private frame
 * needs allow="private-network-access" on the element
 * AND Access-Control-Allow-Private-Network: true on
 * the child document response), and the fetch
 * targetAddressSpace option (in jsrun.c).
 *
 * Classification, stated subset: literal IPv4 ranges
 * (127/8 + 0/8 local; 10/8, 172.16/12, 192.168/16,
 * 169.254/16 link-local, 100.64/10 shared = private),
 * IPv6 loopback ::1 local, fc00::/7 + fe80::/10
 * private, localhost and *.localhost local, *.local
 * (mDNS) private; every other hostname is public -
 * DNS results are not classified (a public name
 * resolving to a private address is not caught,
 * stated).  Shorthand/hex IPv4 forms are hostnames
 * here.  Non-http(s)/ws(s) URLs are unknown and
 * never gated.  Top-level navigation is never gated
 * (the spec rule); form submission rides navigation
 * and is likewise ungated.  Worker scripts are
 * same-origin-only in this browser, so no worker
 * gate exists; worker/SW-realm fetch is not gated
 * (the CORS-S1 precedent).  Redirect hops into a
 * more-private space are not re-checked (the
 * CORS-S1 redirect residual). */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "pna.h"

extern void js_host_marker(const char *text);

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
static int ci_suffix(const char *s, const char *suf)
{
    int n = (int)strlen(s), m = (int)strlen(suf);
    if (m > n)
        return 0;
    return ci_eq(s + n - m, suf);
}
static char lower_c(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

/* host of an http(s)/ws(s) URL into out (lowercased,
 * userinfo/port/brackets stripped); 0 on success */
static int url_host(const char *url, char *out, int cap)
{
    const char *p, *auth, *end;
    char scheme[8];
    int i, n;
    out[0] = 0;
    if (!url)
        return -1;
    p = strchr(url, ':');
    if (!p || p == url || p - url > 5 ||
        p[1] != '/' || p[2] != '/')
        return -1;
    n = (int)(p - url);
    for (i = 0; i < n; i++)
        scheme[i] = lower_c(url[i]);
    scheme[n] = 0;
    if (!ci_eq(scheme, "http") && !ci_eq(scheme, "https") &&
        !ci_eq(scheme, "ws") && !ci_eq(scheme, "wss"))
        return -1;
    auth = p + 3;
    end = auth;
    while (*end && *end != '/' && *end != '?' &&
           *end != '#')
        end++;
    /* strip userinfo */
    {
        const char *at = 0, *q;
        for (q = auth; q < end; q++)
            if (*q == '@')
                at = q;
        if (at)
            auth = at + 1;
    }
    if (auth < end && *auth == '[') {
        /* IPv6 literal: host is inside the brackets */
        const char *close = auth + 1;
        while (close < end && *close != ']')
            close++;
        if (close >= end)
            return -1;
        n = (int)(close - auth - 1);
        if (n <= 0 || n >= cap)
            return -1;
        for (i = 0; i < n; i++)
            out[i] = lower_c(auth[1 + i]);
        out[n] = 0;
        return 0;
    }
    {
        const char *colon = 0, *q;
        for (q = auth; q < end; q++)
            if (*q == ':')
                colon = q;
        if (colon)
            end = colon;
    }
    n = (int)(end - auth);
    if (n <= 0 || n >= cap)
        return -1;
    for (i = 0; i < n; i++)
        out[i] = lower_c(auth[i]);
    out[n] = 0;
    /* a trailing dot is the same host */
    if (n > 1 && out[n - 1] == '.')
        out[n - 1] = 0;
    return 0;
}

/* strict dotted-quad into o[4]; 1 on success */
static int parse_ipv4(const char *h, int o[4])
{
    int part = 0, val = 0, digits = 0;
    const char *p = h;
    for (;;) {
        if (*p >= '0' && *p <= '9') {
            val = val * 10 + (*p - '0');
            if (val > 255 || ++digits > 3)
                return 0;
            p++;
        } else if (*p == '.' && digits && part < 3) {
            o[part++] = val;
            val = 0;
            digits = 0;
            p++;
        } else if (*p == 0 && digits && part == 3) {
            o[3] = val;
            return 1;
        } else
            return 0;
    }
}

int pna_url_space(const char *url)
{
    char host[192];
    int o[4];
    if (url_host(url, host, (int)sizeof host) != 0)
        return PNA_UNKNOWN;
    if (ci_eq(host, "localhost") ||
        ci_suffix(host, ".localhost"))
        return PNA_LOCAL;
    if (strchr(host, ':')) {
        /* IPv6 literal (zone ids not modelled) */
        if (ci_eq(host, "::1"))
            return PNA_LOCAL;
        if ((host[0] == 'f' &&
             (host[1] == 'c' || host[1] == 'd')) ||
            (host[0] == 'f' && host[1] == 'e' &&
             host[2] >= '8' && host[2] <= 'b'))
            return PNA_PRIVATE;
        /* IPv4-mapped/compatible forms classify by
           their tail when it is a dotted quad */
        {
            const char *tail = strrchr(host, ':');
            if (tail && parse_ipv4(tail + 1, o))
                goto ipv4;
        }
        return PNA_PUBLIC;
    }
    if (parse_ipv4(host, o)) {
ipv4:
        if (o[0] == 127 || o[0] == 0)
            return PNA_LOCAL;
        if (o[0] == 10 ||
            (o[0] == 172 && o[1] >= 16 && o[1] <= 31) ||
            (o[0] == 192 && o[1] == 168) ||
            (o[0] == 169 && o[1] == 254) ||
            (o[0] == 100 && o[1] >= 64 && o[1] <= 127))
            return PNA_PRIVATE;
        return PNA_PUBLIC;
    }
    if (ci_suffix(host, ".local"))
        return PNA_PRIVATE;
    return PNA_PUBLIC;
}

const char *pna_space_name(int space)
{
    switch (space) {
    case PNA_PUBLIC: return "public";
    case PNA_PRIVATE: return "private";
    case PNA_LOCAL: return "local";
    default: return "unknown";
    }
}

int pna_more_private(const char *initiator_url,
                     const char *target_url)
{
    int a = pna_url_space(initiator_url);
    int b = pna_url_space(target_url);
    if (a == PNA_UNKNOWN || b == PNA_UNKNOWN)
        return 0;
    return b > a;
}

/* ---------- page state + embed gate ---------- */
static int g_pna_page_space = PNA_UNKNOWN;
static char g_pna_page_url[512];

void pna_page_begin(const char *url)
{
    int i = 0;
    g_pna_page_space = pna_url_space(url);
    if (!url)
        url = "";
    while (url[i] && i < (int)sizeof g_pna_page_url - 1) {
        g_pna_page_url[i] = url[i];
        i++;
    }
    g_pna_page_url[i] = 0;
    if (g_pna_page_space != PNA_UNKNOWN) {
        char buf[640];
        snprintf(buf, sizeof buf,
                 "PNA page space=%s url=%s",
                 pna_space_name(g_pna_page_space),
                 g_pna_page_url);
        js_host_marker(buf);
    }
}

int pna_page_space(void)
{
    return g_pna_page_space;
}

int pna_allow_subresource(const char *kind,
                          const char *url)
{
    int t = pna_url_space(url);
    if (g_pna_page_space == PNA_UNKNOWN ||
        t == PNA_UNKNOWN || t <= g_pna_page_space)
        return 1;
    {
        char buf[768];
        snprintf(buf, sizeof buf,
                 "PNA blocked %s url=%s %s->%s",
                 kind ? kind : "subresource",
                 url ? url : "",
                 pna_space_name(g_pna_page_space),
                 pna_space_name(t));
        js_host_marker(buf);
    }
    return 0;
}

int pna_header_allow(const char *hdrs, int hlen)
{
    /* scan header lines for
       Access-Control-Allow-Private-Network: true */
    static const char name[] =
        "access-control-allow-private-network";
    int i = 0;
    if (!hdrs || hlen <= 0)
        return 0;
    while (i < hlen) {
        int ls = i, le, colon = -1, j;
        while (i < hlen && hdrs[i] != '\n')
            i++;
        le = i;
        if (i < hlen)
            i++;
        while (le > ls && (hdrs[le - 1] == '\r' ||
                           hdrs[le - 1] == ' ' ||
                           hdrs[le - 1] == '\t'))
            le--;
        for (j = ls; j < le; j++)
            if (hdrs[j] == ':') {
                colon = j;
                break;
            }
        if (colon < 0)
            continue;
        if (colon - ls == (int)sizeof name - 1) {
            int ok = 1, k;
            for (k = 0; k < (int)sizeof name - 1; k++)
                if (lower_c(hdrs[ls + k]) != name[k]) {
                    ok = 0;
                    break;
                }
            if (!ok)
                continue;
            j = colon + 1;
            while (j < le && (hdrs[j] == ' ' ||
                              hdrs[j] == '\t'))
                j++;
            if (le - j == 4 &&
                lower_c(hdrs[j]) == 't' &&
                lower_c(hdrs[j + 1]) == 'r' &&
                lower_c(hdrs[j + 2]) == 'u' &&
                lower_c(hdrs[j + 3]) == 'e')
                return 1;
        }
    }
    return 0;
}
