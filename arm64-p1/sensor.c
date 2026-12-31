/* sensor.c - SENSOR-S1: Generic Sensor API subset.
 *
 * Compiled in the BUILD_UI float group (QuickJS cluster).
 *
 * Scope (stated, honest boundaries): Accelerometer,
 * LinearAccelerationSensor, GravitySensor, Gyroscope,
 * Magnetometer, AmbientLightSensor,
 * AbsoluteOrientationSensor and
 * RelativeOrientationSensor over a SIMULATED
 * deterministic motion model - there is no IMU,
 * magnetometer or light sensor on this guest; real
 * sensors belong to the real-device line.  The model
 * is the same posture DEVICE-S1 reports through
 * deviceorientation/devicemotion (alpha rotating
 * 6 deg/s, beta 8*sin(0.7t) deg, gamma
 * 5*sin(0.5t+1) deg, small linear acceleration), so
 * the two surfaces agree: gravity is the tilt
 * component of that posture (|g| = 9.81 m/s^2),
 * Accelerometer = linear + gravity, Gyroscope is
 * the posture's angular velocity in rad/s,
 * Magnetometer is a stated Earth-field model
 * (24 uT horizontal rotating with alpha, -38 uT
 * vertical, |B| ~ 45 uT), AmbientLightSensor is a
 * stated daylight curve (320+180*sin(0.3t) lux), and
 * the orientation sensors report the posture
 * quaternion q = qz(alpha)*qx(beta)*qy(gamma)
 * (relative: alpha measured from the alpha at
 * start()).  populateMatrix fills the column-major
 * rotation matrix of the current quaternion.
 *
 * Sensor base surface: start()/stop(), activated,
 * hasReading, timestamp (host monotonic ms),
 * activate/reading/error events (addEventListener +
 * on*), Sensor/SensorErrorEvent constructors
 * (Sensor itself is abstract: new Sensor() throws
 * TypeError).  Options: frequency (Hz, default a
 * stated 10, clamped to [1, 60]; non-positive or
 * non-finite throws TypeError) and referenceFrame
 * ("device"/"screen", anything else throws
 * TypeError; screen == device while the framebuffer
 * stays portrait-primary, stated).  Secure-context
 * gate like the real API: start() outside https /
 * localhost queues an error event (NotAllowedError)
 * and never activates.  Permissions are the
 * simulated-granted store DEVICE-S1 answers through
 * navigator.permissions.query (accelerometer /
 * gyroscope / magnetometer / ambient-light-sensor:
 * granted, no prompt UI, stated).  At most 24 live
 * sensor objects per page and 8 listeners each
 * (stated caps).  Page realm only (worker realm
 * sensors not modelled, stated).
 *
 * Delivery is pumped from js_tick via js_burst_call,
 * same burst discipline as DEVICE-S1: start()/stop()
 * only flip state and queue activate/error events,
 * the tick dispatches.  All per-page state lives in
 * g_sensor, which joins the TAB-S2 live-page blob
 * via sensor_live_table.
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
extern void js_host_marker(const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);

#define SENSOR_MAX 24
#define SENSOR_MAX_LISTEN 8
#define SENSOR_PI 3.14159265358979323846

enum sensor_type {
    ST_ACCEL, ST_LINACCEL, ST_GRAVITY, ST_GYRO,
    ST_MAG, ST_LIGHT, ST_ABSORI, ST_RELORI,
    ST_COUNT
};
static const char *sensor_names[ST_COUNT] = {
    "Accelerometer", "LinearAccelerationSensor",
    "GravitySensor", "Gyroscope", "Magnetometer",
    "AmbientLightSensor", "AbsoluteOrientationSensor",
    "RelativeOrientationSensor"
};

struct sensor_listener {
    char type[12]; /* activate / reading / error */
    JSValue fn;
};
struct sensor_slot {
    int used;
    int type;
    int activated;
    int has_reading;
    double freq;       /* clamped Hz */
    u64 next_due;      /* host ms of next reading */
    double timestamp;  /* host ms of last reading */
    double v[4];       /* x y z (w) / illuminance */
    double base_alpha; /* relative orientation, deg */
    int pend_activate;
    int pend_error;    /* 1 = NotAllowedError */
    struct sensor_listener listen[SENSOR_MAX_LISTEN];
    int nlisten;
    JSValue obj;
};
struct sensor_state {
    JSContext *ctx;
    int secure;
    struct sensor_slot slot[SENSOR_MAX];
    JSValue proto[ST_COUNT];
    JSValue sensor_proto;
};
static struct sensor_state g_sensor;
static JSClassID sensor_class_id;

