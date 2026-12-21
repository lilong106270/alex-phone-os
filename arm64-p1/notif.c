/* notif.c - NOTIF-S1: Notifications API subset, JS side.
 * The host engine (notification store, shade rendering,
 * permission store + native prompt dialog, persistence)
 * lives in ui.c; this file owns the JS surface:
 *
 *  - Page realm: Notification constructor (title, options
 *    body/tag/icon/badge/data/actions/silent/renotify/
 *    requireInteraction/dir/lang/timestamp), static
 *    permission + requestPermission() (native dialog,
 *    per-origin persisted decision), maxActions,
 *    instance title/body/tag/icon/badge/data/dir/lang/
 *    timestamp/silent/renotify/requireInteraction,
 *    close(), onclick/onclose/onshow/onerror +
 *    addEventListener/removeEventListener.
 *  - ServiceWorkerRegistration (page + worker realms):
 *    showNotification(title, options) -> Promise,
 *    getNotifications({tag}) -> Promise<Notification[]>,
 *    pushManager { subscribe/getSubscription/
 *    permissionState }.
 *  - Push: there is no push service on this system.
 *    pushManager.subscribe() rejects NotSupportedError
 *    and getSubscription() resolves null - stated, not
 *    faked.  No push event is ever fired.
 *  - Permission: secure context only (https or
 *    localhost/127.0.0.1/[::1]); insecure origins read
 *    "denied" and requestPermission resolves "denied"
 *    without a dialog.  DEVICE-S1 permissions.query
 *    "notifications" reflects the same store; "push"
 *    stays denied (no push service).
 *  - Page notifications are removed when the page goes
 *    away (stated); SW notifications persist across
 *    reboot (ui.c kv) and their click/close go to the
 *    worker as notificationclick/notificationclose
 *    (sw.c).  Tag replacement is per origin.
 *  - data is structured-clone-by-JSON (subset stated,
 *    same as SW postMessage).  Actions: at most 2
 *    rendered in the shade; the click event carries
 *    the action name ("" for the card body).  Clicking
 *    does not auto-close (the handler closes, as in
 *    the spec's SW flow); the shade X dismisses and
 *    fires close/notificationclose.
 *
 * Per-page state joins the TAB-S2 live blob via
 * notif_live_table.  Shade taps are queued by ui.c and
 * delivered from notif_tick (js_tick host context) for
 * page notifications; SW events are pumped from the
 * main loop (notif_sw_pump) so they fire even when the
 * browser is not foreground.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "quickjs.h"

typedef unsigned long long u64;
extern void js_host_marker(const char *text);
extern u64 js_host_millis(void);
extern void js_burst_call(void (*fn)(void *), void *arg);
static void notif_noop_burst(void *arg) { (void)arg; }

/* ui.c host bridge */
extern int notif_host_permission(const char *origin);
extern int notif_host_request(const char *origin);
extern int notif_host_prompt_result(void);
extern int notif_host_show(const char *origin,
                           const char *scope, int source,
                           const char *title,
                           const char *body,
                           const char *tag,
                           const char *icon,
                           const char *badge,
                           const char *data_json,
                           const char *actions_json);
extern int notif_host_close_id(int id);
extern int notif_host_list(const char *origin,
                           const char *scope,
                           const char *tag, int *ids,
                           int max);
extern int notif_host_get(int id, char *origin, int ocap,
                          char *scope, int scap,
                          int *source, char *title,
                          int tcap, char *body, int bcap,
                          char *tag, int gcap, char *icon,
                          int icap, char *badge, int dcap,
                          char *data, int jcap);
extern void notif_host_page_gone(const char *origin);
extern int notif_host_take_event(
    int *kind, int *id, int *source, char *scope, int scap,
    char *action, int cap, char *title, int tcap,
    char *body, int bcap, char *tag, int gcap, char *icon,
    int icap, char *badge, int dcap, char *data, int jcap);
/* sw.c: dispatch notificationclick/close to the worker
   owning scope; kind 0 click 1 close */
extern int sw_notif_event_c(const char *scope, int kind,
                            int id, const char *action,
                            const char *title,
                            const char *body,
                            const char *tag,
                            const char *icon,
                            const char *badge,
                            const char *data);
/* sw.c registration info (scope for a reg index) */
extern int sw_reg_info_c(int ri, char *scope, int scap,
                         int *active, int *waiting,
                         int *installing);

#define NOTIF_MAX_PAGE_OBJ 16
#define NOTIF_TITLE_MAX 160
#define NOTIF_BODY_MAX 320
#define NOTIF_TAG_MAX 96
#define NOTIF_URL_MAX 512
#define NOTIF_DATA_MAX 1024

struct notif_page_obj {
    int id; /* host id, 0 = free */
    JSValue obj;
};
struct notif_state {
    JSContext *ctx;
    char origin[320];
    char page_url[NOTIF_URL_MAX];
    int secure;
    struct notif_page_obj objs[NOTIF_MAX_PAGE_OBJ];
    JSValue perm_resolve; /* pending requestPermission */
    JSValue perm_cb;      /* legacy callback form */
};
static struct notif_state g_notif;

