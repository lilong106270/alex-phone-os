/* permpol.h - PERMPOL-S1: Permissions Policy subset.
 * Hooks shared by ui.c / jsrun.c / iframe.c and the
 * feature modules (record/device/pay/webusb/serial/
 * midi/clip/sensor/xr/cred/speech) into permpol.c. */
#ifndef ALEX_PERMPOL_H
#define ALEX_PERMPOL_H

/* document lifecycle: the Permissions-Policy (and
 * legacy Feature-Policy / report-only) response
 * headers install before the parse, beside
 * coop_page_begin */
void pp_page_begin(const char *url, const char *hdrs,
                   int hlen);

/* iframe child document: compute the child's
 * effective policy from the parent policy, the
 * element allow attribute (allowfullscreen legacy)
 * and the child response header.  inherit_origin is
 * set for srcdoc / about:blank children, whose
 * origin is the parent's.  idx is the iframe.c
 * frame index (0..7). */
void pp_frame_begin(int idx, const char *child_url,
                    const char *allow_attr,
                    int allowfullscreen,
                    const char *child_hdrs,
                    int child_hlen,
                    int inherit_origin);

/* 1 when the feature is allowed for the document
 * whose script is running (top page, or the iframe
 * child named by iframe_cur_frame).  A block records
 * a serial marker.  Unknown features return 1 here
 * (gates only ask about known ones); the JS
 * allowsFeature face answers false for them. */
int pp_allows(const char *feature);

#endif