static void sensor_marker(const char *what, long a, long b)
{
    char buf[96];
    snprintf(buf, sizeof buf, "SENSOR %s %ld %ld", what,
             a, b);
    js_host_marker(buf);
}

/* ---------- simulated motion model ----------
 * Same posture as DEVICE-S1 deviceorientation:
 * alpha = 6t deg, beta = 8 sin(0.7t) deg,
 * gamma = 5 sin(0.5t+1) deg; linear acceleration
 * (0.1 sin(0.7t), 0.1 cos(0.5t), 0) m/s^2 as in
 * devicemotion. */
static void sensor_model(int type, double t,
                         double base_alpha, double *out)
{
    double alpha = fmod(t * 6.0, 360.0);
    double beta = 8.0 * sin(t * 0.7);
    double gamma = 5.0 * sin(t * 0.5 + 1.0);
    double br = beta * SENSOR_PI / 180.0;
    double gr = gamma * SENSOR_PI / 180.0;
    double gx = -9.81 * sin(gr) * cos(br);
    double gy = 9.81 * sin(br);
    double gz = 9.81 * cos(br) * cos(gr);
    double lx = 0.1 * sin(t * 0.7);
    double ly = 0.1 * cos(t * 0.5);
    out[0] = out[1] = out[2] = out[3] = 0.0;
    switch (type) {
    case ST_ACCEL:
        out[0] = lx + gx; out[1] = ly + gy; out[2] = gz;
        break;
    case ST_LINACCEL:
        out[0] = lx; out[1] = ly; out[2] = 0.0;
        break;
    case ST_GRAVITY:
        out[0] = gx; out[1] = gy; out[2] = gz;
        break;
    case ST_GYRO:
        /* posture angular velocity, rad/s */
        out[0] = 8.0 * 0.7 * cos(t * 0.7) *
                 SENSOR_PI / 180.0;
        out[1] = 5.0 * 0.5 * cos(t * 0.5 + 1.0) *
                 SENSOR_PI / 180.0;
        out[2] = 6.0 * SENSOR_PI / 180.0;
        break;
    case ST_MAG: {
        double ar = alpha * SENSOR_PI / 180.0;
        out[0] = 24.0 * sin(ar);
        out[1] = 24.0 * cos(ar);
        out[2] = -38.0 + 3.0 * sin(t * 0.7);
        break;
    }
    case ST_LIGHT:
        out[0] = 320.0 + 180.0 * sin(t * 0.3);
        break;
    case ST_ABSORI:
    case ST_RELORI: {
        /* q = qz(a) * qx(b) * qy(g), [x y z w] */
        double a = (type == ST_RELORI
                        ? alpha - base_alpha
                        : alpha) * SENSOR_PI / 360.0;
        double b = br / 2.0, g = gr / 2.0;
        double ca = cos(a), sa = sin(a);
        double cb = cos(b), sb = sin(b);
        double cg = cos(g), sg = sin(g);
        /* qx*qy first */
        double x1 = sb * cg, y1 = cb * sg;
        double z1 = sb * sg, w1 = cb * cg;
        out[0] = ca * x1 - sa * y1;
        out[1] = ca * y1 + sa * x1;
        out[2] = ca * z1 + sa * w1;
        out[3] = ca * w1 - sa * z1;
        break;
    }
    default:
        break;
    }
}

