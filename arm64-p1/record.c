/* record.c - RECORD-S1: getUserMedia + MediaRecorder
 * subset, JS side.  The native camera permission
 * dialog lives in ui.c (kv "record"); the microphone
 * permission reuses the SPEECH-S1 store/dialog.
 *
 * ALL capture hardware is SIMULATED (stated in device
 * labels and here): a virtual camera producing a
 * deterministic animated test pattern (color bars +
 * moving box) and a virtual microphone producing a
 * 440 Hz sine.  Real camera/microphone capture is
 * real-device work; nothing here touches a sensor.
 * canvas.captureStream captures the real canvas
 * pixels.  MediaRecorder muxes a real WebM stream
 * (VP8 video via the ENCODER-S1 core + Opus audio,
 * intra-only video, stated) that the guest's own
 * <video>/MSE player can play back.
 *
 * Permission model: secure context only (https or
 * localhost); getUserMedia prompts per kind (camera
 * dialog, then microphone dialog), grants persist
 * per-origin; denial rejects NotAllowedError.  No
 * user-activation gate (stated, same as PAY/CLIP/
 * WEBUSB/MIDI/SERIAL).  Caps (stated): video
 * <=640x480, fps <=30, recording buffer <=2 MiB,
 * one pending getUserMedia at a time.
 *
 * RTC-S3: bridge exports at the frame-source section
 * let rtc.c pull camera/canvas RGBA + mic PCM from
 * local tracks and push decoded remote frames/PCM
 * into source=4 (remote) tracks for ontrack/srcObject.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "quickjs.h"
#include "encoder.h"

typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long long u64;

extern void js_host_marker(const char *text);
extern u64 js_host_millis(void);
extern void js_burst_call(void (*fn)(void *), void *arg);
static void rc_noop_burst(void *arg) { (void)arg; }
extern JSValue js_blob_make_c(JSContext *ctx,
                              const unsigned char *data,
                              size_t len, const char *type,
                              const char *name, int is_file);
extern int dom_canvas_size(int node, int *w, int *h);
extern int dom_canvas_get_pixels(int node, int x, int y,
                                 int w, int h,
                                 unsigned char *rgba);
/* ui.c camera permission host (kv "record") */
extern int record_host_cam_perm(const char *origin);
extern int record_host_cam_request(const char *origin);
extern int record_host_cam_result(void);
/* SPEECH-S1 microphone permission host (kv "speech") */
extern int speech_host_mic_perm(const char *origin);
extern int speech_host_mic_request(const char *origin);
extern int speech_host_mic_result(void);

#define RC_MAX_LISTEN 6
struct rc_listen { char type[32]; JSValue fn; };

#define RC_NTRACK 24
#define RC_NSTREAM 12
#define RC_NREC 4
#define RC_BUF_CAP (2 * 1024 * 1024)

struct rc_track {
    int used;
    int kind;        /* 1 video 2 audio */
    int source;      /* 1 camera 2 mic 3 canvas
                        4 remote (RTC-S3) */
    int node;        /* canvas node or -1 */
    int w, h, fps;
    int enabled, ended;
    int frame_req;   /* canvas manual frame request */
    char id[40];
    char label[64];
    JSValue obj;
    struct rc_listen listen[RC_MAX_LISTEN];
    int nlisten;
    /* RTC-S3 remote sink (source=4) */
    unsigned short *rframe; /* latest RGB565, rw*rh */
    int rw, rh;
    long rframes;           /* decoded video frames */
    long rsamples;          /* decoded audio samples */
    double rsumsq;          /* audio energy */
};
struct rc_stream {
    int used;
    int tracks[RC_NTRACK];
    int ntracks;
    char id[40];
    JSValue obj;
    struct rc_listen listen[RC_MAX_LISTEN];
    int nlisten;
};
struct rc_rec {
    int used;
    int stream;
    int state;       /* 0 inactive 1 recording 2 paused */
    char mime[64];
    int vbps, abps;
    int has_video, has_audio;
    int vtrack, atrack; /* track indices or -1 */
    int w, h, fps;
    struct enc_video venc;
    struct enc_audio aenc;
    int venc_on, aenc_on;
    u8 *buf;
    int len, cap;
    int sent;        /* bytes already in dataavailable */
    u64 start_ms;    /* wall start */
    u64 paused_accum;
    u64 pause_start;
    int timeslice;
    u64 last_chunk_elapsed;
    int frame_idx;   /* video frames encoded */
    int audio_idx;   /* opus packets encoded */
    int cluster_ms;  /* current cluster timestamp */
    int header_done;
    JSValue obj;
    struct rc_listen listen[RC_MAX_LISTEN];
    int nlisten;
};
struct rc_state {
    JSContext *ctx;
    char origin[320];
    int secure;
    JSValue devices_obj;
    struct rc_listen dev_listen[RC_MAX_LISTEN];
    int dev_nlisten;
    /* pending getUserMedia */
    int pend_stage;  /* 0 none 1 camera 2 mic */
    int pend_video, pend_audio;
    int pend_w, pend_h, pend_fps;
    JSValue pend_res, pend_rej;
    long gum_count, rec_count;
    int seq;
};
static struct {
    struct rc_state rc;
    struct rc_track tracks[RC_NTRACK];
    struct rc_stream streams[RC_NSTREAM];
    struct rc_rec recs[RC_NREC];
} g_all;
#define g_rc g_all.rc
#define g_tracks g_all.tracks
#define g_streams g_all.streams
#define g_recs g_all.recs

static JSClassID cls_devices, cls_stream, cls_track,
    cls_recorder;

