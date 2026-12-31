/* clip.c - CLIP-S1: Clipboard + Web Share subset, JS side.
 * The host engine (system clipboard store, per-origin
 * read permission + native prompt, share sheet, notes /
 * mail-draft / share_target targets) lives in ui.c;
 * this file owns the JS surface:
 *
 *  - navigator.clipboard.readText/writeText/read/write
 *    + ClipboardItem (text/plain and image/png subset,
 *    Blob or string values; Promise values are a stated
 *    subset limit and reject NotSupportedError).
 *    ClipboardItem.supports() answers for the two types.
 *  - Secure context only (https or
 *    localhost/127.0.0.1/[::1]): insecure origins reject
 *    NotAllowedError.  Write is granted in a secure
 *    context (transient activation is not modelled,
 *    stated); read needs the per-origin permission -
 *    prompt shows the native dialog, the decision
 *    persists (ui.c kv).  DEVICE-S1 permissions.query
 *    "clipboard-read"/"clipboard-write" reflect the
 *    same store.
 *  - clipboardchange on navigator.clipboard (and
 *    document, compat) fires when the system clipboard
 *    sequence changes, including this page's own writes
 *    (stated) and native-app copies.
 *  - navigator.share/canShare: title/text/url subset.
 *    files are not supported (canShare false, share
 *    rejects TypeError, stated).  share() opens the
 *    system share sheet (记事本 / 邮箱 / 复制链接|文本 /
 *    installed share_target PWAs); choosing resolves,
 *    取消 rejects AbortError.  Transient activation is
 *    not modelled (stated).
 *  - document.execCommand copy/cut/paste/selectAll
 *    subset over the focused field selection
 *    (element.focus/select/setSelectionRange in
 *    jsrun.c); queryCommandSupported answers for those.
 *    paste reads the system clipboard synchronously
 *    (legacy shape, stated) and needs no read prompt.
 *
 * Caps (stated): clipboard text <= 4096 B, image/png
 * <= 64 KiB, one ClipboardItem per write (first item
 * wins).  Text persists across reboot (ui.c kv);
 * the image is memory-only.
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
static void clip_noop_burst(void *arg) { (void)arg; }

/* jsrun.c bridges */
extern int js_blob_bytes(JSValueConst v,
                         const unsigned char **data,
                         size_t *len, char *type, int tcap);
extern JSValue js_blob_make(JSContext *ctx,
                            const unsigned char *data,
                            size_t len, const char *type);
extern int js_sel_info(char *buf, int cap, int *sel0,
                       int *sel1);
extern int js_sel_replace(const char *text);

/* ui.c host bridge */
extern int clip_host_seq(void);
extern int clip_host_set_text(const char *text,
                              const char *origin);
extern int clip_host_get_text(char *buf, int cap);
extern int clip_host_set_image(const unsigned char *png,
                               int len, const char *origin);
extern int clip_host_get_image(unsigned char *buf, int cap);
extern int clip_host_has_image(void);
extern int clip_host_read_perm(const char *origin);
extern int clip_host_read_request(const char *origin);
extern int clip_host_prompt_result(void);
extern int clip_host_share_open(const char *title,
                                const char *text,
                                const char *url,
                                const char *origin);
extern int clip_host_share_result(void);

#define CLIP_TEXT_MAX 4096
#define CLIP_IMG_MAX (64 * 1024)

struct clip_state {
    JSContext *ctx;
    char origin[320];
    char page_url[512];
    int secure;
    int last_seq;
    JSValue clipboard;   /* navigator.clipboard object */
    JSValue document;    /* for clipboardchange compat */
    JSValue read_resolve; /* pending read/readText */
    JSValue read_reject;
    int read_kind;       /* 1 text 2 items */
    JSValue share_resolve;
    JSValue share_reject;
};
static struct clip_state g_clip;

