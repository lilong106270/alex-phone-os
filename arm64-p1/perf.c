/* perf.c - PERF-S1: Performance API subset.
 *
 * Compiled in the BUILD_UI float group (QuickJS cluster).
 *
 * Surface: performance.now/timeOrigin, mark/measure/
 * clearMarks/clearMeasures, getEntries/getEntriesByType/
 * getEntriesByName, PerformanceObserver (mark, measure,
 * navigation, resource, longtask; buffered + entryTypes
 * forms, takeRecords, disconnect), clearResourceTimings,
 * setResourceTimingBufferSize + onresourcetimingbufferfull,
 * legacy performance.timing / performance.navigation, and
 * performance.memory (real QuickJS heap accounting:
 * used = memory_used_size, total = malloc_size,
 * limit = malloc_limit, the 16 MiB runtime cap).
 *
 * Time origin: the navigation start stamp ui.c records
 * at web_load_m entry (js_host_perf_nav), so
 * performance.now() counts from navigation start and
 * timeOrigin is the wall-clock epoch at that instant
 * (TIME-S1 calibrated epoch; before calibration the
 * built-in epoch, the same clock Date uses). now()
 * resolution is 1 ms (the host monotonic millisecond
 * counter), stated - no sub-ms fraction is fabricated.
 *
 * Navigation entry: one, from the ui.c stamps (fetch
 * start/end of the document response, redirect count,
 * document transfer bytes) plus install time as the
 * domInteractive / domContentLoaded / load approximation
 * (scripts run after parse+subresources in this engine,
 * so the three stamps coincide at script start, stated).
 * type is "navigate" (reload/back_forward are not
 * distinguished, stated); unload/redirect/worker timing
 * fields are 0 (not modelled, stated).
 *
 * Resource entries are real network completions, never
 * fabricated: (a) serial subresource fetches ui.c makes
 * during the load (document excluded; css/img/script/
 * media over the serial path - the https concurrent
 * engine batches bypass the recorder, stated), with
 * initiatorType inferred from the URL extension
 * (css/script/img/other, stated); (b) page fetch/XHR
 * completions hooked in jsrun.c (initiatorType
 * "fetch"/"xmlhttprequest", responseStart = head stamp,
 * transferSize = decoded body bytes + header block,
 * encodedBodySize = decoded body bytes - wire encoding
 * is not separated, stated; responseStatus = HTTP
 * status, 0 on transport failure/abort/timeout).
 * DNS/connect/TLS phase stamps are 0 (the stack does
 * not split them out, stated). Resource buffer default
 * 150 entries; overflow drops the entry and queues
 * resourcetimingbufferfull (stated subset of the spec
 * buffer-full algorithm).
 *
 * Longtask entries: JS bursts jsrun.c times (script
 * eval, timer callbacks) whose wall duration exceeds
 * 50 ms, recorded with the true start/duration;
 * attribution is one {name:"unknown"} entry (stated).
 * Event/paint/layout-shift/first-input entry types are
 * not modelled and are absent from supportedEntryTypes.
 *
 * Caps (stated): 256 timeline entries total, 16
 * observers, 64 pending entries per observer, entry
 * name 159 chars, detail stored as its JSON-ish string
 * form capped at 63 chars (structured detail objects
 * are stringified, stated). Entries are plain objects
 * with toJSON; PerformanceEntry family constructors are
 * illegal to construct. Observer callbacks deliver on
 * the tick pump (a task, not a microtask, stated).
 * Page realm only (worker realm keeps its own
 * performance.now from worker.c, stated).
 * All per-page state lives in g_perf, which joins the
 * TAB-S2 live-page blob via perf_live_table; pending
 * observer queues are entry indices into g_perf, so
 * they survive the blob copy unchanged.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "quickjs.h"

typedef unsigned long long u64;
extern u64 js_host_millis(void);
extern u64 js_host_epoch_ms(void);
extern void js_host_marker(const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);
extern void js_report_exc(JSContext *ctx);
/* ui.c navigation/resource recorder (PERF-S1) */
extern int js_host_perf_nav(u64 *start_ms, u64 *fetch_end_ms,
                            int *redirects, int *doc_bytes,
                            char *url, int urlcap);
extern int js_host_perf_res_count(void);
extern int js_host_perf_res_get(int i, char *url, int urlcap,
                                u64 *start_ms, u64 *end_ms,
                                int *status, int *bytes);

#define PERF_MAX_ENT 256
#define PERF_MAX_OBS 16
#define PERF_MAX_PEND 64
#define PERF_RES_DEFAULT 150

/* entry types */
enum {
    PT_NAV = 0, PT_RES, PT_MARK, PT_MEASURE, PT_LONG,
    PT_NTYPES
};
static const char *perf_type_names[PT_NTYPES] = {
    "navigation", "resource", "mark", "measure", "longtask"
};

struct perf_entry {
    int used;
    int type;
    char name[160];
    double start;      /* ms since time origin */
    double dur;
    /* resource / navigation extras */
    char initiator[20];
    double resp_start; /* ms since origin, -1 = none */
    double resp_end;
    long transfer;
    long encoded;
    long decoded;
    int status;
    int redirects;
    char detail[64];
    int has_detail;
};
struct perf_obs {
    int used;
    JSValue obj;
    JSValue cb;
    unsigned mask;     /* bit per PT_* */
    int pend[PERF_MAX_PEND];
    int npend;
};
struct perf_state {
    JSContext *ctx;
    JSRuntime *rt;
    u64 origin_mono;   /* host millis at navigation start */
    double origin_epoch; /* wall epoch ms at origin */
    double install_now;  /* now() at install */
    struct perf_entry ent[PERF_MAX_ENT];
    int nent;
    int nres;            /* resource entries in timeline */
    int res_cap;
    int res_full_pending; /* fire bufferfull on tick */
    JSValue perf_obj;
    JSValue proto_obs;
    struct perf_obs obs[PERF_MAX_OBS];
    /* legacy navigation stamps (ms since origin) */
    double nav_fetch_end;
    int nav_redirects;
};
static struct perf_state g_perf;
static JSClassID perf_class_id;

