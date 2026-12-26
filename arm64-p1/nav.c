/* nav.c - NAV-S1: Navigation API + View Transitions
 * subset.
 *
 * Compiled in the BUILD_UI float group (QuickJS cluster).
 *
 * Scope (stated, honest boundaries):
 *  - window.navigation: navigate/reload/traverseTo/back/
 *    forward returning {committed, finished} promises,
 *    entries()/currentEntry/canGoBack/canGoForward/
 *    transition/activation, navigate/currententrychange/
 *    navigatesuccess/navigateerror events (addEventListener
 *    + on*), updateCurrentEntry({state}).
 *  - NavigateEvent: navigationType (push/replace/reload/
 *    traverse), destination {url,key,id,index,
 *    sameDocument,getState()}, canIntercept,
 *    userInitiated, hashChange, info, signal (plain-object
 *    subset: aborted flag + no-op listener surface, stated),
 *    formData/downloadRequest/sourceElement always null
 *    (form/download navigations are not offered to the
 *    event, stated), intercept({handler, focusReset,
 *    scroll}) and preventDefault().
 *  - history: length/state/scrollRestoration/pushState/
 *    replaceState/back/forward/go.  pushState/replaceState
 *    are same-origin only (SecurityError otherwise) and
 *    fire currententrychange, never navigate/popstate.
 *  - Same-document navigations (intercepted navigate(),
 *    hash-only, traverse to a same-document entry,
 *    pushState) commit in-page: entry stack, address bar
 *    and location.href all move, popstate fires on
 *    traversal, hashchange when the fragment changes.
 *    The entry stack mirrors the browser session stack
 *    (ui.c g_web_hist, cap 10, same truncation/shift
 *    rules), so the toolbar back/forward buttons and
 *    canGoBack/canGoForward agree; toolbar traversal to
 *    a same-document entry is offered to the page as a
 *    traverse navigate event instead of reloading.
 *  - Cross-document navigations (navigate() to another
 *    document without intercept, traverse to a
 *    cross-document entry, reload) fire navigate with
 *    canIntercept=false where the page can still cancel
 *    with preventDefault(); otherwise the host performs
 *    the load and this page's context dies with it, so
 *    committed/finished never settle here (stated).
 *    Link clicks are offered to the navigate event
 *    (userInitiated=true); location.href assignment and
 *    form submission are not (stated).
 *  - Entry state is JSON-cloned when JSON-serializable
 *    (otherwise the same object is kept, stated); state
 *    of entries created by earlier documents is null and
 *    entry keys are re-minted per document (stated: keys
 *    are stable within a document, not across loads).
 *  - document.startViewTransition(updateCallback |
 *    {update, types}): the host snapshots the page area,
 *    the update callback runs on the next tick, then the
 *    new frame cross-fades over the old for ~300 ms
 *    (root snapshot only: view-transition-name elements
 *    are captured as part of the root, no separate morph,
 *    duplicate names do not abort - stated subset).
 *    ready/updateCallbackDone/finished promises,
 *    skipTransition() (ready rejects AbortError, the
 *    update still runs, finished resolves after it),
 *    types as a Set-like object, and
 *    document.activeViewTransition.  Pseudo-element CSS
 *    (::view-transition-old(root) etc.) is parsed and
 *    ignored by the cascade; the UA cross-fade is the
 *    only animation (stated).  Cross-document view
 *    transitions (@view-transition) are not done.
 *
 * All per-page state lives in g_nav, which joins the
 * TAB-S2 live-page blob via nav_live_table.  Event and
 * promise delivery runs on the JS stack (js_burst_call
 * from nav_tick, or directly inside a script burst for
 * navigate/link dispatch), never re-entering QuickJS
 * from host code.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "quickjs.h"

typedef unsigned long long u64;
extern u64 js_host_millis(void);
extern void js_host_marker(const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);
extern int js_on_js_stack(void);

/* host bridge (ui.c) */
extern int nav_host_hist_count(void);
extern int nav_host_hist_index(void);
extern int nav_host_hist_url(int i, char *buf, int cap);
extern int nav_host_hist_samedoc(int i);
extern void nav_host_hist_set(int i, const char *url,
                              int samedoc);
extern void nav_host_hist_push(const char *url,
                               int samedoc);
extern void nav_host_hist_set_index(int i);
extern void nav_host_set_current_url(const char *url);
extern unsigned nav_host_next_seq(void);
extern void nav_host_vt_capture_old(void);
extern void nav_host_vt_capture_new(void);
extern int nav_host_vt_blend(int permille);
extern void nav_host_vt_finish(void);

#define NAV_MAX_ENT 10
#define NAV_URL_MAX 512
#define NAV_MAX_LISTEN 16
#define NAV_VT_MS 300

struct nav_promise {
    JSValue prom, res, rej;
    int settled;
};
struct nav_entry {
    char url[NAV_URL_MAX];
    char key[24];
    char id[24];
    int same_document;
    int disposed;
    JSValue state;
    JSValue obj;
    JSValue dispose_fn[2];
    int ndispose;
};
struct nav_listener {
    char type[24];
    JSValue fn;
};
struct nav_ongoing {
    int active;
    int committed_done;
    struct nav_promise committed, finished;
    JSValue transition_obj;
    JSValue signal_obj;
    char nav_type[12];
    int from_idx, to_idx;
};
struct nav_vt {
    int active;
    int phase; /* 0 await update, 1 await update promise,
                  2 animating, 3 done */
    int skipped;
    u64 anim_start;
    JSValue obj;
    JSValue update_fn;
    struct nav_promise ready, finished, update_done;
};
struct nav_state {
    JSContext *ctx;
    char url[NAV_URL_MAX];
    struct nav_entry ent[NAV_MAX_ENT];
    int n, cur;
    JSValue nav_obj;
    JSValue hist_obj;
    JSValue glob;
    struct nav_listener listen[NAV_MAX_LISTEN];
    int nlisten;
    struct nav_listener win_listen[NAV_MAX_LISTEN];
    int nwin_listen;
    JSValue prev_add, prev_remove;
    char scroll_restoration[8];
    /* pending cross-document host navigation:
       1 navigate-push, 2 replace-load, 3 traverse-load,
       4 reload */
    int pend_action;
    char pend_url[NAV_URL_MAX];
    int pend_index;
    struct nav_ongoing ongoing;
    struct nav_vt vt;
    /* toolbar traversal offered to the page */
    int pend_traverse; /* entry index or -1 */
};
static struct nav_state g_nav;
static JSClassID nav_class_id;     /* navigation/history */
static JSClassID nav_ent_class_id; /* history entry */
static JSClassID nav_vt_class_id;  /* view transition */

static void nav_marker(const char *what)
{
    char buf[160];
    snprintf(buf, sizeof buf, "NAV %s", what);
    js_host_marker(buf);
}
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
static JSValue nav_dom_error(JSContext *ctx,
                             const char *name,
                             const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return e;
}

/* ---------- promises ---------- */
static void nav_promise_init(JSContext *ctx,
                             struct nav_promise *p)
{
    JSValue resolving[2];
    p->prom = JS_NewPromiseCapability(ctx, resolving);
    p->res = resolving[0];
    p->rej = resolving[1];
    p->settled = 0;
}
static void nav_promise_settle(JSContext *ctx,
                               struct nav_promise *p,
                               JSValue val, int reject)
{
    JSValue fn, r;
    if (p->settled || JS_IsUndefined(p->prom)) {
        JS_FreeValue(ctx, val);
        return;
    }
    p->settled = 1;
    fn = reject ? p->rej : p->res;
    r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &val);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, val);
    JS_FreeValue(ctx, p->res);
    JS_FreeValue(ctx, p->rej);
    p->res = JS_UNDEFINED;
    p->rej = JS_UNDEFINED;
}
static void nav_promise_free(JSContext *ctx,
                             struct nav_promise *p)
{
    if (!JS_IsUndefined(p->prom))
        JS_FreeValue(ctx, p->prom);
    if (!p->settled) {
        if (!JS_IsUndefined(p->res))
            JS_FreeValue(ctx, p->res);
        if (!JS_IsUndefined(p->rej))
            JS_FreeValue(ctx, p->rej);
    }
    p->prom = JS_UNDEFINED;
    p->res = JS_UNDEFINED;
    p->rej = JS_UNDEFINED;
    p->settled = 1;
}
static JSValue nav_result_obj(JSContext *ctx,
                              struct nav_ongoing *o)
{
    JSValue r = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, r, "committed",
                      JS_DupValue(ctx, o->committed.prom));
    JS_SetPropertyStr(ctx, r, "finished",
                      JS_DupValue(ctx, o->finished.prom));
    return r;
}
static JSValue nav_rejected_result(JSContext *ctx,
                                   const char *name,
                                   const char *msg)
{
    struct nav_ongoing o;
    JSValue r;
    memset(&o, 0, sizeof o);
    nav_promise_init(ctx, &o.committed);
    nav_promise_init(ctx, &o.finished);
    nav_promise_settle(ctx, &o.committed,
                       nav_dom_error(ctx, name, msg), 1);
    nav_promise_settle(ctx, &o.finished,
                       nav_dom_error(ctx, name, msg), 1);
    r = nav_result_obj(ctx, &o);
    nav_promise_free(ctx, &o.committed);
    nav_promise_free(ctx, &o.finished);
    return r;
}