static void notif_marker(const char *what, long a)
{
    char buf[96];
    snprintf(buf, sizeof buf, "NOTIF %s %ld", what, a);
    js_host_marker(buf);
}
static const char *perm_name(int p)
{
    return p == 1 ? "granted" : p == 2 ? "denied"
                                       : "default";
}
static JSValue notif_dom_error(JSContext *ctx,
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
static JSValue notif_promise(JSContext *ctx, JSValue val,
                             int reject)
{
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue prom = JS_GetPropertyStr(ctx, glob, "Promise");
    JSValue fn = JS_GetPropertyStr(
        ctx, prom, reject ? "reject" : "resolve");
    JSValue r = JS_Call(ctx, fn, prom, 1, &val);
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, prom);
    JS_FreeValue(ctx, glob);
    JS_FreeValue(ctx, val);
    return r;
}
static void set_str(JSContext *ctx, JSValue o, const char *k,
                    const char *v)
{
    JS_SetPropertyStr(ctx, o, k,
                      JS_NewString(ctx, v ? v : ""));
}
static void set_bool(JSContext *ctx, JSValue o,
                     const char *k, int v)
{
    JS_SetPropertyStr(ctx, o, k, JS_NewBool(ctx, v));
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
/* origin of a URL: scheme://host[:port] */
static void origin_of(const char *url, char *out, int cap)
{
    const char *p = strstr(url, "://");
    int i = 0;
    if (!p) {
        scopy(out, url, cap);
        return;
    }
    p += 3;
    while (url + i < p && i < cap - 1) {
        out[i] = url[i];
        i++;
    }
    while (*p && *p != '/' && *p != '?' && *p != '#' &&
           i < cap - 1)
        out[i++] = *p++;
    out[i] = 0;
}
static int url_secure(const char *url)
{
    return url &&
           (!strncmp(url, "https://", 8) ||
            strstr(url, "://127.0.0.1") ||
            strstr(url, "://localhost") ||
            strstr(url, "://[::1]"));
}
/* resolve ref against base (subset: absolute, //host,
   /path, relative dir) - enough for icon/badge URLs */
static void resolve_url(const char *base, const char *ref,
                        char *out, int cap)
{
    const char *p;
    if (!ref || !ref[0]) {
        out[0] = 0;
        return;
    }
    if (strstr(ref, "://") || !strncmp(ref, "data:", 5)) {
        scopy(out, ref, cap);
        return;
    }
    if (ref[0] == '/' && ref[1] == '/') {
        p = strstr(base, "://");
        if (p) {
            snprintf(out, (size_t)cap, "%.*s:%s",
                     (int)(p - base), base, ref);
            return;
        }
        scopy(out, ref, cap);
        return;
    }
    {
        char org[320];
        origin_of(base, org, sizeof org);
        if (ref[0] == '/') {
            snprintf(out, (size_t)cap, "%s%s", org, ref);
            return;
        }
        /* relative to base directory */
        p = strrchr(base, '/');
        if (p && p > base + 8)
            snprintf(out, (size_t)cap, "%.*s/%s",
                     (int)(p - base), base, ref);
        else
            snprintf(out, (size_t)cap, "%s/%s", org, ref);
    }
}

/* ---------- options parsing ---------- */
struct notif_opts {
    char body[NOTIF_BODY_MAX];
    char tag[NOTIF_TAG_MAX];
    char icon[NOTIF_URL_MAX];
    char badge[NOTIF_URL_MAX];
    char data[NOTIF_DATA_MAX];
    char actions[512]; /* JSON [{action,title}] */
    char dir[16];
    char lang[32];
    int silent, renotify, require_interaction;
    double timestamp;
    int has_timestamp;
};
static void opt_str(JSContext *ctx, JSValue o,
                    const char *k, char *dst, int cap)
{
    JSValue v = JS_GetPropertyStr(ctx, o, k);
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) {
            scopy(dst, s, cap);
            JS_FreeCString(ctx, s);
        }
    }
    JS_FreeValue(ctx, v);
}
static int opt_bool(JSContext *ctx, JSValue o, const char *k)
{
    JSValue v = JS_GetPropertyStr(ctx, o, k);
    int r = JS_ToBool(ctx, v);
    JS_FreeValue(ctx, v);
    return r > 0;
}
static void parse_opts(JSContext *ctx, JSValueConst ov,
                       const char *base,
                       struct notif_opts *o)
{
    char raw[NOTIF_URL_MAX];
    memset(o, 0, sizeof *o);
    scopy(o->dir, "auto", sizeof o->dir);
    scopy(o->data, "null", sizeof o->data);
    scopy(o->actions, "[]", sizeof o->actions);
    if (!JS_IsObject(ov))
        return;
    opt_str(ctx, ov, "body", o->body, sizeof o->body);
    opt_str(ctx, ov, "tag", o->tag, sizeof o->tag);
    raw[0] = 0;
    opt_str(ctx, ov, "icon", raw, sizeof raw);
    resolve_url(base, raw, o->icon, sizeof o->icon);
    raw[0] = 0;
    opt_str(ctx, ov, "badge", raw, sizeof raw);
    resolve_url(base, raw, o->badge, sizeof o->badge);
    opt_str(ctx, ov, "dir", o->dir, sizeof o->dir);
    opt_str(ctx, ov, "lang", o->lang, sizeof o->lang);
    o->silent = opt_bool(ctx, ov, "silent");
    o->renotify = opt_bool(ctx, ov, "renotify");
    o->require_interaction =
        opt_bool(ctx, ov, "requireInteraction");
    {
        JSValue v = JS_GetPropertyStr(ctx, ov, "timestamp");
        if (JS_IsNumber(v)) {
            JS_ToFloat64(ctx, &o->timestamp, v);
            o->has_timestamp = 1;
        }
        JS_FreeValue(ctx, v);
    }
    {
        JSValue v = JS_GetPropertyStr(ctx, ov, "data");
        if (!JS_IsUndefined(v)) {
            JSValue j = JS_JSONStringify(ctx, v,
                                         JS_UNDEFINED,
                                         JS_UNDEFINED);
            const char *s = JS_ToCString(ctx, j);
            if (s)
                scopy(o->data, s, sizeof o->data);
            if (s)
                JS_FreeCString(ctx, s);
            JS_FreeValue(ctx, j);
        }
        JS_FreeValue(ctx, v);
    }
    {
        JSValue v = JS_GetPropertyStr(ctx, ov, "actions");
        if (JS_IsArray(ctx, v)) {
            JSValue j = JS_JSONStringify(ctx, v,
                                         JS_UNDEFINED,
                                         JS_UNDEFINED);
            const char *s = JS_ToCString(ctx, j);
            if (s)
                scopy(o->actions, s, sizeof o->actions);
            if (s)
                JS_FreeCString(ctx, s);
            JS_FreeValue(ctx, j);
        }
        JS_FreeValue(ctx, v);
    }
}

