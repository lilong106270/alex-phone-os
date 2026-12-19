/* waudio.c - WAUDIO-S1: Web Audio API subset.
 *
 * JS bindings over the waudio.h DSP core (shared with
 * the host test).  BUILD_UI float group only.
 *
 * Stated scope / deviations:
 *   - Realtime AudioContext runs at the virtio-snd pipe
 *     rate: sampleRate 8000, mono S16 out (stereo graph
 *     downmixed (L+R)/2, master volume applied).  A
 *     requested sampleRate other than 8000 is accepted
 *     and reported as 8000 (the pipe cannot do more).
 *   - No autoplay policy: a new AudioContext starts
 *     'running' (the media elements' stated rule).
 *   - The TX pipe is single-owner: while <audio>/<video>
 *     (mode 6), alarm/beep or another context holds it,
 *     rendering pauses (currentTime freezes) and resumes
 *     when the pipe frees - stated, marker-logged.
 *   - Render-ahead is 3 TX periods (1.5 s); suspend /
 *     tab-switch discards the buffered-ahead audio, so
 *     resume may skip up to that much (stated).
 *   - OfflineAudioContext renders synchronously in
 *     startRendering()/resume(); suspend(time) pauses
 *     at the first block boundary >= time.
 *   - decodeAudioData uses the existing decoders
 *     (WAV/MP3/Opus/Vorbis/FLAC/AAC) downmixed to mono
 *     at the context rate, capped 120 s - stated.
 *   - Caps: 4 live contexts/page (finished offline /
 *     closed realtime slots recycle, generation-guarded;
 *     1 realtime on the pipe),
 *     96 nodes/context, buffer <= 120 s, convolver IR
 *     <= 16384 frames, delay <= 10 s.
 *   - Absent: AudioWorklet, MediaStream/MediaElement
 *     sources, ScriptProcessor.  HRTF panning renders
 *     as equal-power (stated in waudio.h).
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>
#include "quickjs.h"
#include "waudio.h"
#include "mediadec.h"

typedef unsigned long long u64;
extern u64 js_host_millis(void);
extern void js_host_marker(const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);
/* ui.c virtio-snd bridge (TX mode 7) */
extern int waudio_host_present(void);
extern int waudio_host_begin(const short *buf, int nperiods);
extern int waudio_host_played(void); /* periods done, -1 */
extern void waudio_host_stop(void);
extern int waudio_host_vol_amp(void); /* 0..12000 */

#define WA_MAX_CTX 4
#define WA_PERIOD_SAMPLES 4000 /* SND_PERIOD 8000 bytes */
#define WA_RING_PERIODS 8
#define WA_AHEAD_PERIODS 3

struct wa_js_node {
    struct wa_node *n;
    int ctx_idx;
    int gen;
    JSValue self;
    JSValue param_obj[8];
    JSValue buffer_obj;   /* bufsrc/convolver buffer */
    JSValue onended;
    JSValue listeners[4];
    int nlisteners;
};
struct wa_js_param {
    struct wa_param *p;
    struct wa_js_node *node; /* NULL for listener */
    int ctx_idx;
    int gen;
};
struct wa_js_buffer {
    struct wa_buffer *b;
    JSValue chan_obj[2];
};
struct wa_js_wave {
    float *real, *imag;
    int len, normalize;
};
struct wa_js_ctxref {
    int idx;
    int gen;
};

struct wa_ctx_slot {
    int used, offline;
    int gen; /* bumped on recycle; stale wrappers
                (ctx/node/param/listener) check it */
    struct wa_ctx *ctx;
    int state; /* 0 running 1 suspended 2 closed */
    JSValue self, dest_obj, listener_obj;
    JSValue onstatechange;
    JSValue listeners[4];
    int nlisteners;
    /* realtime */
    long long rendered_periods;
    long long played_base;   /* periods played at begin */
    long long time_base;     /* periods before this ring
                                epoch (align resets) */
    int tx_on;
    int tab_suspended;
    /* block staging into period ring */
    float blk[2][WA_BLOCK];
    int blk_pos;             /* samples consumed of blk */
    long long samples_rendered;
    /* offline */
    int off_channels, off_length;
    struct wa_buffer *off_buf;
    int off_started, off_done;
    double suspend_at[4];
    JSValue suspend_prom[4]; /* resolve fns */
    int nsuspend;
    JSValue complete_resolve;
    JSValue oncomplete;
};
static struct {
    JSContext *ctx;
    struct wa_ctx_slot ctxs[WA_MAX_CTX];
} W;
static short wa_ring[WA_RING_PERIODS][WA_PERIOD_SAMPLES];

void *waudio_live_table(int *size)
{
    *size = (int)sizeof W;
    return &W;
}

static JSClassID wa_ctx_class, wa_offctx_class,
    wa_node_class, wa_param_class, wa_buffer_class,
    wa_listener_class, wa_wave_class;
static JSClassID wa_sub_class[16];
static int wa_classes_ready;
static const char *wa_sub_name[16] = {
    "AudioDestinationNode", "GainNode", "OscillatorNode",
    "AudioBufferSourceNode", "BiquadFilterNode",
    "DelayNode", "ConvolverNode", "AnalyserNode",
    "DynamicsCompressorNode", "StereoPannerNode",
    "PannerNode", "ConstantSourceNode", "WaveShaperNode",
    "ChannelSplitterNode", "ChannelMergerNode", 0
};

static void wa_marker(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    js_host_marker(buf);
}

static JSValue wa_dom_error(JSContext *ctx, const char *name,
                            const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return e;
}
static JSValue wa_throw(JSContext *ctx, const char *name,
                        const char *msg)
{
    return JS_Throw(ctx, wa_dom_error(ctx, name, msg));
}

static JSValue wa_promise(JSContext *ctx, int ok,
                          JSValue val)
{
    JSValue fns[2], prom;
    prom = JS_NewPromiseCapability(ctx, fns);
    if (JS_IsException(prom))
        return prom;
    JS_Call(ctx, fns[ok ? 0 : 1], JS_UNDEFINED, 1, &val);
    JS_FreeValue(ctx, fns[0]);
    JS_FreeValue(ctx, fns[1]);
    JS_FreeValue(ctx, val);
    return prom;
}

static double wa_num(JSContext *ctx, JSValueConst v,
                     double dflt)
{
    double d;
    if (JS_IsUndefined(v) || JS_ToFloat64(ctx, &d, v) != 0)
        return dflt;
    return d;
}
static int wa_int(JSContext *ctx, JSValueConst v, int dflt)
{
    return (int)wa_num(ctx, v, dflt);
}
static const char *wa_str(JSContext *ctx, JSValueConst v,
                          const char *dflt)
{
    const char *s;
    if (JS_IsUndefined(v))
        return dflt;
    s = JS_ToCString(ctx, v);
    return s ? s : dflt; /* caller frees when != dflt */
}

/* ---------- event dispatch (burst context) ---------- */
struct wa_ev_job {
    int ctx_idx;
    struct wa_js_node *node; /* NULL = context event */
    char type[24];
    JSValue extra;           /* rendered buffer etc */
};
static void wa_dispatch_body(void *arg)
{
    struct wa_ev_job *job = arg;
    JSContext *ctx = W.ctx;
    struct wa_ctx_slot *slot;
    JSValue target, event, handler;
    JSValue *lst;
    int nlst, i;
    char onname[32];
    if (!ctx || job->ctx_idx < 0 ||
        job->ctx_idx >= WA_MAX_CTX)
        goto done;
    slot = &W.ctxs[job->ctx_idx];
    if (!slot->used)
        goto done;
    if (job->node) {
        target = JS_DupValue(ctx, job->node->self);
        handler = job->node->onended;
        lst = job->node->listeners;
        nlst = job->node->nlisteners;
    } else {
        target = JS_DupValue(ctx, slot->self);
        handler = strcmp(job->type, "complete") == 0
                      ? slot->oncomplete
                      : slot->onstatechange;
        lst = slot->listeners;
        nlst = slot->nlisteners;
    }
    event = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, event, "type",
                      JS_NewString(ctx, job->type));
    JS_SetPropertyStr(ctx, event, "target",
                      JS_DupValue(ctx, target));
    JS_SetPropertyStr(ctx, event, "currentTarget",
                      JS_DupValue(ctx, target));
    if (!JS_IsUndefined(job->extra))
        JS_SetPropertyStr(ctx, event, "renderedBuffer",
                          JS_DupValue(ctx, job->extra));
    snprintf(onname, sizeof onname, "on%s", job->type);
    (void)onname;
    if (JS_IsFunction(ctx, handler))
        JS_FreeValue(ctx, JS_Call(ctx, handler, target, 1,
                                  &event));
    for (i = 0; i < nlst; i++)
        if (JS_IsFunction(ctx, lst[i]))
            JS_FreeValue(ctx, JS_Call(ctx, lst[i], target,
                                      1, &event));
    JS_FreeValue(ctx, event);
    JS_FreeValue(ctx, target);
done:
    if (!JS_IsUndefined(job->extra) && W.ctx)
        JS_FreeValue(W.ctx, job->extra);
    free(job);
}
/* Events fire two ways: from host context (waudio_tick
   pump: ended) they must enter JS through js_burst_call
   (stack switch); from inside a JS-called method
   (suspend/resume/close/startRendering) the burst stack
   switch would overwrite the live JS frames, so dispatch
   directly - a nested JS_Call from a C callback is the
   ordinary QuickJS pattern. */
static int wa_host_ctx;
static void wa_fire(int ctx_idx, struct wa_js_node *node,
                    const char *type, JSValue extra)
{
    struct wa_ev_job *job = calloc(1, sizeof *job);
    if (!job)
        return;
    job->ctx_idx = ctx_idx;
    job->node = node;
    snprintf(job->type, sizeof job->type, "%s", type);
    job->extra = extra;
    if (wa_host_ctx)
        js_burst_call(wa_dispatch_body, job);
    else
        wa_dispatch_body(job);
}

/* check ended sources; called from tick + offline end */
static void wa_check_ended(int ctx_idx)
{
    struct wa_ctx_slot *slot = &W.ctxs[ctx_idx];
    int i;
    if (!slot->used || !slot->ctx)
        return;
    for (i = 0; i < slot->ctx->nnodes; i++) {
        struct wa_node *n = slot->ctx->nodes[i];
        if (n->ended && !n->ended_fired && n->user) {
            n->ended_fired = 1;
            wa_fire(ctx_idx,
                    (struct wa_js_node *)n->user,
                    "ended", JS_UNDEFINED);
        }
    }
}

