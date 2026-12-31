/* device.c - DEVICE-S1: device API subset.
 *
 * Compiled in the BUILD_UI float group (QuickJS cluster).
 *
 * Scope (stated, honest boundaries):
 *  - Geolocation: getCurrentPosition / watchPosition /
 *    clearWatch.  There is no GNSS on this guest; the fix
 *    is a SIMULATED constant (the map coverage centre,
 *    Wuxi Xinwu 31.4970,120.3780) with stated accuracy.
 *    Permission state is 'granted' (simulated), and the
 *    API is gated to secure contexts (https or
 *    localhost/127.0.0.1) like the real thing: elsewhere
 *    the error callback gets PERMISSION_DENIED.
 *    options.timeout==0 yields TIMEOUT (no cached fix is
 *    ever served); maximumAge is accepted and ignored
 *    (stated); enableHighAccuracy only tightens the
 *    stated accuracy number.  Real GNSS belongs to the
 *    real-device line.
 *  - Battery Status: navigator.getBattery() reads the
 *    POWER-S1 software battery model in ui.c (level /
 *    charging live, levelchange/chargingchange fired
 *    from the tick when the integer percent or the
 *    charging flag flips).  chargingTime/dischargingTime
 *    are computed from the model's stated rates.
 *  - Vibration: navigator.vibrate records the pattern
 *    (serial marker) and returns true; there is no motor
 *    on this guest - real haptics belong to the
 *    real-device line.  No user-activation gate (stated).
 *  - DeviceOrientation / DeviceMotion: window events
 *    with a SIMULATED deterministic posture (slow alpha
 *    rotation, small beta/gamma sway, gravity on +z),
 *    fired at 2 Hz while a listener is registered.
 *    requestPermission() resolves 'granted' (simulated).
 *  - Screen Orientation: screen.orientation type/angle
 *    state with lock()/unlock() and change events.  The
 *    framebuffer itself stays portrait (stated): lock
 *    records the requested orientation state only.
 *  - Wake Lock: navigator.wakeLock.request('screen')
 *    sentinel with release(); the guest never sleeps
 *    anyway (stated), the sentinel is bookkeeping.
 *  - Network Information: navigator.connection over the
 *    NET-S1 online state (effectiveType/downlink/rtt are
 *    stated constants while online, zeroed offline;
 *    change + window online/offline fire on flips).
 *    navigator.onLine itself already existed (JS-S4).
 *  - Permissions: navigator.permissions.query() answers
 *    the honest state per name (granted for the
 *    simulated sensors/storage, denied for hardware we
 *    do not have, prompt where a real prompt would be
 *    needed); unknown names reject TypeError.
 *
 * Async delivery (geo fixes, watch updates, sensor
 * events, battery/online changes) is pumped from
 * js_tick via js_burst_call, same burst discipline as
 * timers/XR.  All per-page state lives in g_dev, which
 * joins the TAB-S2 live-page blob via device_live_table.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "quickjs.h"

typedef unsigned long long u64;
extern u64 js_host_millis(void);
extern u64 js_host_epoch_ms(void);
extern void js_host_marker(const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);
extern int js_host_online(void);
/* ui.c POWER-S1 model: milli-percent (100000 = 100%)
 * and the simulated-charging flag. */
extern void js_host_battery(int *mpct, int *chg);
/* NOTIF-S1: per-origin notification permission store
   (ui.c); 0 default 1 granted 2 denied */
extern int notif_host_permission(const char *origin);
/* CLIP-S1: clipboard-read per-origin store (ui.c) */
extern int clip_host_read_perm(const char *origin);
extern int speech_host_mic_perm(const char *origin);
extern int record_host_cam_perm(const char *origin);
extern int midi_host_sysex_perm(const char *origin);

#define DEV_MAX_WATCH 8
#define DEV_MAX_PEND 8
#define DEV_MAX_LISTEN 24
#define DEV_MAX_SENTINEL 4

/* simulated fix: map coverage centre (stated) */
#define DEV_GEO_LAT 31.4970
#define DEV_GEO_LON 120.3780

struct dev_watch {
    int id;
    JSValue ok, err;
    u64 last_fire;
    int high;
    int blocked; /* PERMPOL-S1 policy gate */
};
struct dev_pend {
    int active;
    JSValue ok, err;
    u64 due;
    int code; /* 0 = fix, else GeolocationPositionError */
    int high;
};
struct dev_listener {
    char type[28];
    JSValue fn;
    int scope; /* 0 window 1 battery 2 connection
                  3 orientation */
};
struct dev_sentinel {
    int used;
    int released;
    JSValue val;
    JSValue onrelease;
    int nlisten;
    JSValue lfn[4];
};
struct dev_state {
    JSContext *ctx;
    int secure; /* https or localhost page */
    char origin[320]; /* NOTIF-S1 permission lookup */
    int watch_seq;
    struct dev_watch watch[DEV_MAX_WATCH];
    struct dev_pend pend[DEV_MAX_PEND];
    struct dev_listener listen[DEV_MAX_LISTEN];
    int nlisten;
    JSValue battery;    /* singleton or UNDEFINED */
    JSValue connection; /* singleton or UNDEFINED */
    JSValue orient;     /* screen.orientation singleton */
    JSValue glob;       /* window object (on* handlers) */
    char orient_type[24];
    int orient_angle;
    struct dev_sentinel sentinel[DEV_MAX_SENTINEL];
    int last_mpct; /* -1 until first tick sample */
    int last_chg;
    int last_online; /* -1 until first tick sample */
    u64 last_sensor; /* host ms of last sensor dispatch */
    /* events queued from inside JS execution (lock/
     * unlock/release) - dispatching via js_burst_call
     * reentrantly from a JS callback crashes the guest
     * (EXC SYNC, DEVICE-S1 first run); the tick flushes */
    struct { char type[28]; int scope; int sentinel; }
        evq[8];
    int nevq;
    u64 vib_until;   /* host ms the pattern would end */
};
static struct dev_state g_dev;
static JSClassID dev_sentinel_id;

static void dev_marker(const char *what, long a, long b)
{
    char buf[96];
    snprintf(buf, sizeof buf, "DEVICE %s %ld %ld", what,
             a, b);
    js_host_marker(buf);
}

