/* msession.c - MSESSION-S1: Media Session +
 * Document Picture-in-Picture subset, JS side.
 * System media card (notification shade + lock
 * screen, shared with the native music app) and
 * the floating PiP window live in ui.c.
 *
 * MediaSession: metadata (MediaMetadata title /
 * artist / album / artwork), playbackState,
 * setActionHandler for play/pause/stop/
 * seekbackward/seekforward/seekto/previoustrack/
 * nexttrack, setPositionState with spec-shaped
 * validation.  System buttons on the shade/lock
 * media card dispatch to the page handler with
 * MediaSessionActionDetails {action, seekOffset,
 * seekTime, fastSeek}; progress-bar tap sends
 * seekto.  No handler = no-op (stated; the page
 * owns playback, we never auto-drive its media
 * elements).  Artwork URLs are retained on the
 * metadata object; the card shows an initial
 * tile (artwork fetch/render not done, stated).
 * setCameraActive/setMicrophoneActive absent.
 *
 * Document PiP: documentPictureInPicture.
 * requestWindow({width,height}) opens a floating
 * overlay window (clamped 240..480 x 180..360,
 * stated) and resolves a PictureInPictureWindow
 * {document, close, closed, width, height,
 * addEventListener pagehide/resize, onpagehide}.
 * document.body.appendChild(el) MOVES the element
 * out of the page (detached + relayout); the
 * overlay renders moved subtrees as live text
 * flow, or the video frame when the subtree
 * holds a <video> (stated subset: no CSS layout
 * inside the PiP window).  enterpictureinpicture
 * fires on documentPictureInPicture with .window;
 * closing (X button, close(), page teardown, or
 * a second requestWindow replacing it) fires
 * pagehide on the PiP window; moved elements stay
 * detached until the page moves them back (spec
 * shape).  Coexistence with <video> PiP
 * (MEDIA-S3): separate overlays, Document PiP
 * paints above; both may be open (stated).
 * Secure context required for requestWindow
 * (stated); no user-activation gate (stated,
 * same as PAY/CLIP/WEBUSB).
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "quickjs.h"

typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long long u64;

extern void js_host_marker(const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);
extern u64 js_host_millis(void);
extern int js_element_node(JSContext *ctx, JSValueConst v);
static void ms_noop_burst(void *arg) { (void)arg; }

/* ui.c host bridge.
 * msession_host_update: push session state to the
 * system media card.  state 0 none 1 playing
 * 2 paused; pos/dur in ms (-1 = unset); rate
 * milli (1000 = 1.0).
 * msession_host_event: poll queued system-button
 * actions: returns action index 0..7 or -1;
 * *arg_ms = seekOffset ms (seekback/fwd) or
 * seekTime ms (seekto).
 * dpip_host: mode 0 open (w,h), 2 close;
 * dpip_host_move(node): move element into PiP;
 * dpip_host_event: 1 = X close tapped. */
extern void msession_host_update(const char *title,
                                 const char *artist,
                                 const char *album,
                                 int state, int pos_ms,
                                 int dur_ms, int rate_milli);
extern int msession_host_event(int *arg_ms);
extern void msession_host_clear(void);
extern int dpip_host(int mode, int w, int h);
extern int dpip_host_move(int node);
extern int dpip_host_event(void);
extern void dpip_host_text(const char *text);

#define MS_NACTIONS 8
static const char *MS_ACTIONS[MS_NACTIONS] = {
    "play", "pause", "stop", "seekbackward",
    "seekforward", "seekto", "previoustrack",
    "nexttrack",
};