struct rc_ref { int a, b; };
static void rc_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt; (void)val; /* refs tiny, page-lifetime */
}
static void rc_marker(const char *what, long a)
{
    char buf[96];
    snprintf(buf, sizeof buf, "RECORD %s %ld", what, a);
    js_host_marker(buf);
}
static void scopy(char *dst, const char *src, int cap)
{
    int i = 0;
    if (cap <= 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i]; i++;
    }
    dst[i] = 0;
}
static void origin_of(const char *url, char *out, int cap)
{
    const char *p = strstr(url, "://");
    int i = 0;
    if (!p) { scopy(out, url, cap); return; }
    p += 3;
    while (url + i < p && i < cap - 1) {
        out[i] = url[i]; i++;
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
static JSValue rc_dom_error(JSContext *ctx,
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
static JSValue rc_promise(JSContext *ctx, JSValue val,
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
static JSValue rc_reject(JSContext *ctx, const char *name,
                         const char *msg)
{
    return rc_promise(ctx, rc_dom_error(ctx, name, msg), 1);
}
static JSValue rc_resolve(JSContext *ctx, JSValue val)
{
    return rc_promise(ctx, val, 0);
}
static void set_str(JSContext *ctx, JSValue o,
                    const char *k, const char *v)
{
    JS_SetPropertyStr(ctx, o, k,
                      JS_NewString(ctx, v ? v : ""));
}
static void set_int(JSContext *ctx, JSValue o,
                    const char *k, int v)
{
    JS_SetPropertyStr(ctx, o, k, JS_NewInt32(ctx, v));
}
static void set_bool(JSContext *ctx, JSValue o,
                     const char *k, int v)
{
    JS_SetPropertyStr(ctx, o, k, JS_NewBool(ctx, v));
}
static JSValue make_obj(JSContext *ctx, JSClassID cid,
                        int a, int b)
{
    JSValue o = JS_NewObjectClass(ctx, cid);
    struct rc_ref *r = malloc(sizeof *r);
    r->a = a; r->b = b;
    JS_SetOpaque(o, r);
    return o;
}
static struct rc_ref *ref_of(JSValueConst v, JSClassID cid)
{
    return JS_GetOpaque(v, cid);
}
static JSValue illegal_ctor(JSContext *ctx,
                            JSValueConst new_target,
                            int argc, JSValueConst *argv)
{
    (void)new_target; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
static JSValue listen_add(JSContext *ctx,
                          struct rc_listen *tab, int *n,
                          int argc, JSValueConst *argv)
{
    char type[32];
    int i;
    if (argc < 2 || !JS_IsString(argv[0]) ||
        !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    {
        const char *s = JS_ToCString(ctx, argv[0]);
        scopy(type, s ? s : "", sizeof type);
        if (s) JS_FreeCString(ctx, s);
    }
    for (i = 0; i < *n; i++)
        if (!strcmp(tab[i].type, type) &&
            JS_VALUE_GET_PTR(tab[i].fn) ==
                JS_VALUE_GET_PTR(argv[1]))
            return JS_UNDEFINED;
    if (*n < RC_MAX_LISTEN) {
        scopy(tab[*n].type, type, 32);
        tab[*n].fn = JS_DupValue(ctx, argv[1]);
        (*n)++;
    }
    return JS_UNDEFINED;
}
static JSValue listen_remove(JSContext *ctx,
                             struct rc_listen *tab, int *n,
                             int argc, JSValueConst *argv)
{
    char type[32];
    int i;
    if (argc < 2 || !JS_IsString(argv[0]))
        return JS_UNDEFINED;
    {
        const char *s = JS_ToCString(ctx, argv[0]);
        scopy(type, s ? s : "", sizeof type);
        if (s) JS_FreeCString(ctx, s);
    }
    for (i = 0; i < *n; i++)
        if (!strcmp(tab[i].type, type) &&
            JS_VALUE_GET_PTR(tab[i].fn) ==
                JS_VALUE_GET_PTR(argv[1])) {
            JS_FreeValue(ctx, tab[i].fn);
            tab[i] = tab[--(*n)];
            break;
        }
    return JS_UNDEFINED;
}
static void dispatch_ev(JSContext *ctx, JSValue target,
                        struct rc_listen *tab, int n,
                        const char *type, JSValue ev)
{
    char prop[48];
    JSValue handler;
    int i;
    snprintf(prop, sizeof prop, "on%s", type);
    handler = JS_GetPropertyStr(ctx, target, prop);
    if (JS_IsFunction(ctx, handler)) {
        JSValue ret = JS_Call(ctx, handler, target, 1, &ev);
        JS_FreeValue(ctx, ret);
    }
    JS_FreeValue(ctx, handler);
    for (i = 0; i < n; i++)
        if (!strcmp(tab[i].type, type)) {
            JSValue ret = JS_Call(ctx, tab[i].fn, target,
                                  1, &ev);
            JS_FreeValue(ctx, ret);
        }
}
static int opt_int(JSContext *ctx, JSValueConst o,
                   const char *k, int *out)
{
    JSValue v = JS_GetPropertyStr(ctx, o, k);
    int ok = JS_IsNumber(v);
    if (ok) {
        int32_t n = 0;
        JS_ToInt32(ctx, &n, v);
        *out = (int)n;
    }
    JS_FreeValue(ctx, v);
    return ok;
}
static int opt_str(JSContext *ctx, JSValueConst o,
                   const char *k, char *out, int cap)
{
    JSValue v = JS_GetPropertyStr(ctx, o, k);
    const char *s = JS_IsString(v)
                        ? JS_ToCString(ctx, v) : 0;
    int ok = s != 0;
    if (s) {
        scopy(out, s, cap);
        JS_FreeCString(ctx, s);
    }
    JS_FreeValue(ctx, v);
    return ok;
}
/* constraint value: number, or {exact/ideal/max/min:n}.
   Returns 1 and sets *out (exact preferred); *exact set
   when an exact bound was given. */
static int constraint_int(JSContext *ctx, JSValueConst o,
                          const char *k, int *out,
                          int *exact)
{
    JSValue v = JS_GetPropertyStr(ctx, o, k);
    int ok = 0;
    *exact = 0;
    if (JS_IsNumber(v)) {
        int32_t n = 0;
        JS_ToInt32(ctx, &n, v);
        *out = (int)n;
        ok = 1;
    } else if (JS_IsObject(v)) {
        int n;
        if (opt_int(ctx, v, "exact", &n)) {
            *out = n; *exact = 1; ok = 1;
        } else if (opt_int(ctx, v, "ideal", &n)) {
            *out = n; ok = 1;
        } else if (opt_int(ctx, v, "max", &n)) {
            *out = n; ok = 1;
        } else if (opt_int(ctx, v, "min", &n)) {
            *out = n; ok = 1;
        }
    }
    JS_FreeValue(ctx, v);
    return ok;
}

/* ================= tracks / streams ================= */
static JSValue track_obj(JSContext *ctx, int idx);
static JSValue stream_obj(JSContext *ctx, int idx);
static int track_alloc(void)
{
    int i;
    for (i = 0; i < RC_NTRACK; i++)
        if (!g_tracks[i].used) {
            memset(&g_tracks[i], 0, sizeof g_tracks[i]);
            g_tracks[i].used = 1;
            g_tracks[i].enabled = 1;
            g_tracks[i].node = -1;
            g_tracks[i].obj = JS_UNDEFINED;
            return i;
        }
    return -1;
}
static int stream_alloc(void)
{
    int i;
    for (i = 0; i < RC_NSTREAM; i++)
        if (!g_streams[i].used) {
            memset(&g_streams[i], 0,
                   sizeof g_streams[i]);
            g_streams[i].used = 1;
            g_streams[i].obj = JS_UNDEFINED;
            snprintf(g_streams[i].id,
                     sizeof g_streams[i].id,
                     "stream-%d", ++g_rc.seq);
            return i;
        }
    return -1;
}
static void track_sync(JSContext *ctx, int idx)
{
    struct rc_track *t = &g_tracks[idx];
    if (JS_IsUndefined(t->obj))
        return;
    set_bool(ctx, t->obj, "enabled", t->enabled);
    set_bool(ctx, t->obj, "muted", 0);
    set_str(ctx, t->obj, "readyState",
            t->ended ? "ended" : "live");
}
static void stream_sync(JSContext *ctx, int idx)
{
    struct rc_stream *s = &g_streams[idx];
    int i, active = 0;
    if (JS_IsUndefined(s->obj))
        return;
    for (i = 0; i < s->ntracks; i++)
        if (!g_tracks[s->tracks[i]].ended)
            active = 1;
    set_bool(ctx, s->obj, "active", active);
}
static JSValue track_obj(JSContext *ctx, int idx)
{
    struct rc_track *t = &g_tracks[idx];
    JSValue o = t->obj;
    if (!JS_IsUndefined(o))
        return JS_DupValue(ctx, o);
    o = make_obj(ctx, cls_track, idx, 0);
    set_str(ctx, o, "kind",
            t->kind == 1 ? "video" : "audio");
    set_str(ctx, o, "id", t->id);
    set_str(ctx, o, "label", t->label);
    set_str(ctx, o, "contentHint", "");
    JS_SetPropertyStr(ctx, o, "onended", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onmute", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onunmute", JS_NULL);
    t->obj = JS_DupValue(ctx, o);
    track_sync(ctx, idx);
    return o;
}
static JSValue stream_obj(JSContext *ctx, int idx)
{
    struct rc_stream *s = &g_streams[idx];
    JSValue o = s->obj;
    if (!JS_IsUndefined(o))
        return JS_DupValue(ctx, o);
    o = make_obj(ctx, cls_stream, idx, 0);
    set_str(ctx, o, "id", s->id);
    JS_SetPropertyStr(ctx, o, "onaddtrack", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onremovetrack", JS_NULL);
    s->obj = JS_DupValue(ctx, o);
    stream_sync(ctx, idx);
    return o;
}
static int stream_add_track_idx(JSContext *ctx, int sidx,
                                int tidx, int fire)
{
    struct rc_stream *s = &g_streams[sidx];
    int i;
    for (i = 0; i < s->ntracks; i++)
        if (s->tracks[i] == tidx)
            return 0;
    if (s->ntracks >= RC_NTRACK)
        return -1;
    s->tracks[s->ntracks++] = tidx;
    stream_sync(ctx, sidx);
    if (fire && !JS_IsUndefined(s->obj)) {
        JSValue ev = JS_NewObject(ctx);
        set_str(ctx, ev, "type", "addtrack");
        JS_SetPropertyStr(ctx, ev, "track",
                          track_obj(ctx, tidx));
        JS_SetPropertyStr(ctx, ev, "target",
                          JS_DupValue(ctx, s->obj));
        dispatch_ev(ctx, s->obj, s->listen, s->nlisten,
                    "addtrack", ev);
        JS_FreeValue(ctx, ev);
    }
    return 0;
}
static int make_track(int kind, int source, int node,
                      int w, int h, int fps,
                      const char *label)
{
    int i = track_alloc();
    struct rc_track *t;
    if (i < 0)
        return -1;
    t = &g_tracks[i];
    t->kind = kind;
    t->source = source;
    t->node = node;
    t->w = w; t->h = h; t->fps = fps;
    snprintf(t->id, sizeof t->id, "track-%d", ++g_rc.seq);
    scopy(t->label, label, sizeof t->label);
    return i;
}
#define TRACK_OR_THROW                                      \
    struct rc_ref *rr = ref_of(this_val, cls_track);         \
    if (!rr)                                                \
        return JS_ThrowTypeError(ctx,                       \
                                 "not a MediaStreamTrack"); \
    struct rc_track *t = &g_tracks[rr->a];                   \
    int tidx = rr->a
static JSValue track_stop(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    int i;
    (void)argc; (void)argv;
    TRACK_OR_THROW;
    t->ended = 1;
    track_sync(ctx, tidx);
    for (i = 0; i < RC_NSTREAM; i++)
        if (g_streams[i].used)
            stream_sync(ctx, i);
    rc_marker("track-stop", tidx);
    return JS_UNDEFINED;
}
static JSValue track_clone(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    int n;
    (void)argc; (void)argv;
    TRACK_OR_THROW;
    n = make_track(t->kind, t->source, t->node, t->w, t->h,
                   t->fps, t->label);
    if (n < 0)
        return JS_ThrowRangeError(ctx, "too many tracks");
    g_tracks[n].enabled = t->enabled;
    g_tracks[n].ended = t->ended;
    return track_obj(ctx, n);
}
static JSValue track_settings(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    JSValue o;
    (void)argc; (void)argv;
    TRACK_OR_THROW;
    o = JS_NewObject(ctx);
    if (t->kind == 1) {
        set_int(ctx, o, "width", t->w);
        set_int(ctx, o, "height", t->h);
        JS_SetPropertyStr(ctx, o, "frameRate",
                          JS_NewFloat64(ctx, t->fps));
        set_str(ctx, o, "facingMode",
                t->source == 1 ? "user" : "");
        set_str(ctx, o, "deviceId",
                t->source == 1 ? "sim-camera-1"
                : t->source == 3 ? "canvas" : "");
    } else {
        set_int(ctx, o, "sampleRate", 48000);
        set_int(ctx, o, "channelCount", 1);
        set_bool(ctx, o, "echoCancellation", 0);
        set_bool(ctx, o, "noiseSuppression", 0);
        set_bool(ctx, o, "autoGainControl", 0);
        set_str(ctx, o, "deviceId", "sim-mic-1");
    }
    return o;
}
static JSValue track_capabilities(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    JSValue o, r;
    (void)argc; (void)argv;
    TRACK_OR_THROW;
    o = JS_NewObject(ctx);
    if (t->kind == 1) {
        r = JS_NewObject(ctx);
        set_int(ctx, r, "min", 16);
        set_int(ctx, r, "max", 640);
        JS_SetPropertyStr(ctx, o, "width", r);
        r = JS_NewObject(ctx);
        set_int(ctx, r, "min", 16);
        set_int(ctx, r, "max", 480);
        JS_SetPropertyStr(ctx, o, "height", r);
        r = JS_NewObject(ctx);
        set_int(ctx, r, "min", 0);
        set_int(ctx, r, "max", 30);
        JS_SetPropertyStr(ctx, o, "frameRate", r);
    } else {
        r = JS_NewObject(ctx);
        set_int(ctx, r, "min", 8000);
        set_int(ctx, r, "max", 48000);
        JS_SetPropertyStr(ctx, o, "sampleRate", r);
        r = JS_NewObject(ctx);
        set_int(ctx, r, "min", 1);
        set_int(ctx, r, "max", 1);
        JS_SetPropertyStr(ctx, o, "channelCount", r);
    }
    return o;
}
static JSValue track_constraints(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    (void)argc; (void)argv;
    TRACK_OR_THROW;
    (void)t;
    return JS_NewObject(ctx);
}
static JSValue track_apply(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    int v, exact;
    TRACK_OR_THROW;
    if (argc >= 1 && JS_IsObject(argv[0]) &&
        t->kind == 1) {
        if (constraint_int(ctx, argv[0], "width", &v,
                           &exact)) {
            if (exact && (v > 640 || v < 16)) {
                JSValue e = rc_dom_error(
                    ctx, "OverconstrainedError",
                    "width not satisfiable");
                set_str(ctx, e, "constraint", "width");
                return rc_promise(ctx, e, 1);
            }
            t->w = v < 16 ? 16 : v > 640 ? 640 : v;
        }
        if (constraint_int(ctx, argv[0], "height", &v,
                           &exact)) {
            if (exact && (v > 480 || v < 16)) {
                JSValue e = rc_dom_error(
                    ctx, "OverconstrainedError",
                    "height not satisfiable");
                set_str(ctx, e, "constraint", "height");
                return rc_promise(ctx, e, 1);
            }
            t->h = v < 16 ? 16 : v > 480 ? 480 : v;
        }
        if (constraint_int(ctx, argv[0], "frameRate", &v,
                           &exact))
            t->fps = v < 0 ? 0 : v > 30 ? 30 : v;
    }
    return rc_resolve(ctx, JS_UNDEFINED);
}
static JSValue track_request_frame(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    (void)argc; (void)argv;
    TRACK_OR_THROW;
    if (t->source == 3)
        t->frame_req = 1;
    return JS_UNDEFINED;
}
static JSValue track_enabled_get(JSContext *ctx,
                                 JSValueConst this_val)
{
    TRACK_OR_THROW;
    return JS_NewBool(ctx, t->enabled);
}
static JSValue track_enabled_set(JSContext *ctx,
                                 JSValueConst this_val,
                                 JSValueConst a)
{
    TRACK_OR_THROW;
    t->enabled = JS_ToBool(ctx, a);
    track_sync(ctx, tidx);
    return JS_DupValue(ctx, a);
}
static JSValue track_listen_add(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    TRACK_OR_THROW;
    return listen_add(ctx, t->listen, &t->nlisten, argc,
                      argv);
}
static JSValue track_listen_remove(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    TRACK_OR_THROW;
    return listen_remove(ctx, t->listen, &t->nlisten,
                         argc, argv);
}
#define STREAM_OR_THROW                                     \
    struct rc_ref *rr = ref_of(this_val, cls_stream);        \
    if (!rr)                                                \
        return JS_ThrowTypeError(ctx,                       \
                                 "not a MediaStream");      \
    struct rc_stream *s = &g_streams[rr->a];                 \
    int sidx = rr->a
static JSValue stream_tracks(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv, int magic)
{
    JSValue arr;
    int i, n = 0;
    (void)argc; (void)argv;
    STREAM_OR_THROW;
    arr = JS_NewArray(ctx);
    for (i = 0; i < s->ntracks; i++) {
        int ti = s->tracks[i];
        if (magic == 1 && g_tracks[ti].kind != 1)
            continue;
        if (magic == 2 && g_tracks[ti].kind != 2)
            continue;
        JS_SetPropertyUint32(ctx, arr, (uint32_t)n++,
                             track_obj(ctx, ti));
    }
    return arr;
}
static JSValue stream_get_track_by_id(JSContext *ctx,
                                      JSValueConst this_val,
                                      int argc,
                                      JSValueConst *argv)
{
    char id[64];
    int i;
    STREAM_OR_THROW;
    if (argc < 1 || !JS_IsString(argv[0]))
        return JS_NULL;
    {
        const char *str = JS_ToCString(ctx, argv[0]);
        scopy(id, str ? str : "", sizeof id);
        if (str) JS_FreeCString(ctx, str);
    }
    for (i = 0; i < s->ntracks; i++)
        if (!strcmp(g_tracks[s->tracks[i]].id, id))
            return track_obj(ctx, s->tracks[i]);
    return JS_NULL;
}
static JSValue stream_add_track(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    struct rc_ref *tr;
    STREAM_OR_THROW;
    if (argc < 1 ||
        !(tr = ref_of(argv[0], cls_track)))
        return JS_ThrowTypeError(ctx,
                                 "track required");
    stream_add_track_idx(ctx, sidx, tr->a, 0);
    return JS_UNDEFINED;
}
static JSValue stream_remove_track(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    struct rc_ref *tr;
    int i;
    STREAM_OR_THROW;
    if (argc < 1 ||
        !(tr = ref_of(argv[0], cls_track)))
        return JS_ThrowTypeError(ctx,
                                 "track required");
    for (i = 0; i < s->ntracks; i++)
        if (s->tracks[i] == tr->a) {
            memmove(&s->tracks[i], &s->tracks[i + 1],
                    (size_t)(s->ntracks - i - 1) *
                        sizeof(int));
            s->ntracks--;
            break;
        }
    stream_sync(ctx, sidx);
    return JS_UNDEFINED;
}
static JSValue stream_clone(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    int ns, i;
    (void)argc; (void)argv;
    STREAM_OR_THROW;
    ns = stream_alloc();
    if (ns < 0)
        return JS_ThrowRangeError(ctx, "too many streams");
    for (i = 0; i < s->ntracks; i++) {
        struct rc_track *t = &g_tracks[s->tracks[i]];
        int nt = make_track(t->kind, t->source, t->node,
                            t->w, t->h, t->fps, t->label);
        if (nt >= 0) {
            g_tracks[nt].enabled = t->enabled;
            g_tracks[nt].ended = t->ended;
            stream_add_track_idx(ctx, ns, nt, 0);
        }
    }
    return stream_obj(ctx, ns);
}
static JSValue stream_listen_add(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    STREAM_OR_THROW;
    return listen_add(ctx, s->listen, &s->nlisten, argc,
                      argv);
}
static JSValue stream_listen_remove(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    STREAM_OR_THROW;
    return listen_remove(ctx, s->listen, &s->nlisten,
                         argc, argv);
}
static JSValue stream_ctor(JSContext *ctx,
                           JSValueConst new_target,
                           int argc, JSValueConst *argv)
{
    int ns, i;
    (void)new_target;
    ns = stream_alloc();
    if (ns < 0)
        return JS_ThrowRangeError(ctx, "too many streams");
    if (argc >= 1 && JS_IsArray(ctx, argv[0])) {
        JSValue lv = JS_GetPropertyStr(ctx, argv[0],
                                       "length");
        int32_t n = 0;
        JS_ToInt32(ctx, &n, lv);
        JS_FreeValue(ctx, lv);
        for (i = 0; i < n; i++) {
            JSValue e = JS_GetPropertyUint32(
                ctx, argv[0], (uint32_t)i);
            struct rc_ref *tr = ref_of(e, cls_track);
            if (tr)
                stream_add_track_idx(ctx, ns, tr->a, 0);
            JS_FreeValue(ctx, e);
        }
    } else if (argc >= 1) {
        struct rc_ref *sr = ref_of(argv[0], cls_stream);
        if (sr) {
            struct rc_stream *src = &g_streams[sr->a];
            for (i = 0; i < src->ntracks; i++)
                stream_add_track_idx(ctx, ns,
                                     src->tracks[i], 0);
        }
    }
    return stream_obj(ctx, ns);
}

/* ================= getUserMedia ================= */
static JSValue gum_finish(JSContext *ctx, int ok)
{
    JSValue res = g_rc.pend_res, rej = g_rc.pend_rej;
    int want_v = g_rc.pend_video, want_a = g_rc.pend_audio;
    int w = g_rc.pend_w, h = g_rc.pend_h,
        fps = g_rc.pend_fps;
    g_rc.pend_stage = 0;
    g_rc.pend_res = JS_UNDEFINED;
    g_rc.pend_rej = JS_UNDEFINED;
    if (!ok) {
        JSValue e = rc_dom_error(
            ctx, "NotAllowedError",
            "permission denied (simulated devices)");
        JSValue ret = JS_Call(ctx, rej, JS_UNDEFINED, 1,
                              &e);
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, e);
        JS_FreeValue(ctx, res);
        JS_FreeValue(ctx, rej);
        rc_marker("gum-denied", g_rc.gum_count);
        return JS_UNDEFINED;
    }
    {
        int ns = stream_alloc();
        JSValue stream, ret;
        if (ns < 0) {
            JSValue e = rc_dom_error(ctx, "AbortError",
                                     "too many streams");
            ret = JS_Call(ctx, rej, JS_UNDEFINED, 1, &e);
            JS_FreeValue(ctx, ret);
            JS_FreeValue(ctx, e);
            JS_FreeValue(ctx, res);
            JS_FreeValue(ctx, rej);
            return JS_UNDEFINED;
        }
        if (want_v) {
            int ti = make_track(
                1, 1, -1, w, h, fps,
                "AlexSim Camera (simulated)");
            if (ti >= 0)
                stream_add_track_idx(ctx, ns, ti, 0);
        }
        if (want_a) {
            int ti = make_track(
                2, 2, -1, 0, 0, 0,
                "AlexSim Microphone (simulated)");
            if (ti >= 0)
                stream_add_track_idx(ctx, ns, ti, 0);
        }
        stream = stream_obj(ctx, ns);
        ret = JS_Call(ctx, res, JS_UNDEFINED, 1, &stream);
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, stream);
        JS_FreeValue(ctx, res);
        JS_FreeValue(ctx, rej);
        rc_marker("gum-granted", g_rc.gum_count);
    }
    return JS_UNDEFINED;
}
/* advance the pending permission flow; called from
   getUserMedia and record_tick */
static void gum_advance(JSContext *ctx)
{
    while (g_rc.pend_stage) {
        int r;
        if (g_rc.pend_stage == 1) {
            r = record_host_cam_result();
            if (r == -1)
                return; /* dialog up */
            if (r == 2) {
                gum_finish(ctx, 0);
                return;
            }
            /* granted (or no result queued): mic next */
            if (g_rc.pend_audio) {
                g_rc.pend_stage = 2;
                speech_host_mic_request(g_rc.origin);
                continue;
            }
            gum_finish(ctx, 1);
            return;
        } else {
            r = speech_host_mic_result();
            if (r == -1)
                return;
            gum_finish(ctx, r == 1);
            return;
        }
    }
}
static JSValue over_reject(JSContext *ctx,
                           const char *constraint)
{
    JSValue e = rc_dom_error(ctx, "OverconstrainedError",
                             "constraint not satisfiable");
    set_str(ctx, e, "constraint", constraint);
    return rc_promise(ctx, e, 1);
}
extern int pp_allows(const char *feature); /* PERMPOL-S1 */
static JSValue dev_get_user_media(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    JSValue v, a;
    int want_v = 0, want_a = 0;
    int w = 320, h = 240, fps = 10, n, exact;
    char s[64];
    (void)this_val;
    if (!g_rc.secure)
        return rc_reject(ctx, "NotAllowedError",
                         "secure context required");
    if (argc < 1 || !JS_IsObject(argv[0]))
        return rc_reject(ctx, "TypeError",
                         "constraints required");
    v = JS_GetPropertyStr(ctx, argv[0], "video");
    a = JS_GetPropertyStr(ctx, argv[0], "audio");
    want_v = JS_ToBool(ctx, v) == 1;
    want_a = JS_ToBool(ctx, a) == 1;
    if (want_v && JS_IsObject(v)) {
        if (constraint_int(ctx, v, "width", &n, &exact)) {
            if (exact && (n > 640 || n < 16)) {
                JS_FreeValue(ctx, v);
                JS_FreeValue(ctx, a);
                return over_reject(ctx, "width");
            }
            w = n < 16 ? 16 : n > 640 ? 640 : n;
        }
        if (constraint_int(ctx, v, "height", &n, &exact)) {
            if (exact && (n > 480 || n < 16)) {
                JS_FreeValue(ctx, v);
                JS_FreeValue(ctx, a);
                return over_reject(ctx, "height");
            }
            h = n < 16 ? 16 : n > 480 ? 480 : n;
        }
        if (constraint_int(ctx, v, "frameRate", &n,
                           &exact)) {
            if (exact && (n > 30 || n < 1)) {
                JS_FreeValue(ctx, v);
                JS_FreeValue(ctx, a);
                return over_reject(ctx, "frameRate");
            }
            fps = n < 1 ? 1 : n > 30 ? 30 : n;
        }
        if (opt_str(ctx, v, "deviceId", s, sizeof s) &&
            s[0] && strcmp(s, "sim-camera-1")) {
            JS_FreeValue(ctx, v);
            JS_FreeValue(ctx, a);
            return over_reject(ctx, "deviceId");
        }
    }
    if (want_a && JS_IsObject(a)) {
        if (opt_str(ctx, a, "deviceId", s, sizeof s) &&
            s[0] && strcmp(s, "sim-mic-1")) {
            JS_FreeValue(ctx, v);
            JS_FreeValue(ctx, a);
            return over_reject(ctx, "deviceId");
        }
    }
    JS_FreeValue(ctx, v);
    JS_FreeValue(ctx, a);
    if (!want_v && !want_a)
        return rc_reject(ctx, "TypeError",
                         "at least one of audio/video");
    /* PERMPOL-S1: policy gate before any prompt */
    if (want_v && !pp_allows("camera"))
        return rc_reject(
            ctx, "NotAllowedError",
            "camera blocked by Permissions Policy");
    if (want_a && !pp_allows("microphone"))
        return rc_reject(
            ctx, "NotAllowedError",
            "microphone blocked by Permissions Policy");
    if (g_rc.pend_stage)
        return rc_reject(ctx, "AbortError",
                         "getUserMedia already pending");
    g_rc.gum_count++;
    /* The guest QuickJS has no Promise.withResolvers;
       pending resolve/reject are captured by the
       executor below (single pending slot, stated). */
    {
        extern JSValue rc_make_pending_promise(
            JSContext * ctx);
        JSValue p = rc_make_pending_promise(ctx);
        g_rc.pend_video = want_v;
        g_rc.pend_audio = want_a;
        g_rc.pend_w = w;
        g_rc.pend_h = h;
        g_rc.pend_fps = fps;
        if (want_v) {
            g_rc.pend_stage = 1;
            record_host_cam_request(g_rc.origin);
        } else {
            g_rc.pend_stage = 2;
            speech_host_mic_request(g_rc.origin);
        }
        gum_advance(ctx);
        return p;
    }
}
/* executor: captures resolve/reject into the pending
   slot (defined here so the C function pointer is
   local to this file) */
static JSValue gum_executor(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    (void)this_val;
    if (argc >= 2) {
        g_rc.pend_res = JS_DupValue(ctx, argv[0]);
        g_rc.pend_rej = JS_DupValue(ctx, argv[1]);
    }
    return JS_UNDEFINED;
}
JSValue rc_make_pending_promise(JSContext *ctx)
{
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue prom = JS_GetPropertyStr(ctx, glob, "Promise");
    JSValue exec = JS_NewCFunction(ctx, gum_executor,
                                   "executor", 2);
    JSValue p = JS_CallConstructor(ctx, prom, 1, &exec);
    JS_FreeValue(ctx, exec);
    JS_FreeValue(ctx, prom);
    JS_FreeValue(ctx, glob);
    return p;
}
static JSValue dev_enumerate(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    JSValue arr;
    int labeled, i;
    static const struct {
        const char *kind, *id, *label;
    } devs[3] = {
        { "videoinput", "sim-camera-1",
          "AlexSim Camera (simulated)" },
        { "audioinput", "sim-mic-1",
          "AlexSim Microphone (simulated)" },
        { "audiooutput", "sim-speaker-1",
          "AlexSim Speaker (simulated)" },
    };
    (void)this_val; (void)argc; (void)argv;
    if (!g_rc.secure)
        return rc_reject(ctx, "NotAllowedError",
                         "secure context required");
    labeled = record_host_cam_perm(g_rc.origin) == 1 ||
              speech_host_mic_perm(g_rc.origin) == 1;
    arr = JS_NewArray(ctx);
    for (i = 0; i < 3; i++) {
        JSValue o = JS_NewObject(ctx);
        set_str(ctx, o, "kind", devs[i].kind);
        set_str(ctx, o, "deviceId", devs[i].id);
        set_str(ctx, o, "groupId", "sim-group-1");
        set_str(ctx, o, "label",
                labeled ? devs[i].label : "");
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i, o);
    }
    rc_marker("enumerate", labeled);
    return rc_resolve(ctx, arr);
}
static JSValue dev_supported_constraints(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv)
{
    JSValue o;
    static const char *names[] = {
        "width", "height", "frameRate", "facingMode",
        "deviceId", "groupId", "sampleRate",
        "channelCount", "echoCancellation",
        "noiseSuppression", "autoGainControl",
        "aspectRatio", "resizeMode", 0
    };
    int i;
    (void)this_val; (void)argc; (void)argv;
    o = JS_NewObject(ctx);
    for (i = 0; names[i]; i++)
        set_bool(ctx, o, names[i], 1);
    return o;
}
static JSValue dev_listen_add(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    (void)this_val;
    return listen_add(ctx, g_rc.dev_listen,
                      &g_rc.dev_nlisten, argc, argv);
}
static JSValue dev_listen_remove(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    (void)this_val;
    return listen_remove(ctx, g_rc.dev_listen,
                         &g_rc.dev_nlisten, argc, argv);
}
/* canvas.captureStream bridge (called from jsrun.c) */
JSValue record_capture_stream(JSContext *ctx, int node,
                              int fps)
{
    int w = 0, h = 0, ns, ti;
    if (dom_canvas_size(node, &w, &h) != 0 || w <= 0 ||
        h <= 0)
        return JS_ThrowTypeError(ctx, "not a sized canvas");
    /* stated cap: scale down to fit 640x480 */
    while (w > 640 || h > 480) {
        w = (w + 1) / 2;
        h = (h + 1) / 2;
    }
    if (fps < 0)
        fps = 10;
    if (fps > 30)
        fps = 30;
    ns = stream_alloc();
    if (ns < 0)
        return JS_ThrowRangeError(ctx, "too many streams");
    ti = make_track(1, 3, node, w, h, fps, "Canvas");
    if (ti < 0)
        return JS_ThrowRangeError(ctx, "too many tracks");
    stream_add_track_idx(ctx, ns, ti, 0);
    rc_marker("capture-stream", fps);
    return stream_obj(ctx, ns);
}

/* ================= WebM muxer ================= */
static int rec_reserve(struct rc_rec *r, int extra)
{
    if (r->len + extra > RC_BUF_CAP)
        return -1;
    if (r->len + extra > r->cap) {
        int nc = r->cap ? r->cap : 65536;
        u8 *nb;
        while (nc < r->len + extra)
            nc *= 2;
        nb = realloc(r->buf, (size_t)nc);
        if (!nb)
            return -1;
        r->buf = nb;
        r->cap = nc;
    }
    return 0;
}
static int mux_bytes(struct rc_rec *r, const u8 *p, int n)
{
    if (rec_reserve(r, n) != 0)
        return -1;
    memcpy(r->buf + r->len, p, (size_t)n);
    r->len += n;
    return 0;
}
static int mux_id(struct rc_rec *r, u32 id)
{
    u8 b[4];
    int n = id > 0xffffff ? 4 : id > 0xffff ? 3
            : id > 0xff     ? 2
                            : 1;
    int i;
    for (i = 0; i < n; i++)
        b[i] = (u8)(id >> (8 * (n - 1 - i)));
    return mux_bytes(r, b, n);
}
/* EBML vint size; len<0 writes unknown size (8 bytes) */
static int mux_size(struct rc_rec *r, long len)
{
    u8 b[8];
    int n, i;
    if (len < 0) {
        b[0] = 0x01;
        for (i = 1; i < 8; i++)
            b[i] = 0xff;
        return mux_bytes(r, b, 8);
    }
    if (len < 0x7f) n = 1;
    else if (len < 0x3fff) n = 2;
    else if (len < 0x1fffff) n = 3;
    else if (len < 0x0fffffff) n = 4;
    else n = 5;
    for (i = 0; i < n; i++)
        b[i] = (u8)(len >> (8 * (n - 1 - i)));
    b[0] |= (u8)(0x80 >> (n - 1));
    return mux_bytes(r, b, n);
}
static int mux_elem_uint(struct rc_rec *r, u32 id, u64 v)
{
    u8 b[8];
    int n = 1, i;
    u64 t = v;
    while (t > 0xff) {
        t >>= 8;
        n++;
    }
    for (i = 0; i < n; i++)
        b[i] = (u8)(v >> (8 * (n - 1 - i)));
    if (mux_id(r, id) || mux_size(r, n))
        return -1;
    return mux_bytes(r, b, n);
}
static int mux_elem_str(struct rc_rec *r, u32 id,
                        const char *s)
{
    int n = (int)strlen(s);
    if (mux_id(r, id) || mux_size(r, n))
        return -1;
    return mux_bytes(r, (const u8 *)s, n);
}
static int mux_elem_bytes(struct rc_rec *r, u32 id,
                          const u8 *p, int n)
{
    if (mux_id(r, id) || mux_size(r, n))
        return -1;
    return mux_bytes(r, p, n);
}
static int mux_elem_f64(struct rc_rec *r, u32 id, double v)
{
    u8 b[8];
    u64 bits;
    int i;
    memcpy(&bits, &v, 8);
    for (i = 0; i < 8; i++)
        b[i] = (u8)(bits >> (8 * (7 - i)));
    if (mux_id(r, id) || mux_size(r, 8))
        return -1;
    return mux_bytes(r, b, 8);
}
/* build a sub-element into a scratch recorder buffer */
static int mux_header(struct rc_rec *r)
{
    /* EBML header */
    static const u8 ebml[] = {
        0x1A, 0x45, 0xDF, 0xA3, 0x9F, 0x42, 0x86, 0x81,
        0x01, 0x42, 0xF7, 0x81, 0x01, 0x42, 0xF2, 0x81,
        0x04, 0x42, 0xF3, 0x81, 0x08, 0x42, 0x82, 0x84,
        'w',  'e',  'b',  'm',  0x42, 0x87, 0x81, 0x02,
        0x42, 0x85, 0x81, 0x02,
    };
    struct rc_rec tmp;
    int rc = 0;
    if (mux_bytes(r, ebml, (int)sizeof ebml))
        return -1;
    /* Segment, unknown size (streaming muxer form) */
    if (mux_id(r, 0x18538067) || mux_size(r, -1))
        return -1;
    /* Info */
    memset(&tmp, 0, sizeof tmp);
    rc |= mux_elem_uint(&tmp, 0x2AD7B1, 1000000);
    rc |= mux_elem_str(&tmp, 0x4D80, "AlexPhoneOS");
    rc |= mux_elem_str(&tmp, 0x5741, "AlexPhoneOS");
    if (!rc)
        rc = mux_id(r, 0x1549A966) ||
             mux_size(r, tmp.len) ||
             mux_bytes(r, tmp.buf, tmp.len);
    free(tmp.buf);
    if (rc)
        return -1;
    /* Tracks */
    memset(&tmp, 0, sizeof tmp);
    if (r->has_video) {
        struct rc_rec te, ve;
        memset(&te, 0, sizeof te);
        memset(&ve, 0, sizeof ve);
        rc |= mux_elem_uint(&te, 0xD7, 1);
        rc |= mux_elem_uint(&te, 0x73C5, 1);
        rc |= mux_elem_uint(&te, 0x83, 1);
        rc |= mux_elem_str(&te, 0x86, "V_VP8");
        rc |= mux_elem_uint(&ve, 0xB0, (u64)r->w);
        rc |= mux_elem_uint(&ve, 0xBA, (u64)r->h);
        rc |= mux_id(&te, 0xE0) || mux_size(&te, ve.len) ||
              mux_bytes(&te, ve.buf, ve.len);
        free(ve.buf);
        rc |= mux_id(&tmp, 0xAE) || mux_size(&tmp, te.len) ||
              mux_bytes(&tmp, te.buf, te.len);
        free(te.buf);
    }
    if (r->has_audio) {
        struct rc_rec te, ae;
        /* OpusHead: version 1, mono, preskip 0,
           48000 Hz, gain 0, mapping family 0 */
        static const u8 opus_head[19] = {
            'O', 'p', 'u', 's', 'H', 'e', 'a', 'd',
            1,   1,   0,   0,   0x80, 0xBB, 0, 0,
            0,   0,   0,
        };
        memset(&te, 0, sizeof te);
        memset(&ae, 0, sizeof ae);
        rc |= mux_elem_uint(&te, 0xD7, 2);
        rc |= mux_elem_uint(&te, 0x73C5, 2);
        rc |= mux_elem_uint(&te, 0x83, 2);
        rc |= mux_elem_str(&te, 0x86, "A_OPUS");
        rc |= mux_elem_bytes(&te, 0x63A2, opus_head, 19);
        rc |= mux_elem_f64(&ae, 0xB5, 48000.0);
        rc |= mux_elem_uint(&ae, 0x9F, 1);
        rc |= mux_id(&te, 0xE1) || mux_size(&te, ae.len) ||
              mux_bytes(&te, ae.buf, ae.len);
        free(ae.buf);
        rc |= mux_id(&tmp, 0xAE) || mux_size(&tmp, te.len) ||
              mux_bytes(&tmp, te.buf, te.len);
        free(te.buf);
    }
    if (!rc)
        rc = mux_id(r, 0x1654AE6B) ||
             mux_size(r, tmp.len) ||
             mux_bytes(r, tmp.buf, tmp.len);
    free(tmp.buf);
    if (rc)
        return -1;
    /* first Cluster, unknown size */
    r->cluster_ms = 0;
    if (mux_id(r, 0x1F43B675) || mux_size(r, -1) ||
        mux_elem_uint(r, 0xE7, 0))
        return -1;
    r->header_done = 1;
    return 0;
}
static int mux_block(struct rc_rec *r, int track, int tms,
                     int key, const u8 *p, int n)
{
    int rel = tms - r->cluster_ms;
    u8 hdr[4];
    if (rel > 30000) {
        /* roll to a new cluster */
        r->cluster_ms = tms;
        rel = 0;
        if (mux_id(r, 0x1F43B675) || mux_size(r, -1) ||
            mux_elem_uint(r, 0xE7, (u64)tms))
            return -1;
    }
    hdr[0] = (u8)(0x80 | track);
    hdr[1] = (u8)(rel >> 8);
    hdr[2] = (u8)rel;
    hdr[3] = key ? 0x80 : 0x00;
    if (mux_id(r, 0xA3) || mux_size(r, n + 4) ||
        mux_bytes(r, hdr, 4))
        return -1;
    return mux_bytes(r, p, n);
}

/* ================= frame sources ================= */
static u8 rc_rgba[640 * 480 * 4];
static u8 rc_row[4096 * 4];
static u8 rc_chunk[256 * 1024];
static void gen_camera_frame(int w, int h, int frame_idx,
                             int enabled, u8 *dst)
{
    int x, y;
    static const u8 bars[7][3] = {
        { 255, 255, 255 }, { 255, 255, 0 },
        { 0, 255, 255 },   { 0, 255, 0 },
        { 255, 0, 255 },   { 255, 0, 0 },
        { 0, 0, 255 },
    };
    int box = (frame_idx * 16) % (w > 64 ? w - 64 : 1);
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            u8 *p = dst + ((size_t)y * w + x) * 4;
            int r, g, b;
            if (!enabled) {
                r = g = b = 0;
            } else if (y >= h - h / 6) {
                int bi = x * 7 / w;
                r = bars[bi][0]; g = bars[bi][1];
                b = bars[bi][2];
            } else if (x >= box && x < box + 64 &&
                       y >= h / 3 && y < h / 3 + 64) {
                r = 255; g = 255; b = 255;
            } else {
                r = x * 255 / w;
                g = y * 255 / h;
                b = 160;
            }
            p[0] = (u8)r; p[1] = (u8)g; p[2] = (u8)b;
            p[3] = 255;
        }
    }
}
static int gen_canvas_frame(struct rc_track *t, int w, int h,
                            u8 *dst)
{
    int cw = 0, ch = 0, x, y;
    if (dom_canvas_size(t->node, &cw, &ch) != 0 ||
        cw <= 0 || ch <= 0 || cw > 4096)
        return -1;
    for (y = 0; y < h; y++) {
        int sy = y * ch / h;
        if (dom_canvas_get_pixels(t->node, 0, sy, cw, 1,
                                  rc_row) != 0)
            return -1;
        for (x = 0; x < w; x++) {
            int sx = x * cw / w;
            u8 *p = dst + ((size_t)y * w + x) * 4;
            if (!t->enabled) {
                p[0] = p[1] = p[2] = 0;
            } else {
                p[0] = rc_row[sx * 4];
                p[1] = rc_row[sx * 4 + 1];
                p[2] = rc_row[sx * 4 + 2];
            }
            p[3] = 255;
        }
    }
    return 0;
}
static void gen_mic_pcm(short *pcm, int frames,
                        long sample0, int enabled)
{
    int i;
    for (i = 0; i < frames; i++) {
        double t = (double)(sample0 + i) / 48000.0;
        double v = enabled
                       ? sin(6.283185307179586 * 440.0 * t) *
                                 0.5 +
                             sin(6.283185307179586 * 880.0 *
                                 t) *
                                 0.15
                       : 0;
        pcm[i] = (short)(v * 24000.0);
    }
}


/* ================= RTC-S3 bridge =================
 * rtc.c pulls local track media and pushes decoded
 * remote media through these.  Track/stream indices
 * are the rc table slots; JSValues are dup'd. */
int record_track_index(JSValue v)
{
    struct rc_ref *r = ref_of(v, cls_track);
    if (!r || r->a < 0 || r->a >= RC_NTRACK ||
        !g_tracks[r->a].used)
        return -1;
    return r->a;
}
int record_stream_index(JSValue v)
{
    struct rc_ref *r = ref_of(v, cls_stream);
    if (!r || r->a < 0 || r->a >= RC_NSTREAM ||
        !g_streams[r->a].used)
        return -1;
    return r->a;
}
JSValue record_track_obj(JSContext *ctx, int idx)
{
    if (idx < 0 || idx >= RC_NTRACK || !g_tracks[idx].used)
        return JS_NULL;
    return track_obj(ctx, idx);
}
JSValue record_stream_obj(JSContext *ctx, int idx)
{
    if (idx < 0 || idx >= RC_NSTREAM ||
        !g_streams[idx].used)
        return JS_NULL;
    return stream_obj(ctx, idx);
}
/* kind/w/h/fps/enabled/ended/source out; 0 ok */
int record_track_info(int idx, int *kind, int *w, int *h,
                      int *fps, int *enabled, int *ended,
                      int *source)
{
    struct rc_track *t;
    if (idx < 0 || idx >= RC_NTRACK || !g_tracks[idx].used)
        return -1;
    t = &g_tracks[idx];
    if (kind) *kind = t->kind;
    if (w) *w = t->w;
    if (h) *h = t->h;
    if (fps) *fps = t->fps;
    if (enabled) *enabled = t->enabled;
    if (ended) *ended = t->ended;
    if (source) *source = t->source;
    return 0;
}
const char *record_track_id(int idx)
{
    if (idx < 0 || idx >= RC_NTRACK || !g_tracks[idx].used)
        return "";
    return g_tracks[idx].id;
}
const char *record_stream_id(int idx)
{
    if (idx < 0 || idx >= RC_NSTREAM ||
        !g_streams[idx].used)
        return "";
    return g_streams[idx].id;
}
/* RGBA frame from a local video track into dst
   (w*h*4).  Remote tracks return their latest frame
   upconverted.  0 ok. */
int record_track_frame_rgba(int idx, int frame_idx,
                            unsigned char *dst, int w,
                            int h)
{
    struct rc_track *t;
    if (idx < 0 || idx >= RC_NTRACK || !g_tracks[idx].used ||
        w <= 0 || h <= 0 || w > 640 || h > 480)
        return -1;
    t = &g_tracks[idx];
    if (t->kind != 1)
        return -1;
    if (t->source == 3) {
        if (gen_canvas_frame(t, w, h, dst) != 0)
            gen_camera_frame(w, h, frame_idx, 0, dst);
        return 0;
    }
    if (t->source == 4) {
        int x, y;
        if (!t->rframe || t->rw <= 0 || t->rh <= 0) {
            gen_camera_frame(w, h, frame_idx, 0, dst);
            return 0;
        }
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                unsigned short px = t->rframe[
                    (y * t->rh / h) * t->rw +
                    (x * t->rw / w)];
                u8 *p = dst + ((size_t)y * w + x) * 4;
                p[0] = (u8)((px >> 8) & 0xf8);
                p[1] = (u8)((px >> 3) & 0xfc);
                p[2] = (u8)((px << 3) & 0xf8);
                p[3] = 255;
            }
        return 0;
    }
    gen_camera_frame(w, h, frame_idx,
                     t->enabled && !t->ended, dst);
    return 0;
}
/* 48 kHz mono PCM from a local audio track. */
int record_track_pcm(int idx, long sample0, short *pcm,
                     int frames)
{
    struct rc_track *t;
    if (idx < 0 || idx >= RC_NTRACK || !g_tracks[idx].used)
        return -1;
    t = &g_tracks[idx];
    if (t->kind != 2)
        return -1;
    gen_mic_pcm(pcm, frames, sample0,
                t->enabled && !t->ended &&
                t->source != 4);
    return 0;
}
/* new remote track + stream; returns track idx,
   stream idx via out (or -1) */
int record_remote_track_new(JSContext *ctx, int kind,
                            const char *label,
                            int *stream_out)
{
    int ti = make_track(kind, 4, -1,
                        kind == 1 ? 320 : 0,
                        kind == 1 ? 240 : 0,
                        kind == 1 ? 10 : 0,
                        label ? label : "remote");
    int si;
    if (stream_out) *stream_out = -1;
    if (ti < 0)
        return -1;
    si = stream_alloc();
    if (si >= 0) {
        stream_add_track_idx(ctx, si, ti, 0);
        if (stream_out) *stream_out = si;
    }
    return ti;
}
void record_remote_frame(int idx,
                         const unsigned short *rgb565,
                         int stride_px, int w, int h)
{
    struct rc_track *t;
    int y;
    if (idx < 0 || idx >= RC_NTRACK || !g_tracks[idx].used)
        return;
    t = &g_tracks[idx];
    if (w <= 0 || h <= 0 || w > 640 || h > 480)
        return;
    if (!t->rframe || t->rw != w || t->rh != h) {
        free(t->rframe);
        t->rframe = malloc((size_t)w * h * 2);
        if (!t->rframe) { t->rw = t->rh = 0; return; }
        t->rw = w; t->rh = h;
    }
    for (y = 0; y < h; y++)
        memcpy(t->rframe + (size_t)y * w,
               rgb565 + (size_t)y * stride_px,
               (size_t)w * 2);
    t->w = w; t->h = h;
    t->rframes++;
}
void record_remote_pcm(int idx, const short *pcm,
                       int frames)
{
    struct rc_track *t;
    int i;
    if (idx < 0 || idx >= RC_NTRACK || !g_tracks[idx].used)
        return;
    t = &g_tracks[idx];
    for (i = 0; i < frames; i++)
        t->rsumsq += (double)pcm[i] * (double)pcm[i];
    t->rsamples += frames;
}
void record_remote_stats(int idx, long *frames,
                         long *samples, double *rms)
{
    struct rc_track *t;
    if (frames) *frames = 0;
    if (samples) *samples = 0;
    if (rms) *rms = 0;
    if (idx < 0 || idx >= RC_NTRACK || !g_tracks[idx].used)
        return;
    t = &g_tracks[idx];
    if (frames) *frames = t->rframes;
    if (samples) *samples = t->rsamples;
    if (rms && t->rsamples > 0)
        *rms = sqrt(t->rsumsq / (double)t->rsamples);
}
void record_track_end(JSContext *ctx, int idx)
{
    int i;
    if (idx < 0 || idx >= RC_NTRACK || !g_tracks[idx].used)
        return;
    g_tracks[idx].ended = 1;
    track_sync(ctx, idx);
    for (i = 0; i < RC_NSTREAM; i++)
        if (g_streams[i].used)
            stream_sync(ctx, i);
}
/* latest remote frame for srcObject display:
   returns borrowed rgb565 (rw*rh) or NULL */
const unsigned short *record_track_frame565(int idx,
                                            int *w, int *h,
                                            long *seq)
{
    struct rc_track *t;
    if (idx < 0 || idx >= RC_NTRACK || !g_tracks[idx].used)
        return 0;
    t = &g_tracks[idx];
    if (!t->rframe)
        return 0;
    if (w) *w = t->rw;
    if (h) *h = t->rh;
    if (seq) *seq = t->rframes;
    return t->rframe;
}
/* first video track idx in stream or -1 */
int record_stream_video_track(int sidx)
{
    struct rc_stream *s;
    int i;
    if (sidx < 0 || sidx >= RC_NSTREAM ||
        !g_streams[sidx].used)
        return -1;
    s = &g_streams[sidx];
    for (i = 0; i < s->ntracks; i++)
        if (g_tracks[s->tracks[i]].kind == 1)
            return s->tracks[i];
    return -1;
}
int record_make_stream(JSContext *ctx, const int *tidx,
                       int n)
{
    int si = stream_alloc(), i;
    if (si < 0)
        return -1;
    for (i = 0; i < n; i++)
        stream_add_track_idx(ctx, si, tidx[i], 0);
    return si;
}

/* ================= MediaRecorder ================= */
static int mime_supported(const char *mime)
{
    /* stated subset: WebM with VP8 and/or Opus only */
    char buf[128];
    const char *p;
    int i;
    if (!mime || !mime[0])
        return 1;
    scopy(buf, mime, sizeof buf);
    for (i = 0; buf[i]; i++)
        if (buf[i] >= 'A' && buf[i] <= 'Z')
            buf[i] = (char)(buf[i] + 32);
    if (!strstr(buf, "webm"))
        return 0;
    p = strstr(buf, "codecs");
    if (!p)
        return 1;
    /* every codec token must be vp8 or opus */
    if (strstr(p, "vp9") || strstr(p, "vp09") ||
        strstr(p, "av1") || strstr(p, "avc") ||
        strstr(p, "h264") || strstr(p, "vorbis") ||
        strstr(p, "aac") || strstr(p, "mp4a"))
        return 0;
    return strstr(p, "vp8") || strstr(p, "opus");
}
static JSValue rec_is_type_supported(JSContext *ctx,
                                     JSValueConst this_val,
                                     int argc,
                                     JSValueConst *argv)
{
    char mime[128] = "";
    (void)this_val;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        scopy(mime, s ? s : "", sizeof mime);
        if (s) JS_FreeCString(ctx, s);
    }
    return JS_NewBool(ctx, mime_supported(mime));
}
#define REC_OR_THROW                                        \
    struct rc_ref *rr = ref_of(this_val, cls_recorder);      \
    if (!rr)                                                \
        return JS_ThrowTypeError(ctx,                       \
                                 "not a MediaRecorder");    \
    struct rc_rec *rec = &g_recs[rr->a];                     \
    int ridx = rr->a