/* ---------- AudioParam ---------- */
static struct wa_js_param *wa_param_unwrap(JSValueConst v)
{
    struct wa_js_param *jp = (struct wa_js_param *)
        JS_GetOpaque(v, wa_param_class);
    if (!jp)
        return 0;
    if (jp->ctx_idx < 0 || jp->ctx_idx >= WA_MAX_CTX ||
        !W.ctxs[jp->ctx_idx].used ||
        W.ctxs[jp->ctx_idx].gen != jp->gen)
        return 0;
    return jp;
}
static JSValue wa_param_wrap(JSContext *ctx,
                             struct wa_param *p,
                             struct wa_js_node *node,
                             int ctx_idx)
{
    struct wa_js_param *jp = calloc(1, sizeof *jp);
    JSValue o;
    if (!jp)
        return JS_ThrowOutOfMemory(ctx);
    jp->p = p;
    jp->node = node;
    jp->ctx_idx = ctx_idx;
    jp->gen = W.ctxs[ctx_idx].gen;
    o = JS_NewObjectClass(ctx, wa_param_class);
    if (JS_IsException(o)) {
        free(jp);
        return o;
    }
    JS_SetOpaque(o, jp);
    return o;
}
static void wa_param_finalizer(JSRuntime *rt, JSValue val)
{
    free(JS_GetOpaque(val, wa_param_class));
    (void)rt;
}
static JSValue wa_param_value_get(JSContext *ctx,
                                  JSValueConst this_val)
{
    struct wa_js_param *jp = wa_param_unwrap(this_val);
    struct wa_ctx_slot *slot;
    double t, v;
    if (!jp)
        return JS_UNDEFINED;
    slot = &W.ctxs[jp->ctx_idx];
    t = slot->ctx ? slot->ctx->time : 0;
    v = wa_param_at(jp->p, t);
    return JS_NewFloat64(ctx, wa_clamp_param(jp->p, v));
}
static JSValue wa_param_value_set(JSContext *ctx,
                                  JSValueConst this_val,
                                  JSValueConst val)
{
    struct wa_js_param *jp = wa_param_unwrap(this_val);
    double d;
    if (!jp || JS_ToFloat64(ctx, &d, val) != 0)
        return JS_EXCEPTION;
    jp->p->value = wa_clamp_param(jp->p, d);
    return JS_UNDEFINED;
}
static JSValue wa_param_method(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv,
                               int magic)
{
    struct wa_js_param *jp = wa_param_unwrap(this_val);
    struct wa_ctx_slot *slot;
    double now, value, time, extra;
    int rc = 0;
    if (!jp)
        return JS_UNDEFINED;
    slot = &W.ctxs[jp->ctx_idx];
    now = slot->ctx ? slot->ctx->time : 0;
    value = argc > 0 ? wa_num(ctx, argv[0], 0) : 0;
    time = argc > 1 ? wa_num(ctx, argv[1], now) : now;
    extra = argc > 2 ? wa_num(ctx, argv[2], 0) : 0;
    switch (magic) {
    case 0: /* setValueAtTime */
        rc = wa_param_add(jp->p, WA_EV_SET, value, time,
                          0, 0, 0, 0, now);
        break;
    case 1: /* linearRampToValueAtTime */
        rc = wa_param_add(jp->p, WA_EV_LINEAR, value, time,
                          0, 0, 0, 0, now);
        break;
    case 2: /* exponentialRampToValueAtTime */
        if (value == 0)
            return wa_throw(ctx, "RangeError",
                            "exponential ramp to 0");
        rc = wa_param_add(jp->p, WA_EV_EXP, value, time,
                          0, 0, 0, 0, now);
        break;
    case 3: /* setTargetAtTime(value, start, tau) */
        rc = wa_param_add(jp->p, WA_EV_TARGET, value, time,
                          extra, 0, 0, 0, now);
        break;
    case 4: { /* setValueCurveAtTime(curve, start, dur) */
        JSValue lenv;
        int len, i;
        float *curve;
        if (argc < 3)
            return JS_ThrowTypeError(ctx, "curve args");
        lenv = JS_GetPropertyStr(ctx, argv[0], "length");
        len = wa_int(ctx, lenv, 0);
        JS_FreeValue(ctx, lenv);
        if (len < 2 || len > 65536)
            return wa_throw(ctx, "InvalidStateError",
                            "curve length");
        curve = malloc(sizeof(float) * len);
        if (!curve)
            return JS_ThrowOutOfMemory(ctx);
        for (i = 0; i < len; i++) {
            JSValue el = JS_GetPropertyUint32(
                ctx, argv[0], (uint32_t)i);
            curve[i] = (float)wa_num(ctx, el, 0);
            JS_FreeValue(ctx, el);
        }
        rc = wa_param_add(jp->p, WA_EV_CURVE, 0,
                          wa_num(ctx, argv[1], now), 0,
                          wa_num(ctx, argv[2], 0),
                          curve, len, now);
        free(curve);
        break;
    }
    case 5: /* cancelScheduledValues(time) */
        wa_param_cancel(jp->p, argc > 0 ? value : now, 0);
        break;
    case 6: /* cancelAndHoldAtTime(time) */
        wa_param_cancel(jp->p, argc > 0 ? value : now, 1);
        break;
    }
    if (rc != 0)
        return wa_throw(ctx, "InvalidStateError",
                        "automation event table full");
    return JS_DupValue(ctx, this_val);
}
static const JSCFunctionListEntry wa_param_funcs[] = {
    JS_CGETSET_DEF("value", wa_param_value_get,
                   wa_param_value_set),
    JS_CFUNC_MAGIC_DEF("setValueAtTime", 2,
                       wa_param_method, 0),
    JS_CFUNC_MAGIC_DEF("linearRampToValueAtTime", 2,
                       wa_param_method, 1),
    JS_CFUNC_MAGIC_DEF("exponentialRampToValueAtTime", 2,
                       wa_param_method, 2),
    JS_CFUNC_MAGIC_DEF("setTargetAtTime", 3,
                       wa_param_method, 3),
    JS_CFUNC_MAGIC_DEF("setValueCurveAtTime", 3,
                       wa_param_method, 4),
    JS_CFUNC_MAGIC_DEF("cancelScheduledValues", 1,
                       wa_param_method, 5),
    JS_CFUNC_MAGIC_DEF("cancelAndHoldAtTime", 1,
                       wa_param_method, 6),
};

/* ---------- AudioBuffer ---------- */
static struct wa_js_buffer *wa_buffer_unwrap(JSValueConst v)
{
    return (struct wa_js_buffer *)JS_GetOpaque(
        v, wa_buffer_class);
}
static void wa_buffer_finalizer(JSRuntime *rt, JSValue val)
{
    struct wa_js_buffer *jb = wa_buffer_unwrap(val);
    int i;
    if (!jb)
        return;
    for (i = 0; i < 2; i++)
        if (!JS_IsUndefined(jb->chan_obj[i]))
            JS_FreeValueRT(rt, jb->chan_obj[i]);
    wa_buffer_unref(jb->b);
    free(jb);
}
static JSValue wa_buffer_wrap(JSContext *ctx,
                              struct wa_buffer *b)
{
    struct wa_js_buffer *jb = calloc(1, sizeof *jb);
    JSValue o;
    if (!jb)
        return JS_ThrowOutOfMemory(ctx);
    jb->b = b;
    jb->chan_obj[0] = JS_UNDEFINED;
    jb->chan_obj[1] = JS_UNDEFINED;
    o = JS_NewObjectClass(ctx, wa_buffer_class);
    if (JS_IsException(o)) {
        free(jb);
        return o;
    }
    JS_SetOpaque(o, jb);
    return o;
}
static void wa_noop_free(JSRuntime *rt, void *opaque,
                         void *ptr)
{
    (void)rt; (void)opaque; (void)ptr;
}
static JSValue wa_buffer_get_channel(JSContext *ctx,
                                     JSValueConst this_val,
                                     int argc,
                                     JSValueConst *argv)
{
    struct wa_js_buffer *jb = wa_buffer_unwrap(this_val);
    int ch = argc > 0 ? wa_int(ctx, argv[0], 0) : 0;
    JSValue buf, ctor, glob, arr;
    if (!jb || ch < 0 || ch >= jb->b->channels)
        return wa_throw(ctx, "IndexSizeError",
                        "channel index");
    if (!JS_IsUndefined(jb->chan_obj[ch]))
        return JS_DupValue(ctx, jb->chan_obj[ch]);
    buf = JS_NewArrayBuffer(
        ctx, (uint8_t *)jb->b->data[ch],
        (size_t)jb->b->length * sizeof(float),
        wa_noop_free, 0, 0);
    if (JS_IsException(buf))
        return buf;
    glob = JS_GetGlobalObject(ctx);
    ctor = JS_GetPropertyStr(ctx, glob, "Float32Array");
    arr = JS_CallConstructor(ctx, ctor, 1, &buf);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, glob);
    JS_FreeValue(ctx, buf);
    if (!JS_IsException(arr))
        jb->chan_obj[ch] = JS_DupValue(ctx, arr);
    return arr;
}
static JSValue wa_buffer_copy(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv,
                              int magic)
{
    struct wa_js_buffer *jb = wa_buffer_unwrap(this_val);
    int ch, off, len, i;
    JSValue lenv;
    if (!jb || argc < 2)
        return JS_ThrowTypeError(ctx, "copy args");
    ch = wa_int(ctx, argv[1], 0);
    off = argc > 2 ? wa_int(ctx, argv[2], 0) : 0;
    if (ch < 0 || ch >= jb->b->channels || off < 0 ||
        off >= jb->b->length)
        return wa_throw(ctx, "IndexSizeError", "copy range");
    lenv = JS_GetPropertyStr(ctx, argv[0], "length");
    len = wa_int(ctx, lenv, 0);
    JS_FreeValue(ctx, lenv);
    if (len > jb->b->length - off)
        len = jb->b->length - off;
    for (i = 0; i < len; i++) {
        if (magic == 0) { /* copyToChannel */
            JSValue el = JS_GetPropertyUint32(
                ctx, argv[0], (uint32_t)i);
            jb->b->data[ch][off + i] =
                (float)wa_num(ctx, el, 0);
            JS_FreeValue(ctx, el);
        } else { /* copyFromChannel: write via index set */
            JS_SetPropertyUint32(
                ctx, argv[0], (uint32_t)i,
                JS_NewFloat64(ctx, jb->b->data[ch][off + i]));
        }
    }
    return JS_UNDEFINED;
}
static JSValue wa_buffer_prop(JSContext *ctx,
                              JSValueConst this_val,
                              int magic)
{
    struct wa_js_buffer *jb = wa_buffer_unwrap(this_val);
    if (!jb)
        return JS_UNDEFINED;
    switch (magic) {
    case 0: return JS_NewFloat64(
                ctx, (double)jb->b->length / jb->b->rate);
    case 1: return JS_NewInt32(ctx, jb->b->length);
    case 2: return JS_NewInt32(ctx, jb->b->rate);
    default: return JS_NewInt32(ctx, jb->b->channels);
    }
}
static const JSCFunctionListEntry wa_buffer_funcs[] = {
    JS_CGETSET_MAGIC_DEF("duration", wa_buffer_prop, 0, 0),
    JS_CGETSET_MAGIC_DEF("length", wa_buffer_prop, 0, 1),
    JS_CGETSET_MAGIC_DEF("sampleRate", wa_buffer_prop, 0, 2),
    JS_CGETSET_MAGIC_DEF("numberOfChannels",
                         wa_buffer_prop, 0, 3),
    JS_CFUNC_DEF("getChannelData", 1,
                 wa_buffer_get_channel),
    JS_CFUNC_MAGIC_DEF("copyToChannel", 3,
                       wa_buffer_copy, 0),
    JS_CFUNC_MAGIC_DEF("copyFromChannel", 3,
                       wa_buffer_copy, 1),
};

/* ---------- nodes ---------- */
static struct wa_js_node *wa_node_unwrap_raw(JSValueConst v)
{
    int i;
    void *p;
    for (i = 0; i < 15; i++) {
        p = JS_GetOpaque(v, wa_sub_class[i]);
        if (p)
            return (struct wa_js_node *)p;
    }
    return 0;
}
static struct wa_js_node *wa_node_unwrap(JSValueConst v)
{
    struct wa_js_node *jn = wa_node_unwrap_raw(v);
    if (!jn)
        return 0;
    if (jn->ctx_idx < 0 || jn->ctx_idx >= WA_MAX_CTX ||
        !W.ctxs[jn->ctx_idx].used ||
        W.ctxs[jn->ctx_idx].gen != jn->gen)
        return 0;
    return jn;
}
static void wa_node_finalizer(JSRuntime *rt, JSValue val)
{
    /* the wa_node itself is owned by the context graph
       and freed at end_page; the wrapper shell and its
       JS refs are released here.  self is a dup held by
       the graph side - freed in waudio_end_page, not
       here (this finalizer runs when the page's last
       JS reference drops, which may be after end_page
       already cleared it). */
    struct wa_js_node *jn = wa_node_unwrap_raw(val);
    int i;
    if (!jn)
        return;
    for (i = 0; i < 8; i++)
        if (!JS_IsUndefined(jn->param_obj[i]))
            JS_FreeValueRT(rt, jn->param_obj[i]);
    if (!JS_IsUndefined(jn->buffer_obj))
        JS_FreeValueRT(rt, jn->buffer_obj);
    if (!JS_IsUndefined(jn->onended))
        JS_FreeValueRT(rt, jn->onended);
    for (i = 0; i < jn->nlisteners; i++)
        JS_FreeValueRT(rt, jn->listeners[i]);
    free(jn);
}

static void wa_node_defaults(struct wa_node *n)
{
    int i;
    for (i = 0; i < 8; i++)
        wa_param_init(&n->p[i], 0, -1e30, 1e30);
    switch (n->type) {
    case WA_GAIN:
        wa_param_init(&n->p[0], 1, -1e30, 1e30);
        break;
    case WA_OSC:
        wa_param_init(&n->p[0], 440, 0, 1e30);
        wa_param_init(&n->p[1], 0, -1e30, 1e30);
        break;
    case WA_BUFSRC:
        wa_param_init(&n->p[0], 1, 0, 1e30);
        wa_param_init(&n->p[1], 0, -1e30, 1e30);
        break;
    case WA_BIQUAD:
        n->bq_type = 0;
        wa_param_init(&n->p[0], 350, 0, 1e30);
        wa_param_init(&n->p[1], 1, 0, 1e30);
        wa_param_init(&n->p[2], 0, -1e30, 1e30);
        break;
    case WA_DELAY:
        wa_param_init(&n->p[0], 0, 0, WA_MAX_DELAY_SEC);
        break;
    case WA_COMP:
        wa_param_init(&n->p[0], -24, -100, 0);
        wa_param_init(&n->p[1], 30, 0, 40);
        wa_param_init(&n->p[2], 12, 1, 20);
        wa_param_init(&n->p[3], 0.003, 0, 1);
        wa_param_init(&n->p[4], 0.25, 0, 1);
        break;
    case WA_STEREOPAN:
        wa_param_init(&n->p[0], 0, -1, 1);
        break;
    case WA_PANNER:
        n->dist_model = 1;
        n->ref_dist = 1;
        n->max_dist = 10000;
        n->rolloff = 1;
        n->cone_inner = 360;
        n->cone_outer = 0;
        n->cone_outer_gain = 0;
        wa_param_init(&n->p[3], 1, -1e30, 1e30);
        break;
    case WA_CONST:
        wa_param_init(&n->p[0], 1, -1e30, 1e30);
        break;
    case WA_ANALYSER:
        n->fft_size = 2048;
        n->smoothing = 0.8;
        n->min_db = -100;
        n->max_db = -30;
        n->ana_hist = calloc(32768, sizeof(float));
        n->ana_smooth = calloc(16384, sizeof(float));
        break;
    case WA_CONV:
        n->conv_normalize = 1;
        n->ring_len = WA_MAX_IR;
        n->ring[0] = calloc(WA_MAX_IR, sizeof(float));
        n->ring[1] = calloc(WA_MAX_IR, sizeof(float));
        break;
    default:
        break;
    }
}