/* ---------- Notification object ---------- */
static JSClassID notif_class_id;
struct notif_obj {
    int id; /* host id or 0 */
    char title[NOTIF_TITLE_MAX];
    char body[NOTIF_BODY_MAX];
    char tag[NOTIF_TAG_MAX];
    char icon[NOTIF_URL_MAX];
    char badge[NOTIF_URL_MAX];
    char data[NOTIF_DATA_MAX];
    char dir[16];
    char lang[32];
    int silent, renotify, require_interaction;
    double timestamp;
};
static void notif_finalizer(JSRuntime *rt, JSValue val)
{
    struct notif_obj *n =
        JS_GetOpaque(val, notif_class_id);
    (void)rt;
    if (n)
        free(n);
}
static struct notif_obj *obj_self(JSValueConst v)
{
    return JS_GetOpaque(v, notif_class_id);
}
static JSValue notif_close_fn(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    struct notif_obj *n = obj_self(t);
    (void)argc; (void)argv;
    if (n && n->id > 0) {
        notif_host_close_id(n->id);
        notif_marker("close", n->id);
    }
    return JS_UNDEFINED;
}
static JSValue notif_add_listener(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    JSValue bag, arr, lv;
    const char *type;
    int len = 0;
    if (argc < 2 || !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    bag = JS_GetPropertyStr(ctx, t, "__nl");
    if (!JS_IsObject(bag)) {
        JS_FreeValue(ctx, bag);
        bag = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, t, "__nl",
                          JS_DupValue(ctx, bag));
    }
    arr = JS_GetPropertyStr(ctx, bag, type);
    if (!JS_IsArray(ctx, arr)) {
        JS_FreeValue(ctx, arr);
        arr = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, bag, type,
                          JS_DupValue(ctx, arr));
    }
    lv = JS_GetPropertyStr(ctx, arr, "length");
    JS_ToInt32(ctx, &len, lv);
    JS_FreeValue(ctx, lv);
    JS_SetPropertyUint32(ctx, arr, (uint32_t)len,
                         JS_DupValue(ctx, argv[1]));
    JS_FreeValue(ctx, arr);
    JS_FreeValue(ctx, bag);
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static JSValue notif_remove_listener(JSContext *ctx,
                                     JSValueConst t,
                                     int argc,
                                     JSValueConst *argv)
{
    JSValue bag, arr, lv;
    const char *type;
    int len = 0, i;
    if (argc < 2)
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    bag = JS_GetPropertyStr(ctx, t, "__nl");
    if (JS_IsObject(bag)) {
        arr = JS_GetPropertyStr(ctx, bag, type);
        if (JS_IsArray(ctx, arr)) {
            lv = JS_GetPropertyStr(ctx, arr, "length");
            JS_ToInt32(ctx, &len, lv);
            JS_FreeValue(ctx, lv);
            for (i = 0; i < len; i++) {
                JSValue fn = JS_GetPropertyUint32(
                    ctx, arr, (uint32_t)i);
                if (JS_VALUE_GET_PTR(fn) ==
                    JS_VALUE_GET_PTR(argv[1]))
                    JS_SetPropertyUint32(ctx, arr,
                                         (uint32_t)i,
                                         JS_NULL);
                JS_FreeValue(ctx, fn);
            }
        }
        JS_FreeValue(ctx, arr);
    }
    JS_FreeValue(ctx, bag);
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
#define NOTIF_GETTER(field)                                     \
    static JSValue notif_get_##field(JSContext *ctx,           \
                                     JSValueConst t)            \
    {                                                           \
        struct notif_obj *n = obj_self(t);                      \
        return JS_NewString(ctx, n ? n->field : "");            \
    }