static void perf_marker(const char *what, long a, long b)
{
    char buf[96];
    snprintf(buf, sizeof buf, "PERF %s %ld %ld", what, a, b);
    js_host_marker(buf);
}
static double perf_now_ms(void)
{
    u64 n = js_host_millis();
    return n >= g_perf.origin_mono
               ? (double)(n - g_perf.origin_mono) : 0.0;
}
static JSValue perf_dom_error(JSContext *ctx,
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
static JSValue perf_throw(JSContext *ctx, const char *name,
                          const char *msg)
{
    return JS_Throw(ctx, perf_dom_error(ctx, name, msg));
}
static int perf_type_of(const char *s)
{
    int i;
    for (i = 0; i < PT_NTYPES; i++)
        if (!strcmp(s, perf_type_names[i]))
            return i;
    return -1;
}

/* ---------- entry objects ---------- */
static JSValue perf_entry_tojson(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    /* shallow copy of own enumerable props except toJSON */
    JSPropertyEnum *tab = 0;
    uint32_t len = 0, i;
    JSValue o = JS_NewObject(ctx);
    (void)argc; (void)argv;
    if (JS_GetOwnPropertyNames(ctx, &tab, &len, this_val,
                               JS_GPN_STRING_MASK |
                                   JS_GPN_ENUM_ONLY) == 0) {
        for (i = 0; i < len; i++) {
            const char *k = JS_AtomToCString(ctx, tab[i].atom);
            if (k && strcmp(k, "toJSON")) {
                JSValue v = JS_GetProperty(ctx, this_val,
                                           tab[i].atom);
                JS_SetProperty(ctx, o, tab[i].atom, v);
            }
            if (k)
                JS_FreeCString(ctx, k);
            JS_FreeAtom(ctx, tab[i].atom);
        }
        js_free(ctx, tab);
    }
    return o;
}
static void perf_set_num(JSContext *ctx, JSValue o,
                         const char *k, double v)
{
    JS_SetPropertyStr(ctx, o, k, JS_NewFloat64(ctx, v));
}
static JSValue perf_entry_obj(JSContext *ctx,
                              const struct perf_entry *e)
{
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "name",
                      JS_NewString(ctx, e->name));
    JS_SetPropertyStr(
        ctx, o, "entryType",
        JS_NewString(ctx, perf_type_names[e->type]));
    perf_set_num(ctx, o, "startTime", e->start);
    perf_set_num(ctx, o, "duration", e->dur);
    if (e->type == PT_MARK || e->type == PT_MEASURE) {
        if (e->has_detail)
            JS_SetPropertyStr(ctx, o, "detail",
                              JS_NewString(ctx, e->detail));
        else
            JS_SetPropertyStr(ctx, o, "detail", JS_NULL);
    }
    if (e->type == PT_RES || e->type == PT_NAV) {
        double rs = e->resp_start >= 0 ? e->resp_start : 0;
        double re = e->resp_end >= 0 ? e->resp_end : 0;
        JS_SetPropertyStr(ctx, o, "initiatorType",
                          JS_NewString(ctx, e->initiator));
        /* phase stamps the stack does not split: 0 */
        perf_set_num(ctx, o, "workerStart", 0);
        perf_set_num(ctx, o, "redirectStart", 0);
        perf_set_num(ctx, o, "redirectEnd", 0);
        perf_set_num(ctx, o, "fetchStart", e->start);
        perf_set_num(ctx, o, "domainLookupStart", 0);
        perf_set_num(ctx, o, "domainLookupEnd", 0);
        perf_set_num(ctx, o, "connectStart", 0);
        perf_set_num(ctx, o, "secureConnectionStart", 0);
        perf_set_num(ctx, o, "connectEnd", 0);
        perf_set_num(ctx, o, "requestStart", e->start);
        perf_set_num(ctx, o, "responseStart", rs);
        perf_set_num(ctx, o, "responseEnd", re);
        perf_set_num(ctx, o, "transferSize",
                     (double)e->transfer);
        perf_set_num(ctx, o, "encodedBodySize",
                     (double)e->encoded);
        perf_set_num(ctx, o, "decodedBodySize",
                     (double)e->decoded);
        JS_SetPropertyStr(ctx, o, "responseStatus",
                          JS_NewInt32(ctx, e->status));
        JS_SetPropertyStr(ctx, o, "nextHopProtocol",
                          JS_NewString(ctx, ""));
        JS_SetPropertyStr(ctx, o, "serverTiming",
                          JS_NewArray(ctx));
        JS_SetPropertyStr(ctx, o, "renderBlockingStatus",
                          JS_NewString(ctx, "non-blocking"));
    }
    if (e->type == PT_NAV) {
        JS_SetPropertyStr(ctx, o, "type",
                          JS_NewString(ctx, "navigate"));
        JS_SetPropertyStr(ctx, o, "redirectCount",
                          JS_NewInt32(ctx, e->redirects));
        perf_set_num(ctx, o, "unloadEventStart", 0);
        perf_set_num(ctx, o, "unloadEventEnd", 0);
        perf_set_num(ctx, o, "domInteractive",
                     g_perf.install_now);
        perf_set_num(ctx, o, "domContentLoadedEventStart",
                     g_perf.install_now);
        perf_set_num(ctx, o, "domContentLoadedEventEnd",
                     g_perf.install_now);
        perf_set_num(ctx, o, "domComplete",
                     g_perf.install_now);
        perf_set_num(ctx, o, "loadEventStart",
                     g_perf.install_now);
        perf_set_num(ctx, o, "loadEventEnd",
                     g_perf.install_now);
        perf_set_num(ctx, o, "activationStart", 0);
    }
    if (e->type == PT_LONG) {
        JSValue arr = JS_NewArray(ctx);
        JSValue at = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, at, "name",
                          JS_NewString(ctx, "unknown"));
        JS_SetPropertyStr(ctx, at, "entryType",
                          JS_NewString(ctx, "taskattribution"));
        perf_set_num(ctx, at, "startTime", e->start);
        perf_set_num(ctx, at, "duration", e->dur);
        JS_SetPropertyStr(ctx, at, "containerType",
                          JS_NewString(ctx, "window"));
        JS_SetPropertyStr(ctx, at, "containerSrc",
                          JS_NewString(ctx, ""));
        JS_SetPropertyStr(ctx, at, "containerId",
                          JS_NewString(ctx, ""));
        JS_SetPropertyStr(ctx, at, "containerName",
                          JS_NewString(ctx, ""));
        JS_SetPropertyUint32(ctx, arr, 0, at);
        JS_SetPropertyStr(ctx, o, "attribution", arr);
    }
    JS_SetPropertyStr(
        ctx, o, "toJSON",
        JS_NewCFunction(ctx, perf_entry_tojson, "toJSON", 0));
    return o;
}