static JSValue wa_wrap_node(JSContext *ctx, int ctx_idx,
                            struct wa_node *n);
static JSValue wa_make_node(JSContext *ctx, int ctx_idx,
                            int type)
{
    struct wa_ctx_slot *slot = &W.ctxs[ctx_idx];
    struct wa_node *n;
    if (!slot->ctx)
        return wa_throw(ctx, "InvalidStateError",
                        "context closed");
    n = wa_node_new(slot->ctx, type);
    if (!n)
        return wa_throw(ctx, "InvalidStateError",
                        "node table full");
    wa_node_defaults(n);
    return wa_wrap_node(ctx, ctx_idx, n);
}
static JSValue wa_wrap_node(JSContext *ctx, int ctx_idx,
                            struct wa_node *n)
{
    struct wa_js_node *jn;
    JSValue o;
    int i;
    jn = calloc(1, sizeof *jn);
    if (!jn)
        return JS_ThrowOutOfMemory(ctx);
    jn->n = n;
    jn->ctx_idx = ctx_idx;
    jn->gen = W.ctxs[ctx_idx].gen;
    for (i = 0; i < 8; i++)
        jn->param_obj[i] = JS_UNDEFINED;
    jn->buffer_obj = JS_UNDEFINED;
    jn->onended = JS_UNDEFINED;
    n->user = jn;
    o = JS_NewObjectClass(ctx, wa_sub_class[n->type]);
    if (JS_IsException(o)) {
        n->user = 0;
        free(jn);
        return o;
    }
    JS_SetOpaque(o, jn);
    jn->self = JS_DupValue(ctx, o);
    return o;
}

static JSValue wa_node_param_get(JSContext *ctx,
                                 JSValueConst this_val,
                                 int magic)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    if (!jn)
        return JS_UNDEFINED;
    if (JS_IsUndefined(jn->param_obj[magic]))
        jn->param_obj[magic] = wa_param_wrap(
            ctx, &jn->n->p[magic], jn, jn->ctx_idx);
    return JS_DupValue(ctx, jn->param_obj[magic]);
}

static JSValue wa_node_connect(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    struct wa_js_node *dst;
    struct wa_js_param *jp;
    int output = 0, input = 0;
    if (!jn || argc < 1)
        return JS_ThrowTypeError(ctx, "connect arg");
    if (argc > 1)
        output = wa_int(ctx, argv[1], 0);
    if (argc > 2)
        input = wa_int(ctx, argv[2], 0);
    jp = wa_param_unwrap(argv[0]);
    if (jp) {
        int i;
        for (i = 0; i < jp->p->ninputs; i++)
            if (jp->p->inputs[i] == jn->n)
                return JS_UNDEFINED;
        if (jp->p->ninputs >= 4)
            return wa_throw(ctx, "InvalidStateError",
                            "param input table full");
        jp->p->inputs[jp->p->ninputs++] = jn->n;
        return JS_UNDEFINED;
    }
    dst = wa_node_unwrap(argv[0]);
    if (!dst)
        return JS_ThrowTypeError(ctx,
                                 "connect destination");
    if (dst->ctx_idx != jn->ctx_idx)
        return wa_throw(ctx, "InvalidAccessError",
                        "cross-context connect");
    if (wa_connect(jn->n, dst->n, output, input) != 0)
        return wa_throw(ctx, "InvalidStateError",
                        "input table full");
    return JS_DupValue(ctx, argv[0]);
}
static JSValue wa_node_disconnect(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    if (!jn)
        return JS_UNDEFINED;
    if (argc == 0) {
        wa_disconnect(jn->n, 0, -1, -1);
    } else {
        struct wa_js_param *jp = wa_param_unwrap(argv[0]);
        struct wa_js_node *dst = wa_node_unwrap(argv[0]);
        int output = argc > 1 ? wa_int(ctx, argv[1], -1)
                              : -1;
        int input = argc > 2 ? wa_int(ctx, argv[2], -1)
                             : -1;
        if (jp) {
            int i, w = 0;
            for (i = 0; i < jp->p->ninputs; i++)
                if (jp->p->inputs[i] != jn->n)
                    jp->p->inputs[w++] = jp->p->inputs[i];
            jp->p->ninputs = w;
        } else if (dst) {
            wa_disconnect(jn->n, dst->n, output, input);
        } else if (JS_IsNumber(argv[0])) {
            wa_disconnect(jn->n, 0,
                          wa_int(ctx, argv[0], -1), -1);
        }
    }
    return JS_UNDEFINED;
}
static JSValue wa_node_add_listener(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    const char *type;
    if (!jn || argc < 2)
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (type && strcmp(type, "ended") == 0 &&
        jn->nlisteners < 4)
        jn->listeners[jn->nlisteners++] =
            JS_DupValue(ctx, argv[1]);
    if (type)
        JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static JSValue wa_node_onended_get(JSContext *ctx,
                                   JSValueConst this_val)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    if (!jn || JS_IsUndefined(jn->onended))
        return JS_NULL;
    return JS_DupValue(ctx, jn->onended);
}
static JSValue wa_node_onended_set(JSContext *ctx,
                                   JSValueConst this_val,
                                   JSValueConst val)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    if (!jn)
        return JS_UNDEFINED;
    if (!JS_IsUndefined(jn->onended))
        JS_FreeValue(ctx, jn->onended);
    jn->onended = JS_IsFunction(ctx, val)
                      ? JS_DupValue(ctx, val)
                      : JS_UNDEFINED;
    return JS_UNDEFINED;
}
static JSValue wa_node_ctx_get(JSContext *ctx,
                               JSValueConst this_val)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    if (!jn)
        return JS_UNDEFINED;
    return JS_DupValue(ctx, W.ctxs[jn->ctx_idx].self);
}
static JSValue wa_node_num_get(JSContext *ctx,
                               JSValueConst this_val,
                               int magic)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    if (!jn)
        return JS_UNDEFINED;
    switch (magic) {
    case 0: /* numberOfInputs */
        return JS_NewInt32(
            ctx, jn->n->type == WA_MERGER ? 2
                 : (jn->n->type == WA_OSC ||
                    jn->n->type == WA_BUFSRC ||
                    jn->n->type == WA_CONST)
                       ? 0
                       : 1);
    case 1: /* numberOfOutputs */
        return JS_NewInt32(
            ctx, jn->n->type == WA_DEST ? 0
                 : jn->n->type == WA_SPLITTER ? 2
                                              : 1);
    case 2: /* channelCount */
        return JS_NewInt32(ctx, 2);
    case 3: /* maxChannelCount (destination) */
        return JS_NewInt32(ctx, 2);
    case 4: /* reduction (compressor) */
        return JS_NewFloat64(ctx, jn->n->comp_reduction);
    case 5: /* frequencyBinCount */
        return JS_NewInt32(ctx, jn->n->fft_size / 2);
    case 6: /* fftSize */
        return JS_NewInt32(ctx, jn->n->fft_size);
    case 7: /* smoothingTimeConstant */
        return JS_NewFloat64(ctx, jn->n->smoothing);
    case 8: /* minDecibels */
        return JS_NewFloat64(ctx, jn->n->min_db);
    case 9: /* maxDecibels */
        return JS_NewFloat64(ctx, jn->n->max_db);
    }
    return JS_UNDEFINED;
}
static JSValue wa_node_num_set(JSContext *ctx,
                               JSValueConst this_val,
                               JSValueConst val, int magic)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    double d = wa_num(ctx, val, 0);
    if (!jn)
        return JS_UNDEFINED;
    switch (magic) {
    case 6: { /* fftSize */
        int n = (int)d;
        if (n < 32 || n > 32768 || (n & (n - 1)) != 0)
            return wa_throw(ctx, "IndexSizeError",
                            "fftSize power of two");
        jn->n->fft_size = n;
        if (jn->n->ana_smooth)
            memset(jn->n->ana_smooth, 0,
                   sizeof(float) * 16384);
        break;
    }
    case 7:
        if (d < 0 || d > 1)
            return wa_throw(ctx, "IndexSizeError",
                            "smoothing range");
        jn->n->smoothing = d;
        break;
    case 8: jn->n->min_db = d; break;
    case 9: jn->n->max_db = d; break;
    default: break; /* channelCount etc: accepted, fixed */
    }
    return JS_UNDEFINED;
}

/* source start/stop; magic 0 start 1 stop */
static JSValue wa_source_startstop(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv,
                                   int magic)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    struct wa_ctx_slot *slot;
    double now, when;
    if (!jn)
        return JS_UNDEFINED;
    slot = &W.ctxs[jn->ctx_idx];
    now = slot->ctx ? slot->ctx->time : 0;
    when = argc > 0 ? wa_num(ctx, argv[0], now) : now;
    if (when < now)
        when = now;
    if (magic == 0) {
        if (jn->n->started)
            return wa_throw(ctx, "InvalidStateError",
                            "start called twice");
        jn->n->started = 1;
        jn->n->start_time = when;
        if (jn->n->type == WA_BUFSRC) {
            double off = argc > 1
                             ? wa_num(ctx, argv[1], 0)
                             : 0;
            jn->n->buf_offset = off;
            if (jn->n->buffer)
                jn->n->buf_pos = off * jn->n->buffer->rate;
            if (argc > 2)
                jn->n->buf_dur = wa_num(ctx, argv[2], -1);
        }
    } else {
        if (!jn->n->started)
            return wa_throw(ctx, "InvalidStateError",
                            "stop before start");
        jn->n->stop_time = when;
    }
    return JS_UNDEFINED;
}

/* string-typed props: osc type, biquad type, panner
   models, shaper oversample.  magic selects. */
static const char *wa_osc_types[] = {
    "sine", "square", "sawtooth", "triangle", "custom", 0
};
static const char *wa_bq_types[] = {
    "lowpass", "highpass", "bandpass", "lowshelf",
    "highshelf", "peaking", "notch", "allpass", 0
};
static JSValue wa_node_str_get(JSContext *ctx,
                               JSValueConst this_val,
                               int magic)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    if (!jn)
        return JS_UNDEFINED;
    switch (magic) {
    case 0: return JS_NewString(ctx,
                        wa_osc_types[jn->n->osc_type]);
    case 1: return JS_NewString(ctx,
                        wa_bq_types[jn->n->bq_type]);
    case 2: return JS_NewString(ctx,
                        jn->n->pan_model ? "HRTF"
                                         : "equalpower");
    case 3: return JS_NewString(
                ctx, jn->n->dist_model == 0 ? "linear"
                     : jn->n->dist_model == 2
                           ? "exponential"
                           : "inverse");
    case 4: return JS_NewString(ctx, "none");
    case 5: return JS_NewString(ctx, "speakers");
    case 6: return JS_NewString(ctx, "discrete");
    }
    return JS_UNDEFINED;
}
static JSValue wa_node_str_set(JSContext *ctx,
                               JSValueConst this_val,
                               JSValueConst val, int magic)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    const char *s = JS_ToCString(ctx, val);
    int i;
    if (!jn || !s) {
        if (s) JS_FreeCString(ctx, s);
        return JS_UNDEFINED;
    }
    switch (magic) {
    case 0:
        for (i = 0; wa_osc_types[i]; i++)
            if (strcmp(s, wa_osc_types[i]) == 0 &&
                i != 4)
                jn->n->osc_type = i;
        break;
    case 1:
        for (i = 0; wa_bq_types[i]; i++)
            if (strcmp(s, wa_bq_types[i]) == 0)
                jn->n->bq_type = i;
        break;
    case 2:
        jn->n->pan_model = strcmp(s, "HRTF") == 0 ? 1 : 0;
        break;
    case 3:
        jn->n->dist_model = strcmp(s, "linear") == 0 ? 0
                            : strcmp(s, "exponential") == 0
                                  ? 2
                                  : 1;
        break;
    default:
        break; /* oversample/channelInterpretation:
                  accepted, stated no-op */
    }
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}

/* buffer-typed props: bufsrc.buffer, convolver.buffer,
   loop, normalize, shaper.curve.  magic selects. */
