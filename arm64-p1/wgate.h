/* wgate.h - WGATE-S1/S2/S4: worker / service-
 * worker realm fetch gate, shared by worker.c and
 * sw.c; WGATE-S4 also hosts the one preflight
 * cache all three realms (page included) share.
 *
 * The five stated residuals this closes (CSP-S1 /
 * CORS-S1 / PNA-S1 / PERMPOL-S1 / FETCHMETA-S1):
 * worker-realm fetch now runs the same CSP connect-src
 * check, CORS mode/credentials/preflight/ACAO rules,
 * private-network preflight, Permissions-Policy
 * private-network-access check and Origin injection
 * the page realm already had, instead of riding the
 * synchronous host fetch ungated.
 *
 * Stated subset / inheritance, honest boundary:
 *  - CSP-S2: a worker/SW script response policy is
 *    installed per realm (csp.c) and its connect-src
 *    governs realm fetch, replacing the page set.
 *    A realm whose script carried no CSP falls back
 *    to the creating page's policy (the WGATE-S1
 *    inheritance), so a worker outliving its page is
 *    gated by the last page policy; same for a
 *    service worker answering a navigation before
 *    any page policy exists (no policy = allowed,
 *    as on the page).  Permissions-Policy state is
 *    still the creating page's.
 *  - WGATE-S2: redirect hops ARE re-gated one by
 *    one (the transport leg never follows; this
 *    layer walks 301/302/303/307/308 itself, cap
 *    20): every hop re-runs CSP connect-src, the
 *    same-origin-mode refusal, the PNA/Permissions-
 *    Policy check, a CORS/PNA preflight when the
 *    hop owes one, the per-hop ACAO check on the
 *    hop response (redirect responses included)
 *    and the no-cors COEP/CORP check; the final
 *    URL still decides xo/opaque. Origin is
 *    recomputed per hop (fetch-spec subset): sent
 *    on cross-origin cors/no-cors hops and on
 *    same-origin non-GET/HEAD hops, removed when
 *    a downgrade lands a GET/HEAD same-origin;
 *    cors mode keeps the realm origin value across
 *    hops, while a no-cors chain that crosses an
 *    origin boundary taints - later hops send the
 *    serialized opaque origin "null" (sticky).
 *    303 downgrades any non-GET/HEAD to GET,
 *    301/302 only POST; a downgrade drops the body
 *    and the content headers. 307/308 preserve
 *    method and body. A redirect to a non-http(s)
 *    URL is a network error. Cookie suppression
 *    is likewise decided per hop.
 *  - WGATE-S2/S4: ONE preflight cache (16 entries,
 *    origin+URL+credentials keyed, PNA answers
 *    flagged, Access-Control-Max-Age default 5 s
 *    clamped to 86400 s, expiry inclusive so
 *    Max-Age: 0 never covers, a "*" allow-headers
 *    answer never covers authorization) shared by
 *    all three realms - page (jsrun.c delegates
 *    here, WGATE-S4), worker and SW; a covering
 *    hit skips the OPTIONS leg, an expired or
 *    non-covering entry re-preflights. The page
 *    realm no longer keeps a cache of its own.
 *  - WGATE-S11: non-http(s) targets are gated.
 *    data:/blob: ride the same CSP connect-src check
 *    as http(s) (an explicit data:/blob: source is
 *    required when a policy names connect-src;
 *    'self' and * never match them), then resolve
 *    locally: data: decodes (mime from the URL,
 *    default text/plain;charset=US-ASCII), blob:
 *    reads the registered bytes only when the
 *    creator origin embedded in the URL is the
 *    realm origin (a cross-origin or revoked blob
 *    is a network error in every mode; mode
 *    same-origin likewise refuses data:, whose
 *    origin is opaque). GET/HEAD only, HEAD body
 *    empty, type basic (never opaque, even
 *    no-cors). Every other scheme (file:, about:,
 *    ws:, javascript:, ...) is a network error
 *    after the CSP check, never sent anywhere.
 */
#ifndef ALEX_WGATE_H
#define ALEX_WGATE_H

/* mode / credentials values mirror jsrun.c CORS-S1 */
enum {
    WG_MODE_CORS = 0,
    WG_MODE_NOCORS = 1,
    WG_MODE_SAMEORIGIN = 2
};
enum {
    WG_CRED_SAMEORIGIN = 0,
    WG_CRED_OMIT = 1,
    WG_CRED_INCLUDE = 2
};
/* WGATE-S7: redirect mode (fetch init) */
enum {
    WG_REDIR_FOLLOW = 0,
    WG_REDIR_MANUAL = 1,
    WG_REDIR_ERROR = 2
};

/* parse an init mode / credentials string; returns
 * the WG_* value, or -1 for an invalid enum (the
 * caller rejects TypeError, the page rule) */
int wg_parse_mode(const char *s);
int wg_parse_cred(const char *s);
int wg_parse_redir(const char *s);
const char *wg_redir_name(int redir);
const char *wg_mode_name(int mode);
const char *wg_cred_name(int cred);