/* ---------- timeline core ---------- */
static void perf_queue_observers(int ent_idx)
{
    int i;
    struct perf_entry *e = &g_perf.ent[ent_idx];
    for (i = 0; i < PERF_MAX_OBS; i++) {
        struct perf_obs *o = &g_perf.obs[i];
        if (!o->used || !(o->mask & (1u << e->type)))
            continue;
        if (o->npend < PERF_MAX_PEND)
            o->pend[o->npend++] = ent_idx;
    }
}
/* returns entry index or -1 (cap / resource buffer full) */
static int perf_add_entry(struct perf_entry *ne)
{
    struct perf_entry *e;
    if (ne->type == PT_RES && g_perf.nres >= g_perf.res_cap) {
        g_perf.res_full_pending = 1;
        perf_marker("res-full", g_perf.nres, g_perf.res_cap);
        return -1;
    }
    if (g_perf.nent >= PERF_MAX_ENT) {
        perf_marker("ent-full", g_perf.nent, 0);
        return -1;
    }
    e = &g_perf.ent[g_perf.nent];
    *e = *ne;
    e->used = 1;
    if (e->type == PT_RES)
        g_perf.nres++;
    perf_queue_observers(g_perf.nent);
    return g_perf.nent++;
}
static void perf_copy_str(char *dst, int cap, const char *src)
{
    int i = 0;
    if (!src)
        src = "";
    while (src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

/* hooks called from jsrun.c (host or burst context;
   recording only, observer delivery waits for tick) */
void perf_resource(const char *url, const char *initiator,
                   u64 start_ms, u64 end_ms, u64 head_ms,
                   int status, long body_bytes, long hdr_bytes)
{
    struct perf_entry ne;
    if (!g_perf.ctx)
        return;
    memset(&ne, 0, sizeof ne);
    ne.type = PT_RES;
    perf_copy_str(ne.name, (int)sizeof ne.name, url);
    perf_copy_str(ne.initiator, (int)sizeof ne.initiator,
                  initiator);
    ne.start = start_ms >= g_perf.origin_mono
                   ? (double)(start_ms - g_perf.origin_mono)
                   : 0;
    ne.resp_end = end_ms >= g_perf.origin_mono
                      ? (double)(end_ms - g_perf.origin_mono)
                      : ne.start;
    ne.resp_start = head_ms && head_ms >= g_perf.origin_mono
                        ? (double)(head_ms - g_perf.origin_mono)
                        : -1;
    ne.dur = ne.resp_end - ne.start;
    if (ne.dur < 0)
        ne.dur = 0;
    ne.decoded = body_bytes > 0 ? body_bytes : 0;
    ne.encoded = ne.decoded;
    ne.transfer = ne.decoded + (hdr_bytes > 0 ? hdr_bytes : 0);
    ne.status = status > 0 ? status : 0;
    perf_add_entry(&ne);
}
void perf_longtask(u64 start_ms, u64 dur_ms)
{
    struct perf_entry ne;
    if (!g_perf.ctx || dur_ms <= 50)
        return;
    memset(&ne, 0, sizeof ne);
    ne.type = PT_LONG;
    perf_copy_str(ne.name, (int)sizeof ne.name, "self");
    ne.start = start_ms >= g_perf.origin_mono
                   ? (double)(start_ms - g_perf.origin_mono)
                   : 0;
    ne.dur = (double)dur_ms;
    ne.resp_start = -1;
    ne.resp_end = -1;
    perf_add_entry(&ne);
    perf_marker("longtask", (long)dur_ms, 0);
}

/* ---------- performance methods ---------- */
static const char *perf_reserved[] = {
    "navigationStart", "unloadEventStart", "unloadEventEnd",
    "redirectStart", "redirectEnd", "fetchStart",
    "domainLookupStart", "domainLookupEnd", "connectStart",
    "connectEnd", "secureConnectionStart", "requestStart",
    "responseStart", "responseEnd", "domLoading",
    "domInteractive", "domContentLoadedEventStart",
    "domContentLoadedEventEnd", "domComplete",
    "loadEventStart", "loadEventEnd", 0
};
static int perf_is_reserved(const char *s)
{
    int i;
    for (i = 0; perf_reserved[i]; i++)
        if (!strcmp(s, perf_reserved[i]))
            return 1;
    return 0;
}
static void perf_detail_of(JSContext *ctx, JSValueConst opts,
                           struct perf_entry *ne)
{
    JSValue v;
    const char *s;
    if (!JS_IsObject(opts))
        return;
    v = JS_GetPropertyStr(ctx, opts, "detail");
    if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
        s = JS_ToCString(ctx, v);
        if (s) {
            perf_copy_str(ne->detail,
                          (int)sizeof ne->detail, s);
            ne->has_detail = 1;
            JS_FreeCString(ctx, s);
        }
    }
    JS_FreeValue(ctx, v);
}
static JSValue perf_now_fn(JSContext *ctx,
                           JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_NewFloat64(ctx, perf_now_ms());
}
static JSValue perf_mark_fn(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    struct perf_entry ne;
    const char *name;
    int idx;
    (void)this_val;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "mark name required");
    name = JS_ToCString(ctx, argv[0]);
    if (!name)
        return JS_EXCEPTION;
    if (perf_is_reserved(name)) {
        JS_FreeCString(ctx, name);
        return perf_throw(ctx, "SyntaxError",
                          "mark name is a reserved "
                          "navigation timing name");
    }
    memset(&ne, 0, sizeof ne);
    ne.type = PT_MARK;
    perf_copy_str(ne.name, (int)sizeof ne.name, name);
    JS_FreeCString(ctx, name);
    ne.start = perf_now_ms();
    ne.dur = 0;
    ne.resp_start = -1;
    ne.resp_end = -1;
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[1],
                                      "startTime");
        if (!JS_IsUndefined(v)) {
            double d;
            if (JS_ToFloat64(ctx, &d, v) || d < 0) {
                JS_FreeValue(ctx, v);
                return JS_ThrowTypeError(
                    ctx, "mark startTime must be >= 0");
            }
            ne.start = d;
        }
        JS_FreeValue(ctx, v);
        perf_detail_of(ctx, argv[1], &ne);
    }
    idx = perf_add_entry(&ne);
    if (idx < 0)
        return JS_ThrowTypeError(
            ctx, "performance timeline full (cap 256, "
                 "stated)");
    return perf_entry_obj(ctx, &g_perf.ent[idx]);
}
/* resolve a measure endpoint: number, mark name, or
   undefined (caller default). Returns 0 ok, -1 throw. */