static JSValue wa_node_buf_get(JSContext *ctx,
                               JSValueConst this_val,
                               int magic)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    if (!jn)
        return JS_UNDEFINED;
    if (magic == 2)
        return JS_NewBool(ctx, jn->n->loop);
    if (magic == 3)
        return JS_NewBool(ctx, jn->n->conv_normalize);
    if (JS_IsUndefined(jn->buffer_obj))
        return JS_NULL;
    return JS_DupValue(ctx, jn->buffer_obj);
}
static JSValue wa_node_buf_set(JSContext *ctx,
                               JSValueConst this_val,
                               JSValueConst val, int magic)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    struct wa_js_buffer *jb;
    if (!jn)
        return JS_UNDEFINED;
    if (magic == 2) {
        jn->n->loop = JS_ToBool(ctx, val);
        return JS_UNDEFINED;
    }
    if (magic == 3) {
        jn->n->conv_normalize = JS_ToBool(ctx, val);
        return JS_UNDEFINED;
    }
    if (magic == 4) { /* waveshaper curve */
        JSValue lenv;
        int len, i;
        if (JS_IsNull(val) || JS_IsUndefined(val)) {
            free(jn->n->shape_curve);
            jn->n->shape_curve = 0;
            jn->n->shape_len = 0;
            return JS_UNDEFINED;
        }
        lenv = JS_GetPropertyStr(ctx, val, "length");
        len = wa_int(ctx, lenv, 0);
        JS_FreeValue(ctx, lenv);
        if (len < 2)
            return wa_throw(ctx, "InvalidStateError",
                            "curve length");
        free(jn->n->shape_curve);
        jn->n->shape_curve = malloc(sizeof(float) * len);
        jn->n->shape_len = len;
        for (i = 0; i < len; i++) {
            JSValue el = JS_GetPropertyUint32(
                ctx, val, (uint32_t)i);
            jn->n->shape_curve[i] =
                (float)wa_num(ctx, el, 0);
            JS_FreeValue(ctx, el);
        }
        return JS_UNDEFINED;
    }
    jb = wa_buffer_unwrap(val);
    if (!jb && !JS_IsNull(val))
        return JS_ThrowTypeError(ctx, "AudioBuffer");
    if (!JS_IsUndefined(jn->buffer_obj))
        JS_FreeValue(ctx, jn->buffer_obj);
    jn->buffer_obj = jb ? JS_DupValue(ctx, val)
                        : JS_UNDEFINED;
    if (jn->n->type == WA_BUFSRC) {
        wa_buffer_unref(jn->n->buffer);
        jn->n->buffer = jb ? jb->b : 0;
        wa_buffer_ref(jn->n->buffer);
        if (jb)
            jn->n->buf_pos =
                jn->n->buf_offset * jb->b->rate;
    } else if (jn->n->type == WA_CONV) {
        wa_buffer_unref(jn->n->ir);
        jn->n->ir = jb ? jb->b : 0;
        wa_buffer_ref(jn->n->ir);
    }
    return JS_UNDEFINED;
}
static JSValue wa_node_dbl_get(JSContext *ctx,
                               JSValueConst this_val,
                               int magic)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    if (!jn)
        return JS_UNDEFINED;
    switch (magic) {
    case 0: return JS_NewFloat64(ctx, jn->n->loop_start);
    case 1: return JS_NewFloat64(ctx, jn->n->loop_end);
    case 2: return JS_NewFloat64(ctx, jn->n->ref_dist);
    case 3: return JS_NewFloat64(ctx, jn->n->max_dist);
    case 4: return JS_NewFloat64(ctx, jn->n->rolloff);
    case 5: return JS_NewFloat64(ctx, jn->n->cone_inner);
    case 6: return JS_NewFloat64(ctx, jn->n->cone_outer);
    case 7: return JS_NewFloat64(ctx,
                                 jn->n->cone_outer_gain);
    }
    return JS_UNDEFINED;
}
static JSValue wa_node_dbl_set(JSContext *ctx,
                               JSValueConst this_val,
                               JSValueConst val, int magic)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    double d = wa_num(ctx, val, 0);
    if (!jn)
        return JS_UNDEFINED;
    switch (magic) {
    case 0: jn->n->loop_start = d; break;
    case 1: jn->n->loop_end = d; break;
    case 2: jn->n->ref_dist = d; break;
    case 3: jn->n->max_dist = d; break;
    case 4: jn->n->rolloff = d; break;
    case 5: jn->n->cone_inner = d; break;
    case 6: jn->n->cone_outer = d; break;
    case 7: jn->n->cone_outer_gain = d; break;
    }
    return JS_UNDEFINED;
}

/* analyser data getters; magic: 0 floatTime 1 byteTime
   2 floatFreq 3 byteFreq */
static JSValue wa_analyser_get(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv,
                               int magic)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    int n, i;
    if (!jn || argc < 1)
        return JS_UNDEFINED;
    if (magic < 2) {
        n = jn->n->fft_size;
        for (i = 0; i < n; i++) {
            int idx = (jn->n->ana_pos - n + i) & 32767;
            float v = jn->n->ana_hist
                          ? jn->n->ana_hist[idx]
                          : 0;
            if (magic == 0)
                JS_SetPropertyUint32(
                    ctx, argv[0], (uint32_t)i,
                    JS_NewFloat64(ctx, v));
            else {
                int b = (int)((v + 1) * 128);
                if (b < 0) b = 0;
                if (b > 255) b = 255;
                JS_SetPropertyUint32(
                    ctx, argv[0], (uint32_t)i,
                    JS_NewInt32(ctx, b));
            }
        }
    } else {
        float *mag = malloc(sizeof(float) * 16384);
        if (!mag)
            return JS_ThrowOutOfMemory(ctx);
        wa_analyser_mags(jn->n, mag);
        n = jn->n->fft_size / 2;
        for (i = 0; i < n; i++) {
            double db = 20 * log10(mag[i] + 1e-12);
            if (magic == 2) {
                JS_SetPropertyUint32(
                    ctx, argv[0], (uint32_t)i,
                    JS_NewFloat64(ctx, db));
            } else {
                double f = (db - jn->n->min_db) /
                           (jn->n->max_db - jn->n->min_db);
                int b = (int)(f * 255);
                if (b < 0) b = 0;
                if (b > 255) b = 255;
                JS_SetPropertyUint32(
                    ctx, argv[0], (uint32_t)i,
                    JS_NewInt32(ctx, b));
            }
        }
        free(mag);
    }
    return JS_UNDEFINED;
}
static JSValue wa_biquad_response(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    struct wa_ctx_slot *slot;
    double b[3], a[3];
    JSValue lenv;
    int len, i;
    if (!jn || argc < 3)
        return JS_UNDEFINED;
    slot = &W.ctxs[jn->ctx_idx];
    wa_biquad_coeffs(jn->n->bq_type,
                     slot->ctx ? slot->ctx->rate : 8000,
                     wa_param_at(&jn->n->p[0],
                                 slot->ctx
                                     ? slot->ctx->time
                                     : 0),
                     wa_param_at(&jn->n->p[1], 0),
                     wa_param_at(&jn->n->p[2], 0), b, a);
    lenv = JS_GetPropertyStr(ctx, argv[0], "length");
    len = wa_int(ctx, lenv, 0);
    JS_FreeValue(ctx, lenv);
    for (i = 0; i < len; i++) {
        JSValue el = JS_GetPropertyUint32(ctx, argv[0],
                                          (uint32_t)i);
        double f = wa_num(ctx, el, 0);
        double w = 2 * WA_PI * f /
                   (slot->ctx ? slot->ctx->rate : 8000);
        double nr = b[0] + b[1] * cos(w) + b[2] * cos(2 * w);
        double ni = -b[1] * sin(w) - b[2] * sin(2 * w);
        double dr = 1 + a[1] * cos(w) + a[2] * cos(2 * w);
        double di = -a[1] * sin(w) - a[2] * sin(2 * w);
        double mag = sqrt(nr * nr + ni * ni) /
                     sqrt(dr * dr + di * di);
        double ph = atan2(ni, nr) - atan2(di, dr);
        JS_FreeValue(ctx, el);
        JS_SetPropertyUint32(ctx, argv[1], (uint32_t)i,
                             JS_NewFloat64(ctx, mag));
        JS_SetPropertyUint32(ctx, argv[2], (uint32_t)i,
                             JS_NewFloat64(ctx, ph));
    }
    return JS_UNDEFINED;
}
static JSValue wa_osc_set_wave(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    struct wa_js_wave *jw;
    if (!jn || argc < 1)
        return JS_UNDEFINED;
    jw = (struct wa_js_wave *)JS_GetOpaque(argv[0],
                                          wa_wave_class);
    if (!jw)
        return JS_ThrowTypeError(ctx, "PeriodicWave");
    free(jn->n->pw_real);
    free(jn->n->pw_imag);
    jn->n->pw_len = jw->len;
    jn->n->pw_real = malloc(sizeof(float) * jw->len);
    jn->n->pw_imag = malloc(sizeof(float) * jw->len);
    memcpy(jn->n->pw_real, jw->real,
           sizeof(float) * jw->len);
    memcpy(jn->n->pw_imag, jw->imag,
           sizeof(float) * jw->len);
    jn->n->pw_normalize = jw->normalize;
    jn->n->p[7].value = 0; /* norm cache reset */
    jn->n->osc_type = 4;
    return JS_UNDEFINED;
}
/* panner/listener deprecated setters; magic 0 position
   1 orientation (node), listener handled separately */
static JSValue wa_panner_set(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv,
                             int magic)
{
    struct wa_js_node *jn = wa_node_unwrap(this_val);
    int base = magic == 0 ? 0 : 3;
    if (!jn)
        return JS_UNDEFINED;
    if (argc > 0)
        jn->n->p[base].value = wa_num(ctx, argv[0], 0);
    if (argc > 1)
        jn->n->p[base + 1].value = wa_num(ctx, argv[1], 0);
    if (argc > 2)
        jn->n->p[base + 2].value = wa_num(ctx, argv[2], 0);
    return JS_UNDEFINED;
}