NOTIF_GETTER(title)
NOTIF_GETTER(body)
NOTIF_GETTER(tag)
NOTIF_GETTER(icon)
NOTIF_GETTER(badge)
NOTIF_GETTER(dir)
NOTIF_GETTER(lang)
static JSValue notif_get_data(JSContext *ctx,
                              JSValueConst t)
{
    struct notif_obj *n = obj_self(t);
    if (!n)
        return JS_NULL;
    return JS_ParseJSON(ctx, n->data, strlen(n->data),
                        "notification.data");
}
static JSValue notif_get_timestamp(JSContext *ctx,
                                   JSValueConst t)
{
    struct notif_obj *n = obj_self(t);
    return JS_NewFloat64(ctx, n ? n->timestamp : 0);
}
#define NOTIF_BGETTER(field)                                    \
    static JSValue notif_get_##field(JSContext *ctx,           \
                                     JSValueConst t)            \
    {                                                           \
        struct notif_obj *n = obj_self(t);                      \
        return JS_NewBool(ctx, n ? n->field : 0);               \
    }
NOTIF_BGETTER(silent)
NOTIF_BGETTER(renotify)
NOTIF_BGETTER(require_interaction)
static const JSCFunctionListEntry notif_proto[] = {
    JS_CGETSET_DEF("title", notif_get_title, 0),
    JS_CGETSET_DEF("body", notif_get_body, 0),
    JS_CGETSET_DEF("tag", notif_get_tag, 0),
    JS_CGETSET_DEF("icon", notif_get_icon, 0),
    JS_CGETSET_DEF("badge", notif_get_badge, 0),
    JS_CGETSET_DEF("dir", notif_get_dir, 0),
    JS_CGETSET_DEF("lang", notif_get_lang, 0),
    JS_CGETSET_DEF("data", notif_get_data, 0),
    JS_CGETSET_DEF("timestamp", notif_get_timestamp, 0),
    JS_CGETSET_DEF("silent", notif_get_silent, 0),
    JS_CGETSET_DEF("renotify", notif_get_renotify, 0),
    JS_CGETSET_DEF("requireInteraction",
                   notif_get_require_interaction, 0),
    JS_CFUNC_DEF("close", 0, notif_close_fn),
    JS_CFUNC_DEF("addEventListener", 2,
                 notif_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 notif_remove_listener),
};
static void notif_ensure_class(JSContext *ctx,
                               JSRuntime *rt)
{
    JSValue proto;
    JSClassDef def;
    if (!notif_class_id)
        JS_NewClassID(&notif_class_id);
    /* class registration is per-runtime (page realm and
       each worker realm register the same global id;
       SW-S1 classes precedent - JS_GetClassProto cannot
       probe an unregistered runtime) */
    memset(&def, 0, sizeof def);
    def.class_name = "Notification";
    def.finalizer = notif_finalizer;
    JS_NewClass(rt, notif_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, notif_proto,
        (int)(sizeof notif_proto / sizeof notif_proto[0]));
    JS_SetClassProto(ctx, notif_class_id, proto);
}
/* build a Notification object from fields (no host show) */
static JSValue notif_wrap(JSContext *ctx, int id,
                          const char *title,
                          const struct notif_opts *o)
{
    struct notif_obj *n = calloc(1, sizeof *n);
    JSValue v;
    if (!n)
        return JS_EXCEPTION;
    n->id = id;
    scopy(n->title, title, sizeof n->title);
    scopy(n->body, o->body, sizeof n->body);
    scopy(n->tag, o->tag, sizeof n->tag);
    scopy(n->icon, o->icon, sizeof n->icon);
    scopy(n->badge, o->badge, sizeof n->badge);
    scopy(n->data, o->data, sizeof n->data);
    scopy(n->dir, o->dir, sizeof n->dir);
    scopy(n->lang, o->lang, sizeof n->lang);
    n->silent = o->silent;
    n->renotify = o->renotify;
    n->require_interaction = o->require_interaction;
    n->timestamp = o->has_timestamp
                       ? o->timestamp
                       : (double)js_host_millis() +
                             1763942400000.0;
    v = JS_NewObjectClass(ctx, notif_class_id);
    JS_SetOpaque(v, n);
    JS_SetPropertyStr(ctx, v, "onclick", JS_NULL);
    JS_SetPropertyStr(ctx, v, "onclose", JS_NULL);
    JS_SetPropertyStr(ctx, v, "onshow", JS_NULL);
    JS_SetPropertyStr(ctx, v, "onerror", JS_NULL);
    JS_SetPropertyStr(ctx, v, "actions",
                      JS_ParseJSON(ctx, o->actions,
                                   strlen(o->actions),
                                   "actions"));
    return v;
}
static void notif_fire_on(JSContext *ctx, JSValue target,
                          const char *type)
{
    JSValue bag, arr, ev, on, lv;
    char onname[32];
    int len = 0, i;
    ev = JS_NewObject(ctx);
    set_str(ctx, ev, "type", type);
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, target));
    set_bool(ctx, ev, "bubbles", 0);
    set_bool(ctx, ev, "cancelable", 0);
    set_bool(ctx, ev, "isTrusted", 1);
    bag = JS_GetPropertyStr(ctx, target, "__nl");
    if (JS_IsObject(bag)) {
        arr = JS_GetPropertyStr(ctx, bag, type);
        if (JS_IsArray(ctx, arr)) {
            lv = JS_GetPropertyStr(ctx, arr, "length");
            JS_ToInt32(ctx, &len, lv);
            JS_FreeValue(ctx, lv);
            for (i = 0; i < len; i++) {
                JSValue fn = JS_GetPropertyUint32(
                    ctx, arr, (uint32_t)i);
                if (JS_IsFunction(ctx, fn)) {
                    JSValue r = JS_Call(ctx, fn, target,
                                        1, &ev);
                    JS_FreeValue(ctx, r);
                }
                JS_FreeValue(ctx, fn);
            }
        }
        JS_FreeValue(ctx, arr);
    }
    JS_FreeValue(ctx, bag);
    snprintf(onname, sizeof onname, "on%s", type);
    on = JS_GetPropertyStr(ctx, target, onname);
    if (JS_IsFunction(ctx, on)) {
        JSValue r = JS_Call(ctx, on, target, 1, &ev);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, on);
    JS_FreeValue(ctx, ev);
}