struct ms_state {
    JSContext *ctx;
    char origin[320];
    int secure;
    /* media session */
    JSValue session_obj;
    JSValue metadata;      /* MediaMetadata or null */
    char title[160], artist[160], album[160];
    int playback;          /* 0 none 1 playing 2 paused */
    int pos_ms, dur_ms, rate_milli; /* -1 unset */
    JSValue handlers[MS_NACTIONS];
    /* document PiP */
    JSValue dpip_obj;      /* documentPictureInPicture */
    JSValue pip_win;       /* open window or undefined */
    JSValue pip_doc;
    JSValue pip_body;
    int pip_w, pip_h;
    JSValue enter_handler; /* onenterpictureinpicture */
    JSValue enter_listen[4];
    int n_enter_listen;
    JSValue pagehide_listen[4];
    int n_pagehide_listen;
    char pip_text[512];    /* body.textContent subset */
};
static struct ms_state g_ms;

static JSClassID cls_msession, cls_metadata, cls_dpip,
    cls_pipwin, cls_pipdoc, cls_pipbody;

static void ms_marker(const char *what, long a)
{
    char buf[96];
    snprintf(buf, sizeof buf, "MSESSION %s %ld", what, a);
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
static JSValue ms_dom_error(JSContext *ctx,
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
static JSValue ms_promise(JSContext *ctx, JSValue val,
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
static void set_str(JSContext *ctx, JSValue o,
                    const char *k, const char *v)
{
    JS_SetPropertyStr(ctx, o, k,
                      JS_NewString(ctx, v ? v : ""));
}
static int get_str(JSContext *ctx, JSValueConst o,
                   const char *k, char *buf, int cap)
{
    JSValue v = JS_GetPropertyStr(ctx, o, k);
    const char *s;
    int ok = 0;
    if (JS_IsString(v)) {
        s = JS_ToCString(ctx, v);
        if (s) {
            scopy(buf, s, cap);
            JS_FreeCString(ctx, s);
            ok = 1;
        }
    }
    JS_FreeValue(ctx, v);
    return ok;
}
static void push_host(void)
{
    msession_host_update(g_ms.title, g_ms.artist,
                         g_ms.album, g_ms.playback,
                         g_ms.pos_ms, g_ms.dur_ms,
                         g_ms.rate_milli);
}

/* ================= MediaMetadata ================= */
static JSValue metadata_ctor(JSContext *ctx,
                             JSValueConst new_target,
                             int argc, JSValueConst *argv)
{
    JSValue o, art;
    char buf[160];
    (void)new_target;
    o = JS_NewObjectClass(ctx, cls_metadata);
    JS_SetOpaque(o, (void *)1); /* class-check sentinel */
    set_str(ctx, o, "title", "");
    set_str(ctx, o, "artist", "");
    set_str(ctx, o, "album", "");
    JS_SetPropertyStr(ctx, o, "artwork",
                      JS_NewArray(ctx));
    if (argc >= 1 && JS_IsObject(argv[0])) {
        if (get_str(ctx, argv[0], "title", buf, sizeof buf))
            set_str(ctx, o, "title", buf);
        if (get_str(ctx, argv[0], "artist", buf, sizeof buf))
            set_str(ctx, o, "artist", buf);
        if (get_str(ctx, argv[0], "album", buf, sizeof buf))
            set_str(ctx, o, "album", buf);
        art = JS_GetPropertyStr(ctx, argv[0], "artwork");
        if (JS_IsArray(ctx, art)) {
            /* retain entries (src/sizes/type) verbatim;
               card renders an initial tile (stated) */
            JSValue copy = JS_NewArray(ctx);
            JSValue lv = JS_GetPropertyStr(ctx, art,
                                           "length");
            int32_t n = 0, i;
            JS_ToInt32(ctx, &n, lv);
            JS_FreeValue(ctx, lv);
            for (i = 0; i < n && i < 8; i++) {
                JSValue e = JS_GetPropertyUint32(
                    ctx, art, (uint32_t)i);
                JS_SetPropertyUint32(ctx, copy,
                                     (uint32_t)i, e);
            }
            JS_SetPropertyStr(ctx, o, "artwork", copy);
        }
        JS_FreeValue(ctx, art);
    }
    return o;
}

/* ================= MediaSession ================= */
static JSValue ms_get_metadata(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_DupValue(ctx, g_ms.metadata);
}
static JSValue ms_set_metadata(JSContext *ctx,
                               JSValueConst this_val,
                               JSValueConst val)
{
    (void)this_val;
    if (JS_IsNull(val) || JS_IsUndefined(val)) {
        JS_FreeValue(ctx, g_ms.metadata);
        g_ms.metadata = JS_NULL;
        g_ms.title[0] = g_ms.artist[0] = g_ms.album[0] = 0;
        push_host();
        ms_marker("metadata-clear", 1);
        return JS_UNDEFINED;
    }
    if (!JS_GetOpaque(val, cls_metadata))
        return JS_ThrowTypeError(
            ctx, "metadata must be MediaMetadata or null");
    JS_FreeValue(ctx, g_ms.metadata);
    g_ms.metadata = JS_DupValue(ctx, val);
    get_str(ctx, val, "title", g_ms.title,
            sizeof g_ms.title);
    get_str(ctx, val, "artist", g_ms.artist,
            sizeof g_ms.artist);
    get_str(ctx, val, "album", g_ms.album,
            sizeof g_ms.album);
    push_host();
    ms_marker("metadata", (long)strlen(g_ms.title));
    return JS_UNDEFINED;
}
static JSValue ms_get_playback(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_NewString(ctx, g_ms.playback == 1
                                 ? "playing"
                                 : g_ms.playback == 2
                                       ? "paused"
                                       : "none");
}
static JSValue ms_set_playback(JSContext *ctx,
                               JSValueConst this_val,
                               JSValueConst val)
{
    const char *s;
    (void)this_val;
    if (!JS_IsString(val))
        return JS_ThrowTypeError(
            ctx, "playbackState must be a string");
    s = JS_ToCString(ctx, val);
    if (s && !strcmp(s, "playing"))
        g_ms.playback = 1;
    else if (s && !strcmp(s, "paused"))
        g_ms.playback = 2;
    else if (s && !strcmp(s, "none"))
        g_ms.playback = 0;
    else {
        if (s) JS_FreeCString(ctx, s);
        return JS_ThrowTypeError(
            ctx, "playbackState: none/playing/paused");
    }
    JS_FreeCString(ctx, s);
    push_host();
    ms_marker("playback", g_ms.playback);
    return JS_UNDEFINED;
}
static JSValue ms_set_action(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    const char *s;
    int i;
    (void)this_val;
    if (argc < 1 || !JS_IsString(argv[0]))
        return JS_ThrowTypeError(ctx, "action required");
    s = JS_ToCString(ctx, argv[0]);
    for (i = 0; i < MS_NACTIONS; i++)
        if (s && !strcmp(s, MS_ACTIONS[i]))
            break;
    if (s) JS_FreeCString(ctx, s);
    if (i >= MS_NACTIONS)
        return JS_ThrowTypeError(
            ctx, "unknown media session action");
    if (argc < 2 || JS_IsNull(argv[1]) ||
        JS_IsUndefined(argv[1])) {
        JS_FreeValue(ctx, g_ms.handlers[i]);
        g_ms.handlers[i] = JS_UNDEFINED;
        ms_marker("handler-clear", i);
        return JS_UNDEFINED;
    }
    if (!JS_IsFunction(ctx, argv[1]))
        return JS_ThrowTypeError(
            ctx, "handler must be a function or null");
    JS_FreeValue(ctx, g_ms.handlers[i]);
    g_ms.handlers[i] = JS_DupValue(ctx, argv[1]);
    ms_marker("handler", i);
    return JS_UNDEFINED;
}
static int get_num(JSContext *ctx, JSValueConst o,
                   const char *k, double *out)
{
    JSValue v = JS_GetPropertyStr(ctx, o, k);
    int ok = JS_IsNumber(v);
    if (ok)
        JS_ToFloat64(ctx, out, v);
    JS_FreeValue(ctx, v);
    return ok;
}
static JSValue ms_set_position(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    double dur = -1, pos = 0, rate = 1;
    (void)this_val;
    if (argc < 1 || JS_IsUndefined(argv[0]) ||
        JS_IsNull(argv[0])) {
        g_ms.pos_ms = g_ms.dur_ms = -1;
        g_ms.rate_milli = 1000;
        push_host();
        ms_marker("position-clear", 1);
        return JS_UNDEFINED;
    }
    if (!JS_IsObject(argv[0]))
        return JS_ThrowTypeError(
            ctx, "position state must be an object");
    if (!get_num(ctx, argv[0], "duration", &dur) ||
        isnan(dur) || dur < 0)
        return JS_ThrowTypeError(
            ctx, "duration must be a non-negative number");
    if (get_num(ctx, argv[0], "position", &pos) &&
        (isnan(pos) || pos < 0 || pos > dur))
        return JS_ThrowTypeError(
            ctx, "position out of range");
    if (get_num(ctx, argv[0], "playbackRate", &rate) &&
        (isnan(rate) || rate == 0))
        return JS_ThrowTypeError(
            ctx, "playbackRate must be non-zero");
    g_ms.dur_ms = (int)(dur * 1000.0 + 0.5);
    g_ms.pos_ms = (int)(pos * 1000.0 + 0.5);
    g_ms.rate_milli = (int)(rate * 1000.0 +
                            (rate >= 0 ? 0.5 : -0.5));
    push_host();
    ms_marker("position", g_ms.pos_ms);
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry msession_proto[] = {
    JS_CGETSET_DEF("metadata", ms_get_metadata,
                   ms_set_metadata),
    JS_CGETSET_DEF("playbackState", ms_get_playback,
                   ms_set_playback),
    JS_CFUNC_DEF("setActionHandler", 2, ms_set_action),
    JS_CFUNC_DEF("setPositionState", 0, ms_set_position),
};

/* ================= Document PiP ================= */
static void pip_fire_pagehide(JSContext *ctx)
{
    JSValue ev;
    int i;
    if (JS_IsUndefined(g_ms.pip_win))
        return;
    ev = JS_NewObject(ctx);
    set_str(ctx, ev, "type", "pagehide");
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, g_ms.pip_win));
    {
        JSValue h = JS_GetPropertyStr(ctx, g_ms.pip_win,
                                      "onpagehide");
        if (JS_IsFunction(ctx, h)) {
            JSValue r = JS_Call(ctx, h, g_ms.pip_win,
                                1, &ev);
            JS_FreeValue(ctx, r);
        }
        JS_FreeValue(ctx, h);
    }
    for (i = 0; i < g_ms.n_pagehide_listen; i++) {
        JSValue r = JS_Call(ctx, g_ms.pagehide_listen[i],
                            g_ms.pip_win, 1, &ev);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, ev);
}
static void pip_close_internal(JSContext *ctx, int why)
{
    int i;
    if (JS_IsUndefined(g_ms.pip_win))
        return;
    pip_fire_pagehide(ctx);
    JS_SetPropertyStr(ctx, g_ms.pip_win, "closed",
                      JS_NewBool(ctx, 1));
    JS_FreeValue(ctx, g_ms.pip_win);
    JS_FreeValue(ctx, g_ms.pip_doc);
    JS_FreeValue(ctx, g_ms.pip_body);
    g_ms.pip_win = g_ms.pip_doc = g_ms.pip_body =
        JS_UNDEFINED;
    for (i = 0; i < g_ms.n_pagehide_listen; i++)
        JS_FreeValue(ctx, g_ms.pagehide_listen[i]);
    g_ms.n_pagehide_listen = 0;
    g_ms.pip_text[0] = 0;
    dpip_host(2, 0, 0);
    ms_marker("dpip-close", why);
    /* no js_burst_call here: close() runs inside JS
       execution and re-entering the burst pump
       crashes (DEVICE-S1 lesson); microtasks pump
       on the next tick */
}
static JSValue pipwin_close(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    pip_close_internal(ctx, 1);
    return JS_UNDEFINED;
}
static JSValue pipwin_add_listener(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    const char *s;
    (void)this_val;
    if (argc < 2 || !JS_IsString(argv[0]) ||
        !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    s = JS_ToCString(ctx, argv[0]);
    if (s && !strcmp(s, "pagehide") &&
        g_ms.n_pagehide_listen < 4)
        g_ms.pagehide_listen[g_ms.n_pagehide_listen++] =
            JS_DupValue(ctx, argv[1]);
    /* resize: window is fixed-size (stated), never
       fires; listener accepted and dropped */
    if (s) JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
static JSValue pipwin_remove_listener(JSContext *ctx,
                                      JSValueConst this_val,
                                      int argc,
                                      JSValueConst *argv)
{
    int i;
    (void)this_val; (void)argc;
    for (i = 0; i < g_ms.n_pagehide_listen; i++)
        if (argc >= 2 &&
            JS_VALUE_GET_PTR(g_ms.pagehide_listen[i]) ==
                JS_VALUE_GET_PTR(argv[1])) {
            JS_FreeValue(ctx, g_ms.pagehide_listen[i]);
            g_ms.pagehide_listen[i] =
                g_ms.pagehide_listen[--g_ms.n_pagehide_listen];
            break;
        }
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry pipwin_proto[] = {
    JS_CFUNC_DEF("close", 0, pipwin_close),
    JS_CFUNC_DEF("addEventListener", 2,
                 pipwin_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 pipwin_remove_listener),
};
static JSValue pipbody_append(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    int i, moved = 0;
    (void)this_val;
    for (i = 0; i < argc; i++) {
        int node = js_element_node(ctx, argv[i]);
        if (node >= 0 && dpip_host_move(node) == 0)
            moved++;
    }
    ms_marker("dpip-move", moved);
    return argc >= 1 ? JS_DupValue(ctx, argv[0])
                     : JS_UNDEFINED;
}
static JSValue pipbody_get_text(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_NewString(ctx, g_ms.pip_text);
}
static JSValue pipbody_set_text(JSContext *ctx,
                                JSValueConst this_val,
                               JSValueConst val)
{
    const char *s;
    (void)this_val;
    s = JS_ToCString(ctx, val);
    scopy(g_ms.pip_text, s ? s : "",
          sizeof g_ms.pip_text);
    if (s) JS_FreeCString(ctx, s);
    dpip_host_text(g_ms.pip_text);
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry pipbody_proto[] = {
    JS_CFUNC_DEF("appendChild", 1, pipbody_append),
    JS_CFUNC_DEF("append", 1, pipbody_append),
    JS_CGETSET_DEF("textContent", pipbody_get_text,
                   pipbody_set_text),
};
static JSValue pipdoc_create(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    /* same-realm subset: delegate to the opener
       document.createElement (stated) */
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue doc = JS_GetPropertyStr(ctx, glob, "document");
    JSValue fn = JS_GetPropertyStr(ctx, doc,
                                   "createElement");
    JSValue r = JS_Call(ctx, fn, doc, argc, argv);
    (void)this_val;
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, doc);
    JS_FreeValue(ctx, glob);
    return r;
}
static const JSCFunctionListEntry pipdoc_proto[] = {
    JS_CFUNC_DEF("createElement", 1, pipdoc_create),
};
static JSValue dpip_get_window(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    if (JS_IsUndefined(g_ms.pip_win))
        return JS_NULL;
    return JS_DupValue(ctx, g_ms.pip_win);
}
static JSValue dpip_request(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    int w = 480, h = 360, i;
    JSValue win, doc, body, ev;
    (void)this_val;
    if (!g_ms.secure)
        return ms_promise(
            ctx,
            ms_dom_error(ctx, "NotAllowedError",
                         "secure context required"),
            1);
    if (argc >= 1 && JS_IsObject(argv[0])) {
        double d;
        if (get_num(ctx, argv[0], "width", &d) && d > 0)
            w = (int)d;
        if (get_num(ctx, argv[0], "height", &d) && d > 0)
            h = (int)d;
    }
    if (w < 240) w = 240;
    if (w > 480) w = 480;
    if (h < 180) h = 180;
    if (h > 360) h = 360;
    /* a second requestWindow replaces the open one
       (pagehide on the old, stated) */
    if (!JS_IsUndefined(g_ms.pip_win))
        pip_close_internal(ctx, 2);
    if (dpip_host(0, w, h) != 0)
        return ms_promise(
            ctx,
            ms_dom_error(ctx, "InvalidStateError",
                         "picture-in-picture unavailable"),
            1);
    g_ms.pip_w = w;
    g_ms.pip_h = h;
    body = JS_NewObjectClass(ctx, cls_pipbody);
    doc = JS_NewObjectClass(ctx, cls_pipdoc);
    JS_SetPropertyStr(ctx, doc, "body",
                      JS_DupValue(ctx, body));
    set_str(ctx, doc, "title", "");
    win = JS_NewObjectClass(ctx, cls_pipwin);
    JS_SetPropertyStr(ctx, win, "document",
                      JS_DupValue(ctx, doc));
    JS_SetPropertyStr(ctx, win, "closed",
                      JS_NewBool(ctx, 0));
    JS_SetPropertyStr(ctx, win, "width",
                      JS_NewInt32(ctx, w));
    JS_SetPropertyStr(ctx, win, "height",
                      JS_NewInt32(ctx, h));
    JS_SetPropertyStr(ctx, win, "innerWidth",
                      JS_NewInt32(ctx, w));
    JS_SetPropertyStr(ctx, win, "innerHeight",
                      JS_NewInt32(ctx, h));
    JS_SetPropertyStr(ctx, win, "onpagehide", JS_NULL);
    JS_SetPropertyStr(ctx, win, "onresize", JS_NULL);
    g_ms.pip_win = JS_DupValue(ctx, win);
    g_ms.pip_doc = doc;
    g_ms.pip_body = body;
    ms_marker("dpip-open", w);
    /* enterpictureinpicture on
       documentPictureInPicture */
    ev = JS_NewObject(ctx);
    set_str(ctx, ev, "type", "enterpictureinpicture");
    JS_SetPropertyStr(ctx, ev, "window",
                      JS_DupValue(ctx, win));
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, g_ms.dpip_obj));
    if (JS_IsFunction(ctx, g_ms.enter_handler)) {
        JSValue r = JS_Call(ctx, g_ms.enter_handler,
                            g_ms.dpip_obj, 1, &ev);
        JS_FreeValue(ctx, r);
    }
    for (i = 0; i < g_ms.n_enter_listen; i++) {
        JSValue r = JS_Call(ctx, g_ms.enter_listen[i],
                            g_ms.dpip_obj, 1, &ev);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, ev);
    return ms_promise(ctx, win, 0);
}
static JSValue dpip_add_listener(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    const char *s;
    (void)this_val;
    if (argc < 2 || !JS_IsString(argv[0]) ||
        !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    s = JS_ToCString(ctx, argv[0]);
    if (s && !strcmp(s, "enterpictureinpicture") &&
        g_ms.n_enter_listen < 4)
        g_ms.enter_listen[g_ms.n_enter_listen++] =
            JS_DupValue(ctx, argv[1]);
    if (s) JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
static JSValue dpip_remove_listener(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    int i;
    (void)this_val;
    for (i = 0; i < g_ms.n_enter_listen; i++)
        if (argc >= 2 &&
            JS_VALUE_GET_PTR(g_ms.enter_listen[i]) ==
                JS_VALUE_GET_PTR(argv[1])) {
            JS_FreeValue(ctx, g_ms.enter_listen[i]);
            g_ms.enter_listen[i] =
                g_ms.enter_listen[--g_ms.n_enter_listen];
            break;
        }
    return JS_UNDEFINED;
}
static JSValue dpip_get_onenter(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_DupValue(ctx, g_ms.enter_handler);
}
static JSValue dpip_set_onenter(JSContext *ctx,
                                JSValueConst this_val,
                               JSValueConst val)
{
    (void)this_val;
    JS_FreeValue(ctx, g_ms.enter_handler);
    g_ms.enter_handler =
        JS_IsFunction(ctx, val)
            ? JS_DupValue(ctx, val)
            : JS_NULL;
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry dpip_proto[] = {
    JS_CFUNC_DEF("requestWindow", 0, dpip_request),
    JS_CFUNC_DEF("addEventListener", 2, dpip_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 dpip_remove_listener),
    JS_CGETSET_DEF("window", dpip_get_window, 0),
    JS_CGETSET_DEF("onenterpictureinpicture",
                   dpip_get_onenter, dpip_set_onenter),
};

static JSValue illegal_ctor(JSContext *ctx,
                            JSValueConst new_target,
                            int argc, JSValueConst *argv)
{
    (void)new_target; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}

/* ================= tick / lifecycle ================= */
void msession_tick(void)
{
    JSContext *ctx = g_ms.ctx;
    int arg_ms = 0, act;
    if (!ctx)
        return;
    if (dpip_host_event() == 1 &&
        !JS_IsUndefined(g_ms.pip_win))
        pip_close_internal(ctx, 3); /* X button */
    while ((act = msession_host_event(&arg_ms)) >= 0) {
        JSValue h, det, r;
        if (act >= MS_NACTIONS)
            continue;
        ms_marker("action", act);
        h = g_ms.handlers[act];
        if (!JS_IsFunction(ctx, h)) {
            ms_marker("action-nohandler", act);
            continue;
        }
        det = JS_NewObject(ctx);
        set_str(ctx, det, "action", MS_ACTIONS[act]);
        if (act == 3 || act == 4)
            JS_SetPropertyStr(
                ctx, det, "seekOffset",
                JS_NewFloat64(ctx, arg_ms / 1000.0));
        if (act == 5) {
            JS_SetPropertyStr(
                ctx, det, "seekTime",
                JS_NewFloat64(ctx, arg_ms / 1000.0));
            JS_SetPropertyStr(ctx, det, "fastSeek",
                              JS_NewBool(ctx, 0));
        }
        r = JS_Call(ctx, h, g_ms.session_obj, 1, &det);
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, det);
        js_burst_call(ms_noop_burst, 0);
    }
}
void msession_end_page(void)
{
    JSContext *ctx = g_ms.ctx;
    int i;
    if (ctx) {
        if (!JS_IsUndefined(g_ms.pip_win))
            pip_close_internal(ctx, 4);
        JS_FreeValue(ctx, g_ms.session_obj);
        JS_FreeValue(ctx, g_ms.metadata);
        JS_FreeValue(ctx, g_ms.dpip_obj);
        JS_FreeValue(ctx, g_ms.enter_handler);
        for (i = 0; i < MS_NACTIONS; i++)
            JS_FreeValue(ctx, g_ms.handlers[i]);
        for (i = 0; i < g_ms.n_enter_listen; i++)
            JS_FreeValue(ctx, g_ms.enter_listen[i]);
    }
    msession_host_clear();
    memset(&g_ms, 0, sizeof g_ms);
    g_ms.session_obj = g_ms.metadata = g_ms.dpip_obj =
        g_ms.pip_win = g_ms.pip_doc = g_ms.pip_body =
            g_ms.enter_handler = JS_UNDEFINED;
    for (i = 0; i < MS_NACTIONS; i++)
        g_ms.handlers[i] = JS_UNDEFINED;
    g_ms.pos_ms = g_ms.dur_ms = -1;
    g_ms.rate_milli = 1000;
}
void *msession_live_table(int *size)
{
    *size = (int)sizeof g_ms;
    return &g_ms;
}
static void ms_ensure_classes(JSContext *ctx, JSRuntime *rt)
{
    struct {
        JSClassID *id; const char *name;
        const JSCFunctionListEntry *proto; int nproto;
    } cls[] = {
        { &cls_msession, "MediaSession", msession_proto,
          (int)(sizeof msession_proto /
                sizeof msession_proto[0]) },
        { &cls_metadata, "MediaMetadata", 0, 0 },
        { &cls_dpip, "DocumentPictureInPicture",
          dpip_proto,
          (int)(sizeof dpip_proto / sizeof dpip_proto[0]) },
        { &cls_pipwin, "PictureInPictureWindow",
          pipwin_proto,
          (int)(sizeof pipwin_proto /
                sizeof pipwin_proto[0]) },
        { &cls_pipdoc, "Document", pipdoc_proto,
          (int)(sizeof pipdoc_proto /
                sizeof pipdoc_proto[0]) },
        { &cls_pipbody, "HTMLBodyElement", pipbody_proto,
          (int)(sizeof pipbody_proto /
                sizeof pipbody_proto[0]) },
    };
    int i;
    for (i = 0; i < 6; i++) {
        JSClassDef def;
        JSValue proto;
        if (!*cls[i].id)
            JS_NewClassID(cls[i].id);
        memset(&def, 0, sizeof def);
        def.class_name = cls[i].name;
        JS_NewClass(rt, *cls[i].id, &def);
        proto = JS_NewObject(ctx);
        if (cls[i].proto)
            JS_SetPropertyFunctionList(ctx, proto,
                                       cls[i].proto,
                                       cls[i].nproto);
        JS_SetClassProto(ctx, *cls[i].id, proto);
    }
}
static void install_ctor(JSContext *ctx, JSValue glob,
                         const char *name, JSClassID cid,
                         JSCFunction *fn)
{
    JSValue ctor = JS_NewCFunction2(
        ctx, fn, name, 0, JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_GetClassProto(ctx, cid));
    JS_SetPropertyStr(ctx, glob, name, ctor);
}
void msession_install(JSContext *ctx, JSRuntime *rt,
                      JSValue glob, JSValue nav,
                      const char *url)
{
    int i;
    memset(&g_ms, 0, sizeof g_ms);
    g_ms.ctx = ctx;
    g_ms.session_obj = g_ms.dpip_obj = g_ms.pip_win =
        g_ms.pip_doc = g_ms.pip_body =
            g_ms.enter_handler = JS_UNDEFINED;
    g_ms.metadata = JS_NULL;
    for (i = 0; i < MS_NACTIONS; i++)
        g_ms.handlers[i] = JS_UNDEFINED;
    g_ms.pos_ms = g_ms.dur_ms = -1;
    g_ms.rate_milli = 1000;
    origin_of(url ? url : "", g_ms.origin,
              sizeof g_ms.origin);
    g_ms.secure = url_secure(url);
    ms_ensure_classes(ctx, rt);
    g_ms.session_obj = JS_NewObjectClass(ctx, cls_msession);
    JS_SetPropertyStr(ctx, nav, "mediaSession",
                      JS_DupValue(ctx, g_ms.session_obj));
    g_ms.dpip_obj = JS_NewObjectClass(ctx, cls_dpip);
    JS_SetPropertyStr(ctx, glob, "documentPictureInPicture",
                      JS_DupValue(ctx, g_ms.dpip_obj));
    install_ctor(ctx, glob, "MediaSession", cls_msession,
                 illegal_ctor);
    install_ctor(ctx, glob, "MediaMetadata", cls_metadata,
                 metadata_ctor);
    install_ctor(ctx, glob, "DocumentPictureInPicture",
                 cls_dpip, illegal_ctor);
    install_ctor(ctx, glob, "PictureInPictureWindow",
                 cls_pipwin, illegal_ctor);
    ms_marker("install", g_ms.secure);
}
