/* csp.h - CSP-S1: Content Security Policy subset.
 * Directive ids shared by ui.c / jsrun.c / iframe.c /
 * worker.c hooks into csp.c.  (ui.c's CSP_* names are
 * the CSS cascade property slots, unrelated.) */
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
/* inline style element/attribute: same check, but a
   repeated identical blocked text (relayout reparses,
   computed-style walks) records only one violation */
int csp_allow_inline_dedupe(int dir, const char *nonce,
                            const char *text, int len);
/* URL check recording a given blocked URL once per
   page (@font-face reparse walks) */
int csp_allow_url_dedupe(int dir, const char *url);
int csp_allow_eval(void);
/* frame-ancestors on a child document's response
 * headers, against the embedding page's origin */
int csp_check_frame_ancestors(const char *hdrs, int hlen,
                              const char *child_url,
                              const char *parent_origin);
/* child-document own policy (iframe): parse the child's
 * header policy into a scratch slot and gate its inline
 * / external scripts.  Returns 1 when allowed. */
void csp_child_begin(const char *url, const char *hdrs,
                     int hlen);
int csp_child_allow_script(const char *url,
                           const char *nonce,
                           const char *text, int len);
void csp_child_end(void);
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
