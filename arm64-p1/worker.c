/* worker.c - WORKER-S1: Web Workers subset.
 *
 * Compiled in the BUILD_UI float group (QuickJS cluster);
 * everything exposed to jsrun.c is plain C.
 *
 * Scheduling model (stated, single-threaded guest): each
 * dedicated/shared worker is its own JSRuntime realm, but
 * all realms share the one UI thread. Tasks (worker init,
 * message delivery, worker timers, port delivery) run
 * cooperatively from worker_tick() in js_tick, one task
 * at a time, each under a wall-clock interrupt budget.
 * A long worker computation therefore blocks the page
 * while it runs (no true parallelism - the honest
 * deviation), and terminate() cannot preempt a running
 * task; it discards queued work and frees the realm at
 * the next tick. Message order per channel is FIFO.
 *
 * Surface: Worker (dedicated, incl. nested workers from
 * a worker realm), SharedWorker (same page, keyed by
 * resolved URL + name; not shared across tabs - stated),
 * MessageChannel/MessagePort (incl. transferring a port
 * to a worker), postMessage with structured clone +
 * transfer list (ArrayBuffer detach, MessagePort move),
 * importScripts (synchronous), worker fetch() subset
 * (synchronous network under a resolved promise),
 * setTimeout/setInterval, console, location, navigator,
 * name, close(), onerror/onmessage/onmessageerror +
 * addEventListener, structuredClone(), Blob/File in the
 * worker realm, URL.createObjectURL for Blob (blob: and
 * data: worker scripts work). Module workers throw
 * TypeError (stated). WebAssembly is absent inside the
 * worker realm (the WASM-S1/S2 state is per-page; stated,
 * not faked). SharedArrayBuffer is truly shared memory:
 * posting one shares the backing store (no copy), so
 * Atomics load/store/RMW in either realm see each
 * other's writes; Atomics.wait never blocks the single
 * agent (finite timeout returns "timed-out" immediately,
 * infinite wait throws, notify returns 0 - the WASM-S2
 * single-threaded-agent rule). WASM threads therefore
 * still run on one agent; a shared memory can be handed
 * to a worker but no second agent executes concurrently.
 *
 * Caps: 16 worker realms/page, 32 clients, 32 ports,
 * 96 queued tasks, script <= 256 KiB, cloned message
 * <= 1 MiB, 16 timers/worker. Background tabs: worker
 * state rides the TAB-S2 live blob, so a kept page's
 * workers pause with it and resume on restore.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "quickjs.h"
#include "csp.h" /* CSP-S1 */
#include "coopcoep.h" /* COOPCOEP-S1 */
#include "fetchmeta.h" /* FETCHMETA-S1 */
#include "wgate.h" /* WGATE-S1 */
extern void ui_ck_suppress_set(int v);
/* WGATE-S6: credentials same-origin per hop around
   one importScripts host fetch; 0 disarms */
extern void ui_ck_same_origin_set(const char *realm_url);

extern void *malloc(size_t);
extern void *calloc(size_t, size_t);
extern void *realloc(void *, size_t);
extern void free(void *);

typedef uint64_t u64;
extern u64 js_host_millis(void);
extern void js_host_marker(const char *text);
extern void js_host_console(int kind, const char *text);
extern int js_host_cores(void);
extern void js_invoke(void *fn, void *arg, void *stack_top);
extern void js_burst_call(void (*fn)(void *), void *arg);
/* ui.c synchronous network + URL resolution (SW-S1 bridge) */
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
/* jsrun.c page Blob/File bridge */
extern int js_blob_info_c(JSValueConst v,
                          const unsigned char **data,
                          size_t *len, char *type, int tcap,
                          char *name, int ncap, int *is_file);
extern JSValue js_blob_make_c(JSContext *ctx,
                              const unsigned char *data,
                              size_t len, const char *type,
                              const char *name, int is_file);

#define WK_MAX_WORKERS 16
#define WK_MAX_CLIENTS 32
#define WK_MAX_PORTS 32
#define WK_MAX_TASKS 96
#define WK_MAX_TIMERS 16
#define WK_MAX_SAB 32
#define WK_MAX_BLOBURL 16
#define WK_URL_MAX 512
#define WK_SCRIPT_MAX (256 * 1024)
#define WK_MSG_MAX (1024 * 1024)
#define WK_TASK_BUDGET_MS 5000

static unsigned char g_wk_stack[1 << 20]
    __attribute__((aligned(16)));

/* ---------- small utils ---------- */
static void wk_scopy(char *dst, const char *src, int cap)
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
static int wk_slen(const char *s)
{
    int n = 0;
    while (s && s[n])
        n++;
    return n;
}
static int wk_eq(const char *a, const char *b)
{
    int i = 0;
    while (a[i] && a[i] == b[i])
        i++;
    return a[i] == b[i];
}
static int wk_starts(const char *s, const char *pre)
{
    int i = 0;
    while (pre[i]) {
        if (s[i] != pre[i])
            return 0;
        i++;
    }
    return 1;
}
static char *wk_strdup(const char *s)
{
    int n = wk_slen(s);
    char *p = (char *)malloc((size_t)n + 1);
    if (p)
        memcpy(p, s, (size_t)n + 1);
    return p;
}
static void wk_marker(const char *a, const char *b)
{
    char buf[640];
    snprintf(buf, sizeof buf, "worker %s%s", a, b ? b : "");
    js_host_marker(buf);
}
/* origin of an http(s) URL, default port stripped;
   "null" otherwise (ORIGIN-S1 serialization; blob:
   carries its creator origin) */
static void wk_origin_of(const char *url, char *out, int cap)
{
    const char *p;
    const char *auth, *end;
    int n, https;
    if (wk_starts(url, "blob:")) {
        wk_origin_of(url + 5, out, cap);
        return;
    }
    p = strstr(url, "://");
    if (!p) {
        wk_scopy(out, "null", cap);
        return;
    }
    https = (p - url == 5);
    if (!(p - url == 4 || https)) {
        wk_scopy(out, "null", cap);
        return;
    }
    auth = p + 3;
    end = auth;
    while (*end && *end != '/' && *end != '?' && *end != '#')
        end++;
    n = (int)(end - url);
    /* strip default port */
    {
        const char *colon = 0, *q;
        int bracket = auth[0] == '[';
        for (q = auth; q < end; q++) {
            if (bracket) {
                if (*q == ']')
                    bracket = 0;
            } else if (*q == ':')
                colon = q;
        }
        if (colon) {
            int port = 0;
            const char *r;
            for (r = colon + 1; r < end; r++)
                if (*r >= '0' && *r <= '9')
                    port = port * 10 + (*r - '0');
            if (port == (https ? 443 : 80))
                n = (int)(colon - url);
        }
    }
    if (n >= cap)
        n = cap - 1;
    memcpy(out, url, (size_t)n);
    out[n] = 0;
    /* lowercase scheme+authority */
    {
        int i;
        for (i = 0; out[i]; i++)
            if (out[i] >= 'A' && out[i] <= 'Z')
                out[i] = (char)(out[i] + 32);
    }
}

/* ---------- state tables (TAB-S2 live blob) ---------- */
struct wk_timer {
    int active, interval;
    u64 due;
    JSValue fn;
};
struct wk_worker {
    int used, shared;
    int state; /* 0 loading 1 ready 2 closed 3 dead */
    JSRuntime *rt;
    JSContext *ctx;
    int client;       /* this worker's own client slot */
    int owner_client; /* dedicated: creating client */
    char url[WK_URL_MAX];
    char name[64];
    char origin[320];
    char *script;
    int script_len;
    JSValue owner_obj; /* dedicated Worker object */
    int owner_obj_filled;
    struct wk_timer timers[WK_MAX_TIMERS];
    int timer_seq;
    int init_queued;
    JSValue rej_promise[4];
    JSValue rej_reason[4];
    int nrej;
    u64 deadline;
    int interrupted;
};
struct wk_client {
    int used;
    int kind; /* 0 page, 1 worker realm */
    JSContext *ctx;
    JSRuntime *rt;
    int worker; /* kind 1: worker index */
    char base_url[WK_URL_MAX];
    char origin[320];
};
struct wk_port {
    int used;
    int peer;
    int client; /* realm the port object lives in */
    int started, closed, entangled;
    JSValue obj;
    int obj_filled;
    int shared_worker; /* >=0: this is a shared-worker port */
    JSValue owner_obj; /* SharedWorker object (client side) */
    int owner_obj_filled;
};
enum {
    WK_TASK_INIT = 1,   /* eval worker script */
    WK_TASK_TO_WORKER,  /* message -> dedicated worker */
    WK_TASK_TO_OWNER,   /* message -> owner client */
    WK_TASK_ERR_OWNER,  /* error -> owner client */
    WK_TASK_TO_PORT,    /* message -> port */
    WK_TASK_CONNECT     /* connect event -> shared worker */
};
struct wk_task {
    int used, kind, worker, client, port;
    unsigned char *data;
    int len;
    char *err_msg, *err_file;
    int err_line;
    int seq;
};
struct wk_sab_block {
    int ref;
    int len;
    unsigned char data[1];
};
struct wk_sab_ent {
    unsigned char *ptr;
    struct wk_sab_block *blk;
};
struct wk_bloburl {
    int used, id;
    unsigned char *data;
    int len;
    char type[64];
};
struct wk_state {
    struct wk_worker workers[WK_MAX_WORKERS];
    struct wk_client clients[WK_MAX_CLIENTS];
    struct wk_port ports[WK_MAX_PORTS];
    struct wk_task tasks[WK_MAX_TASKS];
    struct wk_sab_ent sabs[WK_MAX_SAB];
    struct wk_bloburl bloburls[WK_MAX_BLOBURL];
    int task_seq;
    int bloburl_seq;
    int page_client;
};
static struct wk_state g_wk;
void *worker_live_table(int *size)
{
    *size = (int)sizeof(g_wk);
    return &g_wk;
}

static JSClassID g_wk_worker_class_id, g_wk_shared_class_id,
    g_wk_port_class_id, g_wk_channel_class_id,
    g_wk_blob_class_id, g_wk_file_class_id;
struct wk_objref {
    int worker, client, port;
};
static void wk_objref_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    free(JS_GetOpaque(val, g_wk_worker_class_id));
    free(JS_GetOpaque(val, g_wk_shared_class_id));
    free(JS_GetOpaque(val, g_wk_port_class_id));
    free(JS_GetOpaque(val, g_wk_channel_class_id));
}
struct wk_blob {
    unsigned char *data;
    size_t len;
    char type[64];
    char name[64];
    int is_file;
};
static void wk_blob_finalizer(JSRuntime *rt, JSValue val)
{
    struct wk_blob *b =
        (struct wk_blob *)JS_GetOpaque(val, g_wk_blob_class_id);
    if (!b)
        b = (struct wk_blob *)JS_GetOpaque(val,
                                           g_wk_file_class_id);
    (void)rt;
    if (b) {
        free(b->data);
        free(b);
    }
}
static struct wk_blob *wk_blob_of(JSValueConst v)
{
    struct wk_blob *b =
        (struct wk_blob *)JS_GetOpaque(v, g_wk_blob_class_id);
    if (!b)
        b = (struct wk_blob *)JS_GetOpaque(v,
                                           g_wk_file_class_id);
    return b;
}
static JSValue wk_blob_wrap(JSContext *ctx,
                            const unsigned char *data,
                            size_t len, const char *type,
                            const char *name, int is_file)
{
    struct wk_blob *b =
        (struct wk_blob *)calloc(1, sizeof *b);
    JSValue o;
    if (!b)
        return JS_ThrowOutOfMemory(ctx);
    b->data = (unsigned char *)malloc(len ? len : 1);
    if (!b->data) {
        free(b);
        return JS_ThrowOutOfMemory(ctx);
    }
    memcpy(b->data, data, len);
    b->len = len;
    b->is_file = is_file;
    wk_scopy(b->type, type ? type : "", (int)sizeof b->type);
    wk_scopy(b->name, name ? name : "", (int)sizeof b->name);
    o = JS_NewObjectClass(ctx, is_file ? g_wk_file_class_id
                                       : g_wk_blob_class_id);
    if (JS_IsException(o)) {
        free(b->data);
        free(b);
        return o;
    }
    JS_SetOpaque(o, b);
    return o;
}

/* ---------- structured clone ---------- */
struct wk_w {
    unsigned char *buf;
    int len, cap, err;
};
static void wk_w_bytes(struct wk_w *w, const void *p, int n)
{
    if (w->err)
        return;
    if (w->len + n > WK_MSG_MAX) {
        w->err = 2; /* too big */
        return;
    }
    if (w->len + n > w->cap) {
        int ncap = w->cap ? w->cap : 256;
        unsigned char *nb;
        while (ncap < w->len + n)
            ncap *= 2;
        nb = (unsigned char *)realloc(w->buf, (size_t)ncap);
        if (!nb) {
            w->err = 1;
            return;
        }
        w->buf = nb;
        w->cap = ncap;
    }
    memcpy(w->buf + w->len, p, (size_t)n);
    w->len += n;
}
static void wk_w_u8(struct wk_w *w, int v)
{
    unsigned char b = (unsigned char)v;
    wk_w_bytes(w, &b, 1);
}
static void wk_w_u32(struct wk_w *w, uint32_t v)
{
    unsigned char b[4];
    b[0] = (unsigned char)v;
    b[1] = (unsigned char)(v >> 8);
    b[2] = (unsigned char)(v >> 16);
    b[3] = (unsigned char)(v >> 24);
    wk_w_bytes(w, b, 4);
}
static void wk_w_f64(struct wk_w *w, double d)
{
    unsigned char b[8];
    memcpy(b, &d, 8);
    wk_w_bytes(w, b, 8);
}
static void wk_w_str(struct wk_w *w, const char *s, int n)
{
    wk_w_u32(w, (uint32_t)n);
    wk_w_bytes(w, s, n);
}
struct wk_r {
    const unsigned char *buf;
    int len, pos, err;
    JSValue *refs;
    int nrefs, caprefs;
    int dest_worker; /* realm kind for Blob/File rebuild */
    int dest_client;
};
static JSValue wk_last_ports[8];
static int wk_last_nports;
static int wk_r_u8(struct wk_r *r)
{
    if (r->pos + 1 > r->len) {
        r->err = 1;
        return 0;
    }
    return r->buf[r->pos++];
}
static uint32_t wk_r_u32(struct wk_r *r)
{
    uint32_t v = 0;
    int i;
    for (i = 0; i < 4; i++)
        v |= (uint32_t)wk_r_u8(r) << (8 * i);
    return v;
}
static double wk_r_f64(struct wk_r *r)
{
    double d = 0;
    if (r->pos + 8 > r->len) {
        r->err = 1;
        return 0;
    }
    memcpy(&d, r->buf + r->pos, 8);
    r->pos += 8;
    return d;
}
static int wk_is_instance(JSContext *ctx, JSValueConst v,
                          const char *ctor_name)
{
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, glob, ctor_name);
    int r = 0;
    if (JS_IsFunction(ctx, ctor))
        r = JS_IsInstanceOf(ctx, v, ctor);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, glob);
    return r == 1;
}
static JSValue wk_call_ctor(JSContext *ctx, const char *name,
                            int argc, JSValue *argv)
{
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, glob, name);
    JSValue v = JS_CallConstructor(ctx, ctor, argc, argv);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, glob);
    return v;
}
static JSValue wk_get_prop_str(JSContext *ctx, JSValueConst v,
                               const char *name)
{
    return JS_GetPropertyStr(ctx, v, name);
}
static char *wk_prop_cstr(JSContext *ctx, JSValueConst v,
                          const char *name, int *out_len)
{
    JSValue pv = JS_GetPropertyStr(ctx, v, name);
    size_t n = 0;
    const char *s;
    char *copy = 0;
    if (JS_IsException(pv)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        if (out_len)
            *out_len = 0;
        return wk_strdup("");
    }
    s = JS_ToCStringLen(ctx, &n, pv);
    if (s) {
        copy = (char *)malloc(n + 1);
        if (copy) {
            memcpy(copy, s, n);
            copy[n] = 0;
        }
        JS_FreeCString(ctx, s);
    }
    JS_FreeValue(ctx, pv);
    if (out_len)
        *out_len = copy ? (int)n : 0;
    return copy ? copy : wk_strdup("");
}

#define WK_MAX_SEEN 512
struct wk_ser {
    JSContext *ctx;
    struct wk_w *w;
    void *seen[WK_MAX_SEEN];
    int nseen;
    /* transfer list (sender realm values, borrowed) */
    JSValue *transfer;
    int ntransfer;
    int *transfer_done; /* per-entry: consumed */
};
static int wk_ser_value(struct wk_ser *S, JSValueConst v,
                        int depth);