/* ---------- small helpers ---------- */
static JSValue dev_dom_error(JSContext *ctx,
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
static JSValue dev_promise(JSContext *ctx, JSValue val,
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
static JSValue dev_reject_dom(JSContext *ctx,
                              const char *name,
                              const char *msg)
{
    return dev_promise(ctx, dev_dom_error(ctx, name, msg),
                       1);
}
static void dev_set_num(JSContext *ctx, JSValue o,
                        const char *k, double v)
{
    JS_SetPropertyStr(ctx, o, k, JS_NewFloat64(ctx, v));
}
static void dev_set_int(JSContext *ctx, JSValue o,
                        const char *k, int v)
{
    JS_SetPropertyStr(ctx, o, k, JS_NewInt32(ctx, v));
}
static void dev_set_str(JSContext *ctx, JSValue o,
                        const char *k, const char *v)
{
    JS_SetPropertyStr(ctx, o, k, JS_NewString(ctx, v));
}
static void dev_set_bool(JSContext *ctx, JSValue o,
                         const char *k, int v)
{
    JS_SetPropertyStr(ctx, o, k, JS_NewBool(ctx, v));
}
static void dev_set_null(JSContext *ctx, JSValue o,
                         const char *k)
{
    JS_SetPropertyStr(ctx, o, k, JS_NULL);
}
/* add/removeEventListener over a (type,fn) registry;
 * returns 1 when handled.  Shared by window, battery,
 * connection, orientation, permission status (the last
 * three keep no registry - change never fires for them
 * in this subset, stated - but accept registration). */
static int dev_listen_add(JSContext *ctx, int argc,
                          JSValueConst *argv, int scope)
{
    const char *t;
    int i;
    if (argc < 2 || !JS_IsFunction(ctx, argv[1]))
        return 0;
    t = JS_ToCString(ctx, argv[0]);
    if (!t)
        return 0;
    for (i = 0; i < g_dev.nlisten; i++)
        if (g_dev.listen[i].scope == scope &&
            !strcmp(g_dev.listen[i].type, t) &&
            JS_VALUE_GET_PTR(g_dev.listen[i].fn) ==
                JS_VALUE_GET_PTR(argv[1])) {
            JS_FreeCString(ctx, t);
            return 1; /* duplicate: spec no-op */
        }
    if (g_dev.nlisten < DEV_MAX_LISTEN) {
        struct dev_listener *l =
            &g_dev.listen[g_dev.nlisten++];
        snprintf(l->type, sizeof l->type, "%s", t);
        l->fn = JS_DupValue(ctx, argv[1]);
        l->scope = scope;
    }
    JS_FreeCString(ctx, t);
    return 1;
}
static int dev_listen_remove(JSContext *ctx, int argc,
                             JSValueConst *argv, int scope)
{
    const char *t;
    int i;
    if (argc < 2)
        return 0;
    t = JS_ToCString(ctx, argv[0]);
    if (!t)
        return 0;
    for (i = 0; i < g_dev.nlisten; i++)
        if (g_dev.listen[i].scope == scope &&
            !strcmp(g_dev.listen[i].type, t) &&
            JS_VALUE_GET_PTR(g_dev.listen[i].fn) ==
                JS_VALUE_GET_PTR(argv[1])) {
            JS_FreeValue(ctx, g_dev.listen[i].fn);
            g_dev.nlisten--;
            g_dev.listen[i] =
                g_dev.listen[g_dev.nlisten];
            break;
        }
    JS_FreeCString(ctx, t);
    return 1;
}
static JSValue dev_noop_listener(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    return JS_UNDEFINED;
}

#define DEV_LISTEN_WRAP(name, scope, add) \
static JSValue name(JSContext *ctx, \
                    JSValueConst this_val, int argc, \
                    JSValueConst *argv) \
{ \
    (void)this_val; \
    if (add) dev_listen_add(ctx, argc, argv, scope); \
    else dev_listen_remove(ctx, argc, argv, scope); \
    return JS_UNDEFINED; \
}
DEV_LISTEN_WRAP(dev_batt_add, 1, 1)
DEV_LISTEN_WRAP(dev_batt_remove, 1, 0)
DEV_LISTEN_WRAP(dev_conn_add, 2, 1)
DEV_LISTEN_WRAP(dev_conn_remove, 2, 0)
DEV_LISTEN_WRAP(dev_orient_add, 3, 1)
DEV_LISTEN_WRAP(dev_orient_remove, 3, 0)

/* ---------- event dispatch (burst body) ---------- */
enum dev_job_kind {
    JOB_GEO_OK, JOB_GEO_ERR, JOB_ORIENT, JOB_MOTION,
    JOB_EVENT /* plain {type} event to a listener */
};
struct dev_job {
    int kind;
    JSValue fn;
    JSValue this_val;
    char type[28];
    int code;
    int high;
    double v[6]; /* orient: alpha beta gamma;
                    motion: ax ay az */
};
#define DEV_MAX_JOBS 40
struct dev_dispatch {
    int n;
    struct dev_job jobs[DEV_MAX_JOBS];
};
static JSValue dev_make_position(JSContext *ctx, int high)
{
    JSValue pos = JS_NewObject(ctx);
    JSValue c = JS_NewObject(ctx);
    dev_set_num(ctx, c, "latitude", DEV_GEO_LAT);
    dev_set_num(ctx, c, "longitude", DEV_GEO_LON);
    dev_set_null(ctx, c, "altitude");
    dev_set_num(ctx, c, "accuracy", high ? 5.0 : 25.0);
    dev_set_null(ctx, c, "altitudeAccuracy");
    dev_set_null(ctx, c, "heading");
    dev_set_null(ctx, c, "speed");
    JS_SetPropertyStr(ctx, pos, "coords", c);
    dev_set_num(ctx, pos, "timestamp",
                (double)js_host_epoch_ms());
    return pos;
}
static JSValue dev_make_geo_error(JSContext *ctx, int code)
{
    JSValue e = JS_NewObject(ctx);
    const char *msg = code == 1
        ? "User denied Geolocation (insecure context)"
        : code == 3 ? "Timeout expired"
                    : "Position unavailable";
    dev_set_int(ctx, e, "code", code);
    dev_set_str(ctx, e, "message", msg);
    dev_set_int(ctx, e, "PERMISSION_DENIED", 1);
    dev_set_int(ctx, e, "POSITION_UNAVAILABLE", 2);
    dev_set_int(ctx, e, "TIMEOUT", 3);
    return e;
}
static void dev_dispatch_body(void *arg)
{
    struct dev_dispatch *d = (struct dev_dispatch *)arg;
    JSContext *ctx = g_dev.ctx;
    int i;
    if (!ctx)
        return;
    for (i = 0; i < d->n; i++) {
        struct dev_job *j = &d->jobs[i];
        JSValue ev, r;
        if (JS_IsUndefined(j->fn))
            continue;
        switch (j->kind) {
        case JOB_GEO_OK:
            ev = dev_make_position(ctx, j->high);
            break;
        case JOB_GEO_ERR:
            ev = dev_make_geo_error(ctx, j->code);
            break;
        case JOB_ORIENT:
            ev = JS_NewObject(ctx);
            dev_set_str(ctx, ev, "type",
                        "deviceorientation");
            dev_set_num(ctx, ev, "alpha", j->v[0]);
            dev_set_num(ctx, ev, "beta", j->v[1]);
            dev_set_num(ctx, ev, "gamma", j->v[2]);
            dev_set_bool(ctx, ev, "absolute", 0);
            break;
        case JOB_MOTION: {
            JSValue acc = JS_NewObject(ctx);
            JSValue accg = JS_NewObject(ctx);
            JSValue rot = JS_NewObject(ctx);
            ev = JS_NewObject(ctx);
            dev_set_str(ctx, ev, "type", "devicemotion");
            dev_set_num(ctx, acc, "x", j->v[0]);
            dev_set_num(ctx, acc, "y", j->v[1]);
            dev_set_num(ctx, acc, "z", j->v[2]);
            dev_set_num(ctx, accg, "x", j->v[0]);
            dev_set_num(ctx, accg, "y", j->v[1]);
            dev_set_num(ctx, accg, "z", j->v[2] + 9.81);
            dev_set_num(ctx, rot, "alpha", j->v[3]);
            dev_set_num(ctx, rot, "beta", j->v[4]);
            dev_set_num(ctx, rot, "gamma", j->v[5]);
            JS_SetPropertyStr(ctx, ev, "acceleration",
                              acc);
            JS_SetPropertyStr(
                ctx, ev, "accelerationIncludingGravity",
                accg);
            JS_SetPropertyStr(ctx, ev, "rotationRate",
                              rot);
            dev_set_num(ctx, ev, "interval", 500.0);
            break;
        }
        default:
            ev = JS_NewObject(ctx);
            dev_set_str(ctx, ev, "type", j->type);
            break;
        }
        r = JS_Call(ctx, j->fn, j->this_val, 1, &ev);
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, ev);
        JS_FreeValue(ctx, j->fn);
        if (!JS_IsUndefined(j->this_val))
            JS_FreeValue(ctx, j->this_val);
    }
}
static void dev_job_push(struct dev_dispatch *d, int kind,
                         JSValue fn, JSValue this_val,
                         const char *type)
{
    struct dev_job *j;
    if (d->n >= DEV_MAX_JOBS || JS_IsUndefined(fn))
        return;
    j = &d->jobs[d->n++];
    memset(j, 0, sizeof *j);
    j->kind = kind;
    j->fn = JS_DupValue(g_dev.ctx, fn);
    j->this_val = JS_IsUndefined(this_val)
        ? JS_UNDEFINED
        : JS_DupValue(g_dev.ctx, this_val);
    if (type)
        snprintf(j->type, sizeof j->type, "%s", type);
}
/* queue a plain event to every registry listener of a
 * type, plus an on<type> handler property if present on
 * the given holder object (battery/connection/orient). */
static void dev_queue_event(struct dev_dispatch *d,
                            const char *type,
                            JSValue holder, int scope)
{
    int i;
    for (i = 0; i < g_dev.nlisten; i++)
        if (g_dev.listen[i].scope == scope &&
            !strcmp(g_dev.listen[i].type, type))
            dev_job_push(d, JOB_EVENT,
                         g_dev.listen[i].fn, holder, type);
    if (!JS_IsUndefined(holder)) {
        char on[36];
        JSValue fn;
        snprintf(on, sizeof on, "on%s", type);
        fn = JS_GetPropertyStr(g_dev.ctx, holder, on);
        if (JS_IsFunction(g_dev.ctx, fn))
            dev_job_push(d, JOB_EVENT, fn, holder, type);
        JS_FreeValue(g_dev.ctx, fn);
    }
}

static void dev_queue_pending(const char *type, int scope,
                              int sentinel)
{
    if (g_dev.nevq >= 8)
        return;
    snprintf(g_dev.evq[g_dev.nevq].type, 28, "%s", type);
    g_dev.evq[g_dev.nevq].scope = scope;
    g_dev.evq[g_dev.nevq].sentinel = sentinel;
    g_dev.nevq++;
}

/* ---------- Geolocation ---------- */
static int dev_geo_options(JSContext *ctx, int argc,
                           JSValueConst *argv, int *high,
                           double *timeout)
{
    *high = 0;
    *timeout = -1;
    if (argc >= 3 && JS_IsObject(argv[2])) {
        JSValue v;
        v = JS_GetPropertyStr(ctx, argv[2],
                              "enableHighAccuracy");
        *high = JS_ToBool(ctx, v);
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[2], "timeout");
        if (!JS_IsUndefined(v))
            JS_ToFloat64(ctx, timeout, v);
        JS_FreeValue(ctx, v);
    }
    return 0;
}
extern int pp_allows(const char *feature); /* PERMPOL-S1 */
static JSValue dev_geo_get(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    int high, i;
    double timeout;
    (void)this_val;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_ThrowTypeError(
            ctx, "getCurrentPosition: success callback "
                 "required");
    dev_geo_options(ctx, argc, argv, &high, &timeout);
    for (i = 0; i < DEV_MAX_PEND; i++) {
        struct dev_pend *p = &g_dev.pend[i];
        if (p->active)
            continue;
        p->active = 1;
        p->ok = JS_DupValue(ctx, argv[0]);
        p->err = (argc >= 2 &&
                  JS_IsFunction(ctx, argv[1]))
            ? JS_DupValue(ctx, argv[1]) : JS_UNDEFINED;
        p->due = js_host_millis() + 50;
        p->high = high;
        p->code = !g_dev.secure ? 1
                  : !pp_allows("geolocation") ? 1
                  : timeout == 0 ? 3 : 0;
        dev_marker("geo-get", p->code, high);
        return JS_UNDEFINED;
    }
    return JS_ThrowTypeError(ctx,
                             "too many pending fixes");
}
static JSValue dev_geo_watch(JSContext *ctx,
                             JSValueConst this_val,
                             int argc,
                             JSValueConst *argv)
{
    int high, i;
    double timeout;
    (void)this_val;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_ThrowTypeError(
            ctx, "watchPosition: success callback "
                 "required");
    dev_geo_options(ctx, argc, argv, &high, &timeout);
    for (i = 0; i < DEV_MAX_WATCH; i++) {
        struct dev_watch *w = &g_dev.watch[i];
        if (w->id)
            continue;
        w->id = ++g_dev.watch_seq;
        w->ok = JS_DupValue(ctx, argv[0]);
        w->err = (argc >= 2 &&
                  JS_IsFunction(ctx, argv[1]))
            ? JS_DupValue(ctx, argv[1]) : JS_UNDEFINED;
        w->last_fire = 0;
        w->high = high;
        w->blocked = !pp_allows("geolocation");
        dev_marker("geo-watch", w->id, high);
        return JS_NewInt32(ctx, w->id);
    }
    return JS_ThrowTypeError(ctx, "too many watches");
}
static JSValue dev_geo_clear(JSContext *ctx,
                             JSValueConst this_val,
                             int argc,
                             JSValueConst *argv)
{
    int id = 0, i;
    (void)this_val;
    if (argc >= 1)
        JS_ToInt32(ctx, &id, argv[0]);
    for (i = 0; i < DEV_MAX_WATCH; i++) {
        struct dev_watch *w = &g_dev.watch[i];
        if (w->id && w->id == id) {
            JS_FreeValue(ctx, w->ok);
            if (!JS_IsUndefined(w->err))
                JS_FreeValue(ctx, w->err);
            w->id = 0;
            dev_marker("geo-clear", id, 0);
            break;
        }
    }
    return JS_UNDEFINED;
}