/* ---------- page realm ---------- */
static int page_perm(void)
{
    if (!g_notif.secure)
        return 2;
    return notif_host_permission(g_notif.origin);
}
static JSValue notif_ctor(JSContext *ctx,
                          JSValueConst new_target,
                          int argc, JSValueConst *argv)
{
    const char *title;
    struct notif_opts o;
    JSValue v;
    int id = 0, i;
    (void)new_target;
    if (argc < 1)
        return JS_ThrowTypeError(
            ctx, "Notification requires a title");
    title = JS_ToCString(ctx, argv[0]);
    if (!title)
        return JS_EXCEPTION;
    parse_opts(ctx, argc >= 2 ? argv[1] : JS_UNDEFINED,
               g_notif.page_url, &o);
    if (page_perm() == 1) {
        id = notif_host_show(g_notif.origin, "", 0, title,
                             o.body, o.tag, o.icon, o.badge,
                             o.data, o.actions);
        notif_marker("show", id);
    } else {
        notif_marker("show-blocked perm", page_perm());
    }
    v = notif_wrap(ctx, id, title, &o);
    JS_FreeCString(ctx, title);
    if (id > 0) {
        /* track for click/close delivery; a tag replace
           reuses the host id, so replace the mapping */
        for (i = 0; i < NOTIF_MAX_PAGE_OBJ; i++)
            if (g_notif.objs[i].id == id) {
                JS_FreeValue(ctx, g_notif.objs[i].obj);
                g_notif.objs[i].obj = JS_DupValue(ctx, v);
                break;
            }
        if (i == NOTIF_MAX_PAGE_OBJ)
            for (i = 0; i < NOTIF_MAX_PAGE_OBJ; i++)
                if (!g_notif.objs[i].id) {
                    g_notif.objs[i].id = id;
                    g_notif.objs[i].obj =
                        JS_DupValue(ctx, v);
                    break;
                }
    }
    return v;
}
static JSValue notif_perm_get(JSContext *ctx,
                              JSValueConst t)
{
    (void)t;
    return JS_NewString(ctx, perm_name(page_perm()));
}
static JSValue notif_maxactions_get(JSContext *ctx,
                                    JSValueConst t)
{
    (void)t;
    return JS_NewInt32(ctx, 2);
}
static JSValue notif_request_perm(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    JSValue prom, resolve, reject, glob, ctor, pair[2];
    int p;
    (void)t;
    if (argc >= 1 && JS_IsFunction(ctx, argv[0])) {
        if (!JS_IsUndefined(g_notif.perm_cb))
            JS_FreeValue(ctx, g_notif.perm_cb);
        g_notif.perm_cb = JS_DupValue(ctx, argv[0]);
    }
    p = page_perm();
    if (p != 0)
        return notif_promise(
            ctx, JS_NewString(ctx, perm_name(p)), 0);
    /* show the native dialog; settle from notif_tick */
    notif_host_request(g_notif.origin);
    glob = JS_GetGlobalObject(ctx);
    ctor = JS_GetPropertyStr(ctx, glob, "Promise");
    prom = JS_NewPromiseCapability(ctx, pair);
    resolve = pair[0];
    reject = pair[1];
    JS_FreeValue(ctx, reject);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, glob);
    if (!JS_IsUndefined(g_notif.perm_resolve))
        JS_FreeValue(ctx, g_notif.perm_resolve);
    g_notif.perm_resolve = resolve;
    notif_marker("request", 0);
    return prom;
}

