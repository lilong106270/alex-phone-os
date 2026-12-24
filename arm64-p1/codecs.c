/* codecs.c - CODECS-S1: WebCodecs subset.
 *
 * Compiled in the BUILD_UI float group (QuickJS cluster).
 * Video decoding reuses the <video> cores through the
 * ui.c bridge (codecs.h): a VideoDecoder borrows one of
 * the two video slots' decoder instances (the cores are
 * 2-23 MiB of BSS each; the JS arena is 16 MiB), so at
 * most 2 VideoDecoders run at once and a slot held by a
 * live <video> is unavailable - stated caps, surfaced as
 * NotSupportedError, never faked.
 *
 * Scope (stated):
 *   - VideoDecoder: vp8, vp09, av01, avc1/avc3 (Annex B
 *     when no description, avcC length-prefixed with
 *     description), hev1/hvc1 (same).  Coded size cap
 *     640x480 (the cores' cap).  Output VideoFrame is
 *     RGBA8888 expanded from the cores' RGB565 (BT.601
 *     limited conversion inside the cores).
 *   - AudioDecoder: opus, mp4a.40.2/5/29 (AAC-LC/HE),
 *     vorbis (description = Xiph-laced headers, the
 *     WebM CodecPrivate form).  Output AudioData is
 *     mono s16 (mediadec downmix - stated; config
 *     numberOfChannels is accepted and reported back
 *     in isConfigSupported, decoded data is 1 channel).
 *     mp3/flac/ulaw/alaw/pcm: isConfigSupported false
 *     (file decoders exist for <audio>, no packet API).
 *   - ImageDecoder: image/png (APNG), image/jpeg,
 *     image/gif, image/webp (animated), eager decode,
 *     frames as VideoFrame.
 *   - VideoFrame/AudioData/EncodedVideoChunk/
 *     EncodedAudioChunk with copyTo/clone/close;
 *     VideoFrame from buffer (RGBA/BGRA/RGBX/BGRX/
 *     I420/NV12), from <canvas>, from another frame;
 *     drawImage(VideoFrame) in jsrun.c (nearest
 *     neighbour; transform/clip/alpha/composite not
 *     applied - stated).
 *   - VideoEncoder/AudioEncoder (ENCODER-S1): vp8 and
 *     avc1/avc3 intra-only video, opus CELT-only mono
 *     48 kHz and AAC-LC audio; see the encoder section
 *     below for the stated scope.  Unsupported configs
 *     answer isConfigSupported false and configure()
 *     fails via the error callback.  Not faked.
 *   - Decoding is synchronous on the UI thread:
 *     decode() runs the core immediately, output/error
 *     callbacks fire before decode() returns,
 *     decodeQueueSize is always 0, flush() drains the
 *     reorder buffer and returns a resolved promise.
 *     Stated deviation from the async spec model.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "quickjs.h"
#include "codecs.h"
#include "mediadec.h"
#include "encoder.h"

extern void *malloc(size_t);
extern void *calloc(size_t, size_t);
extern void free(void *);
extern void js_host_marker(const char *text);
/* jsrun.c / ui.c services */
extern int js_element_node(JSContext *ctx, JSValueConst v);
extern int dom_canvas_size(int node, int *w, int *h);
extern int dom_canvas_get_pixels(int node, int x, int y,
                                 int w, int h,
                                 unsigned char *out);

#define CD_MAX_DECODERS 8
#define CD_MAX_W 640
#define CD_MAX_H 480
#define CD_IMG_MAX_PX (1024 * 1024) /* total px budget */
#define CD_IMG_MAX_FRAMES 32

static JSClassID g_cd_frame_id, g_cd_adata_id,
    g_cd_vchunk_id, g_cd_achunk_id, g_cd_vdec_id,
    g_cd_adec_id, g_cd_imgdec_id, g_cd_venc_id,
    g_cd_aenc_id;

static JSValue cd_throw_dom(JSContext *ctx, const char *name,
                            const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return JS_Throw(ctx, e);
}
static JSValue cd_dom_error(JSContext *ctx, const char *name,
                            const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return e;
}
static JSValue cd_promise_value(JSContext *ctx, JSValue val,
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
    return r;
}
static void cd_scopy(char *dst, const char *src, int cap)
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
/* property helpers: return 1 when present */
static int cd_prop_str(JSContext *ctx, JSValueConst o,
                       const char *name, char *buf, int cap)
{
    JSValue v = JS_GetPropertyStr(ctx, o, name);
    const char *s;
    if (JS_IsUndefined(v) || JS_IsNull(v) ||
        JS_IsException(v)) {
        JS_FreeValue(ctx, v);
        return 0;
    }
    s = JS_ToCString(ctx, v);
    if (!s) {
        JSValue e = JS_GetException(ctx);
        JS_FreeValue(ctx, e);
        JS_FreeValue(ctx, v);
        return 0;
    }
    cd_scopy(buf, s, cap);
    JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, v);
    return 1;
}
static int cd_prop_num(JSContext *ctx, JSValueConst o,
                       const char *name, double *out)
{
    JSValue v = JS_GetPropertyStr(ctx, o, name);
    int ok;
    if (JS_IsUndefined(v) || JS_IsNull(v) ||
        JS_IsException(v)) {
        JS_FreeValue(ctx, v);
        return 0;
    }
    ok = JS_ToFloat64(ctx, out, v) == 0;
    JS_FreeValue(ctx, v);
    return ok;
}
static int cd_prop_int(JSContext *ctx, JSValueConst o,
                       const char *name, int *out)
{
    double d;
    if (!cd_prop_num(ctx, o, name, &d))
        return 0;
    *out = (int)d;
    return 1;
}
/* BufferSource -> borrowed pointer (valid while the JS
   value lives).  Returns length or -1. */
static int cd_buffer_ptr(JSContext *ctx, JSValueConst v,
                         const unsigned char **ptr)
{
    size_t blen;
    uint8_t *p = JS_GetArrayBuffer(ctx, &blen, v);
    if (p) {
        *ptr = p;
        return (int)blen;
    }
    {
        JSValue e = JS_GetException(ctx);
        JS_FreeValue(ctx, e);
    }
    {
        size_t off, len, bpe, alen;
        JSValue buf = JS_GetTypedArrayBuffer(ctx, v, &off,
                                             &len, &bpe);
        if (JS_IsException(buf)) {
            JSValue e = JS_GetException(ctx);
            JS_FreeValue(ctx, e);
            return -1;
        }
        p = JS_GetArrayBuffer(ctx, &alen, buf);
        JS_FreeValue(ctx, buf);
        if (!p) {
            JSValue e = JS_GetException(ctx);
            JS_FreeValue(ctx, e);
            return -1;
        }
        *ptr = p + off;
        return (int)len;
    }
}
static int cd_buffer_copy(JSContext *ctx, JSValueConst v,
                          unsigned char **out, int *len)
{
    const unsigned char *p;
    int n = cd_buffer_ptr(ctx, v, &p);
    if (n < 0)
        return -1;
    *out = malloc(n > 0 ? n : 1);
    if (!*out)
        return -1;
    memcpy(*out, p, n);
    *len = n;
    return 0;
}

/* ---------- VideoFrame ---------- */
struct cd_frame {
    unsigned char *rgba; /* w*h*4 */
    int w, h;
    int disp_w, disp_h;
    double ts_us, dur_us; /* dur < 0 = null */
    int closed;
};
static void cd_frame_finalizer(JSRuntime *rt, JSValue v)
{
    struct cd_frame *f = JS_GetOpaque(v, g_cd_frame_id);
    (void)rt;
    if (f) {
        free(f->rgba);
        free(f);
    }
}
static JSValue cd_frame_wrap(JSContext *ctx,
                             struct cd_frame *f)
{
    JSValue o = JS_NewObjectClass(ctx, g_cd_frame_id);
    JS_SetOpaque(o, f);
    return o;
}
static struct cd_frame *cd_frame_new(int w, int h)
{
    struct cd_frame *f = calloc(1, sizeof *f);
    if (!f)
        return 0;
    f->rgba = malloc((size_t)w * h * 4);
    if (!f->rgba) {
        free(f);
        return 0;
    }
    f->w = f->disp_w = w;
    f->h = f->disp_h = h;
    f->dur_us = -1;
    return f;
}
int codecs_frame_pixels(JSContext *ctx, JSValueConst v,
                        int *w, int *h,
                        const unsigned char **rgba)
{
    struct cd_frame *f = JS_GetOpaque(v, g_cd_frame_id);
    if (!f || f->closed || !f->rgba)
        return -1;
    *w = f->w;
    *h = f->h;
    *rgba = f->rgba;
    return 0;
}
static struct cd_frame *cd_frame_of(JSContext *ctx,
                                    JSValueConst t)
{
    struct cd_frame *f = JS_GetOpaque(t, g_cd_frame_id);
    (void)ctx;
    return f;
}
#define CD_FRAME_GETTER(field, is_int)                          \
    static JSValue cd_frame_get_##field(                        \
        JSContext *ctx, JSValueConst t)                         \
    {                                                           \
        struct cd_frame *f = cd_frame_of(ctx, t);               \
                                         \
        if (!f)                                                 \
            return JS_UNDEFINED;                                \
        return is_int ? JS_NewInt32(ctx, f->field)              \
                      : JS_NewFloat64(ctx, f->field);           \
    }