static int perf_endpoint(JSContext *ctx, JSValueConst v,
                         double *out, int *present)
{
    const char *s;
    int i;
    *present = 0;
    if (JS_IsUndefined(v) || JS_IsNull(v))
        return 0;
    if (JS_IsNumber(v)) {
        if (JS_ToFloat64(ctx, out, v))
            return -1;
        *present = 1;
        return 0;
    }
    s = JS_ToCString(ctx, v);
    if (!s)
        return -1;
    if (perf_is_reserved(s)) {
        /* legacy timing names resolve against the
           navigation stamps (subset) */
        if (!strcmp(s, "navigationStart") ||
            !strcmp(s, "fetchStart") ||
            !strcmp(s, "requestStart"))
            *out = 0;
        else if (!strcmp(s, "responseStart") ||
                 !strcmp(s, "responseEnd"))
            *out = g_perf.nav_fetch_end;
        else
            *out = g_perf.install_now;
        *present = 1;
        JS_FreeCString(ctx, s);
        return 0;
    }
    for (i = g_perf.nent - 1; i >= 0; i--) {
        if (g_perf.ent[i].type == PT_MARK &&
            !strcmp(g_perf.ent[i].name, s)) {
            *out = g_perf.ent[i].start;
            *present = 1;
            JS_FreeCString(ctx, s);
            return 0;
        }
    }
    JS_FreeCString(ctx, s);
    return -2; /* missing mark */
}
static JSValue perf_measure_fn(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    struct perf_entry ne;
    const char *name;
    double start = 0, end = -1, dur = -1;
    int has_start = 0, has_end = 0, has_dur = 0, idx, rc;
    (void)this_val;
    if (argc < 1)
        return JS_ThrowTypeError(ctx,
                                 "measure name required");
    name = JS_ToCString(ctx, argv[0]);
    if (!name)
        return JS_EXCEPTION;
    memset(&ne, 0, sizeof ne);
    ne.type = PT_MEASURE;
    perf_copy_str(ne.name, (int)sizeof ne.name, name);
    JS_FreeCString(ctx, name);
    ne.resp_start = -1;
    ne.resp_end = -1;
    if (argc >= 2 && JS_IsObject(argv[1]) &&
        !JS_IsArray(ctx, argv[1])) {
        JSValue v;
        v = JS_GetPropertyStr(ctx, argv[1], "start");
        rc = perf_endpoint(ctx, v, &start, &has_start);
        JS_FreeValue(ctx, v);
        if (rc == -2)
            return perf_throw(ctx, "SyntaxError",
                              "measure start mark not "
                              "found");
        if (rc)
            return JS_EXCEPTION;
        v = JS_GetPropertyStr(ctx, argv[1], "end");
        rc = perf_endpoint(ctx, v, &end, &has_end);
        JS_FreeValue(ctx, v);
        if (rc == -2)
            return perf_throw(ctx, "SyntaxError",
                              "measure end mark not found");
        if (rc)
            return JS_EXCEPTION;
        v = JS_GetPropertyStr(ctx, argv[1], "duration");
        if (!JS_IsUndefined(v)) {
            if (JS_ToFloat64(ctx, &dur, v) || dur < 0) {
                JS_FreeValue(ctx, v);
                return JS_ThrowTypeError(
                    ctx, "measure duration must be >= 0");
            }
            has_dur = 1;
        }
        JS_FreeValue(ctx, v);
        perf_detail_of(ctx, argv[1], &ne);
    } else {
        if (argc >= 2) {
            rc = perf_endpoint(ctx, argv[1], &start,
                               &has_start);
            if (rc == -2)
                return perf_throw(ctx, "SyntaxError",
                                  "measure start mark "
                                  "not found");
            if (rc)
                return JS_EXCEPTION;
        }
        if (argc >= 3) {
            rc = perf_endpoint(ctx, argv[2], &end, &has_end);
            if (rc == -2)
                return perf_throw(ctx, "SyntaxError",
                                  "measure end mark not "
                                  "found");
            if (rc)
                return JS_EXCEPTION;
        }
    }
    if (has_start && has_end && has_dur)
        return JS_ThrowTypeError(
            ctx, "measure: start, end and duration "
                 "together are not allowed");
    if (has_dur && !has_start && !has_end)
        return JS_ThrowTypeError(
            ctx, "measure: duration needs start or end");
    if (!has_end && !has_dur)
        end = perf_now_ms(), has_end = 1;
    if (!has_start)
        start = has_dur ? end - dur : 0;
    if (has_dur && has_start && !has_end)
        end = start + dur;
    ne.start = start;
    ne.dur = end - start;
    idx = perf_add_entry(&ne);
    if (idx < 0)
        return JS_ThrowTypeError(
            ctx, "performance timeline full (cap 256, "
                 "stated)");
    return perf_entry_obj(ctx, &g_perf.ent[idx]);
}
static void perf_clear_type(int type, const char *name)
{
    int i, w = 0;
    for (i = 0; i < g_perf.nent; i++) {
        struct perf_entry *e = &g_perf.ent[i];
        int drop = e->type == type &&
                   (!name || !strcmp(e->name, name));
        if (drop) {
            if (e->type == PT_RES)
                g_perf.nres--;
            continue;
        }
        if (w != i)
            g_perf.ent[w] = *e;
        w++;
    }
    g_perf.nent = w;
    /* compaction shifts entry indices, so pending
       observer queues are dropped wholesale on clear
       (stated deviation; buffered observe re-reads) */
    for (i = 0; i < PERF_MAX_OBS; i++)
        if (g_perf.obs[i].used)
            g_perf.obs[i].npend = 0;
}
static JSValue perf_clear_fn(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv,
                             int magic)
{
    const char *name = 0;
    (void)this_val;
    if (argc >= 1 && !JS_IsUndefined(argv[0])) {
        name = JS_ToCString(ctx, argv[0]);
        if (!name)
            return JS_EXCEPTION;
    }
    perf_clear_type(magic == 0 ? PT_MARK
                    : magic == 1 ? PT_MEASURE : PT_RES,
                    name);
    if (name)
        JS_FreeCString(ctx, name);
    return JS_UNDEFINED;
}
static JSValue perf_set_res_cap(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    double d;
    (void)this_val;
    if (argc < 1 || JS_ToFloat64(ctx, &d, argv[0]))
        return JS_ThrowTypeError(ctx,
                                 "buffer size required");
    g_perf.res_cap = d < 0 ? 0 : (int)d;
    perf_marker("res-cap", g_perf.res_cap, g_perf.nres);
    return JS_UNDEFINED;
}
static JSValue perf_entries_array(JSContext *ctx, int type,
                                  const char *name)
{
    /* indices sorted by startTime, stable */
    int idx[PERF_MAX_ENT], n = 0, i, j;
    JSValue arr;
    for (i = 0; i < g_perf.nent; i++) {
        struct perf_entry *e = &g_perf.ent[i];
        if (type >= 0 && e->type != type)
            continue;
        if (name && strcmp(e->name, name))
            continue;
        idx[n++] = i;
    }
    for (i = 1; i < n; i++) {
        int v = idx[i];
        for (j = i - 1; j >= 0 &&
                        g_perf.ent[idx[j]].start >
                            g_perf.ent[v].start;
             j--)
            idx[j + 1] = idx[j];
        idx[j + 1] = v;
    }
    arr = JS_NewArray(ctx);
    for (i = 0; i < n; i++)
        JS_SetPropertyUint32(
            ctx, arr, (uint32_t)i,
            perf_entry_obj(ctx, &g_perf.ent[idx[i]]));
    return arr;
}
static JSValue perf_get_entries(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return perf_entries_array(ctx, -1, 0);
}
static JSValue perf_get_by_type(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    const char *s;
    int t;
    JSValue r;
    (void)this_val;
    if (argc < 1)
        return JS_NewArray(ctx);
    s = JS_ToCString(ctx, argv[0]);
    if (!s)
        return JS_EXCEPTION;
    t = perf_type_of(s);
    JS_FreeCString(ctx, s);
    if (t < 0)
        return JS_NewArray(ctx);
    r = perf_entries_array(ctx, t, 0);
    return r;
}
static JSValue perf_get_by_name(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    const char *s, *ts = 0;
    int t = -1;
    JSValue r;
    (void)this_val;
    if (argc < 1)
        return JS_NewArray(ctx);
    s = JS_ToCString(ctx, argv[0]);
    if (!s)
        return JS_EXCEPTION;
    if (argc >= 2 && !JS_IsUndefined(argv[1])) {
        ts = JS_ToCString(ctx, argv[1]);
        if (ts) {
            t = perf_type_of(ts);
            JS_FreeCString(ctx, ts);
            if (t < 0) {
                JS_FreeCString(ctx, s);
                return JS_NewArray(ctx);
            }
        }
    }
    r = perf_entries_array(ctx, t, s);
    JS_FreeCString(ctx, s);
    return r;
}
static JSValue perf_tojson_fn(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    JSValue o = JS_NewObject(ctx);
    (void)this_val; (void)argc; (void)argv;
    perf_set_num(ctx, o, "timeOrigin",
                 g_perf.origin_epoch);
    return o;
}

