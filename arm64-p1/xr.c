/* xr.c - XR-S1: WebXR subset (inline only).
 *
 * Compiled in the BUILD_UI float group (QuickJS cluster).
 *
 * Scope (stated): navigator.xr with isSessionSupported /
 * requestSession for 'inline' sessions only.  There is no
 * headset and no pose sensor on this guest, so
 * 'immersive-vr' / 'immersive-ar' answer false and reject
 * NotSupportedError - never faked; real immersive belongs
 * to the real-device line.  The inline viewer pose is a
 * scripted simulation (fixed eye height in 'local', a
 * slow deterministic yaw sway), emulatedPosition is
 * honestly true, inputSources is the empty set.
 *
 * XRSession.requestAnimationFrame is pumped from js_tick
 * at ~60 Hz on the JS stack (js_burst_call, same burst
 * discipline as timers); callbacks get (time, XRFrame).
 * XRWebGLLayer owns a real WebGLFramebuffer (colour +
 * depth renderbuffers, webgl.c helpers) sized from the
 * context drawing buffer; the page binds layer.framebuffer
 * and renders with the ordinary WebGL API, and after the
 * frame callbacks return the layer is composited onto the
 * canvas default framebuffer and presented.
 *
 * Reference spaces: 'viewer' and 'local' (+ offset spaces
 * via getOffsetReferenceSpace).  'local-floor',
 * 'bounded-floor' and 'unbounded' reject
 * NotSupportedError.  One inline session at a time.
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
/* webgl.c layer helpers */
extern JSValue webgl_xr_create_layer_fbo(JSContext *ctx,
                                         JSValueConst gl,
                                         int w, int h);
extern int webgl_xr_composite(JSContext *ctx,
                              JSValueConst gl,
                              JSValueConst fbo);

#define XR_MAX_RAF 16
#define XR_MAX_LISTENERS 8

struct xr_pose_d {
    double p[3]; /* position */
    double q[4]; /* quaternion x,y,z,w */
};

struct xr_state {
    int active;      /* a session object exists */
    int ended;
    JSValue session_val;
    JSValue base_layer; /* JS_UNDEFINED when none */
    double depth_near, depth_far, fov;
    int raf_seq;
    struct {
        int id;
        JSValue fn;
    } raf[XR_MAX_RAF];
    u64 t0;          /* session start, host ms */
    u64 last_frame;  /* host ms of last dispatch */
    int nlisteners;
    char ltype[XR_MAX_LISTENERS][24];
    JSValue lfn[XR_MAX_LISTENERS];
    JSValue onend;
};
static struct xr_state g_xr;
static JSContext *g_xr_ctx;

static JSClassID xr_system_id, xr_session_id, xr_refspace_id,
    xr_frame_id, xr_pose_id, xr_view_id, xr_transform_id,
    xr_layer_id, xr_renderstate_id;

struct xr_refspace {
    int type; /* 0 viewer, 1 local */
    struct xr_pose_d offset; /* from the base space */
};
struct xr_frame {
    int valid; /* only inside the rAF callback */
    double time_ms;
};
struct xr_pose_obj {
    struct xr_pose_d pose;
    int is_viewer;
    double proj[16];
    int has_proj;
};
struct xr_transform_obj {
    struct xr_pose_d pose;
};
struct xr_layer {
    JSValue gl;
    JSValue fbo;
    int w, h;
    int ignore_depth;
    int session_ended_at_create;
};

/* ---------- small helpers ---------- */
static JSValue xr_dom_error(JSContext *ctx, const char *name,
                            const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return e;
}
static JSValue xr_throw_dom(JSContext *ctx, const char *name,
                            const char *msg)
{
    return JS_Throw(ctx, xr_dom_error(ctx, name, msg));
}
static JSValue xr_promise(JSContext *ctx, JSValue val,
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
static JSValue xr_reject_dom(JSContext *ctx, const char *name,
                             const char *msg)
{
    return xr_promise(ctx, xr_dom_error(ctx, name, msg), 1);
}
static double xr_prop_num(JSContext *ctx, JSValueConst o,
                          const char *name, double dflt)
{
    JSValue v;
    double d;
    if (!JS_IsObject(o))
        return dflt;
    v = JS_GetPropertyStr(ctx, o, name);
    if (JS_IsException(v) || JS_IsUndefined(v) ||
        JS_ToFloat64(ctx, &d, v) < 0) {
        JS_FreeValue(ctx, v);
        return dflt;
    }
    JS_FreeValue(ctx, v);
    return d;
}
static JSValue xr_f32_array(JSContext *ctx, const double *v,
                            int n)
{
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, glob,
                                     "Float32Array");
    float tmp[16];
    JSValue buf, arr;
    int i;
    for (i = 0; i < n && i < 16; i++)
        tmp[i] = (float)v[i];
    buf = JS_NewArrayBufferCopy(ctx, (const uint8_t *)tmp,
                                (size_t)n * 4);
    arr = JS_CallConstructor(ctx, ctor, 1, &buf);
    JS_FreeValue(ctx, buf);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, glob);
    return arr;
}
static JSValue xr_point(JSContext *ctx, double x, double y,
                        double z, double w)
{
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "x", JS_NewFloat64(ctx, x));
    JS_SetPropertyStr(ctx, o, "y", JS_NewFloat64(ctx, y));
    JS_SetPropertyStr(ctx, o, "z", JS_NewFloat64(ctx, z));
    JS_SetPropertyStr(ctx, o, "w", JS_NewFloat64(ctx, w));
    return o;
}

/* ---------- pose math ---------- */
static void xr_pose_identity(struct xr_pose_d *p)
{
    p->p[0] = p->p[1] = p->p[2] = 0;
    p->q[0] = p->q[1] = p->q[2] = 0;
    p->q[3] = 1;
}
static void xr_quat_mul(const double *a, const double *b,
                        double *o)
{
    double x = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] -
               a[2] * b[1];
    double y = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] +
               a[2] * b[0];
    double z = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] +
               a[2] * b[3];
    double w = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] -
               a[2] * b[2];
    o[0] = x; o[1] = y; o[2] = z; o[3] = w;
}
static void xr_quat_rot(const double *q, const double *v,
                        double *o)
{
    double qc[4] = { -q[0], -q[1], -q[2], q[3] };
    double qv[4] = { v[0], v[1], v[2], 0 };
    double t[4], r[4];
    xr_quat_mul(q, qv, t);
    xr_quat_mul(t, qc, r);
    o[0] = r[0]; o[1] = r[1]; o[2] = r[2];
}
/* o = a * b (apply b, then a) */
static void xr_pose_mul(const struct xr_pose_d *a,
                        const struct xr_pose_d *b,
                        struct xr_pose_d *o)
{
    double rp[3];
    xr_quat_rot(a->q, b->p, rp);
    o->p[0] = a->p[0] + rp[0];
    o->p[1] = a->p[1] + rp[1];
    o->p[2] = a->p[2] + rp[2];
    xr_quat_mul(a->q, b->q, o->q);
}
static void xr_pose_inv(const struct xr_pose_d *a,
                        struct xr_pose_d *o)
{
    double np[3] = { -a->p[0], -a->p[1], -a->p[2] };
    o->q[0] = -a->q[0]; o->q[1] = -a->q[1];
    o->q[2] = -a->q[2]; o->q[3] = a->q[3];
    xr_quat_rot(o->q, np, o->p);
}
/* column-major 4x4 */
static void xr_pose_matrix(const struct xr_pose_d *p,
                           double *m)
{
    double x = p->q[0], y = p->q[1], z = p->q[2],
           w = p->q[3];
    memset(m, 0, 16 * sizeof(double));
    m[0] = 1 - 2 * (y * y + z * z);
    m[1] = 2 * (x * y + z * w);
    m[2] = 2 * (x * z - y * w);
    m[4] = 2 * (x * y - z * w);
    m[5] = 1 - 2 * (x * x + z * z);
    m[6] = 2 * (y * z + x * w);
    m[8] = 2 * (x * z + y * w);
    m[9] = 2 * (y * z - x * w);
    m[10] = 1 - 2 * (x * x + y * y);
    m[12] = p->p[0];
    m[13] = p->p[1];
    m[14] = p->p[2];
    m[15] = 1;
}
/* scripted simulated viewer pose in 'local' space:
   eye height 1.6 m, slow deterministic yaw sway.
   No sensor - stated. */