CD_FRAME_GETTER(w, 1)
CD_FRAME_GETTER(h, 1)
CD_FRAME_GETTER(disp_w, 1)
CD_FRAME_GETTER(disp_h, 1)
static JSValue cd_frame_get_format(JSContext *ctx,
                                   JSValueConst t)
{
    struct cd_frame *f = cd_frame_of(ctx, t);
    
    if (!f || f->closed)
        return JS_NULL;
    return JS_NewString(ctx, "RGBA");
}
static JSValue cd_frame_get_ts(JSContext *ctx, JSValueConst t)
{
    struct cd_frame *f = cd_frame_of(ctx, t);
    
    if (!f)
        return JS_UNDEFINED;
    return JS_NewFloat64(ctx, f->ts_us);
}
static JSValue cd_frame_get_dur(JSContext *ctx,
                                JSValueConst t)
{
    struct cd_frame *f = cd_frame_of(ctx, t);
    
    if (!f || f->dur_us < 0)
        return JS_NULL;
    return JS_NewFloat64(ctx, f->dur_us);
}
static JSValue cd_frame_get_rect(JSContext *ctx,
                                 JSValueConst t)
{
    struct cd_frame *f = cd_frame_of(ctx, t);
    JSValue o;
    
    if (!f)
        return JS_NULL;
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "x", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, o, "y", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, o, "width",
                      JS_NewInt32(ctx, f->w));
    JS_SetPropertyStr(ctx, o, "height",
                      JS_NewInt32(ctx, f->h));
    return o;
}
static JSValue cd_frame_get_colorspace(JSContext *ctx,
                                       JSValueConst t)
{
    JSValue o;
    (void)t; 
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "primaries",
                      JS_NewString(ctx, "bt709"));
    JS_SetPropertyStr(ctx, o, "transfer",
                      JS_NewString(ctx, "iec61966-2-1"));
    JS_SetPropertyStr(ctx, o, "matrix",
                      JS_NewString(ctx, "rgb"));
    JS_SetPropertyStr(ctx, o, "fullRange",
                      JS_NewBool(ctx, 1));
    return o;
}
static int cd_frame_format_size(const char *fmt, int w, int h)
{
    if (!strcmp(fmt, "RGBA") || !strcmp(fmt, "BGRA") ||
        !strcmp(fmt, "RGBX") || !strcmp(fmt, "BGRX"))
        return w * h * 4;
    if (!strcmp(fmt, "I420") || !strcmp(fmt, "NV12"))
        return w * h + ((w + 1) / 2) * ((h + 1) / 2) * 2;
    if (!strcmp(fmt, "I422"))
        return w * h + ((w + 1) / 2) * h * 2;
    if (!strcmp(fmt, "I444"))
        return w * h * 3;
    return -1;
}
static JSValue cd_frame_alloc_size(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    struct cd_frame *f = cd_frame_of(ctx, t);
    char fmt[16] = "RGBA";
    int n;
    if (!f || f->closed)
        return cd_throw_dom(ctx, "InvalidStateError",
                            "frame is closed");
    if (argc >= 1 && JS_IsObject(argv[0]))
        cd_prop_str(ctx, argv[0], "format", fmt,
                    (int)sizeof fmt);
    n = cd_frame_format_size(fmt, f->w, f->h);
    if (n < 0)
        return cd_throw_dom(ctx, "NotSupportedError",
                            "unsupported copy format");
    return JS_NewInt32(ctx, n);
}
static JSValue cd_frame_copy_to(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    struct cd_frame *f = cd_frame_of(ctx, t);
    char fmt[16] = "RGBA";
    const unsigned char *dstp;
    unsigned char *dst;
    int dstlen, need, i, x, y;
    JSValue layouts, lay;
    if (!f || f->closed)
        return cd_promise_value(
            ctx,
            cd_dom_error(ctx, "InvalidStateError",
                         "frame is closed"),
            1);
    if (argc < 1 ||
        cd_buffer_ptr(ctx, argv[0], &dstp) < 0)
        return JS_ThrowTypeError(ctx,
                                 "copyTo needs a buffer");
    dst = (unsigned char *)dstp;
    dstlen = cd_buffer_ptr(ctx, argv[0], &dstp);
    if (argc >= 2 && JS_IsObject(argv[1]))
        cd_prop_str(ctx, argv[1], "format", fmt,
                    (int)sizeof fmt);
    need = cd_frame_format_size(fmt, f->w, f->h);
    if (need < 0)
        return cd_promise_value(
            ctx,
            cd_dom_error(ctx, "NotSupportedError",
                         "unsupported copy format"),
            1);
    if (dstlen < need)
        return cd_promise_value(
            ctx,
            cd_dom_error(ctx, "RangeError",
                         "destination too small"),
            1);
    if (!strcmp(fmt, "RGBA") || !strcmp(fmt, "RGBX")) {
        memcpy(dst, f->rgba, (size_t)f->w * f->h * 4);
    } else if (!strcmp(fmt, "BGRA") ||
               !strcmp(fmt, "BGRX")) {
        for (i = 0; i < f->w * f->h; i++) {
            dst[i * 4 + 0] = f->rgba[i * 4 + 2];
            dst[i * 4 + 1] = f->rgba[i * 4 + 1];
            dst[i * 4 + 2] = f->rgba[i * 4 + 0];
            dst[i * 4 + 3] = f->rgba[i * 4 + 3];
        }
    } else {
        /* planar YUV from RGBA, BT.601 limited */
        int cw = (f->w + 1) / 2;
        int ch = !strcmp(fmt, "I444") ? f->h
                 : !strcmp(fmt, "I422") ? f->h
                                        : (f->h + 1) / 2;
        unsigned char *yp = dst;
        unsigned char *up = dst + f->w * f->h;
        unsigned char *vp = up + cw * ch;
        if (!strcmp(fmt, "I444"))
            cw = f->w;
        for (y = 0; y < f->h; y++)
            for (x = 0; x < f->w; x++) {
                const unsigned char *p =
                    f->rgba + (y * f->w + x) * 4;
                int r = p[0], g = p[1], b = p[2];
                yp[y * f->w + x] = (unsigned char)(
                    16 + ((66 * r + 129 * g + 25 * b +
                           128) >> 8));
            }
        for (y = 0; y < ch; y++)
            for (x = 0; x < cw; x++) {
                int sx = !strcmp(fmt, "I444") ? x : x * 2;
                int sy = ch == f->h ? y : y * 2;
                const unsigned char *p;
                int r, g, b, u, v;
                if (sx >= f->w) sx = f->w - 1;
                if (sy >= f->h) sy = f->h - 1;
                p = f->rgba + (sy * f->w + sx) * 4;
                r = p[0]; g = p[1]; b = p[2];
                u = 128 + ((-38 * r - 74 * g + 112 * b +
                            128) >> 8);
                v = 128 + ((112 * r - 94 * g - 18 * b +
                            128) >> 8);
                if (u < 0) u = 0;
                if (u > 255) u = 255;
                if (v < 0) v = 0;
                if (v > 255) v = 255;
                if (!strcmp(fmt, "NV12")) {
                    up[(y * cw + x) * 2] =
                        (unsigned char)u;
                    up[(y * cw + x) * 2 + 1] =
                        (unsigned char)v;
                } else {
                    up[y * cw + x] = (unsigned char)u;
                    vp[y * cw + x] = (unsigned char)v;
                }
            }
    }
    layouts = JS_NewArray(ctx);
    lay = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, lay, "offset",
                      JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, lay, "stride",
                      JS_NewInt32(ctx, f->w * 4));
    JS_SetPropertyUint32(ctx, layouts, 0, lay);
    return cd_promise_value(ctx, layouts, 0);
}
static JSValue cd_frame_clone(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    struct cd_frame *f = cd_frame_of(ctx, t), *n;
    
    if (!f || f->closed)
        return cd_throw_dom(ctx, "InvalidStateError",
                            "frame is closed");
    n = cd_frame_new(f->w, f->h);
    if (!n)
        return JS_ThrowOutOfMemory(ctx);
    memcpy(n->rgba, f->rgba, (size_t)f->w * f->h * 4);
    n->disp_w = f->disp_w;
    n->disp_h = f->disp_h;
    n->ts_us = f->ts_us;
    n->dur_us = f->dur_us;
    return cd_frame_wrap(ctx, n);
}
static JSValue cd_frame_close(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    struct cd_frame *f = cd_frame_of(ctx, t);
    
    if (f && !f->closed) {
        f->closed = 1;
        free(f->rgba);
        f->rgba = 0;
    }
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry cd_frame_proto[] = {
    JS_CGETSET_DEF("format", cd_frame_get_format, 0),
    JS_CGETSET_DEF("codedWidth", cd_frame_get_w, 0),
    JS_CGETSET_DEF("codedHeight", cd_frame_get_h, 0),
    JS_CGETSET_DEF("displayWidth", cd_frame_get_disp_w, 0),
    JS_CGETSET_DEF("displayHeight", cd_frame_get_disp_h, 0),
    JS_CGETSET_DEF("timestamp", cd_frame_get_ts, 0),
    JS_CGETSET_DEF("duration", cd_frame_get_dur, 0),
    JS_CGETSET_DEF("visibleRect", cd_frame_get_rect, 0),
    JS_CGETSET_DEF("codedRect", cd_frame_get_rect, 0),
    JS_CGETSET_DEF("colorSpace", cd_frame_get_colorspace, 0),
    JS_CFUNC_DEF("allocationSize", 1, cd_frame_alloc_size),
    JS_CFUNC_DEF("copyTo", 2, cd_frame_copy_to),
    JS_CFUNC_DEF("clone", 0, cd_frame_clone),
    JS_CFUNC_DEF("close", 0, cd_frame_close),
};
static JSValue cd_frame_ctor(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct cd_frame *src, *f;
    (void)t;
    if (argc < 1)
        return JS_ThrowTypeError(ctx,
                                 "VideoFrame needs a source");
    src = JS_GetOpaque(argv[0], g_cd_frame_id);
    if (src) {
        JSValue r = cd_frame_clone(ctx, argv[0], 0, 0);
        if (!JS_IsException(r) && argc >= 2 &&
            JS_IsObject(argv[1])) {
            struct cd_frame *n =
                JS_GetOpaque(r, g_cd_frame_id);
            double d;
            if (cd_prop_num(ctx, argv[1], "timestamp", &d))
                n->ts_us = d;
            if (cd_prop_num(ctx, argv[1], "duration", &d))
                n->dur_us = d;
        }
        return r;
    }
    {
        int node = js_element_node(ctx, argv[0]);
        if (node >= 0) {
            int w = 0, h = 0;
            double d;
            if (dom_canvas_size(node, &w, &h) != 0 ||
                w <= 0 || h <= 0)
                return cd_throw_dom(
                    ctx, "InvalidStateError",
                    "source is not a sized canvas");
            f = cd_frame_new(w, h);
            if (!f)
                return JS_ThrowOutOfMemory(ctx);
            if (dom_canvas_get_pixels(node, 0, 0, w, h,
                                      f->rgba) != 0) {
                free(f->rgba);
                free(f);
                return cd_throw_dom(
                    ctx, "InvalidStateError",
                    "canvas has no pixels");
            }
            if (argc >= 2 && JS_IsObject(argv[1])) {
                if (cd_prop_num(ctx, argv[1], "timestamp",
                                &d))
                    f->ts_us = d;
                if (cd_prop_num(ctx, argv[1], "duration",
                                &d))
                    f->dur_us = d;
            }
            return cd_frame_wrap(ctx, f);
        }
    }
    /* buffer + init */
    {
        const unsigned char *p;
        int n = cd_buffer_ptr(ctx, argv[0], &p);
        char fmt[16] = "";
        int w = 0, h = 0, need, i, x, y;
        double d;
        if (n < 0 || argc < 2 || !JS_IsObject(argv[1]))
            return JS_ThrowTypeError(
                ctx, "VideoFrame(buffer, init) expected");
        cd_prop_str(ctx, argv[1], "format", fmt,
                    (int)sizeof fmt);
        cd_prop_int(ctx, argv[1], "codedWidth", &w);
        cd_prop_int(ctx, argv[1], "codedHeight", &h);
        if (w <= 0 || h <= 0 || w > 4096 || h > 4096)
            return JS_ThrowTypeError(ctx,
                                     "bad coded size");
        need = cd_frame_format_size(fmt, w, h);
        if (need < 0)
            return cd_throw_dom(ctx, "NotSupportedError",
                                "unsupported format");
        if (n < need)
            return JS_ThrowTypeError(ctx,
                                     "buffer too small");
        f = cd_frame_new(w, h);
        if (!f)
            return JS_ThrowOutOfMemory(ctx);
        if (!strcmp(fmt, "RGBA") || !strcmp(fmt, "RGBX")) {
            memcpy(f->rgba, p, (size_t)w * h * 4);
            if (!strcmp(fmt, "RGBX"))
                for (i = 0; i < w * h; i++)
                    f->rgba[i * 4 + 3] = 255;
        } else if (!strcmp(fmt, "BGRA") ||
                   !strcmp(fmt, "BGRX")) {
            for (i = 0; i < w * h; i++) {
                f->rgba[i * 4 + 0] = p[i * 4 + 2];
                f->rgba[i * 4 + 1] = p[i * 4 + 1];
                f->rgba[i * 4 + 2] = p[i * 4 + 0];
                f->rgba[i * 4 + 3] =
                    fmt[3] == 'X' ? 255 : p[i * 4 + 3];
            }
        } else {
            int cw = (w + 1) / 2;
            int ch = !strcmp(fmt, "I420") ||
                             !strcmp(fmt, "NV12")
                         ? (h + 1) / 2
                         : h;
            const unsigned char *yp = p;
            const unsigned char *up = p + w * h;
            const unsigned char *vp = up + cw * ch;
            if (!strcmp(fmt, "I444"))
                cw = w;
            for (y = 0; y < h; y++)
                for (x = 0; x < w; x++) {
                    int cx = !strcmp(fmt, "I444")
                                 ? x
                                 : x / 2;
                    int cy = ch == h ? y : y / 2;
                    int yy = yp[y * w + x] - 16;
                    int u, v, r, g, b;
                    unsigned char *o =
                        f->rgba + (y * w + x) * 4;
                    if (!strcmp(fmt, "NV12")) {
                        u = up[(cy * cw + cx) * 2] - 128;
                        v = up[(cy * cw + cx) * 2 + 1] -
                            128;
                    } else {
                        u = up[cy * cw + cx] - 128;
                        v = vp[cy * cw + cx] - 128;
                    }
                    r = (298 * yy + 409 * v + 128) >> 8;
                    g = (298 * yy - 100 * u - 208 * v +
                         128) >> 8;
                    b = (298 * yy + 516 * u + 128) >> 8;
                    o[0] = (unsigned char)(r < 0 ? 0
                                           : r > 255 ? 255
                                                     : r);
                    o[1] = (unsigned char)(g < 0 ? 0
                                           : g > 255 ? 255
                                                     : g);
                    o[2] = (unsigned char)(b < 0 ? 0
                                           : b > 255 ? 255
                                                     : b);
                    o[3] = 255;
                }
        }
        if (cd_prop_num(ctx, argv[1], "timestamp", &d))
            f->ts_us = d;
        if (cd_prop_num(ctx, argv[1], "duration", &d))
            f->dur_us = d;
        cd_prop_int(ctx, argv[1], "displayWidth",
                    &f->disp_w);
        cd_prop_int(ctx, argv[1], "displayHeight",
                    &f->disp_h);
        return cd_frame_wrap(ctx, f);
    }
}

/* ---------- AudioData ---------- */
struct cd_adata {
    short *pcm; /* interleaved s16 */
    int frames, channels, rate;
    double ts_us;
    int closed;
};
static void cd_adata_finalizer(JSRuntime *rt, JSValue v)
{
    struct cd_adata *a = JS_GetOpaque(v, g_cd_adata_id);
    (void)rt;
    if (a) {
        free(a->pcm);
        free(a);
    }
}
static struct cd_adata *cd_adata_new(int frames, int channels,
                                     int rate)
{
    struct cd_adata *a = calloc(1, sizeof *a);
    if (!a)
        return 0;
    a->pcm = calloc((size_t)(frames > 0 ? frames : 1) *
                        channels,
                    sizeof(short));
    if (!a->pcm) {
        free(a);
        return 0;
    }
    a->frames = frames;
    a->channels = channels;
    a->rate = rate;
    return a;
}
static JSValue cd_adata_wrap(JSContext *ctx,
                             struct cd_adata *a)
{
    JSValue o = JS_NewObjectClass(ctx, g_cd_adata_id);
    JS_SetOpaque(o, a);
    return o;
}
static struct cd_adata *cd_adata_of(JSValueConst t)
{
    return JS_GetOpaque(t, g_cd_adata_id);
}
static JSValue cd_adata_get_format(JSContext *ctx,
                                   JSValueConst t)
{
    struct cd_adata *a = cd_adata_of(t);
    
    if (!a || a->closed)
        return JS_NULL;
    return JS_NewString(ctx, "s16");
}
#define CD_ADATA_GETTER(name, expr)                             \
    static JSValue cd_adata_get_##name(                         \
        JSContext *ctx, JSValueConst t)                         \
    {                                                           \
        struct cd_adata *a = cd_adata_of(t);                    \
                                         \
        if (!a)                                                 \
            return JS_UNDEFINED;                                \
        return (expr);                                          \
    }
