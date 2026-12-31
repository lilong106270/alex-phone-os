/* sri.h - SRI-S1: Subresource Integrity + Client
 * Hints subset.  Hooks shared by ui.c / jsrun.c /
 * iframe.c / worker.c into sri.c. */
#ifndef ALEX_SRI_H
#define ALEX_SRI_H

/* crossorigin attribute state */
enum {
    SRI_CORS_ABSENT = -1, /* no attribute: no-cors */
    SRI_CORS_ANON = 0,    /* "" / anonymous / invalid */
    SRI_CORS_CREDS = 1    /* use-credentials */
};

/* parse a crossorigin attribute value; NULL (absent)
 * returns SRI_CORS_ABSENT, "" and any invalid value
 * are the anonymous state (the HTML enumerated
 * attribute rule) */
int sri_crossorigin_mode(const char *attr);

/* origin helpers (scheme/host/effective-port) */
int sri_same_origin(const char *a, const char *b);
void sri_origin(const char *url, char *out, int cap);
int sri_trustworthy(const char *url);

/* Verify one fetched script/stylesheet body.
 *   kind       "script" / "style" (marker text)
 *   initiator  document URL that referenced it
 *   final_url  URL after redirects
 *   integrity  integrity attribute ("" / NULL = none)
 *   cors_mode  SRI_CORS_* from the element
 *   hdrs/hlen  final response header block
 *   body/len   exact response bytes (pre-truncation)
 * Returns 1 when the resource may execute/apply
 * (including no valid integrity metadata, the SRI
 * eligibility rule), 0 when it must be blocked:
 * strongest-algorithm digest mismatch, cross-origin
 * integrity without a CORS mode (opaque response),
 * or a CORS-mode cross-origin response whose
 * Access-Control-Allow-Origin (and, for
 * use-credentials, Allow-Credentials) does not pass.
 * A serial marker records every enforced verdict. */
int sri_check(const char *kind, const char *initiator,
              const char *final_url,
              const char *integrity, int cors_mode,
              const char *hdrs, int hlen,
              const unsigned char *body, int len);

/* load/error events for script/link elements.  The
 * fetch paths run before the page JS context exists,
 * so events queue here and ui.c dispatches them once
 * the page scripts have run (handlers an earlier
 * inline script registered still observe them). */
void sri_queue_event(int node, int is_error);
int sri_pending_events(void);
void sri_dispatch_events(void);
void sri_clear_events(void);

/* Client Hints.  Low-entropy Sec-CH-UA / -Mobile /
 * -Platform ride every request to a potentially
 * trustworthy target (the fm_headers call sites in
 * ui.c plus the WebSocket upgrade).  High-entropy
 * hints ride only after the target origin opted in
 * with Accept-CH (observed in web_split_response)
 * and only first-party (initiator same-origin with
 * the target, or a browser-UI navigation): cross-
 * origin delegation via Permissions-Policy ch-*
 * features is not modelled, stated.  The opt-in
 * cache is browser-global, session-scoped, cap 16
 * origins. */
int ch_headers(const char *target,
               const char *initiator, int nav_ui,
               char *out, int cap);
void ch_observe(const char *url, const char *hdrs,
                int hlen);

/* navigator.userAgentData (page + worker realms)
 * is installed by sri_install_uadata in sri.c,
 * declared at its jsrun.c / worker.c call sites
 * like the other module installs. */

#endif
