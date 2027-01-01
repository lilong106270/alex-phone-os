/* coopcoep.h - COOPCOEP-S1: cross-origin isolation
 * subset (COOP / COEP / CORP / crossOriginIsolated).
 * Hooks shared by ui.c / jsrun.c / iframe.c /
 * worker.c / wasm.c into coopcoep.c. */
#ifndef ALEX_COOPCOEP_H
#define ALEX_COOPCOEP_H

enum {
    COOP_UNSAFE_NONE = 0,
    COOP_SAME_ORIGIN = 1,
    COOP_ALLOW_POPUPS = 2
};
enum {
    COEP_NONE = 0,
    COEP_REQUIRE_CORP = 1,
    COEP_CREDENTIALLESS = 2
};

/* document lifecycle: response headers install before
 * the parse, beside csp_page_begin */
void coop_page_begin(const char *url, const char *hdrs,
                     int hlen);
int coop_isolated(void);
int coop_coep_mode(void);      /* enforcing COEP_* */
int coop_credentialless(void); /* enforcing only */
/* 1 when url is cross-origin vs the page (opaque
 * schemes count as same-origin here: data:/blob: are
 * never gated) */
int coop_url_cross_origin(const char *url);
/* no-cors subresource response gate (img/script/style/
 * media/poster/fetch no-cors/worker script): CORP is
 * enforced on its own; COEP require-corp additionally
 * demands CORP opt-in or CORS ACAO on cross-origin
 * responses.  Returns 1 = allowed (or report-only),
 * 0 = blocked.  Violations record a serial marker and
 * queue a Reporting API report when the policy names
 * a report-to endpoint. */
int coop_subresource_allow(const char *kind,
                           const char *url,
                           const char *hdrs, int hlen);
/* iframe document gate: CORP on the child document,
 * plus the parent COEP rule (require-corp: the child
 * needs CORP opt-in or its own COEP).  *child_isolated
 * receives the child's crossOriginIsolated truth. */
void coop_font_queue(const char *url);
int coop_frame_allow(const char *url, const char *hdrs,
                     int hlen, int *child_isolated);

#endif