CD_ADATA_GETTER(rate, JS_NewInt32(ctx, a->rate))
CD_ADATA_GETTER(frames, JS_NewInt32(ctx, a->frames))
CD_ADATA_GETTER(channels, JS_NewInt32(ctx, a->channels))
CD_ADATA_GETTER(ts, JS_NewFloat64(ctx, a->ts_us))
CD_ADATA_GETTER(dur,
                JS_NewFloat64(ctx, a->rate
                                       ? (double)a->frames *
                                             1000000.0 /
                                             a->rate
                                       : 0))
static int cd_adata_format_bytes(const char *fmt)
{
    if (!strcmp(fmt, "s16") || !strcmp(fmt, "s16-planar"))
        return 2;
    if (!strcmp(fmt, "f32") || !strcmp(fmt, "f32-planar") ||
        !strcmp(fmt, "s32") || !strcmp(fmt, "s32-planar"))
        return 4;
    if (!strcmp(fmt, "u8") || !strcmp(fmt, "u8-planar"))
        return 1;
    return -1;
}
static JSValue cd_adata_alloc_size(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    struct cd_adata *a = cd_adata_of(t);
    char fmt[16] = "s16";
    int bps;
    if (!a || a->closed)
        return cd_throw_dom(ctx, "InvalidStateError",
                            "data is closed");
    if (argc >= 1 && JS_IsObject(argv[0]))
        cd_prop_str(ctx, argv[0], "format", fmt,
                    (int)sizeof fmt);
    bps = cd_adata_format_bytes(fmt);
    if (bps < 0)
        return cd_throw_dom(ctx, "NotSupportedError",
                            "unsupported format");
    return JS_NewInt32(ctx, a->frames * bps);
}
static JSValue cd_adata_copy_to(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    struct cd_adata *a = cd_adata_of(t);
    char fmt[16] = "s16";
    int plane = 0, bps, i;
    const unsigned char *dstp;
    unsigned char *dst;
    int dstlen;
    if (!a || a->closed)
        return cd_throw_dom(ctx, "InvalidStateError",
                            "data is closed");
    if (argc < 1 ||
        (dstlen = cd_buffer_ptr(ctx, argv[0], &dstp)) < 0)
        return JS_ThrowTypeError(ctx,
                                 "copyTo needs a buffer");
    dst = (unsigned char *)dstp;
    if (argc >= 2 && JS_IsObject(argv[1])) {
        cd_prop_str(ctx, argv[1], "format", fmt,
                    (int)sizeof fmt);
        cd_prop_int(ctx, argv[1], "planeIndex", &plane);
    }
    bps = cd_adata_format_bytes(fmt);
    if (bps < 0)
        return cd_throw_dom(ctx, "NotSupportedError",
                            "unsupported format");
    if (plane < 0 || plane >= a->channels)
        return JS_ThrowRangeError(ctx, "bad planeIndex");
    if (dstlen < a->frames * bps)
        return JS_ThrowRangeError(ctx,
                                  "destination too small");
    for (i = 0; i < a->frames; i++) {
        short s = a->pcm[i * a->channels + plane];
        if (bps == 2) {
            dst[i * 2] = (unsigned char)(s & 0xFF);
            dst[i * 2 + 1] =
                (unsigned char)((s >> 8) & 0xFF);
        } else if (bps == 1) {
            dst[i] = (unsigned char)((s >> 8) + 128);
        } else if (fmt[0] == 'f') {
            float fv = s / 32768.0f;
            memcpy(dst + i * 4, &fv, 4);
        } else {
            int v = (int)s << 16;
            memcpy(dst + i * 4, &v, 4);
        }
    }
    return JS_UNDEFINED;
}
static JSValue cd_adata_clone(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    struct cd_adata *a = cd_adata_of(t), *n;
    
    if (!a || a->closed)
        return cd_throw_dom(ctx, "InvalidStateError",
                            "data is closed");
    n = cd_adata_new(a->frames, a->channels, a->rate);
    if (!n)
        return JS_ThrowOutOfMemory(ctx);
    memcpy(n->pcm, a->pcm,
           (size_t)a->frames * a->channels * sizeof(short));
    n->ts_us = a->ts_us;
    return cd_adata_wrap(ctx, n);
}
static JSValue cd_adata_close(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    struct cd_adata *a = cd_adata_of(t);
    
    if (a && !a->closed) {
        a->closed = 1;
        free(a->pcm);
        a->pcm = 0;
    }
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry cd_adata_proto[] = {
    JS_CGETSET_DEF("format", cd_adata_get_format, 0),
    JS_CGETSET_DEF("sampleRate", cd_adata_get_rate, 0),
    JS_CGETSET_DEF("numberOfFrames", cd_adata_get_frames, 0),
    JS_CGETSET_DEF("numberOfChannels",
                   cd_adata_get_channels, 0),
    JS_CGETSET_DEF("timestamp", cd_adata_get_ts, 0),
    JS_CGETSET_DEF("duration", cd_adata_get_dur, 0),
    JS_CFUNC_DEF("allocationSize", 1, cd_adata_alloc_size),
    JS_CFUNC_DEF("copyTo", 2, cd_adata_copy_to),
    JS_CFUNC_DEF("clone", 0, cd_adata_clone),
    JS_CFUNC_DEF("close", 0, cd_adata_close),
};
static JSValue cd_adata_ctor(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    char fmt[16] = "";
    int rate = 0, frames = 0, channels = 0, bps, i, c;
    double ts = 0;
    JSValue data;
    const unsigned char *p;
    int n, planar;
    struct cd_adata *a;
    (void)t;
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(ctx, "AudioData(init)");
    cd_prop_str(ctx, argv[0], "format", fmt,
                (int)sizeof fmt);
    cd_prop_int(ctx, argv[0], "sampleRate", &rate);
    cd_prop_int(ctx, argv[0], "numberOfFrames", &frames);
    cd_prop_int(ctx, argv[0], "numberOfChannels", &channels);
    cd_prop_num(ctx, argv[0], "timestamp", &ts);
    bps = cd_adata_format_bytes(fmt);
    if (bps < 0 || rate <= 0 || frames < 0 ||
        channels <= 0 || channels > 8)
        return JS_ThrowTypeError(ctx, "bad AudioData init");
    data = JS_GetPropertyStr(ctx, argv[0], "data");
    n = cd_buffer_ptr(ctx, data, &p);
    if (n < frames * channels * bps) {
        JS_FreeValue(ctx, data);
        return JS_ThrowTypeError(ctx, "data too small");
    }
    a = cd_adata_new(frames, channels, rate);
    if (!a) {
        JS_FreeValue(ctx, data);
        return JS_ThrowOutOfMemory(ctx);
    }
    planar = strstr(fmt, "planar") != 0;
    for (i = 0; i < frames; i++)
        for (c = 0; c < channels; c++) {
            int idx = planar ? c * frames + i
                             : i * channels + c;
            const unsigned char *q = p + idx * bps;
            short s;
            if (bps == 2)
                s = (short)(q[0] | (q[1] << 8));
            else if (bps == 1)
                s = (short)(((int)q[0] - 128) << 8);
            else if (fmt[0] == 'f') {
                float fv;
                memcpy(&fv, q, 4);
                if (fv > 1) fv = 1;
                if (fv < -1) fv = -1;
                s = (short)(fv * 32767);
            } else {
                int v;
                memcpy(&v, q, 4);
                s = (short)(v >> 16);
            }
            a->pcm[i * channels + c] = s;
        }
    a->ts_us = ts;
    JS_FreeValue(ctx, data);
    return cd_adata_wrap(ctx, a);
}

/* ---------- Encoded chunks ---------- */
struct cd_chunk {
    unsigned char *data;
    int len, key;
    double ts_us, dur_us;
};
static void cd_chunk_finalizer(JSRuntime *rt, JSValue v)
{
    struct cd_chunk *c = JS_GetOpaque(v, g_cd_vchunk_id);
    if (!c)
        c = JS_GetOpaque(v, g_cd_achunk_id);
    (void)rt;
    if (c) {
        free(c->data);
        free(c);
    }
}
static struct cd_chunk *cd_chunk_of(JSValueConst t, int audio)
{
    return JS_GetOpaque(t, audio ? g_cd_achunk_id
                                 : g_cd_vchunk_id);
}
static JSValue cd_chunk_ctor(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv,
                             int magic)
{
    char type[16] = "";
    double ts = 0, dur = -1;
    JSValue data;
    struct cd_chunk *c;
    JSValue o;
    (void)t;
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(ctx, "chunk init");
    cd_prop_str(ctx, argv[0], "type", type,
                (int)sizeof type);
    if (strcmp(type, "key") && strcmp(type, "delta"))
        return JS_ThrowTypeError(ctx, "bad chunk type");
    if (!cd_prop_num(ctx, argv[0], "timestamp", &ts))
        return JS_ThrowTypeError(ctx, "timestamp required");
    cd_prop_num(ctx, argv[0], "duration", &dur);
    data = JS_GetPropertyStr(ctx, argv[0], "data");
    c = calloc(1, sizeof *c);
    if (!c) {
        JS_FreeValue(ctx, data);
        return JS_ThrowOutOfMemory(ctx);
    }
    if (cd_buffer_copy(ctx, data, &c->data, &c->len) != 0) {
        JS_FreeValue(ctx, data);
        free(c);
        return JS_ThrowTypeError(ctx, "data required");
    }
    JS_FreeValue(ctx, data);
    c->key = !strcmp(type, "key");
    c->ts_us = ts;
    c->dur_us = dur;
    o = JS_NewObjectClass(ctx, magic ? g_cd_achunk_id
                                     : g_cd_vchunk_id);
    JS_SetOpaque(o, c);
    return o;
}
#define CD_CHUNK_GETTER(name, magic, expr)                      \
    static JSValue cd_chunk_get_##name##magic(                  \
        JSContext *ctx, JSValueConst t)                         \
    {                                                           \
        struct cd_chunk *c = cd_chunk_of(t, magic);             \
                                         \
        if (!c)                                                 \
            return JS_UNDEFINED;                                \
        return (expr);                                          \
    }