static int wk_ser_ref_id(struct wk_ser *S, void *ptr,
                         int *is_new)
{
    int i;
    for (i = 0; i < S->nseen; i++)
        if (S->seen[i] == ptr) {
            *is_new = 0;
            return i;
        }
    if (S->nseen >= WK_MAX_SEEN)
        return -1;
    S->seen[S->nseen] = ptr;
    *is_new = 1;
    return S->nseen++;
}
static int wk_transfer_index(struct wk_ser *S, JSValueConst v)
{
    int i;
    for (i = 0; i < S->ntransfer; i++)
        if (JS_VALUE_GET_PTR(S->transfer[i]) ==
            JS_VALUE_GET_PTR(v))
            return i;
    return -1;
}
static const char *const wk_ta_names[] = {
    "Int8Array", "Uint8Array", "Uint8ClampedArray",
    "Int16Array", "Uint16Array", "Int32Array",
    "Uint32Array", "Float32Array", "Float64Array",
    "BigInt64Array", "BigUint64Array",
};
#define WK_NTA 11
/* returns 0 ok, -1 DataCloneError, -2 exception pending */
static int wk_ser_value(struct wk_ser *S, JSValueConst v,
                        int depth)
{
    JSContext *ctx = S->ctx;
    struct wk_w *w = S->w;
    int tag = JS_VALUE_GET_TAG(v);
    if (depth > 64)
        return -1;
    if (tag == JS_TAG_UNDEFINED) {
        wk_w_u8(w, 'u');
        return 0;
    }
    if (tag == JS_TAG_NULL) {
        wk_w_u8(w, 'n');
        return 0;
    }
    if (tag == JS_TAG_BOOL) {
        wk_w_u8(w, JS_ToBool(ctx, v) ? 't' : 'f');
        return 0;
    }
    if (tag == JS_TAG_INT || tag == JS_TAG_FLOAT64) {
        double d;
        JS_ToFloat64(ctx, &d, v);
        wk_w_u8(w, 'd');
        wk_w_f64(w, d);
        return 0;
    }
    if (tag == JS_TAG_STRING) {
        size_t n;
        const char *s = JS_ToCStringLen(ctx, &n, v);
        if (!s)
            return -2;
        wk_w_u8(w, 's');
        wk_w_str(w, s, (int)n);
        JS_FreeCString(ctx, s);
        return 0;
    }
    if (JS_IsBigInt(ctx, v)) {
        JSValue sv = JS_ToString(ctx, v);
        size_t n;
        const char *s;
        if (JS_IsException(sv))
            return -2;
        s = JS_ToCStringLen(ctx, &n, sv);
        wk_w_u8(w, 'G');
        wk_w_str(w, s ? s : "0", s ? (int)n : 1);
        if (s)
            JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, sv);
        return 0;
    }
    if (tag != JS_TAG_OBJECT)
        return -1; /* symbol etc. */
    if (JS_IsFunction(ctx, v))
        return -1;
    {
        void *ptr = JS_VALUE_GET_PTR(v);
        int is_new = 0, id, ti, i;
        /* MessagePort: transfer-only */
        {
            struct wk_objref *ref =
                (struct wk_objref *)JS_GetOpaque(
                    v, g_wk_port_class_id);
            if (ref) {
                ti = wk_transfer_index(S, v);
                if (ti < 0 || S->transfer_done[ti])
                    return -1;
                if (ref->port < 0 ||
                    !g_wk.ports[ref->port].used ||
                    g_wk.ports[ref->port].closed)
                    return -1;
                S->transfer_done[ti] = 1;
                wk_w_u8(w, 'P');
                wk_w_u32(w, (uint32_t)ref->port);
                return 0;
            }
        }
        id = wk_ser_ref_id(S, ptr, &is_new);
        if (id < 0)
            return -1;
        if (!is_new) {
            wk_w_u8(w, 'R');
            wk_w_u32(w, (uint32_t)id);
            return 0;
        }
        /* Blob / File (page class via jsrun, worker class) */
        {
            const unsigned char *data = 0;
            size_t blen = 0;
            char type[64], name[64];
            int is_file = 0;
            struct wk_blob *wb = wk_blob_of(v);
            if (wb) {
                data = wb->data;
                blen = wb->len;
                wk_scopy(type, wb->type, sizeof type);
                wk_scopy(name, wb->name, sizeof name);
                is_file = wb->is_file;
            } else if (js_blob_info_c(v, &data, &blen, type,
                                      sizeof type, name,
                                      sizeof name, &is_file)) {
                /* data points into the page blob */
            } else {
                data = 0;
            }
            if (data || wb) {
                wk_w_u8(w, 'b');
                wk_w_u32(w, (uint32_t)id);
                wk_w_u8(w, is_file ? 1 : 0);
                wk_w_str(w, type, wk_slen(type));
                wk_w_str(w, name, wk_slen(name));
                wk_w_u32(w, (uint32_t)blen);
                wk_w_bytes(w, data, (int)blen);
                return 0;
            }
        }
        if (wk_is_instance(ctx, v, "Date")) {
            JSValue t = wk_get_prop_str(ctx, v, "getTime");
            JSValue r = JS_Call(ctx, t, v, 0, 0);
            double d;
            JS_FreeValue(ctx, t);
            if (JS_IsException(r))
                return -2;
            JS_ToFloat64(ctx, &d, r);
            JS_FreeValue(ctx, r);
            wk_w_u8(w, 'D');
            wk_w_u32(w, (uint32_t)id);
            wk_w_f64(w, d);
            return 0;
        }
        if (wk_is_instance(ctx, v, "RegExp")) {
            int sl, fl;
            char *src = wk_prop_cstr(ctx, v, "source", &sl);
            char *flags = wk_prop_cstr(ctx, v, "flags", &fl);
            JSValue lv = wk_get_prop_str(ctx, v, "lastIndex");
            double li = 0;
            JS_ToFloat64(ctx, &li, lv);
            JS_FreeValue(ctx, lv);
            wk_w_u8(w, 'X');
            wk_w_u32(w, (uint32_t)id);
            wk_w_str(w, src, sl);
            wk_w_str(w, flags, fl);
            wk_w_f64(w, li);
            free(src);
            free(flags);
            return 0;
        }
        /* SharedArrayBuffer: share backing, never copy */
        {
            size_t blen = 0;
            uint8_t *p = JS_GetArrayBuffer(ctx, &blen, v);
            int sab = -1;
            if (p) {
                for (i = 0; i < WK_MAX_SAB; i++)
                    if (g_wk.sabs[i].ptr == p &&
                        g_wk.sabs[i].blk) {
                        sab = i;
                        break;
                    }
            } else {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
            if (sab >= 0) {
                if (wk_transfer_index(S, v) >= 0)
                    return -1;
                g_wk.sabs[sab].blk->ref++;
                wk_w_u8(w, 'H');
                wk_w_u32(w, (uint32_t)id);
                wk_w_u32(w, (uint32_t)sab);
                return 0;
            }
            if (p && wk_is_instance(ctx, v, "ArrayBuffer")) {
                ti = wk_transfer_index(S, v);
                wk_w_u8(w, 'B');
                wk_w_u32(w, (uint32_t)id);
                wk_w_u32(w, (uint32_t)blen);
                wk_w_bytes(w, p, (int)blen);
                if (ti >= 0)
                    S->transfer_done[ti] = 2; /* detach after */
                return 0;
            }
        }
        /* typed arrays + DataView: buffer as subvalue so
           buffer identity survives the clone */
        for (i = 0; i < WK_NTA; i++) {
            if (wk_is_instance(ctx, v, wk_ta_names[i])) {
                size_t off, blen, bpe;
                JSValue buf = JS_GetTypedArrayBuffer(
                    ctx, v, &off, &blen, &bpe);
                JSValue lv;
                int64_t n = 0;
                int rc;
                if (JS_IsException(buf)) {
                    JS_FreeValue(ctx, JS_GetException(ctx));
                    return -1;
                }
                lv = wk_get_prop_str(ctx, v, "length");
                JS_ToInt64(ctx, &n, lv);
                JS_FreeValue(ctx, lv);
                wk_w_u8(w, 'y');
                wk_w_u32(w, (uint32_t)id);
                wk_w_u8(w, i);
                wk_w_u32(w, (uint32_t)off);
                wk_w_u32(w, (uint32_t)n);
                rc = wk_ser_value(S, buf, depth + 1);
                JS_FreeValue(ctx, buf);
                return rc;
            }
        }
        if (wk_is_instance(ctx, v, "DataView")) {
            JSValue buf = wk_get_prop_str(ctx, v, "buffer");
            JSValue ov = wk_get_prop_str(ctx, v, "byteOffset");
            JSValue lv = wk_get_prop_str(ctx, v, "byteLength");
            double off = 0, n = 0;
            int rc;
            JS_ToFloat64(ctx, &off, ov);
            JS_ToFloat64(ctx, &n, lv);
            JS_FreeValue(ctx, ov);
            JS_FreeValue(ctx, lv);
            wk_w_u8(w, 'V');
            wk_w_u32(w, (uint32_t)id);
            wk_w_u32(w, (uint32_t)off);
            wk_w_u32(w, (uint32_t)n);
            rc = wk_ser_value(S, buf, depth + 1);
            JS_FreeValue(ctx, buf);
            return rc;
        }
        if (wk_is_instance(ctx, v, "Map") ||
            wk_is_instance(ctx, v, "Set")) {
            int is_map = wk_is_instance(ctx, v, "Map");
            JSValue entries_fn =
                wk_get_prop_str(ctx, v, "entries");
            JSValue iter = JS_Call(ctx, entries_fn, v, 0, 0);
            JS_FreeValue(ctx, entries_fn);
            if (JS_IsException(iter))
                return -2;
            wk_w_u8(w, is_map ? 'M' : 'E');
            wk_w_u32(w, (uint32_t)id);
            for (;;) {
                JSValue next_fn =
                    wk_get_prop_str(ctx, iter, "next");
                JSValue step =
                    JS_Call(ctx, next_fn, iter, 0, 0);
                JSValue done, val;
                int rc;
                JS_FreeValue(ctx, next_fn);
                if (JS_IsException(step)) {
                    JS_FreeValue(ctx, iter);
                    return -2;
                }
                done = wk_get_prop_str(ctx, step, "done");
                if (JS_ToBool(ctx, done)) {
                    JS_FreeValue(ctx, done);
                    JS_FreeValue(ctx, step);
                    break;
                }
                JS_FreeValue(ctx, done);
                val = wk_get_prop_str(ctx, step, "value");
                wk_w_u8(w, 1);
                if (is_map) {
                    JSValue k =
                        JS_GetPropertyUint32(ctx, val, 0);
                    JSValue vv =
                        JS_GetPropertyUint32(ctx, val, 1);
                    rc = wk_ser_value(S, k, depth + 1);
                    JS_FreeValue(ctx, k);
                    if (!rc)
                        rc = wk_ser_value(S, vv, depth + 1);
                    JS_FreeValue(ctx, vv);
                } else {
                    JSValue vv =
                        JS_GetPropertyUint32(ctx, val, 1);
                    rc = wk_ser_value(S, vv, depth + 1);
                    JS_FreeValue(ctx, vv);
                }
                JS_FreeValue(ctx, val);
                JS_FreeValue(ctx, step);
                if (rc) {
                    JS_FreeValue(ctx, iter);
                    return rc;
                }
            }
            wk_w_u8(w, 0);
            JS_FreeValue(ctx, iter);
            return 0;
        }
        if (wk_is_instance(ctx, v, "Error")) {
            int nl, ml;
            char *name = wk_prop_cstr(ctx, v, "name", &nl);
            char *msg = wk_prop_cstr(ctx, v, "message", &ml);
            wk_w_u8(w, 'e');
            wk_w_u32(w, (uint32_t)id);
            wk_w_str(w, name, nl);
            wk_w_str(w, msg, ml);
            free(name);
            free(msg);
            return 0;
        }
        if (wk_is_instance(ctx, v, "Number") ||
            wk_is_instance(ctx, v, "String") ||
            wk_is_instance(ctx, v, "Boolean")) {
            JSValue prim;
            {
                JSValue vo =
                    JS_GetPropertyStr(ctx, v, "valueOf");
                prim = JS_Call(ctx, vo, v, 0, 0);
                JS_FreeValue(ctx, vo);
            }
            int rc;
            if (JS_IsException(prim))
                return -2;
            wk_w_u8(w, 'W');
            wk_w_u32(w, (uint32_t)id);
            rc = wk_ser_value(S, prim, depth + 1);
            JS_FreeValue(ctx, prim);
            return rc;
        }
        if (wk_is_instance(ctx, v, "WeakMap") ||
            wk_is_instance(ctx, v, "WeakSet") ||
            wk_is_instance(ctx, v, "Promise"))
            return -1;
        if (JS_IsArray(ctx, v)) {
            JSValue lv = wk_get_prop_str(ctx, v, "length");
            int64_t n = 0, k;
            if (JS_IsException(lv))
                return -2;
            JS_ToInt64(ctx, &n, lv);
            JS_FreeValue(ctx, lv);
            if (n < 0 || n > 1000000)
                return -1;
            wk_w_u8(w, 'a');
            wk_w_u32(w, (uint32_t)id);
            wk_w_u32(w, (uint32_t)n);
            for (k = 0; k < n; k++) {
                JSValue item =
                    JS_GetPropertyUint32(ctx, v, (uint32_t)k);
                int rc;
                if (JS_IsException(item))
                    return -2;
                rc = wk_ser_value(S, item, depth + 1);
                JS_FreeValue(ctx, item);
                if (rc)
                    return rc;
            }
            return 0;
        }
        /* plain object: own enumerable string keys;
           symbol keys dropped (spec), class instances
           clone as plain objects (spec) */
        {
            JSPropertyEnum *tab = 0;
            uint32_t count = 0, k;
            struct wk_w body;
            int nprops = 0, rc = 0;
            memset(&body, 0, sizeof body);
            if (JS_GetOwnPropertyNames(
                    ctx, &tab, &count, v,
                    JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0)
                return -2;
            {
                struct wk_w *save = S->w;
                S->w = &body;
                for (k = 0; k < count && !rc; k++) {
                    const char *name =
                        JS_AtomToCString(ctx, tab[k].atom);
                    JSValue item;
                    if (!name) {
                        rc = -2;
                        break;
                    }
                    item = JS_GetProperty(ctx, v, tab[k].atom);
                    if (JS_IsException(item)) {
                        JS_FreeCString(ctx, name);
                        rc = -2;
                        break;
                    }
                    wk_w_str(&body, name, wk_slen(name));
                    JS_FreeCString(ctx, name);
                    rc = wk_ser_value(S, item, depth + 1);
                    JS_FreeValue(ctx, item);
                    if (!rc)
                        nprops++;
                }
                S->w = save;
            }
            for (k = 0; k < count; k++)
                JS_FreeAtom(ctx, tab[k].atom);
            free(tab);
            if (rc || body.err) {
                free(body.buf);
                return rc ? rc : -1;
            }
            wk_w_u8(w, 'o');
            wk_w_u32(w, (uint32_t)id);
            wk_w_u32(w, (uint32_t)nprops);
            wk_w_bytes(w, body.buf, body.len);
            free(body.buf);
            return 0;
        }
    }
}

static void wk_sab_free(JSRuntime *rt, void *opaque, void *ptr)
{
    struct wk_sab_block *blk = (struct wk_sab_block *)opaque;
    int i;
    (void)rt;
    (void)ptr;
    if (!blk)
        return;
    if (--blk->ref > 0)
        return;
    for (i = 0; i < WK_MAX_SAB; i++)
        if (g_wk.sabs[i].blk == blk) {
            g_wk.sabs[i].blk = 0;
            g_wk.sabs[i].ptr = 0;
        }
    free(blk);
}
static JSValue wk_sab_wrap(JSContext *ctx,
                           struct wk_sab_block *blk)
{
    JSValue v = JS_NewArrayBuffer(ctx, blk->data,
                                  (size_t)blk->len,
                                  wk_sab_free, blk, 0);
    JSValue glob, ctor, proto;
    if (JS_IsException(v))
        return v;
    glob = JS_GetGlobalObject(ctx);
    ctor = JS_GetPropertyStr(ctx, glob, "SharedArrayBuffer");
    if (JS_IsObject(ctor)) {
        proto = JS_GetPropertyStr(ctx, ctor, "prototype");
        if (JS_IsObject(proto))
            JS_SetPrototype(ctx, v, proto);
        JS_FreeValue(ctx, proto);
    }
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, glob);
    return v;
}
/* COOPCOEP-S1: our SAB object is a plain ArrayBuffer
   class instance over registry-managed shared backing,
   so the native SharedArrayBuffer.prototype byteLength
   getter (class-checked) throws on it. The ctor gets a
   fresh prototype with this getter instead. */
static JSValue wk_sab_bytelen(JSContext *ctx,
                              JSValueConst t, int magic)
{
    size_t len = 0;
    (void)magic;
    if (!JS_GetArrayBuffer(ctx, &len, t))
        return JS_EXCEPTION;
    return JS_NewInt64(ctx, (int64_t)len);
}
static JSValue wk_sab_ctor(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv)
{
    double dn = 0;
    int n, i;
    struct wk_sab_block *blk;
    (void)t;
    if (argc > 0)
        JS_ToFloat64(ctx, &dn, argv[0]);
    if (!(dn >= 0) || dn > (16 << 20))
        return JS_ThrowRangeError(ctx, "invalid length");
    n = (int)dn;
    for (i = 0; i < WK_MAX_SAB; i++)
        if (!g_wk.sabs[i].blk)
            break;
    if (i >= WK_MAX_SAB)
        return JS_ThrowRangeError(ctx,
                                  "too many SharedArrayBuffers");
    blk = (struct wk_sab_block *)calloc(
        1, sizeof(struct wk_sab_block) + (size_t)n);
    if (!blk)
        return JS_ThrowOutOfMemory(ctx);
    blk->ref = 1;
    blk->len = n;
    g_wk.sabs[i].blk = blk;
    g_wk.sabs[i].ptr = blk->data;
    return wk_sab_wrap(ctx, blk);
}
/* RESIDUAL-S2: SharedArrayBuffer.prototype.slice -
   a fresh SAB holding a copy of the range */
static JSValue wk_sab_slice(JSContext *ctx,
                            JSValueConst t, int argc,
                            JSValueConst *argv)
{
    size_t len = 0;
    unsigned char *data;
    double ds = 0, de;
    long start, end, n;
    int i;
    struct wk_sab_block *blk;
    JSValue out;
    data = JS_GetArrayBuffer(ctx, &len, t);
    if (!data)
        return JS_EXCEPTION;
    de = (double)len;
    if (argc > 0 && !JS_IsUndefined(argv[0]))
        JS_ToFloat64(ctx, &ds, argv[0]);
    if (argc > 1 && !JS_IsUndefined(argv[1]))
        JS_ToFloat64(ctx, &de, argv[1]);
    start = ds < 0 ? (long)len + (long)ds : (long)ds;
    end = de < 0 ? (long)len + (long)de : (long)de;
    if (start < 0) start = 0;
    if (start > (long)len) start = (long)len;
    if (end < start) end = start;
    if (end > (long)len) end = (long)len;
    n = end - start;
    for (i = 0; i < WK_MAX_SAB; i++)
        if (!g_wk.sabs[i].blk)
            break;
    if (i >= WK_MAX_SAB)
        return JS_ThrowRangeError(
            ctx, "too many SharedArrayBuffers");
    blk = (struct wk_sab_block *)calloc(
        1, sizeof(struct wk_sab_block) + (size_t)n);
    if (!blk)
        return JS_ThrowOutOfMemory(ctx);
    blk->ref = 1;
    blk->len = (int)n;
    memcpy(blk->data, data + start, (size_t)n);
    g_wk.sabs[i].blk = blk;
    g_wk.sabs[i].ptr = blk->data;
    out = wk_sab_wrap(ctx, blk);
    return out;
}
static JSValue wk_sab_growable(JSContext *ctx,
                               JSValueConst t, int magic)
{
    (void)t; (void)magic;
    return JS_FALSE; /* no maxByteLength option yet */
}
static JSValue wk_sab_grow(JSContext *ctx,
                           JSValueConst t, int argc,
                           JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    return JS_ThrowRangeError(
        ctx, "SharedArrayBuffer is not growable");
}
static JSValue wk_illegal_ctor(JSContext *ctx, JSValueConst t,
                               int argc, JSValueConst *argv)
{
    (void)t;
    (void)argc;
    (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
static JSValue wk_dom_error(JSContext *ctx, const char *name,
                            const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name", JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return e;
}
static JSValue wk_throw_dom(JSContext *ctx, const char *name,
                            const char *msg)
{
    return JS_Throw(ctx, wk_dom_error(ctx, name, msg));
}

static int wk_r_ref_put(struct wk_r *r, JSContext *ctx,
                        uint32_t id, JSValue v)
{
    if (id >= WK_MAX_SEEN) {
        r->err = 1;
        return -1;
    }
    if ((int)id >= r->caprefs) {
        int ncap = r->caprefs ? r->caprefs : 16;
        JSValue *nr;
        while (ncap <= (int)id)
            ncap *= 2;
        nr = (JSValue *)realloc(r->refs,
                                sizeof(JSValue) * (size_t)ncap);
        if (!nr) {
            r->err = 1;
            return -1;
        }
        while (r->caprefs < ncap)
            nr[r->caprefs++] = JS_UNDEFINED;
        r->refs = nr;
    }
    if ((int)id >= r->nrefs)
        r->nrefs = (int)id + 1;
    JS_FreeValue(ctx, r->refs[id]);
    r->refs[id] = JS_DupValue(ctx, v);
    return 0;
}
static JSValue wk_deser_value(JSContext *ctx, struct wk_r *r,
                              int depth);
static char *wk_r_str(struct wk_r *r, int *out_len)
{
    uint32_t n = wk_r_u32(r);
    char *s;
    if (r->err || r->pos + (int)n > r->len) {
        r->err = 1;
        if (out_len)
            *out_len = 0;
        return wk_strdup("");
    }
    s = (char *)malloc(n + 1);
    if (!s) {
        r->err = 1;
        return wk_strdup("");
    }
    memcpy(s, r->buf + r->pos, n);
    s[n] = 0;
    r->pos += (int)n;
    if (out_len)
        *out_len = (int)n;
    return s;
}
static JSValue wk_port_make(JSContext *ctx, int port,
                            int client);
static JSValue wk_deser_value(JSContext *ctx, struct wk_r *r,
                              int depth)
{
    int tag;
    if (depth > 64) {
        r->err = 1;
        return JS_UNDEFINED;
    }
    tag = wk_r_u8(r);
    switch (tag) {
    case 'u':
        return JS_UNDEFINED;
    case 'n':
        return JS_NULL;
    case 't':
        return JS_NewBool(ctx, 1);
    case 'f':
        return JS_NewBool(ctx, 0);
    case 'd':
        return JS_NewFloat64(ctx, wk_r_f64(r));
    case 's': {
        int n;
        char *s = wk_r_str(r, &n);
        JSValue v = JS_NewStringLen(ctx, s, (size_t)n);
        free(s);
        return v;
    }
    case 'G': {
        int n;
        char *s = wk_r_str(r, &n);
        JSValue arg = JS_NewStringLen(ctx, s, (size_t)n);
        JSValue glob = JS_GetGlobalObject(ctx);
        JSValue fn = JS_GetPropertyStr(ctx, glob, "BigInt");
        JSValue v = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx, arg);
        JS_FreeValue(ctx, fn);
        JS_FreeValue(ctx, glob);
        free(s);
        return v;
    }
    case 'R': {
        uint32_t id = wk_r_u32(r);
        if (r->err || (int)id >= r->nrefs) {
            r->err = 1;
            return JS_UNDEFINED;
        }
        return JS_DupValue(ctx, r->refs[id]);
    }
    case 'P': {
        uint32_t port = wk_r_u32(r);
        if (r->err || port >= WK_MAX_PORTS ||
            !g_wk.ports[port].used) {
            r->err = 1;
            return JS_UNDEFINED;
        }
        /* the endpoint moves to the destination realm */
        if (g_wk.ports[port].obj_filled) {
            int sc = g_wk.ports[port].client;
            if (sc >= 0 && g_wk.clients[sc].ctx)
                JS_FreeValue(g_wk.clients[sc].ctx,
                             g_wk.ports[port].obj);
            g_wk.ports[port].obj_filled = 0;
        }
        g_wk.ports[port].client = r->dest_client;
        g_wk.ports[port].started = 0;
        {
            JSValue pv = wk_port_make(ctx, (int)port,
                                      r->dest_client);
            if (wk_last_nports < 8)
                wk_last_ports[wk_last_nports++] =
                    JS_DupValue(ctx, pv);
            return pv;
        }
    }
    case 'H': {
        uint32_t id = wk_r_u32(r);
        uint32_t sab = wk_r_u32(r);
        JSValue v;
        if (r->err || sab >= WK_MAX_SAB ||
            !g_wk.sabs[sab].blk) {
            r->err = 1;
            return JS_UNDEFINED;
        }
        v = wk_sab_wrap(ctx, g_wk.sabs[sab].blk);
        wk_r_ref_put(r, ctx, id, v);
        return v;
    }
    case 'B': {
        uint32_t id = wk_r_u32(r);
        uint32_t n = wk_r_u32(r);
        JSValue v;
        if (r->err || r->pos + (int)n > r->len) {
            r->err = 1;
            return JS_UNDEFINED;
        }
        v = JS_NewArrayBufferCopy(ctx, r->buf + r->pos, n);
        r->pos += (int)n;
        wk_r_ref_put(r, ctx, id, v);
        return v;
    }
    case 'y': {
        uint32_t id = wk_r_u32(r);
        int code = wk_r_u8(r);
        uint32_t off = wk_r_u32(r);
        uint32_t n = wk_r_u32(r);
        JSValue buf, args[3], v;
        if (r->err || code >= WK_NTA) {
            r->err = 1;
            return JS_UNDEFINED;
        }
        buf = wk_deser_value(ctx, r, depth + 1);
        if (r->err) {
            JS_FreeValue(ctx, buf);
            return JS_UNDEFINED;
        }
        args[0] = buf;
        args[1] = JS_NewUint32(ctx, off);
        args[2] = JS_NewUint32(ctx, n);
        v = wk_call_ctor(ctx, wk_ta_names[code], 3, args);
        JS_FreeValue(ctx, args[1]);
        JS_FreeValue(ctx, args[2]);
        JS_FreeValue(ctx, buf);
        if (JS_IsException(v)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            r->err = 1;
            return JS_UNDEFINED;
        }
        wk_r_ref_put(r, ctx, id, v);
        return v;
    }
    case 'V': {
        uint32_t id = wk_r_u32(r);
        uint32_t off = wk_r_u32(r);
        uint32_t n = wk_r_u32(r);
        JSValue buf, args[3], v;
        buf = wk_deser_value(ctx, r, depth + 1);
        if (r->err) {
            JS_FreeValue(ctx, buf);
            return JS_UNDEFINED;
        }
        args[0] = buf;
        args[1] = JS_NewUint32(ctx, off);
        args[2] = JS_NewUint32(ctx, n);
        v = wk_call_ctor(ctx, "DataView", 3, args);
        JS_FreeValue(ctx, args[1]);
        JS_FreeValue(ctx, args[2]);
        JS_FreeValue(ctx, buf);
        if (JS_IsException(v)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            r->err = 1;
            return JS_UNDEFINED;
        }
        wk_r_ref_put(r, ctx, id, v);
        return v;
    }
    case 'D': {
        uint32_t id = wk_r_u32(r);
        double ms = wk_r_f64(r);
        JSValue arg = JS_NewFloat64(ctx, ms);
        JSValue v = wk_call_ctor(ctx, "Date", 1, &arg);
        JS_FreeValue(ctx, arg);
        wk_r_ref_put(r, ctx, id, v);
        return v;
    }
    case 'X': {
        uint32_t id = wk_r_u32(r);
        int sl, fl;
        char *src = wk_r_str(r, &sl);
        char *flags = wk_r_str(r, &fl);
        double li = wk_r_f64(r);
        JSValue args[2], v;
        args[0] = JS_NewStringLen(ctx, src, (size_t)sl);
        args[1] = JS_NewStringLen(ctx, flags, (size_t)fl);
        v = wk_call_ctor(ctx, "RegExp", 2, args);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, args[1]);
        free(src);
        free(flags);
        if (!JS_IsException(v))
            JS_SetPropertyStr(ctx, v, "lastIndex",
                              JS_NewFloat64(ctx, li));
        wk_r_ref_put(r, ctx, id, v);
        return v;
    }
    case 'b': {
        uint32_t id = wk_r_u32(r);
        int is_file = wk_r_u8(r);
        int tl, nl;
        char *type = wk_r_str(r, &tl);
        char *name = wk_r_str(r, &nl);
        uint32_t n = wk_r_u32(r);
        JSValue v;
        if (r->err || r->pos + (int)n > r->len) {
            r->err = 1;
            free(type);
            free(name);
            return JS_UNDEFINED;
        }
        if (r->dest_worker)
            v = wk_blob_wrap(ctx, r->buf + r->pos, n, type,
                             name, is_file);
        else
            v = js_blob_make_c(ctx, r->buf + r->pos, n, type,
                               name, is_file);
        r->pos += (int)n;
        free(type);
        free(name);
        wk_r_ref_put(r, ctx, id, v);
        return v;
    }
    case 'e': {
        uint32_t id = wk_r_u32(r);
        int nl, ml;
        char *name = wk_r_str(r, &nl);
        char *msg = wk_r_str(r, &ml);
        JSValue v = wk_dom_error(ctx, name, msg);
        free(name);
        free(msg);
        wk_r_ref_put(r, ctx, id, v);
        return v;
    }
    case 'W': {
        uint32_t id = wk_r_u32(r);
        JSValue prim = wk_deser_value(ctx, r, depth + 1);
        JSValue v;
        {
            JSValue glob = JS_GetGlobalObject(ctx);
            JSValue oc =
                JS_GetPropertyStr(ctx, glob, "Object");
            v = JS_Call(ctx, oc, JS_UNDEFINED, 1, &prim);
            JS_FreeValue(ctx, oc);
            JS_FreeValue(ctx, glob);
        }
        JS_FreeValue(ctx, prim);
        wk_r_ref_put(r, ctx, id, v);
        return v;
    }
    case 'M':
    case 'E': {
        uint32_t id = wk_r_u32(r);
        int is_map = tag == 'M';
        JSValue v = wk_call_ctor(ctx, is_map ? "Map" : "Set",
                                 0, 0);
        JSValue set_fn;
        wk_r_ref_put(r, ctx, id, v);
        set_fn = wk_get_prop_str(ctx, v, is_map ? "set" : "add");
        while (wk_r_u8(r)) {
            JSValue k, val, res;
            if (is_map) {
                k = wk_deser_value(ctx, r, depth + 1);
                val = wk_deser_value(ctx, r, depth + 1);
                {
                    JSValue args[2];
                    args[0] = k;
                    args[1] = val;
                    res = JS_Call(ctx, set_fn, v, 2, args);
                }
                JS_FreeValue(ctx, k);
                JS_FreeValue(ctx, val);
            } else {
                val = wk_deser_value(ctx, r, depth + 1);
                res = JS_Call(ctx, set_fn, v, 1, &val);
                JS_FreeValue(ctx, val);
            }
            JS_FreeValue(ctx, res);
            if (r->err)
                break;
        }
        JS_FreeValue(ctx, set_fn);
        return v;
    }
    case 'a': {
        uint32_t id = wk_r_u32(r);
        uint32_t n = wk_r_u32(r), k;
        JSValue v = JS_NewArray(ctx);
        wk_r_ref_put(r, ctx, id, v);
        if (n > 1000000) {
            r->err = 1;
            JS_FreeValue(ctx, v);
            return JS_UNDEFINED;
        }
        for (k = 0; k < n; k++) {
            JSValue item = wk_deser_value(ctx, r, depth + 1);
            if (r->err) {
                JS_FreeValue(ctx, item);
                JS_FreeValue(ctx, v);
                return JS_UNDEFINED;
            }
            JS_SetPropertyUint32(ctx, v, k, item);
        }
        return v;
    }
    case 'o': {
        uint32_t id = wk_r_u32(r);
        uint32_t n = wk_r_u32(r), k;
        JSValue v = JS_NewObject(ctx);
        wk_r_ref_put(r, ctx, id, v);
        if (n > 100000) {
            r->err = 1;
            JS_FreeValue(ctx, v);
            return JS_UNDEFINED;
        }
        for (k = 0; k < n; k++) {
            int nl;
            char *name = wk_r_str(r, &nl);
            JSValue item = wk_deser_value(ctx, r, depth + 1);
            if (r->err) {
                free(name);
                JS_FreeValue(ctx, item);
                JS_FreeValue(ctx, v);
                return JS_UNDEFINED;
            }
            JS_SetPropertyStr(ctx, v, name, item);
            free(name);
        }
        return v;
    }
    default:
        r->err = 1;
        return JS_UNDEFINED;
    }
}
/* serialize data (+transfer list) in ctx; on success
   returns malloc'd bytes and applies detach/move
   finalization for transferred ArrayBuffers. Port moves
   finalize at deserialize (endpoint client switch), but
   the sender-side port object is neutered here. */