/* ---------- URL helpers ---------- */
static int url_has_scheme(const char *u)
{
    int i;
    if (!u[0])
        return 0;
    for (i = 0; u[i]; i++) {
        char c = u[i];
        if (c == ':')
            return i > 0 && u[i + 1] == '/' &&
                   u[i + 2] == '/';
        if (!((c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '+' ||
              c == '-' || c == '.'))
            return 0;
    }
    return 0;
}
static void url_origin(const char *u, char *out, int cap)
{
    const char *p = strstr(u, "://");
    int i = 0;
    out[0] = 0;
    if (!p) {
        scopy(out, u, cap);
        return;
    }
    p += 3;
    while (u + i < p && i < cap - 1) {
        out[i] = u[i];
        i++;
    }
    while (*p && *p != '/' && *p != '?' && *p != '#' &&
           i < cap - 1)
        out[i++] = *p++;
    out[i] = 0;
}
static int url_same_origin(const char *a, const char *b)
{
    char oa[320], ob[320];
    url_origin(a, oa, (int)sizeof oa);
    url_origin(b, ob, (int)sizeof ob);
    return !strcmp(oa, ob);
}
/* strip fragment (and optionally query) into out */
static void url_strip(const char *u, char *out, int cap,
                      int strip_query)
{
    int i = 0;
    while (u[i] && u[i] != '#' &&
           !(strip_query && u[i] == '?') && i < cap - 1) {
        out[i] = u[i];
        i++;
    }
    out[i] = 0;
}
static const char *url_fragment(const char *u)
{
    const char *h = strchr(u, '#');
    return h ? h + 1 : "";
}
/* resolve ref against base; 0 ok, -1 invalid */
static int url_resolve(const char *base, const char *ref,
                       char *out, int cap)
{
    char org[320], tmp[NAV_URL_MAX];
    const char *p;
    if (!ref)
        return -1;
    if (url_has_scheme(ref)) {
        /* crude validity: host must be non-empty */
        p = strstr(ref, "://") + 3;
        if (!*p || *p == '/' || *p == '?' || *p == '#')
            return -1;
        scopy(out, ref, cap);
        return 0;
    }
    if (strchr(ref, ' ') || strchr(ref, '<') ||
        strchr(ref, '>'))
        return -1;
    url_origin(base, org, (int)sizeof org);
    if (ref[0] == '/' && ref[1] == '/') {
        p = strstr(base, "://");
        if (!p)
            return -1;
        snprintf(out, (size_t)cap, "%.*s:%s",
                 (int)(p - base), base, ref);
        return 0;
    }
    if (ref[0] == '/') {
        snprintf(out, (size_t)cap, "%s%s", org, ref);
        return 0;
    }
    if (ref[0] == '#') {
        url_strip(base, tmp, (int)sizeof tmp, 0);
        snprintf(out, (size_t)cap, "%s%s", tmp, ref);
        return 0;
    }
    if (ref[0] == '?') {
        url_strip(base, tmp, (int)sizeof tmp, 1);
        snprintf(out, (size_t)cap, "%s%s", tmp, ref);
        return 0;
    }
    if (!ref[0]) {
        scopy(out, base, cap);
        return 0;
    }
    /* relative path: merge with base directory, then
       resolve dot segments textually (subset) */
    {
        char merged[NAV_URL_MAX];
        const char *slash;
        url_strip(base, tmp, (int)sizeof tmp, 1);
        slash = strrchr(tmp, '/');
        if (slash && slash > tmp + 8)
            snprintf(merged, sizeof merged, "%.*s/%s",
                     (int)(slash - tmp), tmp, ref);
        else
            snprintf(merged, sizeof merged, "%s/%s", org,
                     ref);
        /* dot-segment removal over the path part */
        {
            char *path = strstr(merged, "://");
            char segs[24][128];
            int ns = 0, i;
            char *q;
            if (!path)
                return -1;
            path += 3;
            path = strchr(path, '/');
            if (!path) {
                scopy(out, merged, cap);
                return 0;
            }
            /* split suffix (?/#) off */
            q = path;
            while (*q && *q != '?' && *q != '#')
                q++;
            {
                char suffix[256];
                char work[NAV_URL_MAX];
                char *s, *e;
                scopy(suffix, q, (int)sizeof suffix);
                snprintf(work, sizeof work, "%.*s",
                         (int)(q - merged), merged);
                s = strstr(work, "://") + 3;
                s = strchr(s, '/');
                e = s;
                while (1) {
                    char *nx = strchr(e + 1, '/');
                    int len = nx ? (int)(nx - e - 1)
                                 : (int)strlen(e + 1);
                    if (len == 2 && e[1] == '.' &&
                        e[2] == '.') {
                        if (ns > 0)
                            ns--;
                    } else if (!(len == 1 && e[1] == '.') &&
                               len > 0 && ns < 24) {
                        if (len > 127)
                            len = 127;
                        memcpy(segs[ns], e + 1,
                               (size_t)len);
                        segs[ns][len] = 0;
                        ns++;
                    }
                    if (!nx)
                        break;
                    e = nx;
                }
                {
                    int o = snprintf(
                        out, (size_t)cap, "%.*s",
                        (int)(s - work), work);
                    for (i = 0; i < ns; i++)
                        o += snprintf(out + o,
                                      (size_t)(cap - o),
                                      "/%s", segs[i]);
                    if (ns == 0)
                        o += snprintf(out + o,
                                      (size_t)(cap - o),
                                      "/");
                    snprintf(out + o, (size_t)(cap - o),
                             "%s", suffix);
                }
            }
        }
        return 0;
    }
}
static JSValue nav_clone_state(JSContext *ctx, JSValue v)
{
    JSValue glob, json, stringify, parse, s, r;
    if (JS_IsUndefined(v) || JS_IsNull(v))
        return JS_NULL;
    glob = JS_GetGlobalObject(ctx);
    json = JS_GetPropertyStr(ctx, glob, "JSON");
    stringify = JS_GetPropertyStr(ctx, json, "stringify");
    s = JS_Call(ctx, stringify, json, 1, &v);
    JS_FreeValue(ctx, stringify);
    if (JS_IsException(s) || JS_IsUndefined(s)) {
        JSValue ex = JS_GetException(ctx);
        JS_FreeValue(ctx, ex);
        JS_FreeValue(ctx, s);
        JS_FreeValue(ctx, json);
        JS_FreeValue(ctx, glob);
        return JS_DupValue(ctx, v); /* stated fallback */
    }
    parse = JS_GetPropertyStr(ctx, json, "parse");
    r = JS_Call(ctx, parse, json, 1, &s);
    JS_FreeValue(ctx, parse);
    JS_FreeValue(ctx, s);
    JS_FreeValue(ctx, json);
    JS_FreeValue(ctx, glob);
    if (JS_IsException(r)) {
        JSValue ex = JS_GetException(ctx);
        JS_FreeValue(ctx, ex);
        return JS_DupValue(ctx, v);
    }
    return r;
}

/* ---------- entries ---------- */
static void nav_mint_key(char *key, char *id)
{
    unsigned s = nav_host_next_seq();
    snprintf(key, 24, "k%u", s);
    snprintf(id, 24, "i%u", s);
}
static JSValue nav_entry_obj(JSContext *ctx, int idx);
static void nav_entry_dispose(JSContext *ctx, int idx)
{
    struct nav_entry *e = &g_nav.ent[idx];
    int i;
    if (e->disposed)
        return;
    e->disposed = 1;
    for (i = 0; i < e->ndispose; i++) {
        JSValue ev = JS_NewObject(ctx);
        JSValue r;
        JS_SetPropertyStr(ctx, ev, "type",
                          JS_NewString(ctx, "dispose"));
        JS_SetPropertyStr(ctx, ev, "target",
                          JS_DupValue(ctx, e->obj));
        r = JS_Call(ctx, e->dispose_fn[i], e->obj, 1, &ev);
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, ev);
        JS_FreeValue(ctx, e->dispose_fn[i]);
        e->dispose_fn[i] = JS_UNDEFINED;
    }
    e->ndispose = 0;
    if (!JS_IsUndefined(e->obj)) {
        JSValue fn = JS_GetPropertyStr(ctx, e->obj,
                                       "ondispose");
        if (JS_IsFunction(ctx, fn)) {
            JSValue ev = JS_NewObject(ctx);
            JSValue r;
            JS_SetPropertyStr(ctx, ev, "type",
                              JS_NewString(ctx, "dispose"));
            JS_SetPropertyStr(ctx, ev, "target",
                              JS_DupValue(ctx, e->obj));
            r = JS_Call(ctx, fn, e->obj, 1, &ev);
            JS_FreeValue(ctx, r);
            JS_FreeValue(ctx, ev);
        }
        JS_FreeValue(ctx, fn);
    }
}
static void nav_entry_clear(JSContext *ctx, int idx)
{
    struct nav_entry *e = &g_nav.ent[idx];
    int i;
    for (i = 0; i < e->ndispose; i++)
        JS_FreeValue(ctx, e->dispose_fn[i]);
    if (!JS_IsUndefined(e->state))
        JS_FreeValue(ctx, e->state);
    if (!JS_IsUndefined(e->obj))
        JS_FreeValue(ctx, e->obj);
    memset(e, 0, sizeof *e);
    e->state = JS_UNDEFINED;
    e->obj = JS_UNDEFINED;
    for (i = 0; i < 2; i++)
        e->dispose_fn[i] = JS_UNDEFINED;
}
/* entry getters read live slot when key still matches,
   else the snapshot props baked into the object */
static int nav_ent_slot(JSContext *ctx, JSValueConst t)
{
    void *op = JS_GetOpaque(t, nav_ent_class_id);
    int idx;
    JSValue k;
    const char *ks;
    int ok;
    if (!op)
        return -1;
    idx = (int)(uintptr_t)op - 1;
    if (idx < 0 || idx >= g_nav.n)
        return -1;
    k = JS_GetPropertyStr(ctx, t, "_k");
    ks = JS_ToCString(ctx, k);
    ok = ks && !strcmp(ks, g_nav.ent[idx].key);
    if (ks)
        JS_FreeCString(ctx, ks);
    JS_FreeValue(ctx, k);
    return ok ? idx : -1;
}
static JSValue nav_ent_get(JSContext *ctx,
                           JSValueConst t, int magic)
{
    int idx = nav_ent_slot(ctx, t);
    char buf[NAV_URL_MAX];
    if (magic == 3) /* index */
        return JS_NewInt32(ctx, idx);
    if (idx >= 0) {
        struct nav_entry *e = &g_nav.ent[idx];
        if (magic == 0)
            return JS_NewString(ctx, e->url);
        if (magic == 1)
            return JS_NewString(ctx, e->key);
        if (magic == 2)
            return JS_NewString(ctx, e->id);
        return JS_NewBool(ctx, e->same_document);
    }
    /* disposed snapshot */
    {
        const char *prop = magic == 0   ? "_url"
                           : magic == 1 ? "_k"
                           : magic == 2 ? "_id"
                                        : "_sd";
        JSValue v = JS_GetPropertyStr(ctx, t, prop);
        if (magic == 4)
            return JS_NewBool(ctx, JS_ToBool(ctx, v));
        scopy(buf, "", (int)sizeof buf);
        {
            const char *s = JS_ToCString(ctx, v);
            JSValue r = JS_NewString(ctx, s ? s : "");
            if (s)
                JS_FreeCString(ctx, s);
            JS_FreeValue(ctx, v);
            return r;
        }
    }
}
static JSValue nav_ent_get_state(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    int idx = nav_ent_slot(ctx, t);
    (void)argc; (void)argv;
    if (idx >= 0)
        return nav_clone_state(ctx, g_nav.ent[idx].state);
    {
        JSValue v = JS_GetPropertyStr(ctx, t, "_state");
        JSValue r = nav_clone_state(ctx, v);
        JS_FreeValue(ctx, v);
        return r;
    }
}
static JSValue nav_ent_add_listener(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    int idx = nav_ent_slot(ctx, t);
    const char *ty;
    if (idx < 0 || argc < 2 ||
        !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    ty = JS_ToCString(ctx, argv[0]);
    if (ty && !strcmp(ty, "dispose") &&
        g_nav.ent[idx].ndispose < 2)
        g_nav.ent[idx].dispose_fn[g_nav.ent[idx].ndispose++] =
            JS_DupValue(ctx, argv[1]);
    if (ty)
        JS_FreeCString(ctx, ty);
    return JS_UNDEFINED;
}
static JSValue nav_ent_remove_listener(JSContext *ctx,
                                       JSValueConst t,
                                       int argc,
                                       JSValueConst *argv)
{
    int idx = nav_ent_slot(ctx, t);
    int i;
    if (idx < 0 || argc < 2)
        return JS_UNDEFINED;
    for (i = 0; i < g_nav.ent[idx].ndispose; i++)
        if (JS_VALUE_GET_PTR(g_nav.ent[idx].dispose_fn[i]) ==
            JS_VALUE_GET_PTR(argv[1])) {
            JS_FreeValue(ctx,
                         g_nav.ent[idx].dispose_fn[i]);
            g_nav.ent[idx].ndispose--;
            g_nav.ent[idx].dispose_fn[i] =
                g_nav.ent[idx]
                    .dispose_fn[g_nav.ent[idx].ndispose];
            break;
        }
    return JS_UNDEFINED;
}
static JSValue nav_entry_obj(JSContext *ctx, int idx)
{
    struct nav_entry *e = &g_nav.ent[idx];
    JSValue o;
    if (!JS_IsUndefined(e->obj))
        return JS_DupValue(ctx, e->obj);
    o = JS_NewObjectClass(ctx, nav_ent_class_id);
    JS_SetOpaque(o, (void *)(uintptr_t)(idx + 1));
    JS_SetPropertyStr(ctx, o, "_k",
                      JS_NewString(ctx, e->key));
    JS_SetPropertyStr(ctx, o, "_id",
                      JS_NewString(ctx, e->id));
    JS_SetPropertyStr(ctx, o, "_url",
                      JS_NewString(ctx, e->url));
    JS_SetPropertyStr(ctx, o, "_sd",
                      JS_NewBool(ctx, e->same_document));
    JS_SetPropertyStr(ctx, o, "_state",
                      nav_clone_state(ctx, e->state));
    JS_SetPropertyStr(ctx, o, "ondispose", JS_NULL);
    e->obj = o;
    return JS_DupValue(ctx, o);
}
static void nav_entry_refresh_snapshot(JSContext *ctx,
                                       int idx)
{
    struct nav_entry *e = &g_nav.ent[idx];
    if (JS_IsUndefined(e->obj))
        return;
    JS_SetPropertyStr(ctx, e->obj, "_url",
                      JS_NewString(ctx, e->url));
    JS_SetPropertyStr(ctx, e->obj, "_sd",
                      JS_NewBool(ctx, e->same_document));
    JS_SetPropertyStr(ctx, e->obj, "_state",
                      nav_clone_state(ctx, e->state));
}

/* ---------- event dispatch ---------- */
static void nav_call_listener(JSContext *ctx, JSValue fn,
                              JSValue thisv, JSValue ev)
{
    JSValue r = JS_Call(ctx, fn, thisv, 1, &ev);
    if (JS_IsException(r)) {
        JSValue ex = JS_GetException(ctx);
        JS_FreeValue(ctx, ex);
        nav_marker("listener-exception");
    }
    JS_FreeValue(ctx, r);
}
static void nav_fire(JSContext *ctx, const char *type,
                     JSValue ev, int window_event)
{
    struct nav_listener *list =
        window_event ? g_nav.win_listen : g_nav.listen;
    int n = window_event ? g_nav.nwin_listen : g_nav.nlisten;
    JSValue fns[NAV_MAX_LISTEN];
    int nf = 0, i;
    char onname[32];
    JSValue onfn, thisv;
    for (i = 0; i < n; i++)
        if (!strcmp(list[i].type, type))
            fns[nf++] = JS_DupValue(ctx, list[i].fn);
    thisv = window_event ? g_nav.glob : g_nav.nav_obj;
    for (i = 0; i < nf; i++) {
        nav_call_listener(ctx, fns[i], thisv,
                          JS_DupValue(ctx, ev));
        JS_FreeValue(ctx, fns[i]);
    }
    snprintf(onname, sizeof onname, "on%s", type);
    onfn = JS_GetPropertyStr(ctx, thisv, onname);
    if (JS_IsFunction(ctx, onfn))
        nav_call_listener(ctx, onfn, thisv,
                          JS_DupValue(ctx, ev));
    JS_FreeValue(ctx, onfn);
}
static JSValue nav_event_obj(JSContext *ctx,
                             const char *type)
{
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type",
                      JS_NewString(ctx, type));
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, g_nav.nav_obj));
    JS_SetPropertyStr(ctx, ev, "currentTarget",
                      JS_DupValue(ctx, g_nav.nav_obj));
    JS_SetPropertyStr(ctx, ev, "bubbles",
                      JS_NewBool(ctx, 0));
    JS_SetPropertyStr(ctx, ev, "cancelable",
                      JS_NewBool(ctx, 1));
    JS_SetPropertyStr(ctx, ev, "defaultPrevented",
                      JS_NewBool(ctx, 0));
    JS_SetPropertyStr(ctx, ev, "timeStamp",
                      JS_NewFloat64(
                          ctx, (double)js_host_millis()));
    return ev;
}
static void nav_fire_simple(JSContext *ctx,
                            const char *type,
                            int window_event)
{
    JSValue ev = nav_event_obj(ctx, type);
    if (window_event) {
        JS_SetPropertyStr(ctx, ev, "target",
                          JS_DupValue(ctx, g_nav.glob));
        JS_SetPropertyStr(ctx, ev, "currentTarget",
                          JS_DupValue(ctx, g_nav.glob));
    }
    nav_fire(ctx, type, ev, window_event);
    JS_FreeValue(ctx, ev);
}
static void nav_fire_currententrychange(JSContext *ctx,
                                        int from_idx)
{
    JSValue ev = nav_event_obj(ctx, "currententrychange");
    if (from_idx >= 0 && from_idx < g_nav.n)
        JS_SetPropertyStr(ctx, ev, "from",
                          nav_entry_obj(ctx, from_idx));
    else
        JS_SetPropertyStr(ctx, ev, "from", JS_NULL);
    nav_fire(ctx, "currententrychange", ev, 0);
    JS_FreeValue(ctx, ev);
}