CD_CHUNK_GETTER(type, 0,
                JS_NewString(ctx, c->key ? "key" : "delta"))
CD_CHUNK_GETTER(type, 1,
                JS_NewString(ctx, c->key ? "key" : "delta"))
CD_CHUNK_GETTER(ts, 0, JS_NewFloat64(ctx, c->ts_us))
CD_CHUNK_GETTER(ts, 1, JS_NewFloat64(ctx, c->ts_us))
CD_CHUNK_GETTER(dur, 0,
                c->dur_us < 0 ? JS_NULL
                              : JS_NewFloat64(ctx, c->dur_us))
CD_CHUNK_GETTER(dur, 1,
                c->dur_us < 0 ? JS_NULL
                              : JS_NewFloat64(ctx, c->dur_us))
CD_CHUNK_GETTER(len, 0, JS_NewInt32(ctx, c->len))
CD_CHUNK_GETTER(len, 1, JS_NewInt32(ctx, c->len))
#define CD_CHUNK_COPYTO(magic)                                  \
    static JSValue cd_chunk_copy_to##magic(                     \
        JSContext *ctx, JSValueConst t, int argc,               \
        JSValueConst *argv)                                     \
    {                                                           \
        struct cd_chunk *c = cd_chunk_of(t, magic);             \
        const unsigned char *dstp;                              \
        int dstlen;                                             \
        if (!c || argc < 1 ||                                   \
            (dstlen = cd_buffer_ptr(ctx, argv[0], &dstp)) < 0) \
            return JS_ThrowTypeError(ctx, "copyTo buffer");     \
        if (dstlen < c->len)                                    \
            return JS_ThrowRangeError(                          \
                ctx, "destination too small");                  \
        memcpy((unsigned char *)dstp, c->data, c->len);         \
        return JS_UNDEFINED;                                    \
    }
CD_CHUNK_COPYTO(0)
CD_CHUNK_COPYTO(1)
static const JSCFunctionListEntry cd_vchunk_proto[] = {
    JS_CGETSET_DEF("type", cd_chunk_get_type0, 0),
    JS_CGETSET_DEF("timestamp", cd_chunk_get_ts0, 0),
    JS_CGETSET_DEF("duration", cd_chunk_get_dur0, 0),
    JS_CGETSET_DEF("byteLength", cd_chunk_get_len0, 0),
    JS_CFUNC_DEF("copyTo", 1, cd_chunk_copy_to0),
};
static const JSCFunctionListEntry cd_achunk_proto[] = {
    JS_CGETSET_DEF("type", cd_chunk_get_type1, 0),
    JS_CGETSET_DEF("timestamp", cd_chunk_get_ts1, 0),
    JS_CGETSET_DEF("duration", cd_chunk_get_dur1, 0),
    JS_CGETSET_DEF("byteLength", cd_chunk_get_len1, 0),
    JS_CFUNC_DEF("copyTo", 1, cd_chunk_copy_to1),
};

