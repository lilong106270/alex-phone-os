/* bgsync.c - BGSYNC-S1: Background Sync / Periodic
 * Background Sync / Background Fetch / Badging subset,
 * JS side.  The host engine (tag stores, download
 * engine into the DL region, shade progress card,
 * launcher badge rendering, persistence) lives in
 * ui.c; this file owns the JS surface:
 *
 *  - registration.sync { register(tag), getTags() }
 *    (page + worker realms).  A registered tag fires a
 *    "sync" event (tag, lastChance, waitUntil) at the
 *    scope's active worker from the ui.c main-loop pump
 *    as soon as the device is online; while offline the
 *    tag stays queued (persisted) and fires when
 *    connectivity returns.  waitUntil rejection retries
 *    with a stated 3 s backoff, at most 3 attempts, the
 *    last with lastChance=true, then the tag drops.
 *  - registration.periodicSync { register(tag,
 *    {minInterval}), getTags(), unregister(tag) }.
 *    Permission is granted in a secure context (no
 *    prompt UI, stated; DEVICE-S1 permissions.query
 *    reflects the same).  minInterval is clamped to a
 *    stated 10 s floor (accelerated subset clock; real
 *    browsers enforce ~12 h + engagement), default
 *    12 h.  "periodicsync" fires from the same pump
 *    when due and online; the next slot is scheduled
 *    regardless of waitUntil outcome (stated).
 *  - registration.backgroundFetch { fetch(id,
 *    requests, options), get(id), getIds() }.
 *    BackgroundFetchRegistration { id, title,
 *    downloaded, total, result, failureReason,
 *    onprogress, addEventListener("progress"),
 *    abort(), match(), matchAll(), records() }.
 *    Downloads run in the host engine one 16 KiB Range
 *    chunk per main-loop pass into the DL-S2 region
 *    (Files app sees the records; partials resume from
 *    there), progress events per chunk, and
 *    backgroundfetchsuccess/fail/abort/click events to
 *    the worker (click = shade progress card tap).
 *    failureReason: "" / "aborted" / "bad-status" /
 *    "fetch-error" / "quota-exceeded" (DL caps: 32
 *    records, 1.5 MiB each) / "download-total-exceeded".
 *    At most 4 registrations, 4 requests each; only
 *    GET (stated).  Registrations persist; one still
 *    in flight at shutdown reloads as
 *    failure/"aborted" (stated, no cross-reboot
 *    resume; the DL partial itself persists).
 *    records() responseReady resolves a Response whose
 *    body is the DL record materialized as text
 *    (<= 256 KiB; larger rejects NotSupportedError,
 *    stated).
 *  - navigator.setAppBadge(contents?) /
 *    clearAppBadge() (page realm) and the same on the
 *    worker navigator.  Secure context only.  The
 *    badge renders on the launcher icon of the
 *    installed PWA for the origin when one exists,
 *    otherwise on the browser icon (stated
 *    approximation: the spec badges the web app; a
 *    not-installed origin has no icon of its own).
 *    No argument = flag dot, 0 = clear, >99 renders
 *    "99+".  Badges persist per origin.
 *
 * Per-page state joins the TAB-S2 live blob via
 * bgsync_live_table.  Page progress delivery runs from
 * bgsync_tick (js_tick host context); SW events are
 * dispatched by the ui.c pump directly (sw.c), so they
 * fire even when the browser is not foreground.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "quickjs.h"

typedef unsigned long long u64;
extern void js_host_marker(const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);
static void bgsync_noop_burst(void *arg) { (void)arg; }

/* ui.c host bridge */
extern int bgsync_host_sync_register(int ri,
                                     const char *tag);
extern int bgsync_host_sync_tags(int ri, char *out,
                                 int cap);
extern int bgsync_host_periodic_register(
    int ri, const char *tag, long long min_interval_ms);
extern int bgsync_host_periodic_tags(int ri, char *out,
                                     int cap);
extern int bgsync_host_periodic_unregister(
    int ri, const char *tag);
extern int bgsync_host_fetch(
    int ri, const char *id, const char *urls_nl,
    const char *title, unsigned long long download_total);
extern int bgsync_host_fetch_get(int ri, const char *id);
extern int bgsync_host_fetch_ids(int ri, char *out,
                                 int cap);
extern int bgsync_host_fetch_info(
    int idx, char *id, int idcap, char *title, int tcap,
    unsigned long long *downloaded,
    unsigned long long *total, int *result, char *reason,
    int rcap, int *nrec);
extern int bgsync_host_fetch_record(int idx, int rec,
                                    char *url, int ucap,
                                    int *done);
extern int bgsync_host_dl_read(int idx, int rec, char *buf,
                               int cap);
extern int bgsync_host_fetch_abort(int idx);
extern int bgsync_host_badge(const char *origin, int count);
extern int bgsync_host_take_event(int *kind, int *idx);
/* sw.c registration info (scope/origin for a reg index) */
extern int sw_reg_info_c(int ri, char *scope, int scap,
                         int *active, int *waiting,
                         int *installing);