/* ---------- helpers ---------- */
static struct sensor_slot *sensor_of(JSValueConst v)
{
    return (struct sensor_slot *)
        JS_GetOpaque(v, sensor_class_id);
}
static JSValue sensor_dom_error(JSContext *ctx,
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

/* ---------- event dispatch (burst body) ---------- */
#define SENSOR_MAX_JOBS 64
struct sensor_job {
    JSValue fn;
    JSValue target;
    char type[12];
    int err; /* 1 = NotAllowedError payload */
};
struct sensor_dispatch {
    int n;
    struct sensor_job jobs[SENSOR_MAX_JOBS];
};
static void sensor_job_push(struct sensor_dispatch *d,
                            JSValue fn, JSValue target,
                            const char *type, int err)
{
    struct sensor_job *j;
    if (d->n >= SENSOR_MAX_JOBS || JS_IsUndefined(fn))
        return;
    j = &d->jobs[d->n++];
    j->fn = JS_DupValue(g_sensor.ctx, fn);
    j->target = JS_DupValue(g_sensor.ctx, target);
    snprintf(j->type, sizeof j->type, "%s", type);
    j->err = err;
}
static void sensor_queue_event(struct sensor_dispatch *d,
                               struct sensor_slot *s,
                               const char *type, int err)
{
    int i;
    char onname[16];
    JSValue fn;
    for (i = 0; i < s->nlisten; i++)
        if (!strcmp(s->listen[i].type, type))
            sensor_job_push(d, s->listen[i].fn, s->obj,
                            type, err);
    snprintf(onname, sizeof onname, "on%s", type);
    fn = JS_GetPropertyStr(g_sensor.ctx, s->obj, onname);
    if (JS_IsFunction(g_sensor.ctx, fn))
        sensor_job_push(d, fn, s->obj, type, err);
    JS_FreeValue(g_sensor.ctx, fn);
}
static void sensor_dispatch_body(void *arg)
{
    struct sensor_dispatch *d =
        (struct sensor_dispatch *)arg;
    JSContext *ctx = g_sensor.ctx;
    int i;
    if (!ctx)
        return;
    for (i = 0; i < d->n; i++) {
        struct sensor_job *j = &d->jobs[i];
        JSValue ev = JS_NewObject(ctx), r;
        JS_SetPropertyStr(ctx, ev, "type",
                          JS_NewString(ctx, j->type));
        JS_SetPropertyStr(ctx, ev, "target",
                          JS_DupValue(ctx, j->target));
        if (j->err)
            JS_SetPropertyStr(
                ctx, ev, "error",
                sensor_dom_error(
                    ctx, "NotAllowedError",
                    "sensor access requires a secure "
                    "context (simulated permission "
                    "store: granted in secure "
                    "contexts)"));
        r = JS_Call(ctx, j->fn, j->target, 1, &ev);
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, ev);
        JS_FreeValue(ctx, j->fn);
        JS_FreeValue(ctx, j->target);
    }
}

/* ---------- tick ---------- */
void sensor_tick(void)
{
    struct sensor_dispatch d;
    u64 now;
    int i;
    if (!g_sensor.ctx)
        return;
    now = js_host_millis();
    d.n = 0;
    for (i = 0; i < SENSOR_MAX; i++) {
        struct sensor_slot *s = &g_sensor.slot[i];
        if (!s->used)
            continue;
        if (s->pend_error) {
            s->pend_error = 0;
            sensor_queue_event(&d, s, "error", 1);
        }
        if (s->pend_activate) {
            s->pend_activate = 0;
            sensor_queue_event(&d, s, "activate", 0);
        }
        if (s->activated && now >= s->next_due) {
            double interval = 1000.0 / s->freq;
            sensor_model(s->type, now / 1000.0,
                         s->base_alpha, s->v);
            s->has_reading = 1;
            s->timestamp = (double)now;
            /* schedule from now: no catch-up burst */
            s->next_due = now + (u64)(interval + 0.5);
            sensor_queue_event(&d, s, "reading", 0);
        }
    }
    if (d.n)
        js_burst_call(sensor_dispatch_body, &d);
}