/* ---------- decoders ---------- */
#define CD_AC_OPUS 1
#define CD_AC_AAC 2
#define CD_AC_VORBIS 3
struct cd_dec {
    int audio;      /* 0 video, 1 audio */
    int kind;       /* CD_* video or CD_AC_* audio */
    int slot;       /* borrowed video slot, -1 none */
    int state;      /* 0 unconfigured 1 configured 2 closed */
    int length_size;
    int rate, channels;
    unsigned char *desc;
    int desc_len;
    JSValue output, error;
    JSContext *ctx;
    char codec[64];
    /* Vorbis packets are stateful (overlap-add): the
       packet API re-inits per call, so chunks are
       accumulated and re-decoded, emitting only the
       new tail. Bounded: 64 packets / 256 KiB. */
    unsigned char *vbuf;
    int vlen, vcap, vnpkt, vemitted;
    struct media_pkt vpkts[64];
};
static struct cd_dec *g_cd_decs[CD_MAX_DECODERS];
static void cd_dec_unregister(struct cd_dec *d)
{
    int i;
    for (i = 0; i < CD_MAX_DECODERS; i++)
        if (g_cd_decs[i] == d)
            g_cd_decs[i] = 0;
}
static void cd_dec_teardown(struct cd_dec *d, int free_it)
{
    if (!d)
        return;
    if (!d->audio && d->slot >= 0)
        cd_vdec_release(d->kind, d->slot);
    d->slot = -1;
    free(d->desc);
    d->desc = 0;
    d->desc_len = 0;
    free(d->vbuf);
    d->vbuf = 0;
    d->vlen = d->vcap = d->vnpkt = d->vemitted = 0;
    if (free_it) {
        cd_dec_unregister(d);
        free(d);
    }
}
static void cd_dec_finalizer(JSRuntime *rt, JSValue v)
{
    struct cd_dec *d = JS_GetOpaque(v, g_cd_vdec_id);
    if (!d)
        d = JS_GetOpaque(v, g_cd_adec_id);
    (void)rt;
    /* callbacks are JSValues in a dying runtime: leak
       the references rather than free into it (page
       teardown already ran codecs_end_page). */
    cd_dec_teardown(d, 1);
}
static struct cd_dec *cd_dec_of(JSValueConst t, int audio)
{
    return JS_GetOpaque(t, audio ? g_cd_adec_id
                                 : g_cd_vdec_id);
}
static void cd_dec_call_error(struct cd_dec *d,
                              const char *name,
                              const char *msg)
{
    JSValue e, r;
    if (JS_IsUndefined(d->error))
        return;
    e = cd_dom_error(d->ctx, name, msg);
    r = JS_Call(d->ctx, d->error, JS_UNDEFINED, 1, &e);
    JS_FreeValue(d->ctx, e);
    JS_FreeValue(d->ctx, r);
}
static void cd_dec_fail(struct cd_dec *d, const char *name,
                        const char *msg)
{
    d->state = 2;
    if (!d->audio && d->slot >= 0)
        cd_vdec_release(d->kind, d->slot);
    d->slot = -1;
    cd_dec_call_error(d, name, msg);
}
/* codec string -> kind, 0 unsupported */
static int cd_video_kind(const char *codec)
{
    if (!strcmp(codec, "vp8"))
        return CD_VP8;
    if (!strncmp(codec, "vp09", 4))
        return CD_VP9;
    if (!strncmp(codec, "av01", 4))
        return CD_AV1;
    if (!strncmp(codec, "avc1", 4) ||
        !strncmp(codec, "avc3", 4))
        return CD_H264;
    if (!strncmp(codec, "hev1", 4) ||
        !strncmp(codec, "hvc1", 4))
        return CD_HEVC;
    return 0;
}
static int cd_audio_kind(const char *codec)
{
    if (!strcmp(codec, "opus"))
        return CD_AC_OPUS;
    if (!strcmp(codec, "vorbis"))
        return CD_AC_VORBIS;
    if (!strncmp(codec, "mp4a.40.", 8)) {
        int aot = atoi(codec + 8);
        if (aot == 2 || aot == 5 || aot == 29)
            return CD_AC_AAC;
    }
    if (!strcmp(codec, "mp4a"))
        return CD_AC_AAC;
    return 0;
}
static JSValue cd_dec_ctor(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv,
                           int magic)
{
    struct cd_dec *d;
    JSValue o;
    int i;
    (void)t;
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(ctx, "decoder init");
    d = calloc(1, sizeof *d);
    if (!d)
        return JS_ThrowOutOfMemory(ctx);
    d->audio = magic;
    d->slot = -1;
    d->ctx = ctx;
    d->output = JS_GetPropertyStr(ctx, argv[0], "output");
    d->error = JS_GetPropertyStr(ctx, argv[0], "error");
    if (!JS_IsFunction(ctx, d->output) ||
        !JS_IsFunction(ctx, d->error)) {
        JS_FreeValue(ctx, d->output);
        JS_FreeValue(ctx, d->error);
        free(d);
        return JS_ThrowTypeError(
            ctx, "output/error callbacks required");
    }
    for (i = 0; i < CD_MAX_DECODERS; i++)
        if (!g_cd_decs[i]) {
            g_cd_decs[i] = d;
            break;
        }
    o = JS_NewObjectClass(ctx, magic ? g_cd_adec_id
                                     : g_cd_vdec_id);
    JS_SetOpaque(o, d);
    return o;
}
static JSValue cd_dec_configure(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv, int magic)
{
    struct cd_dec *d = cd_dec_of(t, magic);
    char codec[64] = "";
    int kind;
    if (!d)
        return JS_UNDEFINED;
    if (d->state == 2)
        return cd_throw_dom(ctx, "InvalidStateError",
                            "decoder is closed");
    if (argc < 1 || !JS_IsObject(argv[0]) ||
        !cd_prop_str(ctx, argv[0], "codec", codec,
                     (int)sizeof codec))
        return JS_ThrowTypeError(ctx, "config.codec");
    kind = magic ? cd_audio_kind(codec)
                 : cd_video_kind(codec);
    if (!kind) {
        cd_dec_fail(d, "NotSupportedError",
                    "unsupported codec");
        return JS_UNDEFINED;
    }
    /* drop any previous configuration */
    if (!magic && d->slot >= 0)
        cd_vdec_release(d->kind, d->slot);
    d->slot = -1;
    free(d->desc);
    d->desc = 0;
    d->desc_len = 0;
    d->kind = kind;
    cd_scopy(d->codec, codec, (int)sizeof d->codec);
    {
        JSValue desc =
            JS_GetPropertyStr(ctx, argv[0], "description");
        if (!JS_IsUndefined(desc) && !JS_IsNull(desc))
            cd_buffer_copy(ctx, desc, &d->desc,
                           &d->desc_len);
        JS_FreeValue(ctx, desc);
    }
    if (magic) {
        d->rate = 48000;
        d->channels = 2;
        cd_prop_int(ctx, argv[0], "sampleRate", &d->rate);
        cd_prop_int(ctx, argv[0], "numberOfChannels",
                    &d->channels);
        if (d->rate <= 0 || d->channels <= 0 ||
            d->channels > 8) {
            cd_dec_fail(d, "NotSupportedError",
                        "bad audio config");
            return JS_UNDEFINED;
        }
        d->state = 1;
        return JS_UNDEFINED;
    }
    {
        int cw = 0, ch = 0, rc;
        cd_prop_int(ctx, argv[0], "codedWidth", &cw);
        cd_prop_int(ctx, argv[0], "codedHeight", &ch);
        if (cw > CD_MAX_W || ch > CD_MAX_H) {
            cd_dec_fail(d, "NotSupportedError",
                        "coded size over 640x480 cap");
            return JS_UNDEFINED;
        }
        d->slot = cd_vdec_claim(kind);
        if (d->slot < 0) {
            cd_dec_fail(d, "NotSupportedError",
                        "no decoder slot free (2 video "
                        "slots shared with <video>)");
            return JS_UNDEFINED;
        }
        rc = cd_vdec_configure(kind, d->slot, d->desc,
                               d->desc_len, 0);
        if (rc < 0) {
            cd_dec_fail(d, "NotSupportedError",
                        "bad description record");
            return JS_UNDEFINED;
        }
        d->length_size = rc;
        d->state = 1;
        return JS_UNDEFINED;
    }
}
struct cd_emit {
    struct cd_dec *d;
    double dur_us;
    int n;
};
static void cd_emit_frame(void *arg,
                          const unsigned short *rgb565,
                          int stride, int w, int h,
                          int pts_ms)
{
    struct cd_emit *e = arg;
    struct cd_frame *f = cd_frame_new(w, h);
    JSValue o, r;
    int i;
    if (!f)
        return;
    for (i = 0; i < w * h; i++) {
        unsigned int v =
            rgb565[(i / w) * stride + (i % w)];
        unsigned int rr = (v >> 11) & 31,
                     gg = (v >> 5) & 63, bb = v & 31;
        f->rgba[i * 4 + 0] =
            (unsigned char)((rr << 3) | (rr >> 2));
        f->rgba[i * 4 + 1] =
            (unsigned char)((gg << 2) | (gg >> 4));
        f->rgba[i * 4 + 2] =
            (unsigned char)((bb << 3) | (bb >> 2));
        f->rgba[i * 4 + 3] = 255;
    }
    f->ts_us = (double)pts_ms * 1000.0;
    f->dur_us = e->dur_us;
    o = cd_frame_wrap(e->d->ctx, f);
    r = JS_Call(e->d->ctx, e->d->output, JS_UNDEFINED, 1,
                &o);
    JS_FreeValue(e->d->ctx, o);
    JS_FreeValue(e->d->ctx, r);
    e->n++;
}
static JSValue cd_vdec_decode_js(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    struct cd_dec *d = cd_dec_of(t, 0);
    struct cd_chunk *c;
    struct cd_emit e;
    int rc;
    if (!d)
        return JS_UNDEFINED;
    if (d->state != 1)
        return cd_throw_dom(ctx, "InvalidStateError",
                            "decoder not configured");
    if (argc < 1 || !(c = cd_chunk_of(argv[0], 0)))
        return JS_ThrowTypeError(ctx,
                                 "EncodedVideoChunk");
    e.d = d;
    e.dur_us = c->dur_us;
    e.n = 0;
    rc = cd_vdec_decode(d->kind, d->slot, c->data, c->len,
                        d->length_size,
                        (int)(c->ts_us / 1000.0),
                        cd_emit_frame, &e);
    if (rc < 0)
        cd_dec_fail(d, "EncodingError",
                    "video decode failed");
    return JS_UNDEFINED;
}
static JSValue cd_adec_decode(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    struct cd_dec *d = cd_dec_of(t, 1);
    struct cd_chunk *c;
    struct media_pkt pkt;
    struct media_info info;
    short *pcm;
    int cap = 48000, n, rate;
    struct cd_adata *a;
    JSValue o, r;
    if (!d)
        return JS_UNDEFINED;
    if (d->state != 1)
        return cd_throw_dom(ctx, "InvalidStateError",
                            "decoder not configured");
    if (argc < 1 || !(c = cd_chunk_of(argv[0], 1)))
        return JS_ThrowTypeError(ctx,
                                 "EncodedAudioChunk");
    pcm = malloc((size_t)cap * sizeof(short));
    if (!pcm)
        return JS_ThrowOutOfMemory(ctx);
    pkt.off = 0;
    pkt.len = (unsigned int)c->len;
    pkt.time_ms = 0;
    pkt.key = 1;
    rate = d->rate;
    if (d->kind == CD_AC_OPUS) {
        int channels = d->channels, preskip = 0;
        if (d->desc && d->desc_len >= 19 &&
            !memcmp(d->desc, "OpusHead", 8)) {
            channels = d->desc[9];
            preskip = d->desc[10] | (d->desc[11] << 8);
            rate = 48000;
        }
        n = media_decode_opus_packets(
            c->data, &pkt, 1, channels, preskip, 0, pcm,
            cap, rate, &info);
    } else if (d->kind == CD_AC_AAC) {
        if (!d->desc) {
            free(pcm);
            cd_dec_fail(d, "NotSupportedError",
                        "AAC needs description (ASC)");
            return JS_UNDEFINED;
        }
        n = media_decode_aac_packets(
            c->data, &pkt, 1, d->desc, d->desc_len, pcm,
            cap, rate, &info);
    } else {
        if (!d->desc) {
            free(pcm);
            cd_dec_fail(d, "NotSupportedError",
                        "Vorbis needs description "
                        "(Xiph-laced headers)");
            return JS_UNDEFINED;
        }
        if (d->vnpkt >= 64 ||
            d->vlen + c->len > 262144) {
            free(pcm);
            cd_dec_fail(d, "NotSupportedError",
                        "Vorbis accumulation cap "
                        "(64 packets / 256 KiB)");
            return JS_UNDEFINED;
        }
        if (d->vlen + c->len > d->vcap) {
            int nc = d->vcap ? d->vcap * 2 : 8192;
            unsigned char *nb;
            while (nc < d->vlen + c->len)
                nc *= 2;
            nb = realloc(d->vbuf, (size_t)nc);
            if (!nb) {
                free(pcm);
                return JS_ThrowOutOfMemory(ctx);
            }
            d->vbuf = nb;
            d->vcap = nc;
        }
        memcpy(d->vbuf + d->vlen, c->data,
               (size_t)c->len);
        d->vpkts[d->vnpkt].off =
            (unsigned int)d->vlen;
        d->vpkts[d->vnpkt].len =
            (unsigned int)c->len;
        d->vpkts[d->vnpkt].time_ms =
            (int)(c->ts_us / 1000);
        d->vpkts[d->vnpkt].key = 1;
        d->vnpkt++;
        d->vlen += c->len;
        n = media_decode_vorbis_packets(
            d->vbuf, d->vpkts, d->vnpkt, d->desc,
            d->desc_len, pcm, cap, rate, &info);
        if (n >= 0) {
            int skip = d->vemitted;
            if (skip > n)
                skip = n;
            memmove(pcm, pcm + skip,
                    (size_t)(n - skip) *
                        sizeof(short));
            d->vemitted = n;
            n -= skip;
        }
    }
    if (n < 0) {
        free(pcm);
        cd_dec_fail(d, "EncodingError",
                    "audio decode failed");
        return JS_UNDEFINED;
    }
    a = cd_adata_new(n, 1, rate);
    if (!a) {
        free(pcm);
        return JS_ThrowOutOfMemory(ctx);
    }
    memcpy(a->pcm, pcm, (size_t)n * sizeof(short));
    free(pcm);
    a->ts_us = c->ts_us;
    o = cd_adata_wrap(ctx, a);
    r = JS_Call(ctx, d->output, JS_UNDEFINED, 1, &o);
    JS_FreeValue(ctx, o);
    JS_FreeValue(ctx, r);
    return JS_UNDEFINED;
}
static JSValue cd_dec_flush(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv,
                            int magic)
{
    struct cd_dec *d = cd_dec_of(t, magic);
    
    if (!d || d->state == 2)
        return cd_promise_value(
            ctx,
            cd_dom_error(ctx, "InvalidStateError",
                         "decoder is closed"),
            1);
    if (!magic && d->state == 1) {
        struct cd_emit e;
        int rc;
        e.d = d;
        e.dur_us = -1;
        e.n = 0;
        rc = cd_vdec_flush(d->kind, d->slot, cd_emit_frame,
                           &e);
        if (rc < 0) {
            cd_dec_fail(d, "EncodingError", "flush failed");
            return cd_promise_value(
                ctx,
                cd_dom_error(ctx, "EncodingError",
                             "flush failed"),
                1);
        }
    }
    return cd_promise_value(ctx, JS_UNDEFINED, 0);
}
static JSValue cd_dec_reset(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv,
                            int magic)
{
    struct cd_dec *d = cd_dec_of(t, magic);
    
    if (!d)
        return JS_UNDEFINED;
    if (d->state == 2)
        return cd_throw_dom(ctx, "InvalidStateError",
                            "decoder is closed");
    if (!magic && d->slot >= 0) {
        cd_vdec_release(d->kind, d->slot);
        d->slot = -1;
    }
    free(d->vbuf);
    d->vbuf = 0;
    d->vlen = d->vcap = d->vnpkt = d->vemitted = 0;
    free(d->desc);
    d->desc = 0;
    d->desc_len = 0;
    d->state = 0;
    return JS_UNDEFINED;
}
static JSValue cd_dec_close(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv,
                            int magic)
{
    struct cd_dec *d = cd_dec_of(t, magic);
    
    if (!d)
        return JS_UNDEFINED;
    if (d->state == 2)
        return cd_throw_dom(ctx, "InvalidStateError",
                            "decoder is closed");
    d->state = 2;
    if (!magic && d->slot >= 0)
        cd_vdec_release(d->kind, d->slot);
    d->slot = -1;
    return JS_UNDEFINED;
}
static JSValue cd_dec_get_state(JSContext *ctx,
                                JSValueConst t,
                                int magic)
{
    struct cd_dec *d = cd_dec_of(t, magic);
    
    if (!d)
        return JS_UNDEFINED;
    return JS_NewString(ctx, d->state == 2 ? "closed"
                             : d->state == 1
                                 ? "configured"
                                 : "unconfigured");
}
static JSValue cd_dec_get_queue(JSContext *ctx,
                                JSValueConst t)
{
    (void)t; 
    return JS_NewInt32(ctx, 0); /* synchronous decode */
}
static const JSCFunctionListEntry cd_vdec_proto[] = {
    JS_CGETSET_MAGIC_DEF("state", cd_dec_get_state, 0, 0),
    JS_CGETSET_DEF("decodeQueueSize", cd_dec_get_queue, 0),
    JS_CFUNC_MAGIC_DEF("configure", 1, cd_dec_configure, 0),
    JS_CFUNC_DEF("decode", 1, cd_vdec_decode_js),
    JS_CFUNC_MAGIC_DEF("flush", 0, cd_dec_flush, 0),
    JS_CFUNC_MAGIC_DEF("reset", 0, cd_dec_reset, 0),
    JS_CFUNC_MAGIC_DEF("close", 0, cd_dec_close, 0),
};
static const JSCFunctionListEntry cd_adec_proto[] = {
    JS_CGETSET_MAGIC_DEF("state", cd_dec_get_state, 0, 1),
    JS_CGETSET_DEF("decodeQueueSize", cd_dec_get_queue, 0),
    JS_CFUNC_MAGIC_DEF("configure", 1, cd_dec_configure, 1),
    JS_CFUNC_DEF("decode", 1, cd_adec_decode),
    JS_CFUNC_MAGIC_DEF("flush", 0, cd_dec_flush, 1),
    JS_CFUNC_MAGIC_DEF("reset", 0, cd_dec_reset, 1),
    JS_CFUNC_MAGIC_DEF("close", 0, cd_dec_close, 1),
};
struct cd_venc_cfg {
    int kind, w, h, bitrate, annexb;
    double framerate;
    char codec[64];
};
struct cd_aenc_cfg {
    int kind, rate, channels, bitrate;
    char codec[64];
};
static int cd_parse_venc_cfg(JSContext *, JSValueConst,
                             struct cd_venc_cfg *);
static int cd_parse_aenc_cfg(JSContext *, JSValueConst,
                             struct cd_aenc_cfg *);
static JSValue cd_dec_is_supported(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv,
                                   int magic)
{
    char codec[64] = "";
    int supported = 0;
    JSValue o;
    (void)t;
    if (argc >= 1 && JS_IsObject(argv[0]) &&
        cd_prop_str(ctx, argv[0], "codec", codec,
                    (int)sizeof codec)) {
        if (magic == 0) {
            int cw = 0, ch = 0;
            cd_prop_int(ctx, argv[0], "codedWidth", &cw);
            cd_prop_int(ctx, argv[0], "codedHeight", &ch);
            supported = cd_video_kind(codec) != 0 &&
                        cw <= CD_MAX_W && ch <= CD_MAX_H;
        } else if (magic == 1) {
            supported = cd_audio_kind(codec) != 0;
        }
        else if (magic == 2) {
            struct cd_venc_cfg c;
            supported =
                cd_parse_venc_cfg(ctx, argv[0], &c) != 0;
        } else if (magic == 3) {
            struct cd_aenc_cfg c;
            supported =
                cd_parse_aenc_cfg(ctx, argv[0], &c) != 0;
        }
    }
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "supported",
                      JS_NewBool(ctx, supported));
    if (argc >= 1)
        JS_SetPropertyStr(ctx, o, "config",
                          JS_DupValue(ctx, argv[0]));
    return cd_promise_value(ctx, o, 0);
}

