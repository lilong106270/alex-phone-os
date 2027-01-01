/* fetchmeta.h - FETCHMETA-S1: Fetch Metadata +
 * Referrer Policy subset.  Hooks shared by ui.c /
 * jsrun.c / iframe.c / worker.c / sw.c into
 * fetchmeta.c. */
#ifndef ALEX_FETCHMETA_H
#define ALEX_FETCHMETA_H

/* referrer policies; FM_POL_NONE means "no usable
 * override" at the call sites that resolve one */
enum {
    FM_POL_NONE = -1,
    FM_POL_NO_REFERRER = 0,
    FM_POL_NO_REFERRER_WHEN_DOWNGRADE = 1,
    FM_POL_ORIGIN = 2,
    FM_POL_ORIGIN_WHEN_CROSS_ORIGIN = 3,
    FM_POL_SAME_ORIGIN = 4,
    FM_POL_STRICT_ORIGIN = 5,
    FM_POL_STRICT_ORIGIN_WHEN_CROSS_ORIGIN = 6,
    FM_POL_UNSAFE_URL = 7
};
#define FM_POL_DEFAULT \
    FM_POL_STRICT_ORIGIN_WHEN_CROSS_ORIGIN

/* one request's metadata context: who initiated it,
 * under which referrer policy, and the fetch
 * metadata mode/destination/user-activation shape.
 * site_none marks a browser-UI navigation (typed
 * address / bookmark): Sec-Fetch-Site: none and no
 * Referer, whatever the initiator field holds. */
struct fm_ctx {
    int used;
    char initiator[512];
    int policy; /* FM_POL_* (resolved) */
    char mode[24]; /* navigate / nested-navigate /
                      no-cors / cors / same-origin /
                      websocket */
    char dest[24]; /* document / iframe / image /
                      script / style / font / audio /
                      video / track / worker /
                      sharedworker / serviceworker /
                      manifest / embed / object /
                      empty */
    int user;      /* Sec-Fetch-User: ?1 */
    int site_none;
    int no_referrer; /* FETCHMETA: explicit referrer:"" - site still from initiator, no Referer */
    int cors_origin; /* SRI-S1: send Origin on a
                        cross-origin CORS-mode request
                        (script/link crossorigin) */
    int origin_always; /* ORIGIN-S2: send Origin on
                        every hop, same-origin hops
                        included (form POST navigation,
                        WebSocket handshake, manifest
                        cors fetch, sendBeacon's plan
                        twin in jsrun.c).  The value is
                        origin_value when the caller
                        captured the initiator document's
                        effective origin (opaque =
                        "null", document.domain relaxed
                        form included); otherwise it is
                        derived from the initiator URL,
                        and an opaque / non-http(s) /
                        empty initiator serializes as
                        "null" (the spec rule).  The ctx
                        rides the whole redirect walk
                        unchanged, so the header is kept
                        on every hop - including a
                        301/302/303 downgrade to GET -
                        stated, matching the fetch
                        layer's per-hop Origin tainting
                        rather than dropping it. */
    char origin_value[320]; /* ORIGIN-S2: captured
                        effective origin, "" = derive
                        from initiator */
    int mode_hop;    /* WGATE-S10: classic-script
                        import (importScripts) -
                        Sec-Fetch-Mode is recomputed
                        per redirect hop against the
                        initiator: same-origin hop
                        "same-origin", cross-origin
                        hop "no-cors", instead of
                        keeping the initial URL's
                        mode across the boundary */
};

int fm_policy_parse(const char *s);
const char *fm_policy_name(int policy);
/* element override: a valid referrerpolicy attribute
 * wins; rel=noreferrer forces no-referrer; anything
 * else returns FM_POL_NONE (use the document policy) */
int fm_override_policy(const char *attr,
                       const char *rel);
int fm_header_policy(const char *hdrs, int hlen);

void fm_ctx_init(struct fm_ctx *ctx,
                 const char *initiator, int policy,
                 const char *mode, const char *dest,
                 int user);
void fm_ctx_nav_ui(struct fm_ctx *ctx, int user);

/* serialize the Referer + Sec-Fetch-* header lines
 * for one request to target (CRLF-terminated, NUL
 * terminated); returns the byte length.  Sec-Fetch
 * rides only to potentially trustworthy targets
 * (https/wss, localhost, loopback), the Fetch
 * Metadata rule. */
int fm_headers(const struct fm_ctx *ctx,
               const char *target, char *out, int cap);
/* the Referer value alone ("" when suppressed) */
void fm_referrer_value(const char *initiator,
                       int policy, const char *target,
                       char *out, int cap);
/* same-origin / same-site / cross-site / none */
void fm_site_value(const struct fm_ctx *ctx,
                   const char *target, char *out,
                   int cap);
/* a redirect response may restate the policy for
 * the remaining hops (Referrer-Policy on a 3xx) */
void fm_redirect_policy(struct fm_ctx *ctx,
                        const char *hdrs, int hlen);

/* armed context for the serial request builders in
 * ui.c (a small stack: nested loads restore the
 * outer context) */
void fm_arm(const struct fm_ctx *ctx);
void fm_disarm(void);
int fm_armed_headers(const char *target, char *out,
                     int cap);
struct fm_ctx *fm_armed_ctx(void);

/* document lifecycle: the Referrer-Policy response
 * header installs before the parse, beside
 * pp_page_begin; nav is the navigation context that
 * produced this document (NULL = browser UI), from
 * which document.referrer is computed */
void fm_page_begin(const char *url, const char *hdrs,
                   int hlen,
                   const struct fm_ctx *nav);
void fm_meta_referrer(const char *content);
int fm_page_policy(void);
const char *fm_document_referrer(void);
const char *fm_page_url(void);
/* the policy / initiator of the document whose
 * script is running (top page or iframe child) */
int fm_current_policy(void);
void fm_current_initiator(char *out, int cap);

/* iframe child document (idx 0..7) */
void fm_frame_begin(int idx, const char *child_url,
                    const char *hdrs, int hlen,
                    const struct fm_ctx *nav);
const char *fm_frame_referrer(int idx);
void fm_frame_url(int idx, char *out, int cap);
int fm_frame_policy(int idx);

void *fm_live_table(int *size);

#endif