/* origin of an http(s) URL: scheme://authority,
 * lowercased, userinfo stripped, default port
 * stripped; "null" for anything else. Identical
 * rule to jsrun.c cors_origin_of. */
void wg_origin_of(const char *url, char *out, int cap);

struct wg_req {
    const char *worker_url; /* realm script URL: the
                               origin / address-space
                               initiator */
    const char *origin;     /* ORIGIN-S1: realm origin
                               override (blob:/data:
                               workers inherit the
                               creator origin, which
                               the script URL alone
                               does not carry); 0 =
                               derive from worker_url */
    const char *csp_realm_url; /* CSP-S2: script URL
                               keying the realm policy
                               slot (0 = page set) */
    const char *url;        /* resolved target */
    const char *method;     /* normalized by caller
                               (uppercase token) */
    const char *hdrtext;    /* author headers, CRLF
                               lines, may be 0;
                               forbidden names are
                               stripped here */
    const char *body;
    int blen;
    const char *ctype;      /* explicit Content-Type
                               for the body, may be 0 */
    int mode;               /* WG_MODE_* */
    int cred;               /* WG_CRED_* */
    int redir;              /* WG_REDIR_* (S7) */
    /* FETCHMETA-S1 arming for the wire request */
    const char *fm_init;    /* initiator URL (0 =
                               worker_url) */
    int fm_pol;             /* FM_POL_* resolved */
    const char *fm_mode;    /* Sec-Fetch-Mode (0 =
                               derived from mode) */
    const char *fm_dest;    /* Sec-Fetch-Dest (0 =
                               "empty") */
    int fm_no_ref;
};

struct wg_out {
    int status;        /* final HTTP status */
    int hlen;          /* bytes in caller's hdrs */
    char *body;        /* malloc'd, caller frees */
    int blen;
    int redirected;    /* WGATE-S2: at least one
                          redirect hop was followed */
    int opaque;        /* no-cors cross-origin: the
                          caller masks status/ok/url/
                          headers/body (body is kept
                          here for Cache storage,
                          which may hold opaque
                          responses) */
    int opaqueredir;   /* WGATE-S7: redirect manual
                          met a redirect - the caller
                          masks like opaque but the
                          type reads opaqueredirect */
    int xo;            /* final URL cross-origin vs
                          the worker origin */
    char origin[320];  /* worker origin */
    char final_url[512];
};

/* Run one gated synchronous fetch. hdrs/hdrcap receive
 * the raw final response header block (unfiltered;
 * use wg_filter_headers for the script-visible set).
 * Returns 0 on a response the realm may see (opaque
 * included), -1 on any gate refusal or transport
 * failure (the caller rejects TypeError). Serial
 * markers: "wgate blocked|preflight ok|preflight
 * blocked|opaque url=..." via js_host_marker. */
int wg_fetch(const struct wg_req *rq, char *hdrs,
             int hdrcap, struct wg_out *out);

/* Serialize the script-visible subset of a raw
 * response header block into out (CRLF lines, NUL
 * terminated): Set-Cookie never; same-origin
 * everything else; cross-origin the CORS-safelisted
 * response headers plus Access-Control-Expose-Headers
 * names ("*" only when not credentialed); opaque
 * nothing. Returns the byte length. */
int wg_filter_headers(const char *hdrs, int hlen,
                      int xo, int cred, int opaque,
                      char *out, int cap);

/* WGATE-S4: the shared three-realm preflight cache.
 * cred is WG_CRED_* (the page realm's CORS_CRED_*
 * values are identical: 0/1/2); nonsafe is the
 * comma-separated non-safelisted request header
 * names; pna asks for a private-network-flagged
 * answer. wg_pcache_covers returns 1 when a live
 * entry covers method+headers (expiry inclusive:
 * Max-Age: 0 never covers; "*" never covers
 * authorization). wg_pcache_store records a
 * validated preflight answer (methods/headers are
 * the Allow-Methods/Allow-Headers values, hdrs the
 * raw response block Max-Age is read from). */
/* WGATE-S11: 1 when url's scheme is http/https.
 * wg_nonhttp_fetch settles a data:/blob: target
 * locally (or refuses another scheme) for the page
 * realm, which runs its own CSP connect-src check
 * first; wg_fetch runs that check itself before
 * delegating here. origin is the realm origin,
 * mode WG_MODE_*, method normalized. hdrs/out are
 * filled like wg_fetch's. Returns 0 / -1. */
int wg_is_http_url(const char *url);
int wg_nonhttp_fetch(const char *url,
                     const char *origin,
                     const char *method, int mode,
                     char *hdrs, int hdrcap,
                     struct wg_out *out);

int wg_pcache_covers(const char *origin,
                     const char *url, int cred,
                     const char *method,
                     const char *nonsafe, int pna);
void wg_pcache_store(const char *origin,
                     const char *url, int cred,
                     const char *methods,
                     const char *headers,
                     const char *hdrs, int hlen,
                     int pna);

#endif
