/* iframe.c - IFRAME-S1: iframe + postMessage subset.
 *
 * Compiled in the BUILD_UI float group (QuickJS cluster).
 *
 * What lands here:
 *  - <iframe src/srcdoc> subdocuments: the subdocument
 *    root is a detached "#frame" arena node registered
 *    in ui.c (the shadow pattern); the serializer
 *    expands the host to the frame content in the page
 *    flow, the flat preorder binds it back, document
 *    queries never reach inside. Loading is synchronous
 *    (install-time scan before the parent scripts run,
 *    tick scan for dynamic frames) over the SW host
 *    fetch bridge, redirects included. Subdocument
 *    scripts run in the page realm wrapped in a
 *    function whose parameters shadow window/document/
 *    parent/top/frames/location/addEventListener/
 *    postMessage/frameElement/name/self/alert/confirm/
 *    prompt/open; element listeners are real nodes in
 *    the main listener table, so taps inside a frame
 *    work. load/error fire on the host element (tick
 *    queued); the child window gets DOMContentLoaded
 *    then load.
 *  - contentWindow (stable identity per host) and
 *    contentDocument (same-origin only, null across
 *    origins); cross-origin window access is the
 *    whitelist subset (postMessage/closed/blur/focus/
 *    length/frames/parent/top/self/window/opener,
 *    location.href setter + replace() only; every
 *    location read across origins throws), everything
 *    else throws a SecurityError-shaped error.
 *  - ORIGIN-S1: canonical origin serialization
 *    (lowercase, userinfo stripped, default port
 *    stripped, opaque = "null") shared by
 *    window.origin / location.origin / postMessage
 *    event.origin + targetOrigin / fetch Origin (via
 *    iframe_current_origin); document.domain getter
 *    + same-site-suffix relaxation setter (classic
 *    form, stated: no Origin-Agent-Cluster gate)
 *    feeding the same-origin checks and the
 *    effective-origin serialization; srcdoc /
 *    about:blank / blob: inherit the creator origin,
 *    data: and sandbox-without-allow-same-origin are
 *    opaque (storage + cookie access throw);
 *    cross-origin child local/sessionStorage is
 *    partitioned by child origin (in-memory table,
 *    stated), same-origin child shares the page
 *    store; child document.cookie rides the ui.c
 *    network jar by child URL.
 *  - sandbox: allow-scripts / allow-same-origin /
 *    allow-forms / allow-popups / allow-top-navigation
 *    / allow-modals enforced (scripts skipped, opaque
 *    origin "null", form submit blocked in ui.c,
 *    _top/_parent/_blank routing blocked in ui.c,
 *    window.open and alert/confirm/prompt gated here).
 *    sandbox reflects as a DOMTokenList-shaped object.
 *  - window.postMessage + message events both ways
 *    (parent<->child), targetOrigin "*", "/" and exact
 *    origin checked, data structured-cloned, transfer
 *    ports delivered in event.ports (WORKER-S1
 *    MessagePort interop), origin/source identity as
 *    in browsers (event.source === parent inside the
 *    child, === iframe.contentWindow in the parent).
 *  - window.parent/top/frames/length + frames[i] /
 *    frames[name] on the top window; frameElement.
 *  - Link and form navigation routes into frames
 *    (ui.c frame_route_target + iframe_navigate_host).
 *
 * RESIDUAL-S2: nested frames carry true parent/top/
 * length/frames (parent is the containing document,
 * top the top window proxy, length counts direct
 * children only); child timers capture the frame
 * context at registration and restore it at fire
 * time, and contentWindow fetch/setTimeout wrappers
 * run as the child; loading=lazy defers the load
 * until the host nears the viewport; inline styles
 * are isolated by the ui.c serializer rewrite (the
 * shadow marker mechanism); a specified height
 * clips child paint line-granularly and the child
 * scroll offset shifts it (layout space is still
 * the content height - stated).
 * Stated limits: script elements are removed
 * from the subdocument after execution;
 * document.body
 * and documentElement are the frame root wrapper,
 * head is null; child document.write appends by
 * innerHTML concatenation; child cookie store is
 * per-frame and not shared with the network jar;
 * promise reactions still run without frame context
 * (microtasks carry no document); bare localStorage
 * in an opaque
 * child is a throwing-methods object (the access
 * itself cannot throw through the wrapper binding,
 * window.localStorage does throw); named-property
 * storage access on the cross-origin child store is
 * not modelled; referrerpolicy drives the nested
 * navigation Referer (FETCHMETA-S1) and allow
 * delegates Permissions Policy (PERMPOL-S1) plus
 * the PNA-S1 private-network-access token;
 * javascript: URLs
 * do not execute; cap 8 frames per page, 16 message
 * listeners per window, 32 queued messages.
 * Per-page state joins the TAB-S2 live blob via
 * iframe_live_table.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "quickjs.h"
#include "csp.h" /* CSP-S1 */
#include "coopcoep.h" /* COOPCOEP-S1 */
#include "pna.h" /* PNA-S1 */
#include "permpol.h" /* PERMPOL-S1 */
#include "fetchmeta.h" /* FETCHMETA-S1 */
extern JSValue pp_make_obj(JSContext *ctx, int magic);
extern void ui_ck_suppress_set(int v);
/* ORIGIN-S1: ui.c cookie jar + worker.c blob store */
extern int js_host_cookie_get(const char *url, char *out,
                              int cap);
extern void js_host_cookie_set(const char *url,
                               const char *val);
extern int wk_blob_url_lookup(const char *url, char **out,
                              int *out_len);

typedef unsigned long long u64;
typedef unsigned char u8;
/* no <ctype.h>: the freestanding shim set has none and
   the system header breaks this build */
static int if_isspace(int c)
{
    return c == ' ' || c == '\t' || c == '\n' ||
           c == '\r' || c == '\f' || c == '\v';
}
static int if_lower(int c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}
extern void js_host_marker(const char *text);
extern int js_el_node_of(JSValueConst v);
extern JSValue js_el_wrap_node(int node);
extern void js_dom_event_named(int node, const char *type);
extern void js_dom_resource_event(int node,
                                  const char *type);
#include "sri.h" /* SRI-S1 */
extern void js_burst_call(void (*fn)(void *), void *arg);
extern int js_on_js_stack(void);
extern int js_listener_add(int node, const char *type,
                           JSValue fn);
extern int js_listener_remove(int node, const char *type,
                              JSValue fn);
/* ui.c host bridge */
extern int dom_parent(int n);
extern int dom_child0(int n);
extern int dom_next_sib(int n);
extern int dom_elem_child0(int n);
extern int dom_node_dead(int n);
extern int dom_node_count(void);
extern int dom_is_connected(int n);
extern void dom_tag_name(int n, char *buf, int cap);
extern int dom_get_attr(int n, const char *name, char *buf,
                        int cap);
extern void dom_set_attr(int n, const char *name,
                         const char *val);
extern int dom_has_attr(int n, const char *name);
extern int dom_text_get(int n, char *buf, int cap);
extern int dom_html_get(int n, char *buf, int cap);
extern void dom_html_set(int n, const char *html);
extern int dom_create_elem(const char *tag);
extern int dom_create_text(const char *text);
extern int dom_create_frag(void);
extern int dom_attach_at(int parent, int child, int ref);
extern int dom_detach_node(int n);
extern int dom_query_all(const char *sel, int scope,
                         int *out, int cap);
extern int frame_host_root(int host);
extern int frame_root_host(int root);
extern int frame_is_root(int n);
extern int frame_host_attach(int host);
extern void frame_set_flags(int host, int flags);
extern int frame_flags_of_host(int host);
extern int frame_of_node(int n);
extern int dom_node_below_viewport(int n);
extern void dom_request_redraw(void);
extern int sw_host_resolve(const char *base, const char *ref,
                           char *out, int cap);
extern int sw_host_net_fetch(const char *url,
                             const char *method,
                             const char *hdrtext,
                             const char *body, int blen,
                             const char *ctype, int *status,
                             char *hdrs, int hdrcap,
                             int *hlen, char **out_body,
                             int *out_len, char *final_url,
                             int final_cap);

#define FRAME_F_SANDBOXED 1
#define FRAME_F_SCRIPTS 2
#define FRAME_F_SAME_ORIGIN 4
#define FRAME_F_FORMS 8
#define FRAME_F_TOPNAV 16
#define FRAME_F_POPUPS 32
#define FRAME_F_MODALS 64

#define IF_MAX 8
#define IF_LISTENERS 16
#define IF_MSGQ 32

struct if_listener {
    JSValue fn;
    int once;
    char type[20];
};
struct frame_state {
    int host, root, loaded, nav_pending;
    int load_queued, error_queued;
    int isolated; /* COOPCOEP-S1 child isolation */
    int scroll_x, scroll_y;
    int lazy_deferred; /* RESIDUAL-S2 */
    char url[4096]; /* data: URLs ride whole */
    char origin[320];
    char title[160];
    char last_key[4096]; /* src value + srcdoc hash */
    char pending_url[4096];
    char pending_method[8];
    /* FETCHMETA-S1: pending navigation metadata
       (link/form routed into this frame) */
    char fm_init[512];
    int fm_pol;
    int fm_pending;
    char fm_origin[320]; /* ORIGIN-S2: source
                            document effective
                            origin for a routed
                            form POST */
    char pbody[2048];
    int pblen;
    char cookie[512];
    char domain[256]; /* ORIGIN-S1 relaxed domain, "" =
                         not relaxed */
    JSValue win, doc, parent_proxy, loc, parent_loc;
    struct if_listener listeners[IF_LISTENERS];
    int nlisteners;
};
struct if_msg {
    int to;   /* -1 parent window, else frame index */
    int from; /* -1 parent window, else frame index */
    JSValue data, ports;
    char origin[320];
};
struct iframe_state {
    JSContext *ctx;
    JSValue glob, prev_add, prev_remove;
    char page_url[512];
    char page_origin[320];
    char page_domain[256]; /* ORIGIN-S1 */
    struct frame_state fr[IF_MAX];
    int nfr;
    struct if_listener plisteners[IF_LISTENERS];
    int nplisteners;
    struct if_msg q[IF_MSGQ];
    int qn;
    int cur_frame; /* frame whose script/handler runs */
    int ticking;
};
static struct iframe_state g_if;
static int frame_parent_idx(int idx);
static int find_frame_by_host(int host);
static int frame_child_count(int parent_idx);

static void scopy(char *dst, const char *src, int cap)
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
static int seq(const char *a, const char *b)
{
    return a && b && strcmp(a, b) == 0;
}
static int starts_ci(const char *s, const char *pre)
{
    while (*pre) {
        if (if_lower((u8)*s) != if_lower((u8)*pre))
            return 0;
        s++;
        pre++;
    }
    return 1;
}
static JSValue sec_error(JSContext *ctx, const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, "SecurityError"));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return JS_Throw(ctx, e);
}
static void marker2(const char *what, const char *a,
                    const char *b)
{
    char buf[640];
    snprintf(buf, sizeof buf, "IFRAME %s %s %s", what,
             a ? a : "", b ? b : "");
    js_host_marker(buf);
}

/* origin of an absolute URL: scheme://host[:port] with
   the default port stripped; opaque schemes and
   unparseable input give "null" */
static void origin_of_url(const char *url, char *out, int cap)
{
    const char *p;
    /* ORIGIN-S1: a blob: URL carries its creator
       origin (blob:<origin>/<id>); legacy
       blob:alexphone-* has none here */
    if (url && starts_ci(url, "blob:")) {
        const char *inner = url + 5;
        if (starts_ci(inner, "http://") ||
            starts_ci(inner, "https://")) {
            origin_of_url(inner, out, cap);
            return;
        }
        scopy(out, "null", cap);
        return;
    }
    p = url ? strstr(url, "://") : 0;
    const char *auth, *end;
    int scheme_len, i;
    if (!p || p == url) {
        scopy(out, "null", cap);
        return;
    }
    scheme_len = (int)(p - url);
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
    i = 0;
    while (i < scheme_len && i < cap - 1) {
        out[i] = (char)if_lower((u8)url[i]);
        i++;
    }
    if (i + 3 < cap) {
        out[i++] = ':';
        out[i++] = '/';
        out[i++] = '/';
    }
    {
        const char *q;
        int is_http = scheme_len == 4 &&
                      starts_ci(url, "http:");
        int is_https = scheme_len == 5 &&
                       starts_ci(url, "https:");
        /* find port colon (not inside [v6]) */
        const char *colon = 0;
        if (auth < end && *auth == '[') {
            for (q = auth; q < end; q++)
                if (*q == ']')
                    colon = q + 1 < end && q[1] == ':'
                                ? q + 1
                                : 0;
        } else {
            for (q = auth; q < end; q++)
                if (*q == ':')
                    colon = q;
        }
        if (colon && ((is_http && seq(colon, ":80")) ||
                      (is_https && seq(colon, ":443")) ||
                      (is_http && colon + 3 == end &&
                       colon[1] == '8' && colon[2] == '0') ||
                      (is_https && colon + 4 == end &&
                       colon[1] == '4' && colon[2] == '4' &&
                       colon[3] == '3')))
            end = colon;
        for (q = auth; q < end && i < cap - 1; q++)
            out[i++] = (char)if_lower((u8)*q);
    }
    out[i] = 0;
}
static int origin_same(const char *a, const char *b)
{
    return a && b && !seq(a, "null") && seq(a, b);
}

/* ---------- ORIGIN-S1: effective origin / domain --- */
/* host part of a serialized origin ("" for opaque) */
static void origin_host(const char *origin, char *out,
                        int cap)
{
    const char *p = origin ? strstr(origin, "://") : 0;
    const char *auth, *end;
    int n;
    out[0] = 0;
    if (!p)
        return;
    auth = p + 3;
    end = auth;
    if (*auth == '[') {
        while (*end && *end != ']')
            end++;
        if (*end == ']')
            end++;
    } else {
        while (*end && *end != ':')
            end++;
    }
    n = (int)(end - auth);
    if (n >= cap)
        n = cap - 1;
    memcpy(out, auth, (size_t)n);
    out[n] = 0;
}
/* effective origin serialization: a relaxed
   document.domain replaces the host and drops the
   port (the HTML origin-tuple rule); opaque stays
   "null" */
static void effective_origin(const char *origin,
                             const char *domain,
                             char *out, int cap)
{
    const char *p;
    if (!origin || seq(origin, "null") || !domain ||
        !domain[0]) {
        scopy(out, origin ? origin : "null", cap);
        return;
    }
    p = strstr(origin, "://");
    if (!p) {
        scopy(out, "null", cap);
        return;
    }
    snprintf(out, (size_t)cap, "%.*s://%s",
             (int)(p - origin), origin, domain);
}
static void frame_effective_origin(int idx, char *out,
                                   int cap)
{
    if (idx < 0)
        effective_origin(g_if.page_origin,
                         g_if.page_domain, out, cap);
    else
        effective_origin(g_if.fr[idx].origin,
                         g_if.fr[idx].domain, out, cap);
}
/* same-origin between two documents (idx -1 = page),
   document.domain relaxation included; opaque never
   matches, not even itself */
static int docs_same_origin(int a, int b)
{
    char ea[320], eb[320];
    frame_effective_origin(a, ea, (int)sizeof ea);
    frame_effective_origin(b, eb, (int)sizeof eb);
    return origin_same(ea, eb);
}
static int host_is_ip(const char *h)
{
    int i, dots = 0;
    if (h[0] == '[')
        return 1;
    for (i = 0; h[i]; i++) {
        if (h[i] == '.')
            dots++;
        else if (h[i] < '0' || h[i] > '9')
            return 0;
    }
    return dots == 3;
}
/* document.domain setter validation (classic form):
   the value must be the host itself or a dot-suffix
   of it with at least two labels (never a bare public
   suffix, approximated), IP hosts accept only
   themselves, and once relaxed only further
   relaxation (a suffix of the current domain) is
   allowed. Returns 1 and writes the normalized value
   on success. */
static int domain_set_ok(const char *origin,
                         const char *cur_domain,
                         const char *val, char *out,
                         int cap)
{
    char host[256], v[256];
    int i, n = 0, hl, vl, labels = 1;
    if (!origin || seq(origin, "null") || !val)
        return 0;
    origin_host(origin, host, (int)sizeof host);
    if (!host[0])
        return 0;
    while (val[n] && n < (int)sizeof v - 1) {
        v[n] = (char)if_lower((u8)val[n]);
        n++;
    }
    v[n] = 0;
    while (n > 0 && v[n - 1] == '.')
        v[--n] = 0;
    if (v[0] == '.') {
        memmove(v, v + 1, (size_t)n);
        n--;
    }
    if (!n)
        return 0;
    for (i = 0; v[i]; i++) {
        if (v[i] == '.')
            labels++;
        else if (!((v[i] >= 'a' && v[i] <= 'z') ||
                   (v[i] >= '0' && v[i] <= '9') ||
                   v[i] == '-' || v[i] == '_'))
            return 0;
    }
    hl = (int)strlen(host);
    vl = n;
    if (host_is_ip(host)) {
        if (!seq(v, host))
            return 0;
    } else if (seq(v, host)) {
        /* exact host: always fine */
    } else if (vl < hl && host[hl - vl - 1] == '.' &&
               seq(host + hl - vl, v)) {
        if (labels < 2)
            return 0; /* bare suffix / public suffix */
    } else
        return 0;
    if (cur_domain && cur_domain[0] &&
        !seq(v, cur_domain)) {
        int cl = (int)strlen(cur_domain);
        if (!(vl < cl && cur_domain[cl - vl - 1] == '.' &&
              seq(cur_domain + cl - vl, v)))
            return 0; /* only further relaxation */
    }
    scopy(out, v, cap);
    return 1;
}
/* current document's effective origin, for jsrun.c
   fetch/XHR Origin + CORS (child fetch rides the
   child's origin, opaque = "null") */