static void clip_marker(const char *what, long a)
{
    char buf[96];
    snprintf(buf, sizeof buf, "CLIP %s %ld", what, a);
    js_host_marker(buf);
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
static JSValue clip_dom_error(JSContext *ctx,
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
static JSValue clip_promise(JSContext *ctx, JSValue val,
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
static JSValue clip_reject(JSContext *ctx, const char *name,
                           const char *msg)
{
    return clip_promise(ctx, clip_dom_error(ctx, name, msg),
                        1);
}
static void set_str(JSContext *ctx, JSValue o, const char *k,
                    const char *v)
{
    JS_SetPropertyStr(ctx, o, k,
                      JS_NewString(ctx, v ? v : ""));
}

/* ---------- ClipboardItem ---------- */
static JSClassID clip_item_class_id;
struct clip_item {
    char types[4][64];
    int ntypes;
    char presentation[24];
};
static void clip_item_finalizer(JSRuntime *rt, JSValue val)
{
    struct clip_item *it =
        JS_GetOpaque(val, clip_item_class_id);
    (void)rt;
    if (it)
        free(it);
}
static JSValue clip_item_types_get(JSContext *ctx,
                                   JSValueConst t)
{
    struct clip_item *it =
        JS_GetOpaque(t, clip_item_class_id);
    JSValue arr = JS_NewArray(ctx);
    int i;
    if (it)
        for (i = 0; i < it->ntypes; i++)
            JS_SetPropertyUint32(
                ctx, arr, (uint32_t)i,
                JS_NewString(ctx, it->types[i]));
    return arr;
}
static JSValue clip_item_pres_get(JSContext *ctx,
                                  JSValueConst t)
{
    struct clip_item *it =
        JS_GetOpaque(t, clip_item_class_id);
    return JS_NewString(ctx, it ? it->presentation
                                : "unspecified");
}
static JSValue clip_item_get_type(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    JSValue bag, v;
    const char *type;
    if (argc < 1)
        return clip_reject(ctx, "TypeError",
                           "type required");
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    bag = JS_GetPropertyStr(ctx, t, "__clip_data");
    v = JS_IsObject(bag) ? JS_GetPropertyStr(ctx, bag, type)
                         : JS_UNDEFINED;
    JS_FreeValue(ctx, bag);
    JS_FreeCString(ctx, type);
    if (JS_IsUndefined(v)) {
        JS_FreeValue(ctx, v);
        return clip_reject(ctx, "NotFoundError",
                           "type not present");
    }
    return clip_promise(ctx, v, 0);
}
static const JSCFunctionListEntry clip_item_proto[] = {
    JS_CGETSET_DEF("types", clip_item_types_get, 0),
    JS_CGETSET_DEF("presentationStyle",
                   clip_item_pres_get, 0),
    JS_CFUNC_DEF("getType", 1, clip_item_get_type),
};
static void clip_ensure_class(JSContext *ctx, JSRuntime *rt)
{
    JSValue proto;
    JSClassDef def;
    if (!clip_item_class_id)
        JS_NewClassID(&clip_item_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "ClipboardItem";
    def.finalizer = clip_item_finalizer;
    JS_NewClass(rt, clip_item_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, clip_item_proto,
        (int)(sizeof clip_item_proto /
              sizeof clip_item_proto[0]));
    JS_SetClassProto(ctx, clip_item_class_id, proto);
}
static int clip_type_supported(const char *t)
{
    return t && (!strcmp(t, "text/plain") ||
                 !strcmp(t, "image/png"));
}
static JSValue clip_item_ctor(JSContext *ctx,
                              JSValueConst new_target,
                              int argc, JSValueConst *argv)
{
    struct clip_item *it;
    JSValue v, bag, keys, lv;
    int len = 0, i;
    (void)new_target;
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(
            ctx, "ClipboardItem requires a data dict");
    it = calloc(1, sizeof *it);
    if (!it)
        return JS_ThrowOutOfMemory(ctx);
    scopy(it->presentation, "unspecified",
          sizeof it->presentation);
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue pv = JS_GetPropertyStr(
            ctx, argv[1], "presentationStyle");
        const char *s = JS_ToCString(ctx, pv);
        if (s)
            scopy(it->presentation, s,
                  sizeof it->presentation);
        if (s)
            JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, pv);
    }
    v = JS_NewObjectClass(ctx, clip_item_class_id);
    JS_SetOpaque(v, it);
    bag = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, v, "__clip_data",
                      JS_DupValue(ctx, bag));
    /* enumerate dict keys via Object.keys */
    {
        JSValue glob = JS_GetGlobalObject(ctx);
        JSValue obj = JS_GetPropertyStr(ctx, glob, "Object");
        JSValue fn = JS_GetPropertyStr(ctx, obj, "keys");
        JSValue arg = JS_DupValue(ctx, argv[0]);
        keys = JS_Call(ctx, fn, obj, 1, &arg);
        JS_FreeValue(ctx, arg);
        JS_FreeValue(ctx, fn);
        JS_FreeValue(ctx, obj);
        JS_FreeValue(ctx, glob);
    }
    lv = JS_GetPropertyStr(ctx, keys, "length");
    JS_ToInt32(ctx, &len, lv);
    JS_FreeValue(ctx, lv);
    for (i = 0; i < len && it->ntypes < 4; i++) {
        JSValue kv = JS_GetPropertyUint32(ctx, keys,
                                          (uint32_t)i);
        const char *k = JS_ToCString(ctx, kv);
        if (k) {
            JSValue dv = JS_GetPropertyStr(ctx, argv[0], k);
            scopy(it->types[it->ntypes], k, 64);
            it->ntypes++;
            JS_SetPropertyStr(ctx, bag, k, dv);
            JS_FreeCString(ctx, k);
        }
        JS_FreeValue(ctx, kv);
    }
    JS_FreeValue(ctx, keys);
    JS_FreeValue(ctx, bag);
    if (it->ntypes == 0) {
        JS_FreeValue(ctx, v);
        return JS_ThrowTypeError(
            ctx, "ClipboardItem data is empty");
    }
    return v;
}
static JSValue clip_item_supports(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    const char *s;
    int r;
    (void)t;
    if (argc < 1)
        return JS_NewBool(ctx, 0);
    s = JS_ToCString(ctx, argv[0]);
    r = clip_type_supported(s);
    if (s)
        JS_FreeCString(ctx, s);
    return JS_NewBool(ctx, r);
}
/* build a ClipboardItem holding resolved Blobs (read()) */
static JSValue clip_make_item(JSContext *ctx,
                              const char *text, int has_text,
                              const unsigned char *png,
                              int png_len)
{
    struct clip_item *it = calloc(1, sizeof *it);
    JSValue v, bag;
    if (!it)
        return JS_EXCEPTION;
    scopy(it->presentation, "unspecified",
          sizeof it->presentation);
    v = JS_NewObjectClass(ctx, clip_item_class_id);
    JS_SetOpaque(v, it);
    bag = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, v, "__clip_data",
                      JS_DupValue(ctx, bag));
    if (has_text) {
        scopy(it->types[it->ntypes++], "text/plain", 64);
        JS_SetPropertyStr(
            ctx, bag, "text/plain",
            js_blob_make(ctx,
                         (const unsigned char *)text,
                         strlen(text), "text/plain"));
    }
    if (png && png_len > 0) {
        scopy(it->types[it->ntypes++], "image/png", 64);
        JS_SetPropertyStr(
            ctx, bag, "image/png",
            js_blob_make(ctx, png, (size_t)png_len,
                         "image/png"));
    }
    JS_FreeValue(ctx, bag);
    return v;
}