static void xr_viewer_pose(double time_ms,
                           struct xr_pose_d *o)
{
    double yaw = 0.15 * sin(time_ms / 1000.0);
    xr_pose_identity(o);
    o->p[1] = 1.6;
    o->q[1] = sin(yaw / 2);
    o->q[3] = cos(yaw / 2);
}
static void xr_space_origin(const struct xr_refspace *rs,
                            double time_ms,
                            struct xr_pose_d *o)
{
    struct xr_pose_d base;
    if (rs->type == 0)
        xr_viewer_pose(time_ms, &base);
    else
        xr_pose_identity(&base);
    xr_pose_mul(&base, &rs->offset, o);
}
static void xr_projection(double fov, double aspect,
                          double near_, double far_,
                          double *m)
{
    double f = 1.0 / tan(fov / 2);
    memset(m, 0, 16 * sizeof(double));
    m[0] = f / aspect;
    m[5] = f;
    m[10] = (far_ + near_) / (near_ - far_);
    m[11] = -1;
    m[14] = 2 * far_ * near_ / (near_ - far_);
}

/* ---------- XRRigidTransform ---------- */
static JSValue xr_make_transform(JSContext *ctx,
                                 const struct xr_pose_d *pose)
{
    JSValue o = JS_NewObjectClass(ctx, xr_transform_id);
    struct xr_transform_obj *t;
    if (JS_IsException(o))
        return o;
    t = (struct xr_transform_obj *)calloc(1, sizeof(*t));
    if (!t) {
        JS_FreeValue(ctx, o);
        return JS_ThrowOutOfMemory(ctx);
    }
    t->pose = *pose;
    JS_SetOpaque(o, t);
    return o;
}
static struct xr_transform_obj *xr_transform_self(
    JSContext *ctx, JSValueConst t)
{
    (void)ctx;
    return (struct xr_transform_obj *)JS_GetOpaque(
        t, xr_transform_id);
}
static JSValue xr_tr_position(JSContext *ctx, JSValueConst t)
{
    struct xr_transform_obj *o = xr_transform_self(ctx, t);
    if (!o)
        return JS_UNDEFINED;
    return xr_point(ctx, o->pose.p[0], o->pose.p[1],
                    o->pose.p[2], 1);
}
static JSValue xr_tr_orientation(JSContext *ctx,
                                 JSValueConst t)
{
    struct xr_transform_obj *o = xr_transform_self(ctx, t);
    if (!o)
        return JS_UNDEFINED;
    return xr_point(ctx, o->pose.q[0], o->pose.q[1],
                    o->pose.q[2], o->pose.q[3]);
}
static JSValue xr_tr_matrix(JSContext *ctx, JSValueConst t)
{
    struct xr_transform_obj *o = xr_transform_self(ctx, t);
    double m[16];
    if (!o)
        return JS_UNDEFINED;
    xr_pose_matrix(&o->pose, m);
    return xr_f32_array(ctx, m, 16);
}
static JSValue xr_tr_inverse(JSContext *ctx, JSValueConst t)
{
    struct xr_transform_obj *o = xr_transform_self(ctx, t);
    struct xr_pose_d inv;
    if (!o)
        return JS_UNDEFINED;
    xr_pose_inv(&o->pose, &inv);
    return xr_make_transform(ctx, &inv);
}
static JSValue xr_transform_ctor(JSContext *ctx,
                                 JSValueConst new_target,
                                 int argc, JSValueConst *argv)
{
    struct xr_pose_d pose;
    double n;
    (void)new_target;
    xr_pose_identity(&pose);
    if (argc >= 1 && JS_IsObject(argv[0])) {
        pose.p[0] = xr_prop_num(ctx, argv[0], "x", 0);
        pose.p[1] = xr_prop_num(ctx, argv[0], "y", 0);
        pose.p[2] = xr_prop_num(ctx, argv[0], "z", 0);
    }
    if (argc >= 2 && JS_IsObject(argv[1])) {
        pose.q[0] = xr_prop_num(ctx, argv[1], "x", 0);
        pose.q[1] = xr_prop_num(ctx, argv[1], "y", 0);
        pose.q[2] = xr_prop_num(ctx, argv[1], "z", 0);
        pose.q[3] = xr_prop_num(ctx, argv[1], "w", 1);
        n = sqrt(pose.q[0] * pose.q[0] +
                 pose.q[1] * pose.q[1] +
                 pose.q[2] * pose.q[2] +
                 pose.q[3] * pose.q[3]);
        if (n > 0) {
            pose.q[0] /= n; pose.q[1] /= n;
            pose.q[2] /= n; pose.q[3] /= n;
        } else {
            pose.q[0] = pose.q[1] = pose.q[2] = 0;
            pose.q[3] = 1;
        }
    }
    return xr_make_transform(ctx, &pose);
}
static void xr_transform_finalizer(JSRuntime *rt, JSValue v)
{
    (void)rt;
    free(JS_GetOpaque(v, xr_transform_id));
}