static int wk_clone_serialize(JSContext *ctx, JSValueConst data,
                              JSValue *transfer, int ntransfer,
                              unsigned char **out, int *out_len)
{
    struct wk_w w;
    struct wk_ser S;
    int *done = 0, rc, i;
    memset(&w, 0, sizeof w);
    memset(&S, 0, sizeof S);
    S.ctx = ctx;
    S.w = &w;
    S.transfer = transfer;
    S.ntransfer = ntransfer;
    if (ntransfer > 0) {
        done = (int *)calloc((size_t)ntransfer, sizeof(int));
        if (!done)
            return -1;
        /* validate transfer list up front: duplicates and
           non-transferables are DataCloneError */
        for (i = 0; i < ntransfer; i++) {
            int j;
            JSValue tv = transfer[i];
            struct wk_objref *ref;
            size_t blen;
            uint8_t *p;
            for (j = 0; j < i; j++)
                if (JS_VALUE_GET_PTR(transfer[j]) ==
                    JS_VALUE_GET_PTR(tv)) {
                    free(done);
                    return -1;
                }
            ref = (struct wk_objref *)JS_GetOpaque(
                tv, g_wk_port_class_id);
            if (ref)
                continue;
            p = JS_GetArrayBuffer(ctx, &blen, tv);
            if (!p) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                free(done);
                return -1;
            }
            /* SAB in transfer list: error */
            for (j = 0; j < WK_MAX_SAB; j++)
                if (g_wk.sabs[j].ptr == p &&
                    g_wk.sabs[j].blk) {
                    free(done);
                    return -1;
                }
        }
    }
    S.transfer_done = done;
    rc = wk_ser_value(&S, data, 0);
    if (rc != 0 || w.err) {
        /* roll back SAB ref bumps is not tracked per-entry;
           a failed clone may leak a ref (bounded, stated) */
        free(w.buf);
        free(done);
        return rc == -2 ? -2 : -1;
    }
    /* every transfer entry must have been in the graph */
    for (i = 0; i < ntransfer; i++)
        if (!done[i]) {
            free(w.buf);
            free(done);
            return -1;
        }
    for (i = 0; i < ntransfer; i++) {
        if (done[i] == 2)
            JS_DetachArrayBuffer(ctx, transfer[i]);
        if (done[i] == 1) {
            /* neuter sender-side port object */
            struct wk_objref *ref =
                (struct wk_objref *)JS_GetOpaque(
                    transfer[i], g_wk_port_class_id);
            if (ref)
                ref->port = -1;
        }
    }
    free(done);
    *out = w.buf;
    *out_len = w.len;
    return 0;
}
static JSValue wk_clone_deserialize(JSContext *ctx,
                                    const unsigned char *buf,
                                    int len, int dest_worker,
                                    int dest_client, int *ok)
{
    struct wk_r r;
    JSValue v;
    int i;
    memset(&r, 0, sizeof r);
    wk_last_nports = 0;
    r.buf = buf;
    r.len = len;
    r.dest_worker = dest_worker;
    r.dest_client = dest_client;
    v = wk_deser_value(ctx, &r, 0);
    *ok = !r.err && !JS_IsException(v);
    if (JS_IsException(v)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        v = JS_UNDEFINED;
        *ok = 0;
    }
    for (i = 0; i < r.nrefs; i++)
        JS_FreeValue(ctx, r.refs[i]);
    free(r.refs);
    return v;
}
/* parse postMessage transfer argument: array or
   {transfer:[...]}; returns count or -1 */
static int wk_parse_transfer(JSContext *ctx, JSValueConst arg,
                             JSValue **out)
{
    JSValue arr = JS_UNDEFINED, lv;
    int64_t n = 0, i;
    *out = 0;
    if (JS_IsUndefined(arg) || JS_IsNull(arg))
        return 0;
    if (JS_IsArray(ctx, arg)) {
        arr = JS_DupValue(ctx, arg);
    } else if (JS_IsObject(arg)) {
        arr = JS_GetPropertyStr(ctx, arg, "transfer");
        if (JS_IsException(arr))
            return -1;
        if (JS_IsUndefined(arr) || JS_IsNull(arr)) {
            JS_FreeValue(ctx, arr);
            return 0;
        }
        if (!JS_IsArray(ctx, arr)) {
            JS_FreeValue(ctx, arr);
            return -1;
        }
    } else {
        return -1;
    }
    lv = JS_GetPropertyStr(ctx, arr, "length");
    JS_ToInt64(ctx, &n, lv);
    JS_FreeValue(ctx, lv);
    if (n < 0 || n > 64) {
        JS_FreeValue(ctx, arr);
        return -1;
    }
    if (n > 0) {
        *out = (JSValue *)calloc((size_t)n, sizeof(JSValue));
        if (!*out) {
            JS_FreeValue(ctx, arr);
            return -1;
        }
        for (i = 0; i < n; i++)
            (*out)[i] =
                JS_GetPropertyUint32(ctx, arr, (uint32_t)i);
    }
    JS_FreeValue(ctx, arr);
    return (int)n;
}
static void wk_free_transfer(JSContext *ctx, JSValue *t, int n)
{
    int i;
    for (i = 0; i < n; i++)
        JS_FreeValue(ctx, t[i]);
    free(t);
}

/* ---------- task queue ---------- */
static int wk_enqueue(int kind, int worker, int client,
                      int port, unsigned char *data, int len)
{
    int i;
    for (i = 0; i < WK_MAX_TASKS; i++)
        if (!g_wk.tasks[i].used)
            break;
    if (i >= WK_MAX_TASKS) {
        free(data);
        return -1;
    }
    memset(&g_wk.tasks[i], 0, sizeof g_wk.tasks[i]);
    g_wk.tasks[i].used = 1;
    g_wk.tasks[i].kind = kind;
    g_wk.tasks[i].worker = worker;
    g_wk.tasks[i].client = client;
    g_wk.tasks[i].port = port;
    g_wk.tasks[i].data = data;
    g_wk.tasks[i].len = len;
    g_wk.tasks[i].seq = ++g_wk.task_seq;
    return i;
}
static int wk_enqueue_error(int worker, int client,
                             const char *msg, const char *file,
                             int line)
{
    int i = wk_enqueue(WK_TASK_ERR_OWNER, worker, client, -1,
                       0, 0);
    if (i >= 0) {
        g_wk.tasks[i].err_msg = wk_strdup(msg ? msg : "error");
        g_wk.tasks[i].err_file = wk_strdup(file ? file : "");
        g_wk.tasks[i].err_line = line;
    }
    return i;
}
static void wk_task_free(struct wk_task *t)
{
    free(t->data);
    free(t->err_msg);
    free(t->err_file);
    memset(t, 0, sizeof *t);
}

/* ---------- listeners / events ---------- */
static JSValue wk_listeners_obj(JSContext *ctx, JSValueConst obj,
                                int create)
{
    JSValue l = JS_GetPropertyStr(ctx, obj, "__wk_listeners");
    if (JS_IsException(l)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        l = JS_UNDEFINED;
    }
    if (!JS_IsObject(l)) {
        JS_FreeValue(ctx, l);
        if (!create)
            return JS_UNDEFINED;
        l = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, obj, "__wk_listeners",
                          JS_DupValue(ctx, l));
    }
    return l;
}
static JSValue wk_add_listener(JSContext *ctx, JSValueConst obj,
                               int argc, JSValueConst *argv)
{
    const char *type;
    JSValue l, arr, lv;
    int64_t n = 0;
    if (argc < 2 || !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    l = wk_listeners_obj(ctx, obj, 1);
    arr = JS_GetPropertyStr(ctx, l, type);
    if (!JS_IsArray(ctx, arr)) {
        JS_FreeValue(ctx, arr);
        arr = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, l, type, JS_DupValue(ctx, arr));
    }
    lv = JS_GetPropertyStr(ctx, arr, "length");
    JS_ToInt64(ctx, &n, lv);
    JS_FreeValue(ctx, lv);
    JS_SetPropertyUint32(ctx, arr, (uint32_t)n,
                         JS_DupValue(ctx, argv[1]));
    JS_FreeValue(ctx, arr);
    JS_FreeValue(ctx, l);
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static JSValue wk_remove_listener(JSContext *ctx,
                                  JSValueConst obj, int argc,
                                  JSValueConst *argv)
{
    const char *type;
    JSValue l, arr, lv;
    int64_t n = 0, i;
    if (argc < 2)
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    l = wk_listeners_obj(ctx, obj, 0);
    if (JS_IsObject(l)) {
        arr = JS_GetPropertyStr(ctx, l, type);
        if (JS_IsArray(ctx, arr)) {
            lv = JS_GetPropertyStr(ctx, arr, "length");
            JS_ToInt64(ctx, &n, lv);
            JS_FreeValue(ctx, lv);
            for (i = 0; i < n; i++) {
                JSValue fn =
                    JS_GetPropertyUint32(ctx, arr, (uint32_t)i);
                int same = JS_VALUE_GET_PTR(fn) ==
                           JS_VALUE_GET_PTR(argv[1]);
                JS_FreeValue(ctx, fn);
                if (same) {
                    JSValue splice =
                        JS_GetPropertyStr(ctx, arr, "splice");
                    JSValue args[2];
                    JSValue res;
                    args[0] = JS_NewInt64(ctx, i);
                    args[1] = JS_NewInt32(ctx, 1);
                    res = JS_Call(ctx, splice, arr, 2, args);
                    JS_FreeValue(ctx, res);
                    JS_FreeValue(ctx, args[0]);
                    JS_FreeValue(ctx, args[1]);
                    JS_FreeValue(ctx, splice);
                    break;
                }
            }
        }
        JS_FreeValue(ctx, arr);
    }
    JS_FreeValue(ctx, l);
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static int wk_has_listeners(JSContext *ctx, JSValueConst obj,
                            const char *type)
{
    JSValue l = wk_listeners_obj(ctx, obj, 0);
    JSValue arr, lv, on;
    int64_t n = 0;
    char onname[32];
    int has = 0;
    if (JS_IsObject(l)) {
        arr = JS_GetPropertyStr(ctx, l, type);
        if (JS_IsArray(ctx, arr)) {
            lv = JS_GetPropertyStr(ctx, arr, "length");
            JS_ToInt64(ctx, &n, lv);
            JS_FreeValue(ctx, lv);
            has = n > 0;
        }
        JS_FreeValue(ctx, arr);
    }
    JS_FreeValue(ctx, l);
    if (has)
        return 1;
    snprintf(onname, sizeof onname, "__wk_on_%s", type);
    on = JS_GetPropertyStr(ctx, obj, onname);
    has = JS_IsFunction(ctx, on);
    JS_FreeValue(ctx, on);
    return has;
}
static JSValue wk_prevent_default(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    (void)argc;
    (void)argv;
    JS_SetPropertyStr(ctx, t, "defaultPrevented",
                      JS_NewBool(ctx, 1));
    return JS_UNDEFINED;
}
static JSValue wk_make_event(JSContext *ctx, const char *type)
{
    JSValue e = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, e, "type", JS_NewString(ctx, type));
    JS_SetPropertyStr(ctx, e, "defaultPrevented",
                      JS_NewBool(ctx, 0));
    JS_SetPropertyStr(
        ctx, e, "preventDefault",
        JS_NewCFunction(ctx, wk_prevent_default,
                        "preventDefault", 0));
    JS_SetPropertyStr(ctx, e, "bubbles", JS_NewBool(ctx, 0));
    JS_SetPropertyStr(ctx, e, "cancelable",
                      JS_NewBool(ctx, 1));
    return e;
}
/* dispatch to on<type> + listeners; returns 1 if the
   event was canceled (preventDefault or handler
   returned true, the worker onerror rule) */
static JSValue wk_pending_exc;
static JSContext *wk_pending_ctx;
static int wk_pending_set;
static void wk_capture_exc(JSContext *ctx, JSValue ex)
{
    const char *m = JS_ToCString(ctx, ex);
    js_host_console(2, m ? m : "listener error");
    if (m)
        JS_FreeCString(ctx, m);
    if (!wk_pending_set) {
        wk_pending_exc = JS_DupValue(ctx, ex);
        wk_pending_ctx = ctx;
        wk_pending_set = 1;
    }
}
static int wk_dispatch(JSContext *ctx, JSValueConst obj,
                       const char *type, JSValue event)
{
    char onname[32];
    JSValue on, l, arr, lv;
    int64_t n = 0, i;
    int canceled = 0;
    JS_SetPropertyStr(ctx, event, "target",
                      JS_DupValue(ctx, obj));
    JS_SetPropertyStr(ctx, event, "currentTarget",
                      JS_DupValue(ctx, obj));
    snprintf(onname, sizeof onname, "__wk_on_%s", type);
    on = JS_GetPropertyStr(ctx, obj, onname);
    if (JS_IsFunction(ctx, on)) {
        JSValue r = JS_Call(ctx, on, obj, 1, &event);
        if (JS_IsException(r)) {
            JSValue ex = JS_GetException(ctx);
            wk_capture_exc(ctx, ex);
            JS_FreeValue(ctx, ex);
        } else if (JS_ToBool(ctx, r)) {
            canceled = 1;
        }
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, on);
    l = wk_listeners_obj(ctx, obj, 0);
    if (JS_IsObject(l)) {
        arr = JS_GetPropertyStr(ctx, l, type);
        if (JS_IsArray(ctx, arr)) {
            JSValue copy = JS_DupValue(ctx, arr);
            lv = JS_GetPropertyStr(ctx, copy, "length");
            JS_ToInt64(ctx, &n, lv);
            JS_FreeValue(ctx, lv);
            for (i = 0; i < n; i++) {
                JSValue fn = JS_GetPropertyUint32(
                    ctx, copy, (uint32_t)i);
                if (JS_IsFunction(ctx, fn)) {
                    JSValue r =
                        JS_Call(ctx, fn, obj, 1, &event);
                    if (JS_IsException(r)) {
                        JSValue ex = JS_GetException(ctx);
                        wk_capture_exc(ctx, ex);
                        JS_FreeValue(ctx, ex);
                    } else if (JS_ToBool(ctx, r)) {
                        canceled = 1;
                    }
                    JS_FreeValue(ctx, r);
                }
                JS_FreeValue(ctx, fn);
            }
            JS_FreeValue(ctx, copy);
        }
        JS_FreeValue(ctx, arr);
    }
    JS_FreeValue(ctx, l);
    {
        JSValue dp =
            JS_GetPropertyStr(ctx, event, "defaultPrevented");
        if (JS_ToBool(ctx, dp))
            canceled = 1;
        JS_FreeValue(ctx, dp);
    }
    return canceled;
}

/* ---------- blob URLs ---------- */
int wk_blob_url_register(const unsigned char *data, int len,
                         const char *type)
{
    int i, id;
    for (i = 0; i < WK_MAX_BLOBURL; i++)
        if (!g_wk.bloburls[i].used)
            break;
    if (i >= WK_MAX_BLOBURL)
        return -1;
    id = ++g_wk.bloburl_seq;
    g_wk.bloburls[i].used = 1;
    g_wk.bloburls[i].id = id;
    g_wk.bloburls[i].len = len;
    g_wk.bloburls[i].data =
        (unsigned char *)malloc(len ? (size_t)len : 1);
    if (!g_wk.bloburls[i].data) {
        g_wk.bloburls[i].used = 0;
        return -1;
    }
    memcpy(g_wk.bloburls[i].data, data, (size_t)len);
    wk_scopy(g_wk.bloburls[i].type, type ? type : "",
             sizeof g_wk.bloburls[i].type);
    return id;
}
void wk_blob_url_revoke(int id)
{
    int i;
    for (i = 0; i < WK_MAX_BLOBURL; i++)
        if (g_wk.bloburls[i].used &&
            g_wk.bloburls[i].id == id) {
            free(g_wk.bloburls[i].data);
            memset(&g_wk.bloburls[i], 0,
                   sizeof g_wk.bloburls[i]);
        }
}
int wk_blob_url_lookup2(const char *url, char **out,
                        int *out_len, char *type,
                        int tcap)
{
    /* ORIGIN-S1: blob:<origin>/alexphone-blob-<id>,
       legacy blob:alexphone-blob-<id> still parses */
    const char *pre = strstr(url, "alexphone-blob-");
    int id = 0, i;
    const char *p;
    if (!pre || !wk_starts(url, "blob:"))
        return -1;
    p = pre + 15;
    if (!*p)
        return -1;
    while (*p >= '0' && *p <= '9')
        id = id * 10 + (*p++ - '0');
    if (*p)
        return -1;
    for (i = 0; i < WK_MAX_BLOBURL; i++)
        if (g_wk.bloburls[i].used &&
            g_wk.bloburls[i].id == id) {
            *out = (char *)malloc(
                (size_t)g_wk.bloburls[i].len + 1);
            if (!*out)
                return -1;
            memcpy(*out, g_wk.bloburls[i].data,
                   (size_t)g_wk.bloburls[i].len);
            (*out)[g_wk.bloburls[i].len] = 0;
            *out_len = g_wk.bloburls[i].len;
            if (type && tcap > 0)
                wk_scopy(type, g_wk.bloburls[i].type,
                         tcap);
            return 0;
        }
    return -1;
}
int wk_blob_url_lookup(const char *url, char **out,
                       int *out_len)
{
    return wk_blob_url_lookup2(url, out, out_len, 0, 0);
}
static int wk_b64_val(int c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}
static int wk_data_url_decode(const char *url, char **out,
                              int *out_len)
{
    const char *comma = strchr(url, ',');
    const char *data;
    int is_b64 = 0, n, i, o;
    char *buf;
    if (!comma)
        return -1;
    if (comma - url >= 7 &&
        memcmp(comma - 7, ";base64", 7) == 0)
        is_b64 = 1;
    data = comma + 1;
    n = wk_slen(data);
    buf = (char *)malloc((size_t)n + 1);
    if (!buf)
        return -1;
    o = 0;
    if (is_b64) {
        int acc = 0, nbits = 0;
        for (i = 0; i < n; i++) {
            int v;
            if (data[i] == '=')
                break;
            v = wk_b64_val((unsigned char)data[i]);
            if (v < 0)
                continue;
            acc = (acc << 6) | v;
            nbits += 6;
            if (nbits >= 8) {
                nbits -= 8;
                buf[o++] = (char)(acc >> nbits);
            }
        }
    } else {
        for (i = 0; i < n; i++) {
            if (data[i] == '%' && i + 2 < n) {
                int hi = wk_b64_val(0), a, b;
                (void)hi;
                a = data[i + 1];
                b = data[i + 2];
                a = a >= '0' && a <= '9' ? a - '0'
                    : a >= 'a' && a <= 'f' ? a - 'a' + 10
                    : a >= 'A' && a <= 'F' ? a - 'A' + 10
                                           : -1;
                b = b >= '0' && b <= '9' ? b - '0'
                    : b >= 'a' && b <= 'f' ? b - 'a' + 10
                    : b >= 'A' && b <= 'F' ? b - 'A' + 10
                                           : -1;
                if (a >= 0 && b >= 0) {
                    buf[o++] = (char)(a * 16 + b);
                    i += 2;
                    continue;
                }
            }
            buf[o++] = data[i];
        }
    }
    buf[o] = 0;
    *out = buf;
    *out_len = o;
    return 0;
}
/* fetch a script body synchronously; 0 ok.  CSP-S2:
   the response header block is handed back (hdrs_out
   may be 0) so the caller can install the realm
   policy from the worker script response */
static int wk_fetch_script(const char *url, char **out,
                           int *out_len, char *final_url,
                           int final_cap,
                           const char *initiator,
                           int policy, const char *mode,
                           const char *dest,
                           char *hdrs_out, int hdrs_cap,
                           int *hlen_out)
{
    int status = -1, hlen = 0;
    char hdrs[2048];
    if (hdrs_out && hdrs_cap > 0)
        hdrs_out[0] = 0;
    if (hlen_out)
        *hlen_out = 0;
    char *body = 0;
    int blen = 0, rc;
    if (wk_starts(url, "data:")) {
        if (final_url)
            wk_scopy(final_url, url, final_cap);
        return wk_data_url_decode(url, out, out_len);
    }
    if (wk_starts(url, "blob:")) {
        if (final_url)
            wk_scopy(final_url, url, final_cap);
        return wk_blob_url_lookup(url, out, out_len);
    }
    /* COOPCOEP-S1: credentialless omits cookies */
    ui_ck_suppress_set(coop_credentialless() &&
                       coop_url_cross_origin(url));
    {
        struct fm_ctx fctx;
        fm_ctx_init(&fctx, initiator, policy, mode, dest,
                    0);
        /* WGATE-S10: importScripts (dest "script")
           recomputes Sec-Fetch-Mode per redirect hop
           against the realm origin; the worker
           script fetch itself (dest worker/
           sharedworker) keeps its same-origin mode */
        if (dest && wk_eq(dest, "script"))
            fctx.mode_hop = 1;
        fm_arm(&fctx);
    }
    rc = sw_host_net_fetch(url, "GET", 0, 0, 0, 0, &status,
                           hdrs, sizeof hdrs, &hlen, &body,
                           &blen, final_url, final_cap);
    fm_disarm();
    ui_ck_suppress_set(0);
    if (rc != 0 || status < 200 || status >= 300) {
        free(body);
        return -1;
    }
    /* COOPCOEP-S1: CORP / COEP response gate */
    if (!coop_subresource_allow(
            "worker",
            final_url && final_url[0] ? final_url : url,
            hdrs, hlen)) {
        free(body);
        return -1;
    }
    if (!body) {
        body = wk_strdup("");
        blen = 0;
    }
    if (blen > WK_SCRIPT_MAX) {
        free(body);
        return -1;
    }
    if (hdrs_out && hdrs_cap > 0) {
        int hn = hlen < hdrs_cap - 1 ? hlen
                                     : hdrs_cap - 1;
        memcpy(hdrs_out, hdrs, (size_t)hn);
        hdrs_out[hn] = 0;
        if (hlen_out)
            *hlen_out = hn;
    }
    *out = body;
    *out_len = blen;
    return 0;
}

/* ---------- realm helpers ---------- */
static int wk_client_of_ctx(JSContext *ctx)
{
    int i;
    for (i = 0; i < WK_MAX_CLIENTS; i++)
        if (g_wk.clients[i].used &&
            g_wk.clients[i].ctx == ctx)
            return i;
    return -1;
}
static JSValue wk_resolved(JSContext *ctx, JSValue v)
{
    JSValue fns[2], prom;
    prom = JS_NewPromiseCapability(ctx, fns);
    if (JS_IsException(prom)) {
        JS_FreeValue(ctx, v);
        return prom;
    }
    {
        JSValue r = JS_Call(ctx, fns[0], JS_UNDEFINED, 1, &v);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, v);
    JS_FreeValue(ctx, fns[0]);
    JS_FreeValue(ctx, fns[1]);
    return prom;
}
static JSValue wk_rejected(JSContext *ctx, JSValue v)
{
    JSValue fns[2], prom;
    prom = JS_NewPromiseCapability(ctx, fns);
    if (JS_IsException(prom)) {
        JS_FreeValue(ctx, v);
        return prom;
    }
    {
        JSValue r = JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &v);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, v);
    JS_FreeValue(ctx, fns[0]);
    JS_FreeValue(ctx, fns[1]);
    return prom;
}
static void wk_drain_jobs(JSRuntime *rt)
{
    int i;
    for (i = 0; i < 256; i++) {
        JSContext *c = 0;
        int r = JS_ExecutePendingJob(rt, &c);
        if (r == 0)
            break;
        if (r < 0) {
            if (c) {
                JSValue ex = JS_GetException(c);
                const char *m = JS_ToCString(c, ex);
                js_host_console(2, m ? m : "job error");
                if (m)
                    JS_FreeCString(c, m);
                JS_FreeValue(c, ex);
            }
            break;
        }
    }
}
static int wk_interrupt(JSRuntime *rt, void *opaque)
{
    struct wk_worker *W = (struct wk_worker *)opaque;
    (void)rt;
    if (W && W->deadline && js_host_millis() > W->deadline) {
        W->interrupted = 1;
        return 1;
    }
    return 0;
}
/* extract message/filename/lineno from an exception */
static void wk_exc_info(JSContext *ctx, JSValue ex,
                        char *msg, int mcap, char *file,
                        int fcap, int *line)
{
    const char *m = JS_ToCString(ctx, ex);
    JSValue fv, lv;
    wk_scopy(msg, m ? m : "error", mcap);
    if (m)
        JS_FreeCString(ctx, m);
    file[0] = 0;
    *line = 0;
    if (JS_IsObject(ex)) {
        fv = JS_GetPropertyStr(ctx, ex, "fileName");
        if (JS_IsString(fv)) {
            const char *s = JS_ToCString(ctx, fv);
            if (s) {
                wk_scopy(file, s, fcap);
                JS_FreeCString(ctx, s);
            }
        }
        JS_FreeValue(ctx, fv);
        lv = JS_GetPropertyStr(ctx, ex, "lineNumber");
        if (JS_IsNumber(lv)) {
            int32_t n = 0;
            JS_ToInt32(ctx, &n, lv);
            *line = n;
        }
        JS_FreeValue(ctx, lv);
        if (!file[0]) {
            /* QuickJS stack first line carries file:line */
            char *stack = wk_prop_cstr(ctx, ex, "stack", 0);
            if (stack && stack[0]) {
                const char *colon = 0, *p;
                int i;
                for (p = stack; *p && *p != '\n'; p++)
                    if (*p == ':')
                        colon = p;
                if (colon && colon > stack) {
                    int n = (int)(colon - stack);
                    if (n >= fcap)
                        n = fcap - 1;
                    memcpy(file, stack, (size_t)n);
                    file[n] = 0;
                    *line = 0;
                    for (p = colon + 1; *p >= '0' && *p <= '9';
                         p++)
                        *line = *line * 10 + (*p - '0');
                    for (i = 0; file[i]; i++)
                        if (file[i] == ' ' && file[i + 1] == 'a' &&
                            file[i + 2] == 't' &&
                            file[i + 3] == ' ') {
                            memmove(file, file + i + 4,
                                    strlen(file + i + 4) + 1);
                            break;
                        }
                }
            }
            free(stack);
        }
    }
}
/* uncaught error inside a worker realm: fire onerror in
   the realm; if not canceled, report to the owner */