/* ---------- JS surface ---------- */
static JSValue sensor_ctor(JSContext *ctx,
                           JSValueConst new_target,
                           int argc, JSValueConst *argv,
                           int magic)
{
    struct sensor_slot *s = 0;
    double freq = 10.0; /* stated default */
    int i;
    (void)new_target;
    if (argc >= 1 && !JS_IsUndefined(argv[0]) &&
        !JS_IsNull(argv[0])) {
        JSValue fv, rv;
        if (!JS_IsObject(argv[0]))
            return JS_ThrowTypeError(
                ctx, "sensor options must be an object");
        fv = JS_GetPropertyStr(ctx, argv[0], "frequency");
        if (!JS_IsUndefined(fv)) {
            if (JS_ToFloat64(ctx, &freq, fv) ||
                !(freq > 0.0) || freq != freq ||
                freq > 1e9) {
                JS_FreeValue(ctx, fv);
                return JS_ThrowTypeError(
                    ctx, "frequency must be a "
                         "positive number");
            }
        }
        JS_FreeValue(ctx, fv);
        rv = JS_GetPropertyStr(ctx, argv[0],
                               "referenceFrame");
        if (!JS_IsUndefined(rv)) {
            const char *r = JS_ToCString(ctx, rv);
            int ok = r && (!strcmp(r, "device") ||
                           !strcmp(r, "screen"));
            if (r)
                JS_FreeCString(ctx, r);
            JS_FreeValue(ctx, rv);
            if (!ok)
                return JS_ThrowTypeError(
                    ctx, "referenceFrame must be "
                         "\"device\" or \"screen\"");
        } else {
            JS_FreeValue(ctx, rv);
        }
    }
    if (freq < 1.0)
        freq = 1.0;
    if (freq > 60.0)
        freq = 60.0; /* stated cap */
    for (i = 0; i < SENSOR_MAX; i++)
        if (!g_sensor.slot[i].used) {
            s = &g_sensor.slot[i];
            break;
        }
    if (!s)
        return JS_ThrowTypeError(
            ctx, "too many sensor objects (cap 24, "
                 "stated)");
    memset(s, 0, sizeof *s);
    s->used = 1;
    s->type = magic;
    s->freq = freq;
    s->obj = JS_NewObjectClass(ctx, sensor_class_id);
    JS_SetOpaque(s->obj, s);
    JS_SetPrototype(ctx, s->obj, g_sensor.proto[magic]);
    JS_SetPropertyStr(ctx, s->obj, "onactivate",
                      JS_NULL);
    JS_SetPropertyStr(ctx, s->obj, "onreading", JS_NULL);
    JS_SetPropertyStr(ctx, s->obj, "onerror", JS_NULL);
    /* the slot owns a reference; the ctor returns
     * another (end_page releases the slot's) */
    return JS_DupValue(ctx, s->obj);
}
static JSValue sensor_abstract_ctor(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
extern int pp_allows(const char *feature); /* PERMPOL-S1 */
static JSValue sensor_start(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    struct sensor_slot *s = sensor_of(this_val);
    (void)argc; (void)argv;
    if (!s)
        return JS_ThrowTypeError(ctx, "not a Sensor");
    if (s->activated)
        return JS_UNDEFINED;
    if (!g_sensor.secure) {
        s->pend_error = 1;
        sensor_marker("start-insecure", s->type, 0);
        return JS_UNDEFINED;
    }
    /* PERMPOL-S1: per-type policy feature */
    if (!pp_allows(s->type == ST_GYRO ? "gyroscope"
                   : s->type == ST_MAG ? "magnetometer"
                   : s->type == ST_LIGHT
                       ? "ambient-light-sensor"
                       : "accelerometer")) {
        s->pend_error = 1;
        sensor_marker("start-policy", s->type, 0);
        return JS_UNDEFINED;
    }
    s->activated = 1;
    s->pend_activate = 1;
    s->next_due = js_host_millis();
    if (s->type == ST_RELORI)
        s->base_alpha =
            fmod(js_host_millis() / 1000.0 * 6.0, 360.0);
    sensor_marker("start", s->type, (long)s->freq);
    return JS_UNDEFINED;
}
static JSValue sensor_stop(JSContext *ctx,
                           JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    struct sensor_slot *s = sensor_of(this_val);
    (void)argc; (void)argv;
    if (!s)
        return JS_ThrowTypeError(ctx, "not a Sensor");
    if (s->activated) {
        s->activated = 0;
        sensor_marker("stop", s->type, 0);
    }
    return JS_UNDEFINED;
}
static JSValue sensor_add_listener(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    struct sensor_slot *s = sensor_of(this_val);
    const char *t;
    int i;
    if (!s)
        return JS_ThrowTypeError(ctx, "not a Sensor");
    if (argc < 2 || !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    t = JS_ToCString(ctx, argv[0]);
    if (!t)
        return JS_UNDEFINED;
    for (i = 0; i < s->nlisten; i++)
        if (!strcmp(s->listen[i].type, t) &&
            JS_VALUE_GET_PTR(s->listen[i].fn) ==
                JS_VALUE_GET_PTR(argv[1])) {
            JS_FreeCString(ctx, t);
            return JS_UNDEFINED; /* duplicate: no-op */
        }
    if (s->nlisten < SENSOR_MAX_LISTEN) {
        struct sensor_listener *l =
            &s->listen[s->nlisten++];
        snprintf(l->type, sizeof l->type, "%s", t);
        l->fn = JS_DupValue(ctx, argv[1]);
    }
    JS_FreeCString(ctx, t);
    return JS_UNDEFINED;
}
static JSValue sensor_remove_listener(JSContext *ctx,
                                      JSValueConst this_val,
                                      int argc,
                                      JSValueConst *argv)
{
    struct sensor_slot *s = sensor_of(this_val);
    const char *t;
    int i;
    if (!s)
        return JS_ThrowTypeError(ctx, "not a Sensor");
    if (argc < 2)
        return JS_UNDEFINED;
    t = JS_ToCString(ctx, argv[0]);
    if (!t)
        return JS_UNDEFINED;
    for (i = 0; i < s->nlisten; i++)
        if (!strcmp(s->listen[i].type, t) &&
            JS_VALUE_GET_PTR(s->listen[i].fn) ==
                JS_VALUE_GET_PTR(argv[1])) {
            JS_FreeValue(ctx, s->listen[i].fn);
            s->nlisten--;
            s->listen[i] = s->listen[s->nlisten];
            break;
        }
    JS_FreeCString(ctx, t);
    return JS_UNDEFINED;
}
/* getters: magic 0 activated 1 hasReading 2 timestamp
 * 3 x 4 y 5 z 6 illuminance 7 quaternion */
static JSValue sensor_get(JSContext *ctx,
                          JSValueConst this_val, int magic)
{
    struct sensor_slot *s = sensor_of(this_val);
    if (!s)
        return JS_UNDEFINED;
    switch (magic) {
    case 0:
        return JS_NewBool(ctx, s->activated);
    case 1:
        return JS_NewBool(ctx, s->has_reading);
    case 2:
        return s->has_reading
                   ? JS_NewFloat64(ctx, s->timestamp)
                   : JS_NULL;
    case 6:
        return s->has_reading
                   ? JS_NewFloat64(ctx, s->v[0])
                   : JS_NULL;
    case 7: {
        JSValue a;
        int i;
        if (!s->has_reading)
            return JS_NULL;
        a = JS_NewArray(ctx);
        for (i = 0; i < 4; i++)
            JS_SetPropertyUint32(
                ctx, a, (uint32_t)i,
                JS_NewFloat64(ctx, s->v[i]));
        return a;
    }
    default: /* x y z */
        return s->has_reading
                   ? JS_NewFloat64(ctx, s->v[magic - 3])
                   : JS_NULL;
    }
}
static JSValue sensor_populate_matrix(JSContext *ctx,
                                      JSValueConst this_val,
                                      int argc,
                                      JSValueConst *argv)
{
    struct sensor_slot *s = sensor_of(this_val);
    double m[16];
    double x, y, z, w;
    int i;
    if (!s)
        return JS_ThrowTypeError(ctx, "not a Sensor");
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(
            ctx, "populateMatrix target must be a "
                 "16-element array");
    {
        JSValue lv = JS_GetPropertyStr(ctx, argv[0],
                                       "length");
        double len = 0;
        JS_ToFloat64(ctx, &len, lv);
        JS_FreeValue(ctx, lv);
        if (len < 16)
            return JS_ThrowTypeError(
                ctx, "populateMatrix target must be a "
                     "16-element array");
    }
    memset(m, 0, sizeof m);
    if (s->has_reading) {
        x = s->v[0]; y = s->v[1];
        z = s->v[2]; w = s->v[3];
        m[0] = 1 - 2 * (y * y + z * z);
        m[1] = 2 * (x * y + z * w);
        m[2] = 2 * (x * z - y * w);
        m[4] = 2 * (x * y - z * w);
        m[5] = 1 - 2 * (x * x + z * z);
        m[6] = 2 * (y * z + x * w);
        m[8] = 2 * (x * z + y * w);
        m[9] = 2 * (y * z - x * w);
        m[10] = 1 - 2 * (x * x + y * y);
        m[15] = 1;
    }
    /* no reading yet: all-zero matrix (stated) */
    for (i = 0; i < 16; i++)
        JS_SetPropertyUint32(ctx, argv[0], (uint32_t)i,
                             JS_NewFloat64(ctx, m[i]));
    return JS_UNDEFINED;
}

void sensor_end_page(void)
{
    int i, k;
    if (g_sensor.ctx) {
        for (i = 0; i < SENSOR_MAX; i++) {
            struct sensor_slot *s = &g_sensor.slot[i];
            if (!s->used)
                continue;
            for (k = 0; k < s->nlisten; k++)
                JS_FreeValue(g_sensor.ctx,
                             s->listen[k].fn);
            JS_FreeValue(g_sensor.ctx, s->obj);
        }
        for (i = 0; i < ST_COUNT; i++)
            if (!JS_IsUndefined(g_sensor.proto[i]))
                JS_FreeValue(g_sensor.ctx,
                             g_sensor.proto[i]);
        if (!JS_IsUndefined(g_sensor.sensor_proto))
            JS_FreeValue(g_sensor.ctx,
                         g_sensor.sensor_proto);
    }
    memset(&g_sensor, 0, sizeof g_sensor);
    for (i = 0; i < ST_COUNT; i++)
        g_sensor.proto[i] = JS_UNDEFINED;
    g_sensor.sensor_proto = JS_UNDEFINED;
}
void *sensor_live_table(int *size)
{
    *size = (int)sizeof g_sensor;
    return &g_sensor;
}

static void sensor_finalizer(JSRuntime *rt, JSValue val)
{
    /* the slot registry owns the object until
     * end_page; a GC'd sensor just frees its slot
     * bookkeeping (values already released) */
    struct sensor_slot *s = (struct sensor_slot *)
        JS_GetOpaque(val, sensor_class_id);
    (void)rt;
    if (s)
        s->used = 0;
}

/* ---------- install ---------- */
void sensor_install(JSContext *ctx, JSRuntime *rt,
                    JSValue glob, const char *url)
{
    JSValue sensor_ctor_v;
    int i;
    static const JSCFunctionListEntry sensor_funcs[] = {
        JS_CFUNC_DEF("start", 0, sensor_start),
        JS_CFUNC_DEF("stop", 0, sensor_stop),
        JS_CFUNC_DEF("addEventListener", 2,
                     sensor_add_listener),
        JS_CFUNC_DEF("removeEventListener", 2,
                     sensor_remove_listener),
        JS_CGETSET_MAGIC_DEF("activated", sensor_get, 0,
                             0),
        JS_CGETSET_MAGIC_DEF("hasReading", sensor_get, 0,
                             1),
        JS_CGETSET_MAGIC_DEF("timestamp", sensor_get, 0,
                             2),
    };
    static const JSCFunctionListEntry xyz_funcs[] = {
        JS_CGETSET_MAGIC_DEF("x", sensor_get, 0, 3),
        JS_CGETSET_MAGIC_DEF("y", sensor_get, 0, 4),
        JS_CGETSET_MAGIC_DEF("z", sensor_get, 0, 5),
    };
    static const JSCFunctionListEntry light_funcs[] = {
        JS_CGETSET_MAGIC_DEF("illuminance", sensor_get,
                             0, 6),
    };
    static const JSCFunctionListEntry ori_funcs[] = {
        JS_CGETSET_MAGIC_DEF("quaternion", sensor_get, 0,
                             7),
        JS_CFUNC_DEF("populateMatrix", 1,
                     sensor_populate_matrix),
    };
    memset(&g_sensor, 0, sizeof g_sensor);
    g_sensor.ctx = ctx;
    for (i = 0; i < ST_COUNT; i++)
        g_sensor.proto[i] = JS_UNDEFINED;
    g_sensor.sensor_proto = JS_UNDEFINED;
    g_sensor.secure = url &&
        (!strncmp(url, "https://", 8) ||
         strstr(url, "://127.0.0.1") ||
         strstr(url, "://localhost"));

    {
        JSClassDef def;
        JS_NewClassID(&sensor_class_id);
        memset(&def, 0, sizeof def);
        def.class_name = "Sensor";
        def.finalizer = sensor_finalizer;
        JS_NewClass(rt, sensor_class_id, &def);
    }
    /* Sensor base proto + abstract ctor */
    g_sensor.sensor_proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, g_sensor.sensor_proto, sensor_funcs,
        (int)(sizeof sensor_funcs /
              sizeof sensor_funcs[0]));
    JS_SetClassProto(ctx, sensor_class_id,
                     JS_DupValue(ctx,
                                 g_sensor.sensor_proto));
    sensor_ctor_v = JS_NewCFunction2(
        ctx, sensor_abstract_ctor, "Sensor", 0,
        JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, sensor_ctor_v, "prototype",
                      JS_DupValue(ctx,
                                  g_sensor.sensor_proto));
    JS_SetPropertyStr(ctx, g_sensor.sensor_proto,
                      "constructor",
                      JS_DupValue(ctx, sensor_ctor_v));
    JS_SetPropertyStr(ctx, glob, "Sensor", sensor_ctor_v);
    /* SensorErrorEvent surface (illegal ctor) */
    {
        JSValue ctor = JS_NewCFunction2(
            ctx, sensor_abstract_ctor, "SensorErrorEvent",
            0, JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_NewObject(ctx));
        JS_SetPropertyStr(ctx, glob, "SensorErrorEvent",
                          ctor);
    }
    for (i = 0; i < ST_COUNT; i++) {
        JSValue proto = JS_NewObject(ctx);
        JSValue ctor;
        JS_SetPrototype(ctx, proto,
                        g_sensor.sensor_proto);
        if (i == ST_LIGHT)
            JS_SetPropertyFunctionList(
                ctx, proto, light_funcs,
                (int)(sizeof light_funcs /
                      sizeof light_funcs[0]));
        else if (i == ST_ABSORI || i == ST_RELORI)
            JS_SetPropertyFunctionList(
                ctx, proto, ori_funcs,
                (int)(sizeof ori_funcs /
                      sizeof ori_funcs[0]));
        else
            JS_SetPropertyFunctionList(
                ctx, proto, xyz_funcs,
                (int)(sizeof xyz_funcs /
                      sizeof xyz_funcs[0]));
        g_sensor.proto[i] = proto;
        ctor = JS_NewCFunctionMagic(
            ctx, sensor_ctor, sensor_names[i], 1,
            JS_CFUNC_constructor_magic, i);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        JS_SetPropertyStr(ctx, proto, "constructor",
                          JS_DupValue(ctx, ctor));
        JS_SetPropertyStr(ctx, glob, sensor_names[i],
                          ctor);
    }
    sensor_marker("install", g_sensor.secure, 0);
}