/* ---------- XRPose / XRViewerPose / XRView ---------- */
static JSValue xr_make_pose(JSContext *ctx,
                            const struct xr_pose_d *pose,
                            int is_viewer,
                            const double *proj)
{
    JSValue o = JS_NewObjectClass(ctx, xr_pose_id);
    struct xr_pose_obj *p;
    if (JS_IsException(o))
        return o;
    p = (struct xr_pose_obj *)calloc(1, sizeof(*p));
    if (!p) {
        JS_FreeValue(ctx, o);
        return JS_ThrowOutOfMemory(ctx);
    }
    p->pose = *pose;
    p->is_viewer = is_viewer;
    if (proj) {
        memcpy(p->proj, proj, sizeof p->proj);
        p->has_proj = 1;
    }
    JS_SetOpaque(o, p);
    return o;
}
static struct xr_pose_obj *xr_pose_self(JSContext *ctx,
                                        JSValueConst t)
{
    struct xr_pose_obj *p;
    (void)ctx;
    /* XRViewerPose and XRView share the struct but are
       distinct classes */
    p = (struct xr_pose_obj *)JS_GetOpaque(t, xr_pose_id);
    if (!p)
        p = (struct xr_pose_obj *)JS_GetOpaque(t,
                                               xr_view_id);
    return p;
}
static JSValue xr_pose_transform(JSContext *ctx,
                                 JSValueConst t)
{
    struct xr_pose_obj *p = xr_pose_self(ctx, t);
    if (!p)
        return JS_UNDEFINED;
    return xr_make_transform(ctx, &p->pose);
}
static JSValue xr_pose_emulated(JSContext *ctx,
                                JSValueConst t)
{
    (void)t;
    /* simulated pose, no sensor - honestly true */
    return JS_NewBool(ctx, 1);
}
static JSValue xr_pose_views(JSContext *ctx, JSValueConst t)
{
    struct xr_pose_obj *p = xr_pose_self(ctx, t);
    JSValue arr, view;
    struct xr_pose_obj *vp;
    if (!p || !p->is_viewer)
        return JS_UNDEFINED;
    arr = JS_NewArray(ctx);
    view = JS_NewObjectClass(ctx, xr_view_id);
    vp = (struct xr_pose_obj *)calloc(1, sizeof(*vp));
    if (!vp) {
        JS_FreeValue(ctx, arr);
        JS_FreeValue(ctx, view);
        return JS_ThrowOutOfMemory(ctx);
    }
    *vp = *p;
    JS_SetOpaque(view, vp);
    JS_SetPropertyUint32(ctx, arr, 0, view);
    return arr;
}
static JSValue xr_view_eye(JSContext *ctx, JSValueConst t)
{
    (void)t;
    /* inline mono view */
    return JS_NewString(ctx, "none");
}
static JSValue xr_view_proj(JSContext *ctx, JSValueConst t)
{
    struct xr_pose_obj *p = xr_pose_self(ctx, t);
    if (!p || !p->has_proj)
        return JS_UNDEFINED;
    return xr_f32_array(ctx, p->proj, 16);
}
static JSValue xr_view_observer(JSContext *ctx,
                                JSValueConst t)
{
    (void)t;
    return JS_NewBool(ctx, 0);
}
static void xr_pose_finalizer(JSRuntime *rt, JSValue v)
{
    (void)rt;
    free(JS_GetOpaque(v, xr_pose_id));
    free(JS_GetOpaque(v, xr_view_id));
}

/* ---------- XRReferenceSpace ---------- */
static JSValue xr_make_refspace(JSContext *ctx, int type,
                                const struct xr_pose_d *offset)
{
    JSValue o = JS_NewObjectClass(ctx, xr_refspace_id);
    struct xr_refspace *rs;
    if (JS_IsException(o))
        return o;
    rs = (struct xr_refspace *)calloc(1, sizeof(*rs));
    if (!rs) {
        JS_FreeValue(ctx, o);
        return JS_ThrowOutOfMemory(ctx);
    }
    rs->type = type;
    if (offset)
        rs->offset = *offset;
    else
        xr_pose_identity(&rs->offset);
    JS_SetOpaque(o, rs);
    return o;
}
static JSValue xr_rs_offset(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    struct xr_refspace *rs =
        (struct xr_refspace *)JS_GetOpaque(t,
                                           xr_refspace_id);
    struct xr_transform_obj *tr;
    struct xr_pose_d off;
    if (!rs || argc < 1)
        return JS_ThrowTypeError(
            ctx, "getOffsetReferenceSpace needs a transform");
    tr = xr_transform_self(ctx, argv[0]);
    if (!tr)
        return JS_ThrowTypeError(
            ctx, "getOffsetReferenceSpace needs an "
                 "XRRigidTransform");
    xr_pose_mul(&rs->offset, &tr->pose, &off);
    return xr_make_refspace(ctx, rs->type, &off);
}
static JSValue xr_rs_bounds(JSContext *ctx, JSValueConst t)
{
    (void)t;
    return JS_NULL; /* not a bounded space */
}
static void xr_refspace_finalizer(JSRuntime *rt, JSValue v)
{
    (void)rt;
    free(JS_GetOpaque(v, xr_refspace_id));
}

/* ---------- XRFrame ---------- */
static struct xr_frame *xr_frame_self(JSContext *ctx,
                                      JSValueConst t)
{
    (void)ctx;
    return (struct xr_frame *)JS_GetOpaque(t, xr_frame_id);
}
static JSValue xr_frame_session(JSContext *ctx,
                                JSValueConst t)
{
    (void)t;
    if (!g_xr.active)
        return JS_NULL;
    return JS_DupValue(ctx, g_xr.session_val);
}
static JSValue xr_frame_predicted(JSContext *ctx,
                                  JSValueConst t)
{
    struct xr_frame *f = xr_frame_self(ctx, t);
    return JS_NewFloat64(ctx, f ? f->time_ms : 0);
}
static double xr_layer_aspect(JSContext *ctx)
{
    struct xr_layer *l;
    if (JS_IsUndefined(g_xr.base_layer))
        return 1;
    l = (struct xr_layer *)JS_GetOpaque(g_xr.base_layer,
                                        xr_layer_id);
    if (!l || l->h <= 0)
        return 1;
    return (double)l->w / (double)l->h;
}
static JSValue xr_frame_viewer_pose(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    struct xr_frame *f = xr_frame_self(ctx, t);
    struct xr_refspace *rs;
    struct xr_pose_d origin, viewer, inv, rel;
    double proj[16];
    if (!f || !f->valid)
        return xr_throw_dom(
            ctx, "InvalidStateError",
            "getViewerPose outside the animation frame");
    if (argc < 1 ||
        !(rs = (struct xr_refspace *)JS_GetOpaque(
              argv[0], xr_refspace_id)))
        return JS_ThrowTypeError(
            ctx, "getViewerPose needs an XRReferenceSpace");
    xr_space_origin(rs, f->time_ms, &origin);
    xr_viewer_pose(f->time_ms, &viewer);
    xr_pose_inv(&origin, &inv);
    xr_pose_mul(&inv, &viewer, &rel);
    xr_projection(g_xr.fov, xr_layer_aspect(ctx),
                  g_xr.depth_near, g_xr.depth_far, proj);
    return xr_make_pose(ctx, &rel, 1, proj);
}
static JSValue xr_frame_pose(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct xr_frame *f = xr_frame_self(ctx, t);
    struct xr_refspace *space, *base;
    struct xr_pose_d so, bo, inv, rel;
    if (!f || !f->valid)
        return xr_throw_dom(
            ctx, "InvalidStateError",
            "getPose outside the animation frame");
    if (argc < 2 ||
        !(space = (struct xr_refspace *)JS_GetOpaque(
              argv[0], xr_refspace_id)) ||
        !(base = (struct xr_refspace *)JS_GetOpaque(
              argv[1], xr_refspace_id)))
        return JS_ThrowTypeError(
            ctx, "getPose needs two XRReferenceSpaces");
    xr_space_origin(space, f->time_ms, &so);
    xr_space_origin(base, f->time_ms, &bo);
    xr_pose_inv(&bo, &inv);
    xr_pose_mul(&inv, &so, &rel);
    return xr_make_pose(ctx, &rel, 0, 0);
}
static void xr_frame_finalizer(JSRuntime *rt, JSValue v)
{
    (void)rt;
    free(JS_GetOpaque(v, xr_frame_id));
}