static const JSCFunctionListEntry wa_node_funcs[] = {
    JS_CFUNC_DEF("connect", 1, wa_node_connect),
    JS_CFUNC_DEF("disconnect", 0, wa_node_disconnect),
    JS_CFUNC_DEF("addEventListener", 2,
                 wa_node_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 wa_node_add_listener),
    JS_CGETSET_DEF("onended", wa_node_onended_get,
                   wa_node_onended_set),
    JS_CGETSET_DEF("context", wa_node_ctx_get, 0),
    JS_CGETSET_MAGIC_DEF("numberOfInputs",
                         wa_node_num_get, 0, 0),
    JS_CGETSET_MAGIC_DEF("numberOfOutputs",
                         wa_node_num_get, 0, 1),
    JS_CGETSET_MAGIC_DEF("channelCount",
                         wa_node_num_get,
                         wa_node_num_set, 2),
    JS_CGETSET_MAGIC_DEF("channelCountMode",
                         wa_node_str_get,
                         wa_node_str_set, 5),
    JS_CGETSET_MAGIC_DEF("channelInterpretation",
                         wa_node_str_get,
                         wa_node_str_set, 6),
};
/* per-type extra props appended to subclass protos */
static const JSCFunctionListEntry wa_gain_funcs[] = {
    JS_CGETSET_MAGIC_DEF("gain", wa_node_param_get, 0, 0),
};
static const JSCFunctionListEntry wa_osc_funcs[] = {
    JS_CGETSET_MAGIC_DEF("frequency", wa_node_param_get,
                         0, 0),
    JS_CGETSET_MAGIC_DEF("detune", wa_node_param_get, 0, 1),
    JS_CGETSET_MAGIC_DEF("type", wa_node_str_get,
                         wa_node_str_set, 0),
    JS_CFUNC_MAGIC_DEF("start", 1, wa_source_startstop, 0),
    JS_CFUNC_MAGIC_DEF("stop", 1, wa_source_startstop, 1),
    JS_CFUNC_DEF("setPeriodicWave", 1, wa_osc_set_wave),
};
static const JSCFunctionListEntry wa_bufsrc_funcs[] = {
    JS_CGETSET_MAGIC_DEF("playbackRate",
                         wa_node_param_get, 0, 0),
    JS_CGETSET_MAGIC_DEF("detune", wa_node_param_get, 0, 1),
    JS_CGETSET_MAGIC_DEF("buffer", wa_node_buf_get,
                         wa_node_buf_set, 0),
    JS_CGETSET_MAGIC_DEF("loop", wa_node_buf_get,
                         wa_node_buf_set, 2),
    JS_CGETSET_MAGIC_DEF("loopStart", wa_node_dbl_get,
                         wa_node_dbl_set, 0),
    JS_CGETSET_MAGIC_DEF("loopEnd", wa_node_dbl_get,
                         wa_node_dbl_set, 1),
    JS_CFUNC_MAGIC_DEF("start", 3, wa_source_startstop, 0),
    JS_CFUNC_MAGIC_DEF("stop", 1, wa_source_startstop, 1),
};
static const JSCFunctionListEntry wa_biquad_funcs[] = {
    JS_CGETSET_MAGIC_DEF("frequency", wa_node_param_get,
                         0, 0),
    JS_CGETSET_MAGIC_DEF("Q", wa_node_param_get, 0, 1),
    JS_CGETSET_MAGIC_DEF("gain", wa_node_param_get, 0, 2),
    JS_CGETSET_MAGIC_DEF("type", wa_node_str_get,
                         wa_node_str_set, 1),
    JS_CFUNC_DEF("getFrequencyResponse", 3,
                 wa_biquad_response),
};
static const JSCFunctionListEntry wa_delay_funcs[] = {
    JS_CGETSET_MAGIC_DEF("delayTime", wa_node_param_get,
                         0, 0),
};
static const JSCFunctionListEntry wa_conv_funcs[] = {
    JS_CGETSET_MAGIC_DEF("buffer", wa_node_buf_get,
                         wa_node_buf_set, 1),
    JS_CGETSET_MAGIC_DEF("normalize", wa_node_buf_get,
                         wa_node_buf_set, 3),
};
static const JSCFunctionListEntry wa_analyser_funcs[] = {
    JS_CGETSET_MAGIC_DEF("fftSize", wa_node_num_get,
                         wa_node_num_set, 6),
    JS_CGETSET_MAGIC_DEF("frequencyBinCount",
                         wa_node_num_get, 0, 5),
    JS_CGETSET_MAGIC_DEF("smoothingTimeConstant",
                         wa_node_num_get,
                         wa_node_num_set, 7),
    JS_CGETSET_MAGIC_DEF("minDecibels", wa_node_num_get,
                         wa_node_num_set, 8),
    JS_CGETSET_MAGIC_DEF("maxDecibels", wa_node_num_get,
                         wa_node_num_set, 9),
    JS_CFUNC_MAGIC_DEF("getFloatTimeDomainData", 1,
                       wa_analyser_get, 0),
    JS_CFUNC_MAGIC_DEF("getByteTimeDomainData", 1,
                       wa_analyser_get, 1),
    JS_CFUNC_MAGIC_DEF("getFloatFrequencyData", 1,
                       wa_analyser_get, 2),
    JS_CFUNC_MAGIC_DEF("getByteFrequencyData", 1,
                       wa_analyser_get, 3),
};
static const JSCFunctionListEntry wa_comp_funcs[] = {
    JS_CGETSET_MAGIC_DEF("threshold", wa_node_param_get,
                         0, 0),
    JS_CGETSET_MAGIC_DEF("knee", wa_node_param_get, 0, 1),
    JS_CGETSET_MAGIC_DEF("ratio", wa_node_param_get, 0, 2),
    JS_CGETSET_MAGIC_DEF("attack", wa_node_param_get, 0, 3),
    JS_CGETSET_MAGIC_DEF("release", wa_node_param_get,
                         0, 4),
    JS_CGETSET_MAGIC_DEF("reduction", wa_node_num_get,
                         0, 4),
};
static const JSCFunctionListEntry wa_stereopan_funcs[] = {
    JS_CGETSET_MAGIC_DEF("pan", wa_node_param_get, 0, 0),
};
static const JSCFunctionListEntry wa_panner_funcs[] = {
    JS_CGETSET_MAGIC_DEF("positionX", wa_node_param_get,
                         0, 0),
    JS_CGETSET_MAGIC_DEF("positionY", wa_node_param_get,
                         0, 1),
    JS_CGETSET_MAGIC_DEF("positionZ", wa_node_param_get,
                         0, 2),
    JS_CGETSET_MAGIC_DEF("orientationX",
                         wa_node_param_get, 0, 3),
    JS_CGETSET_MAGIC_DEF("orientationY",
                         wa_node_param_get, 0, 4),
    JS_CGETSET_MAGIC_DEF("orientationZ",
                         wa_node_param_get, 0, 5),
    JS_CGETSET_MAGIC_DEF("panningModel", wa_node_str_get,
                         wa_node_str_set, 2),
    JS_CGETSET_MAGIC_DEF("distanceModel",
                         wa_node_str_get,
                         wa_node_str_set, 3),
    JS_CGETSET_MAGIC_DEF("refDistance", wa_node_dbl_get,
                         wa_node_dbl_set, 2),
    JS_CGETSET_MAGIC_DEF("maxDistance", wa_node_dbl_get,
                         wa_node_dbl_set, 3),
    JS_CGETSET_MAGIC_DEF("rolloffFactor", wa_node_dbl_get,
                         wa_node_dbl_set, 4),
    JS_CGETSET_MAGIC_DEF("coneInnerAngle",
                         wa_node_dbl_get,
                         wa_node_dbl_set, 5),
    JS_CGETSET_MAGIC_DEF("coneOuterAngle",
                         wa_node_dbl_get,
                         wa_node_dbl_set, 6),
    JS_CGETSET_MAGIC_DEF("coneOuterGain",
                         wa_node_dbl_get,
                         wa_node_dbl_set, 7),
    JS_CFUNC_MAGIC_DEF("setPosition", 3, wa_panner_set, 0),
    JS_CFUNC_MAGIC_DEF("setOrientation", 3,
                       wa_panner_set, 1),
};
static const JSCFunctionListEntry wa_const_funcs[] = {
    JS_CGETSET_MAGIC_DEF("offset", wa_node_param_get, 0, 0),
    JS_CFUNC_MAGIC_DEF("start", 1, wa_source_startstop, 0),
    JS_CFUNC_MAGIC_DEF("stop", 1, wa_source_startstop, 1),
};
static const JSCFunctionListEntry wa_shaper_funcs[] = {
    JS_CGETSET_MAGIC_DEF("curve", wa_node_buf_get,
                         wa_node_buf_set, 4),
    JS_CGETSET_MAGIC_DEF("oversample", wa_node_str_get,
                         wa_node_str_set, 4),
};
static const JSCFunctionListEntry wa_dest_funcs[] = {
    JS_CGETSET_MAGIC_DEF("maxChannelCount",
                         wa_node_num_get, 0, 3),
};
static const JSCFunctionListEntry *wa_sub_funcs[15] = {
    wa_dest_funcs, wa_gain_funcs, wa_osc_funcs,
    wa_bufsrc_funcs, wa_biquad_funcs, wa_delay_funcs,
    wa_conv_funcs, wa_analyser_funcs, wa_comp_funcs,
    wa_stereopan_funcs, wa_panner_funcs, wa_const_funcs,
    wa_shaper_funcs, 0, 0
};
static const int wa_sub_nfuncs[15] = {
    1, 1, 6, 8, 5, 1, 2, 8, 6, 1, 15, 3, 2, 0, 0
};