/* ---------- Battery ---------- */
static void dev_battery_refresh(JSContext *ctx)
{
    int mpct, chg;
    double level;
    if (JS_IsUndefined(g_dev.battery))
        return;
    js_host_battery(&mpct, &chg);
    level = mpct / 100000.0;
    if (level < 0) level = 0;
    if (level > 1) level = 1;
    dev_set_num(ctx, g_dev.battery, "level", level);
    dev_set_bool(ctx, g_dev.battery, "charging", chg);
    /* POWER-S1 rates: charge 6%/min, active drain
     * 1.5%/min - stated model constants. */
    if (chg) {
        dev_set_num(ctx, g_dev.battery, "chargingTime",
                    (1.0 - level) * 1000.0);
        dev_set_num(ctx, g_dev.battery,
                    "dischargingTime", 1.0 / 0.0);
    } else {
        dev_set_num(ctx, g_dev.battery, "chargingTime",
                    1.0 / 0.0);
        dev_set_num(ctx, g_dev.battery,
                    "dischargingTime", level * 4000.0);
    }
}
static JSValue dev_get_battery(JSContext *ctx,
                               JSValueConst this_val,
                               int argc,
                               JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    if (!pp_allows("battery"))
        return dev_reject_dom(
            ctx, "NotAllowedError",
            "battery blocked by Permissions Policy");
    if (JS_IsUndefined(g_dev.battery)) {
        JSValue b = JS_NewObject(ctx);
        JS_SetPropertyStr(
            ctx, b, "addEventListener",
            JS_NewCFunction(ctx,
                            dev_batt_add, "addEventListener", 2));
        JS_SetPropertyStr(
            ctx, b, "removeEventListener",
            JS_NewCFunction(
                ctx,
                dev_batt_remove,
                "removeEventListener", 2));
        dev_set_null(ctx, b, "onlevelchange");
        dev_set_null(ctx, b, "onchargingchange");
        dev_set_null(ctx, b, "onchargingtimechange");
        dev_set_null(ctx, b, "ondischargingtimechange");
        g_dev.battery = b;
        dev_battery_refresh(ctx);
        dev_marker("battery", 0, 0);
    }
    return dev_promise(ctx,
                       JS_DupValue(ctx, g_dev.battery), 0);
}