void iframe_current_origin(char *out, int cap)
{
    frame_effective_origin(g_if.cur_frame, out, cap);
}
void iframe_page_origin(char *out, int cap)
{
    frame_effective_origin(-1, out, cap);
}
/* ORIGIN-S2: effective origin of the subdocument
   hosted by element host (ui.c form/link routing
   knows the source host, not the frame index);
   "null" when the frame is unknown or opaque */
void iframe_host_origin(int host, char *out, int cap)
{
    int idx = find_frame_by_host(host);
    if (idx < 0) {
        scopy(out, "null", cap);
        return;
    }
    frame_effective_origin(idx, out, cap);
}
const char *iframe_page_domain_get(void)
{
    static char buf[256];
    if (g_if.page_domain[0])
        scopy(buf, g_if.page_domain, (int)sizeof buf);
    else
        origin_host(g_if.page_origin, buf,
                    (int)sizeof buf);
    return buf;
}
/* 0 ok, -1 throw SecurityError */
int iframe_page_domain_set(const char *val)
{
    char norm[256];
    if (!domain_set_ok(g_if.page_origin,
                       g_if.page_domain, val, norm,
                       (int)sizeof norm))
        return -1;
    scopy(g_if.page_domain, norm,
          (int)sizeof g_if.page_domain);
    return 0;
}

/* sandbox attribute -> flags (ui.c frame registry) */
static int sandbox_flags(int host)
{
    char buf[512];
    int flags = 0;
    const char *p;
    if (dom_get_attr(host, "sandbox", buf,
                     (int)sizeof buf) < 0)
        return 0;
    flags |= FRAME_F_SANDBOXED;
    p = buf;
    while (*p) {
        char tok[48];
        int ti = 0;
        while (*p && if_isspace((u8)*p))
            p++;
        while (*p && !if_isspace((u8)*p) &&
               ti < (int)sizeof tok - 1)
            tok[ti++] = (char)if_lower((u8)*p++);
        tok[ti] = 0;
        while (*p && !if_isspace((u8)*p))
            p++;
        if (seq(tok, "allow-scripts"))
            flags |= FRAME_F_SCRIPTS;
        else if (seq(tok, "allow-same-origin"))
            flags |= FRAME_F_SAME_ORIGIN;
        else if (seq(tok, "allow-forms"))
            flags |= FRAME_F_FORMS;
        else if (seq(tok, "allow-popups"))
            flags |= FRAME_F_POPUPS;
        else if (seq(tok, "allow-top-navigation") ||
                 seq(tok, "allow-top-navigation-by-user-activation"))
            flags |= FRAME_F_TOPNAV;
        else if (seq(tok, "allow-modals"))
            flags |= FRAME_F_MODALS;
    }
    return flags;
}
static int frame_sandboxed(int idx, int allow_bit)
{
    int f = frame_flags_of_host(g_if.fr[idx].host);
    return (f & FRAME_F_SANDBOXED) && !(f & allow_bit);
}

/* may the currently running script touch frame idx's
   document? The frame's own script always may; the
   parent (or a sibling frame) only same-origin. */
static int can_access_frame(int idx)
{
    if (g_if.cur_frame == idx)
        return 1;
    return docs_same_origin(g_if.cur_frame, idx);
}
/* may frame idx's script touch the parent document?
   RESIDUAL-S2: the parent is the containing document
   (nested frames), not always the top page */
static int frame_can_access_parent(int idx)
{
    int p = frame_parent_idx(idx);
    if (g_if.cur_frame == p)
        return 1; /* the parent document itself */
    if (g_if.cur_frame < 0 && p < 0)
        return 1; /* top script, top parent */
    return docs_same_origin(idx, p);
}

static int listener_add(struct if_listener *tab, int *n,
                        const char *type, JSValue fn,
                        int once)
{
    int i;
    if (!JS_IsFunction(g_if.ctx, fn))
        return 0;
    for (i = 0; i < *n; i++)
        if (seq(tab[i].type, type) &&
            JS_VALUE_GET_PTR(tab[i].fn) ==
                JS_VALUE_GET_PTR(fn))
            return 0; /* duplicate registration */
    if (*n >= IF_LISTENERS)
        return 0;
    tab[*n].fn = JS_DupValue(g_if.ctx, fn);
    tab[*n].once = once;
    scopy(tab[*n].type, type, (int)sizeof tab[*n].type);
    (*n)++;
    return 1;
}
static void listener_remove(struct if_listener *tab, int *n,
                            const char *type, JSValue fn)
{
    int i, j;
    for (i = 0; i < *n; i++) {
        if (seq(tab[i].type, type) &&
            JS_VALUE_GET_PTR(tab[i].fn) ==
                JS_VALUE_GET_PTR(fn)) {
            JS_FreeValue(g_if.ctx, tab[i].fn);
            for (j = i + 1; j < *n; j++)
                tab[j - 1] = tab[j];
            (*n)--;
            return;
        }
    }
}
static void listeners_clear(struct if_listener *tab, int *n)
{
    int i;
    for (i = 0; i < *n; i++)
        JS_FreeValue(g_if.ctx, tab[i].fn);
    *n = 0;
}
static int opts_once(JSContext *ctx, int argc,
                     JSValueConst *argv, int at)
{
    JSValue v;
    int r = 0;
    if (argc <= at)
        return 0;
    if (JS_IsBool(argv[at]))
        return 0; /* capture flag */
    v = JS_GetPropertyStr(ctx, argv[at], "once");
    r = JS_ToBool(ctx, v);
    JS_FreeValue(ctx, v);
    return r > 0;
}

/* ---------- postMessage ---------- */
static JSValue noop_fn(JSContext *ctx, JSValueConst t,
                       int argc, JSValueConst *argv)
{
    (void)ctx; (void)t; (void)argc; (void)argv;
    return JS_UNDEFINED;
}

/* queue a message; to/from are -1 (parent) or a frame
   index. target_origin is checked against the
   receiver; a mismatch drops silently (marker only),
   as in browsers. */
static JSValue queue_message(JSContext *ctx, int to,
                             int from, int argc,
                             JSValueConst *argv)
{
    char target[320];
    JSValue data, ports, clone_fn, transfer;
    const char *recv_origin, *send_origin;
    int i;
    if (argc < 1)
        return JS_UNDEFINED;
    scopy(target, "*", (int)sizeof target);
    transfer = JS_UNDEFINED;
    if (argc >= 2 && JS_IsObject(argv[1]) &&
        !JS_IsArray(ctx, argv[1])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[1],
                                      "targetOrigin");
        const char *s = JS_ToCString(ctx, v);
        if (s)
            scopy(target, s, (int)sizeof target);
        JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, v);
        transfer = JS_GetPropertyStr(ctx, argv[1],
                                     "transfer");
    } else if (argc >= 2) {
        const char *s = JS_ToCString(ctx, argv[1]);
        if (s)
            scopy(target, s, (int)sizeof target);
        JS_FreeCString(ctx, s);
        if (argc >= 3)
            transfer = JS_DupValue(ctx, argv[2]);
    }
    {
        static char recv_buf[320], send_buf[320];
        frame_effective_origin(to, recv_buf,
                               (int)sizeof recv_buf);
        frame_effective_origin(from, send_buf,
                               (int)sizeof send_buf);
        recv_origin = recv_buf;
        send_origin = send_buf;
    }
    if (!seq(target, "*") &&
        !(seq(target, "/") &&
          origin_same(send_origin, recv_origin)) &&
        !seq(target, recv_origin)) {
        marker2("post-drop", target, recv_origin);
        JS_FreeValue(ctx, transfer);
        return JS_UNDEFINED;
    }
    /* structured clone via the WORKER-S1 global */
    clone_fn = JS_GetPropertyStr(ctx, g_if.glob,
                                 "structuredClone");
    data = JS_Call(ctx, clone_fn, JS_UNDEFINED, 1, argv);
    JS_FreeValue(ctx, clone_fn);
    if (JS_IsException(data)) {
        JS_FreeValue(ctx, transfer);
        return data;
    }
    ports = JS_NewArray(ctx);
    if (JS_IsArray(ctx, transfer)) {
        JSValue lenv = JS_GetPropertyStr(ctx, transfer,
                                         "length");
        int32_t len = 0, pi = 0;
        JS_ToInt32(ctx, &len, lenv);
        JS_FreeValue(ctx, lenv);
        for (i = 0; i < len; i++) {
            JSValue it = JS_GetPropertyUint32(
                ctx, transfer, (uint32_t)i);
            JSValue pm = JS_IsObject(it)
                ? JS_GetPropertyStr(ctx, it, "postMessage")
                : JS_UNDEFINED;
            if (JS_IsFunction(ctx, pm))
                JS_SetPropertyUint32(ctx, ports,
                                     (uint32_t)pi++, it);
            else
                JS_FreeValue(ctx, it);
            JS_FreeValue(ctx, pm);
        }
    }
    JS_FreeValue(ctx, transfer);
    if (g_if.qn >= IF_MSGQ) {
        JS_FreeValue(ctx, data);
        JS_FreeValue(ctx, ports);
        marker2("post-drop-full", "", "");
        return JS_UNDEFINED;
    }
    g_if.q[g_if.qn].to = to;
    g_if.q[g_if.qn].from = from;
    g_if.q[g_if.qn].data = data;
    g_if.q[g_if.qn].ports = ports;
    scopy(g_if.q[g_if.qn].origin, send_origin,
          (int)sizeof g_if.q[g_if.qn].origin);
    g_if.qn++;
    return JS_UNDEFINED;
}

static JSValue make_message_event(JSContext *ctx,
                                  struct if_msg *m,
                                  JSValue target_win)
{
    JSValue ev = JS_NewObject(ctx);
    JSValue source;
    if (m->from < 0)
        source = m->to >= 0
                     ? JS_DupValue(
                           ctx, g_if.fr[m->to].parent_proxy)
                     : JS_DupValue(ctx, g_if.glob);
    else
        source = JS_DupValue(ctx, g_if.fr[m->from].win);
    JS_SetPropertyStr(ctx, ev, "type",
                      JS_NewString(ctx, "message"));
    JS_SetPropertyStr(ctx, ev, "data",
                      JS_DupValue(ctx, m->data));
    JS_SetPropertyStr(ctx, ev, "origin",
                      JS_NewString(ctx, m->origin));
    JS_SetPropertyStr(ctx, ev, "source", source);
    JS_SetPropertyStr(ctx, ev, "ports",
                      JS_DupValue(ctx, m->ports));
    JS_SetPropertyStr(ctx, ev, "lastEventId",
                      JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, ev, "bubbles", JS_FALSE);
    JS_SetPropertyStr(ctx, ev, "cancelable", JS_FALSE);
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, target_win));
    JS_SetPropertyStr(ctx, ev, "currentTarget",
                      JS_DupValue(ctx, target_win));
    JS_SetPropertyStr(
        ctx, ev, "preventDefault",
        JS_NewCFunction(ctx, noop_fn, "preventDefault", 0));
    JS_SetPropertyStr(
        ctx, ev, "stopPropagation",
        JS_NewCFunction(ctx, noop_fn, "stopPropagation", 0));
    JS_SetPropertyStr(
        ctx, ev, "stopImmediatePropagation",
        JS_NewCFunction(ctx, noop_fn,
                        "stopImmediatePropagation", 0));
    return ev;
}

static void dispatch_to_listeners(struct if_listener *tab,
                                  int *n, const char *type,
                                  JSValue ev, JSValue thisv,
                                  int frame_ctx)
{
    JSValue fns[IF_LISTENERS];
    int nf = 0, i, saved = g_if.cur_frame;
    for (i = 0; i < *n; i++) {
        if (!seq(tab[i].type, type))
            continue;
        fns[nf++] = JS_DupValue(g_if.ctx, tab[i].fn);
        if (tab[i].once) {
            JS_FreeValue(g_if.ctx, tab[i].fn);
            tab[i].type[0] = 0;
            tab[i].fn = JS_UNDEFINED;
        }
    }
    /* compact once-removed entries */
    {
        int w = 0;
        for (i = 0; i < *n; i++)
            if (tab[i].type[0])
                tab[w++] = tab[i];
        *n = w;
    }
    g_if.cur_frame = frame_ctx;
    for (i = 0; i < nf; i++) {
        JSValue r = JS_Call(g_if.ctx, fns[i], thisv, 1,
                            &ev);
        if (JS_IsException(r)) {
            JSValue e = JS_GetException(g_if.ctx);
            const char *s = JS_ToCString(g_if.ctx, e);
            marker2("listener-error", type, s ? s : "");
            JS_FreeCString(g_if.ctx, s);
            JS_FreeValue(g_if.ctx, e);
        }
        JS_FreeValue(g_if.ctx, r);
        JS_FreeValue(g_if.ctx, fns[i]);
    }
    g_if.cur_frame = saved;
}

static void dispatch_messages(void)
{
    int n = g_if.qn, i;
    struct if_msg msgs[IF_MSGQ];
    if (!n)
        return;
    memcpy(msgs, g_if.q, sizeof(struct if_msg) * n);
    g_if.qn = 0;
    for (i = 0; i < n; i++) {
        struct if_msg *m = &msgs[i];
        JSValue target_win, ev, onmsg;
        if (m->to < 0) {
            target_win = g_if.glob;
            ev = make_message_event(g_if.ctx, m,
                                    target_win);
            dispatch_to_listeners(g_if.plisteners,
                                  &g_if.nplisteners,
                                  "message", ev,
                                  target_win, -1);
            onmsg = JS_GetPropertyStr(g_if.ctx, g_if.glob,
                                      "onmessage");
        } else {
            target_win = g_if.fr[m->to].win;
            ev = make_message_event(g_if.ctx, m,
                                    target_win);
            dispatch_to_listeners(
                g_if.fr[m->to].listeners,
                &g_if.fr[m->to].nlisteners, "message", ev,
                target_win, m->to);
            onmsg = JS_GetPropertyStr(g_if.ctx, target_win,
                                      "onmessage");
        }
        if (JS_IsFunction(g_if.ctx, onmsg)) {
            int saved = g_if.cur_frame;
            JSValue r;
            g_if.cur_frame = m->to;
            r = JS_Call(g_if.ctx, onmsg, target_win, 1,
                        &ev);
            if (JS_IsException(r)) {
                JSValue e = JS_GetException(g_if.ctx);
                JS_FreeValue(g_if.ctx, e);
            }
            JS_FreeValue(g_if.ctx, r);
            g_if.cur_frame = saved;
        }
        JS_FreeValue(g_if.ctx, onmsg);
        JS_FreeValue(g_if.ctx, ev);
        JS_FreeValue(g_if.ctx, m->data);
        JS_FreeValue(g_if.ctx, m->ports);
    }
}

/* ---------- child window / document / location ---- */
/* PERMPOL-S1: which frame's script is running
   (-1 = top page), and host node -> frame idx */
/* RESIDUAL-S2: ui.c paint clip reads the offset */
int iframe_scroll_of_host(int host, int *sx, int *sy)
{
    int idx = find_frame_by_host(host);
    if (idx < 0)
        return 0;
    *sx = g_if.fr[idx].scroll_x;
    *sy = g_if.fr[idx].scroll_y;
    return 1;
}
int iframe_cur_frame(void)
{
    return g_if.cur_frame;
}
/* RESIDUAL-S2: jsrun timers capture the registering
   frame and restore it while the callback runs */
int iframe_set_cur_frame(int idx)
{
    int saved = g_if.cur_frame;
    g_if.cur_frame = idx;
    return saved;
}
int iframe_idx_of_host(int host)
{
    int i;
    for (i = 0; i < g_if.nfr; i++)
        if (g_if.fr[i].host == host)
            return i;
    return -1;
}

static int find_frame_by_host(int host)
{
    int i;
    for (i = 0; i < g_if.nfr; i++)
        if (g_if.fr[i].host == host)
            return i;
    return -1;
}
static void load_frame(int idx, const char *url_override,
                       const char *method, const char *body,
                       int blen);
static void update_frames_props(void);
/* RESIDUAL-S2: the containing document of frame idx
   (-1 = top page), from the host's position in the
   tree - a nested iframe host sits inside its parent
   frame's root */
static int frame_parent_idx(int idx)
{
    int host;
    if (idx < 0 || idx >= g_if.nfr)
        return -1;
    host = frame_of_node(g_if.fr[idx].host);
    if (host < 0)
        return -1;
    return find_frame_by_host(host);
}
static int frame_child_count(int parent_idx)
{
    int i, n = 0;
    for (i = 0; i < g_if.nfr; i++) {
        if (dom_node_dead(g_if.fr[i].host) ||
            !dom_is_connected(g_if.fr[i].host))
            continue;
        if (frame_parent_idx(i) == parent_idx)
            n++;
    }
    return n;
}
/* the window object a child sees as parent: the
   containing frame's window, or the top proxy */
static JSValue frame_parent_obj(int idx)
{
    int p = frame_parent_idx(idx);
    if (p >= 0)
        return JS_DupValue(g_if.ctx, g_if.fr[p].win);
    return JS_DupValue(g_if.ctx,
                       g_if.fr[idx].parent_proxy);
}
/* the window object a child sees as top: the
   outermost frame's top proxy (identity-stable) */
static JSValue frame_top_obj(int idx)
{
    int cur = idx, guard = 0;
    while (guard++ < IF_MAX) {
        int p = frame_parent_idx(cur);
        if (p < 0)
            break;
        cur = p;
    }
    return JS_DupValue(g_if.ctx,
                       g_if.fr[cur].parent_proxy);
}
static void refresh_frame_links(void)
{
    int i;
    if (!g_if.ctx)
        return;
    for (i = 0; i < g_if.nfr; i++) {
        JSValue par = frame_parent_obj(i);
        JSValue top = frame_top_obj(i);
        JS_SetPropertyStr(g_if.ctx, g_if.fr[i].win,
                          "parent", par);
        JS_SetPropertyStr(g_if.ctx, g_if.fr[i].win,
                          "top", top);
    }
}