/* ---------- clipboard read/write ---------- */
static int clip_check_secure(JSContext *ctx, JSValue *err)
{
    if (g_clip.secure)
        return 1;
    *err = clip_reject(ctx, "NotAllowedError",
                       "clipboard requires a secure "
                       "context");
    return 0;
}
extern int pp_allows(const char *feature); /* PERMPOL-S1 */
static JSValue clip_write_text(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    JSValue err;
    const char *s;
    size_t len = 0;
    int r;
    (void)t;
    if (!clip_check_secure(ctx, &err))
        return err;
    if (!pp_allows("clipboard-write"))
        return clip_reject(
            ctx, "NotAllowedError",
            "clipboard-write blocked by Permissions "
            "Policy");
    if (argc < 1)
        return clip_reject(ctx, "TypeError",
                           "text required");
    s = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!s)
        return JS_EXCEPTION;
    if (len > CLIP_TEXT_MAX) {
        JS_FreeCString(ctx, s);
        return clip_reject(ctx, "QuotaExceededError",
                           "clipboard text over 4096 B "
                           "(stated cap)");
    }
    r = clip_host_set_text(s, g_clip.origin);
    JS_FreeCString(ctx, s);
    clip_marker("writeText", r);
    return clip_promise(ctx, JS_UNDEFINED, 0);
}
static JSValue clip_write(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    JSValue err, item, bag, lv;
    struct clip_item *it;
    int i, wrote = 0;
    (void)t;
    if (!clip_check_secure(ctx, &err))
        return err;
    if (!pp_allows("clipboard-write"))
        return clip_reject(
            ctx, "NotAllowedError",
            "clipboard-write blocked by Permissions "
            "Policy");
    if (argc < 1 || !JS_IsArray(ctx, argv[0]))
        return clip_reject(ctx, "TypeError",
                           "array of ClipboardItem "
                           "required");
    lv = JS_GetPropertyStr(ctx, argv[0], "length");
    JS_ToInt32(ctx, &i, lv);
    JS_FreeValue(ctx, lv);
    if (i < 1)
        return clip_reject(ctx, "TypeError",
                           "no ClipboardItem given");
    item = JS_GetPropertyUint32(ctx, argv[0], 0);
    it = JS_GetOpaque(item, clip_item_class_id);
    if (!it) {
        JS_FreeValue(ctx, item);
        return clip_reject(ctx, "TypeError",
                           "not a ClipboardItem");
    }
    bag = JS_GetPropertyStr(ctx, item, "__clip_data");
    for (i = 0; i < it->ntypes; i++) {
        const char *type = it->types[i];
        JSValue dv;
        if (!clip_type_supported(type)) {
            JS_FreeValue(ctx, bag);
            JS_FreeValue(ctx, item);
            return clip_reject(
                ctx, "NotSupportedError",
                "only text/plain and image/png "
                "(stated subset)");
        }
        dv = JS_GetPropertyStr(ctx, bag, type);
        if (JS_IsString(dv)) {
            size_t len = 0;
            const char *s = JS_ToCStringLen(ctx, &len, dv);
            if (!strcmp(type, "image/png") || !s ||
                len > CLIP_TEXT_MAX) {
                if (s)
                    JS_FreeCString(ctx, s);
                JS_FreeValue(ctx, dv);
                JS_FreeValue(ctx, bag);
                JS_FreeValue(ctx, item);
                return clip_reject(
                    ctx, "DataError",
                    "bad clipboard payload");
            }
            clip_host_set_text(s, g_clip.origin);
            JS_FreeCString(ctx, s);
            wrote++;
        } else {
            const unsigned char *data = 0;
            size_t len = 0;
            char bt[64];
            if (!js_blob_bytes(dv, &data, &len, bt,
                               sizeof bt)) {
                JS_FreeValue(ctx, dv);
                JS_FreeValue(ctx, bag);
                JS_FreeValue(ctx, item);
                return clip_reject(
                    ctx, "NotSupportedError",
                    "Blob or string values only; "
                    "Promise values not supported "
                    "(stated subset)");
            }
            if (!strcmp(type, "text/plain")) {
                static char buf[CLIP_TEXT_MAX + 1];
                if (len > CLIP_TEXT_MAX) {
                    JS_FreeValue(ctx, dv);
                    JS_FreeValue(ctx, bag);
                    JS_FreeValue(ctx, item);
                    return clip_reject(
                        ctx, "QuotaExceededError",
                        "clipboard text over 4096 B");
                }
                memcpy(buf, data, len);
                buf[len] = 0;
                clip_host_set_text(buf, g_clip.origin);
            } else {
                if (len > CLIP_IMG_MAX || len < 8 ||
                    memcmp(data, "\x89PNG\r\n\x1a\n", 8)) {
                    JS_FreeValue(ctx, dv);
                    JS_FreeValue(ctx, bag);
                    JS_FreeValue(ctx, item);
                    return clip_reject(
                        ctx, "DataError",
                        "image/png payload is not a "
                        "PNG or over 64 KiB");
                }
                clip_host_set_image(data, (int)len,
                                    g_clip.origin);
            }
            wrote++;
        }
        JS_FreeValue(ctx, dv);
    }
    JS_FreeValue(ctx, bag);
    JS_FreeValue(ctx, item);
    clip_marker("write", wrote);
    return clip_promise(ctx, JS_UNDEFINED, 0);
}
static JSValue clip_read_value(JSContext *ctx, int kind)
{
    static char text[CLIP_TEXT_MAX + 1];
    int n = clip_host_get_text(text, sizeof text);
    if (kind == 1)
        return JS_NewStringLen(ctx, text, (size_t)(n > 0 ? n : 0));
    {
        JSValue arr = JS_NewArray(ctx);
        int has_img = clip_host_has_image();
        static unsigned char png[CLIP_IMG_MAX];
        int plen = has_img
                       ? clip_host_get_image(png, sizeof png)
                       : 0;
        if (n >= 0 || plen > 0)
            JS_SetPropertyUint32(
                ctx, arr, 0,
                clip_make_item(ctx, text, n >= 0, png,
                               plen));
        return arr;
    }
}
static JSValue clip_read_common(JSContext *ctx, int kind)
{
    JSValue err;
    int perm;
    if (!clip_check_secure(ctx, &err))
        return err;
    if (!pp_allows("clipboard-read"))
        return clip_reject(
            ctx, "NotAllowedError",
            "clipboard-read blocked by Permissions "
            "Policy");
    perm = clip_host_read_perm(g_clip.origin);
    if (perm == 1) {
        clip_marker(kind == 1 ? "readText" : "read", 1);
        return clip_promise(ctx,
                            clip_read_value(ctx, kind), 0);
    }
    if (perm == 2)
        return clip_reject(ctx, "NotAllowedError",
                           "clipboard-read denied for "
                           "this origin");
    /* prompt: native dialog, settle from clip_tick */
    {
        JSValue pair[2], prom;
        prom = JS_NewPromiseCapability(ctx, pair);
        if (!JS_IsUndefined(g_clip.read_resolve))
            JS_FreeValue(ctx, g_clip.read_resolve);
        if (!JS_IsUndefined(g_clip.read_reject))
            JS_FreeValue(ctx, g_clip.read_reject);
        g_clip.read_resolve = pair[0];
        g_clip.read_reject = pair[1];
        g_clip.read_kind = kind;
        clip_host_read_request(g_clip.origin);
        clip_marker("read-prompt", kind);
        return prom;
    }
}
static JSValue clip_read_text(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    return clip_read_common(ctx, 1);
}
static JSValue clip_read(JSContext *ctx, JSValueConst t,
                         int argc, JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    return clip_read_common(ctx, 2);
}