static void wk_worker_uncaught(int wi, JSValue ex)
{
    struct wk_worker *W = &g_wk.workers[wi];
    char msg[512], file[WK_URL_MAX];
    int line = 0, canceled = 0;
    JSContext *ctx = W->ctx;
    wk_exc_info(ctx, ex, msg, sizeof msg, file, sizeof file,
                &line);
    js_host_console(2, msg);
    if (ctx) {
        JSValue glob = JS_GetGlobalObject(ctx);
        JSValue e = wk_make_event(ctx, "error");
        JS_SetPropertyStr(ctx, e, "message",
                          JS_NewString(ctx, msg));
        JS_SetPropertyStr(ctx, e, "filename",
                          JS_NewString(ctx, file[0] ? file
                                                     : W->url));
        JS_SetPropertyStr(ctx, e, "lineno",
                          JS_NewInt32(ctx, line));
        JS_SetPropertyStr(ctx, e, "colno",
                          JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, e, "error",
                          JS_DupValue(ctx, ex));
        canceled = wk_dispatch(ctx, glob, "error", e);
        JS_FreeValue(ctx, e);
        JS_FreeValue(ctx, glob);
    }
    if (!canceled && !W->shared)
        wk_enqueue_error(wi, W->owner_client, msg,
                         file[0] ? file : W->url, line);
    else if (!canceled && W->shared) {
        /* shared worker errors go to every connected
           client's SharedWorker object */
        int i;
        for (i = 0; i < WK_MAX_PORTS; i++)
            if (g_wk.ports[i].used &&
                g_wk.ports[i].shared_worker == wi &&
                g_wk.ports[i].owner_obj_filled)
                wk_enqueue_error(wi, g_wk.ports[i].client,
                                 msg, file[0] ? file : W->url,
                                 line);
    }
}

/* ---------- ports ---------- */
static JSValue wk_port_post(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv);
static JSValue wk_port_start(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv);
static JSValue wk_port_close(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv);
static JSValue wk_obj_add_listener(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    return wk_add_listener(ctx, t, argc, argv);
}
static JSValue wk_obj_remove_listener(JSContext *ctx,
                                      JSValueConst t, int argc,
                                      JSValueConst *argv)
{
    return wk_remove_listener(ctx, t, argc, argv);
}
static const char *const wk_on_names[4] = {
    "__wk_on_message", "__wk_on_error",
    "__wk_on_messageerror", "__wk_on_connect"};
static JSValue wk_onmessage_set(JSContext *ctx,
                                JSValueConst t,
                                JSValueConst arg, int magic)
{
    JS_SetPropertyStr(ctx, t, wk_on_names[magic & 3],
                      JS_DupValue(ctx, arg));
    /* setting onmessage starts a port */
    if (magic == 0) {
        struct wk_objref *ref =
            (struct wk_objref *)JS_GetOpaque(
                t, g_wk_port_class_id);
        if (ref && ref->port >= 0 &&
            g_wk.ports[ref->port].used)
            g_wk.ports[ref->port].started = 1;
    }
    return JS_UNDEFINED;
}
static JSValue wk_onmessage_get(JSContext *ctx,
                                JSValueConst t, int magic)
{
    JSValue v =
        JS_GetPropertyStr(ctx, t, wk_on_names[magic & 3]);
    if (JS_IsException(v)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return JS_NULL;
    }
    if (JS_IsUndefined(v)) {
        JS_FreeValue(ctx, v);
        return JS_NULL;
    }
    return v;
}
static const JSCFunctionListEntry wk_port_funcs[] = {
    JS_CFUNC_DEF("postMessage", 1, wk_port_post),
    JS_CFUNC_DEF("start", 0, wk_port_start),
    JS_CFUNC_DEF("close", 0, wk_port_close),
    JS_CFUNC_DEF("addEventListener", 2,
                 wk_obj_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 wk_obj_remove_listener),
    JS_CGETSET_MAGIC_DEF("onmessage", wk_onmessage_get,
                         wk_onmessage_set, 0),
    JS_CGETSET_MAGIC_DEF("onmessageerror",
                         wk_onmessage_get,
                         wk_onmessage_set, 2),
};
static JSValue wk_port_make(JSContext *ctx, int port,
                            int client)
{
    struct wk_objref *ref;
    JSValue o;
    if (g_wk.ports[port].obj_filled &&
        g_wk.ports[port].client == client)
        return JS_DupValue(ctx, g_wk.ports[port].obj);
    ref = (struct wk_objref *)calloc(1, sizeof *ref);
    if (!ref)
        return JS_ThrowOutOfMemory(ctx);
    ref->worker = -1;
    ref->client = client;
    ref->port = port;
    o = JS_NewObjectClass(ctx, g_wk_port_class_id);
    if (JS_IsException(o)) {
        free(ref);
        return o;
    }
    JS_SetOpaque(o, ref);
    g_wk.ports[port].obj = JS_DupValue(ctx, o);
    g_wk.ports[port].obj_filled = 1;
    g_wk.ports[port].client = client;
    return o;
}
static int wk_port_alloc(int client, int shared_worker)
{
    int i;
    for (i = 0; i < WK_MAX_PORTS; i++)
        if (!g_wk.ports[i].used)
            break;
    if (i >= WK_MAX_PORTS)
        return -1;
    memset(&g_wk.ports[i], 0, sizeof g_wk.ports[i]);
    g_wk.ports[i].used = 1;
    g_wk.ports[i].peer = -1;
    g_wk.ports[i].client = client;
    g_wk.ports[i].entangled = 1;
    g_wk.ports[i].shared_worker = shared_worker;
    return i;
}
static JSValue wk_port_post(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    struct wk_objref *ref =
        (struct wk_objref *)JS_GetOpaque(t, g_wk_port_class_id);
    JSValue *transfer = 0;
    int ntr, peer, rc;
    unsigned char *data = 0;
    int len = 0;
    if (!ref || ref->port < 0 ||
        !g_wk.ports[ref->port].used ||
        g_wk.ports[ref->port].closed ||
        !g_wk.ports[ref->port].entangled)
        return JS_UNDEFINED; /* detached/closed: silent */
    peer = g_wk.ports[ref->port].peer;
    if (peer < 0)
        return JS_UNDEFINED;
    ntr = wk_parse_transfer(ctx, argc > 1 ? argv[1]
                                          : JS_UNDEFINED,
                            &transfer);
    if (ntr < 0)
        return wk_throw_dom(ctx, "DataCloneError",
                            "invalid transfer list");
    rc = wk_clone_serialize(ctx,
                            argc > 0 ? argv[0] : JS_UNDEFINED,
                            transfer, ntr, &data, &len);
    wk_free_transfer(ctx, transfer, ntr);
    if (rc != 0)
        return wk_throw_dom(ctx, "DataCloneError",
                            "could not be cloned");
    if (wk_enqueue(WK_TASK_TO_PORT, -1,
                   g_wk.ports[peer].client, peer, data,
                   len) < 0)
        return wk_throw_dom(ctx, "DataCloneError",
                            "message queue full");
    return JS_UNDEFINED;
}
static JSValue wk_port_start(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct wk_objref *ref =
        (struct wk_objref *)JS_GetOpaque(t, g_wk_port_class_id);
    (void)argc;
    (void)argv;
    if (ref && ref->port >= 0 && g_wk.ports[ref->port].used)
        g_wk.ports[ref->port].started = 1;
    return JS_UNDEFINED;
}
static JSValue wk_port_close(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct wk_objref *ref =
        (struct wk_objref *)JS_GetOpaque(t, g_wk_port_class_id);
    (void)argc;
    (void)argv;
    if (ref && ref->port >= 0 && g_wk.ports[ref->port].used) {
        int peer = g_wk.ports[ref->port].peer;
        g_wk.ports[ref->port].closed = 1;
        g_wk.ports[ref->port].entangled = 0;
        if (peer >= 0 && g_wk.ports[peer].used)
            g_wk.ports[peer].entangled = 0;
    }
    return JS_UNDEFINED;
}
static JSValue wk_channel_ctor(JSContext *ctx, JSValueConst t,
                               int argc, JSValueConst *argv)
{
    int client = wk_client_of_ctx(ctx);
    int p1, p2;
    struct wk_objref *ref;
    JSValue o, o1, o2;
    (void)t;
    (void)argc;
    (void)argv;
    if (client < 0)
        return JS_ThrowTypeError(ctx, "no client");
    p1 = wk_port_alloc(client, -1);
    p2 = wk_port_alloc(client, -1);
    if (p1 < 0 || p2 < 0)
        return JS_ThrowRangeError(ctx, "too many ports");
    g_wk.ports[p1].peer = p2;
    g_wk.ports[p2].peer = p1;
    ref = (struct wk_objref *)calloc(1, sizeof *ref);
    if (!ref)
        return JS_ThrowOutOfMemory(ctx);
    ref->worker = -1;
    ref->client = client;
    ref->port = p1;
    o = JS_NewObjectClass(ctx, g_wk_channel_class_id);
    if (JS_IsException(o)) {
        free(ref);
        return o;
    }
    JS_SetOpaque(o, ref);
    o1 = wk_port_make(ctx, p1, client);
    o2 = wk_port_make(ctx, p2, client);
    JS_SetPropertyStr(ctx, o, "port1", o1);
    JS_SetPropertyStr(ctx, o, "port2", o2);
    return o;
}

/* ---------- worker creation ---------- */
static JSValue wk_worker_post(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv);
static JSValue wk_worker_terminate(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv);
static const JSCFunctionListEntry wk_worker_funcs[] = {
    JS_CFUNC_DEF("postMessage", 1, wk_worker_post),
    JS_CFUNC_DEF("terminate", 0, wk_worker_terminate),
    JS_CFUNC_DEF("addEventListener", 2,
                 wk_obj_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 wk_obj_remove_listener),
    JS_CGETSET_MAGIC_DEF("onmessage", wk_onmessage_get,
                         wk_onmessage_set, 0),
    JS_CGETSET_MAGIC_DEF("onerror", wk_onmessage_get,
                         wk_onmessage_set, 1),
    JS_CGETSET_MAGIC_DEF("onmessageerror",
                         wk_onmessage_get,
                         wk_onmessage_set, 2),
};
static const JSCFunctionListEntry wk_shared_funcs[] = {
    JS_CFUNC_DEF("addEventListener", 2,
                 wk_obj_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 wk_obj_remove_listener),
    JS_CGETSET_MAGIC_DEF("onerror", wk_onmessage_get,
                         wk_onmessage_set, 1),
};
static int wk_worker_alloc(void)
{
    int i;
    for (i = 0; i < WK_MAX_WORKERS; i++)
        if (!g_wk.workers[i].used)
            break;
    if (i >= WK_MAX_WORKERS)
        return -1;
    memset(&g_wk.workers[i], 0, sizeof g_wk.workers[i]);
    g_wk.workers[i].used = 1;
    g_wk.workers[i].client = -1;
    g_wk.workers[i].owner_client = -1;
    return i;
}
static int wk_client_alloc(int kind, JSContext *ctx,
                           JSRuntime *rt, int worker,
                           const char *base, const char *origin)
{
    int i;
    for (i = 0; i < WK_MAX_CLIENTS; i++)
        if (!g_wk.clients[i].used)
            break;
    if (i >= WK_MAX_CLIENTS)
        return -1;
    memset(&g_wk.clients[i], 0, sizeof g_wk.clients[i]);
    g_wk.clients[i].used = 1;
    g_wk.clients[i].kind = kind;
    g_wk.clients[i].ctx = ctx;
    g_wk.clients[i].rt = rt;
    g_wk.clients[i].worker = worker;
    wk_scopy(g_wk.clients[i].base_url, base,
             sizeof g_wk.clients[i].base_url);
    wk_scopy(g_wk.clients[i].origin, origin,
             sizeof g_wk.clients[i].origin);
    return i;
}
static JSValue wk_create_worker(JSContext *ctx, int shared,
                                int argc, JSValueConst *argv)
{
    int client = wk_client_of_ctx(ctx);
    char ref[WK_URL_MAX], url[WK_URL_MAX], origin[320];
    char name[64], final_url[WK_URL_MAX];
    const char *s;
    int wi, i;
    JSValue obj;
    struct wk_objref *oref;
    name[0] = 0;
    if (client < 0)
        return JS_ThrowTypeError(ctx, "no client");
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "URL required");
    s = JS_ToCString(ctx, argv[0]);
    if (!s)
        return JS_EXCEPTION;
    wk_scopy(ref, s, sizeof ref);
    JS_FreeCString(ctx, s);
    if (argc > 1 && JS_IsString(argv[1])) {
        const char *ns = JS_ToCString(ctx, argv[1]);
        if (ns) {
            wk_scopy(name, ns, sizeof name);
            JS_FreeCString(ctx, ns);
        }
    }
    if (argc > 1 && JS_IsObject(argv[1])) {
        JSValue tv = JS_GetPropertyStr(ctx, argv[1], "type");
        if (JS_IsString(tv)) {
            const char *ts = JS_ToCString(ctx, tv);
            int is_module = ts && wk_eq(ts, "module");
            if (ts)
                JS_FreeCString(ctx, ts);
            JS_FreeValue(ctx, tv);
            if (is_module)
                return JS_ThrowTypeError(
                    ctx, "module workers not supported");
        } else {
            JS_FreeValue(ctx, tv);
        }
        {
            JSValue nv = JS_GetPropertyStr(ctx, argv[1], "name");
            if (JS_IsString(nv)) {
                const char *ns = JS_ToCString(ctx, nv);
                if (ns) {
                    wk_scopy(name, ns, sizeof name);
                    JS_FreeCString(ctx, ns);
                }
            }
            JS_FreeValue(ctx, nv);
        }
    }
    if (wk_starts(ref, "data:") || wk_starts(ref, "blob:")) {
        wk_scopy(url, ref, sizeof url);
        if (wk_starts(ref, "blob:") &&
            strstr(ref, "alexphone-blob-") &&
            ref[5] != 'a') {
            /* ORIGIN-S1: a blob worker inherits the
               creator origin encoded in the URL and
               must match the creating document */
            wk_origin_of(ref, origin, sizeof origin);
            if (!wk_eq(origin,
                       g_wk.clients[client].origin))
                return wk_throw_dom(
                    ctx, "SecurityError",
                    "worker script must be same-origin");
        } else
            wk_scopy(origin,
                     g_wk.clients[client].origin,
                     sizeof origin);
    } else {
        if (sw_host_resolve(g_wk.clients[client].base_url,
                            ref, url, sizeof url) != 0)
            return wk_throw_dom(ctx, "SyntaxError",
                                "invalid worker URL");
        wk_origin_of(url, origin, sizeof origin);
        if (!wk_eq(origin, g_wk.clients[client].origin))
            return wk_throw_dom(
                ctx, "SecurityError",
                "worker script must be same-origin");
    }
    /* CSP-S1: worker-src gates the worker script
       (blob:/data: need an explicit source, as in
       browsers; nested workers ride the page policy -
       stated subset). A refused worker loads dead:
       the error event fires, the ctor does not throw. */
    {
        int csp_ok = csp_allow_url(CSPD_WORKER, url);
        if (!csp_ok) {
            wi = wk_worker_alloc();
            if (wi < 0)
                return JS_ThrowRangeError(
                    ctx, "too many workers");
            g_wk.workers[wi].shared = shared;
            g_wk.workers[wi].owner_client = client;
            wk_scopy(g_wk.workers[wi].url, url,
                     sizeof g_wk.workers[wi].url);
            wk_scopy(g_wk.workers[wi].name, name,
                     sizeof g_wk.workers[wi].name);
            wk_scopy(g_wk.workers[wi].origin, origin,
                     sizeof g_wk.workers[wi].origin);
            g_wk.workers[wi].state = 3;
            wk_marker("csp-blocked ", url);
            goto worker_object;
        }
    }
    /* shared: reuse a live realm with same url+name */
    wi = -1;
    if (shared) {
        for (i = 0; i < WK_MAX_WORKERS; i++)
            if (g_wk.workers[i].used &&
                g_wk.workers[i].shared &&
                g_wk.workers[i].state < 2 &&
                wk_eq(g_wk.workers[i].url, url) &&
                wk_eq(g_wk.workers[i].name, name) &&
                wk_eq(g_wk.workers[i].origin, origin)) {
                wi = i;
                break;
            }
    }
    if (wi < 0) {
        char *script = 0;
        int slen = 0;
        wi = wk_worker_alloc();
        if (wi < 0)
            return JS_ThrowRangeError(ctx, "too many workers");
        g_wk.workers[wi].shared = shared;
        g_wk.workers[wi].owner_client = client;
        wk_scopy(g_wk.workers[wi].url, url,
                 sizeof g_wk.workers[wi].url);
        wk_scopy(g_wk.workers[wi].name, name,
                 sizeof g_wk.workers[wi].name);
        wk_scopy(g_wk.workers[wi].origin, origin,
                 sizeof g_wk.workers[wi].origin);
        wk_scopy(final_url, url, sizeof final_url);
        {
            static char script_hdrs[2048];
            int script_hlen = 0;
            if (wk_fetch_script(
                    url, &script, &slen, final_url,
                    sizeof final_url,
                    g_wk.clients[client].base_url,
                    fm_current_policy(), "same-origin",
                    shared ? "sharedworker" : "worker",
                    script_hdrs,
                    (int)sizeof script_hdrs,
                    &script_hlen) != 0) {
                g_wk.workers[wi].state = 3;
                wk_marker("load fail ", url);
            } else {
                g_wk.workers[wi].script = script;
                g_wk.workers[wi].script_len = slen;
                g_wk.workers[wi].state = 0;
                if (!wk_starts(final_url, "data:") &&
                    !wk_starts(final_url, "blob:"))
                    wk_scopy(g_wk.workers[wi].url,
                             final_url,
                             sizeof g_wk.workers[wi].url);
                /* CSP-S2: the worker script response
                   policy installs as this realm's set
                   (a response without CSP clears any
                   stale slot) */
                csp_realm_install(g_wk.workers[wi].url,
                                  script_hdrs,
                                  script_hlen);
            }
        }
    }