static JSValue win_post_message(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv,
                                int magic)
{
    int from = g_if.cur_frame;
    (void)t;
    return queue_message(ctx, magic, from, argc, argv);
}
static JSValue parent_post_message(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv,
                                   int magic)
{
    (void)t;
    /* RESIDUAL-S2: parent is the containing document */
    return queue_message(ctx, frame_parent_idx(magic),
                         magic, argc, argv);
}
static JSValue glob_post_message(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    (void)t;
    return queue_message(ctx, -1, g_if.cur_frame, argc,
                         argv);
}
static JSValue win_add_listener(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv,
                                int magic)
{
    const char *type;
    (void)t;
    if (argc < 2)
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_UNDEFINED;
    if (!can_access_frame(magic)) {
        JS_FreeCString(ctx, type);
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    }
    listener_add(g_if.fr[magic].listeners,
                 &g_if.fr[magic].nlisteners, type, argv[1],
                 opts_once(ctx, argc, argv, 2));
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static JSValue win_remove_listener(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv,
                                   int magic)
{
    const char *type;
    (void)t;
    if (argc < 2)
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_UNDEFINED;
    if (!can_access_frame(magic)) {
        JS_FreeCString(ctx, type);
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    }
    listener_remove(g_if.fr[magic].listeners,
                    &g_if.fr[magic].nlisteners, type,
                    argv[1]);
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static JSValue parent_add_listener(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv,
                                   int magic)
{
    const char *type;
    (void)t;
    if (argc < 2)
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_UNDEFINED;
    if (!frame_can_access_parent(magic)) {
        JS_FreeCString(ctx, type);
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    }
    if (seq(type, "message")) {
        int p = frame_parent_idx(magic);
        if (p >= 0)
            listener_add(g_if.fr[p].listeners,
                         &g_if.fr[p].nlisteners, type,
                         argv[1],
                         opts_once(ctx, argc, argv, 2));
        else
            listener_add(g_if.plisteners,
                         &g_if.nplisteners, type,
                         argv[1],
                         opts_once(ctx, argc, argv, 2));
    } else if (frame_parent_idx(magic) >= 0) {
        /* nested parent: only message listeners are
           modelled on the containing window */
    } else if (JS_IsFunction(ctx, g_if.prev_add)) {
        JSValue args[3];
        JSValue r;
        int na = argc > 3 ? 3 : argc;
        int i;
        for (i = 0; i < na; i++)
            args[i] = argv[i];
        r = JS_Call(ctx, g_if.prev_add, g_if.glob, na,
                    args);
        JS_FreeValue(ctx, r);
    }
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static JSValue win_document_get(JSContext *ctx,
                                JSValueConst t, int magic)
{
    (void)t;
    if (!can_access_frame(magic))
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    return JS_DupValue(ctx, g_if.fr[magic].doc);
}
static JSValue parent_document_get(JSContext *ctx,
                                   JSValueConst t, int magic)
{
    (void)t;
    int p;
    if (!frame_can_access_parent(magic))
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    p = frame_parent_idx(magic);
    if (p >= 0)
        return JS_DupValue(ctx, g_if.fr[p].doc);
    return JS_GetPropertyStr(ctx, g_if.glob, "document");
}
static JSValue win_location_get(JSContext *ctx,
                                JSValueConst t, int magic)
{
    (void)t;
    return JS_DupValue(ctx, g_if.fr[magic].loc);
}
static JSValue win_location_set(JSContext *ctx,
                                JSValueConst t,
                                JSValueConst v, int magic)
{
    const char *s = JS_ToCString(ctx, v);
    (void)t;
    if (s) {
        scopy(g_if.fr[magic].pending_url, s,
              (int)sizeof g_if.fr[magic].pending_url);
        scopy(g_if.fr[magic].pending_method, "GET", 8);
        g_if.fr[magic].pblen = 0;
        g_if.fr[magic].nav_pending = 1;
    }
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
static JSValue parent_location_get(JSContext *ctx,
                                   JSValueConst t, int magic)
{
    (void)t;
    return JS_DupValue(ctx, g_if.fr[magic].parent_loc);
}
/* ORIGIN-S1: window.origin - same-origin only (it is
   not on the cross-origin whitelist) */
static JSValue win_origin_get(JSContext *ctx,
                              JSValueConst t, int magic)
{
    char buf[320];
    (void)t;
    if (!can_access_frame(magic))
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    frame_effective_origin(magic, buf, (int)sizeof buf);
    return JS_NewString(ctx, buf);
}
static JSValue parent_origin_get(JSContext *ctx,
                                 JSValueConst t, int magic)
{
    char buf[320];
    (void)t;
    if (!frame_can_access_parent(magic))
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    frame_effective_origin(frame_parent_idx(magic),
                           buf, (int)sizeof buf);
    return JS_NewString(ctx, buf);
}
static JSValue win_frame_element_get(JSContext *ctx,
                                     JSValueConst t,
                                     int magic)
{
    (void)t;
    if (g_if.cur_frame == magic) {
        /* inside the child: null when cross-origin
           with the parent, the element otherwise */
        if (!docs_same_origin(
                magic, frame_parent_idx(magic)))
            return JS_NULL;
        return js_el_wrap_node(g_if.fr[magic].host);
    }
    if (!can_access_frame(magic))
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    return js_el_wrap_node(g_if.fr[magic].host);
}
static JSValue win_name_get(JSContext *ctx, JSValueConst t,
                            int magic)
{
    char buf[128];
    (void)t;
    if (!can_access_frame(magic))
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    if (dom_get_attr(g_if.fr[magic].host, "name", buf,
                     (int)sizeof buf) < 0)
        buf[0] = 0;
    return JS_NewString(ctx, buf);
}
static JSValue win_name_set(JSContext *ctx, JSValueConst t,
                            JSValueConst v, int magic)
{
    const char *s;
    (void)t;
    if (!can_access_frame(magic))
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    s = JS_ToCString(ctx, v);
    if (s)
        dom_set_attr(g_if.fr[magic].host, "name", s);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
static JSValue win_length_get(JSContext *ctx,
                              JSValueConst t, int magic)
{
    (void)t;
    /* RESIDUAL-S2: length counts direct child frames;
       magic >= 100 is the parent-proxy form (the
       containing document's child count) */
    if (magic >= 100)
        return JS_NewInt32(
            ctx, frame_child_count(
                     frame_parent_idx(magic - 100)));
    return JS_NewInt32(ctx, frame_child_count(magic));
}
static JSValue win_closed_get(JSContext *ctx,
                              JSValueConst t, int magic)
{
    (void)t; (void)magic;
    return JS_FALSE;
}
static JSValue win_dim_get(JSContext *ctx, JSValueConst t,
                           int magic)
{
    /* magic: frame idx * 2 + (0 width, 1 height) */
    char buf[32];
    int idx = magic / 2, is_h = magic % 2, v;
    (void)t;
    v = is_h ? 150 : 300;
    if (dom_get_attr(g_if.fr[idx].host,
                     is_h ? "height" : "width", buf,
                     (int)sizeof buf) >= 0) {
        int n = atoi(buf);
        if (n > 0)
            v = n;
    }
    return JS_NewInt32(ctx, v);
}
static JSValue win_scroll_get(JSContext *ctx,
                              JSValueConst t, int magic)
{
    int idx = magic / 2, is_y = magic % 2;
    (void)t;
    return JS_NewInt32(ctx, is_y ? g_if.fr[idx].scroll_y
                                 : g_if.fr[idx].scroll_x);
}
static JSValue win_scroll_to(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv,
                             int magic)
{
    int32_t x = 0, y = 0;
    (void)t;
    if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[0], "left");
        JS_ToInt32(ctx, &x, v);
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[0], "top");
        JS_ToInt32(ctx, &y, v);
        JS_FreeValue(ctx, v);
    } else {
        if (argc >= 1)
            JS_ToInt32(ctx, &x, argv[0]);
        if (argc >= 2)
            JS_ToInt32(ctx, &y, argv[1]);
    }
    /* RESIDUAL-S2: the recorded offset shifts child
       paint inside the host clip (ui.c); layout space
       is still the content height (stated) */
    {
        int idx = magic >= 100 ? magic - 100 : magic;
        if (magic >= 100) { /* scrollBy */
            x += g_if.fr[idx].scroll_x;
            y += g_if.fr[idx].scroll_y;
        }
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        g_if.fr[idx].scroll_x = x;
        g_if.fr[idx].scroll_y = y;
        dom_request_redraw();
    }
    return JS_UNDEFINED;
}
static JSValue win_alert(JSContext *ctx, JSValueConst t,
                         int argc, JSValueConst *argv,
                         int magic)
{
    JSValue fn, r;
    (void)t;
    if (frame_sandboxed(magic, FRAME_F_MODALS)) {
        marker2("alert-blocked", "", "");
        return JS_UNDEFINED;
    }
    fn = JS_GetPropertyStr(ctx, g_if.glob, "alert");
    r = JS_IsFunction(ctx, fn)
            ? JS_Call(ctx, fn, g_if.glob, argc, argv)
            : JS_UNDEFINED;
    JS_FreeValue(ctx, fn);
    return r;
}
static JSValue win_confirm(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv,
                           int magic)
{
    JSValue fn, r;
    (void)t;
    if (frame_sandboxed(magic, FRAME_F_MODALS)) {
        marker2("confirm-blocked", "", "");
        return JS_FALSE;
    }
    fn = JS_GetPropertyStr(ctx, g_if.glob, "confirm");
    r = JS_IsFunction(ctx, fn)
            ? JS_Call(ctx, fn, g_if.glob, argc, argv)
            : JS_FALSE;
    JS_FreeValue(ctx, fn);
    return r;
}
static JSValue win_prompt(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv,
                          int magic)
{
    JSValue fn, r;
    (void)t;
    if (frame_sandboxed(magic, FRAME_F_MODALS)) {
        marker2("prompt-blocked", "", "");
        return JS_NULL;
    }
    fn = JS_GetPropertyStr(ctx, g_if.glob, "prompt");
    r = JS_IsFunction(ctx, fn)
            ? JS_Call(ctx, fn, g_if.glob, argc, argv)
            : JS_NULL;
    JS_FreeValue(ctx, fn);
    return r;
}
static JSValue win_open(JSContext *ctx, JSValueConst t,
                        int argc, JSValueConst *argv,
                        int magic)
{
    JSValue fn, r;
    (void)t;
    if (frame_sandboxed(magic, FRAME_F_POPUPS)) {
        marker2("open-blocked", "", "");
        return JS_NULL;
    }
    fn = JS_GetPropertyStr(ctx, g_if.glob, "open");
    r = JS_IsFunction(ctx, fn)
            ? JS_Call(ctx, fn, g_if.glob, argc, argv)
            : JS_NULL;
    JS_FreeValue(ctx, fn);
    return r;
}

/* location parts from the frame URL */
static void loc_part(const char *url, const char *what,
                     char *out, int cap)
{
    const char *p = strstr(url, "://");
    const char *auth, *path, *q;
    out[0] = 0;
    if (!p) {
        if (seq(what, "href"))
            scopy(out, url, cap);
        else if (seq(what, "protocol")) {
            const char *c = strchr(url, ':');
            if (c) {
                int n = (int)(c - url) + 1;
                if (n >= cap)
                    n = cap - 1;
                memcpy(out, url, n);
                out[n] = 0;
            }
        } else if (seq(what, "pathname"))
            scopy(out, url, cap);
        return;
    }
    auth = p + 3;
    path = auth;
    while (*path && *path != '/' && *path != '?' &&
           *path != '#')
        path++;
    if (seq(what, "href")) {
        scopy(out, url, cap);
    } else if (seq(what, "protocol")) {
        int n = (int)(p - url) + 1;
        if (n >= cap)
            n = cap - 1;
        memcpy(out, url, n);
        out[n] = 0;
    } else if (seq(what, "host")) {
        int n = (int)(path - auth);
        if (n >= cap)
            n = cap - 1;
        memcpy(out, auth, n);
        out[n] = 0;
    } else if (seq(what, "hostname")) {
        const char *colon = 0;
        int n;
        for (q = auth; q < path; q++)
            if (*q == ':')
                colon = q;
        n = (int)((colon ? colon : path) - auth);
        if (n >= cap)
            n = cap - 1;
        memcpy(out, auth, n);
        out[n] = 0;
    } else if (seq(what, "port")) {
        const char *colon = 0;
        for (q = auth; q < path; q++)
            if (*q == ':')
                colon = q;
        if (colon) {
            int n = (int)(path - colon - 1);
            if (n >= cap)
                n = cap - 1;
            memcpy(out, colon + 1, n);
            out[n] = 0;
        }
    } else if (seq(what, "pathname")) {
        const char *e = path;
        int n;
        while (*e && *e != '?' && *e != '#')
            e++;
        n = (int)(e - path);
        if (n == 0) {
            scopy(out, "/", cap);
            return;
        }
        if (n >= cap)
            n = cap - 1;
        memcpy(out, path, n);
        out[n] = 0;
    } else if (seq(what, "search")) {
        q = strchr(url, '?');
        if (q) {
            const char *e = strchr(q, '#');
            int n = e ? (int)(e - q) : (int)strlen(q);
            if (n >= cap)
                n = cap - 1;
            memcpy(out, q, n);
            out[n] = 0;
        }
    } else if (seq(what, "hash")) {
        q = strchr(url, '#');
        if (q)
            scopy(out, q, cap);
    }
}
static const char *loc_whats[] = {
    "href", "protocol", "host", "hostname",
    "port", "pathname", "search", "hash", "origin"
};
static JSValue loc_get(JSContext *ctx, JSValueConst t,
                       int magic)
{
    /* magic: frame idx * 16 + part index */
    int idx = magic / 16, part = magic % 16;
    char buf[640];
    (void)t;
    /* ORIGIN-S1: every Location read across origins
       throws; only the href setter and replace()
       are cross-origin reachable */
    if (!can_access_frame(idx))
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    if (part == 8) {
        frame_effective_origin(idx, buf,
                               (int)sizeof buf);
        return JS_NewString(ctx, buf);
    }
    loc_part(g_if.fr[idx].url, loc_whats[part], buf,
             (int)sizeof buf);
    return JS_NewString(ctx, buf);
}
static JSValue loc_href_set(JSContext *ctx, JSValueConst t,
                            JSValueConst v, int magic)
{
    (void)t;
    return win_location_set(ctx, t, v, magic / 16);
}
static JSValue loc_assign(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv,
                          int magic)
{
    /* magic: frame idx * 2 + (0 assign, 1 replace);
       assign is not cross-origin reachable, replace
       is (the cross-origin Location whitelist) */
    int idx = magic / 2, is_replace = magic % 2;
    (void)t;
    if (argc < 1)
        return JS_UNDEFINED;
    if (!is_replace && !can_access_frame(idx))
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    return win_location_set(ctx, t, argv[0], idx);
}
/* ORIGIN-S1: the parent Location as the child sees
   it - same cross-origin rules, setter navigates
   the top document (sandbox top-navigation gate
   applies) */
static JSValue parent_loc_get(JSContext *ctx,
                              JSValueConst t, int magic)
{
    int idx = magic / 16, part = magic % 16;
    char buf[640];
    (void)t;
    if (!frame_can_access_parent(idx))
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    if (part == 8) {
        frame_effective_origin(frame_parent_idx(idx),
                               buf, (int)sizeof buf);
        return JS_NewString(ctx, buf);
    }
    {
        int par = frame_parent_idx(idx);
        loc_part(par >= 0 ? g_if.fr[par].url
                          : g_if.page_url,
                 loc_whats[part], buf,
                 (int)sizeof buf);
    }
    return JS_NewString(ctx, buf);
}
static JSValue parent_loc_set(JSContext *ctx,
                              JSValueConst t,
                              JSValueConst v, int magic)
{
    JSValue loc;
    /* magic is the frame idx from the parent proxy,
       idx*16 from the parent Location href setter */
    if (magic >= IF_MAX)
        magic /= 16;
    (void)t;
    if (frame_sandboxed(magic, FRAME_F_TOPNAV)) {
        marker2("nav-blocked", "parent-location", "");
        return JS_UNDEFINED;
    }
    {
        /* RESIDUAL-S2: navigate the containing
           document (a parent frame, or the top) */
        int par = frame_parent_idx(magic);
        const char *s2;
        if (par >= 0) {
            s2 = JS_ToCString(ctx, v);
            if (s2) {
                scopy(g_if.fr[par].pending_url, s2,
                      (int)sizeof
                          g_if.fr[par].pending_url);
                scopy(g_if.fr[par].pending_method,
                      "GET", 8);
                g_if.fr[par].pblen = 0;
                g_if.fr[par].nav_pending = 1;
                JS_FreeCString(ctx, s2);
            }
            return JS_UNDEFINED;
        }
    }
    loc = JS_GetPropertyStr(ctx, g_if.glob, "location");
    JS_SetPropertyStr(ctx, loc, "href",
                      JS_DupValue(ctx, v));
    JS_FreeValue(ctx, loc);
    return JS_UNDEFINED;
}
static JSValue parent_loc_assign(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv,
                                 int magic)
{
    int idx = magic / 2, is_replace = magic % 2;
    (void)t;
    if (argc < 1)
        return JS_UNDEFINED;
    if (!is_replace && !frame_can_access_parent(idx))
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    return parent_loc_set(ctx, t, argv[0], idx);
}
static JSValue parent_loc_tostring(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv,
                                   int magic)
{
    (void)t; (void)argc; (void)argv;
    int par;
    if (!frame_can_access_parent(magic))
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    par = frame_parent_idx(magic);
    return JS_NewString(
        ctx, par >= 0 ? g_if.fr[par].url
                      : g_if.page_url);
}
static JSValue loc_reload(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv,
                          int magic)
{
    (void)t; (void)argc; (void)argv;
    scopy(g_if.fr[magic].pending_url, g_if.fr[magic].url,
          (int)sizeof g_if.fr[magic].pending_url);
    scopy(g_if.fr[magic].pending_method, "GET", 8);
    g_if.fr[magic].pblen = 0;
    g_if.fr[magic].nav_pending = 1;
    return JS_UNDEFINED;
}
static JSValue loc_tostring(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv,
                            int magic)
{
    (void)t; (void)argc; (void)argv;
    if (!can_access_frame(magic))
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    return JS_NewString(ctx, g_if.fr[magic].url);
}

/* ---------- child document ---------- */
static int walk_find(int root, const char *tag,
                     const char *attr, const char *val,
                     int *out, int cap)
{
    /* iterative preorder over the frame subtree */
    int stack[512], sp = 0, found = 0, n;
    if (root < 0)
        return 0;
    stack[sp++] = root;
    while (sp > 0) {
        int c;
        n = stack[--sp];
        if (n != root && !dom_node_dead(n)) {
            char tb[24];
            dom_tag_name(n, tb, (int)sizeof tb);
            if (tb[0] != '#') {
                int ok = 1;
                if (tag && !seq(tag, "*") && !seq(tb, tag))
                    ok = 0;
                if (ok && attr) {
                    char ab[256];
                    if (dom_get_attr(n, attr, ab,
                                     (int)sizeof ab) < 0)
                        ok = 0;
                    else if (val && !seq(ab, val))
                        ok = 0;
                    else if (!val && seq(attr, "class")) {
                        /* class token match handled by
                           caller through val */
                        ok = 0;
                    }
                }
                if (ok && found < cap)
                    out[found++] = n;
            }
        }
        /* push children reversed for document order */
        {
            int kids[256], nk = 0;
            for (c = dom_child0(n); c >= 0 && nk < 256;
                 c = dom_next_sib(c))
                kids[nk++] = c;
            while (nk > 0 && sp < 512)
                stack[sp++] = kids[--nk];
        }
    }
    return found;
}
static JSValue doc_get_by_id(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv,
                             int magic)
{
    const char *id;
    int out[1];
    (void)t;
    if (argc < 1)
        return JS_NULL;
    id = JS_ToCString(ctx, argv[0]);
    if (!id)
        return JS_NULL;
    if (walk_find(g_if.fr[magic].root, 0, "id", id, out,
                  1) > 0) {
        JS_FreeCString(ctx, id);
        return js_el_wrap_node(out[0]);
    }
    JS_FreeCString(ctx, id);
    return JS_NULL;
}
static JSValue doc_query(JSContext *ctx, JSValueConst t,
                         int argc, JSValueConst *argv,
                         int magic)
{
    /* magic: frame idx * 2 + (0 one, 1 all) */
    int idx = magic / 2, all = magic % 2;
    const char *sel;
    int out[256], n, i;
    JSValue arr;
    (void)t;
    if (argc < 1)
        return all ? JS_NewArray(ctx) : JS_NULL;
    sel = JS_ToCString(ctx, argv[0]);
    if (!sel)
        return all ? JS_NewArray(ctx) : JS_NULL;
    n = dom_query_all(sel, g_if.fr[idx].root, out,
                      all ? 256 : 1);
    JS_FreeCString(ctx, sel);
    if (!all)
        return n > 0 ? js_el_wrap_node(out[0]) : JS_NULL;
    arr = JS_NewArray(ctx);
    for (i = 0; i < n; i++)
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i,
                             js_el_wrap_node(out[i]));
    return arr;
}
static JSValue doc_get_by_tag(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv, int magic)
{
    const char *tag;
    char lt[32];
    int out[256], n, i;
    JSValue arr;
    (void)t;
    if (argc < 1)
        return JS_NewArray(ctx);
    tag = JS_ToCString(ctx, argv[0]);
    if (!tag)
        return JS_NewArray(ctx);
    scopy(lt, tag, (int)sizeof lt);
    for (i = 0; lt[i]; i++)
        lt[i] = (char)if_lower((u8)lt[i]);
    JS_FreeCString(ctx, tag);
    n = walk_find(g_if.fr[magic].root, lt, 0, 0, out, 256);
    arr = JS_NewArray(ctx);
    for (i = 0; i < n; i++)
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i,
                             js_el_wrap_node(out[i]));
    return arr;
}
static JSValue doc_get_by_class(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv,
                                int magic)
{
    const char *cls;
    int all[256], n, i, m = 0;
    JSValue arr;
    (void)t;
    if (argc < 1)
        return JS_NewArray(ctx);
    cls = JS_ToCString(ctx, argv[0]);
    if (!cls)
        return JS_NewArray(ctx);
    n = walk_find(g_if.fr[magic].root, "*", 0, 0, all,
                  256);
    arr = JS_NewArray(ctx);
    for (i = 0; i < n; i++) {
        char ab[256];
        const char *p;
        int hit = 0;
        if (dom_get_attr(all[i], "class", ab,
                         (int)sizeof ab) < 0)
            continue;
        p = ab;
        while (*p && !hit) {
            char tok[64];
            int ti = 0;
            while (*p && if_isspace((u8)*p))
                p++;
            while (*p && !if_isspace((u8)*p) &&
                   ti < (int)sizeof tok - 1)
                tok[ti++] = *p++;
            tok[ti] = 0;
            if (seq(tok, cls))
                hit = 1;
        }
        if (hit)
            JS_SetPropertyUint32(ctx, arr, (uint32_t)m++,
                                 js_el_wrap_node(all[i]));
    }
    JS_FreeCString(ctx, cls);
    return arr;
}
static JSValue doc_body_get(JSContext *ctx, JSValueConst t,
                            int magic)
{
    (void)t;
    /* stated: body/documentElement are the frame root */
    return js_el_wrap_node(g_if.fr[magic].root);
}
static JSValue doc_title_get(JSContext *ctx, JSValueConst t,
                             int magic)
{
    (void)t;
    return JS_NewString(ctx, g_if.fr[magic].title);
}
static JSValue doc_title_set(JSContext *ctx, JSValueConst t,
                             JSValueConst v, int magic)
{
    const char *s = JS_ToCString(ctx, v);
    (void)t;
    if (s)
        scopy(g_if.fr[magic].title, s,
              (int)sizeof g_if.fr[magic].title);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
static JSValue doc_url_get(JSContext *ctx, JSValueConst t,
                           int magic)
{
    (void)t;
    return JS_NewString(ctx, g_if.fr[magic].url);
}
/* FETCHMETA-S1: child document.referrer, live */
static JSValue doc_referrer_get(JSContext *ctx,
                                JSValueConst t, int magic)
{
    (void)t;
    return JS_NewString(ctx, fm_frame_referrer(magic));
}
static JSValue doc_domain_get(JSContext *ctx,
                              JSValueConst t, int magic)
{
    char buf[320];
    (void)t;
    if (g_if.fr[magic].domain[0])
        return JS_NewString(ctx,
                            g_if.fr[magic].domain);
    origin_host(g_if.fr[magic].origin, buf,
                (int)sizeof buf);
    return JS_NewString(ctx, buf);
}
static JSValue doc_domain_set(JSContext *ctx,
                              JSValueConst t,
                              JSValueConst v, int magic)
{
    const char *sv = JS_ToCString(ctx, v);
    char norm[256];
    int ok;
    (void)t;
    ok = sv && domain_set_ok(g_if.fr[magic].origin,
                             g_if.fr[magic].domain, sv,
                             norm, (int)sizeof norm);
    JS_FreeCString(ctx, sv);
    if (!ok)
        return sec_error(
            ctx,
            "Failed to set the 'domain' property on "
            "'Document': the value is not a suffix of "
            "the current domain.");
    scopy(g_if.fr[magic].domain, norm,
          (int)sizeof g_if.fr[magic].domain);
    return JS_UNDEFINED;
}
static JSValue doc_cookie_get(JSContext *ctx,
                              JSValueConst t, int magic)
{
    char buf[2048];
    (void)t;
    /* ORIGIN-S1: opaque origin (sandbox / data:)
       cookie access throws; otherwise the ui.c jar
       answers by child URL (domain/path/HttpOnly
       rules live there) */
    if (seq(g_if.fr[magic].origin, "null"))
        return sec_error(
            ctx,
            "Failed to read the 'cookie' property "
            "from 'Document': the document is "
            "sandboxed and lacks the "
            "'allow-same-origin' flag.");
    {
        /* srcdoc / about:blank / blob: documents
           inherit the origin; their cookie face is
           that origin's jar root */
        char curl[4400];
        if (starts_ci(g_if.fr[magic].url, "http://") ||
            starts_ci(g_if.fr[magic].url, "https://"))
            scopy(curl, g_if.fr[magic].url,
                  (int)sizeof curl);
        else
            snprintf(curl, sizeof curl, "%s/",
                     g_if.fr[magic].origin);
        js_host_cookie_get(curl, buf, (int)sizeof buf);
    }
    return JS_NewString(ctx, buf);
}
static JSValue doc_cookie_set(JSContext *ctx,
                              JSValueConst t,
                              JSValueConst v, int magic)
{
    const char *sv;
    (void)t;
    if (seq(g_if.fr[magic].origin, "null"))
        return sec_error(
            ctx,
            "Failed to set the 'cookie' property on "
            "'Document': the document is sandboxed "
            "and lacks the 'allow-same-origin' flag.");
    sv = JS_ToCString(ctx, v);
    if (sv) {
        char curl[4400];
        if (starts_ci(g_if.fr[magic].url, "http://") ||
            starts_ci(g_if.fr[magic].url, "https://"))
            scopy(curl, g_if.fr[magic].url,
                  (int)sizeof curl);
        else
            snprintf(curl, sizeof curl, "%s/",
                     g_if.fr[magic].origin);
        js_host_cookie_set(curl, sv);
    }
    JS_FreeCString(ctx, sv);
    return JS_UNDEFINED;
}
static JSValue doc_create_element(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv,
                                  int magic)
{
    const char *tag;
    int n;
    (void)t; (void)magic;
    if (argc < 1)
        return JS_NULL;
    tag = JS_ToCString(ctx, argv[0]);
    n = dom_create_elem(tag ? tag : "div");
    JS_FreeCString(ctx, tag);
    return js_el_wrap_node(n);
}
static JSValue doc_create_text(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv,
                               int magic)
{
    const char *s;
    int n;
    (void)t; (void)magic;
    s = argc >= 1 ? JS_ToCString(ctx, argv[0]) : 0;
    n = dom_create_text(s ? s : "");
    JS_FreeCString(ctx, s);
    return js_el_wrap_node(n);
}
static JSValue doc_create_frag(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv,
                               int magic)
{
    (void)t; (void)argc; (void)argv; (void)magic;
    return js_el_wrap_node(dom_create_frag());
}
static JSValue doc_add_listener(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv,
                                int magic)
{
    const char *type;
    (void)t;
    if (argc < 2)
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (type)
        js_listener_add(g_if.fr[magic].root, type,
                        argv[1]);
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static JSValue doc_remove_listener(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv,
                                   int magic)
{
    const char *type;
    (void)t;
    if (argc < 2)
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (type)
        js_listener_remove(g_if.fr[magic].root, type,
                           argv[1]);
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static JSValue doc_write(JSContext *ctx, JSValueConst t,
                         int argc, JSValueConst *argv,
                         int magic)
{
    /* stated subset: append by innerHTML concatenation
       (node identity/listeners inside are rebuilt) */
    int i;
    (void)t;
    for (i = 0; i < argc; i++) {
        const char *s = JS_ToCString(ctx, argv[i]);
        char *cur, *joined;
        if (!s)
            continue;
        cur = (char *)malloc(96 * 1024);
        joined = (char *)malloc(128 * 1024);
        if (cur && joined) {
            dom_html_get(g_if.fr[magic].root, cur,
                         96 * 1024);
            snprintf(joined, 128 * 1024, "%s%s", cur, s);
            dom_html_set(g_if.fr[magic].root, joined);
        }
        free(cur);
        free(joined);
        JS_FreeCString(ctx, s);
    }
    return JS_UNDEFINED;
}
static JSValue doc_has_focus(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv,
                             int magic)
{
    (void)ctx; (void)t; (void)argc; (void)argv;
    (void)magic;
    return JS_TRUE;
}

/* ---------- ORIGIN-S1: child Web Storage ----------
   Same-origin child shares the page store (the
   forwarded global). A cross-origin child gets a
   store partitioned by its own origin from this
   in-memory table (stated: not persisted, named
   properties not modelled, caps below). An opaque
   child throws on window.localStorage access; the
   bare identifier in child script binds to a
   throwing-methods object (stated). */
#define IF_STORE_MAX 96
struct if_store_ent {
    int used, kind; /* 0 local, 1 session */
    char origin[320];
    char key[128];
    char val[1024];
};
static struct if_store_ent g_if_store[IF_STORE_MAX];
static int store_find(int kind, const char *origin,
                      const char *key)
{
    int i;
    for (i = 0; i < IF_STORE_MAX; i++)
        if (g_if_store[i].used &&
            g_if_store[i].kind == kind &&
            seq(g_if_store[i].origin, origin) &&
            seq(g_if_store[i].key, key))
            return i;
    return -1;
}
/* magic: frame idx * 2 + kind; the origin is read
   live so a navigated frame partitions by its new
   origin */
static const char *store_origin(int magic)
{
    return g_if.fr[magic / 2].origin;
}
static JSValue store_get_item(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv,
                              int magic)
{
    const char *key;
    int i;
    (void)t;
    if (argc < 1)
        return JS_ThrowTypeError(
            ctx, "getItem requires 1 argument");
    key = JS_ToCString(ctx, argv[0]);
    if (!key)
        return JS_EXCEPTION;
    i = store_find(magic % 2, store_origin(magic), key);
    JS_FreeCString(ctx, key);
    if (i < 0)
        return JS_NULL;
    return JS_NewString(ctx, g_if_store[i].val);
}
static JSValue store_set_item(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv,
                              int magic)
{
    const char *key, *val;
    int i;
    (void)t;
    if (argc < 2)
        return JS_ThrowTypeError(
            ctx, "setItem requires 2 arguments");
    key = JS_ToCString(ctx, argv[0]);
    val = key ? JS_ToCString(ctx, argv[1]) : 0;
    if (!key || !val) {
        JS_FreeCString(ctx, key);
        JS_FreeCString(ctx, val);
        return JS_EXCEPTION;
    }
    i = store_find(magic % 2, store_origin(magic), key);
    if (i < 0) {
        for (i = 0; i < IF_STORE_MAX; i++)
            if (!g_if_store[i].used)
                break;
        if (i >= IF_STORE_MAX) {
            JS_FreeCString(ctx, key);
            JS_FreeCString(ctx, val);
            return sec_error(ctx, "storage quota "
                                  "exceeded");
        }
        g_if_store[i].used = 1;
        g_if_store[i].kind = magic % 2;
        scopy(g_if_store[i].origin,
              store_origin(magic),
              (int)sizeof g_if_store[i].origin);
        scopy(g_if_store[i].key, key,
              (int)sizeof g_if_store[i].key);
    }
    scopy(g_if_store[i].val, val,
          (int)sizeof g_if_store[i].val);
    JS_FreeCString(ctx, key);
    JS_FreeCString(ctx, val);
    return JS_UNDEFINED;
}
static JSValue store_remove_item(JSContext *ctx,
                                 JSValueConst t,
                                 int argc,
                                 JSValueConst *argv,
                                 int magic)
{
    const char *key;
    int i;
    (void)t;
    if (argc < 1)
        return JS_ThrowTypeError(
            ctx, "removeItem requires 1 argument");
    key = JS_ToCString(ctx, argv[0]);
    if (!key)
        return JS_EXCEPTION;
    i = store_find(magic % 2, store_origin(magic), key);
    if (i >= 0)
        g_if_store[i].used = 0;
    JS_FreeCString(ctx, key);
    return JS_UNDEFINED;
}
static JSValue store_clear(JSContext *ctx,
                           JSValueConst t, int argc,
                           JSValueConst *argv, int magic)
{
    int i;
    (void)t; (void)argc; (void)argv;
    for (i = 0; i < IF_STORE_MAX; i++)
        if (g_if_store[i].used &&
            g_if_store[i].kind == magic % 2 &&
            seq(g_if_store[i].origin,
                store_origin(magic)))
            g_if_store[i].used = 0;
    return JS_UNDEFINED;
}
static JSValue store_key(JSContext *ctx, JSValueConst t,
                         int argc, JSValueConst *argv,
                         int magic)
{
    int32_t want = 0;
    int i, n = 0;
    (void)t;
    if (argc < 1)
        return JS_ThrowTypeError(
            ctx, "key requires 1 argument");
    JS_ToInt32(ctx, &want, argv[0]);
    for (i = 0; i < IF_STORE_MAX; i++)
        if (g_if_store[i].used &&
            g_if_store[i].kind == magic % 2 &&
            seq(g_if_store[i].origin,
                store_origin(magic))) {
            if (n == want)
                return JS_NewString(
                    ctx, g_if_store[i].key);
            n++;
        }
    return JS_NULL;
}
static JSValue store_length_get(JSContext *ctx,
                                JSValueConst t, int magic)
{
    int i, n = 0;
    (void)t;
    for (i = 0; i < IF_STORE_MAX; i++)
        if (g_if_store[i].used &&
            g_if_store[i].kind == magic % 2 &&
            seq(g_if_store[i].origin,
                store_origin(magic)))
            n++;
    return JS_NewInt32(ctx, n);
}
static JSValue store_throw_fn(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv,
                              int magic)
{
    (void)t; (void)argc; (void)argv; (void)magic;
    return sec_error(
        ctx,
        "Failed to read the 'localStorage' property "
        "from 'Window': the document is sandboxed "
        "and lacks the 'allow-same-origin' flag.");
}
static JSValue store_throw_get(JSContext *ctx,
                               JSValueConst t, int magic)
{
    (void)t; (void)magic;
    return sec_error(
        ctx,
        "Failed to read the 'localStorage' property "
        "from 'Window': the document is sandboxed "
        "and lacks the 'allow-same-origin' flag.");
}

/* ---------- object builders ---------- */
static void set_prop(JSContext *ctx, JSValue obj,
                     const char *name, JSValue v)
{
    JS_SetPropertyStr(ctx, obj, name, v);
}

/* QuickJS function-list properties are autoinit: the
   entry pointer is stored and materialized on first
   access, so per-frame lists cannot live on the stack.
   Install every member directly instead. */
static void def_fn(JSContext *ctx, JSValue obj,
                   const char *name, int len,
                   JSCFunctionMagic *fn, int magic)
{
    JS_SetPropertyStr(ctx, obj, name,
                      JS_NewCFunctionMagic(
                          ctx, fn, name, len,
                          JS_CFUNC_generic_magic, magic));
}
static void def_fn0(JSContext *ctx, JSValue obj,
                    const char *name, int len,
                    JSCFunction *fn)
{
    JS_SetPropertyStr(ctx, obj, name,
                      JS_NewCFunction(ctx, fn, name, len));
}
static void def_getset(JSContext *ctx, JSValue obj,
                       const char *name,
                       void *getter, void *setter,
                       int magic)
{
    JSAtom at = JS_NewAtom(ctx, name);
    JSValue g = getter
        ? JS_NewCFunctionMagic(
              ctx, (JSCFunctionMagic *)getter, name, 0,
                               JS_CFUNC_getter_magic, magic)
        : JS_UNDEFINED;
    JSValue st = setter
        ? JS_NewCFunctionMagic(
              ctx, (JSCFunctionMagic *)setter, name, 1,
                               JS_CFUNC_setter_magic, magic)
        : JS_UNDEFINED;
    JS_DefinePropertyGetSet(ctx, obj, at, g, st,
                            JS_PROP_CONFIGURABLE |
                                JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
}
/* shared realm facilities are forwarded through a
   getter so lazy globals (crypto, URL) materialize on
   the JS stack when the child first touches them, not
   during install on the UI stack */
static const char *const g_fwd_names[] = {
    "navigator", "console", "fetch", "setTimeout",
    "clearTimeout", "setInterval", "clearInterval",
    "requestAnimationFrame", "cancelAnimationFrame",
    "getComputedStyle", "matchMedia", "history",
    "structuredClone",
    "MessageChannel", "MessagePort", "URL",
    "URLSearchParams", "Event", "CustomEvent",
    "MessageEvent", "getSelection", "crypto",
    "performance", "screen", "queueMicrotask",
    "TextEncoder", "TextDecoder", "atob", "btoa",
};
#define IF_FWD_N (int)(sizeof(g_fwd_names) / \
                       sizeof(g_fwd_names[0]))
static JSValue fwd_get(JSContext *ctx, JSValueConst t,
                       int magic)
{
    (void)t;
    if (magic < 0 || magic >= IF_FWD_N)
        return JS_UNDEFINED;
    return JS_GetPropertyStr(ctx, g_if.glob,
                             g_fwd_names[magic]);
}
static void install_fwd_props(JSContext *ctx, JSValue win)
{
    int i;
    for (i = 0; i < IF_FWD_N; i++)
        def_getset(ctx, win, g_fwd_names[i], fwd_get, 0,
                   i);
}
/* ORIGIN-S1: the storage object a child script
   binds to (see the table comment above) */
static JSValue frame_storage_obj(JSContext *ctx, int idx,
                                 int kind)
{
    JSValue o;
    if (seq(g_if.fr[idx].origin, "null")) {
        o = JS_NewObject(ctx);
        def_fn(ctx, o, "getItem", 1, store_throw_fn, 0);
        def_fn(ctx, o, "setItem", 2, store_throw_fn, 0);
        def_fn(ctx, o, "removeItem", 1, store_throw_fn,
               0);
        def_fn(ctx, o, "clear", 0, store_throw_fn, 0);
        def_fn(ctx, o, "key", 1, store_throw_fn, 0);
        def_getset(ctx, o, "length", store_throw_get, 0,
                   0);
        return o;
    }
    if (origin_same(g_if.fr[idx].origin,
                    g_if.page_origin))
        return JS_GetPropertyStr(
            ctx, g_if.glob,
            kind ? "sessionStorage" : "localStorage");
    o = JS_NewObject(ctx);
    def_fn(ctx, o, "getItem", 1, store_get_item,
           idx * 2 + kind);
    def_fn(ctx, o, "setItem", 2, store_set_item,
           idx * 2 + kind);
    def_fn(ctx, o, "removeItem", 1, store_remove_item,
           idx * 2 + kind);
    def_fn(ctx, o, "clear", 0, store_clear,
           idx * 2 + kind);
    def_fn(ctx, o, "key", 1, store_key, idx * 2 + kind);
    def_getset(ctx, o, "length", store_length_get, 0,
               idx * 2 + kind);
    return o;
}
static JSValue win_storage_get(JSContext *ctx,
                               JSValueConst t, int magic)
{
    /* magic: frame idx * 2 + kind */
    (void)t;
    if (seq(g_if.fr[magic / 2].origin, "null"))
        return sec_error(
            ctx,
            "Failed to read the 'localStorage' "
            "property from 'Window': the document "
            "is sandboxed and lacks the "
            "'allow-same-origin' flag.");
    if (!can_access_frame(magic / 2) &&
        g_if.cur_frame != magic / 2)
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
    return frame_storage_obj(ctx, magic / 2, magic % 2);
}

/* COOPCOEP-S1: child crossOriginIsolated truth */
static JSValue win_isolated_get(JSContext *ctx,
                                JSValueConst t,
                                int magic)
{
    (void)t;
    if (magic < 0 || magic >= IF_MAX)
        return JS_FALSE;
    return JS_NewBool(ctx,
                      g_if.fr[magic].isolated);
}
/* RESIDUAL-S2: contentWindow fetch/timers run as
   the child document even when the parent script
   calls them (origin/CORS/CSP/referrer and timer
   registration all capture the frame context) */
static JSValue frame_cb_call(JSContext *ctx,
                             JSValueConst t, int argc,
                             JSValueConst *argv,
                             int magic, JSValue *data)
{
    int saved = g_if.cur_frame;
    JSValue r;
    g_if.cur_frame = magic;
    r = JS_Call(ctx, data[0], t, argc, argv);
    g_if.cur_frame = saved;
    return r;
}
static JSValue win_ctx_call(JSContext *ctx,
                            JSValueConst t, int argc,
                            JSValueConst *argv,
                            int magic)
{
    /* magic: frame idx * 4 + slot
       (0 fetch, 1 setTimeout, 2 setInterval,
        3 queueMicrotask) */
    static const char *const names[4] = {
        "fetch", "setTimeout", "setInterval",
        "queueMicrotask"
    };
    int idx = magic / 4, slot = magic % 4, saved;
    JSValue fn, r;
    (void)t;
    fn = JS_GetPropertyStr(ctx, g_if.glob, names[slot]);
    if (!JS_IsFunction(ctx, fn)) {
        JS_FreeValue(ctx, fn);
        return JS_UNDEFINED;
    }
    if (slot == 3 && argc >= 1 &&
        JS_IsFunction(ctx, argv[0])) {
        /* queueMicrotask: wrap the callback so the
           reaction itself runs as the child */
        JSValue wrapped = JS_NewCFunctionData(
            ctx, frame_cb_call, 0, idx, 1, argv);
        JSValue a1 = wrapped;
        saved = g_if.cur_frame;
        g_if.cur_frame = idx;
        r = JS_Call(ctx, fn, g_if.glob, 1, &a1);
        g_if.cur_frame = saved;
        JS_FreeValue(ctx, wrapped);
        JS_FreeValue(ctx, fn);
        return r;
    }
    saved = g_if.cur_frame;
    g_if.cur_frame = idx;
    r = JS_Call(ctx, fn, g_if.glob, argc, argv);
    g_if.cur_frame = saved;
    JS_FreeValue(ctx, fn);
    return r;
}
static void build_frame_objects(int idx)
{
    JSContext *ctx = g_if.ctx;
    struct frame_state *F = &g_if.fr[idx];
    JSValue win = JS_NewObject(ctx);
    JSValue doc = JS_NewObject(ctx);
    JSValue loc = JS_NewObject(ctx);
    JSValue par = JS_NewObject(ctx);
    JSValue ploc = JS_NewObject(ctx);
    int i;
    F->win = win;
    F->doc = doc;
    F->loc = loc;
    F->parent_proxy = par;
    F->parent_loc = ploc;

    /* location */
    for (i = 0; i < 9; i++)
        def_getset(ctx, loc, loc_whats[i], loc_get,
                   i == 0 ? loc_href_set : 0,
                   idx * 16 + i);
    {
        def_fn(ctx, loc, "assign", 1, loc_assign,
               idx * 2);
        def_fn(ctx, loc, "replace", 1, loc_assign,
               idx * 2 + 1);
        def_fn(ctx, loc, "reload", 0, loc_reload, idx);
        def_fn(ctx, loc, "toString", 0, loc_tostring, idx);
        def_getset(ctx, win, "document", win_document_get, 0, idx);
        def_getset(ctx, win, "location", win_location_get, win_location_set, idx);
        def_getset(ctx, win, "frameElement", win_frame_element_get, 0, idx);
        def_getset(ctx, win, "name", win_name_get, win_name_set, idx);
        def_getset(ctx, win, "length", win_length_get, 0, idx);
        def_getset(ctx, win, "closed", win_closed_get, 0, idx);
        def_getset(ctx, win, "crossOriginIsolated",
                   win_isolated_get, 0, idx);
        def_getset(ctx, win, "origin", win_origin_get, 0,
                   idx);
        def_getset(ctx, win, "localStorage",
                   win_storage_get, 0, idx * 2);
        def_getset(ctx, win, "sessionStorage",
                   win_storage_get, 0, idx * 2 + 1);
        def_getset(ctx, win, "innerWidth", win_dim_get, 0, idx * 2);
        def_getset(ctx, win, "innerHeight", win_dim_get, 0, idx * 2 + 1);
        def_getset(ctx, win, "outerWidth", win_dim_get, 0, idx * 2);
        def_getset(ctx, win, "outerHeight", win_dim_get, 0, idx * 2 + 1);
        def_getset(ctx, win, "scrollX", win_scroll_get, 0, idx * 2);
        def_getset(ctx, win, "scrollY", win_scroll_get, 0, idx * 2 + 1);
        def_getset(ctx, win, "pageXOffset", win_scroll_get, 0, idx * 2);
        def_getset(ctx, win, "pageYOffset", win_scroll_get, 0, idx * 2 + 1);
        def_fn(ctx, win, "postMessage", 1, win_post_message, idx);
        def_fn(ctx, win, "addEventListener", 2, win_add_listener, idx);
        def_fn(ctx, win, "removeEventListener", 2, win_remove_listener, idx);
        def_fn(ctx, win, "scrollTo", 2, win_scroll_to, idx);
        def_fn(ctx, win, "scrollBy", 2, win_scroll_to,
               idx + 100);
        def_fn(ctx, win, "scroll", 2, win_scroll_to, idx);
        def_fn(ctx, win, "alert", 1, win_alert, idx);
        def_fn(ctx, win, "confirm", 1, win_confirm, idx);
        def_fn(ctx, win, "prompt", 2, win_prompt, idx);
        def_fn(ctx, win, "open", 1, win_open, idx);
        def_fn0(ctx, win, "focus", 0, noop_fn);
        def_fn0(ctx, win, "blur", 0, noop_fn);
        def_fn0(ctx, win, "close", 0, noop_fn);
        def_fn0(ctx, win, "stop", 0, noop_fn);
        def_fn0(ctx, win, "print", 0, noop_fn);

    }
    set_prop(ctx, win, "window", JS_DupValue(ctx, win));
    set_prop(ctx, win, "self", JS_DupValue(ctx, win));
    set_prop(ctx, win, "frames", JS_DupValue(ctx, win));
    set_prop(ctx, win, "parent", JS_DupValue(ctx, par));
    set_prop(ctx, win, "top", JS_DupValue(ctx, par));
    set_prop(ctx, win, "opener", JS_NULL);
    set_prop(ctx, win, "devicePixelRatio",
             JS_NewFloat64(ctx, 1.0));
    set_prop(ctx, win, "onmessage", JS_NULL);
    set_prop(ctx, win, "onload", JS_NULL);
    /* page-realm services, forwarded (stated) */
    install_fwd_props(ctx, win);
    /* RESIDUAL-S2: frame-context wrappers over the
       forwarded fetch/timers */
    {
        static const char *const wn[4] = {
            "fetch", "setTimeout", "setInterval",
            "queueMicrotask"
        };
        int k;
        for (k = 0; k < 4; k++) {
            JSAtom at = JS_NewAtom(ctx, wn[k]);
            JS_DefinePropertyValue(
                ctx, win, at,
                JS_NewCFunctionMagic(
                    ctx, win_ctx_call, wn[k], 1,
                    JS_CFUNC_generic_magic,
                    idx * 4 + k),
                JS_PROP_CONFIGURABLE |
                    JS_PROP_ENUMERABLE |
                    JS_PROP_WRITABLE);
            JS_FreeAtom(ctx, at);
        }
    }

    /* parent proxy (what the child sees as parent/top) */
    {
        def_getset(ctx, par, "document", parent_document_get, 0, idx);
        def_getset(ctx, par, "location", parent_location_get, parent_loc_set, idx);
        def_getset(ctx, par, "origin", parent_origin_get, 0, idx);
        for (i = 0; i < 9; i++)
            def_getset(ctx, ploc, loc_whats[i],
                       parent_loc_get,
                       i == 0 ? parent_loc_set : 0, idx * 16 + i);
        def_fn(ctx, ploc, "assign", 1,
               parent_loc_assign, idx * 2);
        def_fn(ctx, ploc, "replace", 1,
               parent_loc_assign, idx * 2 + 1);
        def_fn(ctx, ploc, "toString", 0,
               parent_loc_tostring, idx);
        def_getset(ctx, par, "length", win_length_get, 0,
                   idx + 100);
        def_getset(ctx, par, "closed", win_closed_get, 0, idx);
        def_fn(ctx, par, "postMessage", 1, parent_post_message, idx);
        def_fn(ctx, par, "addEventListener", 2, parent_add_listener, idx);
        def_fn0(ctx, par, "focus", 0, noop_fn);
        def_fn0(ctx, par, "blur", 0, noop_fn);

    }
    set_prop(ctx, par, "window", JS_DupValue(ctx, par));
    set_prop(ctx, par, "self", JS_DupValue(ctx, par));
    set_prop(ctx, par, "frames", JS_DupValue(ctx, par));
    set_prop(ctx, par, "parent", JS_DupValue(ctx, par));
    set_prop(ctx, par, "top", JS_DupValue(ctx, par));
    set_prop(ctx, par, "opener", JS_NULL);
    set_prop(ctx, par, "frameElement", JS_NULL);
    set_prop(ctx, par, "name", JS_NewString(ctx, ""));

    /* child document */
    {
        def_getset(ctx, doc, "body", doc_body_get, 0, idx);
        def_getset(ctx, doc, "documentElement", doc_body_get, 0, idx);
        def_getset(ctx, doc, "title", doc_title_get, doc_title_set, idx);
        def_getset(ctx, doc, "URL", doc_url_get, 0, idx);
        def_getset(ctx, doc, "referrer", doc_referrer_get,
                   0, idx);
        def_getset(ctx, doc, "documentURI", doc_url_get, 0, idx);
        def_getset(ctx, doc, "domain", doc_domain_get, doc_domain_set, idx);
        def_getset(ctx, doc, "cookie", doc_cookie_get, doc_cookie_set, idx);
        def_getset(ctx, doc, "location", win_location_get, win_location_set, idx);
        def_fn(ctx, doc, "getElementById", 1, doc_get_by_id, idx);
        def_fn(ctx, doc, "querySelector", 1, doc_query, idx * 2);
        def_fn(ctx, doc, "querySelectorAll", 1, doc_query, idx * 2 + 1);
        def_fn(ctx, doc, "getElementsByTagName", 1, doc_get_by_tag, idx);
        def_fn(ctx, doc, "getElementsByClassName", 1, doc_get_by_class, idx);
        def_fn(ctx, doc, "createElement", 1, doc_create_element, idx);
        def_fn(ctx, doc, "createTextNode", 1, doc_create_text, idx);
        def_fn(ctx, doc, "createDocumentFragment", 0, doc_create_frag, idx);
        def_fn(ctx, doc, "addEventListener", 2, doc_add_listener, idx);
        def_fn(ctx, doc, "removeEventListener", 2, doc_remove_listener, idx);
        def_fn(ctx, doc, "write", 1, doc_write, idx);
        def_fn(ctx, doc, "writeln", 1, doc_write, idx);
        def_fn(ctx, doc, "hasFocus", 0, doc_has_focus, idx);
        def_fn0(ctx, doc, "open", 0, noop_fn);
        def_fn0(ctx, doc, "close", 0, noop_fn);

    }
    set_prop(ctx, doc, "defaultView",
             JS_DupValue(ctx, win));
    set_prop(ctx, doc, "head", JS_NULL);
    set_prop(ctx, doc, "activeElement", JS_NULL);
    set_prop(ctx, doc, "readyState",
             JS_NewString(ctx, "complete"));
    set_prop(ctx, doc, "compatMode",
             JS_NewString(ctx, "CSS1Compat"));
    set_prop(ctx, doc, "characterSet",
             JS_NewString(ctx, "UTF-8"));
    set_prop(ctx, doc, "contentType",
             JS_NewString(ctx, "text/html"));
    set_prop(ctx, doc, "hidden", JS_FALSE);
    set_prop(ctx, doc, "visibilityState",
             JS_NewString(ctx, "visible"));
    set_prop(ctx, doc, "onmessage", JS_NULL);
    /* PERMPOL-S1: child document policy face; the
       object reads live state by frame index */
    set_prop(ctx, doc, "permissionsPolicy",
             pp_make_obj(ctx, idx + 1));
}

static int ensure_frame(int host)
{
    int idx = find_frame_by_host(host);
    struct frame_state *F;
    if (idx >= 0)
        return idx;
    if (g_if.nfr >= IF_MAX || !g_if.ctx)
        return -1;
    idx = g_if.nfr++;
    F = &g_if.fr[idx];
    memset(F, 0, sizeof *F);
    F->host = host;
    F->root = -1;
    F->win = F->doc = F->parent_proxy = F->loc =
        F->parent_loc = JS_UNDEFINED;
    scopy(F->url, "about:blank", (int)sizeof F->url);
    scopy(F->origin, g_if.page_origin,
          (int)sizeof F->origin);
    build_frame_objects(idx);
    return idx;
}

/* ---------- subdocument script execution ---------- */
static void run_child_script(int idx, const char *code,
                             const char *what)
{
    JSContext *ctx = g_if.ctx;
    struct frame_state *F = &g_if.fr[idx];
    static const char *prefix =
        "(function(window,document,parent,top,frames,"
        "location,addEventListener,removeEventListener,"
        "postMessage,frameElement,name,self,alert,"
        "confirm,prompt,open,localStorage,"
        "sessionStorage){\n";
    size_t cap = strlen(prefix) + strlen(code) + 8;
    char *src = (char *)malloc(cap);
    JSValue fn, r, args[18];
    int saved, i;
    if (!src)
        return;
    snprintf(src, cap, "%s%s\n})", prefix, code);
    fn = JS_Eval(ctx, src, strlen(src), what,
                 JS_EVAL_TYPE_GLOBAL);
    free(src);
    if (JS_IsException(fn)) {
        JSValue e = JS_GetException(ctx);
        const char *s = JS_ToCString(ctx, e);
        marker2("script-error", what, s ? s : "");
        JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, e);
        return;
    }
    if (!JS_IsFunction(ctx, fn)) {
        JS_FreeValue(ctx, fn);
        return;
    }
    args[0] = JS_DupValue(ctx, F->win);
    args[1] = JS_DupValue(ctx, F->doc);
    args[2] = frame_parent_obj(idx);
    args[3] = frame_top_obj(idx);
    args[4] = JS_DupValue(ctx, F->win);
    args[5] = JS_DupValue(ctx, F->loc);
    args[6] = JS_NewCFunctionMagic(
        ctx, win_add_listener, "addEventListener", 2,
        JS_CFUNC_generic_magic, idx);
    args[7] = JS_NewCFunctionMagic(
        ctx, win_remove_listener, "removeEventListener",
        2, JS_CFUNC_generic_magic, idx);
    args[8] = JS_NewCFunctionMagic(
        ctx, win_post_message, "postMessage", 1,
        JS_CFUNC_generic_magic, idx);
    args[9] = docs_same_origin(
                  idx, frame_parent_idx(idx))
                  ? js_el_wrap_node(F->host)
                  : JS_NULL;
    {
        char nm[128];
        if (dom_get_attr(F->host, "name", nm,
                         (int)sizeof nm) < 0)
            nm[0] = 0;
        args[10] = JS_NewString(ctx, nm);
    }
    args[11] = JS_DupValue(ctx, F->win);
    args[12] = JS_NewCFunctionMagic(
        ctx, win_alert, "alert", 1,
        JS_CFUNC_generic_magic, idx);
    args[13] = JS_NewCFunctionMagic(
        ctx, win_confirm, "confirm", 1,
        JS_CFUNC_generic_magic, idx);
    args[14] = JS_NewCFunctionMagic(
        ctx, win_prompt, "prompt", 2,
        JS_CFUNC_generic_magic, idx);
    args[15] = JS_NewCFunctionMagic(
        ctx, win_open, "open", 1,
        JS_CFUNC_generic_magic, idx);
    args[16] = frame_storage_obj(ctx, idx, 0);
    args[17] = frame_storage_obj(ctx, idx, 1);
    saved = g_if.cur_frame;
    g_if.cur_frame = idx;
    r = JS_Call(ctx, fn, F->win, 18, args);
    g_if.cur_frame = saved;
    if (JS_IsException(r)) {
        JSValue e = JS_GetException(ctx);
        const char *s = JS_ToCString(ctx, e);
        marker2("script-error", what, s ? s : "");
        JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, e);
    }
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, fn);
    for (i = 0; i < 18; i++)
        JS_FreeValue(ctx, args[i]);
}