/* ---------- encoders (ENCODER-S1) ---------- */
/* VideoEncoder: vp8 (intra-only, DC prediction) and
   avc1/avc3 (H.264 Baseline intra-only CAVLC; avc.format
   "avc" gives length-prefixed chunks + avcC description,
   "annexb" gives Annex B with SPS/PPS on keyframes).
   AudioEncoder: opus (CELT-only mono 48 kHz 20 ms; the
   analysis MDCT needs 120 samples of lookahead so
   output lags input by one frame, flush pads zeros)
   and mp4a.40.2 (AAC-LC, long windows).  Everything
   else answers isConfigSupported false and configure()
   fails via the error callback + closed, mirroring the
   decoders.  Encoding is synchronous like decoding:
   output fires before encode() returns (the Opus
   one-frame lag is algorithmic, not a queue),
   encodeQueueSize is always 0. */
struct cd_enc {
    int audio;
    int state;          /* 0 unconfigured 1 configured
                           2 closed */
    JSValue output, error;
    JSContext *ctx;
    char codec[64];
    /* video */
    struct enc_video ve;
    int ve_init, w, h, annexb;
    double framerate;
    int force_key;
    /* audio */
    struct enc_audio ae;
    int ae_init, rate, channels, frame_samples;
    short *abuf;        /* accumulated interleaved pcm */
    int alen, acap;     /* in frames */
    double base_ts;
    int have_base;
    long long emitted;  /* chunks emitted since base */
};
#define CD_MAX_ENCODERS 8
static struct cd_enc *g_cd_encs[CD_MAX_ENCODERS];

static void cd_enc_teardown(struct cd_enc *e, int free_it)
{
    int i;
    if (!e)
        return;
    if (e->ve_init)
        enc_video_free(&e->ve);
    e->ve_init = 0;
    e->ae_init = 0;
    free(e->abuf);
    e->abuf = 0;
    e->alen = e->acap = 0;
    e->have_base = 0;
    e->emitted = 0;
    if (free_it) {
        for (i = 0; i < CD_MAX_ENCODERS; i++)
            if (g_cd_encs[i] == e)
                g_cd_encs[i] = 0;
        free(e);
    }
}
static void cd_enc_finalizer(JSRuntime *rt, JSValue v)
{
    struct cd_enc *e = JS_GetOpaque(v, g_cd_venc_id);
    if (!e)
        e = JS_GetOpaque(v, g_cd_aenc_id);
    (void)rt;
    /* callbacks leak like the decoders' (dying runtime) */
    cd_enc_teardown(e, 1);
}
static struct cd_enc *cd_enc_of(JSValueConst t, int audio)
{
    return JS_GetOpaque(t, audio ? g_cd_aenc_id
                                 : g_cd_venc_id);
}
static void cd_enc_call_error(struct cd_enc *e,
                              const char *name,
                              const char *msg)
{
    JSValue err, r;
    if (JS_IsUndefined(e->error))
        return;
    err = cd_dom_error(e->ctx, name, msg);
    r = JS_Call(e->ctx, e->error, JS_UNDEFINED, 1, &err);
    JS_FreeValue(e->ctx, err);
    JS_FreeValue(e->ctx, r);
}
static void cd_enc_fail(struct cd_enc *e, const char *name,
                        const char *msg)
{
    e->state = 2;
    cd_enc_teardown(e, 0);
    cd_enc_call_error(e, name, msg);
}
static JSValue cd_enc_ctor(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv,
                           int magic)
{
    struct cd_enc *e;
    JSValue o;
    int i;
    (void)t;
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(ctx, "encoder init");
    e = calloc(1, sizeof *e);
    if (!e)
        return JS_ThrowOutOfMemory(ctx);
    e->audio = magic;
    e->ctx = ctx;
    e->output = JS_GetPropertyStr(ctx, argv[0], "output");
    e->error = JS_GetPropertyStr(ctx, argv[0], "error");
    if (!JS_IsFunction(ctx, e->output) ||
        !JS_IsFunction(ctx, e->error)) {
        JS_FreeValue(ctx, e->output);
        JS_FreeValue(ctx, e->error);
        free(e);
        return JS_ThrowTypeError(
            ctx, "output/error callbacks required");
    }
    for (i = 0; i < CD_MAX_ENCODERS; i++)
        if (!g_cd_encs[i]) {
            g_cd_encs[i] = e;
            break;
        }
    o = JS_NewObjectClass(ctx, magic ? g_cd_aenc_id
                                     : g_cd_venc_id);
    JS_SetOpaque(o, e);
    return o;
}

/* config parsing shared by isConfigSupported/configure;
   returns core kind or 0 when unsupported */
static int cd_parse_venc_cfg(JSContext *ctx,
                             JSValueConst cfg,
                             struct cd_venc_cfg *out)
{
    char fmt[16] = "";
    double br = 0, fr = 0;
    memset(out, 0, sizeof *out);
    if (!JS_IsObject(cfg) ||
        !cd_prop_str(ctx, cfg, "codec", out->codec,
                     (int)sizeof out->codec))
        return 0;
    if (!strcmp(out->codec, "vp8"))
        out->kind = ENC_VP8;
    else if (!strncmp(out->codec, "avc1", 4) ||
             !strncmp(out->codec, "avc3", 4))
        out->kind = ENC_AVC;
    else
        return 0;
    if (!cd_prop_int(ctx, cfg, "width", &out->w) ||
        !cd_prop_int(ctx, cfg, "height", &out->h))
        return 0;
    if (out->w <= 0 || out->h <= 0 ||
        out->w > CD_MAX_W || out->h > CD_MAX_H)
        return 0;
    if (out->kind == ENC_AVC && ((out->w & 1) || (out->h & 1)))
        return 0;               /* stated: even size */
    if (cd_prop_num(ctx, cfg, "bitrate", &br)) {
        if (br <= 0)
            return 0;
        out->bitrate = (int)br;
    }
    if (cd_prop_num(ctx, cfg, "framerate", &fr)) {
        if (fr <= 0)
            return 0;
        out->framerate = fr;
    }
    if (out->kind == ENC_AVC) {
        JSValue avc = JS_GetPropertyStr(ctx, cfg, "avc");
        out->annexb = 0;
        if (JS_IsObject(avc) &&
            cd_prop_str(ctx, avc, "format", fmt,
                        (int)sizeof fmt)) {
            if (!strcmp(fmt, "annexb"))
                out->annexb = 1;
            else if (strcmp(fmt, "avc")) {
                JS_FreeValue(ctx, avc);
                return 0;
            }
        }
        JS_FreeValue(ctx, avc);
    }
    return out->kind;
}
static int cd_parse_aenc_cfg(JSContext *ctx,
                             JSValueConst cfg,
                             struct cd_aenc_cfg *out)
{
    double br = 0;
    memset(out, 0, sizeof *out);
    if (!JS_IsObject(cfg) ||
        !cd_prop_str(ctx, cfg, "codec", out->codec,
                     (int)sizeof out->codec))
        return 0;
    if (!cd_prop_int(ctx, cfg, "sampleRate", &out->rate) ||
        !cd_prop_int(ctx, cfg, "numberOfChannels",
                     &out->channels))
        return 0;
    if (cd_prop_num(ctx, cfg, "bitrate", &br)) {
        if (br <= 0)
            return 0;
        out->bitrate = (int)br;
    }
    if (!strcmp(out->codec, "opus")) {
        /* stated: CELT-only mono 48 kHz */
        if (out->rate != 48000 || out->channels != 1)
            return 0;
        out->kind = ENC_OPUS;
    } else if (!strcmp(out->codec, "mp4a.40.2") ||
               !strcmp(out->codec, "mp4a")) {
        if (enc_aac_rate_index(out->rate) < 0 ||
            out->channels < 1 || out->channels > 2)
            return 0;
        out->kind = ENC_AAC;
    } else {
        return 0;
    }
    return out->kind;
}

static JSValue cd_enc_configure(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv,
                                int magic)
{
    struct cd_enc *e = cd_enc_of(t, magic);
    if (!e)
        return JS_UNDEFINED;
    if (e->state == 2)
        return cd_throw_dom(ctx, "InvalidStateError",
                            "encoder is closed");
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(ctx, "config");
    cd_enc_teardown(e, 0);
    if (!magic) {
        struct cd_venc_cfg c;
        if (!cd_parse_venc_cfg(ctx, argv[0], &c)) {
            cd_enc_fail(e, "NotSupportedError",
                        "unsupported video encoder "
                        "config (vp8/avc1, <=640x480, "
                        "avc even size - stated)");
            return JS_UNDEFINED;
        }
        if (enc_video_init(&e->ve, c.kind, c.w, c.h,
                           c.bitrate, c.framerate) != 0) {
            cd_enc_fail(e, "NotSupportedError",
                        "encoder init failed");
            return JS_UNDEFINED;
        }
        e->ve_init = 1;
        e->w = c.w;
        e->h = c.h;
        e->annexb = c.annexb;
        e->framerate = c.framerate;
        e->force_key = 1;
        cd_scopy(e->codec, c.codec, (int)sizeof e->codec);
    } else {
        struct cd_aenc_cfg c;
        if (!cd_parse_aenc_cfg(ctx, argv[0], &c)) {
            cd_enc_fail(e, "NotSupportedError",
                        "unsupported audio encoder "
                        "config (opus mono 48kHz / "
                        "mp4a.40.2 - stated)");
            return JS_UNDEFINED;
        }
        if (enc_audio_init(&e->ae, c.kind, c.rate,
                           c.channels, c.bitrate) != 0) {
            cd_enc_fail(e, "NotSupportedError",
                        "encoder init failed");
            return JS_UNDEFINED;
        }
        e->ae_init = 1;
        e->rate = c.rate;
        e->channels = c.channels;
        e->frame_samples = c.kind == ENC_OPUS ? 960 : 1024;
        cd_scopy(e->codec, c.codec, (int)sizeof e->codec);
    }
    e->state = 1;
    return JS_UNDEFINED;
}

static JSValue cd_chunk_wrap(JSContext *ctx, int audio,
                             const unsigned char *data,
                             int len, int key,
                             double ts, double dur)
{
    struct cd_chunk *c = calloc(1, sizeof *c);
    JSValue o;
    if (!c)
        return JS_ThrowOutOfMemory(ctx);
    c->data = malloc(len > 0 ? len : 1);
    if (!c->data) {
        free(c);
        return JS_ThrowOutOfMemory(ctx);
    }
    memcpy(c->data, data, len);
    c->len = len;
    c->key = key;
    c->ts_us = ts;
    c->dur_us = dur;
    o = JS_NewObjectClass(ctx, audio ? g_cd_achunk_id
                                     : g_cd_vchunk_id);
    JS_SetOpaque(o, c);
    return o;
}
static void cd_enc_emit(struct cd_enc *e, int audio,
                        const unsigned char *data, int len,
                        int key, double ts, double dur,
                        const unsigned char *desc,
                        int desc_len, int with_config)
{
    JSContext *ctx = e->ctx;
    JSValue chunk = cd_chunk_wrap(ctx, audio, data, len,
                                  key, ts, dur);
    JSValue meta = JS_NewObject(ctx);
    JSValue args[2], r;
    if (with_config) {
        JSValue dc = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, dc, "codec",
                          JS_NewString(ctx, e->codec));
        if (audio) {
            JS_SetPropertyStr(ctx, dc, "sampleRate",
                              JS_NewInt32(ctx, e->rate));
            JS_SetPropertyStr(ctx, dc, "numberOfChannels",
                              JS_NewInt32(ctx, e->channels));
        } else {
            JS_SetPropertyStr(ctx, dc, "codedWidth",
                              JS_NewInt32(ctx, e->w));
            JS_SetPropertyStr(ctx, dc, "codedHeight",
                              JS_NewInt32(ctx, e->h));
        }
        if (desc_len > 0)
            JS_SetPropertyStr(
                ctx, dc, "description",
                JS_NewArrayBufferCopy(ctx, desc,
                                      (size_t)desc_len));
        JS_SetPropertyStr(ctx, meta, "decoderConfig", dc);
    }
    args[0] = chunk;
    args[1] = meta;
    r = JS_Call(ctx, e->output, JS_UNDEFINED, 2, args);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, chunk);
    JS_FreeValue(ctx, meta);
}