static void rec_sync(JSContext *ctx, int idx)
{
    struct rc_rec *rec = &g_recs[idx];
    if (JS_IsUndefined(rec->obj))
        return;
    set_str(ctx, rec->obj, "state",
            rec->state == 1 ? "recording"
            : rec->state == 2 ? "paused"
                              : "inactive");
    set_str(ctx, rec->obj, "mimeType", rec->mime);
    set_int(ctx, rec->obj, "videoBitsPerSecond",
            rec->vbps);
    set_int(ctx, rec->obj, "audioBitsPerSecond",
            rec->abps);
}
static JSValue rec_obj(JSContext *ctx, int idx)
{
    struct rc_rec *rec = &g_recs[idx];
    JSValue o = rec->obj;
    if (!JS_IsUndefined(o))
        return JS_DupValue(ctx, o);
    o = make_obj(ctx, cls_recorder, idx, 0);
    JS_SetPropertyStr(ctx, o, "stream",
                      stream_obj(ctx, rec->stream));
    JS_SetPropertyStr(ctx, o, "ondataavailable", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onstart", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onstop", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onpause", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onresume", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onerror", JS_NULL);
    rec->obj = JS_DupValue(ctx, o);
    rec_sync(ctx, idx);
    return o;
}
static void rec_fire(JSContext *ctx, int idx,
                     const char *type)
{
    struct rc_rec *rec = &g_recs[idx];
    JSValue ev;
    if (JS_IsUndefined(rec->obj))
        return;
    ev = JS_NewObject(ctx);
    set_str(ctx, ev, "type", type);
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, rec->obj));
    dispatch_ev(ctx, rec->obj, rec->listen, rec->nlisten,
                type, ev);
    JS_FreeValue(ctx, ev);
}
static u64 rec_elapsed_ms(struct rc_rec *rec, u64 now)
{
    u64 e = now - rec->start_ms - rec->paused_accum;
    if (rec->state == 2)
        e -= now - rec->pause_start;
    return e;
}
static void rec_data_available(JSContext *ctx, int idx)
{
    struct rc_rec *rec = &g_recs[idx];
    JSValue ev, blob;
    int n = rec->len - rec->sent;
    if (JS_IsUndefined(rec->obj))
        return;
    blob = js_blob_make_c(
        ctx, rec->buf ? rec->buf + rec->sent : (u8 *)"",
        (size_t)(n > 0 ? n : 0), rec->mime, "", 0);
    rec->sent = rec->len;
    ev = JS_NewObject(ctx);
    set_str(ctx, ev, "type", "dataavailable");
    JS_SetPropertyStr(ctx, ev, "data", blob);
    JS_SetPropertyStr(
        ctx, ev, "timecode",
        JS_NewFloat64(
            ctx, (double)rec_elapsed_ms(
                     rec, js_host_millis())));
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, rec->obj));
    dispatch_ev(ctx, rec->obj, rec->listen, rec->nlisten,
                "dataavailable", ev);
    JS_FreeValue(ctx, ev);
    rc_marker("dataavailable", n);
}
static void rec_encode_due(JSContext *ctx, int idx)
{
    struct rc_rec *rec = &g_recs[idx];
    u64 now = js_host_millis();
    u64 elapsed;
    int guard;
    (void)ctx;
    if (rec->state != 1)
        return;
    elapsed = rec_elapsed_ms(rec, now);
    /* video frames due */
    if (rec->has_video && rec->vtrack >= 0) {
        struct rc_track *t = &g_tracks[rec->vtrack];
        guard = 0;
        while (guard++ < 90) {
            int due_ms, out_len = 0, is_key = 0;
            u8 desc[64];
            int desc_len = 0;
            if (t->ended)
                break;
            if (rec->fps > 0) {
                due_ms = rec->frame_idx * 1000 / rec->fps;
                if ((u64)due_ms > elapsed)
                    break;
            } else {
                if (!t->frame_req && rec->frame_idx > 0)
                    break;
                due_ms = (int)elapsed;
                t->frame_req = 0;
            }
            if (t->source == 3) {
                if (gen_canvas_frame(t, rec->w, rec->h,
                                     rc_rgba) != 0)
                    gen_camera_frame(rec->w, rec->h,
                                     rec->frame_idx, 0,
                                     rc_rgba);
            } else {
                gen_camera_frame(rec->w, rec->h,
                                 rec->frame_idx,
                                 t->enabled, rc_rgba);
            }
            if (enc_video_frame(&rec->venc, rc_rgba,
                                rec->frame_idx == 0, 0,
                                rc_chunk,
                                (int)sizeof rc_chunk,
                                &out_len, &is_key, desc,
                                &desc_len) != 0)
                break;
            if (mux_block(rec, 1, due_ms, is_key, rc_chunk,
                          out_len) != 0) {
                rc_marker("buf-full", rec->len);
                break;
            }
            rec->frame_idx++;
        }
    }
    /* audio packets due (20 ms each) */
    if (rec->has_audio && rec->atrack >= 0) {
        struct rc_track *t = &g_tracks[rec->atrack];
        guard = 0;
        while (guard++ < 300) {
            int due_ms = rec->audio_idx * 20;
            short pcm[960];
            u8 desc[32];
            int out_len = 0, desc_len = 0;
            if (t->ended)
                break;
            if ((u64)due_ms > elapsed)
                break;
            gen_mic_pcm(pcm, 960,
                        (long)rec->audio_idx * 960,
                        t->enabled);
            if (enc_audio_frame(&rec->aenc, pcm, 960,
                                rc_chunk,
                                (int)sizeof rc_chunk,
                                &out_len, desc,
                                &desc_len) != 0)
                break;
            /* opus output lags one frame; the first
               call may emit nothing */
            if (out_len > 0 &&
                mux_block(rec, 2, due_ms >= 20
                                       ? due_ms - 20
                                       : 0,
                          1, rc_chunk, out_len) != 0) {
                rc_marker("buf-full", rec->len);
                break;
            }
            rec->audio_idx++;
        }
    }
    if (rec->timeslice > 0 &&
        elapsed - rec->last_chunk_elapsed >=
            (u64)rec->timeslice) {
        rec->last_chunk_elapsed = elapsed;
        rec_data_available(ctx, idx);
    }
}
static JSValue rec_ctor(JSContext *ctx,
                        JSValueConst new_target, int argc,
                        JSValueConst *argv)
{
    struct rc_ref *sr;
    int i, idx = -1;
    struct rc_rec *rec;
    char mime[96] = "";
    int vbps = 0, abps = 0;
    (void)new_target;
    if (argc < 1 || !(sr = ref_of(argv[0], cls_stream)))
        return JS_ThrowTypeError(
            ctx, "MediaRecorder needs a MediaStream");
    if (argc >= 2 && JS_IsObject(argv[1])) {
        opt_str(ctx, argv[1], "mimeType", mime,
                sizeof mime);
        opt_int(ctx, argv[1], "videoBitsPerSecond",
                &vbps);
        opt_int(ctx, argv[1], "audioBitsPerSecond",
                &abps);
    }
    if (!mime_supported(mime)) {
        JSValue e = rc_dom_error(ctx, "NotSupportedError",
                                 "mimeType not supported");
        return JS_Throw(ctx, e);
    }
    for (i = 0; i < RC_NREC; i++)
        if (!g_recs[i].used) {
            idx = i;
            break;
        }
    if (idx < 0)
        return JS_ThrowRangeError(ctx,
                                  "too many recorders");
    rec = &g_recs[idx];
    memset(rec, 0, sizeof *rec);
    rec->used = 1;
    rec->stream = sr->a;
    rec->obj = JS_UNDEFINED;
    rec->vtrack = -1;
    rec->atrack = -1;
    rec->vbps = vbps;
    rec->abps = abps;
    {
        struct rc_stream *s = &g_streams[sr->a];
        for (i = 0; i < s->ntracks; i++) {
            struct rc_track *t = &g_tracks[s->tracks[i]];
            if (t->kind == 1 && rec->vtrack < 0) {
                rec->vtrack = s->tracks[i];
                rec->has_video = 1;
                rec->w = t->w;
                rec->h = t->h;
                rec->fps = t->fps;
            }
            if (t->kind == 2 && rec->atrack < 0) {
                rec->atrack = s->tracks[i];
                rec->has_audio = 1;
            }
        }
    }
    /* mime: honor audio-only / video-only requests */
    if (mime[0])
        scopy(rec->mime, mime, sizeof rec->mime);
    else if (rec->has_video && rec->has_audio)
        scopy(rec->mime, "video/webm;codecs=vp8,opus",
              sizeof rec->mime);
    else if (rec->has_video)
        scopy(rec->mime, "video/webm;codecs=vp8",
              sizeof rec->mime);
    else
        scopy(rec->mime, "audio/webm;codecs=opus",
              sizeof rec->mime);
    if (strstr(rec->mime, "audio/") == rec->mime)
        rec->has_video = 0;
    return rec_obj(ctx, idx);
}
static JSValue rec_start(JSContext *ctx,
                         JSValueConst this_val, int argc,
                         JSValueConst *argv)
{
    REC_OR_THROW;
    if (rec->state != 0) {
        JSValue e = rc_dom_error(ctx, "InvalidStateError",
                                 "already recording");
        return JS_Throw(ctx, e);
    }
    rec->timeslice = 0;
    if (argc >= 1 && JS_IsNumber(argv[0])) {
        int32_t n = 0;
        JS_ToInt32(ctx, &n, argv[0]);
        rec->timeslice = n > 0 ? (int)n : 0;
    }
    free(rec->buf);
    rec->buf = 0;
    rec->len = rec->cap = rec->sent = 0;
    rec->frame_idx = 0;
    rec->audio_idx = 0;
    rec->header_done = 0;
    if (rec->has_video) {
        if (enc_video_init(&rec->venc, ENC_VP8, rec->w,
                           rec->h,
                           rec->vbps > 0 ? rec->vbps
                                         : 1000000,
                           rec->fps > 0 ? rec->fps : 10) != 0) {
            JSValue e = rc_dom_error(
                ctx, "NotSupportedError",
                "video encoder init failed");
            return JS_Throw(ctx, e);
        }
        rec->venc_on = 1;
    }
    if (rec->has_audio) {
        if (enc_audio_init(&rec->aenc, ENC_OPUS, 48000, 1,
                           rec->abps > 0 ? rec->abps
                                         : 64000) != 0) {
            JSValue e = rc_dom_error(
                ctx, "NotSupportedError",
                "audio encoder init failed");
            return JS_Throw(ctx, e);
        }
        rec->aenc_on = 1;
    }
    if (mux_header(rec) != 0) {
        JSValue e = rc_dom_error(ctx, "AbortError",
                                 "mux header failed");
        return JS_Throw(ctx, e);
    }
    rec->state = 1;
    rec->start_ms = js_host_millis();
    rec->paused_accum = 0;
    rec->last_chunk_elapsed = 0;
    g_rc.rec_count++;
    rec_sync(ctx, ridx);
    rc_marker("rec-start", rec->timeslice);
    rec_fire(ctx, ridx, "start");
    return JS_UNDEFINED;
}
static void rec_teardown_encoders(struct rc_rec *rec)
{
    if (rec->venc_on) {
        enc_video_free(&rec->venc);
        rec->venc_on = 0;
    }
    rec->aenc_on = 0;
}
static JSValue rec_stop(JSContext *ctx,
                        JSValueConst this_val, int argc,
                        JSValueConst *argv)
{
    (void)argc; (void)argv;
    REC_OR_THROW;
    if (rec->state == 0) {
        JSValue e = rc_dom_error(ctx, "InvalidStateError",
                                 "not recording");
        return JS_Throw(ctx, e);
    }
    if (rec->state == 1)
        rec_encode_due(ctx, ridx);
    /* flush the opus tail frame */
    if (rec->has_audio && rec->aenc_on) {
        u8 desc[32];
        int out_len = 0, desc_len = 0;
        if (enc_audio_flush(&rec->aenc, rc_chunk,
                            (int)sizeof rc_chunk, &out_len,
                            desc, &desc_len) == 0 &&
            out_len > 0)
            mux_block(rec, 2,
                      rec->audio_idx > 0
                          ? (rec->audio_idx - 1) * 20
                          : 0,
                      1, rc_chunk, out_len);
    }
    rec->state = 0;
    rec_teardown_encoders(rec);
    rec_sync(ctx, ridx);
    rc_marker("rec-stop", rec->len);
    rec_data_available(ctx, ridx);
    rec_fire(ctx, ridx, "stop");
    return JS_UNDEFINED;
}
static JSValue rec_pause(JSContext *ctx,
                         JSValueConst this_val, int argc,
                         JSValueConst *argv)
{
    (void)argc; (void)argv;
    REC_OR_THROW;
    if (rec->state != 1) {
        JSValue e = rc_dom_error(ctx, "InvalidStateError",
                                 "not recording");
        return JS_Throw(ctx, e);
    }
    rec_encode_due(ctx, ridx);
    rec->state = 2;
    rec->pause_start = js_host_millis();
    rec_sync(ctx, ridx);
    rc_marker("rec-pause", rec->len);
    rec_fire(ctx, ridx, "pause");
    return JS_UNDEFINED;
}
static JSValue rec_resume(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    (void)argc; (void)argv;
    REC_OR_THROW;
    if (rec->state != 2) {
        JSValue e = rc_dom_error(ctx, "InvalidStateError",
                                 "not paused");
        return JS_Throw(ctx, e);
    }
    rec->paused_accum +=
        js_host_millis() - rec->pause_start;
    rec->state = 1;
    rec_sync(ctx, ridx);
    rc_marker("rec-resume", rec->len);
    rec_fire(ctx, ridx, "resume");
    return JS_UNDEFINED;
}
static JSValue rec_request_data(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    (void)argc; (void)argv;
    REC_OR_THROW;
    if (rec->state == 0) {
        JSValue e = rc_dom_error(ctx, "InvalidStateError",
                                 "not recording");
        return JS_Throw(ctx, e);
    }
    if (rec->state == 1)
        rec_encode_due(ctx, ridx);
    rec_data_available(ctx, ridx);
    return JS_UNDEFINED;
}
static JSValue rec_listen_add(JSContext *ctx,
                              JSValueConst this_val,
                              int argc,
                              JSValueConst *argv)
{
    REC_OR_THROW;
    return listen_add(ctx, rec->listen, &rec->nlisten,
                      argc, argv);
}
static JSValue rec_listen_remove(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    REC_OR_THROW;
    return listen_remove(ctx, rec->listen, &rec->nlisten,
                         argc, argv);
}