/* ---------- Vibration ---------- */
static JSValue dev_vibrate(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    long total = 0;
    int n = 0;
    (void)this_val;
    if (argc < 1)
        return JS_NewBool(ctx, 0);
    if (JS_IsArray(ctx, argv[0])) {
        JSValue lv = JS_GetPropertyStr(ctx, argv[0],
                                       "length");
        int len = 0, i;
        JS_ToInt32(ctx, &len, lv);
        JS_FreeValue(ctx, lv);
        if (len > 32)
            return JS_NewBool(ctx, 0);
        for (i = 0; i < len; i++) {
            JSValue v = JS_GetPropertyUint32(ctx, argv[0],
                                             (uint32_t)i);
            double d = 0;
            JS_ToFloat64(ctx, &d, v);
            JS_FreeValue(ctx, v);
            if (d < 0 || d > 10000)
                return JS_NewBool(ctx, 0);
            total += (long)d;
            n++;
        }
    } else {
        double d = 0;
        if (JS_ToFloat64(ctx, &d, argv[0]) < 0 ||
            d < 0 || d > 10000)
            return JS_NewBool(ctx, 0);
        total = (long)d;
        n = 1;
    }
    g_dev.vib_until = total
        ? js_host_millis() + (u64)total : 0;
    dev_marker(total ? "vibrate" : "vibrate-cancel",
               total, n);
    return JS_NewBool(ctx, 1);
}

/* ---------- Screen Orientation ---------- */
static const struct { const char *type; int angle; }
dev_orient_types[] = {
    { "portrait-primary", 0 },
    { "portrait-secondary", 180 },
    { "landscape-primary", 90 },
    { "landscape-secondary", 270 },
    { "portrait", 0 },
    { "landscape", 90 },
    { "natural", 0 },
    { "any", 0 },
};
static void dev_orient_apply(JSContext *ctx,
                             const char *type, int angle)
{
    snprintf(g_dev.orient_type, sizeof g_dev.orient_type,
             "%s", type);
    g_dev.orient_angle = angle;
    if (!JS_IsUndefined(g_dev.orient)) {
        dev_set_str(ctx, g_dev.orient, "type", type);
        dev_set_int(ctx, g_dev.orient, "angle", angle);
    }
    dev_marker("orient", angle, 0);
}
static JSValue dev_orient_lock(JSContext *ctx,
                               JSValueConst this_val,
                               int argc,
                               JSValueConst *argv)
{
    const char *t;
    size_t i;
    (void)this_val;
    if (argc < 1)
        return dev_reject_dom(ctx, "TypeError",
                              "lock type required");
    t = JS_ToCString(ctx, argv[0]);
    if (!t)
        return dev_reject_dom(ctx, "TypeError",
                              "lock type required");
    for (i = 0; i < sizeof dev_orient_types /
                        sizeof dev_orient_types[0]; i++)
        if (!strcmp(t, dev_orient_types[i].type)) {
            const char *canon =
                !strcmp(t, "portrait") ||
                !strcmp(t, "natural") ||
                !strcmp(t, "any")
                    ? "portrait-primary"
                : !strcmp(t, "landscape")
                    ? "landscape-primary" : t;
            dev_orient_apply(ctx, canon,
                             dev_orient_types[i].angle);
            JS_FreeCString(ctx, t);
            dev_queue_pending("change", 3, -1);
            return dev_promise(ctx, JS_UNDEFINED, 0);
        }
    JS_FreeCString(ctx, t);
    return dev_reject_dom(ctx, "TypeError",
                          "invalid orientation lock type");
}
static JSValue dev_orient_unlock(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    dev_orient_apply(ctx, "portrait-primary", 0);
    dev_queue_pending("change", 3, -1);
    return JS_UNDEFINED;
}