/* ---------- PerformanceObserver ---------- */
static struct perf_obs *perf_obs_of(JSValueConst v)
{
    uintptr_t p = (uintptr_t)JS_GetOpaque(v, perf_class_id);
    if (!p)
        return 0;
    return &g_perf.obs[(int)p - 1];
}
static JSValue perf_obs_ctor(JSContext *ctx,
                             JSValueConst new_target,
                             int argc, JSValueConst *argv)
{
    struct perf_obs *o = 0;
    int i;
    (void)new_target;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_ThrowTypeError(
            ctx, "PerformanceObserver callback required");
    for (i = 0; i < PERF_MAX_OBS; i++)
        if (!g_perf.obs[i].used) {
            o = &g_perf.obs[i];
            break;
        }
    if (!o)
        return JS_ThrowTypeError(
            ctx, "too many PerformanceObservers (cap 16, "
                 "stated)");
    memset(o, 0, sizeof *o);
    o->used = 1;
    o->cb = JS_DupValue(ctx, argv[0]);
    o->obj = JS_NewObjectClass(ctx, perf_class_id);
    JS_SetOpaque(o->obj,
                 (void *)(uintptr_t)((o - g_perf.obs) + 1));
    JS_SetPrototype(ctx, o->obj, g_perf.proto_obs);
    perf_marker("obs-new", (long)(o - g_perf.obs), 0);
    return JS_DupValue(ctx, o->obj);
}
static JSValue perf_obs_observe(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    struct perf_obs *o = perf_obs_of(this_val);
    JSValue vtype, vtypes, vbuf;
    unsigned mask = 0;
    int buffered = 0, i;
    if (!o)
        return JS_ThrowTypeError(
            ctx, "not a PerformanceObserver");
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(
            ctx, "observe options required");
    vtype = JS_GetPropertyStr(ctx, argv[0], "type");
    vtypes = JS_GetPropertyStr(ctx, argv[0], "entryTypes");
    vbuf = JS_GetPropertyStr(ctx, argv[0], "buffered");
    buffered = JS_ToBool(ctx, vbuf) == 1;
    JS_FreeValue(ctx, vbuf);
    if (!JS_IsUndefined(vtype) && !JS_IsUndefined(vtypes)) {
        JS_FreeValue(ctx, vtype);
        JS_FreeValue(ctx, vtypes);
        return JS_ThrowTypeError(
            ctx, "observe: type and entryTypes together "
                 "are not allowed");
    }
    if (!JS_IsUndefined(vtype)) {
        const char *s = JS_ToCString(ctx, vtype);
        int t = s ? perf_type_of(s) : -1;
        if (s)
            JS_FreeCString(ctx, s);
        if (t >= 0)
            mask |= 1u << t;
        /* unknown type: ignored, never fires (stated) */
    } else if (!JS_IsUndefined(vtypes)) {
        JSValue lv;
        int len = 0;
        if (!JS_IsArray(ctx, vtypes)) {
            JS_FreeValue(ctx, vtype);
            JS_FreeValue(ctx, vtypes);
            return JS_ThrowTypeError(
                ctx, "entryTypes must be an array");
        }
        lv = JS_GetPropertyStr(ctx, vtypes, "length");
        JS_ToInt32(ctx, &len, lv);
        JS_FreeValue(ctx, lv);
        for (i = 0; i < len; i++) {
            JSValue e = JS_GetPropertyUint32(ctx, vtypes,
                                             (uint32_t)i);
            const char *s = JS_ToCString(ctx, e);
            int t = s ? perf_type_of(s) : -1;
            if (s)
                JS_FreeCString(ctx, s);
            JS_FreeValue(ctx, e);
            if (t >= 0)
                mask |= 1u << t;
        }
        if (buffered) {
            JS_FreeValue(ctx, vtype);
            JS_FreeValue(ctx, vtypes);
            return JS_ThrowTypeError(
                ctx, "observe: buffered is only valid "
                     "with type");
        }
    } else {
        JS_FreeValue(ctx, vtype);
        JS_FreeValue(ctx, vtypes);
        return JS_ThrowTypeError(
            ctx, "observe: type or entryTypes required");
    }
    JS_FreeValue(ctx, vtype);
    JS_FreeValue(ctx, vtypes);
    o->mask |= mask;
    if (buffered) {
        for (i = 0; i < g_perf.nent; i++) {
            if (mask & (1u << g_perf.ent[i].type)) {
                if (o->npend < PERF_MAX_PEND)
                    o->pend[o->npend++] = i;
            }
        }
    }
    perf_marker("obs-observe", (long)mask, buffered);
    return JS_UNDEFINED;
}
static JSValue perf_obs_disconnect(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    struct perf_obs *o = perf_obs_of(this_val);
    (void)argc; (void)argv;
    if (!o)
        return JS_ThrowTypeError(
            ctx, "not a PerformanceObserver");
    o->mask = 0;
    o->npend = 0;
    return JS_UNDEFINED;
}
static JSValue perf_obs_list(JSContext *ctx,
                             struct perf_obs *o, int drain)
{
    JSValue list = JS_NewObject(ctx);
    JSValue arr = JS_NewArray(ctx);
    int idx[PERF_MAX_PEND], n = o->npend, i, j;
    memcpy(idx, o->pend, (size_t)n * sizeof(int));
    /* sort by startTime, stable */
    for (i = 1; i < n; i++) {
        int v = idx[i];
        for (j = i - 1; j >= 0 && idx[j] < g_perf.nent &&
                        v < g_perf.nent &&
                        g_perf.ent[idx[j]].start >
                            g_perf.ent[v].start;
             j--)
            idx[j + 1] = idx[j];
        idx[j + 1] = v;
    }
    {
        int w = 0;
        for (i = 0; i < n; i++) {
            if (idx[i] >= g_perf.nent)
                continue;
            JS_SetPropertyUint32(
                ctx, arr, (uint32_t)w++,
                perf_entry_obj(ctx, &g_perf.ent[idx[i]]));
        }
    }
    if (drain)
        o->npend = 0;
    /* PerformanceObserverEntryList face */
    JS_SetPropertyStr(ctx, list, "_entries", arr);
    {
        static const char *names[3] = {
            "getEntries", "getEntriesByType",
            "getEntriesByName"
        };
        extern JSValue perf_list_fn(JSContext *,
                                    JSValueConst, int,
                                    JSValueConst *, int);
        for (i = 0; i < 3; i++)
            JS_SetPropertyStr(
                ctx, list, names[i],
                JS_NewCFunctionMagic(
                    ctx, (JSCFunctionMagic *)perf_list_fn,
                    names[i], 1, JS_CFUNC_generic_magic, i));
    }
    return list;
}
JSValue perf_list_fn(JSContext *ctx, JSValueConst this_val,
                     int argc, JSValueConst *argv, int magic)
{
    JSValue arr = JS_GetPropertyStr(ctx, this_val,
                                   "_entries");
    JSValue out = JS_NewArray(ctx);
    JSValue lv;
    int len = 0, i, w = 0;
    const char *want = 0, *want2 = 0;
    if (argc >= 1 && !JS_IsUndefined(argv[0]))
        want = JS_ToCString(ctx, argv[0]);
    if (magic == 2 && argc >= 2 &&
        !JS_IsUndefined(argv[1]))
        want2 = JS_ToCString(ctx, argv[1]);
    lv = JS_GetPropertyStr(ctx, arr, "length");
    JS_ToInt32(ctx, &len, lv);
    JS_FreeValue(ctx, lv);
    for (i = 0; i < len; i++) {
        JSValue e = JS_GetPropertyUint32(ctx, arr,
                                         (uint32_t)i);
        int keep = 1;
        if (magic == 1 && want) {
            JSValue tv = JS_GetPropertyStr(ctx, e,
                                           "entryType");
            const char *ts = JS_ToCString(ctx, tv);
            keep = ts && !strcmp(ts, want);
            if (ts)
                JS_FreeCString(ctx, ts);
            JS_FreeValue(ctx, tv);
        }
        if (magic == 2 && want) {
            JSValue nv = JS_GetPropertyStr(ctx, e, "name");
            const char *ns = JS_ToCString(ctx, nv);
            keep = ns && !strcmp(ns, want);
            if (ns)
                JS_FreeCString(ctx, ns);
            JS_FreeValue(ctx, nv);
            if (keep && want2) {
                JSValue tv = JS_GetPropertyStr(
                    ctx, e, "entryType");
                const char *ts = JS_ToCString(ctx, tv);
                keep = ts && !strcmp(ts, want2);
                if (ts)
                    JS_FreeCString(ctx, ts);
                JS_FreeValue(ctx, tv);
            }
        }
        if (keep)
            JS_SetPropertyUint32(ctx, out, (uint32_t)w++, e);
        else
            JS_FreeValue(ctx, e);
    }
    if (want)
        JS_FreeCString(ctx, want);
    if (want2)
        JS_FreeCString(ctx, want2);
    JS_FreeValue(ctx, arr);
    return out;
}
static JSValue perf_obs_take(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    struct perf_obs *o = perf_obs_of(this_val);
    JSValue list, arr;
    (void)argc; (void)argv;
    if (!o)
        return JS_ThrowTypeError(
            ctx, "not a PerformanceObserver");
    list = perf_obs_list(ctx, o, 1);
    arr = JS_GetPropertyStr(ctx, list, "_entries");
    JS_FreeValue(ctx, list);
    return arr;
}