/* ---------- listener / periodic wave ---------- */
static JSValue wa_listener_param(JSContext *ctx,
                                 JSValueConst this_val,
                                 int magic)
{
    struct wa_js_ctxref *r = (struct wa_js_ctxref *)
        JS_GetOpaque(this_val, wa_listener_class);
    struct wa_ctx *c;
    struct wa_param *p;
    if (!r || r->idx < 0 || r->idx >= WA_MAX_CTX ||
        !W.ctxs[r->idx].used ||
        W.ctxs[r->idx].gen != r->gen ||
        !W.ctxs[r->idx].ctx)
        return JS_UNDEFINED;
    c = W.ctxs[r->idx].ctx;
    p = magic == 0 ? &c->lis_px : magic == 1 ? &c->lis_py
        : magic == 2 ? &c->lis_pz : magic == 3 ? &c->lis_fx
        : magic == 4 ? &c->lis_fy : magic == 5 ? &c->lis_fz
        : magic == 6 ? &c->lis_ux : magic == 7 ? &c->lis_uy
                                               : &c->lis_uz;
    return wa_param_wrap(ctx, p, 0, r->idx);
}
static JSValue wa_listener_set(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv,
                               int magic)
{
    struct wa_js_ctxref *r = (struct wa_js_ctxref *)
        JS_GetOpaque(this_val, wa_listener_class);
    struct wa_ctx *c;
    if (!r || r->idx < 0 || r->idx >= WA_MAX_CTX ||
        !W.ctxs[r->idx].used ||
        W.ctxs[r->idx].gen != r->gen ||
        !W.ctxs[r->idx].ctx)
        return JS_UNDEFINED;
    c = W.ctxs[r->idx].ctx;
    if (magic == 0) {
        if (argc > 0) c->lis_px.value = wa_num(ctx, argv[0], 0);
        if (argc > 1) c->lis_py.value = wa_num(ctx, argv[1], 0);
        if (argc > 2) c->lis_pz.value = wa_num(ctx, argv[2], 0);
    } else {
        if (argc > 0) c->lis_fx.value = wa_num(ctx, argv[0], 0);
        if (argc > 1) c->lis_fy.value = wa_num(ctx, argv[1], 0);
        if (argc > 2) c->lis_fz.value = wa_num(ctx, argv[2], 0);
        if (argc > 3) c->lis_ux.value = wa_num(ctx, argv[3], 0);
        if (argc > 4) c->lis_uy.value = wa_num(ctx, argv[4], 0);
        if (argc > 5) c->lis_uz.value = wa_num(ctx, argv[5], 0);
    }
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry wa_listener_funcs[] = {
    JS_CGETSET_MAGIC_DEF("positionX", wa_listener_param,
                         0, 0),
    JS_CGETSET_MAGIC_DEF("positionY", wa_listener_param,
                         0, 1),
    JS_CGETSET_MAGIC_DEF("positionZ", wa_listener_param,
                         0, 2),
    JS_CGETSET_MAGIC_DEF("forwardX", wa_listener_param,
                         0, 3),
    JS_CGETSET_MAGIC_DEF("forwardY", wa_listener_param,
                         0, 4),
    JS_CGETSET_MAGIC_DEF("forwardZ", wa_listener_param,
                         0, 5),
    JS_CGETSET_MAGIC_DEF("upX", wa_listener_param, 0, 6),
    JS_CGETSET_MAGIC_DEF("upY", wa_listener_param, 0, 7),
    JS_CGETSET_MAGIC_DEF("upZ", wa_listener_param, 0, 8),
    JS_CFUNC_MAGIC_DEF("setPosition", 3,
                       wa_listener_set, 0),
    JS_CFUNC_MAGIC_DEF("setOrientation", 6,
                       wa_listener_set, 1),
};
static void wa_wave_finalizer(JSRuntime *rt, JSValue val)
{
    struct wa_js_wave *jw = (struct wa_js_wave *)
        JS_GetOpaque(val, wa_wave_class);
    (void)rt;
    if (jw) {
        free(jw->real);
        free(jw->imag);
        free(jw);
    }
}

/* ---------- context ---------- */
static struct wa_ctx_slot *wa_slot_of(JSValueConst v)
{
    struct wa_js_ctxref *r;
    r = (struct wa_js_ctxref *)JS_GetOpaque(v,
                                           wa_ctx_class);
    if (!r)
        r = (struct wa_js_ctxref *)JS_GetOpaque(
            v, wa_offctx_class);
    if (!r || r->idx < 0 || r->idx >= WA_MAX_CTX ||
        !W.ctxs[r->idx].used ||
        W.ctxs[r->idx].gen != r->gen)
        return 0;
    return &W.ctxs[r->idx];
}
static int wa_slot_idx(JSValueConst v)
{
    struct wa_js_ctxref *r;
    r = (struct wa_js_ctxref *)JS_GetOpaque(v,
                                           wa_ctx_class);
    if (!r)
        r = (struct wa_js_ctxref *)JS_GetOpaque(
            v, wa_offctx_class);
    if (!r || r->idx < 0 || r->idx >= WA_MAX_CTX ||
        !W.ctxs[r->idx].used ||
        W.ctxs[r->idx].gen != r->gen)
        return -1;
    return r->idx;
}

static JSValue wa_ctx_prop(JSContext *ctx,
                           JSValueConst this_val,
                           int magic)
{
    struct wa_ctx_slot *slot = wa_slot_of(this_val);
    if (!slot)
        return JS_UNDEFINED;
    switch (magic) {
    case 0: /* destination */
        return JS_DupValue(ctx, slot->dest_obj);
    case 1: /* listener */
        return JS_DupValue(ctx, slot->listener_obj);
    case 2: /* sampleRate */
        return JS_NewInt32(ctx,
                           slot->ctx ? slot->ctx->rate
                                     : 8000);
    case 3: { /* currentTime */
        double t;
        if (slot->offline)
            t = slot->ctx ? slot->ctx->time : 0;
        else {
            long long played = slot->time_base +
                               slot->played_base;
            if (slot->tx_on) {
                int p = waudio_host_played();
                if (p > 0)
                    played += p;
            }
            t = (double)played * WA_PERIOD_SAMPLES / 8000.0;
        }
        return JS_NewFloat64(ctx, t);
    }
    case 4: /* state */
        return JS_NewString(
            ctx, slot->state == 2 ? "closed"
                 : slot->state == 1 ? "suspended"
                                    : "running");
    case 5: /* baseLatency: render quantum */
        return JS_NewFloat64(
            ctx, (double)WA_BLOCK /
                     (slot->ctx ? slot->ctx->rate : 8000));
    case 6: /* outputLatency: TX period (stated) */
        return JS_NewFloat64(
            ctx, slot->offline ? 0
                               : (double)WA_PERIOD_SAMPLES /
                                     8000.0);
    case 7: /* length (offline) */
        return JS_NewInt32(ctx, slot->off_length);
    }
    return JS_UNDEFINED;
}
static JSValue wa_ctx_onstate_get(JSContext *ctx,
                                  JSValueConst this_val,
                                  int magic)
{
    struct wa_ctx_slot *slot = wa_slot_of(this_val);
    JSValue h;
    if (!slot)
        return JS_NULL;
    h = magic == 0 ? slot->onstatechange
                   : slot->oncomplete;
    if (JS_IsUndefined(h))
        return JS_NULL;
    return JS_DupValue(ctx, h);
}
static JSValue wa_ctx_onstate_set(JSContext *ctx,
                                  JSValueConst this_val,
                                  JSValueConst val,
                                  int magic)
{
    struct wa_ctx_slot *slot = wa_slot_of(this_val);
    JSValue *h;
    if (!slot)
        return JS_UNDEFINED;
    h = magic == 0 ? &slot->onstatechange
                   : &slot->oncomplete;
    if (!JS_IsUndefined(*h))
        JS_FreeValue(ctx, *h);
    *h = JS_IsFunction(ctx, val) ? JS_DupValue(ctx, val)
                                 : JS_UNDEFINED;
    return JS_UNDEFINED;
}
static JSValue wa_ctx_add_listener(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    struct wa_ctx_slot *slot = wa_slot_of(this_val);
    if (slot && argc >= 2 && slot->nlisteners < 4)
        slot->listeners[slot->nlisteners++] =
            JS_DupValue(ctx, argv[1]);
    return JS_UNDEFINED;
}
static JSValue wa_ctx_timestamp(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    JSValue o = JS_NewObject(ctx);
    JSValue ct = wa_ctx_prop(ctx, this_val, 3);
    JS_SetPropertyStr(ctx, o, "contextTime", ct);
    JS_SetPropertyStr(
        ctx, o, "outputTimestamp",
        JS_NewFloat64(ctx, (double)js_host_millis()));
    return o;
}

/* apply an options dictionary to a fresh node: known
   param names set intrinsic values, known props set
   through the JS setters */
static void wa_apply_options(JSContext *ctx, JSValue node,
                             JSValueConst opts)
{
    static const char *keys[] = {
        "gain", "frequency", "detune", "playbackRate",
        "Q", "delayTime", "threshold", "knee", "ratio",
        "attack", "release", "pan", "offset", "type",
        "loop", "loopStart", "loopEnd", "buffer",
        "normalize", "fftSize", "smoothingTimeConstant",
        "minDecibels", "maxDecibels", "panningModel",
        "distanceModel", "refDistance", "maxDistance",
        "rolloffFactor", "coneInnerAngle",
        "coneOuterAngle", "coneOuterGain", "positionX",
        "positionY", "positionZ", "orientationX",
        "orientationY", "orientationZ", "curve",
        "oversample", 0
    };
    int i;
    if (!JS_IsObject(opts))
        return;
    for (i = 0; keys[i]; i++) {
        JSValue v = JS_GetPropertyStr(ctx, opts, keys[i]);
        if (!JS_IsUndefined(v)) {
            JSValue cur = JS_GetPropertyStr(ctx, node,
                                            keys[i]);
            struct wa_js_param *jp = wa_param_unwrap(cur);
            if (jp)
                jp->p->value = wa_clamp_param(
                    jp->p, wa_num(ctx, v, jp->p->value));
            else
                JS_SetPropertyStr(ctx, node, keys[i],
                                  JS_DupValue(ctx, v));
            JS_FreeValue(ctx, cur);
        }
        JS_FreeValue(ctx, v);
    }
}

/* create* methods; magic = node type.  createDelay's
   arg is maxDelayTime; splitter/merger arg is count. */
static JSValue wa_ctx_create(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv,
                             int magic)
{
    int idx = wa_slot_idx(this_val);
    JSValue node;
    struct wa_js_node *jn;
    if (idx < 0)
        return JS_UNDEFINED;
    node = wa_make_node(ctx, idx, magic);
    if (JS_IsException(node))
        return node;
    jn = wa_node_unwrap(node);
    if (magic == WA_DELAY) {
        double maxd = argc > 0
                          ? wa_num(ctx, argv[0], 1.0)
                          : 1.0;
        int len;
        if (maxd < 0) maxd = 0;
        if (maxd > WA_MAX_DELAY_SEC)
            maxd = WA_MAX_DELAY_SEC;
        len = (int)(maxd * W.ctxs[idx].ctx->rate) +
              WA_BLOCK * 2;
        if (len < WA_BLOCK * 2)
            len = WA_BLOCK * 2;
        jn->n->ring_len = len;
        jn->n->ring[0] = calloc((size_t)len, sizeof(float));
        jn->n->ring[1] = calloc((size_t)len, sizeof(float));
    }
    if (argc > 0 && JS_IsObject(argv[0]) &&
        magic != WA_DELAY)
        wa_apply_options(ctx, node, argv[0]);
    return node;
}
static JSValue wa_ctx_create_buffer(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    struct wa_ctx_slot *slot = wa_slot_of(this_val);
    int ch, len, rate;
    struct wa_buffer *b;
    if (!slot || argc < 3)
        return JS_ThrowTypeError(ctx, "createBuffer args");
    ch = wa_int(ctx, argv[0], 1);
    len = wa_int(ctx, argv[1], 0);
    rate = wa_int(ctx, argv[2], 8000);
    if (ch < 1 || ch > 2 || len <= 0 ||
        len > rate * 120 || rate < 3000 || rate > 96000)
        return wa_throw(ctx, "NotSupportedError",
                        "buffer shape (cap 2ch/120s)");
    b = wa_buffer_new(ch, len, rate);
    if (!b)
        return JS_ThrowOutOfMemory(ctx);
    return wa_buffer_wrap(ctx, b);
}
static JSValue wa_ctx_create_wave(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    struct wa_js_wave *jw;
    JSValue o, lenv;
    int len, i, normalize = 1;
    (void)this_val;
    if (argc < 2)
        return JS_ThrowTypeError(ctx,
                                 "createPeriodicWave");
    lenv = JS_GetPropertyStr(ctx, argv[0], "length");
    len = wa_int(ctx, lenv, 0);
    JS_FreeValue(ctx, lenv);
    if (len < 1 || len > 8192)
        return wa_throw(ctx, "IndexSizeError",
                        "wave length");
    if (argc > 2 && JS_IsObject(argv[2])) {
        JSValue nv = JS_GetPropertyStr(
            ctx, argv[2], "disableNormalization");
        if (JS_ToBool(ctx, nv))
            normalize = 0;
        JS_FreeValue(ctx, nv);
    }
    jw = calloc(1, sizeof *jw);
    if (!jw)
        return JS_ThrowOutOfMemory(ctx);
    jw->len = len;
    jw->normalize = normalize;
    jw->real = malloc(sizeof(float) * len);
    jw->imag = malloc(sizeof(float) * len);
    for (i = 0; i < len; i++) {
        JSValue a = JS_GetPropertyUint32(ctx, argv[0],
                                         (uint32_t)i);
        JSValue b = JS_GetPropertyUint32(ctx, argv[1],
                                         (uint32_t)i);
        jw->real[i] = (float)wa_num(ctx, a, 0);
        jw->imag[i] = (float)wa_num(ctx, b, 0);
        JS_FreeValue(ctx, a);
        JS_FreeValue(ctx, b);
    }
    o = JS_NewObjectClass(ctx, wa_wave_class);
    if (JS_IsException(o)) {
        free(jw->real);
        free(jw->imag);
        free(jw);
        return o;
    }
    JS_SetOpaque(o, jw);
    return o;
}
static JSValue wa_ctx_decode(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    struct wa_ctx_slot *slot = wa_slot_of(this_val);
    size_t len = 0;
    uint8_t *data;
    short *pcm;
    int cap, n, i, rate;
    struct media_info info;
    struct wa_buffer *b;
    JSValue bufobj;
    if (!slot || argc < 1)
        return JS_ThrowTypeError(ctx, "decodeAudioData");
    data = JS_GetArrayBuffer(ctx, &len, argv[0]);
    if (!data) {
        /* typed array view */
        size_t off = 0, blen = 0, bpe = 0;
        JSValue ab = JS_GetTypedArrayBuffer(
            ctx, argv[0], &off, &blen, &bpe);
        if (JS_IsException(ab))
            return wa_promise(
                ctx, 0,
                wa_dom_error(ctx, "EncodingError",
                             "not an ArrayBuffer"));
        data = JS_GetArrayBuffer(ctx, &len, ab);
        JS_FreeValue(ctx, ab);
        if (!data)
            return wa_promise(
                ctx, 0,
                wa_dom_error(ctx, "EncodingError",
                             "not an ArrayBuffer"));
        data += off;
        len = blen;
    }
    rate = slot->ctx ? slot->ctx->rate : 8000;
    cap = rate * 120;
    pcm = malloc(sizeof(short) * cap);
    if (!pcm)
        return JS_ThrowOutOfMemory(ctx);
    n = media_decode(data, (int)len, pcm, cap, rate,
                     &info);
    if (n < 0) {
        free(pcm);
        if (argc > 2 && JS_IsFunction(ctx, argv[2])) {
            JSValue e = wa_dom_error(
                ctx, "EncodingError",
                "unsupported or corrupt audio");
            JS_FreeValue(ctx, JS_Call(ctx, argv[2],
                                      JS_UNDEFINED, 1,
                                      &e));
            JS_FreeValue(ctx, e);
        }
        return wa_promise(
            ctx, 0,
            wa_dom_error(ctx, "EncodingError",
                         "unsupported or corrupt audio"));
    }
    b = wa_buffer_new(1, n > 0 ? n : 1, rate);
    if (!b) {
        free(pcm);
        return JS_ThrowOutOfMemory(ctx);
    }
    for (i = 0; i < n; i++)
        b->data[0][i] = pcm[i] / 32768.0f;
    free(pcm);
    bufobj = wa_buffer_wrap(ctx, b);
    if (argc > 1 && JS_IsFunction(ctx, argv[1])) {
        JSValue arg = JS_DupValue(ctx, bufobj);
        JS_FreeValue(ctx, JS_Call(ctx, argv[1],
                                  JS_UNDEFINED, 1, &arg));
        JS_FreeValue(ctx, arg);
    }
    wa_marker("UI WAUDIO decode fmt=%d rate=%d dur_ms=%d "
              "samples=%d",
              info.fmt, info.rate, info.dur_ms, n);
    return wa_promise(ctx, 1, bufobj);
}

/* ---------- realtime pump ---------- */
static void wa_rt_render_period(struct wa_ctx_slot *slot)
{
    short *dst = wa_ring[slot->rendered_periods %
                         WA_RING_PERIODS];
    int vol = waudio_host_vol_amp();
    int done = 0;
    while (done < WA_PERIOD_SAMPLES) {
        int take, i;
        if (slot->blk_pos >= WA_BLOCK) {
            wa_render_block(slot->ctx, slot->blk[0],
                            slot->blk[1]);
            slot->blk_pos = 0;
            slot->samples_rendered += WA_BLOCK;
        }
        take = WA_BLOCK - slot->blk_pos;
        if (take > WA_PERIOD_SAMPLES - done)
            take = WA_PERIOD_SAMPLES - done;
        for (i = 0; i < take; i++) {
            double v = (slot->blk[0][slot->blk_pos + i] +
                        slot->blk[1][slot->blk_pos + i]) *
                       0.5 * vol / 12000.0;
            int s;
            if (v > 1) v = 1;
            if (v < -1) v = -1;
            s = (int)(v * 32767);
            dst[done + i] = (short)s;
        }
        slot->blk_pos += take;
        done += take;
    }
    slot->rendered_periods++;
}
static void wa_rt_align(struct wa_ctx_slot *slot);
static void wa_rt_pump(struct wa_ctx_slot *slot, int idx)
{
    long long played;
    if (slot->offline || slot->state != 0 || !slot->ctx)
        return;
    if (!waudio_host_present())
        return;
    if (!slot->tx_on) {
            /* render ahead, then claim the pipe; if busy,
           keep the rendered periods and retry next tick
           (graph time does not advance past the ring) */
        while (slot->rendered_periods -
                   slot->played_base <
               WA_AHEAD_PERIODS)
            wa_rt_render_period(slot);
        if (waudio_host_begin(&wa_ring[0][0],
                              WA_RING_PERIODS) != 0)
            return;
        slot->tx_on = 1;
        wa_marker("UI WAUDIO tx start ctx=%d", idx);
    }
    {
        int hp = waudio_host_played();
        if (hp < 0) { /* pipe lost (media/alarm took it) */
            slot->tx_on = 0;
            wa_rt_align(slot);
            wa_marker("UI WAUDIO tx lost ctx=%d", idx);
            return;
        }
        played = slot->played_base + hp;
    }
    while (slot->rendered_periods <
           played + WA_AHEAD_PERIODS)
        wa_rt_render_period(slot);
    wa_check_ended(idx);
}

/* Ring epoch reset, called on resume / tab restore /
   pipe loss before the next begin. */
static void wa_rt_align(struct wa_ctx_slot *slot)
{
    /* Discard buffered-ahead and reset the ring epoch:
       the next rendered period lands in ring[0], which
       is what the host posts first.  Periods already
       played fold into time_base so currentTime stays
       monotonic; graph time itself already advanced
       past the discarded ahead-render (stated skip of
       up to WA_AHEAD_PERIODS periods). */
    slot->time_base += slot->played_base;
    slot->played_base = 0;
    slot->rendered_periods = 0;
}

static JSValue wa_ctx_state_op(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv,
                               int magic)
{
    int idx = wa_slot_idx(this_val);
    struct wa_ctx_slot *slot = wa_slot_of(this_val);
    if (!slot)
        return JS_UNDEFINED;
    if (slot->offline) {
        /* offline suspend/resume handled below */
        extern JSValue wa_offline_op(JSContext *,
                                     int, int, double);
        double t = argc > 0 ? wa_num(ctx, argv[0], 0) : 0;
        return wa_offline_op(ctx, idx, magic, t);
    }
    switch (magic) {
    case 0: /* resume */
        if (slot->state == 2)
            return wa_promise(
                ctx, 0,
                wa_dom_error(ctx, "InvalidStateError",
                             "context closed"));
        if (slot->state == 1) {
            slot->state = 0;
            wa_rt_align(slot);
            wa_fire(idx, 0, "statechange", JS_UNDEFINED);
        }
        wa_rt_pump(slot, idx);
        break;
    case 1: /* suspend */
        if (slot->state == 0) {
            if (slot->tx_on) {
                int p = waudio_host_played();
                if (p > 0)
                    slot->played_base += p;
                waudio_host_stop();
                slot->tx_on = 0;
            }
            slot->state = 1;
            wa_fire(idx, 0, "statechange", JS_UNDEFINED);
            wa_marker("UI WAUDIO suspend ctx=%d", idx);
        }
        break;
    case 2: /* close */
        if (slot->tx_on) {
            waudio_host_stop();
            slot->tx_on = 0;
        }
        slot->state = 2;
        wa_fire(idx, 0, "statechange", JS_UNDEFINED);
        wa_marker("UI WAUDIO close ctx=%d", idx);
        break;
    }
    return wa_promise(ctx, 1, JS_UNDEFINED);
}

/* ---------- offline rendering ---------- */
static void wa_offline_render_until(struct wa_ctx_slot *slot,
                                    int frames)
{
    int done = (int)slot->ctx->frame;
    while (done < frames && done < slot->off_length) {
        float bl[WA_BLOCK], br[WA_BLOCK];
        int n = slot->off_length - done, i;
        if (n > WA_BLOCK) n = WA_BLOCK;
        if (done + n > frames)
            n = frames - done;
        wa_render_block(slot->ctx, bl, br);
        for (i = 0; i < n; i++) {
            if (slot->off_channels == 1) {
                slot->off_buf->data[0][done + i] =
                    (bl[i] + br[i]) * 0.5f;
            } else {
                slot->off_buf->data[0][done + i] = bl[i];
                slot->off_buf->data[1][done + i] = br[i];
            }
        }
        done += n;
        /* render_block advanced a full quantum even for
           a partial tail; frame counter is the truth */
        if (n < WA_BLOCK)
            break;
    }
}
static void wa_offline_finish(JSContext *ctx, int idx)
{
    struct wa_ctx_slot *slot = &W.ctxs[idx];
    JSValue bufobj;
    slot->off_done = 1;
    slot->state = 2;
    wa_check_ended(idx);
    bufobj = wa_buffer_wrap(ctx, slot->off_buf);
    slot->off_buf = 0;
    wa_marker("UI WAUDIO offline done ctx=%d frames=%d",
              idx, slot->off_length);
    if (!JS_IsUndefined(slot->complete_resolve)) {
        JSValue arg = JS_DupValue(ctx, bufobj);
        JS_FreeValue(ctx, JS_Call(ctx,
                                  slot->complete_resolve,
                                  JS_UNDEFINED, 1, &arg));
        JS_FreeValue(ctx, arg);
        JS_FreeValue(ctx, slot->complete_resolve);
        slot->complete_resolve = JS_UNDEFINED;
    }
    wa_fire(idx, 0, "complete", bufobj);
}
/* magic: 0 resume 1 suspend 2 close */
JSValue wa_offline_op(JSContext *ctx, int idx, int magic,
                      double t)
{
    struct wa_ctx_slot *slot = &W.ctxs[idx];
    if (magic == 1) { /* suspend(time) */
        JSValue fns[2], prom;
        if (slot->nsuspend >= 4)
            return wa_promise(
                ctx, 0,
                wa_dom_error(ctx, "InvalidStateError",
                             "too many suspends"));
        prom = JS_NewPromiseCapability(ctx, fns);
        slot->suspend_at[slot->nsuspend] = t;
        slot->suspend_prom[slot->nsuspend] = fns[0];
        JS_FreeValue(ctx, fns[1]);
        slot->nsuspend++;
        return prom;
    }
    if (magic == 2) /* close: offline has none; reject */
        return wa_promise(
            ctx, 0,
            wa_dom_error(ctx, "InvalidStateError",
                         "offline context cannot close"));
    /* render until next suspend or end (start/resume) */
    slot->state = 0;
    for (;;) {
        int target = slot->off_length;
        int i, hit = -1;
        for (i = 0; i < slot->nsuspend; i++) {
            int f = (int)(slot->suspend_at[i] *
                          slot->ctx->rate);
            f = (f + WA_BLOCK - 1) / WA_BLOCK * WA_BLOCK;
            if (f < target) {
                target = f;
                hit = i;
            }
        }
        wa_offline_render_until(slot, target);
        if (hit >= 0 &&
            (int)slot->ctx->frame >= target &&
            target < slot->off_length) {
            JSValue resolve = slot->suspend_prom[hit];
            int j;
            for (j = hit; j + 1 < slot->nsuspend; j++) {
                slot->suspend_at[j] =
                    slot->suspend_at[j + 1];
                slot->suspend_prom[j] =
                    slot->suspend_prom[j + 1];
            }
            slot->nsuspend--;
            slot->state = 1;
            wa_fire(idx, 0, "statechange", JS_UNDEFINED);
            if (!JS_IsUndefined(resolve)) {
                JS_FreeValue(ctx, JS_Call(
                                      ctx, resolve,
                                      JS_UNDEFINED, 0, 0));
                JS_FreeValue(ctx, resolve);
            }
            return wa_promise(ctx, 1, JS_UNDEFINED);
        }
        break;
    }
    wa_offline_finish(ctx, idx);
    return wa_promise(ctx, 1, JS_UNDEFINED);
}
static JSValue wa_ctx_start_rendering(JSContext *ctx,
                                      JSValueConst this_val,
                                      int argc,
                                      JSValueConst *argv)
{
    (void)argc; (void)argv;
    int idx = wa_slot_idx(this_val);
    struct wa_ctx_slot *slot = wa_slot_of(this_val);
    JSValue fns[2], prom;
    if (!slot || !slot->offline)
        return JS_UNDEFINED;
    if (slot->off_started)
        return wa_promise(
            ctx, 0,
            wa_dom_error(ctx, "InvalidStateError",
                         "already rendering"));
    /* create the promise here so it can be returned;
       wa_offline_op magic 3 would create its own */
    prom = JS_NewPromiseCapability(ctx, fns);
    slot->complete_resolve = fns[0];
    JS_FreeValue(ctx, fns[1]);
    slot->off_started = 1;
    wa_marker("UI WAUDIO offline start ctx=%d frames=%d "
              "rate=%d",
              idx, slot->off_length, slot->ctx->rate);
    /* render loop identical to resume path */
    slot->state = 0;
    for (;;) {
        int target = slot->off_length;
        int i, hit = -1;
        for (i = 0; i < slot->nsuspend; i++) {
            int f = (int)(slot->suspend_at[i] *
                          slot->ctx->rate);
            f = (f + WA_BLOCK - 1) / WA_BLOCK * WA_BLOCK;
            if (f < target) {
                target = f;
                hit = i;
            }
        }
        wa_offline_render_until(slot, target);
        if (hit >= 0 && target < slot->off_length) {
            JSValue resolve = slot->suspend_prom[hit];
            int j;
            for (j = hit; j + 1 < slot->nsuspend; j++) {
                slot->suspend_at[j] =
                    slot->suspend_at[j + 1];
                slot->suspend_prom[j] =
                    slot->suspend_prom[j + 1];
            }
            slot->nsuspend--;
            slot->state = 1;
            wa_fire(idx, 0, "statechange", JS_UNDEFINED);
            if (!JS_IsUndefined(resolve)) {
                JS_FreeValue(ctx, JS_Call(
                                      ctx, resolve,
                                      JS_UNDEFINED, 0, 0));
                JS_FreeValue(ctx, resolve);
            }
            return prom;
        }
        break;
    }
    wa_offline_finish(ctx, idx);
    return prom;
}

static const JSCFunctionListEntry wa_ctx_funcs[] = {
    JS_CGETSET_MAGIC_DEF("destination", wa_ctx_prop, 0, 0),
    JS_CGETSET_MAGIC_DEF("listener", wa_ctx_prop, 0, 1),
    JS_CGETSET_MAGIC_DEF("sampleRate", wa_ctx_prop, 0, 2),
    JS_CGETSET_MAGIC_DEF("currentTime", wa_ctx_prop, 0, 3),
    JS_CGETSET_MAGIC_DEF("state", wa_ctx_prop, 0, 4),
    JS_CGETSET_MAGIC_DEF("baseLatency", wa_ctx_prop, 0, 5),
    JS_CGETSET_MAGIC_DEF("outputLatency", wa_ctx_prop,
                         0, 6),
    JS_CGETSET_MAGIC_DEF("length", wa_ctx_prop, 0, 7),
    JS_CGETSET_MAGIC_DEF("onstatechange",
                         wa_ctx_onstate_get,
                         wa_ctx_onstate_set, 0),
    JS_CGETSET_MAGIC_DEF("oncomplete",
                         wa_ctx_onstate_get,
                         wa_ctx_onstate_set, 1),
    JS_CFUNC_DEF("addEventListener", 2,
                 wa_ctx_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 wa_ctx_add_listener),
    JS_CFUNC_DEF("getOutputTimestamp", 0,
                 wa_ctx_timestamp),
    JS_CFUNC_MAGIC_DEF("resume", 0, wa_ctx_state_op, 0),
    JS_CFUNC_MAGIC_DEF("suspend", 1, wa_ctx_state_op, 1),
    JS_CFUNC_MAGIC_DEF("close", 0, wa_ctx_state_op, 2),
    JS_CFUNC_DEF("startRendering", 0,
                 wa_ctx_start_rendering),
    JS_CFUNC_DEF("createBuffer", 3, wa_ctx_create_buffer),
    JS_CFUNC_DEF("createPeriodicWave", 2,
                 wa_ctx_create_wave),
    JS_CFUNC_DEF("decodeAudioData", 1, wa_ctx_decode),
    JS_CFUNC_MAGIC_DEF("createGain", 0, wa_ctx_create,
                       WA_GAIN),
    JS_CFUNC_MAGIC_DEF("createOscillator", 0,
                       wa_ctx_create, WA_OSC),
    JS_CFUNC_MAGIC_DEF("createBufferSource", 0,
                       wa_ctx_create, WA_BUFSRC),
    JS_CFUNC_MAGIC_DEF("createBiquadFilter", 0,
                       wa_ctx_create, WA_BIQUAD),
    JS_CFUNC_MAGIC_DEF("createDelay", 1, wa_ctx_create,
                       WA_DELAY),
    JS_CFUNC_MAGIC_DEF("createConvolver", 0,
                       wa_ctx_create, WA_CONV),
    JS_CFUNC_MAGIC_DEF("createAnalyser", 0,
                       wa_ctx_create, WA_ANALYSER),
    JS_CFUNC_MAGIC_DEF("createDynamicsCompressor", 0,
                       wa_ctx_create, WA_COMP),
    JS_CFUNC_MAGIC_DEF("createStereoPanner", 0,
                       wa_ctx_create, WA_STEREOPAN),
    JS_CFUNC_MAGIC_DEF("createPanner", 0, wa_ctx_create,
                       WA_PANNER),
    JS_CFUNC_MAGIC_DEF("createConstantSource", 0,
                       wa_ctx_create, WA_CONST),
    JS_CFUNC_MAGIC_DEF("createWaveShaper", 0,
                       wa_ctx_create, WA_SHAPER),
    JS_CFUNC_MAGIC_DEF("createChannelSplitter", 1,
                       wa_ctx_create, WA_SPLITTER),
    JS_CFUNC_MAGIC_DEF("createChannelMerger", 1,
                       wa_ctx_create, WA_MERGER),
};

/* ---------- constructors / install / lifecycle ---------- */
static JSValue wa_ctx_ctor(JSContext *ctx,
                           JSValueConst new_target,
                           int argc, JSValueConst *argv,
                           int magic)
{
    int i, idx = -1, rate = 8000, channels = 2, length = 0;
    struct wa_ctx_slot *slot;
    struct wa_js_ctxref *ref;
    JSValue o, dest, lis;
    (void)new_target;
    for (i = 0; i < WA_MAX_CTX; i++)
        if (!W.ctxs[i].used) { idx = i; break; }
    if (idx < 0) {
        /* recycle a finished offline / closed realtime
           slot; generation bump invalidates its stale
           JS wrappers */
        extern void wa_free_slot(JSContext *, int);
        for (i = 0; i < WA_MAX_CTX; i++) {
            struct wa_ctx_slot *sl = &W.ctxs[i];
            if (sl->used &&
                ((sl->offline && sl->off_done) ||
                 (!sl->offline && sl->state == 2))) {
                wa_free_slot(ctx, i);
                idx = i;
                break;
            }
        }
    }
    if (idx < 0)
        return wa_throw(ctx, "InvalidStateError",
                        "context table full (4 live/page)");
    if (magic == 0) { /* AudioContext([options]) */
        if (argc > 0 && JS_IsObject(argv[0])) {
            JSValue rv = JS_GetPropertyStr(
                ctx, argv[0], "sampleRate");
            if (!JS_IsUndefined(rv))
                rate = wa_int(ctx, rv, 8000);
            JS_FreeValue(ctx, rv);
        }
        rate = 8000; /* stated: pipe rate wins */
    } else { /* OfflineAudioContext(ch,len,rate|opts) */
        if (argc > 0 && JS_IsObject(argv[0])) {
            JSValue v;
            v = JS_GetPropertyStr(ctx, argv[0],
                                  "numberOfChannels");
            channels = wa_int(ctx, v, 2);
            JS_FreeValue(ctx, v);
            v = JS_GetPropertyStr(ctx, argv[0], "length");
            length = wa_int(ctx, v, 0);
            JS_FreeValue(ctx, v);
            v = JS_GetPropertyStr(ctx, argv[0],
                                  "sampleRate");
            rate = wa_int(ctx, v, 8000);
            JS_FreeValue(ctx, v);
        } else {
            channels = argc > 0 ? wa_int(ctx, argv[0], 2)
                                : 2;
            length = argc > 1 ? wa_int(ctx, argv[1], 0)
                              : 0;
            rate = argc > 2 ? wa_int(ctx, argv[2], 8000)
                            : 8000;
        }
        if (channels < 1 || channels > 2 || length <= 0 ||
            rate < 3000 || rate > 96000 ||
            length > rate * 120)
            return wa_throw(ctx, "NotSupportedError",
                            "offline shape (cap 2ch/120s)");
    }
    slot = &W.ctxs[idx];
    {
        int gen = slot->gen;
        memset(slot, 0, sizeof *slot);
        slot->gen = gen;
    }
    slot->used = 1;
    slot->offline = magic;
    slot->state = magic ? 1 : 0; /* offline: suspended
                                    until startRendering */
    slot->blk_pos = WA_BLOCK;
    slot->self = JS_UNDEFINED;
    slot->dest_obj = JS_UNDEFINED;
    slot->listener_obj = JS_UNDEFINED;
    slot->onstatechange = JS_UNDEFINED;
    slot->oncomplete = JS_UNDEFINED;
    slot->complete_resolve = JS_UNDEFINED;
    slot->ctx = wa_ctx_new(rate, magic);
    if (!slot->ctx)
        return JS_ThrowOutOfMemory(ctx);
    if (magic) {
        slot->off_length = length;
        slot->off_channels = channels;
        slot->off_buf = wa_buffer_new(channels, length,
                                      rate);
        if (!slot->off_buf)
            return JS_ThrowOutOfMemory(ctx);
    }
    ref = malloc(sizeof *ref);
    ref->idx = idx;
    ref->gen = slot->gen;
    o = JS_NewObjectClass(ctx, magic ? wa_offctx_class
                                     : wa_ctx_class);
    if (JS_IsException(o)) {
        free(ref);
        return o;
    }
    JS_SetOpaque(o, ref);
    slot->self = JS_DupValue(ctx, o);
    dest = wa_wrap_node(ctx, idx, slot->ctx->dest);
    slot->dest_obj = JS_DupValue(ctx, dest);
    JS_FreeValue(ctx, dest);
    {
        struct wa_js_ctxref *lr = malloc(sizeof *lr);
        lr->idx = idx;
        lr->gen = slot->gen;
        lis = JS_NewObjectClass(ctx, wa_listener_class);
        JS_SetOpaque(lis, lr);
        slot->listener_obj = lis;
    }
    wa_marker("UI WAUDIO ctx new idx=%d offline=%d "
              "rate=%d len=%d",
              idx, magic, rate, length);
    return o;
}
static void wa_ctxref_finalizer(JSRuntime *rt, JSValue val)
{
    void *p = JS_GetOpaque(val, wa_ctx_class);
    if (!p)
        p = JS_GetOpaque(val, wa_offctx_class);
    if (!p)
        p = JS_GetOpaque(val, wa_listener_class);
    (void)rt;
    free(p);
}

static JSValue wa_absent_ctor(JSContext *ctx,
                              JSValueConst new_target,
                              int argc, JSValueConst *argv,
                              int magic)
{
    (void)new_target; (void)argc; (void)argv;
    (void)magic;
    return wa_throw(ctx, "NotSupportedError",
                    "not in WAUDIO-S1 subset");
}
static void wa_absent_reg(JSContext *ctx, JSValue glob,
                          const char *name)
{
    JS_SetPropertyStr(
        ctx, glob, name,
        JS_NewCFunctionMagic(ctx, wa_absent_ctor, name, 0,
                             JS_CFUNC_constructor_magic,
                             0));
}

void waudio_install(JSContext *ctx, JSValue glob)
{
    JSValue proto, ctor;
    int i;
    W.ctx = ctx;
    if (!wa_classes_ready) {
        JS_NewClassID(&wa_ctx_class);
        JS_NewClassID(&wa_offctx_class);
        JS_NewClassID(&wa_node_class);
        JS_NewClassID(&wa_param_class);
        JS_NewClassID(&wa_buffer_class);
        JS_NewClassID(&wa_listener_class);
        JS_NewClassID(&wa_wave_class);
        for (i = 0; i < 15; i++)
            JS_NewClassID(&wa_sub_class[i]);
        wa_classes_ready = 1;
    }
    {
        static const JSClassDef ctx_def = {
            "AudioContext", .finalizer =
                                wa_ctxref_finalizer
        };
        static const JSClassDef off_def = {
            "OfflineAudioContext",
            .finalizer = wa_ctxref_finalizer
        };
        static const JSClassDef param_def = {
            "AudioParam", .finalizer = wa_param_finalizer
        };
        static const JSClassDef buffer_def = {
            "AudioBuffer", .finalizer =
                               wa_buffer_finalizer
        };
        static const JSClassDef listener_def = {
            "AudioListener", .finalizer =
                                 wa_ctxref_finalizer
        };
        static const JSClassDef wave_def = {
            "PeriodicWave", .finalizer = wa_wave_finalizer
        };
        JS_NewClass(JS_GetRuntime(ctx), wa_ctx_class,
                    &ctx_def);
        JS_NewClass(JS_GetRuntime(ctx), wa_offctx_class,
                    &off_def);
        JS_NewClass(JS_GetRuntime(ctx), wa_param_class,
                    &param_def);
        JS_NewClass(JS_GetRuntime(ctx), wa_buffer_class,
                    &buffer_def);
        JS_NewClass(JS_GetRuntime(ctx), wa_listener_class,
                    &listener_def);
        JS_NewClass(JS_GetRuntime(ctx), wa_wave_class,
                    &wave_def);
        for (i = 0; i < 15; i++) {
            JSClassDef d;
            memset(&d, 0, sizeof d);
            d.class_name = wa_sub_name[i];
            d.finalizer = wa_node_finalizer;
            JS_NewClass(JS_GetRuntime(ctx),
                        wa_sub_class[i], &d);
        }
    }
    /* node subclass prototypes */
    for (i = 0; i < 15; i++) {
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(
            ctx, proto, wa_node_funcs,
            (int)(sizeof wa_node_funcs /
                  sizeof wa_node_funcs[0]));
        if (wa_sub_funcs[i])
            JS_SetPropertyFunctionList(
                ctx, proto, wa_sub_funcs[i],
                wa_sub_nfuncs[i]);
        JS_SetClassProto(ctx, wa_sub_class[i], proto);
        /* constructor stub: nodes are created via
           context factory methods in this subset */
        wa_absent_reg(ctx, glob, wa_sub_name[i]);
    }
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, wa_param_funcs,
        (int)(sizeof wa_param_funcs /
              sizeof wa_param_funcs[0]));
    JS_SetClassProto(ctx, wa_param_class, proto);
    wa_absent_reg(ctx, glob, "AudioParam");
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, wa_buffer_funcs,
        (int)(sizeof wa_buffer_funcs /
              sizeof wa_buffer_funcs[0]));
    JS_SetClassProto(ctx, wa_buffer_class, proto);
    wa_absent_reg(ctx, glob, "AudioBuffer");
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, wa_listener_funcs,
        (int)(sizeof wa_listener_funcs /
              sizeof wa_listener_funcs[0]));
    JS_SetClassProto(ctx, wa_listener_class, proto);
    wa_absent_reg(ctx, glob, "AudioListener");
    proto = JS_NewObject(ctx);
    JS_SetClassProto(ctx, wa_wave_class, proto);
    wa_absent_reg(ctx, glob, "PeriodicWave");
    /* context prototypes (shared func list) */
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, wa_ctx_funcs,
        (int)(sizeof wa_ctx_funcs /
              sizeof wa_ctx_funcs[0]));
    JS_SetClassProto(ctx, wa_ctx_class, proto);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, wa_ctx_funcs,
        (int)(sizeof wa_ctx_funcs /
              sizeof wa_ctx_funcs[0]));
    JS_SetClassProto(ctx, wa_offctx_class, proto);
    ctor = JS_NewCFunctionMagic(ctx, wa_ctx_ctor,
                                "AudioContext", 0,
                                JS_CFUNC_constructor_magic,
                                0);
    JS_SetPropertyStr(ctx, glob, "AudioContext", ctor);
    JS_SetPropertyStr(
        ctx, glob, "webkitAudioContext",
        JS_NewCFunctionMagic(ctx, wa_ctx_ctor,
                             "AudioContext", 0,
                             JS_CFUNC_constructor_magic, 0));
    ctor = JS_NewCFunctionMagic(ctx, wa_ctx_ctor,
                                "OfflineAudioContext", 3,
                                JS_CFUNC_constructor_magic,
                                1);
    JS_SetPropertyStr(ctx, glob, "OfflineAudioContext",
                      ctor);
    /* absent, stated */
    wa_absent_reg(ctx, glob, "AudioWorkletNode");
    wa_absent_reg(ctx, glob, "MediaStreamAudioSourceNode");
    wa_absent_reg(ctx, glob, "MediaElementAudioSourceNode");
    wa_absent_reg(ctx, glob, "ScriptProcessorNode");
}

