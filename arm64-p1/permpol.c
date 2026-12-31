/* permpol.c - PERMPOL-S1: Permissions Policy subset.
 *
 * The Permissions-Policy response header (plus the
 * legacy Feature-Policy syntax and the report-only
 * form), the iframe allow attribute delegation
 * (bare feature = src origin, allowlist forms,
 * allowfullscreen legacy), document.permissionsPolicy
 * (allowsFeature / features / allowedFeatures /
 * getAllowlistForFeature) on the top document, on
 * iframe child documents and on the iframe element
 * itself, and feature gates wired into the existing
 * permission stores: getUserMedia (camera /
 * microphone), geolocation, battery, screen wake
 * lock, PaymentRequest.show (payment), WebUSB /
 * WebBluetooth / WebNFC (usb / bluetooth / nfc),
 * Web Serial / WebHID (serial / hid), Web MIDI
 * (midi), clipboard read/write + Web Share
 * (clipboard-read / clipboard-write / web-share),
 * Generic Sensor start (accelerometer / gyroscope /
 * magnetometer / ambient-light-sensor), WebXR
 * requestSession (xr-spatial-tracking), WebAuthn
 * get/create (publickey-credentials-get / -create),
 * speech recognition (microphone), element
 * fullscreen / picture-in-picture, and
 * navigator.permissions.query reporting denied for
 * policy-blocked features.
 *
 * Policy model: each feature has a default allowlist
 * (self for most, * for autoplay / gamepad /
 * picture-in-picture / attribution-reporting /
 * browsing-topics, Chrome-shaped).  A header
 * directive replaces the default for that document.
 * An iframe child's effective policy is the
 * intersection of the delegation (parent policy
 * through the allow attribute: bare feature delegates
 * to the src origin; a feature absent from allow is
 * inherited by a same-origin child, delegated to
 * nobody cross-origin unless its default is *) and
 * the child's own header policy.  srcdoc /
 * about:blank children inherit the parent origin and
 * policy, narrowed by their allow attribute.
 *
 * Stated subset: allowlists cap 4 origins; unknown
 * directives are ignored; a directive naming an
 * unparseable origin drops that entry; report-only
 * violations record a serial marker only (no
 * Reporting API body); autoplay / display-capture /
 * encrypted-media / storage-access / local-fonts /
 * idle-detection / window-management /
 * speaker-selection / compute-pressure / sync-xhr
 * are listed and queryable but have no gate (no
 * such API surface, or play() is not autoplay);
 * worker realms have no permissionsPolicy face and
 * their feature calls are not gated (CORS-S1
 * precedent); nested iframes delegate from the top
 * page policy (iframe.c parent model).  Per-page
 * state lives in g_pp, which joins the TAB-S2
 * live-page blob via pp_live_table. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "quickjs.h"
#include "permpol.h"

extern void js_host_marker(const char *text);
extern int iframe_cur_frame(void); /* iframe.c */