/* ---------- tick delivery ---------- */
static void perf_tick_body(void *arg)
{
    JSContext *ctx = g_perf.ctx;
    int i;
    (void)arg;
    if (!ctx)
        return;
    for (i = 0; i < PERF_MAX_OBS; i++) {
        struct perf_obs *o = &g_perf.obs[i];
        JSValue list, args[2], r;
        if (!o->used || o->npend == 0)
            continue;
        list = perf_obs_list(ctx, o, 1);
        args[0] = list;
        args[1] = JS_DupValue(ctx, o->obj);
        r = JS_Call(ctx, o->cb, JS_UNDEFINED, 2, args);
        if (JS_IsException(r))
            js_report_exc(ctx);
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, args[1]);
    }
    if (g_perf.res_full_pending) {
        JSValue h;
        g_perf.res_full_pending = 0;
        h = JS_GetPropertyStr(ctx, g_perf.perf_obj,
                              "onresourcetimingbufferfull");
        if (JS_IsFunction(ctx, h)) {
            JSValue ev = JS_NewObject(ctx);
            JSValue r;
            JS_SetPropertyStr(ctx, ev, "type",
                              JS_NewString(
                                  ctx,
                                  "resourcetimingbuffer"
                                  "full"));
            r = JS_Call(ctx, h, g_perf.perf_obj, 1, &ev);
            if (JS_IsException(r))
                js_report_exc(ctx);
            JS_FreeValue(ctx, r);
            JS_FreeValue(ctx, ev);
        }
        JS_FreeValue(ctx, h);
    }
}
void perf_tick(void)
{
    int i, any = g_perf.res_full_pending;
    if (!g_perf.ctx)
        return;
    for (i = 0; i < PERF_MAX_OBS && !any; i++)
        if (g_perf.obs[i].used && g_perf.obs[i].npend > 0)
            any = 1;
    if (any)
        js_burst_call(perf_tick_body, 0);
}