/* ---------- clipboardchange listeners ---------- */
static JSValue clip_add_listener(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    JSValue bag, arr, lv;
    const char *type;
    int len = 0;
    if (argc < 2 || !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    bag = JS_GetPropertyStr(ctx, t, "__cl");
    if (!JS_IsObject(bag)) {
        JS_FreeValue(ctx, bag);
        bag = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, t, "__cl",
                          JS_DupValue(ctx, bag));
    }
    arr = JS_GetPropertyStr(ctx, bag, type);
    if (!JS_IsArray(ctx, arr)) {
        JS_FreeValue(ctx, arr);
        arr = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, bag, type,
                          JS_DupValue(ctx, arr));
    }
    lv = JS_GetPropertyStr(ctx, arr, "length");
    JS_ToInt32(ctx, &len, lv);
    JS_FreeValue(ctx, lv);
    JS_SetPropertyUint32(ctx, arr, (uint32_t)len,
                         JS_DupValue(ctx, argv[1]));
    JS_FreeValue(ctx, arr);
    JS_FreeValue(ctx, bag);
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static JSValue clip_remove_listener(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    JSValue bag, arr, lv;
    const char *type;
    int len = 0, i;
    if (argc < 2)
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    bag = JS_GetPropertyStr(ctx, t, "__cl");
    if (JS_IsObject(bag)) {
        arr = JS_GetPropertyStr(ctx, bag, type);
        if (JS_IsArray(ctx, arr)) {
            lv = JS_GetPropertyStr(ctx, arr, "length");
            JS_ToInt32(ctx, &len, lv);
            JS_FreeValue(ctx, lv);
            for (i = 0; i < len; i++) {
                JSValue fn = JS_GetPropertyUint32(
                    ctx, arr, (uint32_t)i);
                if (JS_VALUE_GET_PTR(fn) ==
                    JS_VALUE_GET_PTR(argv[1]))
                    JS_SetPropertyUint32(ctx, arr,
                                         (uint32_t)i,
                                         JS_NULL);
                JS_FreeValue(ctx, fn);
            }
        }
        JS_FreeValue(ctx, arr);
    }
    JS_FreeValue(ctx, bag);
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static void clip_fire_change(JSContext *ctx, JSValue target)
{
    JSValue bag, arr, ev, on, lv;
    int len = 0, i;
    if (JS_IsUndefined(target))
        return;
    ev = JS_NewObject(ctx);
    set_str(ctx, ev, "type", "clipboardchange");
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, target));
    JS_SetPropertyStr(ctx, ev, "bubbles",
                      JS_NewBool(ctx, 0));
    JS_SetPropertyStr(ctx, ev, "isTrusted",
                      JS_NewBool(ctx, 1));
    bag = JS_GetPropertyStr(ctx, target, "__cl");
    if (JS_IsObject(bag)) {
        arr = JS_GetPropertyStr(ctx, bag, "clipboardchange");
        if (JS_IsArray(ctx, arr)) {
            lv = JS_GetPropertyStr(ctx, arr, "length");
            JS_ToInt32(ctx, &len, lv);
            JS_FreeValue(ctx, lv);
            for (i = 0; i < len; i++) {
                JSValue fn = JS_GetPropertyUint32(
                    ctx, arr, (uint32_t)i);
                if (JS_IsFunction(ctx, fn)) {
                    JSValue r = JS_Call(ctx, fn, target,
                                        1, &ev);
                    JS_FreeValue(ctx, r);
                }
                JS_FreeValue(ctx, fn);
            }
        }
        JS_FreeValue(ctx, arr);
    }
    JS_FreeValue(ctx, bag);
    on = JS_GetPropertyStr(ctx, target, "onclipboardchange");
    if (JS_IsFunction(ctx, on)) {
        JSValue r = JS_Call(ctx, on, target, 1, &ev);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, on);
    JS_FreeValue(ctx, ev);
}