void wa_free_slot(JSContext *ctx, int idx)
{
    struct wa_ctx_slot *slot = &W.ctxs[idx];
    int i;
    if (!slot->used)
        return;
    if (slot->tx_on) {
        waudio_host_stop();
        slot->tx_on = 0;
    }
    if (slot->ctx) {
        for (i = 0; i < slot->ctx->nnodes; i++) {
            struct wa_node *n = slot->ctx->nodes[i];
            struct wa_js_node *jn =
                (struct wa_js_node *)n->user;
            if (jn && !JS_IsUndefined(jn->self)) {
                JS_FreeValue(ctx, jn->self);
                jn->self = JS_UNDEFINED;
            }
        }
        wa_ctx_free(slot->ctx);
        free(slot->ctx);
        slot->ctx = 0;
    }
    wa_buffer_unref(slot->off_buf);
    slot->off_buf = 0;
    if (!JS_IsUndefined(slot->self))
        JS_FreeValue(ctx, slot->self);
    if (!JS_IsUndefined(slot->dest_obj))
        JS_FreeValue(ctx, slot->dest_obj);
    if (!JS_IsUndefined(slot->listener_obj))
        JS_FreeValue(ctx, slot->listener_obj);
    if (!JS_IsUndefined(slot->onstatechange))
        JS_FreeValue(ctx, slot->onstatechange);
    if (!JS_IsUndefined(slot->oncomplete))
        JS_FreeValue(ctx, slot->oncomplete);
    if (!JS_IsUndefined(slot->complete_resolve))
        JS_FreeValue(ctx, slot->complete_resolve);
    for (i = 0; i < slot->nlisteners; i++)
        JS_FreeValue(ctx, slot->listeners[i]);
    for (i = 0; i < slot->nsuspend; i++)
        JS_FreeValue(ctx, slot->suspend_prom[i]);
    {
        int gen = slot->gen + 1;
        memset(slot, 0, sizeof *slot);
        slot->gen = gen;
    }
}