/* ---------- Wake Lock ---------- */
static void dev_sentinel_finalizer(JSRuntime *rt,
                                   JSValue val)
{
    struct dev_sentinel *s = (struct dev_sentinel *)
        JS_GetOpaque(val, dev_sentinel_id);
    (void)rt;
    if (s) {
        /* the registry slot is recycled by release() /
         * end_page; a GC'd sentinel just frees its slot
         * bookkeeping here (values already released). */
        s->used = 0;
        s->val = JS_UNDEFINED;
    }
}
static JSValue dev_sentinel_release(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    struct dev_sentinel *s = (struct dev_sentinel *)
        JS_GetOpaque(this_val, dev_sentinel_id);
    (void)argc; (void)argv;
    if (s && !s->released) {
        s->released = 1;
        dev_set_bool(ctx, this_val, "released", 1);
        dev_queue_pending("release", -1,
                          (int)(s - g_dev.sentinel));
        dev_marker("wakelock-release", 0, 0);
    }
    return dev_promise(ctx, JS_UNDEFINED, 0);
}
static JSValue dev_sentinel_add(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    struct dev_sentinel *s = (struct dev_sentinel *)
        JS_GetOpaque(this_val, dev_sentinel_id);
    const char *t;
    if (!s || argc < 2 ||
        !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    t = JS_ToCString(ctx, argv[0]);
    if (t && !strcmp(t, "release") &&
        s->nlisten < 4)
        s->lfn[s->nlisten++] =
            JS_DupValue(ctx, argv[1]);
    if (t)
        JS_FreeCString(ctx, t);
    return JS_UNDEFINED;
}
static JSValue dev_sentinel_onrel_get(JSContext *ctx,
                                      JSValueConst this_val)
{
    struct dev_sentinel *s = (struct dev_sentinel *)
        JS_GetOpaque(this_val, dev_sentinel_id);
    if (!s || JS_IsUndefined(s->onrelease))
        return JS_NULL;
    return JS_DupValue(ctx, s->onrelease);
}
static JSValue dev_sentinel_onrel_set(JSContext *ctx,
                                      JSValueConst this_val,
                                      JSValueConst v)
{
    struct dev_sentinel *s = (struct dev_sentinel *)
        JS_GetOpaque(this_val, dev_sentinel_id);
    if (s) {
        if (!JS_IsUndefined(s->onrelease))
            JS_FreeValue(ctx, s->onrelease);
        s->onrelease = JS_IsFunction(ctx, v)
            ? JS_DupValue(ctx, v) : JS_UNDEFINED;
    }
    return JS_DupValue(ctx, v);
}
static JSValue dev_wakelock_request(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    const char *t = "screen";
    int i;
    (void)this_val;
    if (argc >= 1 && !JS_IsUndefined(argv[0])) {
        t = JS_ToCString(ctx, argv[0]);
        if (!t || strcmp(t, "screen")) {
            if (t)
                JS_FreeCString(ctx, t);
            return dev_reject_dom(
                ctx, "TypeError",
                "only 'screen' wake lock is supported");
        }
        JS_FreeCString(ctx, t);
    }
    if (!g_dev.secure)
        return dev_reject_dom(
            ctx, "NotAllowedError",
            "wake lock requires a secure context");
    if (!pp_allows("screen-wake-lock"))
        return dev_reject_dom(
            ctx, "NotAllowedError",
            "screen-wake-lock blocked by Permissions "
            "Policy");
    for (i = 0; i < DEV_MAX_SENTINEL; i++) {
        struct dev_sentinel *s = &g_dev.sentinel[i];
        JSValue v;
        if (s->used)
            continue;
        memset(s, 0, sizeof *s);
        s->used = 1;
        s->onrelease = JS_UNDEFINED;
        v = JS_NewObjectClass(ctx, dev_sentinel_id);
        JS_SetOpaque(v, s);
        dev_set_str(ctx, v, "type", "screen");
        dev_set_bool(ctx, v, "released", 0);
        s->val = JS_DupValue(ctx, v);
        dev_marker("wakelock", i, 0);
        return dev_promise(ctx, v, 0);
    }
    return dev_reject_dom(ctx, "NotAllowedError",
                          "too many wake lock sentinels");
}

/* ---------- Network Information ---------- */
static void dev_connection_refresh(JSContext *ctx)
{
    int on;
    if (JS_IsUndefined(g_dev.connection))
        return;
    on = js_host_online();
    dev_set_str(ctx, g_dev.connection, "effectiveType",
                on ? "4g" : "slow-2g");
    dev_set_num(ctx, g_dev.connection, "downlink",
                on ? 10.0 : 0.0);
    dev_set_int(ctx, g_dev.connection, "rtt",
                on ? 50 : 0);
    dev_set_bool(ctx, g_dev.connection, "saveData", 0);
    dev_set_str(ctx, g_dev.connection, "type",
                on ? "wifi" : "none");
}

/* ---------- Permissions ---------- */
static const struct { const char *name; const char *state; }
dev_perm_states[] = {
    { "geolocation", "granted" },       /* simulated fix */
    { "accelerometer", "granted" },     /* simulated */
    { "gyroscope", "granted" },         /* simulated */
    { "magnetometer", "granted" },      /* simulated */
    { "ambient-light-sensor", "granted" },
                                          /* SENSOR-S1 */
    { "persistent-storage", "granted" },
    { "screen-wake-lock", "granted" },
    { "clipboard-write", "granted" },
    { "clipboard-read", "prompt" },
    { "notifications", "prompt" },      /* NOTIF-S1: live
                                           state below */
    { "push", "denied" },               /* no push service */
    { "camera", "prompt" },             /* RECORD-S1:
                                           simulated
                                           camera, live
                                           below */
    { "microphone", "prompt" },         /* SPEECH-S1:
                                           simulated
                                           recognition,
                                           live below */
    { "midi", "prompt" },       /* MIDI-S1: virtual
                                   ports; sysex state
                                   live below */
    { "background-sync", "granted" }, /* BGSYNC-S1:
                                          secure-only,
                                          live below */
    { "periodic-background-sync", "granted" },
                                          /* BGSYNC-S1 */
    { "storage-access", "prompt" },
    { "window-management", "prompt" },
    { "local-fonts", "prompt" },
    { "usb", "prompt" },       /* WEBUSB-S1 picker */
    { "bluetooth", "prompt" }, /* WEBUSB-S1 picker */
    { "nfc", "prompt" },       /* WEBUSB-S1 picker */
    { "serial", "prompt" },    /* SERIAL-S1 picker */
    { "hid", "prompt" },       /* SERIAL-S1 picker */
};
static JSValue dev_perm_query(JSContext *ctx,
                              JSValueConst this_val,
                              int argc,
                              JSValueConst *argv)
{
    JSValue nv, st;
    const char *name;
    size_t i;
    (void)this_val;
    if (argc < 1 || !JS_IsObject(argv[0]))
        return dev_reject_dom(ctx, "TypeError",
                              "query descriptor required");
    nv = JS_GetPropertyStr(ctx, argv[0], "name");
    name = JS_ToCString(ctx, nv);
    JS_FreeValue(ctx, nv);
    if (!name)
        return dev_reject_dom(ctx, "TypeError",
                              "permission name required");
    for (i = 0; i < sizeof dev_perm_states /
                        sizeof dev_perm_states[0]; i++)
        if (!strcmp(name, dev_perm_states[i].name)) {
            const char *state = dev_perm_states[i].state;
            /* NOTIF-S1: notifications reflects the real
               per-origin store (insecure = denied) */
            if (!strcmp(name, "notifications")) {
                int np = g_dev.secure
                             ? notif_host_permission(
                                   g_dev.origin)
                             : 2;
                state = np == 1 ? "granted"
                        : np == 2 ? "denied"
                                  : "prompt";
            }
            /* CLIP-S1: clipboard-read reflects the real
               per-origin store; clipboard-write is
               granted in a secure context, denied
               outside one */
            if (!strcmp(name, "clipboard-read")) {
                int cp = g_dev.secure
                             ? clip_host_read_perm(
                                   g_dev.origin)
                             : 2;
                state = cp == 1 ? "granted"
                        : cp == 2 ? "denied"
                                  : "prompt";
            }
            if (!strcmp(name, "clipboard-write"))
                state = g_dev.secure ? "granted"
                                     : "denied";
            /* RECORD-S1: camera reflects the real
               per-origin store (simulated camera;
               insecure = denied) */
            if (!strcmp(name, "camera")) {
                int cp2 = g_dev.secure
                              ? record_host_cam_perm(
                                    g_dev.origin)
                              : 2;
                state = cp2 == 1 ? "granted"
                        : cp2 == 2 ? "denied"
                                   : "prompt";
            }
            /* SPEECH-S1: microphone reflects the real
               per-origin store (simulated recognition;
               insecure = denied) */
            if (!strcmp(name, "microphone")) {
                int mp = g_dev.secure
                             ? speech_host_mic_perm(
                                   g_dev.origin)
                             : 2;
                state = mp == 1 ? "granted"
                        : mp == 2 ? "denied"
                                  : "prompt";
            }
            /* MIDI-S1: plain midi access is granted in
               a secure context (virtual ports, no
               prompt); {name:"midi", sysex:true}
               reflects the real per-origin sysex store */
            if (!strcmp(name, "midi")) {
                JSValue sx = JS_GetPropertyStr(
                    ctx, argv[0], "sysex");
                int want_sysex = JS_ToBool(ctx, sx);
                JS_FreeValue(ctx, sx);
                if (!g_dev.secure)
                    state = "denied";
                else if (want_sysex) {
                    int mp = midi_host_sysex_perm(
                        g_dev.origin);
                    state = mp == 1 ? "granted"
                            : mp == 2 ? "denied"
                                      : "prompt";
                } else
                    state = "granted";
            }
            /* BGSYNC-S1: background-sync and
               periodic-background-sync are granted in a
               secure context (no prompt UI, stated),
               denied outside one */
            if (!strcmp(name, "background-sync") ||
                !strcmp(name,
                        "periodic-background-sync"))
                state = g_dev.secure ? "granted"
                                     : "denied";
            /* PERMPOL-S1: a policy-blocked feature
               reports denied whatever the store says
               (names that are also policy features) */
            if (!pp_allows(name))
                state = "denied";
            st = JS_NewObject(ctx);
            dev_set_str(ctx, st, "name", name);
            dev_set_str(ctx, st, "state", state);
            dev_set_null(ctx, st, "onchange");
            JS_SetPropertyStr(
                ctx, st, "addEventListener",
                JS_NewCFunction(
                    ctx,
                    (JSCFunction *)dev_noop_listener,
                    "addEventListener", 2));
            JS_SetPropertyStr(
                ctx, st, "removeEventListener",
                JS_NewCFunction(
                    ctx,
                    (JSCFunction *)dev_noop_listener,
                    "removeEventListener", 2));
            dev_marker("perm", (long)i, 0);
            JS_FreeCString(ctx, name);
            return dev_promise(ctx, st, 0);
        }
    JS_FreeCString(ctx, name);
    return dev_reject_dom(ctx, "TypeError",
                          "unknown permission name");
}

/* ---------- sensor permission + illegal ctors ---------- */
static JSValue dev_sensor_perm(JSContext *ctx,
                               JSValueConst this_val,
                               int argc,
                               JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return dev_promise(ctx,
                       JS_NewString(ctx, "granted"), 0);
}
static JSValue dev_illegal_ctor(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
/* window add/removeEventListener (deviceorientation,
 * devicemotion, online, offline, change...) */
static JSValue dev_win_add(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    (void)this_val;
    dev_listen_add(ctx, argc, argv, 0);
    return JS_UNDEFINED;
}
static JSValue dev_win_remove(JSContext *ctx,
                              JSValueConst this_val,
                              int argc,
                              JSValueConst *argv)
{
    (void)this_val;
    dev_listen_remove(ctx, argc, argv, 0);
    return JS_UNDEFINED;
}

/* ---------- tick ---------- */
void device_tick(void)
{
    struct dev_dispatch d;
    u64 now;
    int i, mpct, chg, on;
    if (!g_dev.ctx)
        return;
    now = js_host_millis();
    d.n = 0;
    /* flush events queued from inside JS execution */
    for (i = 0; i < g_dev.nevq; i++) {
        if (g_dev.evq[i].sentinel >= 0) {
            struct dev_sentinel *sn =
                &g_dev.sentinel[g_dev.evq[i].sentinel];
            int k;
            for (k = 0; k < sn->nlisten; k++)
                dev_job_push(&d, JOB_EVENT, sn->lfn[k],
                             sn->val, "release");
            if (JS_IsFunction(g_dev.ctx, sn->onrelease))
                dev_job_push(&d, JOB_EVENT, sn->onrelease,
                             sn->val, "release");
        } else {
            JSValue holder =
                g_dev.evq[i].scope == 3 ? g_dev.orient
                : g_dev.evq[i].scope == 2
                    ? g_dev.connection
                : g_dev.evq[i].scope == 1 ? g_dev.battery
                                          : g_dev.glob;
            dev_queue_event(&d, g_dev.evq[i].type, holder,
                            g_dev.evq[i].scope);
        }
    }
    g_dev.nevq = 0;
    /* pending one-shot fixes */
    for (i = 0; i < DEV_MAX_PEND; i++) {
        struct dev_pend *p = &g_dev.pend[i];
        struct dev_job *j;
        if (!p->active || now < p->due)
            continue;
        p->active = 0;
        if (p->code) {
            if (!JS_IsUndefined(p->err)) {
                dev_job_push(&d, JOB_GEO_ERR, p->err,
                             JS_UNDEFINED, 0);
                j = &d.jobs[d.n - 1];
                j->code = p->code;
            }
        } else {
            dev_job_push(&d, JOB_GEO_OK, p->ok,
                         JS_UNDEFINED, 0);
            j = &d.jobs[d.n - 1];
            j->high = p->high;
        }
        JS_FreeValue(g_dev.ctx, p->ok);
        if (!JS_IsUndefined(p->err))
            JS_FreeValue(g_dev.ctx, p->err);
    }
    /* watches: first fix immediately, then every 2 s
     * (simulated fix is constant; stated) */
    for (i = 0; i < DEV_MAX_WATCH; i++) {
        struct dev_watch *w = &g_dev.watch[i];
        struct dev_job *j;
        if (!w->id)
            continue;
        if (w->last_fire && now - w->last_fire < 2000)
            continue;
        w->last_fire = now;
        if (!g_dev.secure || w->blocked) {
            if (!JS_IsUndefined(w->err)) {
                dev_job_push(&d, JOB_GEO_ERR, w->err,
                             JS_UNDEFINED, 0);
                j = &d.jobs[d.n - 1];
                j->code = 1;
            }
        } else {
            dev_job_push(&d, JOB_GEO_OK, w->ok,
                         JS_UNDEFINED, 0);
            j = &d.jobs[d.n - 1];
            j->high = w->high;
        }
    }
    /* orientation/motion at 2 Hz while listened to */
    {
        int want_o = 0, want_m = 0;
        for (i = 0; i < g_dev.nlisten; i++) {
            if (!strcmp(g_dev.listen[i].type,
                        "deviceorientation"))
                want_o = 1;
            if (!strcmp(g_dev.listen[i].type,
                        "devicemotion"))
                want_m = 1;
        }
        if (!want_o && !JS_IsUndefined(g_dev.glob)) {
            JSValue fn = JS_GetPropertyStr(
                g_dev.ctx, g_dev.glob,
                "ondeviceorientation");
            want_o = JS_IsFunction(g_dev.ctx, fn);
            JS_FreeValue(g_dev.ctx, fn);
        }
        if (!want_m && !JS_IsUndefined(g_dev.glob)) {
            JSValue fn = JS_GetPropertyStr(
                g_dev.ctx, g_dev.glob, "ondevicemotion");
            want_m = JS_IsFunction(g_dev.ctx, fn);
            JS_FreeValue(g_dev.ctx, fn);
        }
        if ((want_o || want_m) &&
            (!g_dev.last_sensor ||
             now - g_dev.last_sensor >= 500)) {
            double t = now / 1000.0;
            g_dev.last_sensor = now;
            for (i = 0; i < g_dev.nlisten; i++) {
                struct dev_job *j;
                if (want_o &&
                    !strcmp(g_dev.listen[i].type,
                            "deviceorientation")) {
                    dev_job_push(&d, JOB_ORIENT,
                                 g_dev.listen[i].fn,
                                 JS_UNDEFINED, 0);
                    j = &d.jobs[d.n - 1];
                    j->v[0] = fmod(t * 6.0, 360.0);
                    j->v[1] = 8.0 * sin(t * 0.7);
                    j->v[2] = 5.0 * sin(t * 0.5 + 1.0);
                }
                if (want_m &&
                    !strcmp(g_dev.listen[i].type,
                            "devicemotion")) {
                    dev_job_push(&d, JOB_MOTION,
                                 g_dev.listen[i].fn,
                                 JS_UNDEFINED, 0);
                    j = &d.jobs[d.n - 1];
                    j->v[0] = 0.1 * sin(t * 0.7);
                    j->v[1] = 0.1 * cos(t * 0.5);
                    j->v[2] = 0.0;
                    j->v[3] = 6.0;
                    j->v[4] = 0.0;
                    j->v[5] = 0.0;
                }
            }
            /* ondeviceorientation / ondevicemotion */
            {
                JSValue fn;
                struct dev_job *j;
                if (!JS_IsUndefined(g_dev.glob)) {
                    fn = JS_GetPropertyStr(
                        g_dev.ctx, g_dev.glob,
                        "ondeviceorientation");
                    if (JS_IsFunction(g_dev.ctx, fn)) {
                        dev_job_push(&d, JOB_ORIENT, fn,
                                     JS_UNDEFINED, 0);
                        j = &d.jobs[d.n - 1];
                        j->v[0] = fmod(t * 6.0, 360.0);
                        j->v[1] = 8.0 * sin(t * 0.7);
                        j->v[2] = 5.0 * sin(t * 0.5 + 1.0);
                    }
                    JS_FreeValue(g_dev.ctx, fn);
                    fn = JS_GetPropertyStr(
                        g_dev.ctx, g_dev.glob,
                        "ondevicemotion");
                    if (JS_IsFunction(g_dev.ctx, fn)) {
                        dev_job_push(&d, JOB_MOTION, fn,
                                     JS_UNDEFINED, 0);
                        j = &d.jobs[d.n - 1];
                        j->v[0] = 0.1 * sin(t * 0.7);
                        j->v[1] = 0.1 * cos(t * 0.5);
                        j->v[3] = 6.0;
                    }
                    JS_FreeValue(g_dev.ctx, fn);
                }
            }
        }
    }
    /* battery change events */
    js_host_battery(&mpct, &chg);
    if (g_dev.last_mpct < 0) {
        g_dev.last_mpct = mpct;
        g_dev.last_chg = chg;
    } else if (!JS_IsUndefined(g_dev.battery) &&
               (mpct / 1000 != g_dev.last_mpct / 1000 ||
                chg != g_dev.last_chg)) {
        int pct_flip = mpct / 1000 !=
                       g_dev.last_mpct / 1000;
        int chg_flip = chg != g_dev.last_chg;
        g_dev.last_mpct = mpct;
        g_dev.last_chg = chg;
        dev_battery_refresh(g_dev.ctx);
        if (pct_flip)
            dev_queue_event(&d, "levelchange",
                            g_dev.battery, 1);
        if (chg_flip)
            dev_queue_event(&d, "chargingchange",
                            g_dev.battery, 1);
    } else {
        g_dev.last_mpct = mpct;
        g_dev.last_chg = chg;
    }
    /* online/offline + connection change */
    on = js_host_online();
    if (g_dev.last_online < 0) {
        g_dev.last_online = on;
    } else if (on != g_dev.last_online) {
        g_dev.last_online = on;
        dev_connection_refresh(g_dev.ctx);
        dev_queue_event(&d, on ? "online" : "offline",
                        g_dev.glob, 0);
        if (!JS_IsUndefined(g_dev.connection))
            dev_queue_event(&d, "change",
                            g_dev.connection, 2);
        dev_marker("online", on, 0);
    }
    if (d.n)
        js_burst_call(dev_dispatch_body, &d);
}

void device_end_page(void)
{
    int i;
    if (g_dev.ctx) {
        for (i = 0; i < DEV_MAX_WATCH; i++)
            if (g_dev.watch[i].id) {
                JS_FreeValue(g_dev.ctx,
                             g_dev.watch[i].ok);
                if (!JS_IsUndefined(g_dev.watch[i].err))
                    JS_FreeValue(g_dev.ctx,
                                 g_dev.watch[i].err);
            }
        for (i = 0; i < DEV_MAX_PEND; i++)
            if (g_dev.pend[i].active) {
                JS_FreeValue(g_dev.ctx, g_dev.pend[i].ok);
                if (!JS_IsUndefined(g_dev.pend[i].err))
                    JS_FreeValue(g_dev.ctx,
                                 g_dev.pend[i].err);
            }
        for (i = 0; i < g_dev.nlisten; i++)
            JS_FreeValue(g_dev.ctx, g_dev.listen[i].fn);
        if (!JS_IsUndefined(g_dev.battery))
            JS_FreeValue(g_dev.ctx, g_dev.battery);
        if (!JS_IsUndefined(g_dev.connection))
            JS_FreeValue(g_dev.ctx, g_dev.connection);
        if (!JS_IsUndefined(g_dev.orient))
            JS_FreeValue(g_dev.ctx, g_dev.orient);
        if (!JS_IsUndefined(g_dev.glob))
            JS_FreeValue(g_dev.ctx, g_dev.glob);
        for (i = 0; i < DEV_MAX_SENTINEL; i++) {
            struct dev_sentinel *s = &g_dev.sentinel[i];
            int k;
            if (!s->used)
                continue;
            for (k = 0; k < s->nlisten; k++)
                JS_FreeValue(g_dev.ctx, s->lfn[k]);
            if (!JS_IsUndefined(s->onrelease))
                JS_FreeValue(g_dev.ctx, s->onrelease);
            if (!JS_IsUndefined(s->val))
                JS_FreeValue(g_dev.ctx, s->val);
        }
    }
    memset(&g_dev, 0, sizeof g_dev);
    g_dev.battery = JS_UNDEFINED;
    g_dev.connection = JS_UNDEFINED;
    g_dev.orient = JS_UNDEFINED;
    g_dev.glob = JS_UNDEFINED;
    g_dev.last_mpct = -1;
    g_dev.last_online = -1;
    snprintf(g_dev.orient_type, sizeof g_dev.orient_type,
             "portrait-primary");
}
void *device_live_table(int *size)
{
    *size = (int)sizeof g_dev;
    return &g_dev;
}

/* ---------- install ---------- */
static void dev_install_ctor(JSContext *ctx, JSValue glob,
                             const char *name,
                             int with_perm)
{
    JSValue ctor = JS_NewCFunction2(
        ctx, dev_illegal_ctor, name, 0,
        JS_CFUNC_constructor, 0);
    JSValue proto = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ctor, "prototype", proto);
    if (with_perm)
        JS_SetPropertyStr(
            ctx, ctor, "requestPermission",
            JS_NewCFunction(ctx, dev_sensor_perm,
                            "requestPermission", 0));
    JS_SetPropertyStr(ctx, glob, name, ctor);
}
void device_install(JSContext *ctx, JSRuntime *rt,
                    JSValue glob, JSValue nav,
                    const char *url)
{
    JSValue geo, screen, wl, perms;
    static const JSCFunctionListEntry sentinel_funcs[] = {
        JS_CFUNC_DEF("release", 0, dev_sentinel_release),
        JS_CFUNC_DEF("addEventListener", 2,
                     dev_sentinel_add),
        JS_CFUNC_DEF("removeEventListener", 2,
                     dev_noop_listener),
        JS_CGETSET_DEF("onrelease",
                       dev_sentinel_onrel_get,
                       dev_sentinel_onrel_set),
    };
    /* fresh per-page state (live-blob restore overwrites
     * this wholesale when a kept tab comes back) */
    memset(&g_dev, 0, sizeof g_dev);
    g_dev.ctx = ctx;
    g_dev.glob = JS_DupValue(ctx, glob);
    g_dev.battery = JS_UNDEFINED;
    g_dev.connection = JS_UNDEFINED;
    g_dev.orient = JS_UNDEFINED;
    g_dev.last_mpct = -1;
    g_dev.last_online = -1;
    snprintf(g_dev.orient_type, sizeof g_dev.orient_type,
             "portrait-primary");
    g_dev.secure = url &&
        (!strncmp(url, "https://", 8) ||
         strstr(url, "://127.0.0.1") ||
         strstr(url, "://localhost"));
    /* NOTIF-S1: origin for the permission store */
    {
        const char *p = url ? strstr(url, "://") : 0;
        int i = 0;
        if (p) {
            p += 3;
            while (url + i < p && i < 319) {
                g_dev.origin[i] = url[i];
                i++;
            }
            while (*p && *p != '/' && *p != '?' &&
                   *p != '#' && i < 319)
                g_dev.origin[i++] = *p++;
        }
        g_dev.origin[i] = 0;
    }

    /* WakeLockSentinel class */
    {
        JSClassDef def;
        JSValue proto;
        JS_NewClassID(&dev_sentinel_id);
        memset(&def, 0, sizeof def);
        def.class_name = "WakeLockSentinel";
        def.finalizer = dev_sentinel_finalizer;
        JS_NewClass(rt, dev_sentinel_id, &def);
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(
            ctx, proto, sentinel_funcs,
            (int)(sizeof sentinel_funcs /
                  sizeof sentinel_funcs[0]));
        JS_SetClassProto(ctx, dev_sentinel_id, proto);
    }

    /* navigator.geolocation */
    geo = JS_NewObject(ctx);
    JS_SetPropertyStr(
        ctx, geo, "getCurrentPosition",
        JS_NewCFunction(ctx, dev_geo_get,
                        "getCurrentPosition", 3));
    JS_SetPropertyStr(
        ctx, geo, "watchPosition",
        JS_NewCFunction(ctx, dev_geo_watch,
                        "watchPosition", 3));
    JS_SetPropertyStr(
        ctx, geo, "clearWatch",
        JS_NewCFunction(ctx, dev_geo_clear,
                        "clearWatch", 1));
    JS_SetPropertyStr(ctx, nav, "geolocation", geo);

    /* navigator.getBattery / vibrate */
    JS_SetPropertyStr(
        ctx, nav, "getBattery",
        JS_NewCFunction(ctx, dev_get_battery,
                        "getBattery", 0));
    JS_SetPropertyStr(
        ctx, nav, "vibrate",
        JS_NewCFunction(ctx, dev_vibrate, "vibrate", 1));

    /* navigator.wakeLock */
    wl = JS_NewObject(ctx);
    JS_SetPropertyStr(
        ctx, wl, "request",
        JS_NewCFunction(ctx, dev_wakelock_request,
                        "request", 1));
    JS_SetPropertyStr(ctx, nav, "wakeLock", wl);

    /* navigator.permissions */
    perms = JS_NewObject(ctx);
    JS_SetPropertyStr(
        ctx, perms, "query",
        JS_NewCFunction(ctx, dev_perm_query, "query", 1));
    JS_SetPropertyStr(ctx, nav, "permissions", perms);

    /* navigator.connection (singleton, refreshed) */
    g_dev.connection = JS_NewObject(ctx);
    JS_SetPropertyStr(
        ctx, g_dev.connection, "addEventListener",
        JS_NewCFunction(
            ctx, dev_conn_add,
            "addEventListener", 2));
    JS_SetPropertyStr(
        ctx, g_dev.connection, "removeEventListener",
        JS_NewCFunction(
            ctx, dev_conn_remove,
            "removeEventListener", 2));
    dev_set_null(ctx, g_dev.connection, "onchange");
    dev_connection_refresh(ctx);
    JS_SetPropertyStr(ctx, nav, "connection",
                      JS_DupValue(ctx, g_dev.connection));

    /* screen + screen.orientation */
    screen = JS_NewObject(ctx);
    dev_set_int(ctx, screen, "width", 1080);
    dev_set_int(ctx, screen, "height", 2400);
    dev_set_int(ctx, screen, "availWidth", 1080);
    dev_set_int(ctx, screen, "availHeight", 2400);
    dev_set_int(ctx, screen, "colorDepth", 24);
    dev_set_int(ctx, screen, "pixelDepth", 24);
    g_dev.orient = JS_NewObject(ctx);
    dev_set_str(ctx, g_dev.orient, "type",
                g_dev.orient_type);
    dev_set_int(ctx, g_dev.orient, "angle", 0);
    JS_SetPropertyStr(
        ctx, g_dev.orient, "lock",
        JS_NewCFunction(ctx, dev_orient_lock, "lock", 1));
    JS_SetPropertyStr(
        ctx, g_dev.orient, "unlock",
        JS_NewCFunction(ctx, dev_orient_unlock,
                        "unlock", 0));
    JS_SetPropertyStr(
        ctx, g_dev.orient, "addEventListener",
        JS_NewCFunction(
            ctx, dev_orient_add,
            "addEventListener", 2));
    JS_SetPropertyStr(
        ctx, g_dev.orient, "removeEventListener",
        JS_NewCFunction(
            ctx, dev_orient_remove,
            "removeEventListener", 2));
    dev_set_null(ctx, g_dev.orient, "onchange");
    JS_SetPropertyStr(ctx, screen, "orientation",
                      JS_DupValue(ctx, g_dev.orient));
    JS_SetPropertyStr(ctx, glob, "screen", screen);

    /* window device events */
    JS_SetPropertyStr(
        ctx, glob, "addEventListener",
        JS_NewCFunction(ctx, dev_win_add,
                        "addEventListener", 2));
    JS_SetPropertyStr(
        ctx, glob, "removeEventListener",
        JS_NewCFunction(ctx, dev_win_remove,
                        "removeEventListener", 2));
    dev_set_null(ctx, glob, "ondeviceorientation");
    dev_set_null(ctx, glob, "ondevicemotion");
    dev_set_null(ctx, glob, "ononline");
    dev_set_null(ctx, glob, "onoffline");

    /* constructors (illegal-ctor surface) */
    dev_install_ctor(ctx, glob, "Geolocation", 0);
    dev_install_ctor(ctx, glob, "GeolocationPosition", 0);
    dev_install_ctor(ctx, glob, "GeolocationCoordinates",
                     0);
    {
        JSValue ctor = JS_NewCFunction2(
            ctx, dev_illegal_ctor,
            "GeolocationPositionError", 0,
            JS_CFUNC_constructor, 0);
        JSValue proto = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ctor, "prototype", proto);
        dev_set_int(ctx, ctor, "PERMISSION_DENIED", 1);
        dev_set_int(ctx, ctor, "POSITION_UNAVAILABLE", 2);
        dev_set_int(ctx, ctor, "TIMEOUT", 3);
        JS_SetPropertyStr(ctx, glob,
                          "GeolocationPositionError",
                          ctor);
    }
    dev_install_ctor(ctx, glob, "BatteryManager", 0);
    dev_install_ctor(ctx, glob, "ScreenOrientation", 0);
    dev_install_ctor(ctx, glob, "WakeLockSentinel", 0);
    dev_install_ctor(ctx, glob, "NetworkInformation", 0);
    dev_install_ctor(ctx, glob, "PermissionStatus", 0);
    dev_install_ctor(ctx, glob, "DeviceOrientationEvent",
                     1);
    dev_install_ctor(ctx, glob, "DeviceMotionEvent", 1);
    /* WakeLockSentinel instances must satisfy
     * instanceof: point the ctor at the class proto. */
    {
        JSValue ctor = JS_GetPropertyStr(
            ctx, glob, "WakeLockSentinel");
        JS_SetPropertyStr(
            ctx, ctor, "prototype",
            JS_GetClassProto(ctx, dev_sentinel_id));
        JS_FreeValue(ctx, ctor);
    }
    dev_marker("install", g_dev.secure, 0);
}