/* ---------- Web Share ---------- */
struct share_data {
    char title[256];
    char text[1024];
    char url[512];
    int has_title, has_text, has_url, has_files;
};
static void share_opt_str(JSContext *ctx, JSValue o,
                          const char *k, char *dst, int cap,
                          int *has)
{
    JSValue v = JS_GetPropertyStr(ctx, o, k);
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) {
            scopy(dst, s, cap);
            *has = 1;
            JS_FreeCString(ctx, s);
        }
    }
    JS_FreeValue(ctx, v);
}
static int share_parse(JSContext *ctx, JSValueConst v,
                       struct share_data *d)
{
    JSValue fv, lv;
    int n = 0;
    memset(d, 0, sizeof *d);
    if (!JS_IsObject(v))
        return -1;
    share_opt_str(ctx, v, "title", d->title,
                  sizeof d->title, &d->has_title);
    share_opt_str(ctx, v, "text", d->text, sizeof d->text,
                  &d->has_text);
    share_opt_str(ctx, v, "url", d->url, sizeof d->url,
                  &d->has_url);
    fv = JS_GetPropertyStr(ctx, v, "files");
    if (JS_IsArray(ctx, fv)) {
        lv = JS_GetPropertyStr(ctx, fv, "length");
        JS_ToInt32(ctx, &n, lv);
        JS_FreeValue(ctx, lv);
        d->has_files = n > 0;
    }
    JS_FreeValue(ctx, fv);
    return 0;
}
static int share_url_ok(const char *u)
{
    const char *p;
    if (!u[0])
        return 0;
    for (p = u; *p; p++)
        if (*p == ' ' || *p == '\t' || *p == '\n')
            return 0;
    p = strstr(u, "://");
    if (p)
        return !strncmp(u, "http://", 7) ||
               !strncmp(u, "https://", 8);
    if (strchr(u, ':') && strchr(u, ':') < u + 16 &&
        !strchr(u, '/'))
        return 0; /* scheme-like without // : not a URL */
    return 1; /* relative reference, resolved by host */
}
static int share_valid(struct share_data *d)
{
    if (d->has_files)
        return 0; /* files unsupported (stated) */
    if (!d->has_title && !d->has_text && !d->has_url)
        return 0;
    if (d->has_url && !share_url_ok(d->url))
        return 0;
    return 1;
}
static JSValue clip_can_share(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    struct share_data d;
    (void)t;
    if (argc < 1 || share_parse(ctx, argv[0], &d) != 0)
        return JS_NewBool(ctx, 0);
    return JS_NewBool(ctx, share_valid(&d));
}
static JSValue clip_share(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    struct share_data d;
    JSValue pair[2], prom;
    (void)t;
    if (!g_clip.secure)
        return clip_reject(ctx, "NotAllowedError",
                           "share requires a secure "
                           "context");
    if (!pp_allows("web-share"))
        return clip_reject(
            ctx, "NotAllowedError",
            "web-share blocked by Permissions Policy");
    if (argc < 1 || share_parse(ctx, argv[0], &d) != 0 ||
        !share_valid(&d))
        return clip_reject(
            ctx, "TypeError",
            "share data needs title/text/url; files "
            "not supported (stated subset)");
    if (!JS_IsUndefined(g_clip.share_resolve))
        return clip_reject(ctx, "InvalidStateError",
                           "a share is already in "
                           "progress");
    prom = JS_NewPromiseCapability(ctx, pair);
    g_clip.share_resolve = pair[0];
    g_clip.share_reject = pair[1];
    clip_host_share_open(d.title, d.text, d.url,
                         g_clip.origin);
    clip_marker("share-open", 0);
    return prom;
}