/* jsrun.c: full-body Response (page realm) */
extern JSValue js_bgsync_response(JSContext *ctx,
                                  const char *body,
                                  int blen,
                                  const char *url);

#define BGSYNC_MAX_WRAP 4
#define BGSYNC_MAX_REC 4
#define BGSYNC_BODY_CAP (256 * 1024)

struct bgsync_wrap {
    int idx; /* host slot, -1 = free */
    JSValue obj;
    JSValue listeners[8];
    int nlisteners;
    /* pending responseReady resolvers per record */
    JSValue resolvers[BGSYNC_MAX_REC];
    int resolver_set[BGSYNC_MAX_REC];
};
struct bgsync_state {
    JSContext *ctx;
    char origin[320];
    char page_url[512];
    int secure;
    struct bgsync_wrap wraps[BGSYNC_MAX_WRAP];
};
static struct bgsync_state g_bgsync;

static void bgsync_marker(const char *what, long a)
{
    char buf[96];
    snprintf(buf, sizeof buf, "BGSYNC %s %ld", what, a);
    js_host_marker(buf);
}
static JSValue bgsync_dom_error(JSContext *ctx,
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
static JSValue bgsync_promise(JSContext *ctx, JSValue val,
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
static void resolve_url(const char *base, const char *ref,
                        char *out, int cap)
{
    const char *p;
    if (!ref || !ref[0]) {
        out[0] = 0;
        return;
    }
    if (strstr(ref, "://")) {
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
        p = strrchr(base, '/');
        if (p && p > base + 8)
            snprintf(out, (size_t)cap, "%.*s/%s",
                     (int)(p - base), base, ref);
        else
            snprintf(out, (size_t)cap, "%s/%s", org, ref);
    }
}
/* scope + origin for a registration index; 0 ok */
static int reg_scope_origin(int ri, char *scope, int scap,
                            char *origin, int ocap)
{
    int a, w, i;
    if (sw_reg_info_c(ri, scope, scap, &a, &w, &i) != 0)
        return -1;
    origin_of(scope, origin, ocap);
    return 0;
}
/* newline-joined host list -> JS string array */
static JSValue list_to_array(JSContext *ctx, const char *buf)
{
    JSValue arr = JS_NewArray(ctx);
    int n = 0;
    const char *p = buf;
    while (*p) {
        const char *e = strchr(p, '\n');
        int len = e ? (int)(e - p) : (int)strlen(p);
        if (len > 0)
            JS_SetPropertyUint32(
                ctx, arr, (uint32_t)n++,
                JS_NewStringLen(ctx, p, (size_t)len));
        if (!e)
            break;
        p = e + 1;
    }
    return arr;
}

/* ---------- badging ---------- */
/* count: -2 clear, -1 flag, >=0 number (0 clears) */
static JSValue badge_apply(JSContext *ctx,
                           const char *origin, int count)
{
    int target;
    if (!url_secure(origin))
        return bgsync_promise(
            ctx,
            bgsync_dom_error(
                ctx, "NotSupportedError",
                "badging requires a secure context"),
            1);
    target = bgsync_host_badge(origin, count);
    bgsync_marker("badge", target);
    return bgsync_promise(ctx, JS_UNDEFINED, 0);
}
static JSValue page_set_badge(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    (void)t;
    if (argc < 1 || JS_IsUndefined(argv[0]))
        return badge_apply(ctx, g_bgsync.origin, -1);
    {
        double d = 0;
        JS_ToFloat64(ctx, &d, argv[0]);
        if (d < 0)
            d = 0;
        if (d > 1000000)
            d = 1000000;
        return badge_apply(ctx, g_bgsync.origin, (int)d);
    }
}
static JSValue page_clear_badge(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    return badge_apply(ctx, g_bgsync.origin, -2);
}
/* worker realm: magic = ri + 1 */
static JSValue sw_set_badge(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv,
                            int magic)
{
    char scope[512], origin[320];
    (void)t;
    if (reg_scope_origin(magic - 1, scope, sizeof scope,
                         origin, sizeof origin) != 0)
        return bgsync_promise(
            ctx,
            bgsync_dom_error(ctx, "InvalidStateError",
                             "no registration"),
            1);
    if (argc < 1 || JS_IsUndefined(argv[0]))
        return badge_apply(ctx, origin, -1);
    {
        double d = 0;
        JS_ToFloat64(ctx, &d, argv[0]);
        if (d < 0)
            d = 0;
        if (d > 1000000)
            d = 1000000;
        return badge_apply(ctx, origin, (int)d);
    }
}
static JSValue sw_clear_badge(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv, int magic)
{
    char scope[512], origin[320];
    (void)t; (void)argc; (void)argv;
    if (reg_scope_origin(magic - 1, scope, sizeof scope,
                         origin, sizeof origin) != 0)
        return bgsync_promise(
            ctx,
            bgsync_dom_error(ctx, "InvalidStateError",
                             "no registration"),
            1);
    return badge_apply(ctx, origin, -2);
}
void bgsync_sw_nav(JSContext *ctx, JSRuntime *rt,
                   JSValue nav, int ri)
{
    (void)rt;
    JS_SetPropertyStr(
        ctx, nav, "setAppBadge",
        JS_NewCFunctionMagic(ctx, sw_set_badge,
                             "setAppBadge", 1,
                             JS_CFUNC_generic_magic,
                             ri + 1));
    JS_SetPropertyStr(
        ctx, nav, "clearAppBadge",
        JS_NewCFunctionMagic(ctx, sw_clear_badge,
                             "clearAppBadge", 0,
                             JS_CFUNC_generic_magic,
                             ri + 1));
}

/* ---------- sync / periodicSync ---------- */
static JSValue sync_register(JSContext *ctx, JSValueConst t,
                             int argc,
                             JSValueConst *argv,
                             int magic)
{
    const char *tag;
    int rc;
    (void)t;
    if (argc < 1 || !JS_IsString(argv[0]))
        return bgsync_promise(
            ctx,
            bgsync_dom_error(ctx, "TypeError",
                             "sync tag required"),
            1);
    tag = JS_ToCString(ctx, argv[0]);
    rc = bgsync_host_sync_register(magic - 1,
                                   tag ? tag : "");
    if (tag)
        JS_FreeCString(ctx, tag);
    bgsync_marker("sync-register", rc);
    if (rc != 0)
        return bgsync_promise(
            ctx,
            bgsync_dom_error(ctx, "QuotaExceededError",
                             "sync tag store full"),
            1);
    return bgsync_promise(ctx, JS_UNDEFINED, 0);
}
static JSValue sync_get_tags(JSContext *ctx, JSValueConst t,
                             int argc,
                             JSValueConst *argv,
                             int magic)
{
    static char buf[2048];
    int n;
    (void)t; (void)argc; (void)argv;
    n = bgsync_host_sync_tags(magic - 1, buf, sizeof buf);
    bgsync_marker("sync-tags", n);
    return bgsync_promise(ctx, list_to_array(ctx, buf), 0);
}
static JSValue periodic_register(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv,
                                 int magic)
{
    const char *tag;
    double min_interval = -1;
    int rc;
    (void)t;
    if (argc < 1 || !JS_IsString(argv[0]))
        return bgsync_promise(
            ctx,
            bgsync_dom_error(ctx, "TypeError",
                             "periodic sync tag required"),
            1);
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[1],
                                      "minInterval");
        if (JS_IsNumber(v))
            JS_ToFloat64(ctx, &min_interval, v);
        JS_FreeValue(ctx, v);
    }
    tag = JS_ToCString(ctx, argv[0]);
    rc = bgsync_host_periodic_register(
        magic - 1, tag ? tag : "",
        (long long)min_interval);
    if (tag)
        JS_FreeCString(ctx, tag);
    bgsync_marker("periodic-register", rc);
    if (rc != 0)
        return bgsync_promise(
            ctx,
            bgsync_dom_error(ctx, "QuotaExceededError",
                             "periodic sync store full"),
            1);
    return bgsync_promise(ctx, JS_UNDEFINED, 0);
}
static JSValue periodic_get_tags(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv,
                                 int magic)
{
    static char buf[1024];
    int n;
    (void)t; (void)argc; (void)argv;
    n = bgsync_host_periodic_tags(magic - 1, buf,
                                  sizeof buf);
    bgsync_marker("periodic-tags", n);
    return bgsync_promise(ctx, list_to_array(ctx, buf), 0);
}
static JSValue periodic_unregister(JSContext *ctx,
                                   JSValueConst t,
                                   int argc,
                                   JSValueConst *argv,
                                   int magic)
{
    const char *tag;
    int rc = 0;
    (void)t;
    if (argc >= 1 && JS_IsString(argv[0])) {
        tag = JS_ToCString(ctx, argv[0]);
        rc = bgsync_host_periodic_unregister(
            magic - 1, tag ? tag : "");
        if (tag)
            JS_FreeCString(ctx, tag);
    }
    bgsync_marker("periodic-unregister", rc);
    return bgsync_promise(ctx, JS_UNDEFINED, 0);
}