static JSValue cd_venc_encode(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    struct cd_enc *e = cd_enc_of(t, 0);
    struct cd_frame *f;
    int key, is_key = 0, out_len = 0, desc_len = 0, cap, rc;
    unsigned char *out, desc[256];
    double dur;
    if (!e)
        return JS_UNDEFINED;
    if (e->state != 1)
        return cd_throw_dom(ctx, "InvalidStateError",
                            "encoder not configured");
    f = argc >= 1 ? cd_frame_of(ctx, argv[0]) : 0;
    if (!f || f->closed)
        return JS_ThrowTypeError(ctx, "VideoFrame");
    if (f->w != e->w || f->h != e->h) {
        cd_enc_fail(e, "EncodingError",
                    "frame size does not match config "
                    "(no scaling - stated)");
        return JS_UNDEFINED;
    }
    key = e->force_key;
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue kv = JS_GetPropertyStr(ctx, argv[1],
                                       "keyFrame");
        if (JS_ToBool(ctx, kv) == 1)
            key = 1;
        JS_FreeValue(ctx, kv);
    }
    cap = e->w * e->h * 2 + 65536;
    out = malloc(cap);
    if (!out)
        return JS_ThrowOutOfMemory(ctx);
    rc = enc_video_frame(&e->ve, f->rgba, key, e->annexb,
                         out, cap, &out_len, &is_key,
                         desc, &desc_len);
    if (rc != 0) {
        free(out);
        cd_enc_fail(e, "EncodingError", "encode failed");
        return JS_UNDEFINED;
    }
    e->force_key = 0;
    dur = f->dur_us >= 0 ? f->dur_us
          : e->framerate > 0 ? 1000000.0 / e->framerate
                             : -1;
    cd_enc_emit(e, 0, out, out_len, is_key, f->ts_us, dur,
                desc, desc_len, is_key);
    free(out);
    return JS_UNDEFINED;
}

static int cd_aenc_feed(struct cd_enc *e,
                        const short *pcm, int frames)
{
    /* append + encode whole frames; 0 ok, -1 fail */
    if (e->alen + frames > e->acap) {
        int ncap = (e->alen + frames) * 2 + 2048;
        short *nb = realloc(e->abuf,
                            (size_t)ncap * e->channels *
                                sizeof(short));
        if (!nb)
            return -1;
        e->abuf = nb;
        e->acap = ncap;
    }
    memcpy(e->abuf + (size_t)e->alen * e->channels, pcm,
           (size_t)frames * e->channels * sizeof(short));
    e->alen += frames;
    while (e->alen >= e->frame_samples) {
        unsigned char out[8192], desc[64];
        int out_len = 0, desc_len = 0, rc;
        rc = enc_audio_frame(&e->ae, e->abuf,
                             e->frame_samples, out,
                             (int)sizeof out, &out_len,
                             desc, &desc_len);
        if (rc != 0)
            return -1;
        e->alen -= e->frame_samples;
        memmove(e->abuf,
                e->abuf + (size_t)e->frame_samples *
                              e->channels,
                (size_t)e->alen * e->channels *
                    sizeof(short));
        if (out_len > 0) {
            double ts = e->base_ts +
                        (double)e->emitted *
                            e->frame_samples * 1000000.0 /
                            e->rate;
            double dur = (double)e->frame_samples *
                         1000000.0 / e->rate;
            cd_enc_emit(e, 1, out, out_len, 1, ts, dur,
                        desc, desc_len, desc_len > 0);
            e->emitted++;
        }
    }
    return 0;
}
static JSValue cd_aenc_encode(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    struct cd_enc *e = cd_enc_of(t, 1);
    struct cd_adata *a;
    if (!e)
        return JS_UNDEFINED;
    if (e->state != 1)
        return cd_throw_dom(ctx, "InvalidStateError",
                            "encoder not configured");
    a = argc >= 1 ? cd_adata_of(argv[0]) : 0;
    if (!a || a->closed)
        return JS_ThrowTypeError(ctx, "AudioData");
    if (a->rate != e->rate || a->channels != e->channels) {
        cd_enc_fail(e, "EncodingError",
                    "AudioData rate/channels do not "
                    "match config");
        return JS_UNDEFINED;
    }
    if (!e->have_base) {
        e->base_ts = a->ts_us;
        e->have_base = 1;
        e->emitted = 0;
    }
    if (cd_aenc_feed(e, a->pcm, a->frames) != 0)
        cd_enc_fail(e, "EncodingError", "encode failed");
    return JS_UNDEFINED;
}
static JSValue cd_enc_flush(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv,
                            int magic)
{
    struct cd_enc *e = cd_enc_of(t, magic);
    (void)argc;
    (void)argv;
    if (!e || e->state != 1)
        return cd_promise_value(
            ctx,
            cd_dom_error(ctx, "InvalidStateError",
                         "encoder not configured"),
            1);
    if (!magic) {
        e->force_key = 1;   /* next frame is a keyframe */
    } else {
        if (e->alen > 0) {
            /* zero-pad the partial frame */
            int pad = e->frame_samples - e->alen;
            short *zeros = calloc(
                (size_t)pad * e->channels, sizeof(short));
            if (!zeros)
                return JS_ThrowOutOfMemory(ctx);
            if (!e->have_base) {
                e->base_ts = 0;
                e->have_base = 1;
                e->emitted = 0;
            }
            if (cd_aenc_feed(e, zeros, pad) != 0) {
                free(zeros);
                cd_enc_fail(e, "EncodingError",
                            "flush failed");
                return cd_promise_value(
                    ctx,
                    cd_dom_error(ctx, "EncodingError",
                                 "flush failed"),
                    1);
            }
            free(zeros);
        }
        {
            unsigned char out[8192], desc[64];
            int out_len = 0, desc_len = 0;
            if (enc_audio_flush(&e->ae, out,
                                (int)sizeof out, &out_len,
                                desc, &desc_len) == 0 &&
                out_len > 0) {
                double ts = e->base_ts +
                            (double)e->emitted *
                                e->frame_samples *
                                1000000.0 / e->rate;
                double dur = (double)e->frame_samples *
                             1000000.0 / e->rate;
                cd_enc_emit(e, 1, out, out_len, 1, ts, dur,
                            desc, desc_len, desc_len > 0);
                e->emitted++;
            }
        }
        e->have_base = 0;
        e->emitted = 0;
    }
    return cd_promise_value(ctx, JS_UNDEFINED, 0);
}
static JSValue cd_enc_reset_close(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv,
                                  int magic)
{
    struct cd_enc *e = cd_enc_of(t, magic >> 1);
    (void)ctx;
    (void)argc;
    (void)argv;
    if (e) {
        cd_enc_teardown(e, 0);
        e->state = (magic & 1) ? 2 : 0;
    }
    return JS_UNDEFINED;
}
static JSValue cd_enc_get_state(JSContext *ctx,
                                JSValueConst t, int magic)
{
    struct cd_enc *e = cd_enc_of(t, magic);
    if (!e)
        return JS_UNDEFINED;
    return JS_NewString(ctx, e->state == 2 ? "closed"
                             : e->state == 1
                                 ? "configured"
                                 : "unconfigured");
}
static const JSCFunctionListEntry cd_venc_proto[] = {
    JS_CGETSET_MAGIC_DEF("state", cd_enc_get_state, 0, 0),
    JS_CGETSET_DEF("encodeQueueSize", cd_dec_get_queue, 0),
    JS_CFUNC_MAGIC_DEF("configure", 1, cd_enc_configure, 0),
    JS_CFUNC_DEF("encode", 2, cd_venc_encode),
    JS_CFUNC_MAGIC_DEF("flush", 0, cd_enc_flush, 0),
    JS_CFUNC_MAGIC_DEF("reset", 0, cd_enc_reset_close, 0),
    JS_CFUNC_MAGIC_DEF("close", 0, cd_enc_reset_close, 1),
};
static const JSCFunctionListEntry cd_aenc_proto[] = {
    JS_CGETSET_MAGIC_DEF("state", cd_enc_get_state, 0, 1),
    JS_CGETSET_DEF("encodeQueueSize", cd_dec_get_queue, 0),
    JS_CFUNC_MAGIC_DEF("configure", 1, cd_enc_configure, 1),
    JS_CFUNC_DEF("encode", 1, cd_aenc_encode),
    JS_CFUNC_MAGIC_DEF("flush", 0, cd_enc_flush, 1),
    JS_CFUNC_MAGIC_DEF("reset", 0, cd_enc_reset_close, 2),
    JS_CFUNC_MAGIC_DEF("close", 0, cd_enc_reset_close, 3),
};