/* ================= install / tick ================= */
static const JSCFunctionListEntry track_funcs[] = {
    JS_CFUNC_DEF("stop", 0, track_stop),
    JS_CFUNC_DEF("clone", 0, track_clone),
    JS_CFUNC_DEF("getSettings", 0, track_settings),
    JS_CFUNC_DEF("getCapabilities", 0,
                 track_capabilities),
    JS_CFUNC_DEF("getConstraints", 0, track_constraints),
    JS_CFUNC_DEF("applyConstraints", 1, track_apply),
    JS_CFUNC_DEF("requestFrame", 0, track_request_frame),
    JS_CGETSET_DEF("enabled", track_enabled_get,
                   track_enabled_set),
    JS_CFUNC_DEF("addEventListener", 2, track_listen_add),
    JS_CFUNC_DEF("removeEventListener", 2,
                 track_listen_remove),
};
static const JSCFunctionListEntry stream_funcs[] = {
    JS_CFUNC_MAGIC_DEF("getTracks", 0, stream_tracks, 0),
    JS_CFUNC_MAGIC_DEF("getVideoTracks", 0, stream_tracks,
                       1),
    JS_CFUNC_MAGIC_DEF("getAudioTracks", 0, stream_tracks,
                       2),
    JS_CFUNC_DEF("getTrackById", 1, stream_get_track_by_id),
    JS_CFUNC_DEF("addTrack", 1, stream_add_track),
    JS_CFUNC_DEF("removeTrack", 1, stream_remove_track),
    JS_CFUNC_DEF("clone", 0, stream_clone),
    JS_CFUNC_DEF("addEventListener", 2, stream_listen_add),
    JS_CFUNC_DEF("removeEventListener", 2,
                 stream_listen_remove),
};
static const JSCFunctionListEntry devices_funcs[] = {
    JS_CFUNC_DEF("getUserMedia", 1, dev_get_user_media),
    JS_CFUNC_DEF("enumerateDevices", 0, dev_enumerate),
    JS_CFUNC_DEF("getSupportedConstraints", 0,
                 dev_supported_constraints),
    JS_CFUNC_DEF("addEventListener", 2, dev_listen_add),
    JS_CFUNC_DEF("removeEventListener", 2,
                 dev_listen_remove),
};
static const JSCFunctionListEntry recorder_funcs[] = {
    JS_CFUNC_DEF("start", 0, rec_start),
    JS_CFUNC_DEF("stop", 0, rec_stop),
    JS_CFUNC_DEF("pause", 0, rec_pause),
    JS_CFUNC_DEF("resume", 0, rec_resume),
    JS_CFUNC_DEF("requestData", 0, rec_request_data),
    JS_CFUNC_DEF("addEventListener", 2, rec_listen_add),
    JS_CFUNC_DEF("removeEventListener", 2,
                 rec_listen_remove),
};
static void install_ctor(JSContext *ctx, JSValue glob,
                         const char *name, JSClassID cid,
                         JSCFunction *ctor, int nargs,
                         const JSCFunctionListEntry *funcs,
                         int nfuncs)
{
    JSValue proto, c;
    JS_NewClassID(&cid);
    {
        JSClassDef def;
        memset(&def, 0, sizeof def);
        def.class_name = name;
        def.finalizer = rc_finalizer;
        JS_NewClass(JS_GetRuntime(ctx), cid, &def);
    }
    proto = JS_NewObject(ctx);
    if (funcs)
        JS_SetPropertyFunctionList(ctx, proto, funcs,
                                   nfuncs);
    JS_SetClassProto(ctx, cid, proto);
    c = JS_NewCFunction2(ctx, ctor, name, nargs,
                         JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, c, "prototype",
                      JS_DupValue(ctx, proto));
    JS_SetPropertyStr(ctx, proto, "constructor",
                      JS_DupValue(ctx, c));
    JS_SetPropertyStr(ctx, glob, name, c);
    /* remember the assigned id back through the
       caller's static via a second registration is
       unnecessary: JS_NewClassID writes through the
       pointer we passed by value copy - so callers
       must pre-assign.  See record_install. */
    (void)cid;
}
void record_install(JSContext *ctx, JSRuntime *rt,
                    JSValue glob, JSValue nav,
                    const char *url)
{
    JSValue devices, proto, ctor;
    (void)rt;
    memset(&g_all, 0, sizeof g_all);
    g_rc.ctx = ctx;
    g_rc.secure = url_secure(url);
    origin_of(url ? url : "", g_rc.origin,
              sizeof g_rc.origin);
    g_rc.devices_obj = JS_UNDEFINED;
    g_rc.pend_res = JS_UNDEFINED;
    g_rc.pend_rej = JS_UNDEFINED;
    /* class ids: assign statics first (install_ctor
       registers under the same id) */
    JS_NewClassID(&cls_devices);
    JS_NewClassID(&cls_stream);
    JS_NewClassID(&cls_track);
    JS_NewClassID(&cls_recorder);
    install_ctor(ctx, glob, "MediaStream", cls_stream,
                 stream_ctor, 1, stream_funcs,
                 (int)(sizeof stream_funcs /
                       sizeof stream_funcs[0]));
    install_ctor(ctx, glob, "MediaStreamTrack", cls_track,
                 illegal_ctor, 0, track_funcs,
                 (int)(sizeof track_funcs /
                       sizeof track_funcs[0]));
    install_ctor(ctx, glob, "MediaRecorder", cls_recorder,
                 rec_ctor, 1, recorder_funcs,
                 (int)(sizeof recorder_funcs /
                       sizeof recorder_funcs[0]));
    /* isTypeSupported is a static on MediaRecorder */
    ctor = JS_GetPropertyStr(ctx, glob, "MediaRecorder");
    JS_SetPropertyStr(
        ctx, ctor, "isTypeSupported",
        JS_NewCFunction(ctx, rec_is_type_supported,
                        "isTypeSupported", 1));
    JS_FreeValue(ctx, ctor);
    /* navigator.mediaDevices */
    {
        JSClassDef def;
        memset(&def, 0, sizeof def);
        def.class_name = "MediaDevices";
        def.finalizer = rc_finalizer;
        JS_NewClass(JS_GetRuntime(ctx), cls_devices, &def);
    }
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, devices_funcs,
        (int)(sizeof devices_funcs /
              sizeof devices_funcs[0]));
    JS_SetClassProto(ctx, cls_devices, proto);
    devices = make_obj(ctx, cls_devices, 0, 0);
    JS_SetPropertyStr(ctx, devices, "ondevicechange",
                      JS_NULL);
    g_rc.devices_obj = JS_DupValue(ctx, devices);
    JS_SetPropertyStr(ctx, nav, "mediaDevices", devices);
    rc_marker("install", g_rc.secure);
}
void record_tick(void)
{
    int i, was_pend;
    if (!g_rc.ctx)
        return;
    was_pend = g_rc.pend_stage;
    if (g_rc.pend_stage)
        gum_advance(g_rc.ctx);
    if (was_pend && !g_rc.pend_stage)
        /* promise settled outside a JS burst: pump
           the microtask queue (cred.c precedent) */
        js_burst_call(rc_noop_burst, 0);
    for (i = 0; i < RC_NREC; i++)
        if (g_recs[i].used && g_recs[i].state == 1)
            rec_encode_due(g_rc.ctx, i);
}
void record_end_page(void)
{
    int i;
    for (i = 0; i < RC_NTRACK; i++) {
        free(g_tracks[i].rframe);
        g_tracks[i].rframe = 0;
    }
    for (i = 0; i < RC_NREC; i++) {
        if (!g_recs[i].used)
            continue;
        rec_teardown_encoders(&g_recs[i]);
        free(g_recs[i].buf);
        g_recs[i].buf = 0;
    }
    memset(&g_all, 0, sizeof g_all);
}
void *record_live_table(int *size)
{
    *size = (int)sizeof g_all;
    return &g_all;
}