/* ---------- BackgroundFetchRegistration ---------- */
static void wrap_refresh(JSContext *ctx, JSValue obj,
                         int idx)
{
    char id[96], title[160], reason[32];
    unsigned long long downloaded = 0, total = 0;
    int result = 0, nrec = 0;
    if (bgsync_host_fetch_info(idx, id, sizeof id, title,
                               sizeof title, &downloaded,
                               &total, &result, reason,
                               sizeof reason, &nrec) != 0)
        return;
    JS_SetPropertyStr(ctx, obj, "id",
                      JS_NewString(ctx, id));
    JS_SetPropertyStr(ctx, obj, "title",
                      JS_NewString(ctx, title));
    JS_SetPropertyStr(ctx, obj, "downloaded",
                      JS_NewFloat64(ctx,
                                    (double)downloaded));
    JS_SetPropertyStr(ctx, obj, "total",
                      JS_NewFloat64(ctx, (double)total));
    JS_SetPropertyStr(
        ctx, obj, "result",
        JS_NewString(ctx, result == 1   ? "success"
                          : result == 2 ? "failure"
                                        : ""));
    JS_SetPropertyStr(ctx, obj, "failureReason",
                      JS_NewString(ctx, reason));
}
static JSValue make_response(JSContext *ctx, int idx,
                             int rec, const char *url)
{
    static char body[BGSYNC_BODY_CAP + 1];
    int len = bgsync_host_dl_read(idx, rec, body,
                                  BGSYNC_BODY_CAP);
    JSValue glob, ctor, init, args[2], r;
    if (len < 0)
        return bgsync_promise(
            ctx,
            bgsync_dom_error(
                ctx, "NotSupportedError",
                "record body over the 256 KiB "
                "materialization cap (stated)"),
            1);
    if (ctx == g_bgsync.ctx) {
        JSValue r = js_bgsync_response(ctx, body, len,
                                       url);
        if (JS_IsUndefined(r))
            return bgsync_promise(
                ctx,
                bgsync_dom_error(ctx, "TypeError",
                                 "Response construction"),
                1);
        return bgsync_promise(ctx, r, 0);
    }
    glob = JS_GetGlobalObject(ctx);
    ctor = JS_GetPropertyStr(ctx, glob, "Response");
    init = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, init, "status",
                      JS_NewInt32(ctx, 200));
    args[0] = JS_NewStringLen(ctx, body, (size_t)len);
    args[1] = init;
    r = JS_CallConstructor(ctx, ctor, 2, args);
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, init);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, glob);
    if (JS_IsException(r)) {
        JS_FreeValue(ctx, r);
        return bgsync_promise(
            ctx,
            bgsync_dom_error(ctx, "TypeError",
                             "Response construction"),
            1);
    }
    return bgsync_promise(ctx, r, 0);
}
static JSValue wrap_records(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv,
                            int magic);
