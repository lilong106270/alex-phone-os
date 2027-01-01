/* csp.h - CSP-S1/CSP-S2: Content Security Policy
 * subset.  Directive ids shared by ui.c / jsrun.c /
 * iframe.c / worker.c hooks into csp.c.  (ui.c's CSP_*
 * names are the CSS cascade property slots,
 * unrelated.) */
#ifndef ALEX_CSP_H
#define ALEX_CSP_H

enum {
    CSPD_DEFAULT = 0,
    CSPD_SCRIPT,
    CSPD_STYLE,
    CSPD_IMG,
    CSPD_CONNECT,
    CSPD_FONT,
    CSPD_MEDIA,
    CSPD_FRAME,
    CSPD_CHILD,
    CSPD_WORKER,
    CSPD_OBJECT,
    CSPD_MANIFEST,
    CSPD_BASE_URI,
    CSPD_FORM_ACTION,
    CSPD_FRAME_ANCESTORS,
    CSPD_REQUIRE_TT,
    CSPD_TRUSTED_TYPES,
    CSPD_N
};

/* page lifecycle: header policies are installed before
 * the parse (inline <style> enters the cascade during
 * web_parse), meta policies as the parser meets them */
void csp_page_begin(const char *url, const char *hdrs,
                    int hlen);
void csp_add_meta(const char *content);
int csp_has_policy(void);
/* checks: 1 = allowed (or report-only), 0 = blocked.
 * A blocked / report-only check records a violation
 * (serial marker + queued securitypolicyviolation
 * event + report-uri POST when the policy names one). */
int csp_allow_url(int dir, const char *url);
/* external script/style element: URL source or nonce */
int csp_allow_url_nonce(int dir, const char *url,
                        const char *nonce);
int csp_allow_inline(int dir, const char *nonce,
                     const char *text, int len);
/* DYNLOAD-S1: a script element inserted by running
 * script (createElement + append, src set while
 * connected).  Under 'strict-dynamic' trust
 * propagates from the inserting script: the load is
 * admitted regardless of host sources (external) or
 * 'unsafe-inline' absence (inline).  Without
 * 'strict-dynamic' the ordinary URL/nonce (external)
 * or inline rules apply unchanged. */
int csp_allow_dynamic_script(const char *url,
                             const char *nonce);
int csp_allow_dynamic_inline(const char *nonce,
                             const char *text, int len);
/* inline style element/attribute: same check, but a
   repeated identical blocked text (relayout reparses,
   computed-style walks) records only one violation */
int csp_allow_inline_dedupe(int dir, const char *nonce,
                            const char *text, int len);
/* URL check recording a given blocked URL once per
   page (@font-face reparse walks) */
int csp_allow_url_dedupe(int dir, const char *url);
int csp_allow_eval(void);
/* CSP-S2: inline event-handler attribute / javascript:
 * URL body.  Allowed by 'unsafe-hashes' + a matching
 * sha256/384/512 hash source, or by 'unsafe-inline'
 * when no nonce/hash source or 'strict-dynamic'
 * makes the browser ignore it (script-src-attr folds
 * into script-src, stated). */
int csp_allow_inline_handler(const char *text, int len);
/* CSP-S2: style attribute: 'unsafe-hashes' + hash, or
 * 'unsafe-inline' under the same ignore rule */
int csp_allow_style_attr(const char *text, int len);
/* frame-ancestors on a child document's response
 * headers, against the embedding page's origin.
 * CSP-S2: X-Frame-Options DENY / SAMEORIGIN is
 * enforced alongside, unless an enforcing
 * frame-ancestors directive is present (the CSP
 * override rule). */
int csp_check_frame_ancestors(const char *hdrs, int hlen,
                              const char *child_url,
                              const char *parent_origin);
/* child-document own policy (iframe), CSP-S2: one
 * slot per frame index (cap 2 policies: header set +
 * meta), installed at load and kept for the frame's
 * lifetime so child script/handler connect-src (and
 * the other routed checks) consult it while that
 * frame's code runs.  csp_child_allow gates one
 * subresource of the child document: url+nonce for
 * external script/style, url alone for img/object,
 * text for inline script/style. */
void csp_child_begin(int idx, const char *url,
                     const char *hdrs, int hlen);
void csp_child_add_meta(int idx, const char *content);
int csp_child_allow(int idx, int dir, const char *url,
                    const char *nonce, const char *text,
                    int len);
int csp_child_allow_attr(int idx, const char *text,
                         int len);
/* CSP-S2: worker / service-worker realm policy.  The
 * script response's own CSP headers install into a
 * slot keyed by script URL (cap 8 realms, 2 policies
 * each, LRU); its connect-src (and importScripts
 * script-src) then governs that realm's fetch,
 * replacing the creating-page inheritance WGATE-S1
 * stated.  A response with no CSP header clears the
 * slot.  csp_realm_allow_url returns 1 allowed,
 * 0 blocked, -1 no realm policy (caller falls back
 * to the page policy, stated). */
void csp_realm_install(const char *script_url,
                       const char *hdrs, int hlen);
int csp_realm_allow_url(const char *script_url, int dir,
                        const char *url);
/* TT-S1 hooks: require-trusted-types-for 'script'
   mode (0 = absent, 1 = enforcing, 2 = report-only),
   trusted-types policy-name allowance, and sink
   violation recording (event + report-uri) */
int csp_tt_mode(void);
int csp_tt_policy_allowed(const char *name,
                          int *allow_dup);
void csp_tt_violation(const char *sink,
                      const char *sample);

#endif
