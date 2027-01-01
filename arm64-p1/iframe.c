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
 *    location.href set + read - the read is a stated
 *    deviation), everything else throws a
 *    SecurityError-shaped error.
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
 * Stated limits: no internal frame scrolling or
 * clipping - the subdocument flows in the page scroll
 * (height is a min-height in effect); child styles
 * leak into the page and page styles into the child
 * (no style isolation); script elements are removed
 * from the subdocument after execution; nested frames
 * load but their parent/top point at the top window;
 * child timers/fetch/storage are the page realm's
 * (localStorage is the page origin's); document.body
 * and documentElement are the frame root wrapper,
 * head is null; child document.write appends by
 * innerHTML concatenation; child cookie store is
 * per-frame and not shared with the network jar;
 * child timer callbacks run without frame context for
 * access checks (element handlers and message/load
 * listeners have it); loading=lazy is accepted but
 * loads eagerly;
 * referrerpolicy reflects only; allow carries the
 * PNA-S1 private-network-access token (a more-
 * private frame needs it plus the child response
 * opt-in); javascript: URLs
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
    char url[512];
    char origin[320];
    char title[160];
    char last_key[512]; /* src value + srcdoc hash */
    char pending_url[512];
    char pending_method[8];
    /* FETCHMETA-S1: pending navigation metadata
       (link/form routed into this frame) */
    char fm_init[512];
    int fm_pol;
    int fm_pending;
    char pbody[2048];
    int pblen;
    char cookie[512];
    JSValue win, doc, parent_proxy, loc;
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
    const char *p = url ? strstr(url, "://") : 0;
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
    if (g_if.cur_frame >= 0)
        return origin_same(
            g_if.fr[g_if.cur_frame].origin,
            g_if.fr[idx].origin);
    return origin_same(g_if.page_origin,
                       g_if.fr[idx].origin);
}
/* may frame idx's script touch the parent document? */
static int frame_can_access_parent(int idx)
{
    if (g_if.cur_frame < 0)
        return 1; /* parent script itself */
    return origin_same(g_if.fr[idx].origin,
                       g_if.page_origin);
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
    recv_origin = to < 0 ? g_if.page_origin
                         : g_if.fr[to].origin;
    send_origin = from < 0 ? g_if.page_origin
                           : g_if.fr[from].origin;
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
int iframe_cur_frame(void)
{
    return g_if.cur_frame;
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
    return queue_message(ctx, -1, magic, argc, argv);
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
    if (!frame_can_access_parent(magic))
        return sec_error(ctx,
                         "Blocked a frame with origin "
                         "from accessing a cross-origin "
                         "frame.");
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
    (void)t; (void)magic;
    return JS_GetPropertyStr(ctx, g_if.glob, "location");
}
static JSValue win_frame_element_get(JSContext *ctx,
                                     JSValueConst t,
                                     int magic)
{
    (void)t;
    if (g_if.cur_frame == magic) {
        /* inside the child: null when cross-origin
           with the parent, the element otherwise */
        if (!origin_same(g_if.fr[magic].origin,
                         g_if.page_origin))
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
    (void)t; (void)magic;
    return JS_NewInt32(ctx, 0); /* nested frames: stated */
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
    /* stated: the subdocument flows in the page scroll,
       so this only records the position */
    g_if.fr[magic].scroll_x = x;
    g_if.fr[magic].scroll_y = y;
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
    if (part == 8)
        return JS_NewString(ctx, g_if.fr[idx].origin);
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
    (void)t;
    if (argc < 1)
        return JS_UNDEFINED;
    return win_location_set(ctx, t, argv[0], magic);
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
    loc_part(g_if.fr[magic].url, "hostname", buf,
             (int)sizeof buf);
    return JS_NewString(ctx, buf);
}
static JSValue doc_cookie_get(JSContext *ctx,
                              JSValueConst t, int magic)
{
    (void)t;
    return JS_NewString(ctx, g_if.fr[magic].cookie);
}
static JSValue doc_cookie_set(JSContext *ctx,
                              JSValueConst t,
                              JSValueConst v, int magic)
{
    /* stated subset: per-frame store, first pair only,
       attributes ignored, not shared with the network
       cookie jar */
    const char *s = JS_ToCString(ctx, v);
    char pair[256], name[96];
    const char *semi, *eq;
    int plen;
    (void)t;
    if (!s)
        return JS_UNDEFINED;
    semi = strchr(s, ';');
    plen = semi ? (int)(semi - s) : (int)strlen(s);
    if (plen >= (int)sizeof pair)
        plen = (int)sizeof pair - 1;
    memcpy(pair, s, plen);
    pair[plen] = 0;
    eq = strchr(pair, '=');
    if (eq) {
        int nl = (int)(eq - pair);
        char *store = g_if.fr[magic].cookie;
        if (nl >= (int)sizeof name)
            nl = (int)sizeof name - 1;
        memcpy(name, pair, nl);
        name[nl] = 0;
        /* drop an existing pair with this name */
        {
            char out[512];
            const char *p = store;
            out[0] = 0;
            while (*p) {
                const char *e = strstr(p, "; ");
                int len = e ? (int)(e - p)
                            : (int)strlen(p);
                int keep = !(len > nl && p[nl] == '=' &&
                             strncmp(p, name, nl) == 0);
                if (keep) {
                    int cur = (int)strlen(out);
                    if (cur && cur < (int)sizeof out - 2) {
                        out[cur++] = ';';
                        out[cur++] = ' ';
                        out[cur] = 0;
                    }
                    if (cur + len < (int)sizeof out) {
                        memcpy(out + cur, p, len);
                        out[cur + len] = 0;
                    }
                }
                if (!e)
                    break;
                p = e + 2;
            }
            scopy(store, out, 512);
        }
        {
            int cur = (int)strlen(store);
            if (cur && cur < 510) {
                store[cur++] = ';';
                store[cur++] = ' ';
                store[cur] = 0;
            }
            scopy(store + cur, pair, 512 - cur);
        }
    }
    JS_FreeCString(ctx, s);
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
    "localStorage", "sessionStorage", "structuredClone",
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
static void build_frame_objects(int idx)
{
    JSContext *ctx = g_if.ctx;
    struct frame_state *F = &g_if.fr[idx];
    JSValue win = JS_NewObject(ctx);
    JSValue doc = JS_NewObject(ctx);
    JSValue loc = JS_NewObject(ctx);
    JSValue par = JS_NewObject(ctx);
    int i;
    F->win = win;
    F->doc = doc;
    F->loc = loc;
    F->parent_proxy = par;

    /* location */
    for (i = 0; i < 9; i++)
        def_getset(ctx, loc, loc_whats[i], loc_get,
                   i == 0 ? loc_href_set : 0,
                   idx * 16 + i);
    {
        def_fn(ctx, loc, "assign", 1, loc_assign, idx);
        def_fn(ctx, loc, "replace", 1, loc_assign, idx);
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
        def_fn(ctx, win, "scrollBy", 2, win_scroll_to, idx);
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

    /* parent proxy (what the child sees as parent/top) */
    {
        def_getset(ctx, par, "document", parent_document_get, 0, idx);
        def_getset(ctx, par, "location", parent_location_get, 0, idx);
        def_getset(ctx, par, "length", win_length_get, 0, idx);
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
        def_getset(ctx, doc, "domain", doc_domain_get, 0, idx);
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
        JS_UNDEFINED;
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
        "confirm,prompt,open){\n";
    size_t cap = strlen(prefix) + strlen(code) + 8;
    char *src = (char *)malloc(cap);
    JSValue fn, r, args[16];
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
    args[2] = JS_DupValue(ctx, F->parent_proxy);
    args[3] = JS_DupValue(ctx, F->parent_proxy);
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
    args[9] = origin_same(F->origin, g_if.page_origin)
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
    saved = g_if.cur_frame;
    g_if.cur_frame = idx;
    r = JS_Call(ctx, fn, F->win, 16, args);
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
    for (i = 0; i < 16; i++)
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
    char final_url[512];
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
        F->fm_pending = 0;
    } else if (url_override && F->loaded) {
        fm_ctx_init(&nav_ctx, F->url,
                    fm_frame_policy(idx),
                    "nested-navigate", "iframe", 0);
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
    }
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
        char src[512], abs[512];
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
    char src[400];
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

static void scan_frames(void)
{
    int n, total = dom_node_count();
    for (n = 1; n < total; n++) {
        char tag[24], key[512];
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
    int i, count = 0;
    if (!ctx)
        return;
    for (i = 0; i < g_if.nfr; i++) {
        struct frame_state *F = &g_if.fr[i];
        char nm[128];
        if (dom_node_dead(F->host) ||
            !dom_is_connected(F->host))
            continue;
        JS_SetPropertyUint32(ctx, g_if.glob,
                             (uint32_t)count,
                             JS_DupValue(ctx, F->win));
        if (dom_get_attr(F->host, "name", nm,
                         (int)sizeof nm) >= 0 && nm[0]) {
            /* named access lives on WindowProperties in
               browsers: a page var of the same name
               shadows it, so never overwrite a value
               that is not already this frame window */
            JSValue cur = JS_GetPropertyStr(ctx,
                                            g_if.glob, nm);
            int same = JS_VALUE_GET_TAG(cur) ==
                           JS_VALUE_GET_TAG(F->win) &&
                       JS_VALUE_GET_PTR(cur) ==
                           JS_VALUE_GET_PTR(F->win);
            if (JS_IsUndefined(cur) || same)
                JS_SetPropertyStr(ctx, g_if.glob, nm,
                                  JS_DupValue(ctx,
                                              F->win));
            JS_FreeValue(ctx, cur);
        }
        count++;
    }
    JS_SetPropertyStr(ctx, g_if.glob, "length",
                      JS_NewInt32(ctx, count));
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
            char url[512], method[8], body[2048];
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
                            int policy)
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
                                   body, blen, 0, 0);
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
    if (!g_if.fr[idx].loaded && dom_is_connected(host)) {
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
    if (!g_if.fr[idx].loaded && dom_is_connected(host)) {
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
    if (!g_if.fr[idx].loaded && dom_is_connected(host)) {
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