/* ---------- small helpers ---------- */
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
static int ci_prefix(const char *s, const char *pre)
{
    while (*pre) {
        char x = *s++, y = *pre++;
        if (!x) return 0;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
    }
    return 1;
}
static void scopy(char *dst, const char *src, int cap)
{
    int i = 0;
    if (!src) src = "";
    while (src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}
static int is_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\n' ||
           c == '\r' || c == '\f';
}
static char lower_c(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

/* origin of an absolute URL: scheme://host[:port]
 * with the default port stripped; opaque schemes
 * and unparseable input give "null" (iframe.c
 * shape) */
static void origin_of_url(const char *url, char *out,
                          int cap)
{
    const char *p = url ? strstr(url, "://") : 0;
    const char *auth, *end;
    int i, n;
    if (!p || p == url) {
        scopy(out, "null", cap);
        return;
    }
    auth = p + 3;
    end = auth;
    while (*end && *end != '/' && *end != '?' &&
           *end != '#')
        end++;
    {
        const char *at = 0, *q;
        for (q = auth; q < end; q++)
            if (*q == '@') at = q;
        if (at) auth = at + 1;
    }
    if (auth >= end) {
        scopy(out, "null", cap);
        return;
    }
    n = 0;
    for (i = 0; url + i < p && n < cap - 1; i++)
        out[n++] = lower_c(url[i]);
    if (n + 3 < cap) {
        out[n++] = ':';
        out[n++] = '/';
        out[n++] = '/';
    }
    {
        /* strip a default port */
        const char *host_end = end;
        const char *pc = 0, *q;
        int is_https = ci_prefix(url, "https://");
        int is_http = ci_prefix(url, "http://");
        for (q = auth; q < end; q++)
            if (*q == ':') pc = q;
        if (pc && pc + 1 < end) {
            int port = atoi(pc + 1);
            if ((is_http && port == 80) ||
                (is_https && port == 443))
                host_end = pc;
        }
        for (q = auth; q < host_end && n < cap - 1; q++)
            out[n++] = lower_c(*q);
    }
    out[n] = 0;
}

/* ---------- feature table ---------- */
enum { PP_DEF_SELF = 0, PP_DEF_ALL = 1 };
static const struct {
    const char *name;
    int def;
} pp_features[] = {
    { "accelerometer", PP_DEF_SELF },
    { "ambient-light-sensor", PP_DEF_SELF },
    { "attribution-reporting", PP_DEF_ALL },
    { "autoplay", PP_DEF_ALL },
    { "battery", PP_DEF_SELF },
    { "bluetooth", PP_DEF_SELF },
    { "browsing-topics", PP_DEF_ALL },
    { "camera", PP_DEF_SELF },
    { "clipboard-read", PP_DEF_SELF },
    { "clipboard-write", PP_DEF_SELF },
    { "compute-pressure", PP_DEF_SELF },
    { "display-capture", PP_DEF_SELF },
    { "encrypted-media", PP_DEF_SELF },
    { "fullscreen", PP_DEF_SELF },
    { "gamepad", PP_DEF_ALL },
    { "geolocation", PP_DEF_SELF },
    { "gyroscope", PP_DEF_SELF },
    { "hid", PP_DEF_SELF },
    { "idle-detection", PP_DEF_SELF },
    { "local-fonts", PP_DEF_SELF },
    { "magnetometer", PP_DEF_SELF },
    { "microphone", PP_DEF_SELF },
    { "midi", PP_DEF_SELF },
    { "nfc", PP_DEF_SELF },
    { "payment", PP_DEF_SELF },
    { "picture-in-picture", PP_DEF_ALL },
    { "private-network-access", PP_DEF_SELF },
    { "publickey-credentials-create", PP_DEF_SELF },
    { "publickey-credentials-get", PP_DEF_SELF },
    { "screen-wake-lock", PP_DEF_SELF },
    { "serial", PP_DEF_SELF },
    { "speaker-selection", PP_DEF_SELF },
    { "storage-access", PP_DEF_SELF },
    { "sync-xhr", PP_DEF_SELF },
    { "usb", PP_DEF_SELF },
    { "web-share", PP_DEF_SELF },
    { "window-management", PP_DEF_SELF },
    { "xr-spatial-tracking", PP_DEF_SELF },
};
#define PP_NFEATURES \
    (int)(sizeof(pp_features) / sizeof(pp_features[0]))

static int pp_feature_index(const char *name)
{
    int i;
    if (!name) return -1;
    for (i = 0; i < PP_NFEATURES; i++)
        if (ci_eq(name, pp_features[i].name))
            return i;
    return -1;
}

/* ---------- allowlists ---------- */
enum { PP_AL_NONE = 0, PP_AL_ALL = 1, PP_AL_LIST = 2 };
#define PP_AL_MAX 4
struct pp_allow {
    int kind;
    int n;
    char origins[PP_AL_MAX][160];
};
static void al_none(struct pp_allow *a)
{
    memset(a, 0, sizeof *a);
    a->kind = PP_AL_NONE;
}
static void al_all(struct pp_allow *a)
{
    memset(a, 0, sizeof *a);
    a->kind = PP_AL_ALL;
}
static void al_add(struct pp_allow *a, const char *origin)
{
    int i;
    if (a->kind == PP_AL_ALL) return;
    if (!origin || !origin[0] || ci_eq(origin, "null"))
        return;
    for (i = 0; i < a->n; i++)
        if (ci_eq(a->origins[i], origin))
            return;
    if (a->n >= PP_AL_MAX) return;
    a->kind = PP_AL_LIST;
    scopy(a->origins[a->n++], origin, 160);
}
static int al_contains(const struct pp_allow *a,
                       const char *origin)
{
    int i;
    if (a->kind == PP_AL_ALL) return 1;
    if (a->kind != PP_AL_LIST || !origin) return 0;
    for (i = 0; i < a->n; i++)
        if (ci_eq(a->origins[i], origin))
            return 1;
    return 0;
}
/* out = a intersect b */
static void al_intersect(struct pp_allow *out,
                         const struct pp_allow *a,
                         const struct pp_allow *b)
{
    struct pp_allow r;
    int i;
    al_none(&r);
    if (a->kind == PP_AL_ALL && b->kind == PP_AL_ALL) {
        al_all(&r);
    } else if (a->kind == PP_AL_ALL) {
        r = *b;
    } else if (b->kind == PP_AL_ALL) {
        r = *a;
    } else {
        for (i = 0; i < a->n; i++)
            if (al_contains(b, a->origins[i]))
                al_add(&r, a->origins[i]);
    }
    *out = r;
}
static void al_default(struct pp_allow *a, int fi,
                       const char *doc_origin)
{
    if (pp_features[fi].def == PP_DEF_ALL)
        al_all(a);
    else {
        al_none(a);
        al_add(a, doc_origin);
    }
}

/* ---------- page state ---------- */
#define PP_MAX_FRAMES 8
struct pp_doc {
    int used;
    char origin[160];
    struct pp_allow allow[PP_NFEATURES];
};
static struct {
    char page_url[512];
    struct pp_doc top;
    struct pp_doc frames[PP_MAX_FRAMES];
    /* report-only header policy (top document) */
    int has_ro;
    struct pp_allow ro[PP_NFEATURES];
    /* JS surface state (rides the live blob) */
    JSContext *js_ctx;
    JSValue glob;
    JSValue top_obj;
    JSValue frame_obj[PP_MAX_FRAMES];
} g_pp;

static void doc_defaults(struct pp_doc *d,
                         const char *origin)
{
    int i;
    memset(d, 0, sizeof *d);
    d->used = 1;
    scopy(d->origin, origin, (int)sizeof d->origin);
    for (i = 0; i < PP_NFEATURES; i++)
        al_default(&d->allow[i], i, origin);
}

/* ---------- header parsing ---------- */
static int hdr_get(const char *hdrs, int hlen,
                   const char *name, char *out, int cap)
{
    int p = 0, nl = (int)strlen(name);
    if (!hdrs || hlen <= 0) return -1;
    while (p < hlen) {
        int ls = p, le = p, e;
        while (le < hlen && hdrs[le] != '\n') le++;
        e = le;
        if (e > ls && hdrs[e - 1] == '\r') e--;
        if (e - ls > nl && hdrs[ls + nl] == ':' &&
            ci_prefix(hdrs + ls, name)) {
            const char *v = hdrs + ls + nl + 1;
            int n = e - (ls + nl + 1);
            while (n > 0 && is_ws(v[0])) {
                v++;
                n--;
            }
            while (n > 0 && is_ws(v[n - 1])) n--;
            if (n >= cap) n = cap - 1;
            memcpy(out, v, (size_t)n);
            out[n] = 0;
            return n;
        }
        p = le + 1;
    }
    return -1;
}

/* Parse one allowlist body (the inside of the
 * parentheses, or a bare token run) into `out`.
 * self_origin resolves 'self' (quoted or bare),
 * src_origin resolves 'src' (allow attribute only;
 * pass 0 in headers, where src is invalid and the
 * entry drops).  Returns 1 when the body was a
 * well-formed allowlist. */
static int parse_allowlist(const char *body,
                           const char *self_origin,
                           const char *src_origin,
                           struct pp_allow *out)
{
    const char *p = body;
    al_none(out);
    while (*p) {
        char tok[200];
        int n = 0, quoted = 0;
        while (*p && is_ws(*p)) p++;
        if (!*p) break;
        if (*p == '"') {
            quoted = 1;
            p++;
            while (*p && *p != '"' && n < 199)
                tok[n++] = *p++;
            if (*p == '"') p++;
        } else {
            while (*p && !is_ws(*p) && n < 199)
                tok[n++] = *p++;
        }
        tok[n] = 0;
        if (!tok[0]) continue;
        if (!quoted && ci_eq(tok, "*")) {
            al_all(out);
            return 1;
        }
        if (ci_eq(tok, "self")) {
            if (self_origin)
                al_add(out, self_origin);
        } else if (ci_eq(tok, "src")) {
            if (src_origin)
                al_add(out, src_origin);
        } else if (ci_eq(tok, "none")) {
            /* 'none' contributes nothing; combined
               with origins it is ignored (stated) */
        } else if (strstr(tok, "://")) {
            char org[160];
            origin_of_url(tok, org, (int)sizeof org);
            al_add(out, org);
        }
        /* anything else drops (stated) */
    }
    return 1;
}

/* Permissions-Policy header value: comma-separated
 * directives  feature=(allowlist) | feature=* |
 * feature=() .  Applies onto doc (directives replace
 * the default for that feature).  When ro is set the
 * directives land in the report-only table instead. */
static void parse_pp_header(const char *val,
                            struct pp_doc *doc, int ro)
{
    const char *p = val;
    while (*p) {
        char name[64];
        int n = 0, fi;
        while (*p && (is_ws(*p) || *p == ',')) p++;
        if (!*p) break;
        while (*p && *p != '=' && *p != ',' &&
               !is_ws(*p) && n < 63)
            name[n++] = lower_c(*p++);
        name[n] = 0;
        while (*p && is_ws(*p)) p++;
        if (*p != '=') {
            /* malformed directive: skip to comma */
            while (*p && *p != ',') p++;
            continue;
        }
        p++; /* '=' */
        while (*p && is_ws(*p)) p++;
        fi = pp_feature_index(name);
        if (*p == '(') {
            char body[1024];
            int m = 0, depth = 1;
            p++;
            while (*p && depth > 0) {
                if (*p == '(') depth++;
                else if (*p == ')') {
                    depth--;
                    if (depth == 0) {
                        p++;
                        break;
                    }
                }
                if (m < 1023) body[m++] = *p;
                p++;
            }
            body[m] = 0;
            if (fi >= 0) {
                struct pp_allow a;
                parse_allowlist(body, doc->origin, 0,
                                &a);
                if (ro)
                    g_pp.ro[fi] = a;
                else
                    doc->allow[fi] = a;
            }
        } else {
            char tok[200];
            int m = 0;
            while (*p && *p != ',' && !is_ws(*p) &&
                   m < 199)
                tok[m++] = *p++;
            tok[m] = 0;
            if (fi >= 0) {
                struct pp_allow a;
                if (ci_eq(tok, "*"))
                    al_all(&a);
                else
                    parse_allowlist(tok, doc->origin, 0,
                                    &a);
                if (ro)
                    g_pp.ro[fi] = a;
                else
                    doc->allow[fi] = a;
            }
        }
        while (*p && *p != ',') p++;
    }
}

/* Legacy Feature-Policy header value:
 * semicolon-separated  feature 'self' 'none' *
 * "origin" ...  Only applied for features the
 * Permissions-Policy header did not name (the
 * caller tracks that by applying legacy first). */
static void parse_fp_header(const char *val,
                            struct pp_doc *doc)
{
    const char *p = val;
    while (*p) {
        char name[64], body[1024];
        int n = 0, m = 0, fi;
        while (*p && (is_ws(*p) || *p == ';')) p++;
        if (!*p) break;
        while (*p && !is_ws(*p) && *p != ';' && n < 63)
            name[n++] = lower_c(*p++);
        name[n] = 0;
        while (*p && *p != ';' && m < 1023)
            body[m++] = *p++;
        body[m] = 0;
        fi = pp_feature_index(name);
        if (fi >= 0) {
            /* legacy quotes are single quotes; turn
               them into double quotes for the shared
               allowlist parser ('self' / 'none') */
            int i;
            struct pp_allow a;
            for (i = 0; body[i]; i++)
                if (body[i] == '\'')
                    body[i] = '"';
            parse_allowlist(body, doc->origin, 0, &a);
            doc->allow[fi] = a;
        }
    }
}

static void apply_doc_headers(struct pp_doc *doc,
                              const char *hdrs, int hlen,
                              int top)
{
    char val[2048];
    int i;
    if (hdr_get(hdrs, hlen, "feature-policy", val,
                (int)sizeof val) >= 0)
        parse_fp_header(val, doc);
    if (hdr_get(hdrs, hlen, "permissions-policy", val,
                (int)sizeof val) >= 0)
        parse_pp_header(val, doc, 0);
    if (top &&
        hdr_get(hdrs, hlen,
                "permissions-policy-report-only", val,
                (int)sizeof val) >= 0) {
        g_pp.has_ro = 1;
        for (i = 0; i < PP_NFEATURES; i++)
            al_default(&g_pp.ro[i], i, doc->origin);
        parse_pp_header(val, doc, 1);
    }
}

void pp_page_begin(const char *url, const char *hdrs,
                   int hlen)
{
    char origin[160], buf[384];
    int i, restricted = 0;
    memset(&g_pp, 0, sizeof g_pp);
    g_pp.glob = JS_UNDEFINED;
    g_pp.top_obj = JS_UNDEFINED;
    for (i = 0; i < PP_MAX_FRAMES; i++)
        g_pp.frame_obj[i] = JS_UNDEFINED;
    scopy(g_pp.page_url, url,
          (int)sizeof g_pp.page_url);
    origin_of_url(url, origin, (int)sizeof origin);
    doc_defaults(&g_pp.top, origin);
    apply_doc_headers(&g_pp.top, hdrs, hlen, 1);
    for (i = 0; i < PP_NFEATURES; i++)
        if (!al_contains(&g_pp.top.allow[i], origin))
            restricted++;
    if (restricted || g_pp.has_ro) {
        snprintf(buf, sizeof buf,
                 "PERMPOL policy restricted=%d ro=%d "
                 "origin=%s url=%s",
                 restricted, g_pp.has_ro, origin,
                 url ? url : "");
        js_host_marker(buf);
    }
}

/* iframe allow attribute: semicolon-separated
 * directives  feature [allowlist]  where a bare
 * feature delegates to the src origin and the
 * allowlist is space-separated self/src/star/"origin"
 * (no parentheses).  Fills seen[] + lists[] for the
 * features named. */
static void parse_allow_attr(const char *val,
                             const char *parent_origin,
                             const char *src_origin,
                             int *seen,
                             struct pp_allow *lists)
{
    const char *p = val;
    if (!val) return;
    while (*p) {
        char name[64], body[1024];
        int n = 0, m = 0, fi;
        while (*p && (is_ws(*p) || *p == ';')) p++;
        if (!*p) break;
        while (*p && !is_ws(*p) && *p != ';' && n < 63)
            name[n++] = lower_c(*p++);
        name[n] = 0;
        while (*p && *p != ';' && m < 1023)
            body[m++] = *p++;
        body[m] = 0;
        fi = pp_feature_index(name);
        if (fi < 0) continue;
        seen[fi] = 1;
        /* trim the body: empty means bare feature */
        {
            const char *b = body;
            while (*b && is_ws(*b)) b++;
            if (!*b) {
                al_none(&lists[fi]);
                al_add(&lists[fi], src_origin);
            } else {
                parse_allowlist(body, parent_origin,
                                src_origin, &lists[fi]);
            }
        }
    }
}

void pp_frame_begin(int idx, const char *child_url,
                    const char *allow_attr,
                    int allowfullscreen,
                    const char *child_hdrs,
                    int child_hlen,
                    int inherit_origin)
{
    struct pp_doc child, *out;
    int seen[PP_NFEATURES];
    struct pp_allow lists[PP_NFEATURES];
    char child_origin[160], buf[448];
    int i, same_origin, restricted = 0;
    if (idx < 0 || idx >= PP_MAX_FRAMES) return;
    if (inherit_origin)
        scopy(child_origin, g_pp.top.origin,
              (int)sizeof child_origin);
    else
        origin_of_url(child_url, child_origin,
                      (int)sizeof child_origin);
    same_origin = ci_eq(child_origin, g_pp.top.origin);
    memset(seen, 0, sizeof seen);
    for (i = 0; i < PP_NFEATURES; i++)
        al_none(&lists[i]);
    parse_allow_attr(allow_attr, g_pp.top.origin,
                     child_origin, seen, lists);
    if (allowfullscreen) {
        int fi = pp_feature_index("fullscreen");
        if (fi >= 0 && !seen[fi]) {
            seen[fi] = 1;
            al_all(&lists[fi]);
        }
    }
    /* the child's own header policy over defaults */
    doc_defaults(&child, child_origin);
    if (!inherit_origin)
        apply_doc_headers(&child, child_hdrs,
                          child_hlen, 0);
    out = &g_pp.frames[idx];
    memset(out, 0, sizeof *out);
    out->used = 1;
    scopy(out->origin, child_origin,
          (int)sizeof out->origin);
    for (i = 0; i < PP_NFEATURES; i++) {
        struct pp_allow delegation;
        if (seen[i]) {
            /* the allow attribute can only narrow
               what the parent itself may use */
            al_intersect(&delegation, &lists[i],
                         &g_pp.top.allow[i]);
            /* ...except a bare/src delegation of a
               feature the parent holds for itself:
               delegating to the child origin is the
               whole point, and the parent allowlist
               (self) never contains the child origin.
               The spec rule: the container policy is
               the allowlist; the parent's own policy
               must allow the feature for the parent
               origin. */
            if (al_contains(&g_pp.top.allow[i],
                            g_pp.top.origin))
                delegation = lists[i];
        } else if (same_origin) {
            delegation = g_pp.top.allow[i];
        } else if (pp_features[i].def == PP_DEF_ALL &&
                   al_contains(&g_pp.top.allow[i],
                               g_pp.top.origin)) {
            al_all(&delegation);
        } else {
            al_none(&delegation);
        }
        al_intersect(&out->allow[i], &delegation,
                     &child.allow[i]);
        if (!al_contains(&out->allow[i], child_origin))
            restricted++;
    }
    snprintf(buf, sizeof buf,
             "PERMPOL frame idx=%d origin=%s "
             "restricted=%d url=%s",
             idx, child_origin, restricted,
             child_url ? child_url : "");
    js_host_marker(buf);
}

/* ---------- gates ---------- */
static struct pp_doc *current_doc(void)
{
    int f = iframe_cur_frame();
    if (f >= 0 && f < PP_MAX_FRAMES &&
        g_pp.frames[f].used)
        return &g_pp.frames[f];
    return &g_pp.top;
}

int pp_allows(const char *feature)
{
    int fi = pp_feature_index(feature);
    struct pp_doc *d;
    char buf[256];
    if (fi < 0) return 1;
    d = current_doc();
    if (al_contains(&d->allow[fi], d->origin))
        return 1;
    snprintf(buf, sizeof buf,
             "PERMPOL blocked feature=%s origin=%s",
             pp_features[fi].name, d->origin);
    js_host_marker(buf);
    return 0;
}

/* report-only would-block marker, top document */
static void pp_ro_check(int fi)
{
    char buf[256];
    if (!g_pp.has_ro) return;
    if (al_contains(&g_pp.ro[fi], g_pp.top.origin))
        return;
    snprintf(buf, sizeof buf,
             "PERMPOL report-only feature=%s origin=%s",
             pp_features[fi].name, g_pp.top.origin);
    js_host_marker(buf);
}

/* ---------- JS face ---------- */
/* magic: 0 = top document, 1..8 = frame idx + 1 */
static struct pp_doc *doc_of_magic(int magic)
{
    if (magic >= 1 && magic <= PP_MAX_FRAMES &&
        g_pp.frames[magic - 1].used)
        return &g_pp.frames[magic - 1];
    if (magic >= 1 && magic <= PP_MAX_FRAMES)
        return 0;
    return &g_pp.top;
}

static JSValue pp_allows_feature(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv,
                                 int magic)
{
    struct pp_doc *d = doc_of_magic(magic);
    const char *name, *origin = 0;
    int fi, ok;
    (void)t;
    if (!d || argc < 1) return JS_FALSE;
    name = JS_ToCString(ctx, argv[0]);
    if (!name) return JS_FALSE;
    fi = pp_feature_index(name);
    JS_FreeCString(ctx, name);
    if (fi < 0) return JS_FALSE;
    if (argc >= 2 && !JS_IsUndefined(argv[1]) &&
        !JS_IsNull(argv[1])) {
        origin = JS_ToCString(ctx, argv[1]);
        if (!origin) return JS_FALSE;
        ok = al_contains(&d->allow[fi], origin);
        JS_FreeCString(ctx, origin);
        return JS_NewBool(ctx, ok);
    }
    ok = al_contains(&d->allow[fi], d->origin);
    if (magic == 0 && ok)
        pp_ro_check(fi);
    return JS_NewBool(ctx, ok);
}

static JSValue pp_features_list(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv,
                                int magic)
{
    JSValue arr;
    int i, n = 0;
    (void)t; (void)argc; (void)argv; (void)magic;
    arr = JS_NewArray(ctx);
    for (i = 0; i < PP_NFEATURES; i++)
        JS_SetPropertyUint32(
            ctx, arr, (uint32_t)n++,
            JS_NewString(ctx, pp_features[i].name));
    return arr;
}

static JSValue pp_allowed_features(JSContext *ctx,
                                   JSValueConst t,
                                   int argc,
                                   JSValueConst *argv,
                                   int magic)
{
    struct pp_doc *d = doc_of_magic(magic);
    JSValue arr;
    int i, n = 0;
    (void)t; (void)argc; (void)argv;
    arr = JS_NewArray(ctx);
    if (!d) return arr;
    for (i = 0; i < PP_NFEATURES; i++)
        if (al_contains(&d->allow[i], d->origin))
            JS_SetPropertyUint32(
                ctx, arr, (uint32_t)n++,
                JS_NewString(ctx,
                             pp_features[i].name));
    return arr;
}

static JSValue pp_get_allowlist(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv,
                                int magic)
{
    struct pp_doc *d = doc_of_magic(magic);
    const char *name;
    JSValue arr;
    int fi, i;
    (void)t;
    arr = JS_NewArray(ctx);
    if (!d || argc < 1) return arr;
    name = JS_ToCString(ctx, argv[0]);
    if (!name) return arr;
    fi = pp_feature_index(name);
    JS_FreeCString(ctx, name);
    if (fi < 0) return arr;
    if (d->allow[fi].kind == PP_AL_ALL) {
        JS_SetPropertyUint32(ctx, arr, 0,
                             JS_NewString(ctx, "*"));
    } else {
        for (i = 0; i < d->allow[fi].n; i++)
            JS_SetPropertyUint32(
                ctx, arr, (uint32_t)i,
                JS_NewString(
                    ctx, d->allow[fi].origins[i]));
    }
    return arr;
}

JSValue pp_make_obj(JSContext *ctx, int magic)
{
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(
        ctx, obj, "allowsFeature",
        JS_NewCFunctionMagic(ctx, pp_allows_feature,
                             "allowsFeature", 1,
                             JS_CFUNC_generic_magic,
                             magic));
    JS_SetPropertyStr(
        ctx, obj, "features",
        JS_NewCFunctionMagic(ctx, pp_features_list,
                             "features", 0,
                             JS_CFUNC_generic_magic,
                             magic));
    JS_SetPropertyStr(
        ctx, obj, "allowedFeatures",
        JS_NewCFunctionMagic(ctx, pp_allowed_features,
                             "allowedFeatures", 0,
                             JS_CFUNC_generic_magic,
                             magic));
    JS_SetPropertyStr(
        ctx, obj, "getAllowlistForFeature",
        JS_NewCFunctionMagic(ctx, pp_get_allowlist,
                             "getAllowlistForFeature", 1,
                             JS_CFUNC_generic_magic,
                             magic));
    return obj;
}

void pp_install(JSContext *ctx, JSRuntime *rt,
                JSValue glob, const char *url)
{
    JSValue doc;
    (void)rt;
    (void)url;
    g_pp.js_ctx = ctx;
    g_pp.glob = JS_DupValue(ctx, glob);
    g_pp.top_obj = pp_make_obj(ctx, 0);
    doc = JS_GetPropertyStr(ctx, glob, "document");
    if (JS_IsObject(doc))
        JS_SetPropertyStr(
            ctx, doc, "permissionsPolicy",
            JS_DupValue(ctx, g_pp.top_obj));
    JS_FreeValue(ctx, doc);
}

void pp_end_page(void)
{
    JSContext *ctx = g_pp.js_ctx;
    int i;
    if (ctx) {
        if (!JS_IsUndefined(g_pp.top_obj))
            JS_FreeValue(ctx, g_pp.top_obj);
        for (i = 0; i < PP_MAX_FRAMES; i++)
            if (!JS_IsUndefined(g_pp.frame_obj[i]))
                JS_FreeValue(ctx, g_pp.frame_obj[i]);
        if (!JS_IsUndefined(g_pp.glob))
            JS_FreeValue(ctx, g_pp.glob);
    }
    g_pp.top_obj = JS_UNDEFINED;
    for (i = 0; i < PP_MAX_FRAMES; i++)
        g_pp.frame_obj[i] = JS_UNDEFINED;
    g_pp.glob = JS_UNDEFINED;
    g_pp.js_ctx = 0;
}

void *pp_live_table(int *size)
{
    *size = (int)sizeof g_pp;
    return &g_pp;
}