/* ---------- registration surface (both realms) ---------- */
/* magic = reg index + 1 */
static int reg_scope(int ri, char *scope, int cap,
                     char *origin, int ocap)
{
    int a, w, ins;
    if (ri < 0 ||
        sw_reg_info_c(ri, scope, cap, &a, &w, &ins) != 0)
        return -1;
    origin_of(scope, origin, ocap);
    return 0;
}
static JSValue reg_show_notification(JSContext *ctx,
                                     JSValueConst t,
                                     int argc,
                                     JSValueConst *argv,
                                     int magic)
{
    char scope[NOTIF_URL_MAX], origin[320];
    const char *title;
    struct notif_opts o;
    int id;
    (void)t;
    if (reg_scope(magic - 1, scope, sizeof scope, origin,
                  sizeof origin) != 0)
        return notif_promise(
            ctx, notif_dom_error(ctx, "TypeError",
                                 "no registration"),
            1);
    if (argc < 1)
        return notif_promise(
            ctx, notif_dom_error(ctx, "TypeError",
                                 "title required"),
            1);
    if (!url_secure(scope) ||
        notif_host_permission(origin) != 1)
        return notif_promise(
            ctx,
            notif_dom_error(ctx, "TypeError",
                            "notification permission "
                            "not granted"),
            1);
    title = JS_ToCString(ctx, argv[0]);
    if (!title)
        return JS_EXCEPTION;
    parse_opts(ctx, argc >= 2 ? argv[1] : JS_UNDEFINED,
               scope, &o);
    id = notif_host_show(origin, scope, 1, title, o.body,
                         o.tag, o.icon, o.badge, o.data,
                         o.actions);
    JS_FreeCString(ctx, title);
    notif_marker("sw-show", id);
    if (id <= 0)
        return notif_promise(
            ctx, notif_dom_error(ctx, "TypeError",
                                 "notification store full"),
            1);
    return notif_promise(ctx, JS_UNDEFINED, 0);
}
static JSValue reg_get_notifications(JSContext *ctx,
                                     JSValueConst t,
                                     int argc,
                                     JSValueConst *argv,
                                     int magic)
{
    char scope[NOTIF_URL_MAX], origin[320];
    char tag[NOTIF_TAG_MAX];
    int ids[16], n, i;
    JSValue arr;
    (void)t;
    tag[0] = 0;
    if (reg_scope(magic - 1, scope, sizeof scope, origin,
                  sizeof origin) != 0)
        return notif_promise(ctx, JS_NewArray(ctx), 0);
    if (argc >= 1 && JS_IsObject(argv[0]))
        opt_str(ctx, argv[0], "tag", tag, sizeof tag);
    n = notif_host_list(origin, scope, tag, ids, 16);
    arr = JS_NewArray(ctx);
    for (i = 0; i < n; i++) {
        char o2[320], s2[NOTIF_URL_MAX], title[NOTIF_TITLE_MAX];
        struct notif_opts o;
        int source;
        memset(&o, 0, sizeof o);
        scopy(o.dir, "auto", sizeof o.dir);
        scopy(o.data, "null", sizeof o.data);
        scopy(o.actions, "[]", sizeof o.actions);
        if (notif_host_get(ids[i], o2, sizeof o2, s2,
                           sizeof s2, &source, title,
                           sizeof title, o.body,
                           sizeof o.body, o.tag,
                           sizeof o.tag, o.icon,
                           sizeof o.icon, o.badge,
                           sizeof o.badge, o.data,
                           sizeof o.data) != 0)
            continue;
        JS_SetPropertyUint32(
            ctx, arr, (uint32_t)i,
            notif_wrap(ctx, ids[i], title, &o));
    }
    notif_marker("getNotifications", n);
    return notif_promise(ctx, arr, 0);
}
/* pushManager: no push service on this system (stated) */
static JSValue push_subscribe(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    notif_marker("push-subscribe-reject", 0);
    return notif_promise(
        ctx,
        notif_dom_error(ctx, "NotSupportedError",
                        "no push service on this system"),
        1);
}
static JSValue push_get_subscription(JSContext *ctx,
                                     JSValueConst t,
                                     int argc,
                                     JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    return notif_promise(ctx, JS_NULL, 0);
}
static JSValue push_permission_state(JSContext *ctx,
                                     JSValueConst t,
                                     int argc,
                                     JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    return notif_promise(ctx, JS_NewString(ctx, "denied"),
                         0);
}
static JSValue make_push_manager(JSContext *ctx)
{
    JSValue pm = JS_NewObject(ctx);
    JS_SetPropertyStr(
        ctx, pm, "subscribe",
        JS_NewCFunction(ctx, push_subscribe, "subscribe",
                        1));
    JS_SetPropertyStr(ctx, pm, "getSubscription",
                      JS_NewCFunction(
                          ctx, push_get_subscription,
                          "getSubscription", 0));
    JS_SetPropertyStr(ctx, pm, "permissionState",
                      JS_NewCFunction(
                          ctx, push_permission_state,
                          "permissionState", 1));
    return pm;
}
/* attach showNotification/getNotifications/pushManager to
   a registration object (page realm from jsrun.c, worker
   realm from sw.c); ri = registration index */