/* collect script/style/title/body structure of a freshly
   parsed subdocument, strip html/head/body, run the
   scripts. root children are the parsed document. */
static void process_subdocument(int idx,
                                const char *child_hdrs,
                                int child_hlen)
{
    struct frame_state *F = &g_if.fr[idx];
    int root = F->root;
    int scripts[64], nscripts = 0;
    int styles[32], nstyles = 0;
    /* CSP-S2 child subresource gate lists */
    int metas[8], nmetas = 0;
    int imgs[64], nimgs = 0;
    int links[32], nlinks = 0;
    int objects[16], nobjects = 0;
    int sattrs[64], nsattrs = 0;
    int body = -1, head = -1, html = -1;
    int stack[512], sp = 0, i;
    char tag[24];
    F->title[0] = 0;
    /* preorder collect */
    stack[sp++] = root;
    while (sp > 0) {
        int n = stack[--sp], c;
        int kids[256], nk = 0;
        if (n != root && !dom_node_dead(n)) {
            dom_tag_name(n, tag, (int)sizeof tag);
            if (seq(tag, "script") && nscripts < 64)
                scripts[nscripts++] = n;
            else if (seq(tag, "style") && nstyles < 32)
                styles[nstyles++] = n;
            else if (seq(tag, "meta") && nmetas < 8)
                metas[nmetas++] = n;
            else if (seq(tag, "img") && nimgs < 64)
                imgs[nimgs++] = n;
            else if (seq(tag, "link") && nlinks < 32)
                links[nlinks++] = n;
            else if ((seq(tag, "object") ||
                      seq(tag, "embed")) &&
                     nobjects < 16)
                objects[nobjects++] = n;
            if (nsattrs < 64 && dom_has_attr(n, "style"))
                sattrs[nsattrs++] = n;
            if (seq(tag, "title") && !F->title[0])
                dom_text_get(n, F->title,
                             (int)sizeof F->title);
            else if (seq(tag, "body") && body < 0)
                body = n;
            else if (seq(tag, "head") && head < 0)
                head = n;
            else if (seq(tag, "html") && html < 0)
                html = n;
        }
        for (c = dom_child0(n); c >= 0 && nk < 256;
             c = dom_next_sib(c))
            kids[nk++] = c;
        while (nk > 0 && sp < 512)
            stack[sp++] = kids[--nk];
    }
    /* CSP-S2: the child document's own policy -
       header set from the load, then <meta> policies
       in document order (position relative to the
       scripts is not modelled: the whole document is
       already parsed when this runs, stated).  Its
       img/style/object subresources gate here: a
       blocked img/link/object loses its URL
       attribute, a blocked inline sheet is detached,
       a blocked style attribute is cleared.  The
       engine loads no child img/external sheet at
       all (stated subset), so the gate is the
       enforcement record plus attribute removal;
       child connect-src gates live in csp.c routing
       while child code runs. */
    csp_child_begin(idx, F->url, child_hdrs, child_hlen);
    for (i = 0; i < nmetas; i++) {
        char equiv[64];
        static char content[1024];
        equiv[0] = 0;
        content[0] = 0;
        if (dom_get_attr(metas[i], "http-equiv", equiv,
                         (int)sizeof equiv) >= 0 &&
            dom_get_attr(metas[i], "content", content,
                         (int)sizeof content) >= 0 &&
            content[0]) {
            /* case-insensitive contains, the ui.c
               meta rule */
            const char *want =
                "content-security-policy";
            int wl = 23, el = (int)strlen(equiv), a, b;
            for (a = 0; a + wl <= el; a++) {
                for (b = 0; b < wl; b++)
                    if (if_lower((u8)equiv[a + b]) !=
                        want[b])
                        break;
                if (b == wl) {
                    csp_child_add_meta(idx, content);
                    break;
                }
            }
        }
    }
    for (i = 0; i < nimgs; i++) {
        char src[512], abs[512];
        if (dom_get_attr(imgs[i], "src", src,
                         (int)sizeof src) >= 0 &&
            src[0] &&
            sw_host_resolve(F->url, src, abs,
                            (int)sizeof abs) == 0 &&
            !csp_child_allow(idx, CSPD_IMG, abs, 0, 0,
                             0))
            dom_set_attr(imgs[i], "src", "");
    }
    for (i = 0; i < nlinks; i++) {
        char rel[64], href[512], abs[512], nonce[64];
        rel[0] = 0;
        nonce[0] = 0;
        dom_get_attr(links[i], "rel", rel,
                     (int)sizeof rel);
        dom_get_attr(links[i], "nonce", nonce,
                     (int)sizeof nonce);
        if (dom_get_attr(links[i], "href", href,
                         (int)sizeof href) >= 0 &&
            href[0] && strstr(rel, "stylesheet") &&
            sw_host_resolve(F->url, href, abs,
                            (int)sizeof abs) == 0 &&
            !csp_child_allow(idx, CSPD_STYLE, abs,
                             nonce[0] ? nonce : 0, 0, 0))
            dom_set_attr(links[i], "href", "");
    }
    for (i = 0; i < nstyles; i++) {
        char nonce[64];
        char *code = (char *)malloc(32 * 1024);
        nonce[0] = 0;
        dom_get_attr(styles[i], "nonce", nonce,
                     (int)sizeof nonce);
        if (code) {
            int clen;
            dom_text_get(styles[i], code, 32 * 1024);
            clen = (int)strlen(code);
            if (clen > 0 &&
                !csp_child_allow(idx, CSPD_STYLE, 0,
                                 nonce, code, clen))
                dom_detach_node(styles[i]);
            free(code);
        }
    }
    for (i = 0; i < nsattrs; i++) {
        static char sattr[1024];
        if (dom_get_attr(sattrs[i], "style", sattr,
                         (int)sizeof sattr) >= 0 &&
            sattr[0]) {
            /* style-attribute rule against the child
               set (unsafe-hashes / unsafe-inline) */
            if (!csp_child_allow_attr(
                    idx, sattr, (int)strlen(sattr)))
                dom_set_attr(sattrs[i], "style", "");
        }
    }
    for (i = 0; i < nobjects; i++) {
        char tag2[24], src[512], abs[512];
        dom_tag_name(objects[i], tag2,
                     (int)sizeof tag2);
        if (dom_get_attr(objects[i],
                         seq(tag2, "object") ? "data"
                                             : "src",
                         src, (int)sizeof src) >= 0 &&
            src[0] &&
            sw_host_resolve(F->url, src, abs,
                            (int)sizeof abs) == 0 &&
            !csp_child_allow(idx, CSPD_OBJECT, abs, 0,
                             0, 0))
            dom_set_attr(objects[i],
                         seq(tag2, "object") ? "data"
                                             : "src",
                         "");
    }
    /* move head styles + body children to the root,
       then detach the html/head/body shells */
    for (i = 0; i < nstyles; i++)
        if (head >= 0 &&
            dom_parent(styles[i]) == head)
            dom_attach_at(root, styles[i], -1);
    if (body >= 0) {
        int c = dom_child0(body);
        while (c >= 0) {
            int nx = dom_next_sib(c);
            dom_attach_at(root, c, -1);
            c = nx;
        }
    }
    if (html >= 0)
        dom_detach_node(html);
    if (head >= 0 && dom_parent(head) == root)
        dom_detach_node(head);
    if (body >= 0 && dom_parent(body) == root)
        dom_detach_node(body);
    /* scripts: run (unless sandboxed away), then remove
       the elements (stated) */
    {
        int run = !frame_sandboxed(idx, FRAME_F_SCRIPTS);
        /* CSP-S1/S2: the child document's own policy
           (installed above, header + meta) gates its
           scripts; the slot stays live after this for
           routed connect/handler checks */
        for (i = 0; i < nscripts; i++) {
            int sn = scripts[i];
            char type[64], src[512], nonce[64];
            nonce[0] = 0;
            dom_get_attr(sn, "nonce", nonce,
                         (int)sizeof nonce);
            if (dom_node_dead(sn))
                continue;
            if (run) {
                if (dom_get_attr(sn, "type", type,
                                 (int)sizeof type) >= 0 &&
                    type[0] &&
                    !strstr(type, "javascript") &&
                    !strstr(type, "ecmascript") &&
                    !seq(type, "module")) {
                    /* data block: not executed */
                } else if (dom_get_attr(
                               sn, "src", src,
                               (int)sizeof src) >= 0 &&
                           src[0]) {
                    char abs[512], final_url[512];
                    char hdrs[1024];
                    char *body_out = 0;
                    int status = 0, hlen = 0, blen = 0;
                    /* SRI-S1: child-document script
                       integrity + crossorigin */
                    char integ[512], co[64];
                    int cors;
                    integ[0] = 0;
                    co[0] = 0;
                    dom_get_attr(sn, "integrity", integ,
                                 (int)sizeof integ);
                    cors = dom_get_attr(
                               sn, "crossorigin", co,
                               (int)sizeof co) >= 0
                               ? sri_crossorigin_mode(co)
                               : SRI_CORS_ABSENT;
                    final_url[0] = 0;
                    if (sw_host_resolve(F->url, src, abs,
                                        (int)sizeof abs) ==
                            0 &&
                        csp_child_allow(idx, CSPD_SCRIPT,
                                        abs, nonce, 0,
                                        0) &&
                        ({ struct fm_ctx sctx;
                           char rp[128];
                           int ovr = FM_POL_NONE;
                           if (dom_get_attr(
                                   sn, "referrerpolicy",
                                   rp, (int)sizeof rp) >= 0)
                               ovr = fm_policy_parse(rp);
                           fm_ctx_init(
                               &sctx, F->url,
                               ovr == FM_POL_NONE
                                   ? fm_frame_policy(idx)
                                   : ovr,
                               cors == SRI_CORS_ABSENT
                                   ? "no-cors"
                                   : "cors",
                               "script", 0);
                           sctx.cors_origin =
                               cors != SRI_CORS_ABSENT;
                           fm_arm(&sctx);
                           1; }) &&
                        sw_host_net_fetch(
                            abs, "GET", 0, 0, 0, 0,
                            &status, hdrs,
                            (int)sizeof hdrs, &hlen,
                            &body_out, &blen, final_url,
                            (int)sizeof final_url) == 0 &&
                        status == 200 && body_out &&
                        sri_check(
                            "script", F->url,
                            final_url[0] ? final_url
                                         : abs,
                            integ, cors, hdrs, hlen,
                            (const unsigned char *)
                                body_out,
                            blen)) {
                        char *code = (char *)malloc(
                            (size_t)blen + 1);
                        if (code) {
                            memcpy(code, body_out, blen);
                            code[blen] = 0;
                            run_child_script(idx, code,
                                             abs);
                            free(code);
                        }
                        js_dom_resource_event(sn,
                                              "load");
                    } else {
                        marker2("script-fetch-fail", src,
                                "");
                        js_dom_resource_event(sn,
                                              "error");
                    }
                    fm_disarm();
                    free(body_out);
                } else {
                    char *code = (char *)malloc(96 * 1024);
                    if (code) {
                        int clen;
                        dom_text_get(sn, code, 96 * 1024);
                        clen = (int)strlen(code);
                        if (code[0] &&
                            csp_child_allow(
                                idx, CSPD_SCRIPT, 0,
                                nonce, code, clen))
                            run_child_script(idx, code,
                                             "inline");
                        free(code);
                    }
                }
            }
            dom_detach_node(sn);
        }
        if (!run && nscripts > 0)
            marker2("scripts-blocked", F->url, "");
    }
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* load (or reload) frame idx. url_override NULL means
   take src/srcdoc from the element. */
static void load_frame(int idx, const char *url_override,
                       const char *method, const char *body,
                       int blen)
{
    struct frame_state *F = &g_if.fr[idx];
    int host = F->host, root, flags;
    char *html = 0;
    char final_url[4096];
    static char child_hdrs[2048];
    int child_hlen = 0;
    int inherit_origin = 0, fetch_failed = 0;
    struct fm_ctx nav_ctx;
    int nav_armed = 0;
    child_hdrs[0] = 0;
    /* FETCHMETA-S1: nested navigation metadata.
       A routed link/form carries its source document;
       a child location navigation initiates from the
       child's current URL; the initial load initiates
       from the parent document with the element's
       referrerpolicy override when present. */
    if (F->fm_pending) {
        fm_ctx_init(&nav_ctx, F->fm_init, F->fm_pol,
                    "nested-navigate", "iframe", 0);
        /* ORIGIN-S2: routed form/link source origin */
        scopy(nav_ctx.origin_value, F->fm_origin,
              (int)sizeof nav_ctx.origin_value);
        F->fm_pending = 0;
        F->fm_origin[0] = 0;
    } else if (url_override && F->loaded) {
        fm_ctx_init(&nav_ctx, F->url,
                    fm_frame_policy(idx),
                    "nested-navigate", "iframe", 0);
        /* ORIGIN-S2: the child's own current document
           initiates (its effective origin, opaque =
           "null") */
        frame_effective_origin(
            idx, nav_ctx.origin_value,
            (int)sizeof nav_ctx.origin_value);
    } else {
        char rp[128];
        int ovr = FM_POL_NONE;
        if (dom_get_attr(host, "referrerpolicy", rp,
                         (int)sizeof rp) >= 0)
            ovr = fm_policy_parse(rp);
        fm_ctx_init(&nav_ctx, g_if.page_url,
                    ovr == FM_POL_NONE
                        ? fm_page_policy()
                        : ovr,
                    "nested-navigate", "iframe", 0);
        frame_effective_origin(
            -1, nav_ctx.origin_value,
            (int)sizeof nav_ctx.origin_value);
    }
    /* ORIGIN-S2: a form POST into the frame carries
       Origin on every hop (same-origin included,
       kept across redirects); a GET nested navigation
       sends none */
    if (method && seq(method, "POST"))
        nav_ctx.origin_always = 1;
    root = frame_host_attach(host);
    if (root < 0) {
        marker2("cap", "", "");
        F->loaded = 1;
        F->error_queued = 1;
        return;
    }
    F->root = root;
    flags = sandbox_flags(host);
    frame_set_flags(host, flags);
    listeners_clear(F->listeners, &F->nlisteners);
    F->cookie[0] = 0;
    F->domain[0] = 0; /* ORIGIN-S1: fresh document */
    F->scroll_x = F->scroll_y = 0;
    final_url[0] = 0;

    if (!url_override && dom_has_attr(host, "srcdoc")) {
        html = (char *)malloc(128 * 1024);
        if (html)
            dom_get_attr(host, "srcdoc", html, 128 * 1024);
        scopy(final_url, "about:srcdoc",
              (int)sizeof final_url);
        inherit_origin = 1;
    } else {
        char src[4096], abs[4096];
        const char *want = url_override;
        if (!want) {
            if (dom_get_attr(host, "src", src,
                             (int)sizeof src) < 0)
                src[0] = 0;
            want = src;
        }
        if (!want[0] || seq(want, "about:blank")) {
            html = (char *)malloc(64);
            if (html)
                scopy(html, "", 64);
            scopy(final_url, "about:blank",
                  (int)sizeof final_url);
            inherit_origin = 1;
        } else if (starts_ci(want, "data:") &&
                   !csp_allow_url(CSPD_FRAME, want)) {
            /* CSP-S1: frame-src refused the data: frame */
            fetch_failed = 1;
            html = (char *)malloc(512);
            if (html)
                snprintf(html, 512,
                         "<p>frame load failed</p>");
            scopy(final_url, want,
                  (int)sizeof final_url);
        } else if (starts_ci(want, "data:")) {
            /* data:text/html[,;base64],... subset:
               percent-decoded payload, opaque origin */
            const char *comma = strchr(want, ',');
            scopy(final_url, want, (int)sizeof final_url);
            html = (char *)malloc(128 * 1024);
            if (html) {
                int o = 0;
                const char *p = comma ? comma + 1 : "";
                int b64 = comma &&
                          strstr(want, ";base64") &&
                          strstr(want, ";base64") < comma;
                if (b64) {
                    /* tiny base64 decoder */
                    static const char *B =
                        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                        "abcdefghijklmnopqrstuvwxyz"
                        "0123456789+/";
                    int acc = 0, nb = 0;
                    while (*p && o < 128 * 1024 - 1) {
                        const char *hit = strchr(B, *p);
                        if (hit) {
                            acc = (acc << 6) |
                                  (int)(hit - B);
                            nb += 6;
                            if (nb >= 8) {
                                nb -= 8;
                                html[o++] = (char)(
                                    (acc >> nb) & 0xff);
                            }
                        }
                        p++;
                    }
                    html[o] = 0;
                } else {
                    while (*p && o < 128 * 1024 - 1) {
                        if (*p == '%' && hexval(p[1]) >= 0 &&
                            hexval(p[2]) >= 0) {
                            html[o++] = (char)(
                                hexval(p[1]) * 16 +
                                hexval(p[2]));
                            p += 3;
                        } else
                            html[o++] = *p++;
                    }
                    html[o] = 0;
                }
            }
        } else if (starts_ci(want, "blob:")) {
            /* ORIGIN-S1: blob: subdocument inherits
               the creator origin encoded in the URL
               (legacy blob:alexphone-* inherits the
               page origin); bytes from the worker.c
               blob store */
            char *body_out = 0;
            int out_len = 0;
            scopy(final_url, want,
                  (int)sizeof final_url);
            if (wk_blob_url_lookup(want, &body_out,
                                   &out_len) == 0 &&
                body_out) {
                html = body_out;
                if (starts_ci(want + 5, "http://") ||
                    starts_ci(want + 5, "https://"))
                    inherit_origin = 0;
                else
                    inherit_origin = 1;
            } else {
                fetch_failed = 1;
                html = (char *)malloc(512);
                if (html)
                    snprintf(html, 512,
                             "<p>frame load failed</p>");
                inherit_origin = 1;
            }
        } else if (starts_ci(want, "javascript:")) {
            marker2("javascript-url-skip", want, "");
            html = (char *)malloc(64);
            if (html)
                scopy(html, "", 64);
            scopy(final_url, "about:blank",
                  (int)sizeof final_url);
            inherit_origin = 1;
        } else {
            char hdrs[2048];
            char *body_out = 0;
            int status = 0, hlen = 0, out_len = 0, rc;
            const char *base = url_override && F->loaded
                                   ? F->url
                                   : g_if.page_url;
            if (sw_host_resolve(base, want, abs,
                                (int)sizeof abs) != 0)
                scopy(abs, want, (int)sizeof abs);
            /* CSP-S1: frame-src gates the load itself
               (srcdoc/about:blank are not gated - the
               spec rule for srcdoc) */
            /* PNA-S1: a more-private frame target needs
               allow="private-network-access" on the
               element; without it the load is refused
               before any request (the child response
               opt-in is checked after the fetch) */
            if (pna_more_private(g_if.page_url, abs)) {
                char allowv[256];
                int has = 0;
                if (dom_get_attr(host, "allow", allowv,
                                 (int)sizeof allowv) >= 0) {
                    /* token scan: ; and , and space
                       separated, src-qualified forms
                       still carry the token */
                    const char *p = allowv;
                    while (*p) {
                        const char *t = p;
                        int n = 0;
                        while (*p && *p != ';' &&
                               *p != ',' && *p != ' ' &&
                               *p != '\t')
                            p++;
                        n = (int)(p - t);
                        if (n == 22) {
                            static const char tok[] =
                                "private-network-access";
                            int k, ok = 1;
                            for (k = 0; k < 22; k++)
                                if (if_lower(t[k]) != tok[k])
                                    ok = 0;
                            if (ok)
                                has = 1;
                        }
                        while (*p == ';' || *p == ',' ||
                               *p == ' ' || *p == '\t')
                            p++;
                    }
                }
                if (!has) {
                    char mbuf[640];
                    snprintf(mbuf, sizeof mbuf,
                             "PNA blocked iframe url=%s "
                             "(no allow token)", abs);
                    js_host_marker(mbuf);
                    fetch_failed = 1;
                    html = (char *)malloc(512);
                    if (html)
                        snprintf(html, 512,
                                 "<p>frame load failed</p>");
                    scopy(final_url, abs,
                          (int)sizeof final_url);
                    goto frame_done;
                }
            }
            if (!csp_allow_url(CSPD_FRAME, abs)) {
                fetch_failed = 1;
                html = (char *)malloc(512);
                if (html)
                    snprintf(html, 512,
                             "<p>frame load failed</p>");
                scopy(final_url, abs,
                      (int)sizeof final_url);
                goto frame_done;
            }
            /* COOPCOEP-S1: credentialless omits
               cookies on cross-origin frames */
            ui_ck_suppress_set(
                coop_credentialless() &&
                coop_url_cross_origin(abs));
            fm_arm(&nav_ctx);
            nav_armed = 1;
            rc = sw_host_net_fetch(
                abs, method ? method : "GET", 0, body, blen,
                body ? "application/x-www-form-urlencoded"
                     : 0,
                &status, hdrs, (int)sizeof hdrs, &hlen,
                &body_out, &out_len, final_url,
                (int)sizeof final_url);
            ui_ck_suppress_set(0);
            if (nav_armed) {
                if (fm_armed_ctx())
                    nav_ctx = *fm_armed_ctx();
                fm_disarm();
                nav_armed = 0;
            }
            /* CSP-S1: keep the child response headers
               for frame-ancestors + child policy */
            if (hlen > 0) {
                int hn = hlen < (int)sizeof child_hdrs - 1
                             ? hlen
                             : (int)sizeof child_hdrs - 1;
                memcpy(child_hdrs, hdrs, (size_t)hn);
                child_hdrs[hn] = 0;
                child_hlen = hn;
            }
            if (rc == 0 && status >= 200 && status < 400 &&
                body_out &&
                pna_more_private(g_if.page_url, abs) &&
                !pna_header_allow(child_hdrs,
                                  child_hlen)) {
                /* PNA-S1: allow token present but the
                   child document did not opt in with
                   Access-Control-Allow-Private-Network */
                char mbuf[640];
                snprintf(mbuf, sizeof mbuf,
                         "PNA blocked iframe url=%s "
                         "(no allow header)", abs);
                js_host_marker(mbuf);
                fetch_failed = 1;
                html = (char *)malloc(512);
                if (html)
                    snprintf(html, 512,
                             "<p>frame load failed</p>");
                if (!final_url[0])
                    scopy(final_url, abs,
                          (int)sizeof final_url);
            } else if (rc == 0 && status >= 200 &&
                       status < 400 && body_out &&
                !coop_frame_allow(
                    final_url[0] ? final_url : abs,
                    child_hdrs, child_hlen,
                    &F->isolated)) {
                /* COOPCOEP-S1: CORP / parent COEP
                   refused the embedding */
                fetch_failed = 1;
                html = (char *)malloc(512);
                if (html)
                    snprintf(html, 512,
                             "<p>frame load failed</p>");
                if (!final_url[0])
                    scopy(final_url, abs,
                          (int)sizeof final_url);
            } else if (rc == 0 && status >= 200 &&
                       status < 400 && body_out &&
                !csp_check_frame_ancestors(
                    child_hdrs, child_hlen,
                    final_url[0] ? final_url : abs,
                    g_if.page_origin)) {
                /* CSP-S1: frame-ancestors refused the
                   embedding - same presentation as a
                   failed load */
                fetch_failed = 1;
                html = (char *)malloc(512);
                if (html)
                    snprintf(html, 512,
                             "<p>frame load failed</p>");
                if (!final_url[0])
                    scopy(final_url, abs,
                          (int)sizeof final_url);
            } else if (rc != 0 || status < 200 ||
                       status >= 400 || !body_out) {
                fetch_failed = 1;
                html = (char *)malloc(512);
                if (html)
                    snprintf(html, 512,
                             "<p>frame load failed</p>");
                if (!final_url[0])
                    scopy(final_url, abs,
                          (int)sizeof final_url);
            } else {
                html = (char *)malloc((size_t)out_len + 1);
                if (html) {
                    memcpy(html, body_out, out_len);
                    html[out_len] = 0;
                }
            }
            free(body_out);
        }
    }
frame_done:
    scopy(F->url, final_url, (int)sizeof F->url);
    if (inherit_origin)
        F->isolated = coop_isolated();
    if (inherit_origin)
        scopy(F->origin, g_if.page_origin,
              (int)sizeof F->origin);
    else
        origin_of_url(F->url, F->origin,
                      (int)sizeof F->origin);
    if ((flags & FRAME_F_SANDBOXED) &&
        !(flags & FRAME_F_SAME_ORIGIN))
        scopy(F->origin, "null", (int)sizeof F->origin);
    /* PERMPOL-S1: the child's effective policy
       (parent delegation through allow /
       allowfullscreen, intersected with the child
       header policy) installs before its scripts */
    {
        static char allowv[512];
        int afs = dom_has_attr(host, "allowfullscreen");
        if (dom_get_attr(host, "allow", allowv,
                         (int)sizeof allowv) < 0)
            allowv[0] = 0;
        fm_frame_begin(idx, F->url, child_hdrs,
                       child_hlen, &nav_ctx);
        pp_frame_begin(
            idx,
            ((flags & FRAME_F_SANDBOXED) &&
             !(flags & FRAME_F_SAME_ORIGIN))
                ? "null" : F->url,
            allowv, afs, child_hdrs, child_hlen,
            inherit_origin);
    }
    dom_html_set(root, html ? html : "");
    free(html);
    F->loaded = 1;
    F->nav_pending = 0;
    process_subdocument(idx, child_hdrs, child_hlen);
    F->load_queued = 1;
    if (fetch_failed)
        F->error_queued = 1;
    marker2("load", F->url, F->origin);
    update_frames_props();
}

/* ---------- scan / tick / install ---------- */
static void frame_key(int host, char *out, int cap)
{
    char src[4096];
    if (dom_has_attr(host, "srcdoc")) {
        /* srcdoc wins; key on a cheap hash + length */
        char *buf = (char *)malloc(128 * 1024);
        unsigned h = 5381;
        int i, n = 0;
        if (buf) {
            dom_get_attr(host, "srcdoc", buf, 128 * 1024);
            n = (int)strlen(buf);
            for (i = 0; i < n; i++)
                h = h * 33 + (u8)buf[i];
            free(buf);
        }
        snprintf(out, cap, "srcdoc:%d:%u", n, h);
        return;
    }
    if (dom_get_attr(host, "src", src, (int)sizeof src) < 0)
        src[0] = 0;
    snprintf(out, cap, "src:%s", src);
}

/* RESIDUAL-S2: loading=lazy hold - the frame stays
   unloaded while its host is below the viewport */
static int frame_lazy_hold(int host, int idx)
{
    char lv[24];
    if (g_if.fr[idx].loaded ||
        g_if.fr[idx].nav_pending)
        return 0;
    if (dom_get_attr(host, "loading", lv,
                     (int)sizeof lv) < 0 ||
        !seq(lv, "lazy"))
        return 0;
    if (dom_node_below_viewport(host) != 1)
        return 0;
    if (!g_if.fr[idx].lazy_deferred) {
        g_if.fr[idx].lazy_deferred = 1;
        marker2("lazy-defer",
                g_if.fr[idx].last_key, "");
    }
    return 1;
}
static void scan_frames(void)
{
    int n, total = dom_node_count();
    for (n = 1; n < total; n++) {
        char tag[24], key[4096];
        int idx;
        if (dom_node_dead(n))
            continue;
        dom_tag_name(n, tag, (int)sizeof tag);
        if (!seq(tag, "iframe"))
            continue;
        if (!dom_is_connected(n))
            continue;
        if (frame_of_node(n) >= 0 && g_if.nfr >= IF_MAX)
            continue; /* nested beyond cap: stated */
        idx = ensure_frame(n);
        if (idx < 0)
            continue;
        frame_key(n, key, (int)sizeof key);
        if (frame_lazy_hold(n, idx))
            continue;
        if (g_if.fr[idx].lazy_deferred &&
            !g_if.fr[idx].loaded) {
            g_if.fr[idx].lazy_deferred = 0;
            marker2("lazy-load", key, "");
        }
        if (!g_if.fr[idx].loaded ||
            !seq(key, g_if.fr[idx].last_key)) {
            scopy(g_if.fr[idx].last_key, key,
                  (int)sizeof g_if.fr[idx].last_key);
            load_frame(idx, 0, "GET", 0, 0);
        }
    }
}

static void update_frames_props(void)
{
    JSContext *ctx = g_if.ctx;
    int i, j;
    if (!ctx)
        return;
    refresh_frame_links();
    /* RESIDUAL-S2: indices/named access/length are
       per containing document: the top window lists
       top-level frames only, each frame window lists
       its direct children */
    for (j = -1; j < g_if.nfr; j++) {
        JSValue owner = j < 0 ? g_if.glob
                              : g_if.fr[j].win;
        int count = 0;
        for (i = 0; i < g_if.nfr; i++) {
            struct frame_state *F = &g_if.fr[i];
            char nm[128];
            if (dom_node_dead(F->host) ||
                !dom_is_connected(F->host))
                continue;
            if (frame_parent_idx(i) != j)
                continue;
            JS_SetPropertyUint32(
                ctx, owner, (uint32_t)count,
                JS_DupValue(ctx, F->win));
            if (dom_get_attr(F->host, "name", nm,
                             (int)sizeof nm) >= 0 &&
                nm[0]) {
                /* named access lives on
                   WindowProperties in browsers: a
                   page var of the same name shadows
                   it, so never overwrite a value
                   that is not already this frame
                   window */
                JSValue cur = JS_GetPropertyStr(
                    ctx, owner, nm);
                int same =
                    JS_VALUE_GET_TAG(cur) ==
                        JS_VALUE_GET_TAG(F->win) &&
                    JS_VALUE_GET_PTR(cur) ==
                        JS_VALUE_GET_PTR(F->win);
                if (JS_IsUndefined(cur) || same)
                    JS_SetPropertyStr(
                        ctx, owner, nm,
                        JS_DupValue(ctx, F->win));
                JS_FreeValue(ctx, cur);
            }
            count++;
        }
        if (j < 0)
            JS_SetPropertyStr(ctx, owner, "length",
                              JS_NewInt32(ctx, count));
    }
}

static void dispatch_load_events(void)
{
    int i;
    for (i = 0; i < g_if.nfr; i++) {
        struct frame_state *F = &g_if.fr[i];
        if (!F->load_queued && !F->error_queued)
            continue;
        if (F->load_queued) {
            JSValue ev = JS_NewObject(g_if.ctx);
            JSValue onload;
            F->load_queued = 0;
            /* child DOMContentLoaded then load */
            JS_SetPropertyStr(g_if.ctx, ev, "type",
                              JS_NewString(
                                  g_if.ctx,
                                  "DOMContentLoaded"));
            JS_SetPropertyStr(g_if.ctx, ev, "target",
                              JS_DupValue(g_if.ctx,
                                          F->doc));
            dispatch_to_listeners(F->listeners,
                                  &F->nlisteners,
                                  "DOMContentLoaded", ev,
                                  F->win, i);
            if (F->root > 0)
                js_dom_event_named(F->root,
                                   "DOMContentLoaded");
            JS_SetPropertyStr(g_if.ctx, ev, "type",
                              JS_NewString(g_if.ctx,
                                           "load"));
            JS_SetPropertyStr(g_if.ctx, ev, "target",
                              JS_DupValue(g_if.ctx,
                                          F->win));
            dispatch_to_listeners(F->listeners,
                                  &F->nlisteners, "load",
                                  ev, F->win, i);
            onload = JS_GetPropertyStr(g_if.ctx, F->win,
                                       "onload");
            if (JS_IsFunction(g_if.ctx, onload)) {
                int saved = g_if.cur_frame;
                JSValue r;
                g_if.cur_frame = i;
                r = JS_Call(g_if.ctx, onload, F->win, 1,
                            &ev);
                if (JS_IsException(r)) {
                    JSValue e = JS_GetException(g_if.ctx);
                    JS_FreeValue(g_if.ctx, e);
                }
                JS_FreeValue(g_if.ctx, r);
                g_if.cur_frame = saved;
            }
            JS_FreeValue(g_if.ctx, onload);
            JS_FreeValue(g_if.ctx, ev);
            /* host element load event + onload property */
            js_dom_event_named(F->host, "load");
            {
                JSValue el = js_el_wrap_node(F->host);
                JSValue h = JS_GetPropertyStr(g_if.ctx,
                                              el, "onload");
                if (JS_IsFunction(g_if.ctx, h)) {
                    JSValue ev2 = JS_NewObject(g_if.ctx);
                    JSValue r;
                    JS_SetPropertyStr(
                        g_if.ctx, ev2, "type",
                        JS_NewString(g_if.ctx, "load"));
                    JS_SetPropertyStr(
                        g_if.ctx, ev2, "target",
                        JS_DupValue(g_if.ctx, el));
                    r = JS_Call(g_if.ctx, h, el, 1, &ev2);
                    if (JS_IsException(r)) {
                        JSValue e =
                            JS_GetException(g_if.ctx);
                        JS_FreeValue(g_if.ctx, e);
                    }
                    JS_FreeValue(g_if.ctx, r);
                    JS_FreeValue(g_if.ctx, ev2);
                }
                JS_FreeValue(g_if.ctx, h);
                JS_FreeValue(g_if.ctx, el);
            }
        }
        if (F->error_queued) {
            F->error_queued = 0;
            js_dom_event_named(F->host, "error");
        }
    }
}

/* top-level window message listeners are intercepted
   here; every other type forwards to the chain below */
static JSValue glob_add_listener(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    const char *type;
    (void)t;
    if (argc < 2)
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_UNDEFINED;
    if (seq(type, "message"))
        listener_add(g_if.plisteners, &g_if.nplisteners,
                     type, argv[1],
                     opts_once(ctx, argc, argv, 2));
    else if (JS_IsFunction(ctx, g_if.prev_add)) {
        JSValue args[3];
        JSValue r;
        int na = argc > 3 ? 3 : argc;
        int i;
        for (i = 0; i < na; i++)
            args[i] = argv[i];
        r = JS_Call(ctx, g_if.prev_add, g_if.glob, na,
                    args);
        JS_FreeValue(ctx, r);
    }
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static JSValue glob_remove_listener(JSContext *ctx,
                                    JSValueConst t,
                                    int argc,
                                    JSValueConst *argv)
{
    const char *type;
    (void)t;
    if (argc < 2)
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_UNDEFINED;
    if (seq(type, "message"))
        listener_remove(g_if.plisteners,
                        &g_if.nplisteners, type, argv[1]);
    else if (JS_IsFunction(ctx, g_if.prev_remove)) {
        JSValue args[3];
        JSValue r;
        int na = argc > 3 ? 3 : argc;
        int i;
        for (i = 0; i < na; i++)
            args[i] = argv[i];
        r = JS_Call(ctx, g_if.prev_remove, g_if.glob, na,
                    args);
        JS_FreeValue(ctx, r);
    }
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
void iframe_install(JSContext *ctx, JSRuntime *rt,
                    JSValue glob, const char *url)
{
    int n, total;
    (void)rt;
    memset(&g_if, 0, sizeof g_if);
    g_if.ctx = ctx;
    g_if.glob = JS_DupValue(ctx, glob);
    g_if.cur_frame = -1;
    scopy(g_if.page_url, url ? url : "",
          (int)sizeof g_if.page_url);
    origin_of_url(g_if.page_url, g_if.page_origin,
                  (int)sizeof g_if.page_origin);
    g_if.prev_add = JS_GetPropertyStr(ctx, glob,
                                      "addEventListener");
    g_if.prev_remove = JS_GetPropertyStr(
        ctx, glob, "removeEventListener");
    set_prop(ctx, glob, "addEventListener",
             JS_NewCFunction(ctx, glob_add_listener,
                             "addEventListener", 2));
    set_prop(ctx, glob, "removeEventListener",
             JS_NewCFunction(ctx, glob_remove_listener,
                             "removeEventListener", 2));
    set_prop(ctx, glob, "window", JS_DupValue(ctx, glob));
    set_prop(ctx, glob, "self", JS_DupValue(ctx, glob));
    set_prop(ctx, glob, "parent", JS_DupValue(ctx, glob));
    set_prop(ctx, glob, "top", JS_DupValue(ctx, glob));
    set_prop(ctx, glob, "frames", JS_DupValue(ctx, glob));
    set_prop(ctx, glob, "frameElement", JS_NULL);
    set_prop(ctx, glob, "opener", JS_NULL);
    set_prop(ctx, glob, "closed", JS_FALSE);
    set_prop(ctx, glob, "postMessage",
             JS_NewCFunction(ctx, glob_post_message,
                             "postMessage", 1));
    set_prop(ctx, glob, "length", JS_NewInt32(ctx, 0));
    /* ensure frame objects for static iframes so
       frames[i] / frames[name] / length are live for
       the parent script; loading itself is deferred
       to first access (JS stack) or the tick scan,
       never run on the UI stack here */
    total = dom_node_count();
    for (n = 1; n < total; n++) {
        char tag[24];
        if (dom_node_dead(n))
            continue;
        dom_tag_name(n, tag, (int)sizeof tag);
        if (seq(tag, "iframe") && dom_is_connected(n))
            ensure_frame(n);
    }
    update_frames_props();
}
static void iframe_tick_body(void *arg)
{
    int i;
    (void)arg;
    if (!g_if.ctx || g_if.ticking)
        return;
    g_if.ticking = 1;
    scan_frames();
    for (i = 0; i < IF_MAX; i++) {
        struct frame_state *F = &g_if.fr[i];
        if (i < g_if.nfr && F->nav_pending) {
            char url[4096], method[8], body[2048];
            int blen = F->pblen;
            scopy(url, F->pending_url, (int)sizeof url);
            scopy(method, F->pending_method,
                  (int)sizeof method);
            memcpy(body, F->pbody, blen);
            body[blen] = 0;
            F->nav_pending = 0;
            load_frame(i, url, method, body, blen);
            /* the host src attribute follows frame
               navigations (stated: attribute reflects) */
            if (F->host >= 0 && F->url[0] &&
                strncmp(F->url, "about:", 6) != 0)
                dom_set_attr(F->host, "src", F->url);
        }
    }
    dispatch_load_events();
    dispatch_messages();
    update_frames_props();
    g_if.ticking = 0;
}
void iframe_tick(void)
{
    if (!g_if.ctx)
        return;
    if (js_on_js_stack())
        iframe_tick_body(0);
    else
        js_burst_call(iframe_tick_body, 0);
}
void iframe_end_page(void)
{
    int i;
    if (g_if.ctx) {
        for (i = 0; i < g_if.nfr; i++) {
            struct frame_state *F = &g_if.fr[i];
            listeners_clear(F->listeners, &F->nlisteners);
            JS_FreeValue(g_if.ctx, F->win);
            JS_FreeValue(g_if.ctx, F->doc);
            JS_FreeValue(g_if.ctx, F->parent_proxy);
            JS_FreeValue(g_if.ctx, F->loc);
            JS_FreeValue(g_if.ctx, F->parent_loc);
        }
        listeners_clear(g_if.plisteners,
                        &g_if.nplisteners);
        for (i = 0; i < g_if.qn; i++) {
            JS_FreeValue(g_if.ctx, g_if.q[i].data);
            JS_FreeValue(g_if.ctx, g_if.q[i].ports);
        }
        JS_FreeValue(g_if.ctx, g_if.glob);
        JS_FreeValue(g_if.ctx, g_if.prev_add);
        JS_FreeValue(g_if.ctx, g_if.prev_remove);
    }
    memset(&g_if, 0, sizeof g_if);
    g_if.cur_frame = -1;
}
void *iframe_live_table(int *size)
{
    *size = (int)sizeof g_if;
    return &g_if;
}

/* ui.c link/form routing lands here: queue the frame
   navigation for the next tick */
int iframe_navigate_host_fm(int host, const char *url,
                            const char *method,
                            const char *body, int blen,
                            const char *initiator,
                            int policy,
                            const char *origin)
{
    int idx;
    if (!g_if.ctx)
        return 0;
    idx = ensure_frame(host);
    if (idx < 0)
        return 0;
    scopy(g_if.fr[idx].pending_url, url ? url : "",
          (int)sizeof g_if.fr[idx].pending_url);
    scopy(g_if.fr[idx].pending_method,
          method ? method : "GET", 8);
    if (body && blen > 0) {
        if (blen > (int)sizeof g_if.fr[idx].pbody)
            blen = (int)sizeof g_if.fr[idx].pbody;
        memcpy(g_if.fr[idx].pbody, body, blen);
        g_if.fr[idx].pblen = blen;
    } else
        g_if.fr[idx].pblen = 0;
    if (initiator && initiator[0]) {
        scopy(g_if.fr[idx].fm_init, initiator,
              (int)sizeof g_if.fr[idx].fm_init);
        g_if.fr[idx].fm_pol = policy;
        /* ORIGIN-S2: source effective origin rides
           along for the form POST Origin header */
        scopy(g_if.fr[idx].fm_origin,
              origin ? origin : "",
              (int)sizeof g_if.fr[idx].fm_origin);
        g_if.fr[idx].fm_pending = 1;
    } else
        g_if.fr[idx].fm_pending = 0;
    g_if.fr[idx].nav_pending = 1;
    marker2("navigate", url, method);
    return 1;
}
int iframe_navigate_host(int host, const char *url,
                         const char *method,
                         const char *body, int blen)
{
    return iframe_navigate_host_fm(host, url, method,
                                   body, blen, 0, 0, 0);
}

/* jsrun dispatch hook: element handlers inside a frame
   run as that frame's script for access checks */
static int g_dispatch_saved = -1;
void iframe_dispatch_enter(int node)
{
    int host = node > 0 ? frame_of_node(node) : -1;
    g_dispatch_saved = g_if.cur_frame;
    if (host >= 0) {
        int idx = find_frame_by_host(host);
        if (idx >= 0)
            g_if.cur_frame = idx;
    }
}
void iframe_dispatch_exit(void)
{
    g_if.cur_frame = g_dispatch_saved;
}

/* ---------- element-facing API (jsrun.c) ---------- */
/* PERMPOL-S1: element policy face needs the frame
   loaded (policy installs in load_frame), same
   first-access load as contentWindow */
int iframe_ensure_loaded(int host)
{
    int idx = ensure_frame(host);
    if (idx < 0)
        return -1;
    if (!g_if.fr[idx].loaded &&
        dom_is_connected(host) &&
        !frame_lazy_hold(host, idx)) {
        frame_key(host, g_if.fr[idx].last_key,
                  (int)sizeof g_if.fr[idx].last_key);
        load_frame(idx, 0, "GET", 0, 0);
    }
    return idx;
}
JSValue iframe_content_window(JSContext *ctx, int host)
{
    int idx = ensure_frame(host);
    if (idx < 0)
        return JS_NULL;
    if (!g_if.fr[idx].loaded &&
        dom_is_connected(host) &&
        !frame_lazy_hold(host, idx)) {
        frame_key(host, g_if.fr[idx].last_key,
                  (int)sizeof g_if.fr[idx].last_key);
        load_frame(idx, 0, "GET", 0, 0);
    }
    return JS_DupValue(ctx, g_if.fr[idx].win);
}
JSValue iframe_content_document(JSContext *ctx, int host)
{
    int idx = ensure_frame(host);
    if (idx < 0)
        return JS_NULL;
    if (!g_if.fr[idx].loaded &&
        dom_is_connected(host) &&
        !frame_lazy_hold(host, idx)) {
        frame_key(host, g_if.fr[idx].last_key,
                  (int)sizeof g_if.fr[idx].last_key);
        load_frame(idx, 0, "GET", 0, 0);
    }
    if (!can_access_frame(idx))
        return JS_NULL;
    return JS_DupValue(ctx, g_if.fr[idx].doc);
}
void iframe_src_changed(int host)
{
    int idx = find_frame_by_host(host);
    if (idx >= 0)
        g_if.fr[idx].last_key[0] = 0; /* rescan reloads */
}

/* sandbox DOMTokenList-shaped reflection */
static JSValue sandbox_list_value(JSContext *ctx, int host);
static JSValue sb_contains(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv,
                           int magic)
{
    char buf[512];
    const char *tok;
    int hit = 0;
    (void)t;
    if (argc < 1)
        return JS_FALSE;
    tok = JS_ToCString(ctx, argv[0]);
    if (tok &&
        dom_get_attr(magic, "sandbox", buf,
                     (int)sizeof buf) >= 0) {
        const char *p = buf;
        while (*p && !hit) {
            char one[64];
            int ti = 0;
            while (*p && if_isspace((u8)*p))
                p++;
            while (*p && !if_isspace((u8)*p) &&
                   ti < (int)sizeof one - 1)
                one[ti++] = *p++;
            one[ti] = 0;
            if (seq(one, tok))
                hit = 1;
        }
    }
    JS_FreeCString(ctx, tok);
    return hit ? JS_TRUE : JS_FALSE;
}
static void sb_rewrite(JSContext *ctx, int host,
                       const char *tok, int add)
{
    char buf[512], out[512];
    const char *p;
    int present = 0;
    (void)ctx;
    out[0] = 0;
    if (dom_get_attr(host, "sandbox", buf,
                     (int)sizeof buf) < 0)
        buf[0] = 0;
    p = buf;
    while (*p) {
        char one[64];
        int ti = 0;
        while (*p && if_isspace((u8)*p))
            p++;
        while (*p && !if_isspace((u8)*p) &&
               ti < (int)sizeof one - 1)
            one[ti++] = *p++;
        one[ti] = 0;
        if (!one[0])
            continue;
        if (seq(one, tok)) {
            present = 1;
            if (!add)
                continue;
        }
        {
            int cur = (int)strlen(out);
            if (cur && cur < (int)sizeof out - 1) {
                out[cur++] = ' ';
                out[cur] = 0;
            }
            scopy(out + cur, one, (int)sizeof out - cur);
        }
    }
    if (add && !present) {
        {
            int cur = (int)strlen(out);
            if (cur && cur < (int)sizeof out - 1) {
                out[cur++] = ' ';
                out[cur] = 0;
            }
            scopy(out + cur, tok, (int)sizeof out - cur);
        }
    }
    dom_set_attr(host, "sandbox", out);
    /* flags re-derive on next load; refresh now too */
    frame_set_flags(host, sandbox_flags(host));
}
static JSValue sb_add(JSContext *ctx, JSValueConst t,
                      int argc, JSValueConst *argv,
                      int magic)
{
    int i;
    (void)t;
    for (i = 0; i < argc; i++) {
        const char *tok = JS_ToCString(ctx, argv[i]);
        if (tok)
            sb_rewrite(ctx, magic, tok, 1);
        JS_FreeCString(ctx, tok);
    }
    return JS_UNDEFINED;
}
static JSValue sb_remove(JSContext *ctx, JSValueConst t,
                         int argc, JSValueConst *argv,
                         int magic)
{
    int i;
    (void)t;
    for (i = 0; i < argc; i++) {
        const char *tok = JS_ToCString(ctx, argv[i]);
        if (tok)
            sb_rewrite(ctx, magic, tok, 0);
        JS_FreeCString(ctx, tok);
    }
    return JS_UNDEFINED;
}
static JSValue sb_toggle(JSContext *ctx, JSValueConst t,
                         int argc, JSValueConst *argv,
                         int magic)
{
    JSValue has;
    (void)t;
    if (argc < 1)
        return JS_FALSE;
    has = sb_contains(ctx, t, 1, argv, magic);
    if (JS_ToBool(ctx, has)) {
        sb_remove(ctx, t, 1, argv, magic);
        return JS_FALSE;
    }
    sb_add(ctx, t, 1, argv, magic);
    return JS_TRUE;
}
static JSValue sb_value_get(JSContext *ctx, JSValueConst t,
                            int magic)
{
    char buf[512];
    (void)t;
    if (dom_get_attr(magic, "sandbox", buf,
                     (int)sizeof buf) < 0)
        buf[0] = 0;
    return JS_NewString(ctx, buf);
}
static JSValue sb_value_set(JSContext *ctx, JSValueConst t,
                            JSValueConst v, int magic)
{
    const char *s = JS_ToCString(ctx, v);
    (void)t;
    if (s) {
        dom_set_attr(magic, "sandbox", s);
        frame_set_flags(magic, sandbox_flags(magic));
    }
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
static JSValue sb_length_get(JSContext *ctx, JSValueConst t,
                             int magic)
{
    char buf[512];
    const char *p;
    int n = 0;
    (void)t;
    if (dom_get_attr(magic, "sandbox", buf,
                     (int)sizeof buf) < 0)
        return JS_NewInt32(ctx, 0);
    p = buf;
    while (*p) {
        while (*p && if_isspace((u8)*p))
            p++;
        if (!*p)
            break;
        n++;
        while (*p && !if_isspace((u8)*p))
            p++;
    }
    return JS_NewInt32(ctx, n);
}
static JSValue sandbox_list_value(JSContext *ctx, int host)
{
    JSValue o = JS_NewObject(ctx);
    def_fn(ctx, o, "contains", 1, sb_contains, host);
    def_fn(ctx, o, "add", 1, sb_add, host);
    def_fn(ctx, o, "remove", 1, sb_remove, host);
    def_fn(ctx, o, "toggle", 1, sb_toggle, host);
    def_getset(ctx, o, "value", sb_value_get, sb_value_set, host);
    def_getset(ctx, o, "length", sb_length_get, 0, host);
    return o;
}
JSValue iframe_sandbox_list(JSContext *ctx, int host)
{
    return sandbox_list_value(ctx, host);
}