/* ---------- XRWebGLLayer ---------- */
static struct xr_layer *xr_layer_self(JSContext *ctx,
                                      JSValueConst t)
{
    (void)ctx;
    return (struct xr_layer *)JS_GetOpaque(t, xr_layer_id);
}
static JSValue xr_layer_ctor(JSContext *ctx,
                             JSValueConst new_target,
                             int argc, JSValueConst *argv)
{
    JSValue o, fbo, dbw, dbh;
    struct xr_layer *l;
    double scale = 1;
    int w, h;
    (void)new_target;
    if (argc < 2)
        return JS_ThrowTypeError(
            ctx, "XRWebGLLayer needs (session, glContext)");
    if (!g_xr.active || g_xr.ended ||
        !JS_IsObject(argv[0]))
        return xr_throw_dom(ctx, "InvalidStateError",
                            "no active XR session");
    if (!JS_IsObject(argv[1]))
        return JS_ThrowTypeError(
            ctx, "XRWebGLLayer needs a WebGL context");
    dbw = JS_GetPropertyStr(ctx, argv[1],
                            "drawingBufferWidth");
    dbh = JS_GetPropertyStr(ctx, argv[1],
                            "drawingBufferHeight");
    w = h = 0;
    if (!JS_IsException(dbw))
        JS_ToInt32(ctx, &w, dbw);
    if (!JS_IsException(dbh))
        JS_ToInt32(ctx, &h, dbh);
    JS_FreeValue(ctx, dbw);
    JS_FreeValue(ctx, dbh);
    if (w <= 0 || h <= 0)
        return JS_ThrowTypeError(
            ctx, "not a WebGL context (no drawing buffer)");
    if (argc >= 3 && JS_IsObject(argv[2]))
        scale = xr_prop_num(ctx, argv[2],
                            "framebufferScaleFactor", 1);
    if (!(scale > 0))
        scale = 1;
    if (scale > 2)
        scale = 2;
    w = (int)(w * scale + 0.5);
    h = (int)(h * scale + 0.5);
    if (w < 1)
        w = 1;
    if (h < 1)
        h = 1;
    if (w > 1024)
        w = 1024;
    if (h > 1024)
        h = 1024;
    fbo = webgl_xr_create_layer_fbo(ctx, argv[1], w, h);
    if (JS_IsNull(fbo) || JS_IsException(fbo)) {
        JS_FreeValue(ctx, fbo);
        return xr_throw_dom(ctx, "OperationError",
                            "layer framebuffer alloc failed");
    }
    o = JS_NewObjectClass(ctx, xr_layer_id);
    if (JS_IsException(o)) {
        JS_FreeValue(ctx, fbo);
        return o;
    }
    l = (struct xr_layer *)calloc(1, sizeof(*l));
    if (!l) {
        JS_FreeValue(ctx, fbo);
        JS_FreeValue(ctx, o);
        return JS_ThrowOutOfMemory(ctx);
    }
    l->gl = JS_DupValue(ctx, argv[1]);
    l->fbo = fbo;
    l->w = w;
    l->h = h;
    if (argc >= 3 && JS_IsObject(argv[2])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[2],
                                      "ignoreDepthValues");
        l->ignore_depth = JS_ToBool(ctx, v) > 0;
        JS_FreeValue(ctx, v);
    }
    JS_SetOpaque(o, l);
    js_host_marker("UI XR layer created");
    return o;
}
static JSValue xr_layer_framebuffer(JSContext *ctx,
                                    JSValueConst t)
{
    struct xr_layer *l = xr_layer_self(ctx, t);
    if (!l)
        return JS_NULL;
    return JS_DupValue(ctx, l->fbo);
}
static JSValue xr_layer_fbw(JSContext *ctx, JSValueConst t)
{
    struct xr_layer *l = xr_layer_self(ctx, t);
    return JS_NewInt32(ctx, l ? l->w : 0);
}
static JSValue xr_layer_fbh(JSContext *ctx, JSValueConst t)
{
    struct xr_layer *l = xr_layer_self(ctx, t);
    return JS_NewInt32(ctx, l ? l->h : 0);
}
static JSValue xr_layer_antialias(JSContext *ctx,
                                  JSValueConst t)
{
    (void)t;
    /* software raster, no MSAA layer - stated */
    return JS_NewBool(ctx, 0);
}
static JSValue xr_layer_ignore_depth(JSContext *ctx,
                                     JSValueConst t)
{
    struct xr_layer *l = xr_layer_self(ctx, t);
    return JS_NewBool(ctx, l ? l->ignore_depth : 0);
}
static JSValue xr_layer_foveation(JSContext *ctx,
                                  JSValueConst t)
{
    (void)t;
    return JS_NULL;
}
static JSValue xr_layer_viewport(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    struct xr_layer *l = xr_layer_self(ctx, t);
    JSValue o;
    (void)argc;
    (void)argv;
    if (!l)
        return JS_NULL;
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "x", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, o, "y", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, o, "width",
                      JS_NewInt32(ctx, l->w));
    JS_SetPropertyStr(ctx, o, "height",
                      JS_NewInt32(ctx, l->h));
    return o;
}
static JSValue xr_layer_native_scale(JSContext *ctx,
                                     JSValueConst t, int argc,
                                     JSValueConst *argv)
{
    (void)t;
    (void)argc;
    (void)argv;
    return JS_NewFloat64(ctx, 1);
}
static void xr_layer_finalizer(JSRuntime *rt, JSValue v)
{
    struct xr_layer *l =
        (struct xr_layer *)JS_GetOpaque(v, xr_layer_id);
    if (l) {
        /* context may already be gone at runtime teardown;
           JS_FreeValue on a dead context is the same
           pattern other modules avoid by end_page.  The
           values are released in xr_end_page when the
           layer is the base layer; here only free memory
           if the runtime is still the page's. */
        (void)rt;
        free(l);
    }
}

/* ---------- XRRenderState ---------- */
static JSValue xr_rsstate_base(JSContext *ctx,
                               JSValueConst t)
{
    (void)t;
    if (JS_IsUndefined(g_xr.base_layer))
        return JS_NULL;
    return JS_DupValue(ctx, g_xr.base_layer);
}
static JSValue xr_rsstate_near(JSContext *ctx,
                               JSValueConst t)
{
    (void)t;
    return JS_NewFloat64(ctx, g_xr.depth_near);
}
static JSValue xr_rsstate_far(JSContext *ctx,
                              JSValueConst t)
{
    (void)t;
    return JS_NewFloat64(ctx, g_xr.depth_far);
}
static JSValue xr_rsstate_fov(JSContext *ctx,
                              JSValueConst t)
{
    (void)t;
    return JS_NewFloat64(ctx, g_xr.fov);
}