/* ---------- execCommand subset ---------- */
static JSValue clip_exec_command(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    static char buf[CLIP_TEXT_MAX + 1];
    const char *cmd;
    int sel0 = 0, sel1 = 0, ok = 0;
    (void)t;
    if (argc < 1)
        return JS_NewBool(ctx, 0);
    cmd = JS_ToCString(ctx, argv[0]);
    if (!cmd)
        return JS_EXCEPTION;
    if (!strcmp(cmd, "copy") || !strcmp(cmd, "cut")) {
        if (js_sel_info(buf, sizeof buf, &sel0, &sel1) &&
            sel1 > sel0) {
            static char sel[CLIP_TEXT_MAX + 1];
            int n = sel1 - sel0;
            if (n > CLIP_TEXT_MAX)
                n = CLIP_TEXT_MAX;
            memcpy(sel, buf + sel0, (size_t)n);
            sel[n] = 0;
            clip_host_set_text(sel, g_clip.origin);
            if (!strcmp(cmd, "cut"))
                js_sel_replace("");
            ok = 1;
        }
        clip_marker(cmd, ok);
    } else if (!strcmp(cmd, "paste")) {
        int n = clip_host_get_text(buf, sizeof buf);
        if (n > 0)
            ok = js_sel_replace(buf);
        clip_marker("paste", ok);
    } else if (!strcmp(cmd, "selectAll")) {
        /* selection model lives in jsrun.c; selectAll is
           expressed as focus-field full selection there
           via js_sel_replace of the same text is wrong,
           so report through the info path: stated subset
           returns false when nothing is focused */
        ok = js_sel_info(buf, sizeof buf, &sel0, &sel1);
        clip_marker("selectAll", ok);
    }
    JS_FreeCString(ctx, cmd);
    return JS_NewBool(ctx, ok);
}
static JSValue clip_query_supported(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    const char *cmd;
    int ok = 0;
    (void)t;
    if (argc < 1)
        return JS_NewBool(ctx, 0);
    cmd = JS_ToCString(ctx, argv[0]);
    if (cmd) {
        ok = !strcmp(cmd, "copy") || !strcmp(cmd, "cut") ||
             !strcmp(cmd, "paste") ||
             !strcmp(cmd, "selectAll");
        JS_FreeCString(ctx, cmd);
    }
    return JS_NewBool(ctx, ok);
}