worker_object:
    /* owner-side object */
    oref = (struct wk_objref *)calloc(1, sizeof *oref);
    if (!oref)
        return JS_ThrowOutOfMemory(ctx);
    oref->worker = wi;
    oref->client = client;
    oref->port = -1;
    obj = JS_NewObjectClass(
        ctx, shared ? g_wk_shared_class_id
                    : g_wk_worker_class_id);
    if (JS_IsException(obj)) {
        free(oref);
        return obj;
    }
    JS_SetOpaque(obj, oref);
    if (!shared) {
        g_wk.workers[wi].owner_obj = JS_DupValue(ctx, obj);
        g_wk.workers[wi].owner_obj_filled = 1;
        if (g_wk.workers[wi].state == 3)
            wk_enqueue_error(wi, client,
                             "failed to load worker script",
                             url, 0);
        else {
            g_wk.workers[wi].init_queued = 1;
            wk_enqueue(WK_TASK_INIT, wi, client, -1, 0, 0);
        }
        wk_marker("create ", url);
        return obj;
    }
    /* shared: port pair + connect event */
    {
        int p_client = wk_port_alloc(client, wi);
        int p_inside = wk_port_alloc(-1, wi);
        JSValue port_obj;
        if (p_client < 0 || p_inside < 0)
            return JS_ThrowRangeError(ctx, "too many ports");
        g_wk.ports[p_client].peer = p_inside;
        g_wk.ports[p_inside].peer = p_client;
        g_wk.ports[p_client].owner_obj =
            JS_DupValue(ctx, obj);
        g_wk.ports[p_client].owner_obj_filled = 1;
        port_obj = wk_port_make(ctx, p_client, client);
        JS_SetPropertyStr(ctx, obj, "port", port_obj);
        if (g_wk.workers[wi].state == 3) {
            int ti = wk_enqueue_error(
                wi, client, "failed to load worker script",
                url, 0);
            if (ti >= 0)
                g_wk.tasks[ti].port = p_client;
        } else {
            if (g_wk.workers[wi].state == 0 &&
                !g_wk.workers[wi].init_queued) {
                g_wk.workers[wi].init_queued = 1;
                wk_enqueue(WK_TASK_INIT, wi, client, -1, 0,
                           0);
            }
            wk_enqueue(WK_TASK_CONNECT, wi, client, p_inside,
                       0, 0);
        }
        wk_marker("shared create ", url);
        return obj;
    }
}
static JSValue wk_worker_ctor(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    (void)t;
    return wk_create_worker(ctx, 0, argc, argv);
}
static JSValue wk_shared_ctor(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    (void)t;
    return wk_create_worker(ctx, 1, argc, argv);
}
static JSValue wk_worker_post(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    struct wk_objref *ref =
        (struct wk_objref *)JS_GetOpaque(t, g_wk_worker_class_id);
    JSValue *transfer = 0;
    int ntr, rc;
    unsigned char *data = 0;
    int len = 0;
    if (!ref || ref->worker < 0)
        return JS_UNDEFINED;
    if (g_wk.workers[ref->worker].state >= 2)
        return JS_UNDEFINED; /* closed/dead: silent */
    ntr = wk_parse_transfer(ctx, argc > 1 ? argv[1]
                                          : JS_UNDEFINED,
                            &transfer);
    if (ntr < 0)
        return wk_throw_dom(ctx, "DataCloneError",
                            "invalid transfer list");
    rc = wk_clone_serialize(ctx,
                            argc > 0 ? argv[0] : JS_UNDEFINED,
                            transfer, ntr, &data, &len);
    wk_free_transfer(ctx, transfer, ntr);
    if (rc != 0)
        return wk_throw_dom(ctx, "DataCloneError",
                            "could not be cloned");
    if (wk_enqueue(WK_TASK_TO_WORKER, ref->worker,
                   ref->client, -1, data, len) < 0)
        return wk_throw_dom(ctx, "DataCloneError",
                            "message queue full");
    return JS_UNDEFINED;
}
static JSValue wk_worker_terminate(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    struct wk_objref *ref =
        (struct wk_objref *)JS_GetOpaque(t, g_wk_worker_class_id);
    (void)argc;
    (void)argv;
    if (ref && ref->worker >= 0 &&
        g_wk.workers[ref->worker].used &&
        g_wk.workers[ref->worker].state < 2) {
        g_wk.workers[ref->worker].state = 3;
        wk_marker("terminate ",
                  g_wk.workers[ref->worker].url);
    }
    return JS_UNDEFINED;
}

/* ---------- worker realm globals ---------- */
static JSValue wk_global_post(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    int client = wk_client_of_ctx(ctx);
    int wi;
    JSValue *transfer = 0;
    int ntr, rc;
    unsigned char *data = 0;
    int len = 0;
    (void)t;
    if (client < 0 || g_wk.clients[client].kind != 1)
        return JS_UNDEFINED;
    wi = g_wk.clients[client].worker;
    if (g_wk.workers[wi].shared)
        return JS_ThrowTypeError(
            ctx, "shared worker has no global postMessage");
    if (g_wk.workers[wi].state >= 2)
        return JS_UNDEFINED;
    ntr = wk_parse_transfer(ctx, argc > 1 ? argv[1]
                                          : JS_UNDEFINED,
                            &transfer);
    if (ntr < 0)
        return wk_throw_dom(ctx, "DataCloneError",
                            "invalid transfer list");
    rc = wk_clone_serialize(ctx,
                            argc > 0 ? argv[0] : JS_UNDEFINED,
                            transfer, ntr, &data, &len);
    wk_free_transfer(ctx, transfer, ntr);
    if (rc != 0)
        return wk_throw_dom(ctx, "DataCloneError",
                            "could not be cloned");
    wk_enqueue(WK_TASK_TO_OWNER, wi,
               g_wk.workers[wi].owner_client, -1, data, len);
    return JS_UNDEFINED;
}
static JSValue wk_global_close(JSContext *ctx, JSValueConst t,
                               int argc, JSValueConst *argv)
{
    int client = wk_client_of_ctx(ctx);
    (void)t;
    (void)argc;
    (void)argv;
    if (client >= 0 && g_wk.clients[client].kind == 1) {
        int wi = g_wk.clients[client].worker;
        if (g_wk.workers[wi].state < 2) {
            g_wk.workers[wi].state = 2;
            wk_marker("close ", g_wk.workers[wi].url);
        }
    }
    return JS_UNDEFINED;
}
static JSValue wk_import_scripts(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    int client = wk_client_of_ctx(ctx);
    int wi, i;
    (void)t;
    if (client < 0 || g_wk.clients[client].kind != 1)
        return JS_ThrowTypeError(ctx, "worker only");
    wi = g_wk.clients[client].worker;
    for (i = 0; i < argc; i++) {
        const char *s = JS_ToCString(ctx, argv[i]);
        char ref[WK_URL_MAX], url[WK_URL_MAX], origin[320];
        char final_url[WK_URL_MAX];
        char *script = 0;
        int slen = 0, xo;
        JSValue v;
        if (!s)
            return JS_EXCEPTION;
        wk_scopy(ref, s, sizeof ref);
        JS_FreeCString(ctx, s);
        xo = 0;
        if (wk_starts(ref, "data:") || wk_starts(ref, "blob:")) {
            wk_scopy(url, ref, sizeof url);
            /* WGATE-S11: a blob: script is readable
               only by its creator origin */
            if (wk_starts(ref, "blob:")) {
                wk_origin_of(url, origin,
                             sizeof origin);
                if (!wk_eq(origin, "null") &&
                    !wk_eq(origin,
                           g_wk.workers[wi].origin))
                    return wk_throw_dom(
                        ctx, "NetworkError",
                        "importScripts blob origin");
            }
        } else {
            if (sw_host_resolve(g_wk.workers[wi].url, ref,
                                url, sizeof url) != 0)
                return wk_throw_dom(ctx, "NetworkError",
                                    "invalid import URL");
            wk_origin_of(url, origin, sizeof origin);
            if (wk_eq(origin, "null"))
                return wk_throw_dom(
                    ctx, "NetworkError",
                    "importScripts must be http(s)");
            /* WGATE-S5: cross-origin importScripts runs
               as a classic no-cors script (no ACAO
               requirement), mirroring the SW realm
               (WGATE-S4); data:/blob: stay allowed in
               the dedicated-worker realm. */
            xo = !wk_eq(origin, g_wk.workers[wi].origin);
        }
        /* WGATE-S1/CSP-S2: importScripts rides the
           realm's own script-src when the worker
           script carried a policy, else the creating
           page's (stated inheritance).  An imported
           script's own CSP header does not replace
           the realm set. */
        {
            int realm = csp_realm_allow_url(
                g_wk.workers[wi].url, CSPD_SCRIPT, url);
            if (realm == 0 ||
                (realm < 0 &&
                 !csp_allow_url(CSPD_SCRIPT, url)))
                return wk_throw_dom(
                    ctx, "NetworkError",
                    "importScripts blocked by CSP");
        }
        wk_scopy(final_url, url, sizeof final_url);
        /* WGATE-S6: credentials same-origin per hop
           (classic no-cors script), mirroring the SW
           realm: cross-origin hops send no cookie and
           harvest no Set-Cookie; data:/blob: fetches
           never reach the wire, so arming is inert */
        ui_ck_same_origin_set(g_wk.workers[wi].url);
        {
            int frc = wk_fetch_script(
                url, &script, &slen, final_url,
                sizeof final_url, g_wk.workers[wi].url,
                FM_POL_DEFAULT,
                xo ? "no-cors" : "same-origin",
                "script", 0, 0, 0);
            ui_ck_same_origin_set(0);
            if (frc != 0)
                return wk_throw_dom(
                    ctx, "NetworkError",
                    "importScripts load failed");
        }
        /* WGATE-S5: a redirect landing is re-checked
           like the SW realm - still http(s) (or the
           data:/blob: start) and still script-src
           allowed; COEP/CORP rode wk_fetch_script. */
        if (!wk_starts(final_url, "data:") &&
            !wk_starts(final_url, "blob:")) {
            int realm;
            wk_origin_of(final_url, origin,
                         sizeof origin);
            if (wk_eq(origin, "null")) {
                free(script);
                return wk_throw_dom(
                    ctx, "NetworkError",
                    "importScripts must be http(s)");
            }
            realm = csp_realm_allow_url(
                g_wk.workers[wi].url, CSPD_SCRIPT,
                final_url);
            if (realm == 0 ||
                (realm < 0 &&
                 !csp_allow_url(CSPD_SCRIPT,
                                final_url))) {
                free(script);
                return wk_throw_dom(
                    ctx, "NetworkError",
                    "importScripts blocked by CSP");
            }
        }
        v = JS_Eval(ctx, script, (size_t)slen, url,
                    JS_EVAL_TYPE_GLOBAL);
        free(script);
        if (JS_IsException(v))
            return v;
        JS_FreeValue(ctx, v);
    }
    return JS_UNDEFINED;
}
static JSValue wk_worker_timer(JSContext *ctx, JSValueConst t,
                               int argc, JSValueConst *argv,
                               int magic)
{
    int client = wk_client_of_ctx(ctx);
    int wi, i;
    double msd = 0;
    (void)t;
    if (client < 0 || g_wk.clients[client].kind != 1 ||
        argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_NewInt32(ctx, 0);
    wi = g_wk.clients[client].worker;
    if (argc >= 2)
        JS_ToFloat64(ctx, &msd, argv[1]);
    if (!(msd >= 0))
        msd = 0;
    if (msd > 3600000)
        msd = 3600000;
    for (i = 0; i < WK_MAX_TIMERS; i++)
        if (!g_wk.workers[wi].timers[i].active)
            break;
    if (i >= WK_MAX_TIMERS)
        return JS_NewInt32(ctx, 0);
    g_wk.workers[wi].timers[i].active = 1;
    g_wk.workers[wi].timers[i].interval =
        magic ? (msd < 1 ? 1 : (int)msd) : 0;
    g_wk.workers[wi].timers[i].due =
        js_host_millis() + (u64)msd;
    g_wk.workers[wi].timers[i].fn = JS_DupValue(ctx, argv[0]);
    return JS_NewInt32(ctx, i + 1);
}
static JSValue wk_worker_clear_timer(JSContext *ctx,
                                     JSValueConst t, int argc,
                                     JSValueConst *argv)
{
    int client = wk_client_of_ctx(ctx);
    int32_t id = 0;
    (void)t;
    if (client < 0 || g_wk.clients[client].kind != 1 ||
        argc < 1)
        return JS_UNDEFINED;
    JS_ToInt32(ctx, &id, argv[0]);
    if (id >= 1 && id <= WK_MAX_TIMERS) {
        int wi = g_wk.clients[client].worker;
        struct wk_timer *tm = &g_wk.workers[wi].timers[id - 1];
        if (tm->active) {
            JS_FreeValue(ctx, tm->fn);
            tm->active = 0;
        }
    }
    return JS_UNDEFINED;
}
static JSValue wk_console_fn(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv,
                             int magic)
{
    char buf[512];
    int n = 0, i;
    (void)t;
    for (i = 0; i < argc; i++) {
        const char *s = JS_ToCString(ctx, argv[i]);
        const char *p;
        if (!s)
            s = "?";
        if (i && n < (int)sizeof(buf) - 1)
            buf[n++] = ' ';
        for (p = s; *p && n < (int)sizeof(buf) - 1; p++)
            buf[n++] = (*p == '\n' || *p == '\r') ? ' ' : *p;
        JS_FreeCString(ctx, s);
    }
    buf[n] = 0;
    js_host_console(magic, buf);
    return JS_UNDEFINED;
}
static JSValue wk_resp_text(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv,
                            int magic)
{
    JSValue buf = JS_GetPropertyStr(ctx, t, "__wk_body");
    size_t n = 0;
    uint8_t *p = JS_GetArrayBuffer(ctx, &n, buf);
    JSValue out;
    (void)argc;
    (void)argv;
    if (!p) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        JS_FreeValue(ctx, buf);
        return wk_resolved(ctx, JS_NewString(ctx, ""));
    }
    if (magic == 0) { /* text */
        out = JS_NewStringLen(ctx, (const char *)p, n);
    } else if (magic == 1) { /* json */
        JSValue glob = JS_GetGlobalObject(ctx);
        JSValue json = JS_GetPropertyStr(ctx, glob, "JSON");
        JSValue parse = JS_GetPropertyStr(ctx, json, "parse");
        JSValue arg = JS_NewStringLen(ctx, (const char *)p, n);
        out = JS_Call(ctx, parse, json, 1, &arg);
        JS_FreeValue(ctx, arg);
        JS_FreeValue(ctx, parse);
        JS_FreeValue(ctx, json);
        JS_FreeValue(ctx, glob);
        if (JS_IsException(out)) {
            JSValue ex = JS_GetException(ctx);
            JS_FreeValue(ctx, buf);
            return wk_rejected(ctx, ex);
        }
    } else if (magic == 2) { /* arrayBuffer */
        out = JS_NewArrayBufferCopy(ctx, p, n);
    } else { /* blob */
        out = wk_blob_wrap(ctx, p, n, "", "", 0);
    }
    JS_FreeValue(ctx, buf);
    return wk_resolved(ctx, out);
}
static JSValue wk_headers_get(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    JSValue hv = JS_GetPropertyStr(ctx, t, "__wk_hdrs");
    const char *hdrs = JS_ToCString(ctx, hv);
    const char *name =
        argc > 0 ? JS_ToCString(ctx, argv[0]) : 0;
    JSValue out = JS_NULL;
    if (hdrs && name) {
        int nl = wk_slen(name);
        const char *p = hdrs;
        while (*p) {
            const char *eol = strchr(p, '\n');
            int linelen = eol ? (int)(eol - p) : wk_slen(p);
            int i, match = linelen > nl && p[nl] == ':';
            for (i = 0; match && i < nl; i++) {
                char a = p[i], b = name[i];
                if (a >= 'A' && a <= 'Z')
                    a = (char)(a + 32);
                if (b >= 'A' && b <= 'Z')
                    b = (char)(b + 32);
                if (a != b)
                    match = 0;
            }
            if (match) {
                const char *v = p + nl + 1;
                int vn = linelen - nl - 1;
                while (vn > 0 && (*v == ' ' || *v == '\t')) {
                    v++;
                    vn--;
                }
                while (vn > 0 && (v[vn - 1] == '\r' ||
                                  v[vn - 1] == ' '))
                    vn--;
                out = JS_NewStringLen(ctx, v, (size_t)vn);
                break;
            }
            if (!eol)
                break;
            p = eol + 1;
        }
    }
    if (hdrs)
        JS_FreeCString(ctx, hdrs);
    if (name)
        JS_FreeCString(ctx, name);
    JS_FreeValue(ctx, hv);
    return out;
}
static JSValue wk_worker_fetch(JSContext *ctx, JSValueConst t,
                               int argc, JSValueConst *argv)
{
    int client = wk_client_of_ctx(ctx);
    int wi;
    char ref[WK_URL_MAX], url[WK_URL_MAX];
    char method[16], hdrtext[2048], ctype[128];
    char fm_mode[24], fm_init[WK_URL_MAX];
    int fm_pol = FM_POL_DEFAULT, fm_no_ref = 0;
    int wg_mode = WG_MODE_CORS, wg_cred = WG_CRED_SAMEORIGIN;
    int wg_redir = WG_REDIR_FOLLOW;
    int wg_bad_enum = 0;
    wk_scopy(fm_mode, "cors", sizeof fm_mode);
    wk_scopy(fm_init, "", sizeof fm_init);
    char *body = 0;
    int blen = 0, status = -1, hlen = 0, rc;
    char hdrs[4096], final_url[WK_URL_MAX];
    char *resp_body = 0;
    int resp_len = 0;
    JSValue resp, headers;
    (void)t;
    if (client < 0 || g_wk.clients[client].kind != 1 ||
        argc < 1)
        return wk_rejected(
            ctx, wk_dom_error(ctx, "TypeError", "fetch URL"));
    wi = g_wk.clients[client].worker;
    {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (!s)
            return JS_EXCEPTION;
        wk_scopy(ref, s, sizeof ref);
        JS_FreeCString(ctx, s);
    }
    /* WGATE-S11: an absolute scheme URL rides
       verbatim to the gate (data:/blob: settle
       locally behind CSP connect-src, any other
       scheme refuses there); relative refs resolve
       as before */
    if (strchr(ref, ':') &&
        (!strchr(ref, '/') ||
         strchr(ref, ':') < strchr(ref, '/')) &&
        !wk_starts(ref, "http:") &&
        !wk_starts(ref, "https:"))
        wk_scopy(url, ref, sizeof url);
    else if (sw_host_resolve(g_wk.workers[wi].url, ref,
                             url, sizeof url) != 0)
        return wk_rejected(
            ctx, wk_dom_error(ctx, "TypeError", "bad URL"));
    wk_scopy(method, "GET", sizeof method);
    hdrtext[0] = 0;
    ctype[0] = 0;
    if (argc > 1 && JS_IsObject(argv[1])) {
        JSValue mv = JS_GetPropertyStr(ctx, argv[1], "method");
        if (JS_IsString(mv)) {
            const char *s = JS_ToCString(ctx, mv);
            if (s) {
                wk_scopy(method, s, sizeof method);
                JS_FreeCString(ctx, s);
            }
        }
        JS_FreeValue(ctx, mv);
        {
            JSValue hv =
                JS_GetPropertyStr(ctx, argv[1], "headers");
            if (JS_IsObject(hv) && !JS_IsArray(ctx, hv)) {
                JSPropertyEnum *tab = 0;
                uint32_t count = 0, k;
                int off = 0;
                if (JS_GetOwnPropertyNames(
                        ctx, &tab, &count, hv,
                        JS_GPN_STRING_MASK |
                            JS_GPN_ENUM_ONLY) >= 0) {
                    for (k = 0; k < count; k++) {
                        const char *name =
                            JS_AtomToCString(ctx, tab[k].atom);
                        JSValue val =
                            JS_GetProperty(ctx, hv, tab[k].atom);
                        const char *vs =
                            JS_ToCString(ctx, val);
                        if (name && vs &&
                            !wk_starts(name, "Sec-") &&
                            !wk_starts(name, "sec-") &&
                            strcmp(name, "Referer") &&
                            strcmp(name, "referer") &&
                            strcmp(name, "Origin") &&
                            strcmp(name, "origin") &&
                            strcmp(name, "Host") &&
                            strcmp(name, "host"))
                            off += snprintf(
                                hdrtext + off,
                                sizeof hdrtext - (size_t)off,
                                "%s: %s\r\n", name, vs);
                        if (name)
                            JS_FreeCString(ctx, name);
                        if (vs)
                            JS_FreeCString(ctx, vs);
                        JS_FreeValue(ctx, val);
                        JS_FreeAtom(ctx, tab[k].atom);
                        if (off >= (int)sizeof hdrtext - 64)
                            break;
                    }
                    free(tab);
                }
            }
            JS_FreeValue(ctx, hv);
        }
        {
            JSValue xv = JS_GetPropertyStr(ctx, argv[1],
                                          "mode");
            if (JS_IsString(xv)) {
                const char *ms = JS_ToCString(ctx, xv);
                int m = ms ? wg_parse_mode(ms) : -1;
                if (m < 0)
                    wg_bad_enum = 1;
                else {
                    wg_mode = m;
                    wk_scopy(fm_mode, ms, sizeof fm_mode);
                }
                if (ms)
                    JS_FreeCString(ctx, ms);
            }
            JS_FreeValue(ctx, xv);
            xv = JS_GetPropertyStr(ctx, argv[1],
                                   "credentials");
            if (JS_IsString(xv)) {
                const char *ms = JS_ToCString(ctx, xv);
                int c = ms ? wg_parse_cred(ms) : -1;
                if (c < 0)
                    wg_bad_enum = 1;
                else
                    wg_cred = c;
                if (ms)
                    JS_FreeCString(ctx, ms);
            }
            JS_FreeValue(ctx, xv);
            xv = JS_GetPropertyStr(ctx, argv[1],
                                   "redirect");
            if (JS_IsString(xv)) {
                const char *ms = JS_ToCString(ctx, xv);
                int c = ms ? wg_parse_redir(ms) : -1;
                if (c < 0)
                    wg_bad_enum = 1;
                else
                    wg_redir = c;
                if (ms)
                    JS_FreeCString(ctx, ms);
            }
            JS_FreeValue(ctx, xv);
            xv = JS_GetPropertyStr(ctx, argv[1],
                                   "referrerPolicy");
            if (JS_IsString(xv)) {
                const char *ms = JS_ToCString(ctx, xv);
                if (ms && ms[0]) {
                    int pol = fm_policy_parse(ms);
                    if (pol >= 0)
                        fm_pol = pol;
                }
                if (ms)
                    JS_FreeCString(ctx, ms);
            }
            JS_FreeValue(ctx, xv);
            xv = JS_GetPropertyStr(ctx, argv[1],
                                   "referrer");
            if (JS_IsString(xv)) {
                const char *ms = JS_ToCString(ctx, xv);
                if (ms && !ms[0])
                    fm_no_ref = 1;
                else if (ms &&
                         strcmp(ms, "about:client"))
                    sw_host_resolve(
                        g_wk.workers[wi].url, ms,
                        fm_init, sizeof fm_init);
                if (ms)
                    JS_FreeCString(ctx, ms);
            }
            JS_FreeValue(ctx, xv);
        }
        {
            JSValue bv = JS_GetPropertyStr(ctx, argv[1], "body");
            if (JS_IsString(bv)) {
                size_t n;
                const char *s = JS_ToCStringLen(ctx, &n, bv);
                if (s) {
                    body = (char *)malloc(n + 1);
                    if (body) {
                        memcpy(body, s, n + 1);
                        blen = (int)n;
                    }
                    JS_FreeCString(ctx, s);
                }
            }
            JS_FreeValue(ctx, bv);
        }
    }
    if (wg_bad_enum) {
        free(body);
        return wk_rejected(
            ctx, wk_dom_error(ctx, "TypeError",
                              "invalid mode/credentials"));
    }
    /* normalize the well-known methods (fetch rule) */
    {
        static const char *known[] = {
            "DELETE", "GET", "HEAD", "OPTIONS", "POST",
            "PUT", 0};
        int i, j;
        for (i = 0; known[i]; i++) {
            int eq = 1;
            for (j = 0; known[i][j]; j++) {
                char c = method[j];
                if (c >= 'a' && c <= 'z')
                    c = (char)(c - 32);
                if (c != known[i][j])
                    eq = 0;
            }
            if (eq && !method[j])
                wk_scopy(method, known[i], sizeof method);
        }
    }
    /* a string body defaults to text/plain unless the
       author set a Content-Type header (fetch rule;
       the header then rides hdrtext, ctype stays 0 so
       the builder does not duplicate it) */
    if (body && !strstr(hdrtext, "Content-Type:") &&
        !strstr(hdrtext, "content-type:"))
        wk_scopy(ctype, "text/plain;charset=UTF-8",
                 sizeof ctype);
    wk_scopy(final_url, url, sizeof final_url);
    {
        /* WGATE-S1/CSP-S2: CSP connect-src (realm
           policy when installed, else the creating
           page's - stated inheritance) + CORS/PNA/
           Permissions-Policy gate + Origin injection */
        struct wg_req rq;
        struct wg_out gout;
        char vis[4096];
        int vlen;
        memset(&rq, 0, sizeof rq);
        rq.worker_url = g_wk.workers[wi].url;
        rq.origin = g_wk.workers[wi].origin;
        rq.csp_realm_url = g_wk.workers[wi].url;
        rq.url = url;
        rq.method = method;
        rq.hdrtext = hdrtext[0] ? hdrtext : 0;
        rq.body = body;
        rq.blen = blen;
        rq.ctype = ctype[0] ? ctype : 0;
        rq.mode = wg_mode;
        rq.cred = wg_cred;
        rq.redir = wg_redir;
        rq.fm_init = fm_init[0] ? fm_init : 0;
        rq.fm_pol = fm_pol;
        rq.fm_mode = fm_mode;
        rq.fm_dest = "empty";
        rq.fm_no_ref = fm_no_ref;
        rc = wg_fetch(&rq, hdrs, (int)sizeof hdrs, &gout);
        free(body);
        if (rc != 0)
            return wk_rejected(
                ctx, wk_dom_error(ctx, "TypeError",
                                  "fetch failed"));
        status = gout.status;
        hlen = gout.hlen;
        resp_body = gout.body;
        resp_len = gout.blen;
        wk_scopy(final_url, gout.final_url,
                 sizeof final_url);
        resp = JS_NewObject(ctx);
        /* opaque masking: status 0 / ok false / url ""
           / headers empty / body empty (CORS-S1 shape) */
        JS_SetPropertyStr(ctx, resp, "status",
                          JS_NewInt32(ctx, gout.opaque
                                               ? 0
                                               : status));
        JS_SetPropertyStr(
            ctx, resp, "ok",
            JS_NewBool(ctx, !gout.opaque && status >= 200 &&
                                status < 300));
        JS_SetPropertyStr(
            ctx, resp, "url",
            JS_NewString(ctx, gout.opaque ? ""
                                          : final_url));
        /* WGATE-S2: redirect hops were walked (and
           re-gated) by wgate; opaque reads false */
        JS_SetPropertyStr(
            ctx, resp, "redirected",
            JS_NewBool(ctx, !gout.opaque &&
                                gout.redirected));
        JS_SetPropertyStr(
            ctx, resp, "type",
            JS_NewString(ctx, gout.opaqueredir
                                  ? "opaqueredirect"
                               : gout.opaque ? "opaque"
                               : gout.xo ? "cors"
                                         : "basic"));
        if (gout.opaque)
            JS_SetPropertyStr(ctx, resp, "body", JS_NULL);
        JS_SetPropertyStr(
            ctx, resp, "__wk_body",
            JS_NewArrayBufferCopy(
                ctx,
                (const uint8_t *)(gout.opaque
                                      ? ""
                                      : resp_body
                                            ? resp_body
                                            : ""),
                (size_t)(gout.opaque ? 0 : resp_len)));
        free(resp_body);
        vlen = wg_filter_headers(hdrs, hlen, gout.xo,
                                 wg_cred, gout.opaque, vis,
                                 (int)sizeof vis);
        headers = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, headers, "__wk_hdrs",
                          JS_NewStringLen(ctx, vis,
                                          (size_t)vlen));
    }
    JS_SetPropertyStr(
        ctx, headers, "get",
        JS_NewCFunction(ctx, wk_headers_get, "get", 1));
    JS_SetPropertyStr(ctx, resp, "headers", headers);
    JS_SetPropertyStr(
        ctx, resp, "text",
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_resp_text, "text", 0,
            JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(
        ctx, resp, "json",
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_resp_text, "json", 0,
            JS_CFUNC_generic_magic, 1));
    JS_SetPropertyStr(
        ctx, resp, "arrayBuffer",
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_resp_text,
            "arrayBuffer", 0, JS_CFUNC_generic_magic, 2));
    JS_SetPropertyStr(
        ctx, resp, "blob",
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_resp_text, "blob", 0,
            JS_CFUNC_generic_magic, 3));
    return wk_resolved(ctx, resp);
}
/* worker Blob/File */
static JSValue wk_blob_size_get(JSContext *ctx,
                                JSValueConst t)
{
    struct wk_blob *b = wk_blob_of(t);
    return JS_NewInt64(ctx, b ? (int64_t)b->len : 0);
}
static JSValue wk_blob_type_get(JSContext *ctx,
                                JSValueConst t)
{
    struct wk_blob *b = wk_blob_of(t);
    return JS_NewString(ctx, b ? b->type : "");
}
static JSValue wk_blob_name_get(JSContext *ctx,
                                JSValueConst t)
{
    struct wk_blob *b = wk_blob_of(t);
    return JS_NewString(ctx, b ? b->name : "");
}
static JSValue wk_blob_text(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv,
                            int magic)
{
    struct wk_blob *b = wk_blob_of(t);
    (void)argc;
    (void)argv;
    if (!b)
        return JS_UNDEFINED;
    if (magic == 0)
        return wk_resolved(
            ctx, JS_NewStringLen(ctx, (const char *)b->data,
                                 b->len));
    return wk_resolved(
        ctx, JS_NewArrayBufferCopy(ctx, b->data, b->len));
}
static JSValue wk_blob_slice(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct wk_blob *b = wk_blob_of(t);
    double ds = 0, de;
    long long start, end;
    char type[64];
    type[0] = 0;
    if (!b)
        return JS_UNDEFINED;
    de = (double)b->len;
    if (argc > 0)
        JS_ToFloat64(ctx, &ds, argv[0]);
    if (argc > 1)
        JS_ToFloat64(ctx, &de, argv[1]);
    if (argc > 2 && JS_IsString(argv[2])) {
        const char *s = JS_ToCString(ctx, argv[2]);
        if (s) {
            wk_scopy(type, s, sizeof type);
            JS_FreeCString(ctx, s);
        }
    }
    start = (long long)ds;
    end = (long long)de;
    if (start < 0)
        start += (long long)b->len;
    if (end < 0)
        end += (long long)b->len;
    if (start < 0)
        start = 0;
    if (end > (long long)b->len)
        end = (long long)b->len;
    if (end < start)
        end = start;
    return wk_blob_wrap(ctx, b->data + start,
                        (size_t)(end - start), type, "", 0);
}
static const JSCFunctionListEntry wk_blob_funcs[] = {
    JS_CGETSET_DEF("size", wk_blob_size_get, 0),
    JS_CGETSET_DEF("type", wk_blob_type_get, 0),
    JS_CFUNC_MAGIC_DEF("text", 0,
                       (JSCFunctionMagic *)wk_blob_text, 0),
    JS_CFUNC_MAGIC_DEF("arrayBuffer", 0,
                       (JSCFunctionMagic *)wk_blob_text, 1),
    JS_CFUNC_DEF("slice", 0, wk_blob_slice),
};
static const JSCFunctionListEntry wk_file_funcs[] = {
    JS_CGETSET_DEF("size", wk_blob_size_get, 0),
    JS_CGETSET_DEF("type", wk_blob_type_get, 0),
    JS_CGETSET_DEF("name", wk_blob_name_get, 0),
    JS_CFUNC_MAGIC_DEF("text", 0,
                       (JSCFunctionMagic *)wk_blob_text, 0),
    JS_CFUNC_MAGIC_DEF("arrayBuffer", 0,
                       (JSCFunctionMagic *)wk_blob_text, 1),
    JS_CFUNC_DEF("slice", 0, wk_blob_slice),
};
static JSValue wk_blob_ctor(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv,
                            int magic)
{
    unsigned char *data = 0;
    size_t len = 0, cap = 0;
    char type[64], name[64];
    int parts_idx = 0;
    (void)t;
    type[0] = 0;
    name[0] = 0;
    if (magic && argc > 1) {
        const char *s = JS_ToCString(ctx, argv[1]);
        if (s) {
            wk_scopy(name, s, sizeof name);
            JS_FreeCString(ctx, s);
        }
    }
    {
        int opt_idx = magic ? 2 : 1;
        if (argc > opt_idx && JS_IsObject(argv[opt_idx])) {
            JSValue tv =
                JS_GetPropertyStr(ctx, argv[opt_idx], "type");
            const char *s = JS_ToCString(ctx, tv);
            if (s) {
                wk_scopy(type, s, sizeof type);
                JS_FreeCString(ctx, s);
            }
            JS_FreeValue(ctx, tv);
        }
    }
    if (argc > parts_idx && JS_IsObject(argv[parts_idx])) {
        JSValue lv =
            JS_GetPropertyStr(ctx, argv[parts_idx], "length");
        int64_t n = 0, i;
        JS_ToInt64(ctx, &n, lv);
        JS_FreeValue(ctx, lv);
        for (i = 0; i < n; i++) {
            JSValue part = JS_GetPropertyUint32(
                ctx, argv[parts_idx], (uint32_t)i);
            const unsigned char *src = 0;
            size_t plen = 0;
            char *str = 0;
            struct wk_blob *pb = wk_blob_of(part);
            if (pb) {
                src = pb->data;
                plen = pb->len;
            } else if (JS_IsObject(part)) {
                size_t off = 0, tl = 0, bpe = 1, blen = 0;
                JSValue buf = JS_GetTypedArrayBuffer(
                    ctx, part, &off, &tl, &bpe);
                if (!JS_IsException(buf)) {
                    unsigned char *bp =
                        JS_GetArrayBuffer(ctx, &blen, buf);
                    if (bp) {
                        src = bp + off;
                        plen = tl;
                    }
                    JS_FreeValue(ctx, buf);
                } else {
                    JS_FreeValue(ctx, JS_GetException(ctx));
                    size_t bl = 0;
                    unsigned char *bp =
                        JS_GetArrayBuffer(ctx, &bl, part);
                    if (bp) {
                        src = bp;
                        plen = bl;
                    } else {
                        JS_FreeValue(ctx,
                                     JS_GetException(ctx));
                    }
                }
            }
            if (!src) {
                size_t sl = 0;
                const char *cs =
                    JS_ToCStringLen(ctx, &sl, part);
                if (cs) {
                    str = (char *)malloc(sl + 1);
                    if (str) {
                        memcpy(str, cs, sl);
                        str[sl] = 0;
                        src = (const unsigned char *)str;
                        plen = sl;
                    }
                    JS_FreeCString(ctx, cs);
                }
            }
            if (plen > 0) {
                if (len + plen > cap) {
                    size_t ncap = (len + plen) * 2 + 64;
                    unsigned char *nd =
                        (unsigned char *)realloc(data, ncap);
                    if (!nd) {
                        free(str);
                        JS_FreeValue(ctx, part);
                        free(data);
                        return JS_ThrowOutOfMemory(ctx);
                    }
                    data = nd;
                    cap = ncap;
                }
                memcpy(data + len, src, plen);
                len += plen;
            }
            free(str);
            JS_FreeValue(ctx, part);
        }
    }
    {
        JSValue v = wk_blob_wrap(ctx, data ? data
                                           : (unsigned char *)"",
                                 len, type, name, magic);
        free(data);
        return v;
    }
}
static JSValue wk_url_create(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct wk_blob *b;
    char buf[64];
    int id;
    (void)t;
    if (argc < 1 || !(b = wk_blob_of(argv[0])))
        return JS_ThrowTypeError(
            ctx, "createObjectURL: Blob only");
    id = wk_blob_url_register(b->data, (int)b->len, b->type);
    if (id < 0)
        return JS_ThrowRangeError(ctx, "too many blob URLs");
    {
        int client = wk_client_of_ctx(ctx);
        char big[512];
        snprintf(big, sizeof big,
                 "blob:%s/alexphone-blob-%d",
                 client >= 0
                     ? g_wk.clients[client].origin
                     : "null",
                 id);
        (void)buf;
        return JS_NewString(ctx, big);
    }
}
static JSValue wk_url_revoke(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    (void)t;
    if (argc > 0) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) {
            const char *pre =
                strstr(s, "alexphone-blob-");
            if (pre && wk_starts(s, "blob:"))
                {
                const char *d = pre + 15;
                int id = 0;
                while (*d >= '0' && *d <= '9')
                    id = id * 10 + (*d++ - '0');
                if (id > 0)
                    wk_blob_url_revoke(id);
            }
            JS_FreeCString(ctx, s);
        }
    }
    return JS_UNDEFINED;
}
static JSValue wk_structured_clone(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    JSValue *transfer = 0;
    int ntr = 0, rc, ok = 0, client;
    unsigned char *data = 0;
    int len = 0;
    JSValue v;
    (void)t;
    if (argc > 1 && JS_IsObject(argv[1])) {
        JSValue tv = JS_GetPropertyStr(ctx, argv[1], "transfer");
        if (JS_IsArray(ctx, tv)) {
            JSValue wrap = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, wrap, "transfer",
                              JS_DupValue(ctx, tv));
            ntr = wk_parse_transfer(ctx, wrap, &transfer);
            JS_FreeValue(ctx, wrap);
        }
        JS_FreeValue(ctx, tv);
        if (ntr < 0)
            return wk_throw_dom(ctx, "DataCloneError",
                                "invalid transfer list");
    }
    rc = wk_clone_serialize(ctx,
                            argc > 0 ? argv[0] : JS_UNDEFINED,
                            transfer, ntr, &data, &len);
    wk_free_transfer(ctx, transfer, ntr);
    if (rc != 0)
        return wk_throw_dom(ctx, "DataCloneError",
                            "could not be cloned");
    client = wk_client_of_ctx(ctx);
    v = wk_clone_deserialize(
        ctx, data, len,
        client >= 0 && g_wk.clients[client].kind == 1,
        client, &ok);
    free(data);
    if (!ok)
        return wk_throw_dom(ctx, "DataCloneError",
                            "could not be cloned");
    return v;
}
static JSValue wk_event_ctor(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv,
                             int magic)
{
    const char *type = "";
    char typebuf[64];
    JSValue e;
    (void)t;
    typebuf[0] = 0;
    if (argc > 0) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) {
            wk_scopy(typebuf, s, sizeof typebuf);
            JS_FreeCString(ctx, s);
        }
    }
    type = typebuf;
    e = wk_make_event(ctx, type);
    if (argc > 1 && JS_IsObject(argv[1])) {
        if (magic == 1) { /* MessageEvent */
            JSValue d = JS_GetPropertyStr(ctx, argv[1], "data");
            JS_SetPropertyStr(ctx, e, "data", d);
            {
                JSValue o =
                    JS_GetPropertyStr(ctx, argv[1], "origin");
                JS_SetPropertyStr(ctx, e, "origin",
                                  JS_IsString(o)
                                      ? o
                                      : JS_NewString(ctx, ""));
                if (!JS_IsString(o))
                    JS_FreeValue(ctx, o);
            }
            JS_SetPropertyStr(ctx, e, "ports",
                              JS_NewArray(ctx));
            JS_SetPropertyStr(ctx, e, "source", JS_NULL);
            JS_SetPropertyStr(ctx, e, "lastEventId",
                              JS_NewString(ctx, ""));
        } else if (magic == 2) { /* ErrorEvent */
            const char *keys[3] = {"message", "filename",
                                   "error"};
            int i;
            for (i = 0; i < 3; i++) {
                JSValue d =
                    JS_GetPropertyStr(ctx, argv[1], keys[i]);
                JS_SetPropertyStr(ctx, e, keys[i], d);
            }
            JS_SetPropertyStr(ctx, e, "lineno",
                              JS_NewInt32(ctx, 0));
            JS_SetPropertyStr(ctx, e, "colno",
                              JS_NewInt32(ctx, 0));
        }
    } else if (magic == 1) {
        JS_SetPropertyStr(ctx, e, "data", JS_NULL);
        JS_SetPropertyStr(ctx, e, "origin",
                          JS_NewString(ctx, ""));
        JS_SetPropertyStr(ctx, e, "ports", JS_NewArray(ctx));
        JS_SetPropertyStr(ctx, e, "source", JS_NULL);
        JS_SetPropertyStr(ctx, e, "lastEventId",
                          JS_NewString(ctx, ""));
    }
    return e;
}