void waudio_end_page(void)
{
    int i;
    if (!W.ctx)
        return;
    for (i = 0; i < WA_MAX_CTX; i++)
        wa_free_slot(W.ctx, i);
}
void waudio_tick(void)
{
    int i;
    if (!W.ctx)
        return;
    wa_host_ctx = 1;
    {
        /* one ring, one owner: the context holding the
           pipe, else the first running realtime context.
           Other running contexts stay frozen (stated
           single-owner rule) and never render into the
           shared ring. */
        int owner = -1;
        for (i = 0; i < WA_MAX_CTX; i++)
            if (W.ctxs[i].used && !W.ctxs[i].offline &&
                W.ctxs[i].tx_on)
                owner = i;
        if (owner < 0)
            for (i = 0; i < WA_MAX_CTX; i++)
                if (W.ctxs[i].used &&
                    !W.ctxs[i].offline &&
                    W.ctxs[i].state == 0) {
                    owner = i;
                    break;
                }
        if (owner >= 0 &&
            W.ctxs[owner].state == 0)
            wa_rt_pump(&W.ctxs[owner], owner);
    }
    wa_host_ctx = 0;
}
/* TAB-S2: backgrounding a tab suspends realtime
   contexts (stated); restoring resumes those that were
   running. */
void waudio_live_save(void)
{
    int i;
    for (i = 0; i < WA_MAX_CTX; i++) {
        struct wa_ctx_slot *slot = &W.ctxs[i];
        if (!slot->used || slot->offline)
            continue;
        slot->tab_suspended = slot->state == 0;
        if (slot->tx_on) {
            int p = waudio_host_played();
            if (p > 0)
                slot->played_base += p;
            waudio_host_stop();
            slot->tx_on = 0;
        }
    }
}
void waudio_live_restore(void)
{
    int i;
    for (i = 0; i < WA_MAX_CTX; i++) {
        struct wa_ctx_slot *slot = &W.ctxs[i];
        if (!slot->used || slot->offline)
            continue;
        if (slot->tab_suspended && slot->state == 0) {
            wa_rt_align(slot);
            slot->tab_suspended = 0;
        }
    }
}