/* ---------- navigation commit engine ---------- */
struct nav_request {
    char url[NAV_URL_MAX];
    char type[12]; /* push/replace/reload/traverse */
    int traverse_idx; /* -1 unless traverse */
    JSValue state;    /* owned by caller until perform */
    JSValue info;
    int user_initiated;
};
/* current navigate-event scratch (one dispatch at a
   time; token guards stale event objects) */
static int g_ev_seq;
static int g_ev_prevented;
static int g_ev_intercepted;
static int g_ev_can_intercept;
static JSValue g_ev_handler;

static JSValue nav_noop_fn(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    return JS_UNDEFINED;
}
static JSValue nav_ev_prevent(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    JSValue s = JS_GetPropertyStr(ctx, t, "_seq");
    int seq = 0;
    (void)argc; (void)argv;
    JS_ToInt32(ctx, &seq, s);
    JS_FreeValue(ctx, s);
    if (seq == g_ev_seq) {
        g_ev_prevented = 1;
        JS_SetPropertyStr(ctx, t, "defaultPrevented",
                          JS_NewBool(ctx, 1));
    }
    return JS_UNDEFINED;
}
static JSValue nav_ev_intercept(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    JSValue s = JS_GetPropertyStr(ctx, t, "_seq");
    int seq = 0;
    JS_ToInt32(ctx, &seq, s);
    JS_FreeValue(ctx, s);
    if (seq != g_ev_seq)
        return JS_ThrowTypeError(
            ctx, "intercept() outside navigate dispatch");
    if (!g_ev_can_intercept) {
        JSValue e = nav_dom_error(
            ctx, "InvalidStateError",
            "this navigation cannot be intercepted");
        return JS_Throw(ctx, e);
    }
    if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue h = JS_GetPropertyStr(ctx, argv[0],
                                      "handler");
        JSValue fr = JS_GetPropertyStr(ctx, argv[0],
                                       "focusReset");
        JSValue sc = JS_GetPropertyStr(ctx, argv[0],
                                       "scroll");
        const char *frs = JS_IsUndefined(fr)
                              ? 0
                              : JS_ToCString(ctx, fr);
        const char *scs = JS_IsUndefined(sc)
                              ? 0
                              : JS_ToCString(ctx, sc);
        int bad = (frs && strcmp(frs, "after-transition") &&
                   strcmp(frs, "manual")) ||
                  (scs && strcmp(scs, "after-transition") &&
                   strcmp(scs, "manual"));
        if (frs)
            JS_FreeCString(ctx, frs);
        if (scs)
            JS_FreeCString(ctx, scs);
        JS_FreeValue(ctx, fr);
        JS_FreeValue(ctx, sc);
        if (bad) {
            JS_FreeValue(ctx, h);
            return JS_ThrowTypeError(
                ctx, "focusReset/scroll must be "
                     "\"after-transition\" or \"manual\"");
        }
        if (!JS_IsUndefined(h) && !JS_IsFunction(ctx, h)) {
            JS_FreeValue(ctx, h);
            return JS_ThrowTypeError(
                ctx, "intercept handler must be a function");
        }
        if (JS_IsFunction(ctx, h)) {
            if (!JS_IsUndefined(g_ev_handler))
                JS_FreeValue(ctx, g_ev_handler);
            g_ev_handler = h;
        } else {
            JS_FreeValue(ctx, h);
        }
    }
    g_ev_intercepted = 1;
    return JS_UNDEFINED;
}
static JSValue nav_dest_get_state(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    JSValue v = JS_GetPropertyStr(ctx, t, "_state");
    JSValue r;
    (void)argc; (void)argv;
    r = nav_clone_state(ctx, v);
    JS_FreeValue(ctx, v);
    return r;
}
static void nav_ongoing_clear(JSContext *ctx)
{
    struct nav_ongoing *o = &g_nav.ongoing;
    if (!o->active)
        return;
    nav_promise_free(ctx, &o->committed);
    nav_promise_free(ctx, &o->finished);
    if (!JS_IsUndefined(o->transition_obj))
        JS_FreeValue(ctx, o->transition_obj);
    if (!JS_IsUndefined(o->signal_obj))
        JS_FreeValue(ctx, o->signal_obj);
    memset(o, 0, sizeof *o);
    o->committed.prom = JS_UNDEFINED;
    o->finished.prom = JS_UNDEFINED;
    o->transition_obj = JS_UNDEFINED;
    o->signal_obj = JS_UNDEFINED;
}
static void nav_fire_navigateerror(JSContext *ctx,
                                   JSValue err)
{
    JSValue ev = nav_event_obj(ctx, "navigateerror");
    JS_SetPropertyStr(ctx, ev, "error",
                      JS_DupValue(ctx, err));
    nav_fire(ctx, "navigateerror", ev, 0);
    JS_FreeValue(ctx, ev);
}
static void nav_ongoing_abort(JSContext *ctx)
{
    struct nav_ongoing *o = &g_nav.ongoing;
    JSValue err;
    if (!o->active)
        return;
    if (!JS_IsUndefined(o->signal_obj))
        JS_SetPropertyStr(ctx, o->signal_obj, "aborted",
                          JS_NewBool(ctx, 1));
    err = nav_dom_error(ctx, "AbortError",
                        "navigation superseded");
    if (!o->committed_done)
        nav_promise_settle(ctx, &o->committed,
                           JS_DupValue(ctx, err), 1);
    nav_promise_settle(ctx, &o->finished,
                       JS_DupValue(ctx, err), 1);
    /* detach before firing: listeners may navigate */
    {
        struct nav_ongoing saved = *o;
        memset(o, 0, sizeof *o);
        o->committed.prom = JS_UNDEFINED;
        o->finished.prom = JS_UNDEFINED;
        o->transition_obj = JS_UNDEFINED;
        o->signal_obj = JS_UNDEFINED;
        nav_fire_navigateerror(ctx, err);
        JS_FreeValue(ctx, err);
        /* free saved (promises already settled) */
        nav_promise_free(ctx, &saved.committed);
        nav_promise_free(ctx, &saved.finished);
        if (!JS_IsUndefined(saved.transition_obj))
            JS_FreeValue(ctx, saved.transition_obj);
        if (!JS_IsUndefined(saved.signal_obj))
            JS_FreeValue(ctx, saved.signal_obj);
    }
}
static void nav_handler_ok(JSContext *ctx);
static void nav_handler_err(JSContext *ctx, JSValue err);
static JSValue nav_handler_then_ok(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    nav_handler_ok(ctx);
    return JS_UNDEFINED;
}
static JSValue nav_handler_then_err(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    (void)t;
    nav_handler_err(ctx, argc >= 1 ? argv[0]
                                   : JS_UNDEFINED);
    return JS_UNDEFINED;
}
static void nav_finish_success(JSContext *ctx)
{
    struct nav_ongoing *o = &g_nav.ongoing;
    JSValue entry;
    if (!o->active)
        return;
    entry = nav_entry_obj(ctx, g_nav.cur);
    nav_promise_settle(ctx, &o->finished, entry, 0);
    nav_ongoing_clear(ctx);
    nav_fire_simple(ctx, "navigatesuccess", 0);
}
static void nav_handler_ok(JSContext *ctx)
{
    nav_finish_success(ctx);
}
static void nav_handler_err(JSContext *ctx, JSValue err)
{
    struct nav_ongoing *o = &g_nav.ongoing;
    JSValue e;
    if (!o->active)
        return;
    e = JS_IsUndefined(err)
            ? nav_dom_error(ctx, "AbortError",
                            "intercept handler failed")
            : JS_DupValue(ctx, err);
    nav_promise_settle(ctx, &o->finished,
                       JS_DupValue(ctx, e), 1);
    nav_ongoing_clear(ctx);
    nav_fire_navigateerror(ctx, e);
    JS_FreeValue(ctx, e);
}

/* same-document commit; returns from_idx */
static int nav_commit_same_doc(JSContext *ctx,
                               struct nav_request *req)
{
    int from = g_nav.cur;
    if (!strcmp(req->type, "push")) {
        int i;
        /* truncate forward entries */
        for (i = g_nav.n - 1; i > g_nav.cur; i--) {
            nav_entry_dispose(ctx, i);
            nav_entry_clear(ctx, i);
        }
        g_nav.n = g_nav.cur + 1;
        if (g_nav.n >= NAV_MAX_ENT) {
            nav_entry_dispose(ctx, 0);
            nav_entry_clear(ctx, 0);
            memmove(&g_nav.ent[0], &g_nav.ent[1],
                    sizeof(struct nav_entry) *
                        (NAV_MAX_ENT - 1));
            memset(&g_nav.ent[NAV_MAX_ENT - 1], 0,
                   sizeof(struct nav_entry));
            g_nav.ent[NAV_MAX_ENT - 1].state =
                JS_UNDEFINED;
            g_nav.ent[NAV_MAX_ENT - 1].obj = JS_UNDEFINED;
            g_nav.ent[NAV_MAX_ENT - 1].dispose_fn[0] =
                JS_UNDEFINED;
            g_nav.ent[NAV_MAX_ENT - 1].dispose_fn[1] =
                JS_UNDEFINED;
            g_nav.n--;
            g_nav.cur--;
            from--;
        }
        {
            struct nav_entry *e = &g_nav.ent[g_nav.n];
            memset(e, 0, sizeof *e);
            scopy(e->url, req->url, NAV_URL_MAX);
            nav_mint_key(e->key, e->id);
            e->same_document = 1;
            e->state = nav_clone_state(ctx, req->state);
            e->obj = JS_UNDEFINED;
            e->dispose_fn[0] = JS_UNDEFINED;
            e->dispose_fn[1] = JS_UNDEFINED;
            g_nav.cur = g_nav.n;
            g_nav.n++;
        }
        nav_host_hist_push(req->url, 1);
    } else if (!strcmp(req->type, "replace")) {
        struct nav_entry *e = &g_nav.ent[g_nav.cur];
        char key[24];
        scopy(e->url, req->url, NAV_URL_MAX);
        scopy(key, e->key, (int)sizeof key);
        nav_mint_key(e->key, e->id);
        scopy(e->key, key, 24); /* key stable, id new */
        e->same_document = 1;
        if (!JS_IsUndefined(e->state))
            JS_FreeValue(ctx, e->state);
        e->state = nav_clone_state(ctx, req->state);
        nav_entry_refresh_snapshot(ctx, g_nav.cur);
        nav_host_hist_set(g_nav.cur, req->url, 1);
    } else if (!strcmp(req->type, "traverse")) {
        g_nav.cur = req->traverse_idx;
        nav_host_hist_set_index(g_nav.cur);
    }
    scopy(g_nav.url, req->url, NAV_URL_MAX);
    nav_host_set_current_url(req->url);
    return from;
}