/* ---------- realm installation ---------- */
extern void js_host_rtc_rng(unsigned char *buf, int len);
static JSValue wk_perf_now(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv)
{
    (void)t;
    (void)argc;
    (void)argv;
    return JS_NewFloat64(ctx, (double)js_host_millis());
}
static JSValue wk_text_codec_ctor(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv,
                                  int magic);
static JSValue wk_text_encode(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    size_t n = 0;
    const char *s = "";
    JSValue buf, arg, v;
    (void)t;
    if (argc > 0) {
        s = JS_ToCStringLen(ctx, &n, argv[0]);
        if (!s)
            return JS_EXCEPTION;
    }
    buf = JS_NewArrayBufferCopy(ctx, (const uint8_t *)s, n);
    if (argc > 0)
        JS_FreeCString(ctx, s);
    arg = buf;
    v = wk_call_ctor(ctx, "Uint8Array", 1, &arg);
    JS_FreeValue(ctx, buf);
    return v;
}
static JSValue wk_text_decode(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    size_t off = 0, blen = 0, bpe = 1, alen = 0;
    JSValue buf;
    uint8_t *p;
    (void)t;
    if (argc < 1)
        return JS_NewString(ctx, "");
    buf = JS_GetTypedArrayBuffer(ctx, argv[0], &off, &blen,
                                 &bpe);
    if (!JS_IsException(buf)) {
        p = JS_GetArrayBuffer(ctx, &alen, buf);
        if (p) {
            JSValue v = JS_NewStringLen(
                ctx, (const char *)p + off, blen);
            JS_FreeValue(ctx, buf);
            return v;
        }
        JS_FreeValue(ctx, buf);
    } else {
        JS_FreeValue(ctx, JS_GetException(ctx));
    }
    p = JS_GetArrayBuffer(ctx, &alen, argv[0]);
    if (p)
        return JS_NewStringLen(ctx, (const char *)p, alen);
    JS_FreeValue(ctx, JS_GetException(ctx));
    return JS_NewString(ctx, "");
}
static JSValue wk_text_codec_ctor(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv,
                                  int magic)
{
    JSValue o = JS_NewObject(ctx);
    (void)t;
    (void)argc;
    (void)argv;
    if (magic == 0) {
        JS_SetPropertyStr(
            ctx, o, "encode",
            JS_NewCFunction(ctx, wk_text_encode, "encode", 1));
        JS_SetPropertyStr(ctx, o, "encoding",
                          JS_NewString(ctx, "utf-8"));
    } else {
        JS_SetPropertyStr(
            ctx, o, "decode",
            JS_NewCFunction(ctx, wk_text_decode, "decode", 1));
        JS_SetPropertyStr(ctx, o, "encoding",
                          JS_NewString(ctx, "utf-8"));
    }
    return o;
}
static JSValue wk_atob(JSContext *ctx, JSValueConst t,
                       int argc, JSValueConst *argv,
                       int magic)
{
    const char *s;
    char *out = 0;
    int out_len = 0;
    JSValue v;
    (void)t;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "string required");
    s = JS_ToCString(ctx, argv[0]);
    if (!s)
        return JS_EXCEPTION;
    if (magic == 0) { /* atob */
        char fake[8192];
        snprintf(fake, sizeof fake, "data:;base64,%s", s);
        JS_FreeCString(ctx, s);
        if (wk_data_url_decode(fake, &out, &out_len) != 0)
            return wk_throw_dom(ctx, "InvalidCharacterError",
                                "bad base64");
        v = JS_NewStringLen(ctx, out, (size_t)out_len);
        free(out);
        return v;
    }
    /* btoa */
    {
        static const char alpha[] =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
            "abcdefghijklmnopqrstuvwxyz0123456789+/";
        int n = wk_slen(s), i, o = 0;
        char *buf = (char *)malloc((size_t)n * 2 + 8);
        if (!buf) {
            JS_FreeCString(ctx, s);
            return JS_ThrowOutOfMemory(ctx);
        }
        for (i = 0; i < n; i += 3) {
            int rem = n - i;
            unsigned v3 = (unsigned char)s[i] << 16;
            if (rem > 1)
                v3 |= (unsigned char)s[i + 1] << 8;
            if (rem > 2)
                v3 |= (unsigned char)s[i + 2];
            buf[o++] = alpha[(v3 >> 18) & 63];
            buf[o++] = alpha[(v3 >> 12) & 63];
            buf[o++] = rem > 1 ? alpha[(v3 >> 6) & 63] : '=';
            buf[o++] = rem > 2 ? alpha[v3 & 63] : '=';
        }
        buf[o] = 0;
        JS_FreeCString(ctx, s);
        v = JS_NewStringLen(ctx, buf, (size_t)o);
        free(buf);
        return v;
    }
}
static void wk_register_class(JSContext *ctx, JSRuntime *rt,
                              JSClassID *id, const char *name,
                              JSClassFinalizer *fin,
                              const JSCFunctionListEntry *f,
                              int nf, JSValue glob,
                              const char *global_name,
                              JSCFunction *ctor, int ctor_len,
                              int ctor_magic)
{
    JSClassDef def;
    JSValue proto;
    JS_NewClassID(id);
    memset(&def, 0, sizeof def);
    def.class_name = name;
    def.finalizer = fin;
    JS_NewClass(rt, *id, &def);
    proto = JS_NewObject(ctx);
    if (f)
        JS_SetPropertyFunctionList(ctx, proto, f, nf);
    JS_SetClassProto(ctx, *id, proto);
    if (global_name && ctor) {
        JSValue c;
        if (ctor_magic >= 0)
            c = JS_NewCFunctionMagic(
                ctx, (JSCFunctionMagic *)ctor, global_name,
                ctor_len, JS_CFUNC_constructor_magic,
                ctor_magic);
        else
            c = JS_NewCFunction2(ctx, ctor, global_name,
                                 ctor_len,
                                 JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, c, "prototype",
                          JS_DupValue(ctx, proto));
        JS_SetPropertyStr(ctx, glob, global_name, c);
    }
    /* JS_SetClassProto takes ownership: do not free */
}
#define WK_NFUNCS(a) ((int)(sizeof(a) / sizeof((a)[0])))
extern void intl_install(JSContext *ctx); /* INTL-S1 */
extern void crypto_install(JSContext *ctx,
                           const char *url); /* CRYPTO-S1 */