static JSValue wrap_match(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv,
                          int magic)
{
    /* match(request): first record whose URL matches,
       or undefined; matchAll: every record */
    int all = (magic >= 100);
    int idx = all ? magic - 100 : magic;
    char id[96], title[160], reason[32], want[512];
    unsigned long long dl = 0, tot = 0;
    int result = 0, nrec = 0, i;
    JSValue arr;
    (void)t;
    want[0] = 0;
    if (!all && argc >= 1) {
        if (JS_IsString(argv[0])) {
            const char *s = JS_ToCString(ctx, argv[0]);
            if (s) {
                scopy(want, s, sizeof want);
                JS_FreeCString(ctx, s);
            }
        } else if (JS_IsObject(argv[0])) {
            JSValue v = JS_GetPropertyStr(ctx, argv[0],
                                          "url");
            const char *s = JS_ToCString(ctx, v);
            if (s) {
                scopy(want, s, sizeof want);
                JS_FreeCString(ctx, s);
            }
            JS_FreeValue(ctx, v);
        }
    }
    if (bgsync_host_fetch_info(idx, id, sizeof id, title,
                               sizeof title, &dl, &tot,
                               &result, reason,
                               sizeof reason, &nrec) != 0)
        return bgsync_promise(ctx, all ? JS_NewArray(ctx)
                                       : JS_UNDEFINED,
                              0);
    arr = JS_NewArray(ctx);
    {
        int n = 0;
        for (i = 0; i < nrec; i++) {
            char url[512];
            int done = 0;
            JSValue rec_obj, req;
            if (bgsync_host_fetch_record(
                    idx, i, url, sizeof url, &done) != 0)
                continue;
            if (!all && want[0] && strcmp(url, want) != 0)
                continue;
            rec_obj = JS_NewObject(ctx);
            req = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, req, "url",
                              JS_NewString(ctx, url));
            JS_SetPropertyStr(ctx, req, "method",
                              JS_NewString(ctx, "GET"));
            JS_SetPropertyStr(ctx, rec_obj, "request",
                              req);
            if (done) {
                JS_SetPropertyStr(
                    ctx, rec_obj, "responseReady",
                    make_response(ctx, idx, i, url));
            } else if (ctx == g_bgsync.ctx) {
                /* pending: promise whose resolver tick
                   settles when the record completes */
                int w;
                JSValue pair[2];
                JSValue p = JS_NewPromiseCapability(ctx,
                                                    pair);
                JS_SetPropertyStr(ctx, rec_obj,
                                  "responseReady", p);
                for (w = 0; w < BGSYNC_MAX_WRAP; w++)
                    if (g_bgsync.wraps[w].idx == idx)
                        break;
                if (w < BGSYNC_MAX_WRAP &&
                    i < BGSYNC_MAX_REC) {
                    if (g_bgsync.wraps[w].resolver_set[i])
                        JS_FreeValue(
                            ctx,
                            g_bgsync.wraps[w].resolvers[i]);
                    g_bgsync.wraps[w].resolvers[i] = pair[0];
                    g_bgsync.wraps[w].resolver_set[i] = 1;
                    JS_FreeValue(ctx, pair[1]);
                } else {
                    JS_FreeValue(ctx, pair[0]);
                    JS_FreeValue(ctx, pair[1]);
                }
            } else {
                /* worker realm: no pending delivery
                   (stated); resolves when re-queried */
                JS_SetPropertyStr(
                    ctx, rec_obj, "responseReady",
                    bgsync_promise(
                        ctx,
                        bgsync_dom_error(
                            ctx, "InvalidStateError",
                            "record not complete"),
                        1));
            }
            if (all)
                JS_SetPropertyUint32(ctx, arr,
                                     (uint32_t)n++,
                                     rec_obj);
            else {
                JS_FreeValue(ctx, arr);
                return bgsync_promise(ctx, rec_obj, 0);
            }
        }
    }
    if (!all) {
        JS_FreeValue(ctx, arr);
        return bgsync_promise(ctx, JS_UNDEFINED, 0);
    }
    return bgsync_promise(ctx, arr, 0);
}
static JSValue wrap_records(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv,
                            int magic)
{
    return wrap_match(ctx, t, argc, argv, magic + 100);
}
static JSValue wrap_abort(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv,
                          int magic)
{
    int was;
    (void)t; (void)argc; (void)argv;
    was = bgsync_host_fetch_abort(magic);
    bgsync_marker("fetch-abort", was);
    return bgsync_promise(ctx, JS_NewBool(ctx, was), 0);
}
static JSValue wrap_add_listener(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv,
                                 int magic)
{
    const char *type;
    int w;
    (void)t;
    if (argc < 2 || !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type || strcmp(type, "progress") != 0) {
        if (type)
            JS_FreeCString(ctx, type);
        return JS_UNDEFINED; /* only progress (spec) */
    }
    JS_FreeCString(ctx, type);
    if (ctx != g_bgsync.ctx)
        return JS_UNDEFINED; /* worker: SW events instead */
    for (w = 0; w < BGSYNC_MAX_WRAP; w++)
        if (g_bgsync.wraps[w].idx == magic)
            break;
    if (w >= BGSYNC_MAX_WRAP)
        return JS_UNDEFINED;
    if (g_bgsync.wraps[w].nlisteners < 8)
        g_bgsync.wraps[w]
            .listeners[g_bgsync.wraps[w].nlisteners++] =
            JS_DupValue(ctx, argv[1]);
    return JS_UNDEFINED;
}
static JSValue wrap_remove_listener(JSContext *ctx,
                                    JSValueConst t,
                                    int argc,
                                    JSValueConst *argv,
                                    int magic)
{
    int w, i;
    (void)t;
    if (argc < 2 || ctx != g_bgsync.ctx)
        return JS_UNDEFINED;
    for (w = 0; w < BGSYNC_MAX_WRAP; w++)
        if (g_bgsync.wraps[w].idx == magic)
            break;
    if (w >= BGSYNC_MAX_WRAP)
        return JS_UNDEFINED;
    for (i = 0; i < g_bgsync.wraps[w].nlisteners; i++)
        if (JS_VALUE_GET_PTR(
                g_bgsync.wraps[w].listeners[i]) ==
            JS_VALUE_GET_PTR(argv[1])) {
            int j;
            JS_FreeValue(ctx,
                         g_bgsync.wraps[w].listeners[i]);
            for (j = i;
                 j + 1 < g_bgsync.wraps[w].nlisteners; j++)
                g_bgsync.wraps[w].listeners[j] =
                    g_bgsync.wraps[w].listeners[j + 1];
            g_bgsync.wraps[w].nlisteners--;
            break;
        }
    return JS_UNDEFINED;
}
/* build (or reuse, page realm) the registration object */
JSValue bgsync_wrap_fetch(JSContext *ctx, JSRuntime *rt,
                          int idx)
{
    JSValue obj;
    int w = -1, i;
    (void)rt;
    if (ctx == g_bgsync.ctx) {
        for (i = 0; i < BGSYNC_MAX_WRAP; i++)
            if (g_bgsync.wraps[i].idx == idx) {
                wrap_refresh(ctx, g_bgsync.wraps[i].obj,
                             idx);
                return JS_DupValue(ctx,
                                   g_bgsync.wraps[i].obj);
            }
        for (i = 0; i < BGSYNC_MAX_WRAP; i++)
            if (g_bgsync.wraps[i].idx < 0) {
                w = i;
                break;
            }
    }
    obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "onprogress",
                      JS_NULL);
    JS_SetPropertyStr(
        ctx, obj, "abort",
        JS_NewCFunctionMagic(ctx, wrap_abort, "abort", 0,
                             JS_CFUNC_generic_magic, idx));
    JS_SetPropertyStr(
        ctx, obj, "match",
        JS_NewCFunctionMagic(ctx, wrap_match, "match", 1,
                             JS_CFUNC_generic_magic, idx));
    JS_SetPropertyStr(
        ctx, obj, "matchAll",
        JS_NewCFunctionMagic(ctx, wrap_records, "matchAll",
                             0, JS_CFUNC_generic_magic,
                             idx));
    JS_SetPropertyStr(
        ctx, obj, "records",
        JS_NewCFunctionMagic(ctx, wrap_records, "records",
                             0, JS_CFUNC_generic_magic,
                             idx));
    JS_SetPropertyStr(
        ctx, obj, "addEventListener",
        JS_NewCFunctionMagic(ctx, wrap_add_listener,
                             "addEventListener", 2,
                             JS_CFUNC_generic_magic, idx));
    JS_SetPropertyStr(
        ctx, obj, "removeEventListener",
        JS_NewCFunctionMagic(ctx, wrap_remove_listener,
                             "removeEventListener", 2,
                             JS_CFUNC_generic_magic, idx));
    wrap_refresh(ctx, obj, idx);
    if (w >= 0) {
        g_bgsync.wraps[w].idx = idx;
        g_bgsync.wraps[w].obj = JS_DupValue(ctx, obj);
        g_bgsync.wraps[w].nlisteners = 0;
    }
    return obj;
}