/* ---------- tick / lifecycle ---------- */
static void clip_settle(JSContext *ctx, JSValue *slot,
                        JSValue arg)
{
    JSValue r;
    if (JS_IsUndefined(*slot)) {
        JS_FreeValue(ctx, arg);
        return;
    }
    r = JS_Call(ctx, *slot, JS_UNDEFINED, 1, &arg);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, arg);
    JS_FreeValue(ctx, *slot);
    *slot = JS_UNDEFINED;
}
void clip_tick(void)
{
    int seq;
    if (!g_clip.ctx)
        return;
    /* read permission dialog settled? */
    if (!JS_IsUndefined(g_clip.read_resolve)) {
        int r = clip_host_prompt_result();
        if (r >= 0) {
            clip_marker("read-perm-settled", r);
            if (r == 1)
                clip_settle(g_clip.ctx, &g_clip.read_resolve,
                            clip_read_value(g_clip.ctx,
                                            g_clip.read_kind));
            else
                clip_settle(
                    g_clip.ctx, &g_clip.read_reject,
                    clip_dom_error(
                        g_clip.ctx, "NotAllowedError",
                        "clipboard-read denied"));
            if (!JS_IsUndefined(g_clip.read_resolve)) {
                JS_FreeValue(g_clip.ctx,
                             g_clip.read_resolve);
                g_clip.read_resolve = JS_UNDEFINED;
            }
            if (!JS_IsUndefined(g_clip.read_reject)) {
                JS_FreeValue(g_clip.ctx, g_clip.read_reject);
                g_clip.read_reject = JS_UNDEFINED;
            }
            js_burst_call(clip_noop_burst, 0);
        }
    }
    /* share sheet settled? */
    if (!JS_IsUndefined(g_clip.share_resolve)) {
        int r = clip_host_share_result();
        if (r != 0) {
            clip_marker("share-settled", r);
            if (r > 0)
                clip_settle(g_clip.ctx,
                            &g_clip.share_resolve,
                            JS_UNDEFINED);
            else
                clip_settle(
                    g_clip.ctx, &g_clip.share_reject,
                    clip_dom_error(g_clip.ctx, "AbortError",
                                   "share cancelled"));
            if (!JS_IsUndefined(g_clip.share_resolve)) {
                JS_FreeValue(g_clip.ctx,
                             g_clip.share_resolve);
                g_clip.share_resolve = JS_UNDEFINED;
            }
            if (!JS_IsUndefined(g_clip.share_reject)) {
                JS_FreeValue(g_clip.ctx,
                             g_clip.share_reject);
                g_clip.share_reject = JS_UNDEFINED;
            }
            js_burst_call(clip_noop_burst, 0);
        }
    }
    /* clipboardchange */
    seq = clip_host_seq();
    if (seq != g_clip.last_seq) {
        g_clip.last_seq = seq;
        clip_marker("change", seq);
        clip_fire_change(g_clip.ctx, g_clip.clipboard);
        clip_fire_change(g_clip.ctx, g_clip.document);
        js_burst_call(clip_noop_burst, 0);
    }
}
void clip_end_page(void)
{
    if (g_clip.ctx) {
        JS_FreeValue(g_clip.ctx, g_clip.clipboard);
        JS_FreeValue(g_clip.ctx, g_clip.document);
        if (!JS_IsUndefined(g_clip.read_resolve))
            JS_FreeValue(g_clip.ctx, g_clip.read_resolve);
        if (!JS_IsUndefined(g_clip.read_reject))
            JS_FreeValue(g_clip.ctx, g_clip.read_reject);
        if (!JS_IsUndefined(g_clip.share_resolve))
            JS_FreeValue(g_clip.ctx, g_clip.share_resolve);
        if (!JS_IsUndefined(g_clip.share_reject))
            JS_FreeValue(g_clip.ctx, g_clip.share_reject);
    }
    memset(&g_clip, 0, sizeof g_clip);
    g_clip.clipboard = JS_UNDEFINED;
    g_clip.document = JS_UNDEFINED;
    g_clip.read_resolve = JS_UNDEFINED;
    g_clip.read_reject = JS_UNDEFINED;
    g_clip.share_resolve = JS_UNDEFINED;
    g_clip.share_reject = JS_UNDEFINED;
}
void *clip_live_table(int *size)
{
    *size = (int)sizeof g_clip;
    return &g_clip;
}
void clip_install(JSContext *ctx, JSRuntime *rt,
                  JSValue glob, JSValue nav,
                  const char *url)
{
    JSValue clip, ctor, proto, doc;
    memset(&g_clip, 0, sizeof g_clip);
    g_clip.ctx = ctx;
    g_clip.clipboard = JS_UNDEFINED;
    g_clip.document = JS_UNDEFINED;
    g_clip.read_resolve = JS_UNDEFINED;
    g_clip.read_reject = JS_UNDEFINED;
    g_clip.share_resolve = JS_UNDEFINED;
    g_clip.share_reject = JS_UNDEFINED;
    scopy(g_clip.page_url, url ? url : "",
          sizeof g_clip.page_url);
    origin_of(g_clip.page_url, g_clip.origin,
              sizeof g_clip.origin);
    g_clip.secure = url_secure(url);
    g_clip.last_seq = clip_host_seq();
    clip_ensure_class(ctx, rt);
    ctor = JS_NewCFunction2(ctx, clip_item_ctor,
                            "ClipboardItem", 2,
                            JS_CFUNC_constructor, 0);
    proto = JS_GetClassProto(ctx, clip_item_class_id);
    JS_SetPropertyStr(ctx, ctor, "prototype", proto);
    JS_SetPropertyStr(ctx, ctor, "supports",
                      JS_NewCFunction(ctx,
                                      clip_item_supports,
                                      "supports", 1));
    JS_SetPropertyStr(ctx, glob, "ClipboardItem", ctor);
    clip = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, clip, "readText",
                      JS_NewCFunction(ctx, clip_read_text,
                                      "readText", 0));
    JS_SetPropertyStr(ctx, clip, "writeText",
                      JS_NewCFunction(ctx, clip_write_text,
                                      "writeText", 1));
    JS_SetPropertyStr(ctx, clip, "read",
                      JS_NewCFunction(ctx, clip_read, "read",
                                      0));
    JS_SetPropertyStr(ctx, clip, "write",
                      JS_NewCFunction(ctx, clip_write,
                                      "write", 1));
    JS_SetPropertyStr(ctx, clip, "addEventListener",
                      JS_NewCFunction(ctx,
                                      clip_add_listener,
                                      "addEventListener", 2));
    JS_SetPropertyStr(ctx, clip, "removeEventListener",
                      JS_NewCFunction(
                          ctx, clip_remove_listener,
                          "removeEventListener", 2));
    JS_SetPropertyStr(ctx, clip, "onclipboardchange",
                      JS_NULL);
    g_clip.clipboard = JS_DupValue(ctx, clip);
    JS_SetPropertyStr(ctx, nav, "clipboard", clip);
    JS_SetPropertyStr(ctx, nav, "share",
                      JS_NewCFunction(ctx, clip_share,
                                      "share", 1));
    JS_SetPropertyStr(ctx, nav, "canShare",
                      JS_NewCFunction(ctx, clip_can_share,
                                      "canShare", 1));
    doc = JS_GetPropertyStr(ctx, glob, "document");
    if (JS_IsObject(doc)) {
        JS_SetPropertyStr(ctx, doc, "execCommand",
                          JS_NewCFunction(
                              ctx, clip_exec_command,
                              "execCommand", 1));
        JS_SetPropertyStr(ctx, doc, "queryCommandSupported",
                          JS_NewCFunction(
                              ctx, clip_query_supported,
                              "queryCommandSupported", 1));
        /* document.addEventListener already exists
           (MEDIA-S3); clipboardchange on document is
           via onclipboardchange only (stated) */
        JS_SetPropertyStr(ctx, doc, "onclipboardchange",
                          JS_NULL);
        g_clip.document = JS_DupValue(ctx, doc);
    }
    JS_FreeValue(ctx, doc);
    clip_marker("install", g_clip.secure);
}