extern void temporal_install(JSContext *ctx); /* TEMPORAL-S1 */
extern void urlpat_install(JSContext *ctx); /* URLPAT-S1 */
extern void stream_install(JSContext *ctx); /* STREAM-S1 */
static void wk_install_common(JSContext *ctx, JSRuntime *rt,
                              JSValue glob, int is_worker)
{
    if (is_worker) {
        intl_install(ctx); /* INTL-S1: worker realm Intl */
        temporal_install(ctx); /* TEMPORAL-S1 */
        urlpat_install(ctx); /* URLPAT-S1 */
        stream_install(ctx); /* STREAM-S1 */
    }
    JSValue ctor, proto;
    wk_register_class(ctx, rt, &g_wk_worker_class_id, "Worker",
                      wk_objref_finalizer, wk_worker_funcs,
                      WK_NFUNCS(wk_worker_funcs), glob,
                      "Worker", wk_worker_ctor, 1, -1);
    wk_register_class(ctx, rt, &g_wk_shared_class_id,
                      "SharedWorker", wk_objref_finalizer,
                      wk_shared_funcs,
                      WK_NFUNCS(wk_shared_funcs), glob,
                      "SharedWorker", wk_shared_ctor, 1, -1);
    wk_register_class(ctx, rt, &g_wk_port_class_id,
                      "MessagePort", wk_objref_finalizer,
                      wk_port_funcs, WK_NFUNCS(wk_port_funcs),
                      glob, "MessagePort", wk_illegal_ctor, 0,
                      -1);
    wk_register_class(ctx, rt, &g_wk_channel_class_id,
                      "MessageChannel", wk_objref_finalizer,
                      0, 0, glob, "MessageChannel",
                      wk_channel_ctor, 0, -1);
    if (is_worker) {
        wk_register_class(ctx, rt, &g_wk_blob_class_id,
                          "Blob", wk_blob_finalizer,
                          wk_blob_funcs,
                          WK_NFUNCS(wk_blob_funcs), glob,
                          "Blob",
                          (JSCFunction *)wk_blob_ctor, 1, 0);
        wk_register_class(ctx, rt, &g_wk_file_class_id,
                          "File", wk_blob_finalizer,
                          wk_file_funcs,
                          WK_NFUNCS(wk_file_funcs), glob,
                          "File",
                          (JSCFunction *)wk_blob_ctor, 2, 1);
        /* File.prototype inherits Blob.prototype */
        {
            JSValue bp =
                JS_GetClassProto(ctx, g_wk_blob_class_id);
            JSValue fp =
                JS_GetClassProto(ctx, g_wk_file_class_id);
            JS_SetPrototype(ctx, fp, bp);
            JS_FreeValue(ctx, fp);
            JS_FreeValue(ctx, bp);
        }
    }
    JS_SetPropertyStr(
        ctx, glob, "MessageEvent",
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_event_ctor,
            "MessageEvent", 1, JS_CFUNC_constructor_magic,
            1));
    JS_SetPropertyStr(
        ctx, glob, "ErrorEvent",
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_event_ctor,
            "ErrorEvent", 1, JS_CFUNC_constructor_magic, 2));
    if (is_worker)
        JS_SetPropertyStr(
            ctx, glob, "Event",
            JS_NewCFunctionMagic(
                ctx, (JSCFunctionMagic *)wk_event_ctor,
                "Event", 1, JS_CFUNC_constructor_magic, 0));
    JS_SetPropertyStr(
        ctx, glob, "structuredClone",
        JS_NewCFunction(ctx, wk_structured_clone,
                        "structuredClone", 1));
    /* SharedArrayBuffer: truly shared backing store */
    ctor = JS_NewCFunction2(ctx, wk_sab_ctor,
                            "SharedArrayBuffer", 1,
                            JS_CFUNC_constructor, 0);
    /* Fresh prototype (COOPCOEP-S1): adopting the
       native SAB prototype made sab.byteLength throw
       (its getter class-checks JS_CLASS_SHARED_ARRAY_
       BUFFER; our object is a plain ArrayBuffer over
       shared backing). WASM shared-memory buffers get
       this same prototype via wk_sab_wrap, so
       instanceof SharedArrayBuffer still holds.
       RESIDUAL-S2: the prototype inherits
       Object.prototype only, as the spec has it -
       it does NOT inherit ArrayBuffer.prototype, so
       sab instanceof ArrayBuffer is false and the
       ArrayBuffer methods (transfer/resize) are
       absent; slice/growable/maxByteLength/grow and
       Symbol.toStringTag are its own. */
    {
        JSAtom at;
        proto = JS_NewObject(ctx);
        at = JS_NewAtom(ctx, "byteLength");
        JS_DefinePropertyGetSet(
            ctx, proto, at,
            JS_NewCFunctionMagic(
                ctx, (JSCFunctionMagic *)wk_sab_bytelen,
                "get byteLength", 0,
                JS_CFUNC_getter_magic, 0),
            JS_UNDEFINED, JS_PROP_CONFIGURABLE);
        JS_FreeAtom(ctx, at);
        at = JS_NewAtom(ctx, "maxByteLength");
        JS_DefinePropertyGetSet(
            ctx, proto, at,
            JS_NewCFunctionMagic(
                ctx, (JSCFunctionMagic *)wk_sab_bytelen,
                "get maxByteLength", 0,
                JS_CFUNC_getter_magic, 0),
            JS_UNDEFINED, JS_PROP_CONFIGURABLE);
        JS_FreeAtom(ctx, at);
        at = JS_NewAtom(ctx, "growable");
        JS_DefinePropertyGetSet(
            ctx, proto, at,
            JS_NewCFunctionMagic(
                ctx, (JSCFunctionMagic *)wk_sab_growable,
                "get growable", 0,
                JS_CFUNC_getter_magic, 0),
            JS_UNDEFINED, JS_PROP_CONFIGURABLE);
        JS_FreeAtom(ctx, at);
        JS_SetPropertyStr(
            ctx, proto, "slice",
            JS_NewCFunction(ctx, wk_sab_slice,
                            "slice", 2));
        JS_SetPropertyStr(
            ctx, proto, "grow",
            JS_NewCFunction(ctx, wk_sab_grow,
                            "grow", 1));
        {
            JSValue sym = JS_GetPropertyStr(
                ctx, glob, "Symbol");
            JSValue tag = JS_GetPropertyStr(
                ctx, sym, "toStringTag");
            JSAtom tat = JS_ValueToAtom(ctx, tag);
            JS_DefinePropertyValue(
                ctx, proto, tat,
                JS_NewString(ctx,
                             "SharedArrayBuffer"),
                JS_PROP_CONFIGURABLE);
            JS_FreeAtom(ctx, tat);
            JS_FreeValue(ctx, tag);
            JS_FreeValue(ctx, sym);
        }
    }
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, proto));
    JS_SetPropertyStr(ctx, proto, "constructor",
                      JS_DupValue(ctx, ctor));
    /* COOPCOEP-S1: SAB only for isolated agents.
       The page realm installs unconditionally here
       and coop_install removes it when the document
       is not isolated; a worker realm inherits the
       page state directly. */
    if (!is_worker || coop_isolated())
        JS_SetPropertyStr(ctx, glob,
                          "SharedArrayBuffer", ctor);
    else {
        JSAtom at = JS_NewAtom(ctx,
                               "SharedArrayBuffer");
        JS_DeleteProperty(ctx, glob, at, 0);
        JS_FreeAtom(ctx, at);
        JS_FreeValue(ctx, ctor);
    }
    JS_FreeValue(ctx, proto);
    JS_SetPropertyStr(ctx, glob, "crossOriginIsolated",
                      JS_NewBool(ctx,
                                 coop_isolated()));
    /* Atomics: single-agent wait/notify semantics */
    {
        static const char shim[] =
            "(function(){"
            "var waitFn=function(ta,i,v,t){"
            "if(!(ta instanceof Int32Array)&&"
            "!(typeof BigInt64Array!=='undefined'&&"
            "ta instanceof BigInt64Array))"
            "throw new TypeError('Atomics.wait requires "
            "an Int32Array or BigInt64Array');"
            "if(i<0||i>=ta.length)"
            "throw new RangeError('index out of bounds');"
            "var cur=ta[i];"
            "var same=(typeof cur==='bigint')"
            "?cur===BigInt(v):cur===(v|0);"
            "if(!same)return 'not-equal';"
            "if(t===undefined||t===Infinity)"
            "throw new TypeError('Atomics.wait would block "
            "the single-threaded agent');"
            /* RESIDUAL-S2: a finite wait truly blocks
               until the deadline (single agent: no
               other agent can notify, so it always
               runs to timed-out unless the value was
               already unequal) */
            "var dl=Date.now()+Math.max(0,t);"
            "while(Date.now()<dl){"
            "var c2=ta[i];"
            "var s2=(typeof c2==='bigint')"
            "?c2===BigInt(v):c2===(v|0);"
            "if(!s2)return 'ok';}"
            "return 'timed-out';};"
            /* COOPCOEP-S1: always install the JS Atomics
               shim. Our SharedArrayBuffer wraps a plain
               ArrayBuffer object (shared backing managed
               by the wk registry), so native Atomics
               rejects it ("SharedArrayBuffer object
               expected"); single-agent semantics are
               stated, and the shim covers every op. */
            "{"
            "var chk=function(ta,i){"
            "if(!ArrayBuffer.isView(ta)||ta instanceof "
            "DataView||ta instanceof Float32Array||"
            "ta instanceof Float64Array)"
            "throw new TypeError('Atomics requires an "
            "integer typed array');"
            "if(i<0||i>=ta.length)"
            "throw new RangeError('index out of bounds');};"
            "var bin=function(f){return function(ta,i,v){"
            "chk(ta,i);var o=ta[i];ta[i]=f(o,v);return o;};};"
            "globalThis.Atomics={"
            "load:function(ta,i){chk(ta,i);return ta[i];},"
            "store:function(ta,i,v){chk(ta,i);ta[i]=v;"
            "return ta[i];},"
            "add:bin(function(o,v){return o+v;}),"
            "sub:bin(function(o,v){return o-v;}),"
            "and:bin(function(o,v){return o&v;}),"
            "or:bin(function(o,v){return o|v;}),"
            "xor:bin(function(o,v){return o^v;}),"
            "exchange:bin(function(o,v){return v;}),"
            "compareExchange:function(ta,i,e,r){chk(ta,i);"
            "var o=ta[i];"
            "var same=(typeof o==='bigint')"
            "?o===BigInt(e):o===(e|0);"
            "if(same)ta[i]=r;return o;},"
            "isLockFree:function(n){"
            "return n===1||n===2||n===4||n===8;},"
            "wait:waitFn,"
            "notify:function(){return 0;}};"
            "}"
            "if(typeof queueMicrotask==='undefined')"
            "globalThis.queueMicrotask=function(f){"
            "Promise.resolve().then(f);};"
            "})()";
        JSValue r = JS_Eval(ctx, shim, sizeof(shim) - 1,
                            "<worker>", JS_EVAL_TYPE_GLOBAL);
        JS_FreeValue(ctx, r);
    }
}
static void wk_define_on(JSContext *ctx, JSValue obj,
                         const char *name, int magic)
{
    JSAtom at = JS_NewAtom(ctx, name);
    JS_DefinePropertyGetSet(
        ctx, obj, at,
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_onmessage_get, "get",
            0, JS_CFUNC_getter_magic, magic),
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_onmessage_set, "set",
            1, JS_CFUNC_setter_magic, magic),
        JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
}
/* ORIGIN-S2: WorkerNavigator.sendBeacon - POST,
   mode no-cors, credentials include, through the
   same wg_fetch gate as worker fetch (CSP
   connect-src inside, Origin injected by the gate:
   a POST always carries it).  The worker realm's
   fetch model is synchronous, so the beacon sends
   synchronously too (stated; the page realm queues
   asynchronously).  Returns true when the beacon
   was accepted for sending (transport outcome is
   fire-and-forget, the spec queue semantics),
   false on a bad/non-http(s) URL or a body over
   the 64 KiB beacon cap.  Data subset: string
   (text/plain;charset=UTF-8), Blob (its type),
   ArrayBuffer / typed array (octet-stream),
   URLSearchParams (urlencoded); other values
   stringify (stated).  No FormData in this realm. */
static JSValue wk_send_beacon(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    int client = wk_client_of_ctx(ctx);
    int wi;
    char ref[WK_URL_MAX], url[WK_URL_MAX];
    char ctype[128];
    char *body = 0;
    int blen = 0;
    (void)t;
    if (argc < 1)
        return JS_ThrowTypeError(
            ctx, "sendBeacon requires a URL");
    if (client < 0 || g_wk.clients[client].kind != 1)
        return JS_NewBool(ctx, 0);
    wi = g_wk.clients[client].worker;
    {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (!s)
            return JS_EXCEPTION;
        wk_scopy(ref, s, sizeof ref);
        JS_FreeCString(ctx, s);
    }
    if (sw_host_resolve(g_wk.workers[wi].url, ref,
                        url, sizeof url) != 0 ||
        !wg_is_http_url(url))
        return JS_NewBool(ctx, 0);
    ctype[0] = 0;
    if (argc >= 2 && !JS_IsUndefined(argv[1]) &&
        !JS_IsNull(argv[1])) {
        struct wk_blob *b = wk_blob_of(argv[1]);
        if (b) {
            if (b->len > 65536)
                return JS_NewBool(ctx, 0);
            body = (char *)malloc(b->len + 1);
            if (!body)
                return JS_NewBool(ctx, 0);
            memcpy(body, b->data, b->len);
            body[b->len] = 0;
            blen = (int)b->len;
            wk_scopy(ctype,
                     b->type[0] ? b->type
                                : "application/octet-stream",
                     sizeof ctype);
        } else {
            size_t alen = 0;
            uint8_t *ap =
                JS_GetArrayBuffer(ctx, &alen, argv[1]);
            if (!ap) {
                JSValue buf = JS_GetTypedArrayBuffer(
                    ctx, argv[1], 0, 0, 0);
                if (!JS_IsException(buf)) {
                    ap = JS_GetArrayBuffer(ctx, &alen,
                                           buf);
                    JS_FreeValue(ctx, buf);
                } else {
                    JSValue e = JS_GetException(ctx);
                    JS_FreeValue(ctx, e);
                }
            }
            if (ap) {
                if (alen > 65536)
                    return JS_NewBool(ctx, 0);
                body = (char *)malloc(alen + 1);
                if (!body)
                    return JS_NewBool(ctx, 0);
                memcpy(body, ap, alen);
                body[alen] = 0;
                blen = (int)alen;
                wk_scopy(ctype,
                         "application/octet-stream",
                         sizeof ctype);
            } else {
                size_t n = 0;
                const char *s =
                    JS_ToCStringLen(ctx, &n, argv[1]);
                if (!s) {
                    JSValue e = JS_GetException(ctx);
                    JS_FreeValue(ctx, e);
                    return JS_NewBool(ctx, 0);
                }
                if (n > 65536) {
                    JS_FreeCString(ctx, s);
                    return JS_NewBool(ctx, 0);
                }
                body = (char *)malloc(n + 1);
                if (!body) {
                    JS_FreeCString(ctx, s);
                    return JS_NewBool(ctx, 0);
                }
                memcpy(body, s, n + 1);
                blen = (int)n;
                JS_FreeCString(ctx, s);
                if (JS_IsString(argv[1]))
                    wk_scopy(ctype,
                             "text/plain;charset=UTF-8",
                             sizeof ctype);
                else {
                    JSValue ctor = JS_GetPropertyStr(
                        ctx, argv[1], "constructor");
                    JSValue nm =
                        JS_IsObject(ctor)
                            ? JS_GetPropertyStr(ctx, ctor,
                                                "name")
                            : JS_UNDEFINED;
                    const char *ns =
                        JS_ToCString(ctx, nm);
                    wk_scopy(
                        ctype,
                        ns && strcmp(ns,
                                     "URLSearchParams") ==
                                  0
                            ? "application/x-www-form-"
                              "urlencoded;charset=UTF-8"
                            : "text/plain;charset=UTF-8",
                        sizeof ctype);
                    if (ns)
                        JS_FreeCString(ctx, ns);
                    JS_FreeValue(ctx, nm);
                    JS_FreeValue(ctx, ctor);
                }
            }
        }
    }
    {
        struct wg_req rq;
        struct wg_out gout;
        char hdrs[4096];
        memset(&rq, 0, sizeof rq);
        memset(&gout, 0, sizeof gout);
        rq.worker_url = g_wk.workers[wi].url;
        rq.origin = g_wk.workers[wi].origin;
        rq.csp_realm_url = g_wk.workers[wi].url;
        rq.url = url;
        rq.method = "POST";
        rq.body = body;
        rq.blen = blen;
        rq.ctype = ctype[0] ? ctype : 0;
        rq.mode = WG_MODE_NOCORS;
        rq.cred = WG_CRED_INCLUDE;
        rq.redir = WG_REDIR_FOLLOW;
        rq.fm_pol = FM_POL_DEFAULT;
        rq.fm_mode = "no-cors";
        rq.fm_dest = "empty";
        (void)wg_fetch(&rq, hdrs, (int)sizeof hdrs,
                       &gout);
        free(gout.body);
    }
    free(body);
    return JS_NewBool(ctx, 1);
}
static void wk_install_worker_globals(JSContext *ctx, int wi)
{
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue console = JS_NewObject(ctx);
    JSValue loc = JS_NewObject(ctx);
    JSValue nav = JS_NewObject(ctx);
    JSValue perf = JS_NewObject(ctx);
    JSValue url_obj = JS_NewObject(ctx);
    struct wk_worker *W = &g_wk.workers[wi];
    const char *u = W->url;
    JS_SetPropertyStr(ctx, glob, "self",
                      JS_DupValue(ctx, glob));
    /* ORIGIN-S1: self.origin === location.origin */
    JS_SetPropertyStr(ctx, glob, "origin",
                      JS_NewString(ctx, W->origin));
    JS_SetPropertyStr(ctx, glob, "name",
                      JS_NewString(ctx, W->name));
    if (!W->shared)
        JS_SetPropertyStr(
            ctx, glob, "postMessage",
            JS_NewCFunction(ctx, wk_global_post,
                            "postMessage", 1));
    JS_SetPropertyStr(ctx, glob, "close",
                      JS_NewCFunction(ctx, wk_global_close,
                                      "close", 0));
    JS_SetPropertyStr(
        ctx, glob, "importScripts",
        JS_NewCFunction(ctx, wk_import_scripts,
                        "importScripts", 1));
    JS_SetPropertyStr(
        ctx, glob, "addEventListener",
        JS_NewCFunction(ctx, wk_obj_add_listener,
                        "addEventListener", 2));
    JS_SetPropertyStr(
        ctx, glob, "removeEventListener",
        JS_NewCFunction(ctx, wk_obj_remove_listener,
                        "removeEventListener", 2));
    wk_define_on(ctx, glob, "onmessage", 0);
    wk_define_on(ctx, glob, "onerror", 1);
    wk_define_on(ctx, glob, "onmessageerror", 2);
    wk_define_on(ctx, glob, "onconnect", 3);
    JS_SetPropertyStr(
        ctx, glob, "setTimeout",
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_worker_timer,
            "setTimeout", 2, JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(
        ctx, glob, "setInterval",
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_worker_timer,
            "setInterval", 2, JS_CFUNC_generic_magic, 1));
    JS_SetPropertyStr(
        ctx, glob, "clearTimeout",
        JS_NewCFunction(ctx, wk_worker_clear_timer,
                        "clearTimeout", 1));
    JS_SetPropertyStr(
        ctx, glob, "clearInterval",
        JS_NewCFunction(ctx, wk_worker_clear_timer,
                        "clearInterval", 1));
    JS_SetPropertyStr(
        ctx, console, "log",
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_console_fn, "log", 1,
            JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(
        ctx, console, "warn",
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_console_fn, "warn", 1,
            JS_CFUNC_generic_magic, 1));
    JS_SetPropertyStr(
        ctx, console, "error",
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_console_fn, "error",
            1, JS_CFUNC_generic_magic, 2));
    JS_SetPropertyStr(ctx, glob, "console", console);
    /* location */
    JS_SetPropertyStr(ctx, loc, "href", JS_NewString(ctx, u));
    JS_SetPropertyStr(ctx, loc, "origin",
                      JS_NewString(ctx, W->origin));
    {
        const char *p = strstr(u, "://");
        char buf[WK_URL_MAX];
        int n;
        if (p) {
            n = (int)(p - u) + 1;
            if (n >= (int)sizeof buf)
                n = sizeof buf - 1;
            memcpy(buf, u, (size_t)n);
            buf[n] = 0;
            JS_SetPropertyStr(ctx, loc, "protocol",
                              JS_NewString(ctx, buf));
            {
                const char *auth = p + 3, *path = auth;
                const char *colon = 0, *q;
                while (*path && *path != '/' && *path != '?' &&
                       *path != '#')
                    path++;
                n = (int)(path - auth);
                if (n >= (int)sizeof buf)
                    n = sizeof buf - 1;
                memcpy(buf, auth, (size_t)n);
                buf[n] = 0;
                JS_SetPropertyStr(ctx, loc, "host",
                                  JS_NewString(ctx, buf));
                for (q = auth; q < path; q++)
                    if (*q == ':')
                        colon = q;
                n = (int)((colon ? colon : path) - auth);
                if (n >= (int)sizeof buf)
                    n = sizeof buf - 1;
                memcpy(buf, auth, (size_t)n);
                buf[n] = 0;
                JS_SetPropertyStr(ctx, loc, "hostname",
                                  JS_NewString(ctx, buf));
                JS_SetPropertyStr(
                    ctx, loc, "port",
                    JS_NewString(ctx, colon ? colon + 1 : ""));
                {
                    const char *e = path;
                    while (*e && *e != '?' && *e != '#')
                        e++;
                    n = (int)(e - path);
                    if (n >= (int)sizeof buf)
                        n = sizeof buf - 1;
                    memcpy(buf, path, (size_t)n);
                    buf[n] = 0;
                    JS_SetPropertyStr(
                        ctx, loc, "pathname",
                        JS_NewString(ctx, n ? buf : "/"));
                }
            }
        } else {
            JS_SetPropertyStr(ctx, loc, "protocol",
                              JS_NewString(ctx, ""));
            JS_SetPropertyStr(ctx, loc, "host",
                              JS_NewString(ctx, ""));
            JS_SetPropertyStr(ctx, loc, "hostname",
                              JS_NewString(ctx, ""));
            JS_SetPropertyStr(ctx, loc, "port",
                              JS_NewString(ctx, ""));
            JS_SetPropertyStr(ctx, loc, "pathname",
                              JS_NewString(ctx, "/"));
        }
        JS_SetPropertyStr(ctx, loc, "search",
                          JS_NewString(ctx, ""));
        JS_SetPropertyStr(ctx, loc, "hash",
                          JS_NewString(ctx, ""));
    }
    JS_SetPropertyStr(ctx, glob, "location", loc);
    JS_SetPropertyStr(
        ctx, nav, "userAgent",
        JS_NewString(ctx, "Mozilla/5.0 (compatible; "
                          "AlexPhoneOS/1.0; ARM64) "
                          "AlexBrowser/1.0"));
    JS_SetPropertyStr(ctx, nav, "language",
                      JS_NewString(ctx, "zh-CN"));
    JS_SetPropertyStr(ctx, nav, "hardwareConcurrency",
                      JS_NewInt32(ctx, js_host_cores()));
    JS_SetPropertyStr(ctx, nav, "onLine",
                      JS_NewBool(ctx, 1));
    {
        /* SRI-S1: navigator.userAgentData */
        extern void sri_install_uadata(JSContext *,
                                       JSValue,
                                       const char *);
        sri_install_uadata(ctx, nav, W->url);
    }
    /* ORIGIN-S2: navigator.sendBeacon */
    JS_SetPropertyStr(
        ctx, nav, "sendBeacon",
        JS_NewCFunction(ctx, wk_send_beacon,
                        "sendBeacon", 1));
    JS_SetPropertyStr(ctx, glob, "navigator", nav);
    JS_SetPropertyStr(
        ctx, glob, "fetch",
        JS_NewCFunction(ctx, wk_worker_fetch, "fetch", 1));
    JS_SetPropertyStr(
        ctx, perf, "now",
        JS_NewCFunction(ctx, wk_perf_now, "now", 0));
    JS_SetPropertyStr(ctx, glob, "performance", perf);
    /* CRYPTO-S1: full WebCrypto in worker realm */
    crypto_install(ctx, W->url);
    JS_SetPropertyStr(
        ctx, url_obj, "createObjectURL",
        JS_NewCFunction(ctx, wk_url_create,
                        "createObjectURL", 1));
    JS_SetPropertyStr(
        ctx, url_obj, "revokeObjectURL",
        JS_NewCFunction(ctx, wk_url_revoke,
                        "revokeObjectURL", 1));
    JS_SetPropertyStr(ctx, glob, "URL", url_obj);
    JS_SetPropertyStr(
        ctx, glob, "TextEncoder",
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_text_codec_ctor,
            "TextEncoder", 0, JS_CFUNC_constructor_magic, 0));
    JS_SetPropertyStr(
        ctx, glob, "TextDecoder",
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_text_codec_ctor,
            "TextDecoder", 0, JS_CFUNC_constructor_magic, 1));
    JS_SetPropertyStr(
        ctx, glob, "atob",
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_atob, "atob", 1,
            JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(
        ctx, glob, "btoa",
        JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)wk_atob, "btoa", 1,
            JS_CFUNC_generic_magic, 1));
    JS_FreeValue(ctx, glob);
}