/* ---------- backgroundFetch manager ---------- */
static JSValue bgfetch_fetch(JSContext *ctx, JSValueConst t,
                             int argc,
                             JSValueConst *argv,
                             int magic)
{
    char scope[512], origin[320];
    char id[96], title[160];
    static char urls[4096];
    double download_total = 0;
    int nurl = 0, idx, i;
    (void)t;
    id[0] = 0;
    title[0] = 0;
    urls[0] = 0;
    if (reg_scope_origin(magic - 1, scope, sizeof scope,
                         origin, sizeof origin) != 0)
        return bgsync_promise(
            ctx,
            bgsync_dom_error(ctx, "InvalidStateError",
                             "no registration"),
            1);
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) {
            scopy(id, s, sizeof id);
            JS_FreeCString(ctx, s);
        }
    }
    if (!id[0])
        return bgsync_promise(
            ctx,
            bgsync_dom_error(ctx, "TypeError",
                             "background fetch id "
                             "required"),
            1);
    /* requests: string | Request | array of either */
    if (argc >= 2) {
        JSValue reqs = argv[1];
        int is_arr = JS_IsArray(ctx, reqs);
        int count = 1;
        if (is_arr) {
            JSValue lv = JS_GetPropertyStr(ctx, reqs,
                                           "length");
            JS_ToInt32(ctx, &count, lv);
            JS_FreeValue(ctx, lv);
        }
        if (count > BGSYNC_MAX_REC)
            count = BGSYNC_MAX_REC;
        for (i = 0; i < count; i++) {
            JSValue item = is_arr
                               ? JS_GetPropertyUint32(
                                     ctx, reqs,
                                     (uint32_t)i)
                               : JS_DupValue(ctx, reqs);
            char raw[512], abs[512];
            raw[0] = 0;
            if (JS_IsString(item)) {
                const char *s = JS_ToCString(ctx, item);
                if (s) {
                    scopy(raw, s, sizeof raw);
                    JS_FreeCString(ctx, s);
                }
            } else if (JS_IsObject(item)) {
                JSValue v = JS_GetPropertyStr(ctx, item,
                                              "url");
                const char *s = JS_ToCString(ctx, v);
                if (s) {
                    scopy(raw, s, sizeof raw);
                    JS_FreeCString(ctx, s);
                }
                JS_FreeValue(ctx, v);
            }
            JS_FreeValue(ctx, item);
            if (!raw[0])
                continue;
            resolve_url(scope, raw, abs, sizeof abs);
            {
                int ul = (int)strlen(urls), al;
                if (nurl && ul < (int)sizeof urls - 1)
                    urls[ul++] = '\n';
                al = (int)strlen(abs);
                if (ul + al > (int)sizeof urls - 1)
                    al = (int)sizeof urls - 1 - ul;
                memcpy(urls + ul, abs, (size_t)al);
                urls[ul + al] = 0;
            }
            nurl++;
        }
    }
    if (!nurl)
        return bgsync_promise(
            ctx,
            bgsync_dom_error(ctx, "TypeError",
                             "background fetch requests "
                             "required"),
            1);
    if (argc >= 3 && JS_IsObject(argv[2])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[2],
                                      "title");
        if (JS_IsString(v)) {
            const char *s = JS_ToCString(ctx, v);
            if (s) {
                scopy(title, s, sizeof title);
                JS_FreeCString(ctx, s);
            }
        }
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[2],
                              "downloadTotal");
        if (JS_IsNumber(v))
            JS_ToFloat64(ctx, &download_total, v);
        JS_FreeValue(ctx, v);
    }
    idx = bgsync_host_fetch(
        magic - 1, id, urls, title,
        download_total > 0
            ? (unsigned long long)download_total
            : 0);
    bgsync_marker("fetch-start", idx);
    if (idx == -1)
        return bgsync_promise(
            ctx,
            bgsync_dom_error(
                ctx, "TypeError",
                "background fetch id already in use"),
            1);
    if (idx < 0)
        return bgsync_promise(
            ctx,
            bgsync_dom_error(ctx, "QuotaExceededError",
                             "background fetch store "
                             "full"),
            1);
    return bgsync_promise(
        ctx, bgsync_wrap_fetch(ctx, 0, idx), 0);
}
static JSValue bgfetch_get(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv,
                           int magic)
{
    char id[96];
    int idx = -1;
    (void)t;
    id[0] = 0;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) {
            scopy(id, s, sizeof id);
            JS_FreeCString(ctx, s);
        }
    }
    if (id[0])
        idx = bgsync_host_fetch_get(magic - 1, id);
    bgsync_marker("fetch-get", idx);
    if (idx < 0)
        return bgsync_promise(ctx, JS_UNDEFINED, 0);
    return bgsync_promise(
        ctx, bgsync_wrap_fetch(ctx, 0, idx), 0);
}
static JSValue bgfetch_get_ids(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv,
                               int magic)
{
    static char buf[1024];
    int n;
    (void)t; (void)argc; (void)argv;
    n = bgsync_host_fetch_ids(magic - 1, buf, sizeof buf);
    bgsync_marker("fetch-ids", n);
    return bgsync_promise(ctx, list_to_array(ctx, buf), 0);
}