void notif_reg_props(JSContext *ctx, JSRuntime *rt,
                     JSValue reg, int ri)
{
    notif_ensure_class(ctx, rt);
    JS_SetPropertyStr(
        ctx, reg, "showNotification",
        JS_NewCFunctionMagic(ctx, reg_show_notification,
                             "showNotification", 2,
                             JS_CFUNC_generic_magic,
                             ri + 1));
    JS_SetPropertyStr(
        ctx, reg, "getNotifications",
        JS_NewCFunctionMagic(ctx, reg_get_notifications,
                             "getNotifications", 1,
                             JS_CFUNC_generic_magic,
                             ri + 1));
    JS_SetPropertyStr(ctx, reg, "pushManager",
                      make_push_manager(ctx));
}
/* build a Notification object in a worker realm for the
   notificationclick/close event (sw.c) from the host
   snapshot (close fires after removal) */
JSValue notif_wrap_snapshot(JSContext *ctx, JSRuntime *rt,
                            int id, const char *title,
                            const char *body,
                            const char *tag,
                            const char *icon,
                            const char *badge,
                            const char *data)
{
    struct notif_opts o;
    notif_ensure_class(ctx, rt);
    memset(&o, 0, sizeof o);
    scopy(o.dir, "auto", sizeof o.dir);
    scopy(o.actions, "[]", sizeof o.actions);
    scopy(o.body, body, sizeof o.body);
    scopy(o.tag, tag, sizeof o.tag);
    scopy(o.icon, icon, sizeof o.icon);
    scopy(o.badge, badge, sizeof o.badge);
    scopy(o.data, data && data[0] ? data : "null",
          sizeof o.data);
    return notif_wrap(ctx, id, title, &o);
}

/* ---------- tick / lifecycle ---------- */
/* SW event pump: called from the ui.c main loop every
   pass so notificationclick/close reach the worker even
   when the browser is not foreground.  Page events stay
   queued until notif_tick (page ctx alive + foreground
   discipline, like timers).  The host queue is shared,
   so page events are re-queued through a small local
   ring when seen here first. */