/* ---------- lifecycle / install ---------- */
void perf_end_page(void)
{
    int i;
    if (g_perf.ctx) {
        for (i = 0; i < PERF_MAX_OBS; i++) {
            if (g_perf.obs[i].used) {
                JS_FreeValue(g_perf.ctx, g_perf.obs[i].cb);
                JS_FreeValue(g_perf.ctx, g_perf.obs[i].obj);
            }
        }
        if (!JS_IsUndefined(g_perf.proto_obs))
            JS_FreeValue(g_perf.ctx, g_perf.proto_obs);
        if (!JS_IsUndefined(g_perf.perf_obj))
            JS_FreeValue(g_perf.ctx, g_perf.perf_obj);
    }
    memset(&g_perf, 0, sizeof g_perf);
    g_perf.proto_obs = JS_UNDEFINED;
    g_perf.perf_obj = JS_UNDEFINED;
}
void *perf_live_table(int *size)
{
    *size = (int)sizeof g_perf;
    return &g_perf;
}
static void perf_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt; (void)val; /* registry owns until end_page */
}
static JSValue perf_illegal_ctor(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
static JSValue perf_memory_get(JSContext *ctx,
                               JSValueConst this_val)
{
    JSMemoryUsage s;
    JSValue o;
    (void)this_val;
    memset(&s, 0, sizeof s);
    if (g_perf.rt)
        JS_ComputeMemoryUsage(g_perf.rt, &s);
    o = JS_NewObject(ctx);
    perf_set_num(ctx, o, "usedJSHeapSize",
                 (double)s.memory_used_size);
    perf_set_num(ctx, o, "totalJSHeapSize",
                 (double)s.malloc_size);
    perf_set_num(ctx, o, "jsHeapSizeLimit",
                 (double)(s.malloc_limit > 0
                              ? s.malloc_limit
                              : (16 << 20)));
    return o;
}
static const char *perf_initiator_of(const char *url)
{
    const char *dot = 0, *p;
    for (p = url; *p && *p != '?' && *p != '#'; p++)
        if (*p == '.')
            dot = p;
    if (!dot)
        return "other";
    if (!strncmp(dot, ".css", 4))
        return "link";
    if (!strncmp(dot, ".js", 3))
        return "script";
    if (!strncmp(dot, ".png", 4) || !strncmp(dot, ".jpg", 4) ||
        !strncmp(dot, ".jpeg", 5) || !strncmp(dot, ".gif", 4) ||
        !strncmp(dot, ".webp", 5) || !strncmp(dot, ".svg", 4))
        return "img";
    if (!strncmp(dot, ".mp3", 4) || !strncmp(dot, ".mp4", 4) ||
        !strncmp(dot, ".webm", 5) || !strncmp(dot, ".wav", 4) ||
        !strncmp(dot, ".ogg", 4))
        return "media";
    return "other";
}
void perf_install(JSContext *ctx, JSRuntime *rt, JSValue glob,
                  const char *page_url)
{
    static const JSCFunctionListEntry obs_funcs[] = {
        JS_CFUNC_DEF("observe", 1, perf_obs_observe),
        JS_CFUNC_DEF("disconnect", 0, perf_obs_disconnect),
        JS_CFUNC_DEF("takeRecords", 0, perf_obs_take),
    };
    JSValue perf, proto, ctor, timing, navlegacy;
    u64 nav_start = 0, fetch_end = 0;
    int redirects = 0, doc_bytes = 0, have_nav, i, nres;
    char nav_url[512];
    memset(&g_perf, 0, sizeof g_perf);
    g_perf.ctx = ctx;
    g_perf.rt = rt;
    g_perf.proto_obs = JS_UNDEFINED;
    g_perf.perf_obj = JS_UNDEFINED;
    g_perf.res_cap = PERF_RES_DEFAULT;
    nav_url[0] = 0;
    have_nav = js_host_perf_nav(&nav_start, &fetch_end,
                                &redirects, &doc_bytes,
                                nav_url, (int)sizeof nav_url);
    if (have_nav && nav_start) {
        u64 now = js_host_millis();
        g_perf.origin_mono = nav_start;
        g_perf.origin_epoch =
            (double)js_host_epoch_ms() -
            (double)(now >= nav_start ? now - nav_start : 0);
        g_perf.nav_fetch_end =
            fetch_end >= nav_start
                ? (double)(fetch_end - nav_start) : 0;
        g_perf.nav_redirects = redirects;
    } else {
        g_perf.origin_mono = js_host_millis();
        g_perf.origin_epoch = (double)js_host_epoch_ms();
        g_perf.nav_fetch_end = 0;
        g_perf.nav_redirects = 0;
    }
    g_perf.install_now = perf_now_ms();
    /* navigation entry */
    {
        struct perf_entry ne;
        memset(&ne, 0, sizeof ne);
        ne.type = PT_NAV;
        perf_copy_str(ne.name, (int)sizeof ne.name,
                      nav_url[0] ? nav_url
                                 : (page_url ? page_url : ""));
        perf_copy_str(ne.initiator,
                      (int)sizeof ne.initiator, "navigation");
        ne.start = 0;
        ne.dur = g_perf.install_now;
        ne.resp_start = g_perf.nav_fetch_end;
        ne.resp_end = g_perf.nav_fetch_end;
        ne.decoded = doc_bytes > 0 ? doc_bytes : 0;
        ne.encoded = ne.decoded;
        ne.transfer = ne.decoded;
        ne.status = 200;
        ne.redirects = redirects;
        perf_add_entry(&ne);
    }
    /* serial subresource fetches recorded during load;
       the document fetch itself is the navigation entry,
       not a resource (skip a record matching nav URL at
       the head of the list) */
    nres = js_host_perf_res_count();
    for (i = 0; i < nres; i++) {
        char url[512];
        u64 s_ms = 0, e_ms = 0;
        int status = 0, bytes = 0;
        if (!js_host_perf_res_get(i, url, (int)sizeof url,
                                  &s_ms, &e_ms, &status,
                                  &bytes))
            continue;
        if (i == 0 && nav_url[0] &&
            !strcmp(url, nav_url))
            continue;
        perf_resource(url, perf_initiator_of(url), s_ms,
                      e_ms, e_ms, status, bytes, 0);
    }
    /* performance object (replaces the midi.c stub) */
    perf = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, perf, "now",
                      JS_NewCFunction(ctx, perf_now_fn,
                                      "now", 0));
    perf_set_num(ctx, perf, "timeOrigin",
                 g_perf.origin_epoch);
    JS_SetPropertyStr(ctx, perf, "mark",
                      JS_NewCFunction(ctx, perf_mark_fn,
                                      "mark", 1));
    JS_SetPropertyStr(ctx, perf, "measure",
                      JS_NewCFunction(ctx, perf_measure_fn,
                                      "measure", 1));
    JS_SetPropertyStr(
        ctx, perf, "clearMarks",
        JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)
                                      perf_clear_fn,
                             "clearMarks", 0,
                             JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(
        ctx, perf, "clearMeasures",
        JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)
                                      perf_clear_fn,
                             "clearMeasures", 0,
                             JS_CFUNC_generic_magic, 1));
    JS_SetPropertyStr(
        ctx, perf, "clearResourceTimings",
        JS_NewCFunctionMagic(ctx, (JSCFunctionMagic *)
                                      perf_clear_fn,
                             "clearResourceTimings", 0,
                             JS_CFUNC_generic_magic, 2));
    JS_SetPropertyStr(ctx, perf, "setResourceTimingBufferSize",
                      JS_NewCFunction(ctx, perf_set_res_cap,
                                      "setResourceTiming"
                                      "BufferSize", 1));
    JS_SetPropertyStr(ctx, perf, "getEntries",
                      JS_NewCFunction(ctx, perf_get_entries,
                                      "getEntries", 0));
    JS_SetPropertyStr(ctx, perf, "getEntriesByType",
                      JS_NewCFunction(ctx, perf_get_by_type,
                                      "getEntriesByType", 1));
    JS_SetPropertyStr(ctx, perf, "getEntriesByName",
                      JS_NewCFunction(ctx, perf_get_by_name,
                                      "getEntriesByName", 1));
    JS_SetPropertyStr(ctx, perf, "toJSON",
                      JS_NewCFunction(ctx, perf_tojson_fn,
                                      "toJSON", 0));
    JS_SetPropertyStr(ctx, perf, "onresourcetimingbufferfull",
                      JS_NULL);
    /* legacy timing / navigation */
    timing = JS_NewObject(ctx);
    perf_set_num(ctx, timing, "navigationStart",
                 g_perf.origin_epoch);
    perf_set_num(ctx, timing, "fetchStart",
                 g_perf.origin_epoch);
    perf_set_num(ctx, timing, "requestStart",
                 g_perf.origin_epoch);
    perf_set_num(ctx, timing, "responseStart",
                 g_perf.origin_epoch + g_perf.nav_fetch_end);
    perf_set_num(ctx, timing, "responseEnd",
                 g_perf.origin_epoch + g_perf.nav_fetch_end);
    perf_set_num(ctx, timing, "domLoading",
                 g_perf.origin_epoch + g_perf.install_now);
    perf_set_num(ctx, timing, "domInteractive",
                 g_perf.origin_epoch + g_perf.install_now);
    perf_set_num(ctx, timing, "domContentLoadedEventStart",
                 g_perf.origin_epoch + g_perf.install_now);
    perf_set_num(ctx, timing, "domContentLoadedEventEnd",
                 g_perf.origin_epoch + g_perf.install_now);
    perf_set_num(ctx, timing, "domComplete",
                 g_perf.origin_epoch + g_perf.install_now);
    perf_set_num(ctx, timing, "loadEventStart",
                 g_perf.origin_epoch + g_perf.install_now);
    perf_set_num(ctx, timing, "loadEventEnd",
                 g_perf.origin_epoch + g_perf.install_now);
    perf_set_num(ctx, timing, "unloadEventStart", 0);
    perf_set_num(ctx, timing, "unloadEventEnd", 0);
    perf_set_num(ctx, timing, "redirectStart", 0);
    perf_set_num(ctx, timing, "redirectEnd", 0);
    perf_set_num(ctx, timing, "domainLookupStart", 0);
    perf_set_num(ctx, timing, "domainLookupEnd", 0);
    perf_set_num(ctx, timing, "connectStart", 0);
    perf_set_num(ctx, timing, "secureConnectionStart", 0);
    perf_set_num(ctx, timing, "connectEnd", 0);
    JS_SetPropertyStr(ctx, perf, "timing", timing);
    navlegacy = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, navlegacy, "type",
                      JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, navlegacy, "redirectCount",
                      JS_NewInt32(ctx, g_perf.nav_redirects));
    JS_SetPropertyStr(ctx, perf, "navigation", navlegacy);
    {
        JSAtom at = JS_NewAtom(ctx, "memory");
        JS_DefinePropertyGetSet(
            ctx, perf, at,
            JS_NewCFunction2(ctx,
                             (JSCFunction *)perf_memory_get,
                             "get memory", 0,
                             JS_CFUNC_getter, 0),
            JS_UNDEFINED,
            JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        JS_FreeAtom(ctx, at);
    }
    g_perf.perf_obj = JS_DupValue(ctx, perf);
    JS_SetPropertyStr(ctx, glob, "performance", perf);
    /* PerformanceObserver */
    {
        JSClassDef def;
        JS_NewClassID(&perf_class_id);
        memset(&def, 0, sizeof def);
        def.class_name = "PerformanceObserver";
        def.finalizer = perf_finalizer;
        JS_NewClass(rt, perf_class_id, &def);
    }
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, obs_funcs,
        (int)(sizeof obs_funcs / sizeof obs_funcs[0]));
    g_perf.proto_obs = proto;
    ctor = JS_NewCFunction2(ctx, perf_obs_ctor,
                            "PerformanceObserver", 1,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, proto));
    JS_SetPropertyStr(ctx, proto, "constructor",
                      JS_DupValue(ctx, ctor));
    {
        JSValue types = JS_NewArray(ctx);
        for (i = 0; i < PT_NTYPES; i++)
            JS_SetPropertyUint32(
                ctx, types, (uint32_t)i,
                JS_NewString(ctx, perf_type_names[i]));
        JS_SetPropertyStr(ctx, ctor, "supportedEntryTypes",
                          types);
    }
    JS_SetPropertyStr(ctx, glob, "PerformanceObserver", ctor);
    /* entry constructors: illegal, for feature checks */
    {
        static const char *names[] = {
            "Performance", "PerformanceEntry",
            "PerformanceMark", "PerformanceMeasure",
            "PerformanceNavigationTiming",
            "PerformanceResourceTiming",
            "PerformanceLongTaskTiming",
            "PerformanceObserverEntryList", 0
        };
        for (i = 0; names[i]; i++) {
            JSValue c = JS_NewCFunction2(
                ctx, perf_illegal_ctor, names[i], 0,
                JS_CFUNC_constructor, 0);
            JS_SetPropertyStr(ctx, c, "prototype",
                              JS_NewObject(ctx));
            JS_SetPropertyStr(ctx, glob, names[i], c);
        }
    }
    perf_marker("install", g_perf.nent, g_perf.nres);
}