/* ---------- ImageDecoder ---------- */
struct cd_imgdec {
    unsigned int *argb; /* nframes * w*h */
    int w, h, nframes, loop;
    int delays[CD_IMG_MAX_FRAMES];
    int closed;
    char type[32];
};
static void cd_imgdec_finalizer(JSRuntime *rt, JSValue v)
{
    struct cd_imgdec *d = JS_GetOpaque(v, g_cd_imgdec_id);
    (void)rt;
    if (d) {
        free(d->argb);
        free(d);
    }
}
static int cd_img_type_ok(const char *type)
{
    return !strcmp(type, "image/png") ||
           !strcmp(type, "image/jpeg") ||
           !strcmp(type, "image/gif") ||
           !strcmp(type, "image/webp");
}
static JSValue cd_imgdec_ctor(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    char type[32] = "";
    JSValue data;
    unsigned char *bytes = 0;
    int blen = 0, rc;
    struct cd_imgdec *d;
    JSValue o;
    (void)t;
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(ctx, "ImageDecoder(init)");
    cd_prop_str(ctx, argv[0], "type", type,
                (int)sizeof type);
    if (!cd_img_type_ok(type))
        return cd_throw_dom(ctx, "NotSupportedError",
                            "unsupported image type");
    data = JS_GetPropertyStr(ctx, argv[0], "data");
    if (cd_buffer_copy(ctx, data, &bytes, &blen) != 0) {
        JS_FreeValue(ctx, data);
        return JS_ThrowTypeError(ctx, "data required");
    }
    JS_FreeValue(ctx, data);
    d = calloc(1, sizeof *d);
    if (!d) {
        free(bytes);
        return JS_ThrowOutOfMemory(ctx);
    }
    cd_scopy(d->type, type, (int)sizeof d->type);
    /* total pixel budget across frames (JS arena is
       16 MiB): allocate the budget once, frames share
       it; per-frame cap is the whole budget. */
    d->argb = malloc((size_t)CD_IMG_MAX_PX * 4);
    if (!d->argb) {
        free(bytes);
        free(d);
        return JS_ThrowOutOfMemory(ctx);
    }
    rc = cd_img_decode(bytes, blen, d->argb, CD_IMG_MAX_PX,
                       CD_IMG_MAX_FRAMES, d->delays, &d->w,
                       &d->h, &d->nframes, &d->loop);
    free(bytes);
    if (rc != 0) {
        free(d->argb);
        free(d);
        return cd_throw_dom(
            ctx, rc == -4 ? "NotSupportedError"
                          : "EncodingError",
            rc == -4 ? "image over size/frame cap"
                     : "image decode failed");
    }
    /* shrink to the frames actually decoded */
    {
        unsigned int *small = malloc(
            (size_t)d->w * d->h * d->nframes * 4);
        if (small) {
            memcpy(small, d->argb,
                   (size_t)d->w * d->h * d->nframes * 4);
            free(d->argb);
            d->argb = small;
        }
    }
    o = JS_NewObjectClass(ctx, g_cd_imgdec_id);
    JS_SetOpaque(o, d);
    return o;
}
static struct cd_imgdec *cd_imgdec_of(JSValueConst t)
{
    return JS_GetOpaque(t, g_cd_imgdec_id);
}
static JSValue cd_imgdec_get_type(JSContext *ctx,
                                  JSValueConst t)
{
    struct cd_imgdec *d = cd_imgdec_of(t);
    
    return JS_NewString(ctx, d ? d->type : "");
}
static JSValue cd_imgdec_get_complete(JSContext *ctx,
                                      JSValueConst t)
{
    struct cd_imgdec *d = cd_imgdec_of(t);
    
    return cd_promise_value(
        ctx, JS_NewBool(ctx, d && !d->closed), 0);
}
static JSValue cd_imgdec_get_tracks(JSContext *ctx,
                                    JSValueConst t)
{
    struct cd_imgdec *d = cd_imgdec_of(t);
    JSValue o, track;
    
    o = JS_NewObject(ctx);
    track = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, track, "frameCount",
                      JS_NewInt32(ctx, d ? d->nframes : 0));
    JS_SetPropertyStr(
        ctx, track, "repetitionCount",
        JS_NewFloat64(ctx, d && d->loop >= 0
                               ? d->loop
                               : 1.0 / 0.0));
    JS_SetPropertyStr(
        ctx, track, "animated",
        JS_NewBool(ctx, d && d->nframes > 1));
    JS_SetPropertyStr(ctx, track, "selected",
                      JS_NewBool(ctx, 1));
    JS_SetPropertyStr(ctx, o, "selectedTrack", track);
    JS_SetPropertyStr(ctx, o, "ready",
                      cd_promise_value(ctx, JS_UNDEFINED,
                                       0));
    JS_SetPropertyStr(ctx, o, "length",
                      JS_NewInt32(ctx, 1));
    return o;
}
static JSValue cd_imgdec_decode(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    struct cd_imgdec *d = cd_imgdec_of(t);
    int idx = 0, i;
    struct cd_frame *f;
    JSValue o;
    if (!d || d->closed)
        return cd_promise_value(
            ctx,
            cd_dom_error(ctx, "InvalidStateError",
                         "decoder is closed"),
            1);
    if (argc >= 1 && JS_IsObject(argv[0]))
        cd_prop_int(ctx, argv[0], "frameIndex", &idx);
    if (idx < 0 || idx >= d->nframes)
        return cd_promise_value(
            ctx,
            cd_dom_error(ctx, "RangeError",
                         "frameIndex out of range"),
            1);
    f = cd_frame_new(d->w, d->h);
    if (!f)
        return cd_promise_value(
            ctx, cd_dom_error(ctx, "EncodingError", "oom"),
            1);
    for (i = 0; i < d->w * d->h; i++) {
        unsigned int v =
            d->argb[idx * d->w * d->h + i];
        f->rgba[i * 4 + 0] =
            (unsigned char)((v >> 16) & 0xFF);
        f->rgba[i * 4 + 1] =
            (unsigned char)((v >> 8) & 0xFF);
        f->rgba[i * 4 + 2] = (unsigned char)(v & 0xFF);
        f->rgba[i * 4 + 3] =
            (unsigned char)((v >> 24) & 0xFF);
    }
    f->dur_us = (double)d->delays[idx] * 1000.0;
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "image",
                      cd_frame_wrap(ctx, f));
    JS_SetPropertyStr(ctx, o, "complete",
                      JS_NewBool(ctx, 1));
    return cd_promise_value(ctx, o, 0);
}
static JSValue cd_imgdec_reset(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    (void)ctx; (void)t; 
    return JS_UNDEFINED; /* eager decode: nothing queued */
}
static JSValue cd_imgdec_close(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    struct cd_imgdec *d = cd_imgdec_of(t);
    
    if (d && !d->closed) {
        d->closed = 1;
        free(d->argb);
        d->argb = 0;
    }
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry cd_imgdec_proto[] = {
    JS_CGETSET_DEF("type", cd_imgdec_get_type, 0),
    JS_CGETSET_DEF("complete", cd_imgdec_get_complete, 0),
    JS_CGETSET_DEF("tracks", cd_imgdec_get_tracks, 0),
    JS_CFUNC_DEF("decode", 1, cd_imgdec_decode),
    JS_CFUNC_DEF("reset", 0, cd_imgdec_reset),
    JS_CFUNC_DEF("close", 0, cd_imgdec_close),
};
static JSValue cd_imgdec_is_type(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    const char *s;
    int ok = 0;
    (void)t;
    if (argc >= 1 && (s = JS_ToCString(ctx, argv[0]))) {
        ok = cd_img_type_ok(s);
        JS_FreeCString(ctx, s);
    }
    return cd_promise_value(ctx, JS_NewBool(ctx, ok), 0);
}

/* ---------- install / teardown ---------- */
static void cd_install_class(JSContext *ctx, JSRuntime *rt,
                             JSClassID *id, const char *name,
                             JSClassFinalizer *fin,
                             const JSCFunctionListEntry *funcs,
                             int nfuncs, JSValue *proto_out)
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
    JS_SetClassProto(ctx, *id, JS_DupValue(ctx, proto));
    *proto_out = proto;
}
static JSValue cd_make_ctor(JSContext *ctx, const char *name,
                            JSCFunction *fn, int magic,
                            JSValue proto)
{
    JSValue ctor;
    if (magic >= 0)
        ctor = JS_NewCFunctionMagic(
            ctx, (JSCFunctionMagic *)fn, name, 1,
            JS_CFUNC_constructor_magic, magic);
    else
        ctor = JS_NewCFunction2(ctx, fn, name, 1,
                                JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, proto));
    return ctor;
}
#define CD_NFUNC(a) ((int)(sizeof(a) / sizeof((a)[0])))
void codecs_install(JSContext *ctx, JSValue glob)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSValue proto, ctor;
    cd_install_class(ctx, rt, &g_cd_frame_id, "VideoFrame",
                     cd_frame_finalizer, cd_frame_proto,
                     CD_NFUNC(cd_frame_proto), &proto);
    JS_SetPropertyStr(ctx, glob, "VideoFrame",
                      cd_make_ctor(ctx, "VideoFrame",
                                   cd_frame_ctor, -1,
                                   proto));
    JS_FreeValue(ctx, proto);
    cd_install_class(ctx, rt, &g_cd_adata_id, "AudioData",
                     cd_adata_finalizer, cd_adata_proto,
                     CD_NFUNC(cd_adata_proto), &proto);
    JS_SetPropertyStr(ctx, glob, "AudioData",
                      cd_make_ctor(ctx, "AudioData",
                                   cd_adata_ctor, -1,
                                   proto));
    JS_FreeValue(ctx, proto);
    cd_install_class(ctx, rt, &g_cd_vchunk_id,
                     "EncodedVideoChunk",
                     cd_chunk_finalizer, cd_vchunk_proto,
                     CD_NFUNC(cd_vchunk_proto), &proto);
    JS_SetPropertyStr(
        ctx, glob, "EncodedVideoChunk",
        cd_make_ctor(ctx, "EncodedVideoChunk",
                     (JSCFunction *)cd_chunk_ctor, 0,
                     proto));
    JS_FreeValue(ctx, proto);
    cd_install_class(ctx, rt, &g_cd_achunk_id,
                     "EncodedAudioChunk",
                     cd_chunk_finalizer, cd_achunk_proto,
                     CD_NFUNC(cd_achunk_proto), &proto);
    JS_SetPropertyStr(
        ctx, glob, "EncodedAudioChunk",
        cd_make_ctor(ctx, "EncodedAudioChunk",
                     (JSCFunction *)cd_chunk_ctor, 1,
                     proto));
    JS_FreeValue(ctx, proto);
    cd_install_class(ctx, rt, &g_cd_vdec_id, "VideoDecoder",
                     cd_dec_finalizer, cd_vdec_proto,
                     CD_NFUNC(cd_vdec_proto), &proto);
    ctor = cd_make_ctor(ctx, "VideoDecoder",
                        (JSCFunction *)cd_dec_ctor, 0,
                        proto);
    JS_SetPropertyStr(
        ctx, ctor, "isConfigSupported",
        JS_NewCFunctionMagic(ctx, cd_dec_is_supported,
                             "isConfigSupported", 1,
                             JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(ctx, glob, "VideoDecoder", ctor);
    JS_FreeValue(ctx, proto);
    cd_install_class(ctx, rt, &g_cd_adec_id, "AudioDecoder",
                     cd_dec_finalizer, cd_adec_proto,
                     CD_NFUNC(cd_adec_proto), &proto);
    ctor = cd_make_ctor(ctx, "AudioDecoder",
                        (JSCFunction *)cd_dec_ctor, 1,
                        proto);
    JS_SetPropertyStr(
        ctx, ctor, "isConfigSupported",
        JS_NewCFunctionMagic(ctx, cd_dec_is_supported,
                             "isConfigSupported", 1,
                             JS_CFUNC_generic_magic, 1));
    JS_SetPropertyStr(ctx, glob, "AudioDecoder", ctor);
    JS_FreeValue(ctx, proto);
    cd_install_class(ctx, rt, &g_cd_venc_id, "VideoEncoder",
                     cd_enc_finalizer, cd_venc_proto,
                     CD_NFUNC(cd_venc_proto), &proto);
    ctor = cd_make_ctor(ctx, "VideoEncoder",
                        (JSCFunction *)cd_enc_ctor, 0,
                        proto);
    JS_SetPropertyStr(
        ctx, ctor, "isConfigSupported",
        JS_NewCFunctionMagic(ctx, cd_dec_is_supported,
                             "isConfigSupported", 1,
                             JS_CFUNC_generic_magic, 2));
    JS_SetPropertyStr(ctx, glob, "VideoEncoder", ctor);
    JS_FreeValue(ctx, proto);
    cd_install_class(ctx, rt, &g_cd_aenc_id, "AudioEncoder",
                     cd_enc_finalizer, cd_aenc_proto,
                     CD_NFUNC(cd_aenc_proto), &proto);
    ctor = cd_make_ctor(ctx, "AudioEncoder",
                        (JSCFunction *)cd_enc_ctor, 1,
                        proto);
    JS_SetPropertyStr(
        ctx, ctor, "isConfigSupported",
        JS_NewCFunctionMagic(ctx, cd_dec_is_supported,
                             "isConfigSupported", 1,
                             JS_CFUNC_generic_magic, 3));
    JS_SetPropertyStr(ctx, glob, "AudioEncoder", ctor);
    JS_FreeValue(ctx, proto);
    cd_install_class(ctx, rt, &g_cd_imgdec_id,
                     "ImageDecoder", cd_imgdec_finalizer,
                     cd_imgdec_proto,
                     CD_NFUNC(cd_imgdec_proto), &proto);
    ctor = cd_make_ctor(ctx, "ImageDecoder",
                        cd_imgdec_ctor, -1, proto);
    JS_SetPropertyStr(
        ctx, ctor, "isTypeSupported",
        JS_NewCFunction(ctx, cd_imgdec_is_type,
                        "isTypeSupported", 1));
    JS_SetPropertyStr(ctx, glob, "ImageDecoder", ctor);
    JS_FreeValue(ctx, proto);
    js_host_marker("codecs install");
}
void codecs_end_page(void)
{
    int i;
    for (i = 0; i < CD_MAX_DECODERS; i++) {
        struct cd_dec *d = g_cd_decs[i];
        if (!d)
            continue;
        /* release borrowed slots so the next page (or a
           <video>) can claim them; the JS objects die
           with the page context. */
        if (!d->audio && d->slot >= 0)
            cd_vdec_release(d->kind, d->slot);
        d->slot = -1;
        d->state = 2;
    }
    for (i = 0; i < CD_MAX_ENCODERS; i++) {
        struct cd_enc *e = g_cd_encs[i];
        if (!e)
            continue;
        cd_enc_teardown(e, 0);
        e->state = 2;
    }
}