#define NOTIF_EVQ_MAX 16
static struct {
    int kind, id;
    char action[64];
} g_page_evq[NOTIF_EVQ_MAX];
static int g_page_evq_n;
void notif_sw_pump(void)
{
    int kind, id, source, guard = 0;
    char action[64], scope[NOTIF_URL_MAX];
    char title[NOTIF_TITLE_MAX], body[NOTIF_BODY_MAX];
    char tag[NOTIF_TAG_MAX], icon[NOTIF_URL_MAX];
    char badge[NOTIF_URL_MAX], data[NOTIF_DATA_MAX];
    while (guard++ < 32 &&
           notif_host_take_event(
               &kind, &id, &source, scope, sizeof scope,
               action, sizeof action, title, sizeof title,
               body, sizeof body, tag, sizeof tag, icon,
               sizeof icon, badge, sizeof badge, data,
               sizeof data)) {
        if (source == 1) {
            /* SW notification: kind 1 click 2 close */
            sw_notif_event_c(scope, kind == 2 ? 1 : 0, id,
                             action, title, body, tag,
                             icon, badge, data);
            notif_marker("sw-event", kind);
        } else if (g_page_evq_n < NOTIF_EVQ_MAX) {
            g_page_evq[g_page_evq_n].kind = kind;
            g_page_evq[g_page_evq_n].id = id;
            scopy(g_page_evq[g_page_evq_n].action, action,
                  64);
            g_page_evq_n++;
        }
    }
}
void notif_tick(void)
{
    int i;
    if (!g_notif.ctx)
        return;
    /* permission dialog settled? */
    if (!JS_IsUndefined(g_notif.perm_resolve) ||
        !JS_IsUndefined(g_notif.perm_cb)) {
        int r = notif_host_prompt_result();
        if (r >= 0) {
            JSValue name =
                JS_NewString(g_notif.ctx, perm_name(r));
            notif_marker("perm-settled", r);
            if (!JS_IsUndefined(g_notif.perm_resolve)) {
                JSValue arg = JS_DupValue(g_notif.ctx,
                                          name);
                JSValue res = JS_Call(
                    g_notif.ctx, g_notif.perm_resolve,
                    JS_UNDEFINED, 1, &arg);
                JS_FreeValue(g_notif.ctx, res);
                JS_FreeValue(g_notif.ctx, arg);
                JS_FreeValue(g_notif.ctx,
                             g_notif.perm_resolve);
                g_notif.perm_resolve = JS_UNDEFINED;
            }
            if (!JS_IsUndefined(g_notif.perm_cb)) {
                JSValue arg = JS_DupValue(g_notif.ctx,
                                          name);
                JSValue res = JS_Call(
                    g_notif.ctx, g_notif.perm_cb,
                    JS_UNDEFINED, 1, &arg);
                JS_FreeValue(g_notif.ctx, res);
                JS_FreeValue(g_notif.ctx, arg);
                JS_FreeValue(g_notif.ctx, g_notif.perm_cb);
                g_notif.perm_cb = JS_UNDEFINED;
            }
            JS_FreeValue(g_notif.ctx, name);
            /* pump microtasks so .then runs promptly
               (ANIMAPI-S1 precedent) */
            js_burst_call(notif_noop_burst, 0);
        }
    }
    /* page click/close delivery */
    for (i = 0; i < g_page_evq_n; i++) {
        int id = g_page_evq[i].id, j;
        for (j = 0; j < NOTIF_MAX_PAGE_OBJ; j++)
            if (g_notif.objs[j].id == id) {
                notif_fire_on(g_notif.ctx,
                              g_notif.objs[j].obj,
                              g_page_evq[i].kind == 1
                                  ? "click"
                                  : "close");
                notif_marker("page-event",
                             g_page_evq[i].kind);
                if (g_page_evq[i].kind == 2) {
                    JS_FreeValue(g_notif.ctx,
                                 g_notif.objs[j].obj);
                    g_notif.objs[j].id = 0;
                    g_notif.objs[j].obj = JS_UNDEFINED;
                }
                break;
            }
    }
    if (g_page_evq_n)
        js_burst_call(notif_noop_burst, 0);
    g_page_evq_n = 0;
}
void notif_end_page(void)
{
    int i;
    if (g_notif.ctx) {
        for (i = 0; i < NOTIF_MAX_PAGE_OBJ; i++)
            if (g_notif.objs[i].id)
                JS_FreeValue(g_notif.ctx,
                             g_notif.objs[i].obj);
        if (!JS_IsUndefined(g_notif.perm_resolve))
            JS_FreeValue(g_notif.ctx,
                         g_notif.perm_resolve);
        if (!JS_IsUndefined(g_notif.perm_cb))
            JS_FreeValue(g_notif.ctx, g_notif.perm_cb);
        /* page notifications die with the page (stated);
           SW notifications persist in the host store */
        if (g_notif.origin[0])
            notif_host_page_gone(g_notif.origin);
    }
    memset(&g_notif, 0, sizeof g_notif);
    g_notif.perm_resolve = JS_UNDEFINED;
    g_notif.perm_cb = JS_UNDEFINED;
    for (i = 0; i < NOTIF_MAX_PAGE_OBJ; i++)
        g_notif.objs[i].obj = JS_UNDEFINED;
}
void *notif_live_table(int *size)
{
    *size = (int)sizeof g_notif;
    return &g_notif;
}
void notif_install(JSContext *ctx, JSRuntime *rt,
                   JSValue glob, const char *url)
{
    JSValue ctor, proto;
    JSAtom at;
    memset(&g_notif, 0, sizeof g_notif);
    g_notif.ctx = ctx;
    g_notif.perm_resolve = JS_UNDEFINED;
    g_notif.perm_cb = JS_UNDEFINED;
    {
        int i;
        for (i = 0; i < NOTIF_MAX_PAGE_OBJ; i++)
            g_notif.objs[i].obj = JS_UNDEFINED;
    }
    scopy(g_notif.page_url, url ? url : "",
          sizeof g_notif.page_url);
    origin_of(g_notif.page_url, g_notif.origin,
              sizeof g_notif.origin);
    g_notif.secure = url_secure(url);
    notif_ensure_class(ctx, rt);
    ctor = JS_NewCFunction2(ctx, notif_ctor, "Notification",
                            2, JS_CFUNC_constructor, 0);
    proto = JS_GetClassProto(ctx, notif_class_id);
    JS_SetPropertyStr(ctx, ctor, "prototype", proto);
    at = JS_NewAtom(ctx, "permission");
    JS_DefinePropertyGetSet(
        ctx, ctor, at,
        JS_NewCFunction2(ctx, (JSCFunction *)notif_perm_get,
                         "get permission", 0,
                         JS_CFUNC_getter, 0),
        JS_UNDEFINED,
        JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
    at = JS_NewAtom(ctx, "maxActions");
    JS_DefinePropertyGetSet(
        ctx, ctor, at,
        JS_NewCFunction2(
            ctx, (JSCFunction *)notif_maxactions_get,
            "get maxActions", 0, JS_CFUNC_getter, 0),
        JS_UNDEFINED,
        JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
    JS_SetPropertyStr(ctx, ctor, "requestPermission",
                      JS_NewCFunction(
                          ctx, notif_request_perm,
                          "requestPermission", 1));
    JS_SetPropertyStr(ctx, glob, "Notification", ctor);
    /* PushManager / PushSubscription constructors:
       absent (no push service, stated) */
    notif_marker("install", page_perm());
}