/* attach sync/periodicSync/backgroundFetch to a
   registration object (page realm from jsrun.c, worker
   realm from sw.c); ri = registration index */
void bgsync_reg_props(JSContext *ctx, JSRuntime *rt,
                      JSValue reg, int ri)
{
    JSValue sync_obj, periodic_obj, fetch_obj;
    (void)rt;
    sync_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(
        ctx, sync_obj, "register",
        JS_NewCFunctionMagic(ctx, sync_register,
                             "register", 1,
                             JS_CFUNC_generic_magic,
                             ri + 1));
    JS_SetPropertyStr(
        ctx, sync_obj, "getTags",
        JS_NewCFunctionMagic(ctx, sync_get_tags, "getTags",
                             0, JS_CFUNC_generic_magic,
                             ri + 1));
    JS_SetPropertyStr(ctx, reg, "sync", sync_obj);
    periodic_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(
        ctx, periodic_obj, "register",
        JS_NewCFunctionMagic(ctx, periodic_register,
                             "register", 2,
                             JS_CFUNC_generic_magic,
                             ri + 1));
    JS_SetPropertyStr(
        ctx, periodic_obj, "getTags",
        JS_NewCFunctionMagic(ctx, periodic_get_tags,
                             "getTags", 0,
                             JS_CFUNC_generic_magic,
                             ri + 1));
    JS_SetPropertyStr(
        ctx, periodic_obj, "unregister",
        JS_NewCFunctionMagic(ctx, periodic_unregister,
                             "unregister", 1,
                             JS_CFUNC_generic_magic,
                             ri + 1));
    JS_SetPropertyStr(ctx, reg, "periodicSync",
                      periodic_obj);
    fetch_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(
        ctx, fetch_obj, "fetch",
        JS_NewCFunctionMagic(ctx, bgfetch_fetch, "fetch",
                             3, JS_CFUNC_generic_magic,
                             ri + 1));
    JS_SetPropertyStr(
        ctx, fetch_obj, "get",
        JS_NewCFunctionMagic(ctx, bgfetch_get, "get", 1,
                             JS_CFUNC_generic_magic,
                             ri + 1));
    JS_SetPropertyStr(
        ctx, fetch_obj, "getIds",
        JS_NewCFunctionMagic(ctx, bgfetch_get_ids,
                             "getIds", 0,
                             JS_CFUNC_generic_magic,
                             ri + 1));
    JS_SetPropertyStr(ctx, reg, "backgroundFetch",
                      fetch_obj);
}