/* perform a navigation; returns NavigationResult.
   *handled (link path): 1 when the page took it
   (intercepted or prevented), 0 for host default. */
static JSValue nav_perform(JSContext *ctx,
                           struct nav_request *req,
                           int *handled)
{
    struct nav_ongoing *o = &g_nav.ongoing;
    char cur_strip[NAV_URL_MAX], dst_strip[NAV_URL_MAX];
    int same_origin, hash_change, can_intercept;
    int dest_same_doc = 0, my_seq;
    JSValue result;
    if (handled)
        *handled = 0;
    if (o->active)
        nav_ongoing_abort(ctx);
    url_strip(g_nav.url, cur_strip, NAV_URL_MAX, 0);
    url_strip(req->url, dst_strip, NAV_URL_MAX, 0);
    hash_change = !strcmp(cur_strip, dst_strip) &&
                  strcmp(url_fragment(g_nav.url),
                         url_fragment(req->url)) != 0;
    same_origin = url_same_origin(g_nav.url, req->url);
    if (!strcmp(req->type, "traverse") &&
        req->traverse_idx >= 0 &&
        req->traverse_idx < g_nav.n)
        dest_same_doc =
            g_nav.ent[req->traverse_idx].same_document;
    can_intercept = same_origin &&
                    strcmp(req->type, "reload") != 0 &&
                    (strcmp(req->type, "traverse") != 0 ||
                     dest_same_doc);
    /* ongoing + transition + signal */
    memset(o, 0, sizeof *o);
    o->active = 1;
    o->from_idx = g_nav.cur;
    o->to_idx = req->traverse_idx;
    scopy(o->nav_type, req->type, (int)sizeof o->nav_type);
    nav_promise_init(ctx, &o->committed);
    nav_promise_init(ctx, &o->finished);
    o->signal_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o->signal_obj, "aborted",
                      JS_NewBool(ctx, 0));
    JS_SetPropertyStr(ctx, o->signal_obj, "reason",
                      JS_UNDEFINED);
    JS_SetPropertyStr(
        ctx, o->signal_obj, "addEventListener",
        JS_NewCFunction2(ctx, nav_noop_fn,
                         "addEventListener", 2,
                         JS_CFUNC_generic, 0));
    JS_SetPropertyStr(
        ctx, o->signal_obj, "removeEventListener",
        JS_NewCFunction2(ctx, nav_noop_fn,
                         "removeEventListener", 2,
                         JS_CFUNC_generic, 0));
    JS_SetPropertyStr(
        ctx, o->signal_obj, "throwIfAborted",
        JS_NewCFunction2(ctx, nav_noop_fn,
                         "throwIfAborted", 0,
                         JS_CFUNC_generic, 0));
    o->transition_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o->transition_obj,
                      "navigationType",
                      JS_NewString(ctx, req->type));
    JS_SetPropertyStr(ctx, o->transition_obj, "from",
                      nav_entry_obj(ctx, g_nav.cur));
    JS_SetPropertyStr(ctx, o->transition_obj, "finished",
                      JS_DupValue(ctx, o->finished.prom));
    result = nav_result_obj(ctx, o);
    /* navigate event */
    g_ev_seq++;
    my_seq = g_ev_seq;
    g_ev_prevented = 0;
    g_ev_intercepted = 0;
    g_ev_can_intercept = can_intercept;
    if (!JS_IsUndefined(g_ev_handler))
        JS_FreeValue(ctx, g_ev_handler);
    g_ev_handler = JS_UNDEFINED;
    {
        JSValue ev = nav_event_obj(ctx, "navigate");
        JSValue dest = JS_NewObject(ctx);
        int didx = !strcmp(req->type, "traverse")
                       ? req->traverse_idx
                       : (!strcmp(req->type, "push")
                              ? g_nav.cur + 1
                              : g_nav.cur);
        JS_SetPropertyStr(ctx, ev, "_seq",
                          JS_NewInt32(ctx, my_seq));
        JS_SetPropertyStr(ctx, ev, "navigationType",
                          JS_NewString(ctx, req->type));
        JS_SetPropertyStr(ctx, dest, "url",
                          JS_NewString(ctx, req->url));
        if (!strcmp(req->type, "traverse") &&
            req->traverse_idx >= 0 &&
            req->traverse_idx < g_nav.n) {
            struct nav_entry *de =
                &g_nav.ent[req->traverse_idx];
            JS_SetPropertyStr(ctx, dest, "key",
                              JS_NewString(ctx, de->key));
            JS_SetPropertyStr(ctx, dest, "id",
                              JS_NewString(ctx, de->id));
            JS_SetPropertyStr(ctx, dest, "_state",
                              nav_clone_state(ctx,
                                              de->state));
        } else {
            JS_SetPropertyStr(ctx, dest, "key",
                              JS_NewString(ctx, ""));
            JS_SetPropertyStr(ctx, dest, "id",
                              JS_NewString(ctx, ""));
            JS_SetPropertyStr(ctx, dest, "_state",
                              nav_clone_state(ctx,
                                              req->state));
        }
        JS_SetPropertyStr(ctx, dest, "index",
                          JS_NewInt32(ctx, didx));
        JS_SetPropertyStr(
            ctx, dest, "sameDocument",
            JS_NewBool(ctx, dest_same_doc ||
                                (can_intercept &&
                                 strcmp(req->type,
                                        "traverse") != 0)));
        JS_SetPropertyStr(
            ctx, dest, "getState",
            JS_NewCFunction2(ctx, nav_dest_get_state,
                             "getState", 0,
                             JS_CFUNC_generic, 0));
        JS_SetPropertyStr(ctx, ev, "destination", dest);
        JS_SetPropertyStr(ctx, ev, "canIntercept",
                          JS_NewBool(ctx, can_intercept));
        JS_SetPropertyStr(ctx, ev, "userInitiated",
                          JS_NewBool(ctx,
                                     req->user_initiated));
        JS_SetPropertyStr(ctx, ev, "hashChange",
                          JS_NewBool(ctx, hash_change));
        JS_SetPropertyStr(ctx, ev, "info",
                          JS_IsUndefined(req->info)
                              ? JS_NULL
                              : JS_DupValue(ctx, req->info));
        JS_SetPropertyStr(ctx, ev, "signal",
                          JS_DupValue(ctx, o->signal_obj));
        JS_SetPropertyStr(ctx, ev, "formData", JS_NULL);
        JS_SetPropertyStr(ctx, ev, "downloadRequest",
                          JS_NULL);
        JS_SetPropertyStr(ctx, ev, "sourceElement",
                          JS_NULL);
        JS_SetPropertyStr(
            ctx, ev, "intercept",
            JS_NewCFunction2(ctx, nav_ev_intercept,
                             "intercept", 1,
                             JS_CFUNC_generic, 0));
        JS_SetPropertyStr(
            ctx, ev, "preventDefault",
            JS_NewCFunction2(ctx, nav_ev_prevent,
                             "preventDefault", 0,
                             JS_CFUNC_generic, 0));
        JS_SetPropertyStr(
            ctx, ev, "scroll",
            JS_NewCFunction2(ctx, nav_noop_fn, "scroll", 0,
                             JS_CFUNC_generic, 0));
        nav_fire(ctx, "navigate", ev, 0);
        JS_FreeValue(ctx, ev);
    }
    if (my_seq != g_ev_seq || !o->active) {
        /* superseded from inside a listener */
        if (handled)
            *handled = 1;
        return result;
    }
    if (g_ev_prevented) {
        JSValue err = nav_dom_error(
            ctx, "AbortError", "navigation prevented");
        nav_promise_settle(ctx, &o->committed,
                           JS_DupValue(ctx, err), 1);
        nav_promise_settle(ctx, &o->finished,
                           JS_DupValue(ctx, err), 1);
        nav_ongoing_clear(ctx);
        nav_fire_navigateerror(ctx, err);
        JS_FreeValue(ctx, err);
        if (handled)
            *handled = 1;
        nav_marker("prevented");
        return result;
    }
    {
        int same_doc_commit =
            g_ev_intercepted || dest_same_doc ||
            (hash_change &&
             strcmp(req->type, "reload") != 0);
        if (!same_doc_commit) {
            /* cross-document: host performs the load;
               committed/finished stay pending here */
            if (!strcmp(req->type, "traverse")) {
                g_nav.pend_action = 3;
                g_nav.pend_index = req->traverse_idx;
                scopy(g_nav.pend_url, req->url,
                      NAV_URL_MAX);
            } else if (!strcmp(req->type, "reload")) {
                g_nav.pend_action = 4;
                scopy(g_nav.pend_url, g_nav.url,
                      NAV_URL_MAX);
            } else if (!strcmp(req->type, "replace")) {
                g_nav.pend_action = 2;
                scopy(g_nav.pend_url, req->url,
                      NAV_URL_MAX);
            } else {
                g_nav.pend_action = 1;
                scopy(g_nav.pend_url, req->url,
                      NAV_URL_MAX);
            }
            {
                char m[NAV_URL_MAX + 32];
                snprintf(m, sizeof m, "cross-doc %s %s",
                         req->type, req->url);
                nav_marker(m);
            }
            return result;
        }
    }
    /* same-document commit */
    {
        int from = nav_commit_same_doc(ctx, req);
        JSValue handler = g_ev_handler;
        g_ev_handler = JS_UNDEFINED;
        o->committed_done = 1;
        nav_promise_settle(ctx, &o->committed,
                           nav_entry_obj(ctx, g_nav.cur), 0);
        nav_fire_currententrychange(ctx, from);
        if (!strcmp(req->type, "traverse")) {
            JSValue ev = nav_event_obj(ctx, "popstate");
            JS_SetPropertyStr(ctx, ev, "target",
                              JS_DupValue(ctx, g_nav.glob));
            JS_SetPropertyStr(ctx, ev, "currentTarget",
                              JS_DupValue(ctx, g_nav.glob));
            JS_SetPropertyStr(
                ctx, ev, "state",
                nav_clone_state(
                    ctx, g_nav.ent[g_nav.cur].state));
            nav_fire(ctx, "popstate", ev, 1);
            JS_FreeValue(ctx, ev);
        }
        if (hash_change)
            nav_fire_simple(ctx, "hashchange", 1);
        if (handled)
            *handled = 1;
        {
            char m[NAV_URL_MAX + 32];
            snprintf(m, sizeof m, "commit %s %s",
                     req->type, req->url);
            nav_marker(m);
        }
        if (JS_IsFunction(ctx, handler)) {
            JSValue hr = JS_Call(ctx, handler, JS_UNDEFINED,
                                 0, 0);
            JS_FreeValue(ctx, handler);
            if (JS_IsException(hr)) {
                JSValue ex = JS_GetException(ctx);
                nav_handler_err(ctx, ex);
                JS_FreeValue(ctx, ex);
            } else if (JS_IsObject(hr)) {
                JSValue then =
                    JS_GetPropertyStr(ctx, hr, "then");
                if (JS_IsFunction(ctx, then)) {
                    JSValue cbs[2];
                    JSValue tr;
                    cbs[0] = JS_NewCFunction2(
                        ctx, nav_handler_then_ok, "ok", 1,
                        JS_CFUNC_generic, 0);
                    cbs[1] = JS_NewCFunction2(
                        ctx, nav_handler_then_err, "err", 1,
                        JS_CFUNC_generic, 0);
                    tr = JS_Call(ctx, then, hr, 2, cbs);
                    JS_FreeValue(ctx, tr);
                    JS_FreeValue(ctx, cbs[0]);
                    JS_FreeValue(ctx, cbs[1]);
                } else {
                    nav_finish_success(ctx);
                }
                JS_FreeValue(ctx, then);
                JS_FreeValue(ctx, hr);
            } else {
                JS_FreeValue(ctx, hr);
                nav_finish_success(ctx);
            }
        } else {
            if (!JS_IsUndefined(handler))
                JS_FreeValue(ctx, handler);
            nav_finish_success(ctx);
        }
    }
    return result;
}