/* ---------- XRSession ---------- */
static void xr_fire_end(JSContext *ctx)
{
    JSValue ev = JS_NewObject(ctx);
    int i;
    JS_SetPropertyStr(ctx, ev, "type",
                      JS_NewString(ctx, "end"));
    if (JS_IsFunction(ctx, g_xr.onend)) {
        JSValue r = JS_Call(ctx, g_xr.onend,
                            g_xr.session_val, 1, &ev);
        JS_FreeValue(ctx, r);
    }
    for (i = 0; i < g_xr.nlisteners; i++) {
        if (strcmp(g_xr.ltype[i], "end") == 0 &&
            JS_IsFunction(ctx, g_xr.lfn[i])) {
            JSValue r = JS_Call(ctx, g_xr.lfn[i],
                                g_xr.session_val, 1, &ev);
            JS_FreeValue(ctx, r);
        }
    }
    JS_FreeValue(ctx, ev);
}
static JSValue xr_session_end(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    int i;
    (void)t;
    (void)argc;
    (void)argv;
    if (!g_xr.active || g_xr.ended)
        return xr_reject_dom(ctx, "InvalidStateError",
                             "session already ended");
    g_xr.ended = 1;
    for (i = 0; i < XR_MAX_RAF; i++) {
        if (g_xr.raf[i].id) {
            JS_FreeValue(ctx, g_xr.raf[i].fn);
            g_xr.raf[i].id = 0;
        }
    }
    js_host_marker("UI XR session end");
    xr_fire_end(ctx);
    return xr_promise(ctx, JS_UNDEFINED, 0);
}
static JSValue xr_session_raf(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    int i;
    (void)t;
    if (!g_xr.active || g_xr.ended)
        return JS_NewInt32(ctx, 0);
    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_ThrowTypeError(
            ctx, "requestAnimationFrame needs a callback");
    for (i = 0; i < XR_MAX_RAF; i++)
        if (!g_xr.raf[i].id)
            break;
    if (i >= XR_MAX_RAF)
        return JS_NewInt32(ctx, 0);
    g_xr.raf[i].id = ++g_xr.raf_seq;
    g_xr.raf[i].fn = JS_DupValue(ctx, argv[0]);
    return JS_NewInt32(ctx, g_xr.raf[i].id);
}
static JSValue xr_session_cancel_raf(JSContext *ctx,
                                     JSValueConst t, int argc,
                                     JSValueConst *argv)
{
    int32_t id = 0;
    int i;
    (void)t;
    if (argc >= 1)
        JS_ToInt32(ctx, &id, argv[0]);
    for (i = 0; i < XR_MAX_RAF; i++) {
        if (g_xr.raf[i].id == id && id) {
            JS_FreeValue(ctx, g_xr.raf[i].fn);
            g_xr.raf[i].id = 0;
        }
    }
    return JS_UNDEFINED;
}
static JSValue xr_session_refspace(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    const char *type;
    JSValue r;
    (void)t;
    if (!g_xr.active || g_xr.ended)
        return xr_reject_dom(ctx, "InvalidStateError",
                             "session ended");
    if (argc < 1)
        return xr_promise(
            ctx, JS_NewString(ctx, "type required"), 1);
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    if (strcmp(type, "viewer") == 0 ||
        strcmp(type, "local") == 0) {
        r = xr_promise(ctx,
                       xr_make_refspace(
                           ctx, type[0] == 'v' ? 0 : 1, 0),
                       0);
    } else if (strcmp(type, "local-floor") == 0 ||
               strcmp(type, "bounded-floor") == 0 ||
               strcmp(type, "unbounded") == 0) {
        r = xr_reject_dom(ctx, "NotSupportedError",
                          "reference space not supported "
                          "(no tracking)");
    } else {
        JSValue e = JS_NewError(ctx);
        JS_SetPropertyStr(ctx, e, "name",
                          JS_NewString(ctx, "TypeError"));
        JS_SetPropertyStr(
            ctx, e, "message",
            JS_NewString(ctx, "unknown reference space"));
        r = xr_promise(ctx, e, 1);
    }
    JS_FreeCString(ctx, type);
    return r;
}
static JSValue xr_session_update_render_state(
    JSContext *ctx, JSValueConst t, int argc,
    JSValueConst *argv)
{
    JSValue v;
    (void)t;
    if (!g_xr.active || g_xr.ended)
        return xr_throw_dom(ctx, "InvalidStateError",
                            "session ended");
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_UNDEFINED;
    v = JS_GetPropertyStr(ctx, argv[0], "baseLayer");
    if (!JS_IsUndefined(v)) {
        if (JS_IsNull(v)) {
            if (!JS_IsUndefined(g_xr.base_layer))
                JS_FreeValue(ctx, g_xr.base_layer);
            g_xr.base_layer = JS_UNDEFINED;
        } else if (JS_GetOpaque(v, xr_layer_id)) {
            if (!JS_IsUndefined(g_xr.base_layer))
                JS_FreeValue(ctx, g_xr.base_layer);
            g_xr.base_layer = JS_DupValue(ctx, v);
        } else {
            JS_FreeValue(ctx, v);
            return JS_ThrowTypeError(
                ctx, "baseLayer must be an XRWebGLLayer");
        }
    }
    JS_FreeValue(ctx, v);
    g_xr.depth_near = xr_prop_num(ctx, argv[0], "depthNear",
                                  g_xr.depth_near);
    g_xr.depth_far = xr_prop_num(ctx, argv[0], "depthFar",
                                 g_xr.depth_far);
    g_xr.fov = xr_prop_num(ctx, argv[0],
                           "inlineVerticalFieldOfView",
                           g_xr.fov);
    if (!(g_xr.depth_near > 0))
        g_xr.depth_near = 0.1;
    if (!(g_xr.depth_far > g_xr.depth_near))
        g_xr.depth_far = 1000;
    if (!(g_xr.fov > 0.1 && g_xr.fov < 3.0))
        g_xr.fov = 1.5707963267948966;
    return JS_UNDEFINED;
}
static JSValue xr_session_render_state(JSContext *ctx,
                                       JSValueConst t)
{
    (void)t;
    return JS_NewObjectClass(ctx, xr_renderstate_id);
}
static JSValue xr_session_input_sources(JSContext *ctx,
                                        JSValueConst t)
{
    (void)t;
    /* no controllers/tracking - honest empty set */
    return JS_NewArray(ctx);
}
static JSValue xr_session_visibility(JSContext *ctx,
                                     JSValueConst t)
{
    (void)t;
    return JS_NewString(ctx,
                        g_xr.ended ? "hidden" : "visible");
}
static JSValue xr_session_blend(JSContext *ctx,
                                JSValueConst t)
{
    (void)t;
    return JS_NewString(ctx, "opaque");
}
static JSValue xr_session_interaction(JSContext *ctx,
                                      JSValueConst t)
{
    (void)t;
    return JS_NewString(ctx, "screen-space");
}
static JSValue xr_session_frame_rate(JSContext *ctx,
                                     JSValueConst t)
{
    (void)t;
    return JS_NULL;
}
static JSValue xr_session_supported_rates(JSContext *ctx,
                                          JSValueConst t)
{
    (void)t;
    return JS_NULL;
}
static JSValue xr_session_update_rate(JSContext *ctx,
                                      JSValueConst t, int argc,
                                      JSValueConst *argv)
{
    (void)t;
    (void)argc;
    (void)argv;
    return xr_reject_dom(ctx, "NotSupportedError",
                         "target frame rate is fixed");
}
static JSValue xr_session_add_listener(JSContext *ctx,
                                       JSValueConst t, int argc,
                                       JSValueConst *argv)
{
    const char *type;
    (void)t;
    if (argc < 2 || !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    if (g_xr.nlisteners < XR_MAX_LISTENERS) {
        int i = g_xr.nlisteners++;
        snprintf(g_xr.ltype[i], sizeof g_xr.ltype[i],
                 "%s", type);
        g_xr.lfn[i] = JS_DupValue(ctx, argv[1]);
    }
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static JSValue xr_session_remove_listener(JSContext *ctx,
                                          JSValueConst t,
                                          int argc,
                                          JSValueConst *argv)
{
    const char *type;
    int i;
    (void)t;
    if (argc < 2)
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    for (i = 0; i < g_xr.nlisteners; i++) {
        if (strcmp(g_xr.ltype[i], type) == 0) {
            /* identity compare via JS strict equality
               is not exposed; drop by type+slot order
               is a stated simplification */
            JS_FreeValue(ctx, g_xr.lfn[i]);
            g_xr.nlisteners--;
            if (i < g_xr.nlisteners) {
                memcpy(g_xr.ltype[i],
                       g_xr.ltype[g_xr.nlisteners],
                       sizeof g_xr.ltype[i]);
                g_xr.lfn[i] = g_xr.lfn[g_xr.nlisteners];
            }
            break;
        }
    }
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static JSValue xr_session_onend_get(JSContext *ctx,
                                    JSValueConst t)
{
    (void)t;
    if (JS_IsUndefined(g_xr.onend))
        return JS_NULL;
    return JS_DupValue(ctx, g_xr.onend);
}
static JSValue xr_session_onend_set(JSContext *ctx,
                                    JSValueConst t,
                                    JSValueConst v)
{
    (void)t;
    if (!JS_IsUndefined(g_xr.onend))
        JS_FreeValue(ctx, g_xr.onend);
    g_xr.onend = JS_IsFunction(ctx, v)
                     ? JS_DupValue(ctx, v)
                     : JS_UNDEFINED;
    return JS_UNDEFINED;
}
static JSValue xr_illegal_ctor(JSContext *ctx,
                               JSValueConst new_target,
                               int argc, JSValueConst *argv)
{
    (void)new_target;
    (void)argc;
    (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}

/* ---------- XRSystem ---------- */
static int xr_mode_kind(const char *mode)
{
    if (strcmp(mode, "inline") == 0)
        return 0;
    if (strcmp(mode, "immersive-vr") == 0 ||
        strcmp(mode, "immersive-ar") == 0)
        return 1;
    return -1;
}
static JSValue xr_system_supported(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    const char *mode;
    int kind;
    JSValue r;
    (void)t;
    if (argc < 1)
        return xr_promise(ctx, JS_NewBool(ctx, 0), 0);
    mode = JS_ToCString(ctx, argv[0]);
    if (!mode)
        return JS_EXCEPTION;
    kind = xr_mode_kind(mode);
    JS_FreeCString(ctx, mode);
    if (kind < 0) {
        JSValue e = JS_NewError(ctx);
        JS_SetPropertyStr(ctx, e, "name",
                          JS_NewString(ctx, "TypeError"));
        JS_SetPropertyStr(ctx, e, "message",
                          JS_NewString(ctx,
                                       "unknown XR mode"));
        r = xr_promise(ctx, e, 1);
    } else {
        /* inline true; immersive honestly false -
           no headset on this guest */
        r = xr_promise(ctx, JS_NewBool(ctx, kind == 0), 0);
    }
    return r;
}
extern int pp_allows(const char *feature); /* PERMPOL-S1 */
static JSValue xr_system_request(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    const char *mode;
    int kind;
    JSValue session;
    (void)t;
    if (argc < 1)
        return xr_reject_dom(ctx, "TypeError",
                             "mode required");
    mode = JS_ToCString(ctx, argv[0]);
    if (!mode)
        return JS_EXCEPTION;
    kind = xr_mode_kind(mode);
    JS_FreeCString(ctx, mode);
    if (kind < 0)
        return xr_reject_dom(ctx, "TypeError",
                             "unknown XR mode");
    if (!pp_allows("xr-spatial-tracking"))
        return xr_reject_dom(
            ctx, "NotAllowedError",
            "xr-spatial-tracking blocked by "
            "Permissions Policy");
    if (kind == 1)
        return xr_reject_dom(
            ctx, "NotSupportedError",
            "immersive XR needs a headset (real-device "
            "line); inline only here");
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue req = JS_GetPropertyStr(ctx, argv[1],
                                        "requiredFeatures");
        if (JS_IsObject(req)) {
            JSValue lenv = JS_GetPropertyStr(ctx, req,
                                             "length");
            int32_t len = 0, i;
            JS_ToInt32(ctx, &len, lenv);
            JS_FreeValue(ctx, lenv);
            for (i = 0; i < len; i++) {
                JSValue f = JS_GetPropertyUint32(
                    ctx, req, (uint32_t)i);
                const char *fs = JS_ToCString(ctx, f);
                int bad = fs &&
                    strcmp(fs, "viewer") != 0 &&
                    strcmp(fs, "local") != 0;
                if (fs)
                    JS_FreeCString(ctx, fs);
                JS_FreeValue(ctx, f);
                if (bad) {
                    JS_FreeValue(ctx, req);
                    return xr_reject_dom(
                        ctx, "NotSupportedError",
                        "required feature not supported");
                }
            }
        }
        JS_FreeValue(ctx, req);
    }
    if (g_xr.active && !g_xr.ended)
        return xr_reject_dom(ctx, "InvalidStateError",
                             "an XR session is already "
                             "active");
    /* fresh session state */
    {
        int i;
        for (i = 0; i < g_xr.nlisteners; i++)
            JS_FreeValue(ctx, g_xr.lfn[i]);
        g_xr.nlisteners = 0;
        if (!JS_IsUndefined(g_xr.onend))
            JS_FreeValue(ctx, g_xr.onend);
        g_xr.onend = JS_UNDEFINED;
        if (!JS_IsUndefined(g_xr.base_layer))
            JS_FreeValue(ctx, g_xr.base_layer);
        g_xr.base_layer = JS_UNDEFINED;
        if (g_xr.active)
            JS_FreeValue(ctx, g_xr.session_val);
    }
    memset(g_xr.raf, 0, sizeof g_xr.raf);
    g_xr.active = 1;
    g_xr.ended = 0;
    g_xr.depth_near = 0.1;
    g_xr.depth_far = 1000;
    g_xr.fov = 1.5707963267948966; /* pi/2 */
    g_xr.t0 = js_host_millis();
    g_xr.last_frame = 0;
    session = JS_NewObjectClass(ctx, xr_session_id);
    if (JS_IsException(session)) {
        g_xr.active = 0;
        return session;
    }
    g_xr.session_val = JS_DupValue(ctx, session);
    js_host_marker("UI XR session inline");
    return xr_promise(ctx, session, 0);
}
static JSValue xr_system_add_listener(JSContext *ctx,
                                      JSValueConst t, int argc,
                                      JSValueConst *argv)
{
    /* devicechange never fires (no device) - accept
       and drop, stated */
    (void)t;
    (void)argc;
    (void)argv;
    return JS_UNDEFINED;
}
static JSValue xr_make_xr_compatible(JSContext *ctx,
                                     JSValueConst t, int argc,
                                     JSValueConst *argv)
{
    (void)t;
    (void)argc;
    (void)argv;
    /* inline layer works with any WebGL context here */
    return xr_promise(ctx, JS_UNDEFINED, 0);
}

/* ---------- frame pump ---------- */
struct xr_dispatch {
    JSValue fns[XR_MAX_RAF];
    int n;
    double time_ms;
};
static void xr_dispatch_body(void *arg)
{
    struct xr_dispatch *d = (struct xr_dispatch *)arg;
    JSContext *ctx = g_xr_ctx;
    JSValue frame_val, args[2];
    struct xr_frame *f;
    int i;
    if (!ctx || !g_xr.active || g_xr.ended) {
        for (i = 0; i < d->n; i++)
            JS_FreeValue(ctx, d->fns[i]);
        return;
    }
    frame_val = JS_NewObjectClass(ctx, xr_frame_id);
    f = (struct xr_frame *)calloc(1, sizeof(*f));
    if (!f) {
        JS_FreeValue(ctx, frame_val);
        for (i = 0; i < d->n; i++)
            JS_FreeValue(ctx, d->fns[i]);
        return;
    }
    f->valid = 1;
    f->time_ms = d->time_ms;
    JS_SetOpaque(frame_val, f);
    args[0] = JS_NewFloat64(ctx, d->time_ms);
    args[1] = frame_val;
    for (i = 0; i < d->n; i++) {
        JSValue r;
        if (g_xr.ended)
            break;
        r = JS_Call(ctx, d->fns[i], g_xr.session_val, 2,
                    args);
        if (JS_IsException(r)) {
            JSValue e = JS_GetException(ctx);
            JSValue m = JS_GetPropertyStr(ctx, e,
                                          "message");
            const char *ms = JS_ToCString(ctx, m);
            char buf[160];
            snprintf(buf, sizeof buf, "UI XR frame error %s",
                     ms ? ms : "?");
            js_host_marker(buf);
            if (ms)
                JS_FreeCString(ctx, ms);
            JS_FreeValue(ctx, m);
            JS_FreeValue(ctx, e);
        }
        JS_FreeValue(ctx, r);
    }
    for (i = 0; i < d->n; i++)
        JS_FreeValue(ctx, d->fns[i]);
    f->valid = 0;
    /* composite the base layer onto the canvas */
    if (!g_xr.ended && !JS_IsUndefined(g_xr.base_layer)) {
        struct xr_layer *l = (struct xr_layer *)
            JS_GetOpaque(g_xr.base_layer, xr_layer_id);
        if (l)
            webgl_xr_composite(ctx, l->gl, l->fbo);
    }
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, frame_val);
}
void xr_tick(void)
{
    struct xr_dispatch d;
    u64 now;
    int i;
    if (!g_xr_ctx || !g_xr.active || g_xr.ended)
        return;
    d.n = 0;
    for (i = 0; i < XR_MAX_RAF; i++)
        if (g_xr.raf[i].id)
            d.n++;
    if (!d.n)
        return;
    now = js_host_millis();
    if (g_xr.last_frame && now - g_xr.last_frame < 16)
        return;
    g_xr.last_frame = now;
    d.n = 0;
    for (i = 0; i < XR_MAX_RAF; i++) {
        if (g_xr.raf[i].id) {
            d.fns[d.n++] = g_xr.raf[i].fn;
            g_xr.raf[i].id = 0;
        }
    }
    d.time_ms = (double)(now - g_xr.t0);
    js_burst_call(xr_dispatch_body, &d);
}
void xr_end_page(void)
{
    int i;
    if (g_xr_ctx) {
        for (i = 0; i < XR_MAX_RAF; i++)
            if (g_xr.raf[i].id)
                JS_FreeValue(g_xr_ctx, g_xr.raf[i].fn);
        for (i = 0; i < g_xr.nlisteners; i++)
            JS_FreeValue(g_xr_ctx, g_xr.lfn[i]);
        if (!JS_IsUndefined(g_xr.onend))
            JS_FreeValue(g_xr_ctx, g_xr.onend);
        if (!JS_IsUndefined(g_xr.base_layer)) {
            struct xr_layer *l = (struct xr_layer *)
                JS_GetOpaque(g_xr.base_layer, xr_layer_id);
            if (l) {
                JS_FreeValue(g_xr_ctx, l->gl);
                JS_FreeValue(g_xr_ctx, l->fbo);
                l->gl = JS_UNDEFINED;
                l->fbo = JS_UNDEFINED;
            }
            JS_FreeValue(g_xr_ctx, g_xr.base_layer);
        }
        if (g_xr.active)
            JS_FreeValue(g_xr_ctx, g_xr.session_val);
    }
    memset(&g_xr, 0, sizeof g_xr);
    g_xr.base_layer = JS_UNDEFINED;
    g_xr.onend = JS_UNDEFINED;
    g_xr_ctx = 0;
}
void *xr_live_table(int *size)
{
    *size = (int)sizeof g_xr;
    return &g_xr;
}

/* ---------- install ---------- */
static void xr_install_class(JSContext *ctx, JSRuntime *rt,
                             JSValue glob, JSClassID *id,
                             const char *name,
                             JSClassFinalizer *fin,
                             const JSCFunctionListEntry *funcs,
                             int nfuncs, int illegal_ctor)
{
    JSClassDef def;
    JSValue proto;
    JS_NewClassID(id);
    memset(&def, 0, sizeof def);
    def.class_name = name;
    def.finalizer = fin;
    JS_NewClass(rt, *id, &def);
    proto = JS_NewObject(ctx);
    if (funcs)
        JS_SetPropertyFunctionList(ctx, proto, funcs,
                                   nfuncs);
    JS_SetClassProto(ctx, *id, proto);
    if (illegal_ctor) {
        JSValue ctor = JS_NewCFunction2(
            ctx, xr_illegal_ctor, name, 0,
            JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        JS_SetPropertyStr(ctx, glob, name, ctor);
    }
}
void xr_install(JSContext *ctx, JSRuntime *rt, JSValue glob,
                JSValue nav)
{
    static const JSCFunctionListEntry system_funcs[] = {
        JS_CFUNC_DEF("isSessionSupported", 1,
                     xr_system_supported),
        JS_CFUNC_DEF("requestSession", 1,
                     xr_system_request),
        JS_CFUNC_DEF("addEventListener", 2,
                     xr_system_add_listener),
        JS_CFUNC_DEF("removeEventListener", 2,
                     xr_system_add_listener),
    };
    static const JSCFunctionListEntry session_funcs[] = {
        JS_CFUNC_DEF("requestAnimationFrame", 1,
                     xr_session_raf),
        JS_CFUNC_DEF("cancelAnimationFrame", 1,
                     xr_session_cancel_raf),
        JS_CFUNC_DEF("requestReferenceSpace", 1,
                     xr_session_refspace),
        JS_CFUNC_DEF("updateRenderState", 1,
                     xr_session_update_render_state),
        JS_CFUNC_DEF("end", 0, xr_session_end),
        JS_CFUNC_DEF("addEventListener", 2,
                     xr_session_add_listener),
        JS_CFUNC_DEF("removeEventListener", 2,
                     xr_session_remove_listener),
        JS_CFUNC_DEF("updateTargetFrameRate", 1,
                     xr_session_update_rate),
        JS_CGETSET_DEF("renderState",
                       xr_session_render_state, 0),
        JS_CGETSET_DEF("inputSources",
                       xr_session_input_sources, 0),
        JS_CGETSET_DEF("visibilityState",
                       xr_session_visibility, 0),
        JS_CGETSET_DEF("environmentBlendMode",
                       xr_session_blend, 0),
        JS_CGETSET_DEF("interactionMode",
                       xr_session_interaction, 0),
        JS_CGETSET_DEF("frameRate", xr_session_frame_rate,
                       0),
        JS_CGETSET_DEF("supportedFrameRates",
                       xr_session_supported_rates, 0),
        JS_CGETSET_DEF("onend", xr_session_onend_get,
                       xr_session_onend_set),
    };
    static const JSCFunctionListEntry refspace_funcs[] = {
        JS_CFUNC_DEF("getOffsetReferenceSpace", 1,
                     xr_rs_offset),
        JS_CGETSET_DEF("boundsGeometry", xr_rs_bounds, 0),
    };
    static const JSCFunctionListEntry frame_funcs[] = {
        JS_CFUNC_DEF("getViewerPose", 1,
                     xr_frame_viewer_pose),
        JS_CFUNC_DEF("getPose", 2, xr_frame_pose),
        JS_CGETSET_DEF("session", xr_frame_session, 0),
        JS_CGETSET_DEF("predictedDisplayTime",
                       xr_frame_predicted, 0),
    };
    static const JSCFunctionListEntry pose_funcs[] = {
        JS_CGETSET_DEF("transform", xr_pose_transform, 0),
        JS_CGETSET_DEF("emulatedPosition",
                       xr_pose_emulated, 0),
        JS_CGETSET_DEF("views", xr_pose_views, 0),
    };
    static const JSCFunctionListEntry view_funcs[] = {
        JS_CGETSET_DEF("eye", xr_view_eye, 0),
        JS_CGETSET_DEF("projectionMatrix", xr_view_proj,
                       0),
        JS_CGETSET_DEF("transform", xr_pose_transform, 0),
        JS_CGETSET_DEF("isFirstPersonObserver",
                       xr_view_observer, 0),
    };
    static const JSCFunctionListEntry transform_funcs[] = {
        JS_CGETSET_DEF("position", xr_tr_position, 0),
        JS_CGETSET_DEF("orientation", xr_tr_orientation,
                       0),
        JS_CGETSET_DEF("matrix", xr_tr_matrix, 0),
        JS_CGETSET_DEF("inverse", xr_tr_inverse, 0),
    };
    static const JSCFunctionListEntry layer_funcs[] = {
        JS_CFUNC_DEF("getViewport", 1, xr_layer_viewport),
        JS_CGETSET_DEF("framebuffer", xr_layer_framebuffer,
                       0),
        JS_CGETSET_DEF("framebufferWidth", xr_layer_fbw,
                       0),
        JS_CGETSET_DEF("framebufferHeight", xr_layer_fbh,
                       0),
        JS_CGETSET_DEF("antialias", xr_layer_antialias, 0),
        JS_CGETSET_DEF("ignoreDepthValues",
                       xr_layer_ignore_depth, 0),
        JS_CGETSET_DEF("fixedFoveation",
                       xr_layer_foveation, 0),
    };
    static const JSCFunctionListEntry renderstate_funcs[] = {
        JS_CGETSET_DEF("baseLayer", xr_rsstate_base, 0),
        JS_CGETSET_DEF("depthNear", xr_rsstate_near, 0),
        JS_CGETSET_DEF("depthFar", xr_rsstate_far, 0),
        JS_CGETSET_DEF("inlineVerticalFieldOfView",
                       xr_rsstate_fov, 0),
    };
    JSValue system, ctor, proto;
    const char *gl_names[2] = { "WebGLRenderingContext",
                                "WebGL2RenderingContext" };
    int i;

    g_xr_ctx = ctx;
    memset(&g_xr, 0, sizeof g_xr);
    g_xr.base_layer = JS_UNDEFINED;
    g_xr.onend = JS_UNDEFINED;

    xr_install_class(ctx, rt, glob, &xr_system_id,
                     "XRSystem", 0, system_funcs,
                     (int)(sizeof system_funcs /
                           sizeof system_funcs[0]),
                     1);
    xr_install_class(ctx, rt, glob, &xr_session_id,
                     "XRSession", 0, session_funcs,
                     (int)(sizeof session_funcs /
                           sizeof session_funcs[0]),
                     1);
    xr_install_class(ctx, rt, glob, &xr_refspace_id,
                     "XRReferenceSpace",
                     xr_refspace_finalizer, refspace_funcs,
                     (int)(sizeof refspace_funcs /
                           sizeof refspace_funcs[0]),
                     1);
    xr_install_class(ctx, rt, glob, &xr_frame_id, "XRFrame",
                     xr_frame_finalizer, frame_funcs,
                     (int)(sizeof frame_funcs /
                           sizeof frame_funcs[0]),
                     1);
    xr_install_class(ctx, rt, glob, &xr_pose_id,
                     "XRViewerPose", xr_pose_finalizer,
                     pose_funcs,
                     (int)(sizeof pose_funcs /
                           sizeof pose_funcs[0]),
                     1);
    xr_install_class(ctx, rt, glob, &xr_view_id, "XRView",
                     xr_pose_finalizer, view_funcs,
                     (int)(sizeof view_funcs /
                           sizeof view_funcs[0]),
                     1);
    /* XRRigidTransform: real constructor */
    xr_install_class(ctx, rt, glob, &xr_transform_id,
                     "XRRigidTransform",
                     xr_transform_finalizer,
                     transform_funcs,
                     (int)(sizeof transform_funcs /
                           sizeof transform_funcs[0]),
                     0);
    proto = JS_GetClassProto(ctx, xr_transform_id);
    ctor = JS_NewCFunction2(ctx, xr_transform_ctor,
                            "XRRigidTransform", 0,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, proto));
    JS_SetPropertyStr(ctx, glob, "XRRigidTransform", ctor);
    JS_FreeValue(ctx, proto);
    /* XRWebGLLayer: real constructor + static */
    xr_install_class(ctx, rt, glob, &xr_layer_id,
                     "XRWebGLLayer", xr_layer_finalizer,
                     layer_funcs,
                     (int)(sizeof layer_funcs /
                           sizeof layer_funcs[0]),
                     0);
    proto = JS_GetClassProto(ctx, xr_layer_id);
    ctor = JS_NewCFunction2(ctx, xr_layer_ctor,
                            "XRWebGLLayer", 2,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, proto));
    JS_SetPropertyStr(
        ctx, ctor, "getNativeFramebufferScaleFactor",
        JS_NewCFunction(ctx, xr_layer_native_scale,
                        "getNativeFramebufferScaleFactor",
                        1));
    JS_SetPropertyStr(ctx, glob, "XRWebGLLayer", ctor);
    JS_FreeValue(ctx, proto);
    xr_install_class(ctx, rt, glob, &xr_renderstate_id,
                     "XRRenderState", 0, renderstate_funcs,
                     (int)(sizeof renderstate_funcs /
                           sizeof renderstate_funcs[0]),
                     1);

    system = JS_NewObjectClass(ctx, xr_system_id);
    JS_SetPropertyStr(ctx, system, "ondevicechange",
                      JS_NULL);
    JS_SetPropertyStr(ctx, nav, "xr", system);

    /* WebGLRenderingContext.makeXRCompatible */
    for (i = 0; i < 2; i++) {
        JSValue glctor = JS_GetPropertyStr(ctx, glob,
                                           gl_names[i]);
        if (JS_IsObject(glctor)) {
            JSValue glproto = JS_GetPropertyStr(
                ctx, glctor, "prototype");
            if (JS_IsObject(glproto))
                JS_SetPropertyStr(
                    ctx, glproto, "makeXRCompatible",
                    JS_NewCFunction(ctx,
                                    xr_make_xr_compatible,
                                    "makeXRCompatible", 0));
            JS_FreeValue(ctx, glproto);
        }
        JS_FreeValue(ctx, glctor);
    }
}