/* ---------- tick / lifecycle ---------- */
static void settle_resolvers(int idx)
{
    int w, i;
    if (!g_bgsync.ctx)
        return;
    for (w = 0; w < BGSYNC_MAX_WRAP; w++) {
        if (g_bgsync.wraps[w].idx != idx)
            continue;
        for (i = 0; i < BGSYNC_MAX_REC; i++) {
            char url[512];
            int done = 0;
            if (!g_bgsync.wraps[w].resolver_set[i])
                continue;
            if (bgsync_host_fetch_record(
                    idx, i, url, sizeof url, &done) != 0 ||
                !done)
                continue;
            {
                JSValue resp = make_response(
                    g_bgsync.ctx, idx, i, url);
                /* resp is a resolved promise; chain the
                   stored resolver onto it */
                JSValue then_fn = JS_GetPropertyStr(
                    g_bgsync.ctx, resp, "then");
                JSValue arg =
                    g_bgsync.wraps[w].resolvers[i];
                JSValue r = JS_Call(g_bgsync.ctx, then_fn,
                                    resp, 1, &arg);
                JS_FreeValue(g_bgsync.ctx, r);
                JS_FreeValue(g_bgsync.ctx, then_fn);
                JS_FreeValue(g_bgsync.ctx, resp);
                JS_FreeValue(g_bgsync.ctx, arg);
                g_bgsync.wraps[w].resolver_set[i] = 0;
                g_bgsync.wraps[w].resolvers[i] =
                    JS_UNDEFINED;
            }
        }
    }
}
void bgsync_tick(void)
{
    int kind, idx, guard = 0, delivered = 0;
    if (!g_bgsync.ctx)
        return;
    while (guard++ < 64 &&
           bgsync_host_take_event(&kind, &idx)) {
        int w, i;
        for (w = 0; w < BGSYNC_MAX_WRAP; w++)
            if (g_bgsync.wraps[w].idx == idx)
                break;
        if (w >= BGSYNC_MAX_WRAP)
            continue;
        wrap_refresh(g_bgsync.ctx, g_bgsync.wraps[w].obj,
                     idx);
        if (kind == 0) {
            JSValue ev = JS_NewObject(g_bgsync.ctx);
            JSValue onp;
            JS_SetPropertyStr(g_bgsync.ctx, ev, "type",
                              JS_NewString(g_bgsync.ctx,
                                           "progress"));
            JS_SetPropertyStr(
                g_bgsync.ctx, ev, "target",
                JS_DupValue(g_bgsync.ctx,
                            g_bgsync.wraps[w].obj));
            onp = JS_GetPropertyStr(
                g_bgsync.ctx, g_bgsync.wraps[w].obj,
                "onprogress");
            if (JS_IsFunction(g_bgsync.ctx, onp)) {
                JSValue r = JS_Call(
                    g_bgsync.ctx, onp,
                    g_bgsync.wraps[w].obj, 1, &ev);
                JS_FreeValue(g_bgsync.ctx, r);
            }
            JS_FreeValue(g_bgsync.ctx, onp);
            for (i = 0;
                 i < g_bgsync.wraps[w].nlisteners; i++) {
                JSValue r = JS_Call(
                    g_bgsync.ctx,
                    g_bgsync.wraps[w].listeners[i],
                    g_bgsync.wraps[w].obj, 1, &ev);
                JS_FreeValue(g_bgsync.ctx, r);
            }
            JS_FreeValue(g_bgsync.ctx, ev);
            bgsync_marker("progress", idx);
        } else {
            bgsync_marker("fetch-done", kind);
        }
        settle_resolvers(idx);
        delivered = 1;
    }
    if (delivered)
        js_burst_call(bgsync_noop_burst, 0);
}
void bgsync_end_page(void)
{
    int w, i;
    if (g_bgsync.ctx) {
        for (w = 0; w < BGSYNC_MAX_WRAP; w++) {
            if (g_bgsync.wraps[w].idx >= 0)
                JS_FreeValue(g_bgsync.ctx,
                             g_bgsync.wraps[w].obj);
            for (i = 0; i < g_bgsync.wraps[w].nlisteners;
                 i++)
                JS_FreeValue(
                    g_bgsync.ctx,
                    g_bgsync.wraps[w].listeners[i]);
            for (i = 0; i < BGSYNC_MAX_REC; i++)
                if (g_bgsync.wraps[w].resolver_set[i])
                    JS_FreeValue(
                        g_bgsync.ctx,
                        g_bgsync.wraps[w].resolvers[i]);
        }
    }
    memset(&g_bgsync, 0, sizeof g_bgsync);
    for (w = 0; w < BGSYNC_MAX_WRAP; w++) {
        g_bgsync.wraps[w].idx = -1;
        g_bgsync.wraps[w].obj = JS_UNDEFINED;
    }
}
void *bgsync_live_table(int *size)
{
    *size = (int)sizeof g_bgsync;
    return &g_bgsync;
}
void bgsync_install(JSContext *ctx, JSRuntime *rt,
                    JSValue glob, JSValue nav,
                    const char *url)
{
    int w;
    (void)rt; (void)glob;
    memset(&g_bgsync, 0, sizeof g_bgsync);
    g_bgsync.ctx = ctx;
    for (w = 0; w < BGSYNC_MAX_WRAP; w++) {
        g_bgsync.wraps[w].idx = -1;
        g_bgsync.wraps[w].obj = JS_UNDEFINED;
    }
    scopy(g_bgsync.page_url, url ? url : "",
          sizeof g_bgsync.page_url);
    origin_of(g_bgsync.page_url, g_bgsync.origin,
              sizeof g_bgsync.origin);
    g_bgsync.secure = url_secure(url);
    JS_SetPropertyStr(
        ctx, nav, "setAppBadge",
        JS_NewCFunction(ctx, page_set_badge,
                        "setAppBadge", 1));
    JS_SetPropertyStr(
        ctx, nav, "clearAppBadge",
        JS_NewCFunction(ctx, page_clear_badge,
                        "clearAppBadge", 0));
    bgsync_marker("install", g_bgsync.secure);
}