/* ---------- JS surface: navigation + history ---------- */
static JSValue nav_opt_get(JSContext *ctx, JSValueConst opts,
                           const char *name)
{
    if (!JS_IsObject(opts))
        return JS_UNDEFINED;
    return JS_GetPropertyStr(ctx, opts, name);
}
static JSValue nav_do_navigate(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    struct nav_request req;
    const char *u;
    JSValue opts, hist_v, state_v, info_v;
    char resolved[NAV_URL_MAX];
    (void)t;
    if (argc < 1)
        return JS_ThrowTypeError(ctx,
                                 "navigate needs a URL");
    u = JS_ToCString(ctx, argv[0]);
    if (!u)
        return JS_EXCEPTION;
    if (url_resolve(g_nav.url, u, resolved, NAV_URL_MAX) !=
        0) {
        JS_FreeCString(ctx, u);
        return JS_ThrowTypeError(ctx, "invalid URL");
    }
    JS_FreeCString(ctx, u);
    opts = argc >= 2 ? argv[1] : JS_UNDEFINED;
    hist_v = nav_opt_get(ctx, opts, "history");
    state_v = nav_opt_get(ctx, opts, "state");
    info_v = nav_opt_get(ctx, opts, "info");
    memset(&req, 0, sizeof req);
    scopy(req.url, resolved, NAV_URL_MAX);
    scopy(req.type, "push", (int)sizeof req.type);
    if (!JS_IsUndefined(hist_v)) {
        const char *h = JS_ToCString(ctx, hist_v);
        int ok = h && (!strcmp(h, "auto") ||
                       !strcmp(h, "push") ||
                       !strcmp(h, "replace"));
        if (ok && !strcmp(h, "replace"))
            scopy(req.type, "replace",
                  (int)sizeof req.type);
        if (h)
            JS_FreeCString(ctx, h);
        if (!ok) {
            JS_FreeValue(ctx, hist_v);
            JS_FreeValue(ctx, state_v);
            JS_FreeValue(ctx, info_v);
            return JS_ThrowTypeError(
                ctx, "history must be auto/push/replace");
        }
    }
    req.traverse_idx = -1;
    req.state = state_v;
    req.info = info_v;
    req.user_initiated = 0;
    {
        JSValue r = nav_perform(ctx, &req, 0);
        JS_FreeValue(ctx, hist_v);
        JS_FreeValue(ctx, state_v);
        JS_FreeValue(ctx, info_v);
        return r;
    }
}
static JSValue nav_do_reload(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct nav_request req;
    JSValue opts = argc >= 1 ? argv[0] : JS_UNDEFINED;
    JSValue state_v = nav_opt_get(ctx, opts, "state");
    JSValue info_v = nav_opt_get(ctx, opts, "info");
    JSValue r;
    (void)t;
    memset(&req, 0, sizeof req);
    scopy(req.url, g_nav.url, NAV_URL_MAX);
    scopy(req.type, "reload", (int)sizeof req.type);
    req.traverse_idx = -1;
    req.state = state_v;
    req.info = info_v;
    r = nav_perform(ctx, &req, 0);
    JS_FreeValue(ctx, state_v);
    JS_FreeValue(ctx, info_v);
    return r;
}
static JSValue nav_do_traverse(JSContext *ctx, int idx,
                               JSValue info_v)
{
    struct nav_request req;
    JSValue r;
    if (idx < 0 || idx >= g_nav.n)
        return nav_rejected_result(
            ctx, "InvalidStateError",
            "no such history entry");
    memset(&req, 0, sizeof req);
    scopy(req.url, g_nav.ent[idx].url, NAV_URL_MAX);
    scopy(req.type, "traverse", (int)sizeof req.type);
    req.traverse_idx = idx;
    req.state = JS_UNDEFINED;
    req.info = info_v;
    r = nav_perform(ctx, &req, 0);
    return r;
}
static JSValue nav_do_traverse_to(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    const char *k;
    int i, idx = -1;
    JSValue opts, info_v, r;
    (void)t;
    if (argc < 1)
        return JS_ThrowTypeError(ctx,
                                 "traverseTo needs a key");
    k = JS_ToCString(ctx, argv[0]);
    if (!k)
        return JS_EXCEPTION;
    for (i = 0; i < g_nav.n; i++)
        if (!strcmp(g_nav.ent[i].key, k))
            idx = i;
    JS_FreeCString(ctx, k);
    opts = argc >= 2 ? argv[1] : JS_UNDEFINED;
    info_v = nav_opt_get(ctx, opts, "info");
    r = nav_do_traverse(ctx, idx, info_v);
    JS_FreeValue(ctx, info_v);
    return r;
}
static JSValue nav_do_back_fwd(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv, int magic)
{
    JSValue opts = argc >= 1 ? argv[0] : JS_UNDEFINED;
    JSValue info_v = nav_opt_get(ctx, opts, "info");
    JSValue r = nav_do_traverse(
        ctx, g_nav.cur + (magic ? 1 : -1), info_v);
    (void)t;
    JS_FreeValue(ctx, info_v);
    return r;
}
static JSValue nav_entries_fn(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    JSValue arr = JS_NewArray(ctx);
    int i;
    (void)t; (void)argc; (void)argv;
    for (i = 0; i < g_nav.n; i++)
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i,
                             nav_entry_obj(ctx, i));
    return arr;
}
static JSValue nav_update_current(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    JSValue state_v;
    struct nav_entry *e;
    (void)t;
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(
            ctx, "updateCurrentEntry needs {state}");
    state_v = JS_GetPropertyStr(ctx, argv[0], "state");
    e = &g_nav.ent[g_nav.cur];
    if (!JS_IsUndefined(e->state))
        JS_FreeValue(ctx, e->state);
    e->state = nav_clone_state(ctx, state_v);
    JS_FreeValue(ctx, state_v);
    nav_entry_refresh_snapshot(ctx, g_nav.cur);
    nav_fire_currententrychange(ctx, g_nav.cur);
    return JS_UNDEFINED;
}
static JSValue nav_get(JSContext *ctx, JSValueConst t,
                       int magic)
{
    (void)t;
    switch (magic) {
    case 0: /* currentEntry */
        return nav_entry_obj(ctx, g_nav.cur);
    case 1:
        return JS_NewBool(ctx, g_nav.cur > 0);
    case 2:
        return JS_NewBool(ctx, g_nav.cur + 1 < g_nav.n);
    case 3: /* transition */
        if (g_nav.ongoing.active &&
            !JS_IsUndefined(g_nav.ongoing.transition_obj))
            return JS_DupValue(ctx,
                               g_nav.ongoing.transition_obj);
        return JS_NULL;
    default: { /* activation */
        JSValue a = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, a, "entry",
                          nav_entry_obj(ctx, g_nav.cur));
        JS_SetPropertyStr(
            ctx, a, "navigationType",
            JS_NewString(ctx, g_nav.ongoing.active
                                  ? g_nav.ongoing.nav_type
                                  : "push"));
        return a;
    }
    }
}
static JSValue nav_add_listener(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv, int magic)
{
    struct nav_listener *list =
        magic ? g_nav.win_listen : g_nav.listen;
    int *n = magic ? &g_nav.nwin_listen : &g_nav.nlisten;
    const char *ty;
    int i;
    (void)t;
    if (argc < 2 || !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    ty = JS_ToCString(ctx, argv[0]);
    if (!ty)
        return JS_UNDEFINED;
    for (i = 0; i < *n; i++)
        if (!strcmp(list[i].type, ty) &&
            JS_VALUE_GET_PTR(list[i].fn) ==
                JS_VALUE_GET_PTR(argv[1])) {
            JS_FreeCString(ctx, ty);
            return JS_UNDEFINED;
        }
    if (*n < NAV_MAX_LISTEN) {
        scopy(list[*n].type, ty,
              (int)sizeof list[*n].type);
        list[*n].fn = JS_DupValue(ctx, argv[1]);
        (*n)++;
    }
    JS_FreeCString(ctx, ty);
    return JS_UNDEFINED;
}
static JSValue nav_remove_listener(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv,
                                   int magic)
{
    struct nav_listener *list =
        magic ? g_nav.win_listen : g_nav.listen;
    int *n = magic ? &g_nav.nwin_listen : &g_nav.nlisten;
    const char *ty;
    int i;
    (void)t;
    if (argc < 2)
        return JS_UNDEFINED;
    ty = JS_ToCString(ctx, argv[0]);
    if (!ty)
        return JS_UNDEFINED;
    for (i = 0; i < *n; i++)
        if (!strcmp(list[i].type, ty) &&
            JS_VALUE_GET_PTR(list[i].fn) ==
                JS_VALUE_GET_PTR(argv[1])) {
            JS_FreeValue(ctx, list[i].fn);
            (*n)--;
            list[i] = list[*n];
            break;
        }
    JS_FreeCString(ctx, ty);
    return JS_UNDEFINED;
}
/* history */
static JSValue hist_get(JSContext *ctx, JSValueConst t,
                        int magic)
{
    (void)t;
    if (magic == 0)
        return JS_NewInt32(ctx, g_nav.n);
    if (magic == 1)
        return nav_clone_state(
            ctx, g_nav.ent[g_nav.cur].state);
    return JS_NewString(ctx, g_nav.scroll_restoration);
}
static JSValue hist_set_sr(JSContext *ctx, JSValueConst t,
                           JSValueConst v, int magic)
{
    const char *s = JS_ToCString(ctx, v);
    (void)t; (void)magic;
    if (s && (!strcmp(s, "auto") || !strcmp(s, "manual")))
        scopy(g_nav.scroll_restoration, s,
              (int)sizeof g_nav.scroll_restoration);
    if (s)
        JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
static JSValue hist_push_replace(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv,
                                 int magic)
{
    struct nav_request req;
    char resolved[NAV_URL_MAX];
    int from;
    (void)t;
    scopy(resolved, g_nav.url, NAV_URL_MAX);
    if (argc >= 3 && !JS_IsUndefined(argv[2]) &&
        !JS_IsNull(argv[2])) {
        const char *u = JS_ToCString(ctx, argv[2]);
        int ok = u && url_resolve(g_nav.url, u, resolved,
                                  NAV_URL_MAX) == 0;
        if (u)
            JS_FreeCString(ctx, u);
        if (!ok) {
            JSValue e = nav_dom_error(
                ctx, "SecurityError",
                "pushState URL is not same-origin");
            return JS_Throw(ctx, e);
        }
        if (!url_same_origin(g_nav.url, resolved)) {
            JSValue e = nav_dom_error(
                ctx, "SecurityError",
                "pushState URL is not same-origin");
            return JS_Throw(ctx, e);
        }
    }
    memset(&req, 0, sizeof req);
    scopy(req.url, resolved, NAV_URL_MAX);
    scopy(req.type, magic ? "replace" : "push",
          (int)sizeof req.type);
    req.traverse_idx = -1;
    req.state = argc >= 1 ? argv[0] : JS_UNDEFINED;
    req.info = JS_UNDEFINED;
    {
        char cs[NAV_URL_MAX], ds[NAV_URL_MAX];
        int hash_change;
        url_strip(g_nav.url, cs, NAV_URL_MAX, 0);
        url_strip(resolved, ds, NAV_URL_MAX, 0);
        hash_change = !strcmp(cs, ds) &&
                      strcmp(url_fragment(g_nav.url),
                             url_fragment(resolved)) != 0;
        from = nav_commit_same_doc(ctx, &req);
        nav_fire_currententrychange(ctx, from);
        if (hash_change)
            nav_fire_simple(ctx, "hashchange", 1);
    }
    {
        char m[NAV_URL_MAX + 32];
        snprintf(m, sizeof m, "history-%s %s",
                 magic ? "replace" : "push", resolved);
        nav_marker(m);
    }
    return JS_UNDEFINED;
}
static JSValue hist_go(JSContext *ctx, JSValueConst t,
                       int argc, JSValueConst *argv)
{
    int delta = 0;
    JSValue r;
    (void)t;
    if (argc >= 1)
        JS_ToInt32(ctx, &delta, argv[0]);
    if (delta == 0) {
        struct nav_request req;
        memset(&req, 0, sizeof req);
        scopy(req.url, g_nav.url, NAV_URL_MAX);
        scopy(req.type, "reload", (int)sizeof req.type);
        req.traverse_idx = -1;
        req.state = JS_UNDEFINED;
        req.info = JS_UNDEFINED;
        r = nav_perform(ctx, &req, 0);
        JS_FreeValue(ctx, r);
        return JS_UNDEFINED;
    }
    r = nav_do_traverse(ctx, g_nav.cur + delta,
                        JS_UNDEFINED);
    JS_FreeValue(ctx, r);
    return JS_UNDEFINED;
}
static JSValue hist_back_fwd(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv,
                             int magic)
{
    JSValue r = nav_do_traverse(
        ctx, g_nav.cur + (magic ? 1 : -1), JS_UNDEFINED);
    (void)t; (void)argc; (void)argv;
    JS_FreeValue(ctx, r);
    return JS_UNDEFINED;
}
static JSValue nav_illegal_ctor(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}

/* ---------- view transitions ---------- */
static void nav_vt_cleanup(JSContext *ctx)
{
    struct nav_vt *v = &g_nav.vt;
    if (!v->active)
        return;
    nav_promise_free(ctx, &v->ready);
    nav_promise_free(ctx, &v->finished);
    nav_promise_free(ctx, &v->update_done);
    if (!JS_IsUndefined(v->update_fn))
        JS_FreeValue(ctx, v->update_fn);
    if (!JS_IsUndefined(v->obj))
        JS_FreeValue(ctx, v->obj);
    memset(v, 0, sizeof *v);
    v->obj = JS_UNDEFINED;
    v->update_fn = JS_UNDEFINED;
    v->ready.prom = JS_UNDEFINED;
    v->finished.prom = JS_UNDEFINED;
    v->update_done.prom = JS_UNDEFINED;
}
static void nav_vt_skip_internal(JSContext *ctx)
{
    struct nav_vt *v = &g_nav.vt;
    if (!v->active || v->skipped)
        return;
    v->skipped = 1;
    if (v->phase == 2) {
        /* mid-animation: jump to the new frame */
        nav_host_vt_finish();
        nav_promise_settle(ctx, &v->finished,
                           JS_UNDEFINED, 0);
        nav_vt_cleanup(ctx);
    } else {
        nav_promise_settle(
            ctx, &v->ready,
            nav_dom_error(ctx, "AbortError",
                          "view transition skipped"),
            1);
    }
    nav_marker("vt-skip");
}
static JSValue nav_vt_skip_fn(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    if (g_nav.vt.active &&
        JS_VALUE_GET_PTR(t) ==
            JS_VALUE_GET_PTR(g_nav.vt.obj))
        nav_vt_skip_internal(ctx);
    return JS_UNDEFINED;
}
static JSValue nav_vt_get(JSContext *ctx, JSValueConst t,
                          int magic)
{
    struct nav_vt *v = &g_nav.vt;
    JSValue p;
    (void)t;
    if (!v->active) {
        /* stale transition object: settled promises are
           baked as props at creation time */
        const char *name = magic == 0   ? "_ready"
                           : magic == 1 ? "_finished"
                                        : "_updateDone";
        return JS_GetPropertyStr(ctx, t, name);
    }
    p = magic == 0   ? v->ready.prom
        : magic == 1 ? v->finished.prom
                     : v->update_done.prom;
    return JS_DupValue(ctx, p);
}
/* types Set-like object backed by this._arr */
static JSValue nav_types_arr(JSContext *ctx, JSValueConst t)
{
    return JS_GetPropertyStr(ctx, t, "_arr");
}
static int nav_types_index(JSContext *ctx, JSValue arr,
                           const char *s)
{
    JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
    int len = 0, i, found = -1;
    JS_ToInt32(ctx, &len, lv);
    JS_FreeValue(ctx, lv);
    for (i = 0; i < len; i++) {
        JSValue e = JS_GetPropertyUint32(ctx, arr,
                                         (uint32_t)i);
        const char *es = JS_ToCString(ctx, e);
        if (es && !strcmp(es, s))
            found = i;
        if (es)
            JS_FreeCString(ctx, es);
        JS_FreeValue(ctx, e);
        if (found >= 0)
            break;
    }
    return found;
}
static JSValue nav_types_fn(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv,
                            int magic)
{
    JSValue arr = nav_types_arr(ctx, t);
    JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
    int len = 0;
    JS_ToInt32(ctx, &len, lv);
    JS_FreeValue(ctx, lv);
    if (magic == 0) { /* has */
        const char *s = argc >= 1
                            ? JS_ToCString(ctx, argv[0])
                            : 0;
        int f = s && nav_types_index(ctx, arr, s) >= 0;
        if (s)
            JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, arr);
        return JS_NewBool(ctx, f);
    }
    if (magic == 1) { /* add */
        const char *s = argc >= 1
                            ? JS_ToCString(ctx, argv[0])
                            : 0;
        if (s && nav_types_index(ctx, arr, s) < 0 &&
            len < 16)
            JS_SetPropertyUint32(ctx, arr, (uint32_t)len,
                                 JS_NewString(ctx, s));
        if (s)
            JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, arr);
        return JS_DupValue(ctx, t);
    }
    if (magic == 2) { /* delete */
        const char *s = argc >= 1
                            ? JS_ToCString(ctx, argv[0])
                            : 0;
        int idx = s ? nav_types_index(ctx, arr, s) : -1;
        int i;
        if (s)
            JS_FreeCString(ctx, s);
        if (idx >= 0) {
            for (i = idx; i + 1 < len; i++) {
                JSValue e = JS_GetPropertyUint32(
                    ctx, arr, (uint32_t)(i + 1));
                JS_SetPropertyUint32(ctx, arr,
                                     (uint32_t)i, e);
            }
            JS_SetPropertyStr(ctx, arr, "length",
                              JS_NewInt32(ctx, len - 1));
        }
        JS_FreeValue(ctx, arr);
        return JS_NewBool(ctx, idx >= 0);
    }
    if (magic == 3) { /* clear */
        JS_SetPropertyStr(ctx, arr, "length",
                          JS_NewInt32(ctx, 0));
        JS_FreeValue(ctx, arr);
        return JS_UNDEFINED;
    }
    if (magic == 4) { /* forEach */
        int i;
        if (argc >= 1 && JS_IsFunction(ctx, argv[0]))
            for (i = 0; i < len; i++) {
                JSValue e = JS_GetPropertyUint32(
                    ctx, arr, (uint32_t)i);
                JSValue args[3];
                JSValue r;
                args[0] = JS_DupValue(ctx, e);
                args[1] = JS_DupValue(ctx, e);
                args[2] = JS_DupValue(ctx, t);
                r = JS_Call(ctx, argv[0],
                            argc >= 2 ? argv[1]
                                      : JS_UNDEFINED,
                            3, args);
                JS_FreeValue(ctx, r);
                JS_FreeValue(ctx, args[0]);
                JS_FreeValue(ctx, args[1]);
                JS_FreeValue(ctx, args[2]);
                JS_FreeValue(ctx, e);
            }
        JS_FreeValue(ctx, arr);
        return JS_UNDEFINED;
    }
    /* values/keys/entries: array snapshot (stated) */
    JS_FreeValue(ctx, arr);
    return nav_types_arr(ctx, t);
}
static JSValue nav_types_size(JSContext *ctx, JSValueConst t)
{
    JSValue arr = nav_types_arr(ctx, t);
    JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
    JS_FreeValue(ctx, arr);
    return lv;
}
static JSValue nav_make_types(JSContext *ctx, JSValue init)
{
    JSValue o = JS_NewObject(ctx);
    JSValue arr = JS_NewArray(ctx);
    int n = 0, i;
    if (JS_IsObject(init)) {
        JSValue lv = JS_GetPropertyStr(ctx, init, "length");
        int len = 0;
        JS_ToInt32(ctx, &len, lv);
        JS_FreeValue(ctx, lv);
        for (i = 0; i < len && n < 16; i++) {
            JSValue e = JS_GetPropertyUint32(
                ctx, init, (uint32_t)i);
            const char *s = JS_ToCString(ctx, e);
            if (s && nav_types_index(ctx, arr, s) < 0)
                JS_SetPropertyUint32(ctx, arr,
                                     (uint32_t)n++,
                                     JS_NewString(ctx, s));
            if (s)
                JS_FreeCString(ctx, s);
            JS_FreeValue(ctx, e);
        }
    }
    JS_SetPropertyStr(ctx, o, "_arr", arr);
    {
        static const struct {
            const char *name;
            int magic;
        } fns[] = {{"has", 0}, {"add", 1},
                   {"delete", 2}, {"clear", 3},
                   {"forEach", 4}, {"values", 5},
                   {"keys", 5}, {"entries", 5}};
        for (i = 0; i < 8; i++)
            JS_SetPropertyStr(
                ctx, o, fns[i].name,
                JS_NewCFunctionMagic(
                    ctx, nav_types_fn, fns[i].name, 1,
                    JS_CFUNC_generic_magic, fns[i].magic));
    }
    {
        JSAtom at = JS_NewAtom(ctx, "size");
        JS_DefinePropertyGetSet(
            ctx, o, at,
            JS_NewCFunction2(ctx, (JSCFunction *)nav_types_size,
                             "get size", 0,
                             JS_CFUNC_getter, 0),
            JS_UNDEFINED,
            JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        JS_FreeAtom(ctx, at);
    }
    return o;
}
static JSValue nav_start_vt(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    struct nav_vt *v = &g_nav.vt;
    JSValue update = JS_UNDEFINED, types_init = JS_UNDEFINED;
    JSValue types_obj;
    (void)t;
    if (argc >= 1 && JS_IsFunction(ctx, argv[0])) {
        update = JS_DupValue(ctx, argv[0]);
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue u = JS_GetPropertyStr(ctx, argv[0],
                                      "update");
        if (JS_IsFunction(ctx, u))
            update = u;
        else
            JS_FreeValue(ctx, u);
        types_init = JS_GetPropertyStr(ctx, argv[0],
                                       "types");
    } else if (argc >= 1 && !JS_IsUndefined(argv[0]) &&
               !JS_IsNull(argv[0])) {
        return JS_ThrowTypeError(
            ctx, "startViewTransition needs a callback "
                 "or {update, types}");
    }
    if (v->active) {
        /* a new transition skips the running one; if it
           has not updated yet, run its update first is
           complex - stated subset: finish it instantly */
        nav_vt_skip_internal(ctx);
        if (v->phase < 2) {
            nav_promise_settle(ctx, &v->update_done,
                               JS_UNDEFINED, 0);
            nav_promise_settle(ctx, &v->finished,
                               JS_UNDEFINED, 0);
            nav_host_vt_finish();
        } else {
            nav_host_vt_finish();
            nav_promise_settle(ctx, &v->finished,
                               JS_UNDEFINED, 0);
        }
        nav_vt_cleanup(ctx);
    }
    memset(v, 0, sizeof *v);
    v->active = 1;
    v->phase = 0;
    v->update_fn = update;
    nav_promise_init(ctx, &v->ready);
    nav_promise_init(ctx, &v->finished);
    nav_promise_init(ctx, &v->update_done);
    v->obj = JS_NewObjectClass(ctx, nav_vt_class_id);
    JS_SetOpaque(v->obj, v);
    types_obj = nav_make_types(ctx, types_init);
    JS_FreeValue(ctx, types_init);
    JS_SetPropertyStr(ctx, v->obj, "types", types_obj);
    JS_SetPropertyStr(ctx, v->obj, "_ready",
                      JS_DupValue(ctx, v->ready.prom));
    JS_SetPropertyStr(ctx, v->obj, "_finished",
                      JS_DupValue(ctx, v->finished.prom));
    JS_SetPropertyStr(ctx, v->obj, "_updateDone",
                      JS_DupValue(ctx,
                                  v->update_done.prom));
    nav_host_vt_capture_old();
    nav_marker("vt-start");
    return JS_DupValue(ctx, v->obj);
}
static void nav_vt_update_settled(JSContext *ctx, int ok,
                                  JSValue err)
{
    struct nav_vt *v = &g_nav.vt;
    if (!v->active || v->phase != 1)
        return;
    if (!ok) {
        JSValue e = JS_IsUndefined(err)
                        ? nav_dom_error(
                              ctx, "AbortError",
                              "view transition update "
                              "failed")
                        : JS_DupValue(ctx, err);
        nav_promise_settle(ctx, &v->update_done,
                           JS_DupValue(ctx, e), 1);
        nav_promise_settle(ctx, &v->ready,
                           JS_DupValue(ctx, e), 1);
        nav_promise_settle(ctx, &v->finished,
                           JS_DupValue(ctx, e), 1);
        JS_FreeValue(ctx, e);
        nav_host_vt_finish();
        nav_vt_cleanup(ctx);
        nav_marker("vt-update-fail");
        return;
    }
    nav_promise_settle(ctx, &v->update_done, JS_UNDEFINED,
                       0);
    if (v->skipped) {
        nav_promise_settle(ctx, &v->finished,
                           JS_UNDEFINED, 0);
        nav_host_vt_finish();
        nav_vt_cleanup(ctx);
        nav_marker("vt-done-skipped");
        return;
    }
    /* capture on the next tick: the burst-end relayout
       must repaint the mutated DOM first */
    v->phase = 3;
}
static JSValue nav_vt_then_ok(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    nav_vt_update_settled(ctx, 1, JS_UNDEFINED);
    return JS_UNDEFINED;
}
static JSValue nav_vt_then_err(JSContext *ctx, JSValueConst t,
                               int argc, JSValueConst *argv)
{
    (void)t;
    nav_vt_update_settled(ctx, 0,
                          argc >= 1 ? argv[0]
                                    : JS_UNDEFINED);
    return JS_UNDEFINED;
}
static void nav_vt_run_update(JSContext *ctx)
{
    struct nav_vt *v = &g_nav.vt;
    JSValue r;
    if (!v->active || v->phase != 0)
        return;
    v->phase = 1;
    if (!JS_IsFunction(ctx, v->update_fn)) {
        nav_vt_update_settled(ctx, 1, JS_UNDEFINED);
        return;
    }
    r = JS_Call(ctx, v->update_fn, JS_UNDEFINED, 0, 0);
    if (JS_IsException(r)) {
        JSValue ex = JS_GetException(ctx);
        nav_vt_update_settled(ctx, 0, ex);
        JS_FreeValue(ctx, ex);
        return;
    }
    if (JS_IsObject(r)) {
        JSValue then = JS_GetPropertyStr(ctx, r, "then");
        if (JS_IsFunction(ctx, then)) {
            JSValue cbs[2], tr;
            cbs[0] = JS_NewCFunction2(ctx, nav_vt_then_ok,
                                      "ok", 1,
                                      JS_CFUNC_generic, 0);
            cbs[1] = JS_NewCFunction2(ctx, nav_vt_then_err,
                                      "err", 1,
                                      JS_CFUNC_generic, 0);
            tr = JS_Call(ctx, then, r, 2, cbs);
            JS_FreeValue(ctx, tr);
            JS_FreeValue(ctx, cbs[0]);
            JS_FreeValue(ctx, cbs[1]);
            JS_FreeValue(ctx, then);
            JS_FreeValue(ctx, r);
            return;
        }
        JS_FreeValue(ctx, then);
    }
    JS_FreeValue(ctx, r);
    nav_vt_update_settled(ctx, 1, JS_UNDEFINED);
}

/* ---------- tick / end / live ---------- */
static void nav_tick_body(void *arg)
{
    JSContext *ctx = g_nav.ctx;
    (void)arg;
    if (!ctx)
        return;
    if (g_nav.pend_traverse >= 0) {
        int idx = g_nav.pend_traverse;
        JSValue r;
        g_nav.pend_traverse = -1;
        r = nav_do_traverse(ctx, idx, JS_UNDEFINED);
        JS_FreeValue(ctx, r);
    }
    if (g_nav.vt.active && g_nav.vt.phase == 0)
        nav_vt_run_update(ctx);
    else if (g_nav.vt.active && g_nav.vt.phase == 3 &&
             g_nav.vt.skipped) {
        nav_promise_settle(ctx, &g_nav.vt.finished,
                           JS_UNDEFINED, 0);
        nav_host_vt_finish();
        nav_vt_cleanup(ctx);
        nav_marker("vt-done-skipped");
    } else if (g_nav.vt.active && g_nav.vt.phase == 3) {
        /* update settled last burst; relayout/repaint
           has landed, capture the new frame now */
        nav_host_vt_capture_new();
        g_nav.vt.phase = 2;
        g_nav.vt.anim_start = js_host_millis();
        nav_promise_settle(ctx, &g_nav.vt.ready,
                           JS_UNDEFINED, 0);
        nav_marker("vt-anim");
    } else if (g_nav.vt.active && g_nav.vt.phase == 2) {
        u64 el = js_host_millis() - g_nav.vt.anim_start;
        int permille = (int)(el * 1000 / NAV_VT_MS);
        if (permille >= 1000) {
            nav_host_vt_finish();
            nav_promise_settle(ctx, &g_nav.vt.finished,
                               JS_UNDEFINED, 0);
            nav_vt_cleanup(ctx);
            nav_marker("vt-done");
        } else {
            nav_host_vt_blend(permille);
        }
    }
}
void nav_tick(void)
{
    if (!g_nav.ctx)
        return;
    if (g_nav.pend_traverse >= 0 ||
        (g_nav.vt.active && g_nav.vt.phase != 1))
        js_burst_call(nav_tick_body, 0);
}
void nav_end_page(void)
{
    JSContext *ctx = g_nav.ctx;
    int i;
    if (ctx) {
        for (i = 0; i < g_nav.n; i++)
            nav_entry_clear(ctx, i);
        for (i = 0; i < g_nav.nlisten; i++)
            JS_FreeValue(ctx, g_nav.listen[i].fn);
        for (i = 0; i < g_nav.nwin_listen; i++)
            JS_FreeValue(ctx, g_nav.win_listen[i].fn);
        if (g_nav.ongoing.active)
            nav_ongoing_clear(ctx);
        if (g_nav.vt.active) {
            nav_host_vt_finish();
            nav_vt_cleanup(ctx);
        }
        if (!JS_IsUndefined(g_ev_handler))
            JS_FreeValue(ctx, g_ev_handler);
        if (!JS_IsUndefined(g_nav.nav_obj))
            JS_FreeValue(ctx, g_nav.nav_obj);
        if (!JS_IsUndefined(g_nav.hist_obj))
            JS_FreeValue(ctx, g_nav.hist_obj);
        if (!JS_IsUndefined(g_nav.glob))
            JS_FreeValue(ctx, g_nav.glob);
        if (!JS_IsUndefined(g_nav.prev_add))
            JS_FreeValue(ctx, g_nav.prev_add);
        if (!JS_IsUndefined(g_nav.prev_remove))
            JS_FreeValue(ctx, g_nav.prev_remove);
    }
    memset(&g_nav, 0, sizeof g_nav);
    g_nav.pend_traverse = -1;
    g_nav.nav_obj = JS_UNDEFINED;
    g_nav.hist_obj = JS_UNDEFINED;
    g_nav.glob = JS_UNDEFINED;
    g_nav.prev_add = JS_UNDEFINED;
    g_nav.prev_remove = JS_UNDEFINED;
    g_ev_handler = JS_UNDEFINED;
    for (i = 0; i < NAV_MAX_ENT; i++) {
        g_nav.ent[i].state = JS_UNDEFINED;
        g_nav.ent[i].obj = JS_UNDEFINED;
        g_nav.ent[i].dispose_fn[0] = JS_UNDEFINED;
        g_nav.ent[i].dispose_fn[1] = JS_UNDEFINED;
    }
    g_nav.ongoing.committed.prom = JS_UNDEFINED;
    g_nav.ongoing.finished.prom = JS_UNDEFINED;
    g_nav.ongoing.transition_obj = JS_UNDEFINED;
    g_nav.ongoing.signal_obj = JS_UNDEFINED;
    g_nav.vt.obj = JS_UNDEFINED;
    g_nav.vt.update_fn = JS_UNDEFINED;
    g_nav.vt.ready.prom = JS_UNDEFINED;
    g_nav.vt.finished.prom = JS_UNDEFINED;
    g_nav.vt.update_done.prom = JS_UNDEFINED;
}
void *nav_live_table(int *size)
{
    *size = (int)sizeof g_nav;
    return &g_nav;
}
/* location.href override for jsrun.c: same-document
   commits move g_nav.url ahead of the loaded document */
const char *nav_current_url(void)
{
    return g_nav.ctx ? g_nav.url : 0;
}
/* host: take pending cross-document navigation.
   Returns action (0 none). */
int nav_take_pending(char *url, int cap, int *index)
{
    int a = g_nav.pend_action;
    if (!a)
        return 0;
    g_nav.pend_action = 0;
    scopy(url, g_nav.pend_url, cap);
    *index = g_nav.pend_index;
    return a;
}
/* host: link click offered to the navigate event.
   Runs on the JS stack via burst; returns 1 when the
   page handled it (intercepted or prevented). */
struct nav_link_job {
    char url[NAV_URL_MAX];
    int handled;
};
static void nav_link_body(void *arg)
{
    struct nav_link_job *j = (struct nav_link_job *)arg;
    struct nav_request req;
    JSValue r;
    memset(&req, 0, sizeof req);
    scopy(req.url, j->url, NAV_URL_MAX);
    scopy(req.type, "push", (int)sizeof req.type);
    req.traverse_idx = -1;
    req.state = JS_UNDEFINED;
    req.info = JS_UNDEFINED;
    req.user_initiated = 1;
    r = nav_perform(g_nav.ctx, &req, &j->handled);
    JS_FreeValue(g_nav.ctx, r);
}
int nav_offer_link(const char *url)
{
    struct nav_link_job j;
    char resolved[NAV_URL_MAX];
    if (!g_nav.ctx || !url)
        return 0;
    if (url_resolve(g_nav.url, url, resolved,
                    NAV_URL_MAX) != 0)
        return 0;
    /* only same-origin links are offered (stated);
       cross-origin clicks go straight to the host */
    if (!url_same_origin(g_nav.url, resolved))
        return 0;
    memset(&j, 0, sizeof j);
    scopy(j.url, resolved, NAV_URL_MAX);
    if (js_on_js_stack())
        nav_link_body(&j);
    else
        js_burst_call(nav_link_body, &j);
    return j.handled;
}
/* host: toolbar traversal to entry idx.  Returns 1 when
   queued for the page (same-document entry), else 0
   and the host reloads as before. */
int nav_offer_traverse(int idx)
{
    if (!g_nav.ctx || idx < 0 || idx >= g_nav.n)
        return 0;
    if (!g_nav.ent[idx].same_document)
        return 0;
    g_nav.pend_traverse = idx;
    nav_marker("toolbar-traverse");
    return 1;
}

static JSValue nav_win_add(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv);
static JSValue nav_win_remove(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv);
void nav_install_document(JSContext *ctx, JSValue doc);

/* ---------- install ---------- */
void nav_install(JSContext *ctx, JSRuntime *rt, JSValue glob,
                 const char *url)
{
    int i, hn, hi;
    static const JSCFunctionListEntry nav_funcs[] = {
        JS_CFUNC_DEF("navigate", 2, nav_do_navigate),
        JS_CFUNC_DEF("reload", 1, nav_do_reload),
        JS_CFUNC_DEF("traverseTo", 2, nav_do_traverse_to),
        JS_CFUNC_MAGIC_DEF("back", 1, nav_do_back_fwd, 0),
        JS_CFUNC_MAGIC_DEF("forward", 1, nav_do_back_fwd,
                           1),
        JS_CFUNC_DEF("entries", 0, nav_entries_fn),
        JS_CFUNC_DEF("updateCurrentEntry", 1,
                     nav_update_current),
        JS_CFUNC_MAGIC_DEF("addEventListener", 2,
                           nav_add_listener, 0),
        JS_CFUNC_MAGIC_DEF("removeEventListener", 2,
                           nav_remove_listener, 0),
        JS_CGETSET_MAGIC_DEF("currentEntry", nav_get, 0, 0),
        JS_CGETSET_MAGIC_DEF("canGoBack", nav_get, 0, 1),
        JS_CGETSET_MAGIC_DEF("canGoForward", nav_get, 0, 2),
        JS_CGETSET_MAGIC_DEF("transition", nav_get, 0, 3),
        JS_CGETSET_MAGIC_DEF("activation", nav_get, 0, 4),
    };
    static const JSCFunctionListEntry hist_funcs[] = {
        JS_CFUNC_MAGIC_DEF("pushState", 3,
                           hist_push_replace, 0),
        JS_CFUNC_MAGIC_DEF("replaceState", 3,
                           hist_push_replace, 1),
        JS_CFUNC_MAGIC_DEF("back", 0, hist_back_fwd, 0),
        JS_CFUNC_MAGIC_DEF("forward", 0, hist_back_fwd, 1),
        JS_CFUNC_DEF("go", 1, hist_go),
        JS_CGETSET_MAGIC_DEF("length", hist_get, 0, 0),
        JS_CGETSET_MAGIC_DEF("state", hist_get, 0, 1),
        JS_CGETSET_MAGIC_DEF("scrollRestoration", hist_get,
                             hist_set_sr, 2),
    };
    static const JSCFunctionListEntry ent_funcs[] = {
        JS_CGETSET_MAGIC_DEF("url", nav_ent_get, 0, 0),
        JS_CGETSET_MAGIC_DEF("key", nav_ent_get, 0, 1),
        JS_CGETSET_MAGIC_DEF("id", nav_ent_get, 0, 2),
        JS_CGETSET_MAGIC_DEF("index", nav_ent_get, 0, 3),
        JS_CGETSET_MAGIC_DEF("sameDocument", nav_ent_get, 0,
                             4),
        JS_CFUNC_DEF("getState", 0, nav_ent_get_state),
        JS_CFUNC_DEF("addEventListener", 2,
                     nav_ent_add_listener),
        JS_CFUNC_DEF("removeEventListener", 2,
                     nav_ent_remove_listener),
    };
    static const JSCFunctionListEntry vt_funcs[] = {
        JS_CGETSET_MAGIC_DEF("ready", nav_vt_get, 0, 0),
        JS_CGETSET_MAGIC_DEF("finished", nav_vt_get, 0, 1),
        JS_CGETSET_MAGIC_DEF("updateCallbackDone",
                             nav_vt_get, 0, 2),
        JS_CFUNC_DEF("skipTransition", 0, nav_vt_skip_fn),
    };
    memset(&g_nav, 0, sizeof g_nav);
    g_nav.ctx = ctx;
    g_nav.pend_traverse = -1;
    g_nav.glob = JS_DupValue(ctx, glob);
    scopy(g_nav.url, url ? url : "", NAV_URL_MAX);
    scopy(g_nav.scroll_restoration, "auto",
          (int)sizeof g_nav.scroll_restoration);
    for (i = 0; i < NAV_MAX_ENT; i++) {
        g_nav.ent[i].state = JS_UNDEFINED;
        g_nav.ent[i].obj = JS_UNDEFINED;
        g_nav.ent[i].dispose_fn[0] = JS_UNDEFINED;
        g_nav.ent[i].dispose_fn[1] = JS_UNDEFINED;
    }
    g_nav.ongoing.committed.prom = JS_UNDEFINED;
    g_nav.ongoing.finished.prom = JS_UNDEFINED;
    g_nav.ongoing.transition_obj = JS_UNDEFINED;
    g_nav.ongoing.signal_obj = JS_UNDEFINED;
    g_nav.vt.obj = JS_UNDEFINED;
    g_nav.vt.update_fn = JS_UNDEFINED;
    g_nav.vt.ready.prom = JS_UNDEFINED;
    g_nav.vt.finished.prom = JS_UNDEFINED;
    g_nav.vt.update_done.prom = JS_UNDEFINED;
    g_ev_handler = JS_UNDEFINED;
    /* mirror the host session stack */
    hn = nav_host_hist_count();
    hi = nav_host_hist_index();
    if (hn <= 0) {
        hn = 1;
        hi = 0;
        g_nav.ent[0].same_document = 0;
        scopy(g_nav.ent[0].url, g_nav.url, NAV_URL_MAX);
        nav_mint_key(g_nav.ent[0].key, g_nav.ent[0].id);
        g_nav.ent[0].state = JS_NULL;
    } else {
        if (hn > NAV_MAX_ENT)
            hn = NAV_MAX_ENT;
        if (hi < 0)
            hi = 0;
        if (hi >= hn)
            hi = hn - 1;
        for (i = 0; i < hn; i++) {
            nav_host_hist_url(i, g_nav.ent[i].url,
                              NAV_URL_MAX);
            g_nav.ent[i].same_document =
                nav_host_hist_samedoc(i);
            nav_mint_key(g_nav.ent[i].key,
                         g_nav.ent[i].id);
            g_nav.ent[i].state = JS_NULL;
        }
        /* current entry speaks of the final document
           URL (post-redirect), and the host stack is
           synced to it */
        scopy(g_nav.ent[hi].url, g_nav.url, NAV_URL_MAX);
        g_nav.ent[hi].same_document = 0;
        nav_host_hist_set(hi, g_nav.url, 0);
    }
    g_nav.n = hn;
    g_nav.cur = hi;
    /* classes + prototypes */
    {
        JSClassDef def;
        JSValue proto, ctor;
        JS_NewClassID(&nav_class_id);
        memset(&def, 0, sizeof def);
        def.class_name = "Navigation";
        JS_NewClass(rt, nav_class_id, &def);
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(
            ctx, proto, nav_funcs,
            (int)(sizeof nav_funcs / sizeof nav_funcs[0]));
        JS_SetClassProto(ctx, nav_class_id,
                         JS_DupValue(ctx, proto));
        ctor = JS_NewCFunction2(ctx, nav_illegal_ctor,
                                "Navigation", 0,
                                JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        JS_SetPropertyStr(ctx, glob, "Navigation", ctor);
        JS_FreeValue(ctx, proto);
        /* history shares the class (opaque unused) */
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(
            ctx, proto, hist_funcs,
            (int)(sizeof hist_funcs /
                  sizeof hist_funcs[0]));
        ctor = JS_NewCFunction2(ctx, nav_illegal_ctor,
                                "History", 0,
                                JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        JS_SetPropertyStr(ctx, glob, "History", ctor);
        g_nav.hist_obj = JS_NewObjectClass(ctx,
                                           nav_class_id);
        JS_SetPrototype(ctx, g_nav.hist_obj, proto);
        JS_FreeValue(ctx, proto);
        /* entry class */
        JS_NewClassID(&nav_ent_class_id);
        memset(&def, 0, sizeof def);
        def.class_name = "NavigationHistoryEntry";
        JS_NewClass(rt, nav_ent_class_id, &def);
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(
            ctx, proto, ent_funcs,
            (int)(sizeof ent_funcs / sizeof ent_funcs[0]));
        JS_SetClassProto(ctx, nav_ent_class_id,
                         JS_DupValue(ctx, proto));
        ctor = JS_NewCFunction2(
            ctx, nav_illegal_ctor,
            "NavigationHistoryEntry", 0,
            JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        JS_SetPropertyStr(ctx, glob,
                          "NavigationHistoryEntry", ctor);
        JS_FreeValue(ctx, proto);
        /* view transition class */
        JS_NewClassID(&nav_vt_class_id);
        memset(&def, 0, sizeof def);
        def.class_name = "ViewTransition";
        JS_NewClass(rt, nav_vt_class_id, &def);
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(
            ctx, proto, vt_funcs,
            (int)(sizeof vt_funcs / sizeof vt_funcs[0]));
        JS_SetClassProto(ctx, nav_vt_class_id,
                         JS_DupValue(ctx, proto));
        ctor = JS_NewCFunction2(ctx, nav_illegal_ctor,
                                "ViewTransition", 0,
                                JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        JS_SetPropertyStr(ctx, glob, "ViewTransition",
                          ctor);
        JS_FreeValue(ctx, proto);
        /* NavigateEvent / NavigationDestination /
           NavigationTransition ctors (illegal) */
        {
            static const char *names[3] = {
                "NavigateEvent", "NavigationDestination",
                "NavigationTransition"};
            for (i = 0; i < 3; i++) {
                ctor = JS_NewCFunction2(
                    ctx, nav_illegal_ctor, names[i], 0,
                    JS_CFUNC_constructor, 0);
                JS_SetPropertyStr(ctx, ctor, "prototype",
                                  JS_NewObject(ctx));
                JS_SetPropertyStr(ctx, glob, names[i],
                                  ctor);
            }
        }
    }
    g_nav.nav_obj = JS_NewObjectClass(ctx, nav_class_id);
    JS_SetPropertyStr(ctx, g_nav.nav_obj, "onnavigate",
                      JS_NULL);
    JS_SetPropertyStr(ctx, g_nav.nav_obj,
                      "oncurrententrychange", JS_NULL);
    JS_SetPropertyStr(ctx, g_nav.nav_obj,
                      "onnavigatesuccess", JS_NULL);
    JS_SetPropertyStr(ctx, g_nav.nav_obj,
                      "onnavigateerror", JS_NULL);
    JS_SetPropertyStr(ctx, glob, "navigation",
                      JS_DupValue(ctx, g_nav.nav_obj));
    JS_SetPropertyStr(ctx, glob, "history",
                      JS_DupValue(ctx, g_nav.hist_obj));
    JS_SetPropertyStr(ctx, glob, "onpopstate", JS_NULL);
    JS_SetPropertyStr(ctx, glob, "onhashchange", JS_NULL);
    /* window popstate/hashchange listeners: chained
       wrap of the global addEventListener (midi/pwa
       precedent; nav installs last) */
    g_nav.prev_add =
        JS_GetPropertyStr(ctx, glob, "addEventListener");
    g_nav.prev_remove = JS_GetPropertyStr(
        ctx, glob, "removeEventListener");
    JS_SetPropertyStr(ctx, glob, "addEventListener",
                      JS_NewCFunction2(
                          ctx, nav_win_add,
                          "addEventListener", 2,
                          JS_CFUNC_generic, 0));
    JS_SetPropertyStr(ctx, glob, "removeEventListener",
                      JS_NewCFunction2(
                          ctx, nav_win_remove,
                          "removeEventListener", 2,
                          JS_CFUNC_generic, 0));
    /* document.startViewTransition */
    {
        JSValue doc = JS_GetPropertyStr(ctx, glob,
                                        "document");
        if (JS_IsObject(doc))
            nav_install_document(ctx, doc);
        JS_FreeValue(ctx, doc);
    }
    {
        char m[128];
        snprintf(m, sizeof m, "install n=%d cur=%d",
                 g_nav.n, g_nav.cur);
        nav_marker(m);
    }
}
/* window listener wrap (chained, midi precedent) */
static JSValue nav_win_add(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv)
{
    const char *ty = argc >= 1
                         ? JS_ToCString(ctx, argv[0])
                         : 0;
    if (ty && (!strcmp(ty, "popstate") ||
               !strcmp(ty, "hashchange")) &&
        argc >= 2 && JS_IsFunction(ctx, argv[1])) {
        int i, dup = 0;
        for (i = 0; i < g_nav.nwin_listen; i++)
            if (!strcmp(g_nav.win_listen[i].type, ty) &&
                JS_VALUE_GET_PTR(g_nav.win_listen[i].fn) ==
                    JS_VALUE_GET_PTR(argv[1]))
                dup = 1;
        if (!dup && g_nav.nwin_listen < NAV_MAX_LISTEN) {
            scopy(g_nav.win_listen[g_nav.nwin_listen].type,
                  ty, 24);
            g_nav.win_listen[g_nav.nwin_listen].fn =
                JS_DupValue(ctx, argv[1]);
            g_nav.nwin_listen++;
        }
        JS_FreeCString(ctx, ty);
        return JS_UNDEFINED;
    }
    if (ty)
        JS_FreeCString(ctx, ty);
    if (JS_IsFunction(ctx, g_nav.prev_add)) {
        JSValue r = JS_Call(ctx, g_nav.prev_add, t, argc,
                            argv);
        JS_FreeValue(ctx, r);
    }
    return JS_UNDEFINED;
}
static JSValue nav_win_remove(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    const char *ty = argc >= 1
                         ? JS_ToCString(ctx, argv[0])
                         : 0;
    if (ty && (!strcmp(ty, "popstate") ||
               !strcmp(ty, "hashchange")) &&
        argc >= 2) {
        int i;
        for (i = 0; i < g_nav.nwin_listen; i++)
            if (!strcmp(g_nav.win_listen[i].type, ty) &&
                JS_VALUE_GET_PTR(g_nav.win_listen[i].fn) ==
                    JS_VALUE_GET_PTR(argv[1])) {
                JS_FreeValue(ctx, g_nav.win_listen[i].fn);
                g_nav.nwin_listen--;
                g_nav.win_listen[i] =
                    g_nav.win_listen[g_nav.nwin_listen];
                break;
            }
        JS_FreeCString(ctx, ty);
        return JS_UNDEFINED;
    }
    if (ty)
        JS_FreeCString(ctx, ty);
    if (JS_IsFunction(ctx, g_nav.prev_remove)) {
        JSValue r = JS_Call(ctx, g_nav.prev_remove, t,
                            argc, argv);
        JS_FreeValue(ctx, r);
    }
    return JS_UNDEFINED;
}
/* document.startViewTransition + activeViewTransition
   (jsrun.c calls this with the document object) */
static JSValue nav_active_vt_get(JSContext *ctx,
                                 JSValueConst t)
{
    (void)t;
    if (g_nav.vt.active)
        return JS_DupValue(ctx, g_nav.vt.obj);
    return JS_NULL;
}
void nav_install_document(JSContext *ctx, JSValue doc)
{
    JSAtom at;
    JS_SetPropertyStr(
        ctx, doc, "startViewTransition",
        JS_NewCFunction2(ctx, nav_start_vt,
                         "startViewTransition", 1,
                         JS_CFUNC_generic, 0));
    at = JS_NewAtom(ctx, "activeViewTransition");
    JS_DefinePropertyGetSet(
        ctx, doc, at,
        JS_NewCFunction2(ctx, (JSCFunction *)nav_active_vt_get,
                         "get activeViewTransition", 0,
                         JS_CFUNC_getter, 0),
        JS_UNDEFINED,
        JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
}