/* ---------- execution ---------- */
struct wk_run_job {
    int wi;
    void (*fn)(void *);
    void *arg;
};
static void wk_rej_tracker(JSContext *ctx,
                           JSValueConst promise,
                           JSValueConst reason, int is_handled,
                           void *opaque)
{
    struct wk_worker *W = (struct wk_worker *)opaque;
    int i;
    if (is_handled) {
        for (i = 0; i < W->nrej; i++)
            if (JS_VALUE_GET_PTR(W->rej_promise[i]) ==
                JS_VALUE_GET_PTR(promise)) {
                JS_FreeValue(ctx, W->rej_promise[i]);
                JS_FreeValue(ctx, W->rej_reason[i]);
                W->nrej--;
                W->rej_promise[i] = W->rej_promise[W->nrej];
                W->rej_reason[i] = W->rej_reason[W->nrej];
                return;
            }
        return;
    }
    if (W->nrej < 4) {
        W->rej_promise[W->nrej] = JS_DupValue(ctx, promise);
        W->rej_reason[W->nrej] = JS_DupValue(ctx, reason);
        W->nrej++;
    }
}
static void wk_flush_rejections(int wi)
{
    struct wk_worker *W = &g_wk.workers[wi];
    while (W->nrej > 0 && W->ctx) {
        JSValue reason;
        W->nrej--;
        reason = W->rej_reason[W->nrej];
        JS_FreeValue(W->ctx, W->rej_promise[W->nrej]);
        wk_worker_uncaught(wi, reason);
        JS_FreeValue(W->ctx, reason);
    }
}
static void wk_run_body(void *arg)
{
    struct wk_run_job *j = (struct wk_run_job *)arg;
    struct wk_worker *W = &g_wk.workers[j->wi];
    if (!W->rt)
        return;
    JS_UpdateStackTop(W->rt);
    W->interrupted = 0;
    W->deadline = js_host_millis() + WK_TASK_BUDGET_MS;
    j->fn(j->arg);
    W->deadline = 0;
    wk_drain_jobs(W->rt);
    wk_flush_rejections(j->wi);
}
static void wk_run_in_worker(int wi, void (*fn)(void *),
                             void *arg)
{
    struct wk_run_job job;
    job.wi = wi;
    job.fn = fn;
    job.arg = arg;
    js_invoke((void *)wk_run_body, &job,
              (void *)(g_wk_stack + (1 << 20)));
}
struct wk_deliver {
    struct wk_task *task;
};
static JSValue wk_message_event(JSContext *ctx,
                                const unsigned char *data,
                                int len, int dest_worker,
                                int dest_client,
                                const char *origin, int *ok)
{
    JSValue e = wk_make_event(ctx, "message");
    JSValue v = wk_clone_deserialize(ctx, data, len,
                                     dest_worker, dest_client,
                                     ok);
    JS_SetPropertyStr(ctx, e, "data", v);
    JS_SetPropertyStr(ctx, e, "origin",
                      JS_NewString(ctx, origin ? origin : ""));
    {
        JSValue ports = JS_NewArray(ctx);
        int i;
        for (i = 0; i < wk_last_nports; i++) {
            JS_SetPropertyUint32(ctx, ports, (uint32_t)i,
                                 wk_last_ports[i]);
        }
        wk_last_nports = 0;
        JS_SetPropertyStr(ctx, e, "ports", ports);
    }
    JS_SetPropertyStr(ctx, e, "source", JS_NULL);
    JS_SetPropertyStr(ctx, e, "lastEventId",
                      JS_NewString(ctx, ""));
    return e;
}
static void wk_check_pending(int wi)
{
    if (wk_pending_set &&
        wk_pending_ctx == g_wk.workers[wi].ctx) {
        JSValue ex = wk_pending_exc;
        wk_pending_set = 0;
        wk_pending_ctx = 0;
        wk_worker_uncaught(wi, ex);
        JS_FreeValue(g_wk.workers[wi].ctx, ex);
        /* onerror handler itself throwing: drop */
        if (wk_pending_set) {
            JS_FreeValue(wk_pending_ctx, wk_pending_exc);
            wk_pending_set = 0;
            wk_pending_ctx = 0;
        }
    } else if (wk_pending_set) {
        JS_FreeValue(wk_pending_ctx, wk_pending_exc);
        wk_pending_set = 0;
        wk_pending_ctx = 0;
    }
}
static void wk_deliver_to_worker_body(void *arg)
{
    struct wk_deliver *d = (struct wk_deliver *)arg;
    struct wk_task *t = d->task;
    struct wk_worker *W = &g_wk.workers[t->worker];
    JSContext *ctx = W->ctx;
    JSValue glob, e;
    int ok = 0;
    if (!ctx)
        return;
    glob = JS_GetGlobalObject(ctx);
    e = wk_message_event(ctx, t->data, t->len, 1, W->client,
                         W->origin, &ok);
    if (!ok) {
        JSValue me = wk_make_event(ctx, "messageerror");
        JS_SetPropertyStr(ctx, me, "data", JS_NULL);
        wk_dispatch(ctx, glob, "messageerror", me);
        JS_FreeValue(ctx, me);
    } else {
        wk_dispatch(ctx, glob, "message", e);
    }
    JS_FreeValue(ctx, e);
    JS_FreeValue(ctx, glob);
    wk_check_pending(t->worker);
}
static void wk_deliver_to_owner_body(void *arg)
{
    struct wk_deliver *d = (struct wk_deliver *)arg;
    struct wk_task *t = d->task;
    struct wk_worker *W = &g_wk.workers[t->worker];
    int client = t->client;
    JSContext *ctx;
    JSValue obj, e;
    int ok = 0;
    if (client < 0 || !g_wk.clients[client].used)
        return;
    ctx = g_wk.clients[client].ctx;
    if (!ctx || !W->owner_obj_filled)
        return;
    obj = JS_DupValue(ctx, W->owner_obj);
    e = wk_message_event(ctx, t->data, t->len,
                         g_wk.clients[client].kind == 1,
                         client, W->origin, &ok);
    if (!ok) {
        JSValue me = wk_make_event(ctx, "messageerror");
        JS_SetPropertyStr(ctx, me, "data", JS_NULL);
        wk_dispatch(ctx, obj, "messageerror", me);
        JS_FreeValue(ctx, me);
    } else {
        wk_dispatch(ctx, obj, "message", e);
    }
    JS_FreeValue(ctx, e);
    JS_FreeValue(ctx, obj);
    if (wk_pending_set) {
        JS_FreeValue(wk_pending_ctx, wk_pending_exc);
        wk_pending_set = 0;
        wk_pending_ctx = 0;
    }
}
static void wk_deliver_error_body(void *arg)
{
    struct wk_deliver *d = (struct wk_deliver *)arg;
    struct wk_task *t = d->task;
    struct wk_worker *W = &g_wk.workers[t->worker];
    int client = t->client;
    JSContext *ctx;
    JSValue obj, e;
    if (client < 0 || !g_wk.clients[client].used)
        return;
    ctx = g_wk.clients[client].ctx;
    if (!ctx)
        return;
    if (t->port >= 0 && g_wk.ports[t->port].used &&
        g_wk.ports[t->port].owner_obj_filled)
        obj = JS_DupValue(ctx, g_wk.ports[t->port].owner_obj);
    else if (W->shared) {
        int i;
        obj = JS_UNDEFINED;
        for (i = 0; i < WK_MAX_PORTS; i++)
            if (g_wk.ports[i].used &&
                g_wk.ports[i].shared_worker == t->worker &&
                g_wk.ports[i].client == client &&
                g_wk.ports[i].owner_obj_filled) {
                obj = JS_DupValue(
                    ctx, g_wk.ports[i].owner_obj);
                break;
            }
        if (JS_IsUndefined(obj))
            return;
    } else {
        if (!W->owner_obj_filled)
            return;
        obj = JS_DupValue(ctx, W->owner_obj);
    }
    e = wk_make_event(ctx, "error");
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, t->err_msg
                                            ? t->err_msg
                                            : "error"));
    JS_SetPropertyStr(ctx, e, "filename",
                      JS_NewString(ctx, t->err_file
                                            ? t->err_file
                                            : W->url));
    JS_SetPropertyStr(ctx, e, "lineno",
                      JS_NewInt32(ctx, t->err_line));
    JS_SetPropertyStr(ctx, e, "colno", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(
        ctx, e, "error",
        wk_dom_error(ctx, "Error",
                     t->err_msg ? t->err_msg : "error"));
    wk_dispatch(ctx, obj, "error", e);
    JS_FreeValue(ctx, e);
    JS_FreeValue(ctx, obj);
    if (wk_pending_set) {
        JS_FreeValue(wk_pending_ctx, wk_pending_exc);
        wk_pending_set = 0;
        wk_pending_ctx = 0;
    }
}
static void wk_deliver_to_port_body(void *arg)
{
    struct wk_deliver *d = (struct wk_deliver *)arg;
    struct wk_task *t = d->task;
    int port = t->port;
    int client;
    JSContext *ctx;
    JSValue obj, e;
    int ok = 0;
    const char *origin = "";
    if (port < 0 || !g_wk.ports[port].used)
        return;
    client = g_wk.ports[port].client;
    if (client < 0 || !g_wk.clients[client].used)
        return;
    ctx = g_wk.clients[client].ctx;
    if (!ctx)
        return;
    if (g_wk.ports[port].shared_worker >= 0)
        origin = g_wk.workers[g_wk.ports[port].shared_worker]
                     .origin;
    obj = wk_port_make(ctx, port, client);
    e = wk_message_event(ctx, t->data, t->len,
                         g_wk.clients[client].kind == 1,
                         client, origin, &ok);
    /* source is the peer port when it lives in this realm;
       otherwise null (stated subset) */
    if (!ok) {
        JSValue me = wk_make_event(ctx, "messageerror");
        JS_SetPropertyStr(ctx, me, "data", JS_NULL);
        wk_dispatch(ctx, obj, "messageerror", me);
        JS_FreeValue(ctx, me);
    } else {
        wk_dispatch(ctx, obj, "message", e);
    }
    JS_FreeValue(ctx, e);
    JS_FreeValue(ctx, obj);
    if (g_wk.clients[client].kind == 1)
        wk_check_pending(g_wk.clients[client].worker);
    else if (wk_pending_set) {
        JS_FreeValue(wk_pending_ctx, wk_pending_exc);
        wk_pending_set = 0;
        wk_pending_ctx = 0;
    }
}
static void wk_deliver_connect_body(void *arg)
{
    struct wk_deliver *d = (struct wk_deliver *)arg;
    struct wk_task *t = d->task;
    struct wk_worker *W = &g_wk.workers[t->worker];
    JSContext *ctx = W->ctx;
    JSValue glob, e, port_obj, ports;
    if (!ctx)
        return;
    glob = JS_GetGlobalObject(ctx);
    port_obj = wk_port_make(ctx, t->port, W->client);
    e = wk_make_event(ctx, "connect");
    ports = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, ports, 0,
                         JS_DupValue(ctx, port_obj));
    JS_SetPropertyStr(ctx, e, "ports", ports);
    JS_SetPropertyStr(ctx, e, "source",
                      JS_DupValue(ctx, port_obj));
    JS_SetPropertyStr(ctx, e, "data", JS_NULL);
    JS_SetPropertyStr(ctx, e, "origin",
                      JS_NewString(ctx, W->origin));
    wk_dispatch(ctx, glob, "connect", e);
    JS_FreeValue(ctx, e);
    JS_FreeValue(ctx, port_obj);
    JS_FreeValue(ctx, glob);
    wk_check_pending(t->worker);
}
static void wk_init_body(void *arg)
{
    struct wk_deliver *d = (struct wk_deliver *)arg;
    struct wk_task *t = d->task;
    struct wk_worker *W = &g_wk.workers[t->worker];
    JSValue v;
    if (!W->ctx || !W->script)
        return;
    v = JS_Eval(W->ctx, W->script, (size_t)W->script_len,
                W->url, JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(v)) {
        JSValue ex = JS_GetException(W->ctx);
        wk_worker_uncaught(t->worker, ex);
        JS_FreeValue(W->ctx, ex);
    }
    JS_FreeValue(W->ctx, v);
    W->init_queued = 0;
    if (W->state == 0)
        W->state = 1;
    wk_marker("init ok ", W->url);
}
static int wk_worker_create_realm(int wi)
{
    struct wk_worker *W = &g_wk.workers[wi];
    JSValue glob;
    W->rt = JS_NewRuntime();
    if (!W->rt)
        return -1;
    JS_SetMemoryLimit(W->rt, 16u << 20);
    JS_SetMaxStackSize(W->rt, 512u << 10);
    JS_SetInterruptHandler(W->rt, wk_interrupt, W);
    JS_SetHostPromiseRejectionTracker(W->rt,
                                      wk_rej_tracker, W);
    W->ctx = JS_NewContext(W->rt);
    if (!W->ctx) {
        JS_FreeRuntime(W->rt);
        W->rt = 0;
        return -1;
    }
    W->client = wk_client_alloc(1, W->ctx, W->rt, wi, W->url,
                                W->origin);
    if (W->client < 0)
        return -1;
    glob = JS_GetGlobalObject(W->ctx);
    wk_install_common(W->ctx, W->rt, glob, 1);
    JS_FreeValue(W->ctx, glob);
    wk_install_worker_globals(W->ctx, wi);
    return 0;
}
static void wk_free_realm(int wi)
{
    struct wk_worker *W = &g_wk.workers[wi];
    int i;
    if (!W->ctx && !W->rt) {
        free(W->script);
        W->script = 0;
        return;
    }
    if (W->ctx) {
        while (W->nrej > 0) {
            W->nrej--;
            JS_FreeValue(W->ctx, W->rej_promise[W->nrej]);
            JS_FreeValue(W->ctx, W->rej_reason[W->nrej]);
        }
        for (i = 0; i < WK_MAX_TIMERS; i++)
            if (W->timers[i].active) {
                JS_FreeValue(W->ctx, W->timers[i].fn);
                W->timers[i].active = 0;
            }
        /* port objects living in this realm */
        for (i = 0; i < WK_MAX_PORTS; i++)
            if (g_wk.ports[i].used &&
                g_wk.ports[i].client == W->client) {
                if (g_wk.ports[i].obj_filled) {
                    JS_FreeValue(W->ctx, g_wk.ports[i].obj);
                    g_wk.ports[i].obj_filled = 0;
                }
                if (g_wk.ports[i].owner_obj_filled) {
                    JS_FreeValue(W->ctx,
                                 g_wk.ports[i].owner_obj);
                    g_wk.ports[i].owner_obj_filled = 0;
                }
                g_wk.ports[i].closed = 1;
                g_wk.ports[i].entangled = 0;
            }
        /* nested workers' owner objects in this realm */
        for (i = 0; i < WK_MAX_WORKERS; i++)
            if (g_wk.workers[i].used &&
                g_wk.workers[i].owner_client == W->client &&
                g_wk.workers[i].owner_obj_filled) {
                JS_FreeValue(W->ctx,
                             g_wk.workers[i].owner_obj);
                g_wk.workers[i].owner_obj_filled = 0;
            }
        JS_FreeContext(W->ctx);
        W->ctx = 0;
    }
    if (W->rt) {
        JS_FreeRuntime(W->rt);
        W->rt = 0;
    }
    if (W->client >= 0)
        g_wk.clients[W->client].ctx = 0;
    free(W->script);
    W->script = 0;
}
static void wk_cleanup(void)
{
    int i;
    for (i = 0; i < WK_MAX_WORKERS; i++)
        if (g_wk.workers[i].used &&
            g_wk.workers[i].state >= 2 &&
            (g_wk.workers[i].ctx || g_wk.workers[i].script))
            wk_free_realm(i);
}
struct wk_timer_job {
    int wi, timer;
};
static void wk_timer_body(void *arg)
{
    struct wk_timer_job *j = (struct wk_timer_job *)arg;
    struct wk_worker *W = &g_wk.workers[j->wi];
    struct wk_timer *tm = &W->timers[j->timer];
    JSValue fn, r;
    if (!W->ctx || !tm->active)
        return;
    fn = JS_DupValue(W->ctx, tm->fn);
    if (tm->interval > 0) {
        tm->due = js_host_millis() + (u64)tm->interval;
    } else {
        JS_FreeValue(W->ctx, tm->fn);
        tm->active = 0;
    }
    r = JS_Call(W->ctx, fn, JS_UNDEFINED, 0, 0);
    if (JS_IsException(r)) {
        JSValue ex = JS_GetException(W->ctx);
        wk_worker_uncaught(j->wi, ex);
        JS_FreeValue(W->ctx, ex);
    }
    JS_FreeValue(W->ctx, r);
    JS_FreeValue(W->ctx, fn);
}
static int wk_task_actionable(struct wk_task *t, int *drop)
{
    struct wk_worker *W;
    *drop = 0;
    switch (t->kind) {
    case WK_TASK_INIT:
        W = &g_wk.workers[t->worker];
        if (W->state >= 2)
            *drop = 1;
        return 1;
    case WK_TASK_TO_WORKER:
        W = &g_wk.workers[t->worker];
        if (W->state >= 2) {
            *drop = 1;
            return 1;
        }
        if (W->state == 0 || !W->ctx)
            return 0;
        {
            JSValue glob = JS_GetGlobalObject(W->ctx);
            int has = wk_has_listeners(W->ctx, glob,
                                       "message");
            JS_FreeValue(W->ctx, glob);
            return has;
        }
    case WK_TASK_TO_OWNER:
    case WK_TASK_ERR_OWNER:
        if (t->client < 0 || !g_wk.clients[t->client].used ||
            !g_wk.clients[t->client].ctx) {
            *drop = 1;
            return 1;
        }
        if (g_wk.clients[t->client].kind == 1) {
            int pwi = g_wk.clients[t->client].worker;
            if (g_wk.workers[pwi].state >= 2) {
                *drop = 1;
                return 1;
            }
            if (g_wk.workers[pwi].state == 0)
                return 0;
        }
        return 1;
    case WK_TASK_TO_PORT: {
        struct wk_port *P;
        if (t->port < 0 || !g_wk.ports[t->port].used) {
            *drop = 1;
            return 1;
        }
        P = &g_wk.ports[t->port];
        if (P->closed) {
            *drop = 1;
            return 1;
        }
        if (!P->started)
            return 0;
        if (P->client < 0 || !g_wk.clients[P->client].used ||
            !g_wk.clients[P->client].ctx) {
            *drop = 1;
            return 1;
        }
        if (g_wk.clients[P->client].kind == 1) {
            int pwi = g_wk.clients[P->client].worker;
            if (g_wk.workers[pwi].state >= 2) {
                *drop = 1;
                return 1;
            }
            if (g_wk.workers[pwi].state == 0)
                return 0;
        }
        return 1;
    }
    case WK_TASK_CONNECT:
        W = &g_wk.workers[t->worker];
        if (W->state >= 2) {
            *drop = 1;
            return 1;
        }
        return W->state == 1;
    }
    *drop = 1;
    return 1;
}
static void wk_run_task(struct wk_task *t)
{
    struct wk_deliver d;
    d.task = t;
    switch (t->kind) {
    case WK_TASK_INIT: {
        struct wk_worker *W = &g_wk.workers[t->worker];
        if (!W->ctx && wk_worker_create_realm(t->worker) != 0) {
            W->state = 3;
            wk_enqueue_error(t->worker, W->owner_client,
                             "worker realm failed", W->url, 0);
            return;
        }
        wk_run_in_worker(t->worker, wk_init_body, &d);
        return;
    }
    case WK_TASK_TO_WORKER:
        wk_run_in_worker(t->worker, wk_deliver_to_worker_body,
                         &d);
        return;
    case WK_TASK_CONNECT:
        wk_run_in_worker(t->worker, wk_deliver_connect_body,
                         &d);
        return;
    case WK_TASK_TO_OWNER:
        if (g_wk.clients[t->client].kind == 1)
            wk_run_in_worker(g_wk.clients[t->client].worker,
                             wk_deliver_to_owner_body, &d);
        else
            js_burst_call(wk_deliver_to_owner_body, &d);
        return;
    case WK_TASK_ERR_OWNER:
        if (g_wk.clients[t->client].kind == 1)
            wk_run_in_worker(g_wk.clients[t->client].worker,
                             wk_deliver_error_body, &d);
        else
            js_burst_call(wk_deliver_error_body, &d);
        return;
    case WK_TASK_TO_PORT: {
        int client = g_wk.ports[t->port].client;
        if (g_wk.clients[client].kind == 1)
            wk_run_in_worker(g_wk.clients[client].worker,
                             wk_deliver_to_port_body, &d);
        else
            js_burst_call(wk_deliver_to_port_body, &d);
        return;
    }
    }
}
void worker_tick(void)
{
    int iter;
    u64 start = js_host_millis();
    wk_cleanup();
    for (iter = 0; iter < 128; iter++) {
        int i, best = -1, drop = 0;
        /* due worker timers first */
        {
            int ran = 0;
            for (i = 0; i < WK_MAX_WORKERS && !ran; i++) {
                struct wk_worker *W = &g_wk.workers[i];
                int k;
                if (!W->used || W->state != 1 || !W->ctx)
                    continue;
                for (k = 0; k < WK_MAX_TIMERS; k++)
                    if (W->timers[k].active &&
                        W->timers[k].due <= js_host_millis()) {
                        struct wk_timer_job job;
                        job.wi = i;
                        job.timer = k;
                        wk_run_in_worker(i, wk_timer_body,
                                         &job);
                        ran = 1;
                        break;
                    }
            }
            if (ran) {
                wk_cleanup();
                if (js_host_millis() - start > 1000)
                    break;
                continue;
            }
        }
        for (i = 0; i < WK_MAX_TASKS; i++) {
            int dr = 0;
            if (!g_wk.tasks[i].used)
                continue;
            if (!wk_task_actionable(&g_wk.tasks[i], &dr))
                continue;
            if (best < 0 ||
                g_wk.tasks[i].seq < g_wk.tasks[best].seq) {
                best = i;
                drop = dr;
            }
        }
        if (best < 0)
            break;
        {
            struct wk_task copy = g_wk.tasks[best];
            memset(&g_wk.tasks[best], 0,
                   sizeof g_wk.tasks[best]);
            if (!drop)
                wk_run_task(&copy);
            wk_task_free(&copy);
        }
        wk_cleanup();
        if (js_host_millis() - start > 1000)
            break;
    }
}
void worker_end_page(void)
{
    int i;
    for (i = 0; i < WK_MAX_TASKS; i++)
        if (g_wk.tasks[i].used)
            wk_task_free(&g_wk.tasks[i]);
    for (i = 0; i < WK_MAX_WORKERS; i++)
        if (g_wk.workers[i].used) {
            g_wk.workers[i].state = 3;
            wk_free_realm(i);
        }
    /* page-side object dups */
    if (g_wk.page_client >= 0 &&
        g_wk.clients[g_wk.page_client].ctx) {
        JSContext *ctx = g_wk.clients[g_wk.page_client].ctx;
        for (i = 0; i < WK_MAX_WORKERS; i++)
            if (g_wk.workers[i].owner_obj_filled &&
                g_wk.workers[i].owner_client ==
                    g_wk.page_client) {
                JS_FreeValue(ctx, g_wk.workers[i].owner_obj);
                g_wk.workers[i].owner_obj_filled = 0;
            }
        for (i = 0; i < WK_MAX_PORTS; i++)
            if (g_wk.ports[i].used &&
                g_wk.ports[i].client == g_wk.page_client) {
                if (g_wk.ports[i].obj_filled)
                    JS_FreeValue(ctx, g_wk.ports[i].obj);
                if (g_wk.ports[i].owner_obj_filled)
                    JS_FreeValue(ctx,
                                 g_wk.ports[i].owner_obj);
            }
    }
    for (i = 0; i < WK_MAX_BLOBURL; i++)
        if (g_wk.bloburls[i].used) {
            free(g_wk.bloburls[i].data);
            g_wk.bloburls[i].data = 0;
            g_wk.bloburls[i].used = 0;
        }
    /* SAB blocks: JS objects in dying realms hold refs;
       their finalizers search this table by block pointer
       and free at zero. Clear the registry so a new page
       starts clean; orphaned blocks free via finalizer. */
    memset(g_wk.sabs, 0, sizeof g_wk.sabs);
    memset(g_wk.workers, 0, sizeof g_wk.workers);
    memset(g_wk.clients, 0, sizeof g_wk.clients);
    memset(g_wk.ports, 0, sizeof g_wk.ports);
    memset(g_wk.tasks, 0, sizeof g_wk.tasks);
    memset(g_wk.bloburls, 0, sizeof g_wk.bloburls);
    g_wk.page_client = -1;
}
void worker_install(JSContext *ctx, JSRuntime *rt,
                    JSValue glob, const char *page_url)
{
    char origin[320];
    int client;
    wk_origin_of(page_url, origin, sizeof origin);
    client = wk_client_alloc(0, ctx, rt, -1, page_url, origin);
    g_wk.page_client = client;
    wk_marker("install ", page_url);
    wk_install_common(ctx, rt, glob, 0);
}
