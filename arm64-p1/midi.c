/* midi.c - MIDI-S1: Web MIDI + Gamepad subset,
 * JS side.  The sysex permission dialog + per-origin
 * store live in ui.c (kv "midi").
 *
 * ALL hardware is SIMULATED (stated in port/pad
 * names and here): one virtual MIDI input (a
 * deterministic note generator), two virtual MIDI
 * outputs (send() loops back into the virtual
 * input, so a page can hear what it sent), one
 * virtual standard-mapping gamepad whose buttons/
 * axes follow a deterministic pattern.  Real MIDI
 * devices / gamepads are real-device-line work;
 * nothing here touches a real bus.  Permission
 * model: secure context only (https or localhost);
 * plain access resolves without a prompt, sysex
 * access prompts through the native dialog and the
 * decision persists per origin.  No user-activation
 * gate (stated, same as PAY/CLIP/WEBUSB); the
 * virtual pad therefore connects shortly after page
 * load instead of waiting for a physical button
 * press (stated deviation).  Timestamps are
 * performance.now()-shaped (ms since page install);
 * performance.now itself is installed here when the
 * page realm lacks it, sharing the same origin.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "quickjs.h"

typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long long u64;

extern void js_host_marker(const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);
extern u64 js_host_millis(void);
static void md_noop_burst(void *arg) { (void)arg; }

/* ui.c sysex permission bridge: perm 0 prompt
 * 1 granted 2 denied; request returns the state or
 * -1 while the dialog is up; result polls it. */
extern int midi_host_sysex_perm(const char *origin);
extern int midi_host_sysex_request(const char *origin);
extern int midi_host_sysex_result(void);

#define MD_MAX_LISTEN 6
struct md_listen { char type[32]; JSValue fn; };

/* ports: 0 input, 1 output, 2 output */
#define MD_NPORT 3
static const struct {
    const char *id, *name, *type;
} md_port_def[MD_NPORT] = {
    { "sim-keys-in", "AlexSim Keys In (simulated)",
      "input" },
    { "sim-synth-out", "AlexSim Synth Out (simulated)",
      "output" },
    { "sim-thru-out", "AlexSim Thru Out (simulated)",
      "output" },
};
#define MD_MAX_SCHED 16
struct md_sched {
    int used, out_idx, len;
    u64 due; /* host ms */
    u8 data[64];
};

struct md_state {
    JSContext *ctx;
    JSValue glob, prev_add, prev_remove;
    char origin[320];
    int secure;
    u64 t0; /* host ms at install = time origin */
    /* MIDI access */
    JSValue access_obj;
    int access_sysex;
    struct md_listen access_listen[MD_MAX_LISTEN];
    int access_nlisten;
    struct {
        JSValue obj;
        int connection; /* 0 closed 1 open */
        struct md_listen listen[MD_MAX_LISTEN];
        int nlisten;
    } ports[MD_NPORT];
    /* pending sysex prompt */
    int pend_sysex;
    JSValue pend_res, pend_rej;
    /* scheduled sends + note generator */
    struct md_sched sched[MD_MAX_SCHED];
    u64 next_note_due;
    int note_idx, last_note; /* -1 none sounding */
    long sent_count;
    /* gamepad */
    struct md_listen win_listen[MD_MAX_LISTEN];
    int win_nlisten;
    int pad_connected;
    u64 pad_connect_due; /* 0 none */
    u64 pad_since;
    int vib_pending;
    u64 vib_due;
    JSValue vib_res;
    long vib_count;
};
static struct md_state g_md;

static JSClassID cls_access, cls_port, cls_input,
    cls_output, cls_inmap, cls_outmap, cls_msgev,
    cls_connev, cls_pad, cls_padbtn, cls_padev,
    cls_haptic, cls_iter;

struct md_ref { int a, b; };
static void md_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt; (void)val; /* refs tiny, page-lifetime */
}
static void md_marker(const char *what, long a)
{
    char buf[96];
    snprintf(buf, sizeof buf, "MIDI %s %ld", what, a);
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
static double md_now(void)
{
    u64 n = js_host_millis();
    return n >= g_md.t0 ? (double)(n - g_md.t0) : 0.0;
}
static JSValue md_dom_error(JSContext *ctx,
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
static JSValue md_promise(JSContext *ctx, JSValue val,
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
static JSValue md_reject(JSContext *ctx, const char *name,
                         const char *msg)
{
    return md_promise(ctx, md_dom_error(ctx, name, msg), 1);
}
static JSValue md_resolve(JSContext *ctx, JSValue val)
{
    return md_promise(ctx, val, 0);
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
    struct md_ref *r = malloc(sizeof *r);
    r->a = a; r->b = b;
    JS_SetOpaque(o, r);
    return o;
}
static struct md_ref *ref_of(JSValueConst v, JSClassID cid)
{
    return JS_GetOpaque(v, cid);
}
static JSValue listen_add(JSContext *ctx,
                          struct md_listen *tab, int *n,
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
    if (*n < MD_MAX_LISTEN) {
        scopy(tab[*n].type, type, 32);
        tab[*n].fn = JS_DupValue(ctx, argv[1]);
        (*n)++;
    }
    return JS_UNDEFINED;
}
static JSValue listen_remove(JSContext *ctx,
                             struct md_listen *tab, int *n,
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
/* dispatch ev (owned by caller) to on<type> + listeners */
static void dispatch_ev(JSContext *ctx, JSValue target,
                        struct md_listen *tab, int n,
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
static JSValue illegal_ctor(JSContext *ctx,
                            JSValueConst new_target,
                            int argc, JSValueConst *argv)
{
    (void)new_target; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
static int get_bytes(JSContext *ctx, JSValueConst v,
                     u8 *out, int cap)
{
    size_t len = 0, off = 0, tlen = 0;
    uint8_t *p;
    if (JS_IsArray(ctx, v)) {
        JSValue lv = JS_GetPropertyStr(ctx, v, "length");
        int32_t n = 0, i;
        JS_ToInt32(ctx, &n, lv);
        JS_FreeValue(ctx, lv);
        if (n < 0 || n > cap)
            return -1;
        for (i = 0; i < n; i++) {
            JSValue e = JS_GetPropertyUint32(ctx, v,
                                             (uint32_t)i);
            int32_t b = 0;
            JS_ToInt32(ctx, &b, e);
            JS_FreeValue(ctx, e);
            out[i] = (u8)(b & 0xff);
        }
        return (int)n;
    }
    p = JS_GetArrayBuffer(ctx, &len, v);
    if (!p) {
        JSValue ab = JS_GetTypedArrayBuffer(ctx, v, &off,
                                            &tlen, NULL);
        if (JS_IsException(ab))
            return -1;
        p = JS_GetArrayBuffer(ctx, &len, ab);
        if (p) {
            if ((int)tlen > cap) {
                JS_FreeValue(ctx, ab);
                return -1;
            }
            memcpy(out, p + off, tlen);
            JS_FreeValue(ctx, ab);
            return (int)tlen;
        }
        JS_FreeValue(ctx, ab);
        return -1;
    }
    if ((int)len > cap)
        return -1;
    memcpy(out, p, len);
    return (int)len;
}
static JSValue make_u8arr(JSContext *ctx, const u8 *p,
                          int len)
{
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, glob,
                                     "Uint8Array");
    JSValue ab = JS_NewArrayBufferCopy(ctx, p, (size_t)len);
    JSValue args[3];
    JSValue r;
    args[0] = ab;
    args[1] = JS_NewInt32(ctx, 0);
    args[2] = JS_NewInt32(ctx, len);
    r = JS_CallConstructor(ctx, ctor, 3, args);
    JS_FreeValue(ctx, args[1]);
    JS_FreeValue(ctx, args[2]);
    JS_FreeValue(ctx, ab);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, glob);
    return r;
}

/* ================= ports ================= */
static JSValue port_obj(JSContext *ctx, int idx);
static void port_sync(JSContext *ctx, int idx)
{
    JSValue o = g_md.ports[idx].obj;
    if (JS_IsUndefined(o))
        return;
    set_str(ctx, o, "connection",
            g_md.ports[idx].connection ? "open" : "closed");
}
static JSValue port_obj(JSContext *ctx, int idx)
{
    JSValue o = g_md.ports[idx].obj;
    if (!JS_IsUndefined(o))
        return JS_DupValue(ctx, o);
    o = make_obj(ctx, idx == 0 ? cls_input : cls_output,
                 idx, 0);
    set_str(ctx, o, "id", md_port_def[idx].id);
    set_str(ctx, o, "manufacturer", "AlexSim");
    set_str(ctx, o, "name", md_port_def[idx].name);
    set_str(ctx, o, "version", "1.0");
    set_str(ctx, o, "type", md_port_def[idx].type);
    set_str(ctx, o, "state", "connected");
    set_str(ctx, o, "connection", "closed");
    JS_SetPropertyStr(ctx, o, "onstatechange", JS_NULL);
    if (idx == 0)
        JS_SetPropertyStr(ctx, o, "onmidimessage",
                          JS_NULL);
    g_md.ports[idx].obj = JS_DupValue(ctx, o);
    return o;
}
static void fire_statechange(JSContext *ctx, int idx)
{
    JSValue ev, port;
    if (JS_IsUndefined(g_md.access_obj))
        return;
    port = port_obj(ctx, idx);
    ev = make_obj(ctx, cls_connev, 0, 0);
    set_str(ctx, ev, "type", "statechange");
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, g_md.access_obj));
    JS_SetPropertyStr(ctx, ev, "currentTarget",
                      JS_DupValue(ctx, g_md.access_obj));
    JS_SetPropertyStr(ctx, ev, "port",
                      JS_DupValue(ctx, port));
    JS_SetPropertyStr(ctx, ev, "timeStamp",
                      JS_NewFloat64(ctx, md_now()));
    dispatch_ev(ctx, g_md.access_obj, g_md.access_listen,
                g_md.access_nlisten, "statechange", ev);
    JS_FreeValue(ctx, ev);
    /* port-level event: target is the port */
    ev = make_obj(ctx, cls_connev, 0, 0);
    set_str(ctx, ev, "type", "statechange");
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, port));
    JS_SetPropertyStr(ctx, ev, "currentTarget",
                      JS_DupValue(ctx, port));
    JS_SetPropertyStr(ctx, ev, "port",
                      JS_DupValue(ctx, port));
    JS_SetPropertyStr(ctx, ev, "timeStamp",
                      JS_NewFloat64(ctx, md_now()));
    dispatch_ev(ctx, port, g_md.ports[idx].listen,
                g_md.ports[idx].nlisten, "statechange", ev);
    JS_FreeValue(ctx, ev);
    JS_FreeValue(ctx, port);
    md_marker("statechange", idx);
}
static void port_set_connection(JSContext *ctx, int idx,
                                int open)
{
    if (g_md.ports[idx].connection == open)
        return;
    g_md.ports[idx].connection = open;
    port_sync(ctx, idx);
    if (idx == 0) {
        g_md.next_note_due = open
            ? js_host_millis() + 500 : 0;
        g_md.last_note = -1;
    }
    fire_statechange(ctx, idx);
}
#define PORT_OR_THROW(cid)                                     \
    struct md_ref *r = ref_of(this_val, cid);                  \
    if (!r)                                                    \
        return JS_ThrowTypeError(ctx, "not a MIDI port")
static JSValue port_open(JSContext *ctx,
                         JSValueConst this_val, int argc,
                         JSValueConst *argv)
{
    (void)argc; (void)argv;
    PORT_OR_THROW(cls_input);
    port_set_connection(ctx, r->a, 1);
    return md_resolve(ctx, port_obj(ctx, r->a));
}
static JSValue port_open_out(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    PORT_OR_THROW(cls_output);
    port_set_connection(ctx, r->a, 1);
    return md_resolve(ctx, port_obj(ctx, r->a));
}
static JSValue port_close(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    (void)argc; (void)argv;
    PORT_OR_THROW(cls_input);
    port_set_connection(ctx, r->a, 0);
    return md_resolve(ctx, port_obj(ctx, r->a));
}
static JSValue port_close_out(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    PORT_OR_THROW(cls_output);
    port_set_connection(ctx, r->a, 0);
    return md_resolve(ctx, port_obj(ctx, r->a));
}
static JSValue port_add_in(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    PORT_OR_THROW(cls_input);
    return listen_add(ctx, g_md.ports[r->a].listen,
                      &g_md.ports[r->a].nlisten, argc, argv);
}
static JSValue port_remove_in(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    PORT_OR_THROW(cls_input);
    return listen_remove(ctx, g_md.ports[r->a].listen,
                         &g_md.ports[r->a].nlisten, argc,
                         argv);
}
static JSValue port_add_out(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    PORT_OR_THROW(cls_output);
    return listen_add(ctx, g_md.ports[r->a].listen,
                      &g_md.ports[r->a].nlisten, argc, argv);
}
static JSValue port_remove_out(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    PORT_OR_THROW(cls_output);
    return listen_remove(ctx, g_md.ports[r->a].listen,
                         &g_md.ports[r->a].nlisten, argc,
                         argv);
}
/* onmidimessage get/set: setting a handler opens the
 * input (spec implicit open) */
static JSValue input_get_onmsg(JSContext *ctx,
                               JSValueConst this_val)
{
    JSValue o = port_obj(ctx, 0);
    JSValue v = JS_GetPropertyStr(ctx, o, "__onmsg");
    JS_FreeValue(ctx, o);
    (void)this_val;
    if (JS_IsUndefined(v))
        return JS_NULL;
    return v;
}
static JSValue input_set_onmsg(JSContext *ctx,
                               JSValueConst this_val,
                               JSValueConst val)
{
    JSValue o = port_obj(ctx, 0);
    (void)this_val;
    JS_SetPropertyStr(ctx, o, "__onmsg",
                      JS_DupValue(ctx, val));
    JS_FreeValue(ctx, o);
    if (JS_IsFunction(ctx, val))
        port_set_connection(ctx, 0, 1);
    return JS_UNDEFINED;
}
/* deliver one message to the virtual input */
static void input_deliver(JSContext *ctx, const u8 *data,
                          int len, double ts)
{
    JSValue ev, port, handler;
    if (!g_md.ports[0].connection)
        return;
    port = port_obj(ctx, 0);
    ev = make_obj(ctx, cls_msgev, 0, 0);
    set_str(ctx, ev, "type", "midimessage");
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, port));
    JS_SetPropertyStr(ctx, ev, "currentTarget",
                      JS_DupValue(ctx, port));
    JS_SetPropertyStr(ctx, ev, "data",
                      make_u8arr(ctx, data, len));
    JS_SetPropertyStr(ctx, ev, "timeStamp",
                      JS_NewFloat64(ctx, ts));
    handler = JS_GetPropertyStr(ctx, port, "__onmsg");
    if (JS_IsFunction(ctx, handler)) {
        JSValue ret = JS_Call(ctx, handler, port, 1, &ev);
        JS_FreeValue(ctx, ret);
    }
    JS_FreeValue(ctx, handler);
    dispatch_ev(ctx, port, g_md.ports[0].listen,
                g_md.ports[0].nlisten, "midimessage", ev);
    JS_FreeValue(ctx, ev);
    JS_FreeValue(ctx, port);
    md_marker("midimessage", len > 0 ? data[0] : 0);
}
/* validate a byte stream as complete MIDI messages;
 * returns count or -1 invalid; *sysex_out set when
 * a sysex message is present.
 * Fills starts/lens (max 8 messages per send). */
static int midi_parse(const u8 *d, int len, int *starts,
                      int *lens, int *sysex_out)
{
    int i = 0, n = 0, sysex = 0;
    if (len <= 0)
        return -1;
    while (i < len) {
        u8 st = d[i];
        int mlen, hi;
        if (st < 0x80)
            return -1; /* no running status (stated) */
        if (st == 0xf0) {
            int j = i + 1;
            sysex = 1;
            while (j < len && d[j] != 0xf7) {
                if (d[j] >= 0x80)
                    return -1;
                j++;
            }
            if (j >= len)
                return -1;
            mlen = j - i + 1;
        } else if (st >= 0xf8) {
            mlen = 1; /* realtime */
        } else if (st == 0xf1 || st == 0xf3) {
            mlen = 2;
        } else if (st == 0xf2) {
            mlen = 3;
        } else if (st >= 0xf4) {
            return -1; /* undefined system common */
        } else {
            hi = st & 0xf0;
            mlen = (hi == 0xc0 || hi == 0xd0) ? 2 : 3;
        }
        if (i + mlen > len)
            return -1;
        if (st != 0xf0) {
            int k;
            for (k = 1; k < mlen; k++)
                if (d[i + k] >= 0x80)
                    return -1;
        }
        if (n < 8) {
            starts[n] = i;
            lens[n] = mlen;
        }
        n++;
        i += mlen;
    }
    if (n > 8)
        return -1;
    *sysex_out = sysex;
    return n;
}
static JSValue output_send(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    u8 buf[256];
    int len, starts[8], lens[8], n, i, sysex = 0;
    double ts = -1;
    PORT_OR_THROW(cls_output);
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "data required");
    len = get_bytes(ctx, argv[0], buf, (int)sizeof buf);
    if (len < 0)
        return JS_ThrowTypeError(ctx,
                                 "invalid MIDI data");
    n = midi_parse(buf, len, starts, lens, &sysex);
    if (n == -1)
        return JS_ThrowTypeError(ctx,
                                 "invalid MIDI message");
    if (sysex && !g_md.access_sysex) {
        JSValue e = md_dom_error(
            ctx, "InvalidAccessError",
            "sysex access not granted");
        return JS_Throw(ctx, e);
    }
    if (argc >= 2 && JS_IsNumber(argv[1]))
        JS_ToFloat64(ctx, &ts, argv[1]);
    /* sending implicitly opens the output (spec) */
    port_set_connection(ctx, r->a, 1);
    for (i = 0; i < n; i++) {
        int s;
        for (s = 0; s < MD_MAX_SCHED; s++)
            if (!g_md.sched[s].used)
                break;
        if (s >= MD_MAX_SCHED)
            return JS_ThrowTypeError(
                ctx, "too many scheduled messages");
        g_md.sched[s].used = 1;
        g_md.sched[s].out_idx = r->a;
        g_md.sched[s].len = lens[i];
        memcpy(g_md.sched[s].data, buf + starts[i],
               (size_t)lens[i]);
        g_md.sched[s].due = ts >= 0
            ? g_md.t0 + (u64)ts
            : js_host_millis();
    }
    g_md.sent_count++;
    md_marker("send", len);
    return JS_UNDEFINED;
}
static JSValue output_clear(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    int i, n = 0;
    (void)argc; (void)argv;
    PORT_OR_THROW(cls_output);
    for (i = 0; i < MD_MAX_SCHED; i++)
        if (g_md.sched[i].used &&
            g_md.sched[i].out_idx == r->a) {
            g_md.sched[i].used = 0;
            n++;
        }
    md_marker("clear", n);
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry input_proto[] = {
    JS_CFUNC_DEF("open", 0, port_open),
    JS_CFUNC_DEF("close", 0, port_close),
    JS_CFUNC_DEF("addEventListener", 2, port_add_in),
    JS_CFUNC_DEF("removeEventListener", 2,
                 port_remove_in),
    JS_CGETSET_DEF("onmidimessage", input_get_onmsg,
                   input_set_onmsg),
};
static const JSCFunctionListEntry output_proto[] = {
    JS_CFUNC_DEF("open", 0, port_open_out),
    JS_CFUNC_DEF("close", 0, port_close_out),
    JS_CFUNC_DEF("addEventListener", 2, port_add_out),
    JS_CFUNC_DEF("removeEventListener", 2,
                 port_remove_out),
    JS_CFUNC_DEF("send", 1, output_send),
    JS_CFUNC_DEF("clear", 0, output_clear),
};

/* ================= port maps ================= */
/* ref a: 0 inputs 1 outputs; iterator ref a=kind b=pos
 * b+8 = keys, b+16 = values, b+24 = entries */
static int map_count(int kind) { return kind == 0 ? 1 : 2; }
static int map_port_idx(int kind, int pos)
{
    return kind == 0 ? 0 : pos + 1;
}
static JSValue map_size(JSContext *ctx,
                        JSValueConst this_val)
{
    struct md_ref *r = ref_of(this_val, cls_inmap);
    if (!r)
        r = ref_of(this_val, cls_outmap);
    return JS_NewInt32(ctx, r ? map_count(r->a) : 0);
}
static JSValue map_get(JSContext *ctx,
                       JSValueConst this_val, int argc,
                       JSValueConst *argv)
{
    struct md_ref *r = ref_of(this_val, cls_inmap);
    const char *id;
    int i;
    if (!r)
        r = ref_of(this_val, cls_outmap);
    if (!r || argc < 1)
        return JS_UNDEFINED;
    id = JS_ToCString(ctx, argv[0]);
    for (i = 0; i < map_count(r->a); i++) {
        int pi = map_port_idx(r->a, i);
        if (id && !strcmp(id, md_port_def[pi].id)) {
            JS_FreeCString(ctx, id);
            return port_obj(ctx, pi);
        }
    }
    if (id) JS_FreeCString(ctx, id);
    return JS_UNDEFINED;
}
static JSValue map_has(JSContext *ctx,
                       JSValueConst this_val, int argc,
                       JSValueConst *argv)
{
    JSValue v = map_get(ctx, this_val, argc, argv);
    int has = !JS_IsUndefined(v);
    JS_FreeValue(ctx, v);
    return JS_NewBool(ctx, has);
}
static JSValue iter_next(JSContext *ctx,
                         JSValueConst this_val, int argc,
                         JSValueConst *argv)
{
    struct md_ref *r = ref_of(this_val, cls_iter);
    JSValue o = JS_NewObject(ctx);
    int kind, pos, mode;
    (void)argc; (void)argv;
    if (!r) {
        set_bool(ctx, o, "done", 1);
        return o;
    }
    kind = r->a & 7;
    mode = r->a >> 3; /* 0 keys 1 values 2 entries */
    pos = r->b;
    if (pos >= map_count(kind)) {
        set_bool(ctx, o, "done", 1);
        JS_SetPropertyStr(ctx, o, "value", JS_UNDEFINED);
        return o;
    }
    r->b++;
    set_bool(ctx, o, "done", 0);
    if (mode == 0) {
        JS_SetPropertyStr(
            ctx, o, "value",
            JS_NewString(
                ctx,
                md_port_def[map_port_idx(kind, pos)].id));
    } else if (mode == 1) {
        JS_SetPropertyStr(ctx, o, "value",
                          port_obj(ctx,
                                   map_port_idx(kind,
                                                pos)));
    } else {
        JSValue pair = JS_NewArray(ctx);
        JS_SetPropertyUint32(
            ctx, pair, 0,
            JS_NewString(
                ctx,
                md_port_def[map_port_idx(kind, pos)].id));
        JS_SetPropertyUint32(
            ctx, pair, 1,
            port_obj(ctx, map_port_idx(kind, pos)));
        JS_SetPropertyStr(ctx, o, "value", pair);
    }
    return o;
}
static JSValue iter_self(JSContext *ctx,
                         JSValueConst this_val, int argc,
                         JSValueConst *argv)
{
    (void)argc; (void)argv;
    return JS_DupValue(ctx, this_val);
}
static const JSCFunctionListEntry iter_proto[] = {
    JS_CFUNC_DEF("next", 0, iter_next),
};
static JSValue map_iter(JSContext *ctx, int kind, int mode)
{
    return make_obj(ctx, cls_iter, kind | (mode << 3), 0);
}
static JSValue map_keys(JSContext *ctx,
                        JSValueConst this_val, int argc,
                        JSValueConst *argv)
{
    struct md_ref *r = ref_of(this_val, cls_inmap);
    (void)argc; (void)argv;
    if (!r) r = ref_of(this_val, cls_outmap);
    return map_iter(ctx, r ? r->a : 0, 0);
}
static JSValue map_values(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    struct md_ref *r = ref_of(this_val, cls_inmap);
    (void)argc; (void)argv;
    if (!r) r = ref_of(this_val, cls_outmap);
    return map_iter(ctx, r ? r->a : 0, 1);
}
static JSValue map_entries(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    struct md_ref *r = ref_of(this_val, cls_inmap);
    (void)argc; (void)argv;
    if (!r) r = ref_of(this_val, cls_outmap);
    return map_iter(ctx, r ? r->a : 0, 2);
}
static JSValue map_foreach(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    struct md_ref *r = ref_of(this_val, cls_inmap);
    int i;
    if (!r) r = ref_of(this_val, cls_outmap);
    if (!r || argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_UNDEFINED;
    for (i = 0; i < map_count(r->a); i++) {
        int pi = map_port_idx(r->a, i);
        JSValue args[3];
        JSValue ret;
        args[0] = port_obj(ctx, pi);
        args[1] = JS_NewString(ctx, md_port_def[pi].id);
        args[2] = JS_DupValue(ctx, this_val);
        ret = JS_Call(ctx, argv[0],
                      argc >= 2 ? argv[1] : JS_UNDEFINED,
                      3, args);
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, args[1]);
        JS_FreeValue(ctx, args[2]);
    }
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry map_proto[] = {
    JS_CGETSET_DEF("size", map_size, 0),
    JS_CFUNC_DEF("get", 1, map_get),
    JS_CFUNC_DEF("has", 1, map_has),
    JS_CFUNC_DEF("keys", 0, map_keys),
    JS_CFUNC_DEF("values", 0, map_values),
    JS_CFUNC_DEF("entries", 0, map_entries),
    JS_CFUNC_DEF("forEach", 1, map_foreach),
};

/* ================= access ================= */
static JSValue access_obj(JSContext *ctx)
{
    JSValue o = g_md.access_obj;
    if (!JS_IsUndefined(o)) {
        set_bool(ctx, o, "sysexEnabled",
                 g_md.access_sysex);
        return JS_DupValue(ctx, o);
    }
    o = make_obj(ctx, cls_access, 0, 0);
    JS_SetPropertyStr(ctx, o, "inputs",
                      make_obj(ctx, cls_inmap, 0, 0));
    JS_SetPropertyStr(ctx, o, "outputs",
                      make_obj(ctx, cls_outmap, 1, 0));
    set_bool(ctx, o, "sysexEnabled", g_md.access_sysex);
    JS_SetPropertyStr(ctx, o, "onstatechange", JS_NULL);
    g_md.access_obj = JS_DupValue(ctx, o);
    return o;
}
static JSValue access_add(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    (void)this_val;
    return listen_add(ctx, g_md.access_listen,
                      &g_md.access_nlisten, argc, argv);
}
static JSValue access_remove(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    (void)this_val;
    return listen_remove(ctx, g_md.access_listen,
                         &g_md.access_nlisten, argc, argv);
}
static const JSCFunctionListEntry access_proto[] = {
    JS_CFUNC_DEF("addEventListener", 2, access_add),
    JS_CFUNC_DEF("removeEventListener", 2, access_remove),
};
extern int pp_allows(const char *feature); /* PERMPOL-S1 */
static JSValue nav_request_midi(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    int sysex = 0, perm;
    (void)this_val;
    if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[0],
                                      "sysex");
        sysex = JS_ToBool(ctx, v);
        JS_FreeValue(ctx, v);
    }
    if (!pp_allows("midi"))
        return md_reject(
            ctx, "NotAllowedError",
            "midi blocked by Permissions Policy");
    if (!g_md.secure) {
        md_marker("access-insecure", sysex);
        return md_reject(ctx, "NotAllowedError",
                         "Web MIDI requires a secure "
                         "context");
    }
    if (!sysex) {
        md_marker("access", 0);
        return md_resolve(ctx, access_obj(ctx));
    }
    if (g_md.access_sysex) {
        md_marker("access-sysex-cached", 1);
        return md_resolve(ctx, access_obj(ctx));
    }
    perm = midi_host_sysex_perm(g_md.origin);
    if (perm == 1) {
        g_md.access_sysex = 1;
        md_marker("access-sysex", 1);
        return md_resolve(ctx, access_obj(ctx));
    }
    if (perm == 2) {
        md_marker("access-sysex-denied", 0);
        return md_reject(ctx, "SecurityError",
                         "sysex permission denied");
    }
    if (g_md.pend_sysex)
        return md_reject(ctx, "InvalidStateError",
                         "a sysex prompt is already open");
    {
        JSValue prom, resolving[2];
        int r = midi_host_sysex_request(g_md.origin);
        if (r == 1) {
            g_md.access_sysex = 1;
            return md_resolve(ctx, access_obj(ctx));
        }
        if (r == 2)
            return md_reject(ctx, "SecurityError",
                             "sysex permission denied");
        prom = JS_NewPromiseCapability(ctx, resolving);
        g_md.pend_sysex = 1;
        g_md.pend_res = resolving[0];
        g_md.pend_rej = resolving[1];
        md_marker("sysex-prompt", 1);
        return prom;
    }
}

/* ================= gamepad ================= */
/* deterministic pattern (stated simulated): 1.2 s
 * cycle, button 0 pressed first half, button 1
 * second half, trigger 6 ramps, axis 0 triangle
 * -1..1 over 4 s, axis 1 inverse triangle. */
static void pad_state(double *axes, double *vals,
                      int *pressed)
{
    u64 el = g_md.pad_connected
        ? js_host_millis() - g_md.pad_since : 0;
    int cyc = (int)(el % 1200);
    int i;
    double ph = (double)(el % 4000) / 4000.0;
    for (i = 0; i < 17; i++) {
        vals[i] = 0;
        pressed[i] = 0;
    }
    if (cyc < 600) {
        pressed[0] = 1; vals[0] = 1;
    } else {
        pressed[1] = 1; vals[1] = 1;
    }
    vals[6] = (double)cyc / 1200.0;
    pressed[6] = vals[6] > 0.1;
    axes[0] = ph < 0.5 ? -1.0 + ph * 4.0
                       : 3.0 - ph * 4.0;
    axes[1] = -axes[0] * 0.5;
    axes[2] = 0;
    axes[3] = 0;
}
static JSValue pad_obj(JSContext *ctx)
{
    JSValue o = make_obj(ctx, cls_pad, 0, 0);
    JSValue btns = JS_NewArray(ctx);
    JSValue axes = JS_NewArray(ctx);
    double ax[4], vals[17];
    int pressed[17], i;
    pad_state(ax, vals, pressed);
    for (i = 0; i < 17; i++) {
        JSValue b = make_obj(ctx, cls_padbtn, i, 0);
        set_bool(ctx, b, "pressed", pressed[i]);
        set_bool(ctx, b, "touched", pressed[i]);
        JS_SetPropertyStr(ctx, b, "value",
                          JS_NewFloat64(ctx, vals[i]));
        JS_SetPropertyUint32(ctx, btns, (uint32_t)i, b);
    }
    for (i = 0; i < 4; i++)
        JS_SetPropertyUint32(ctx, axes, (uint32_t)i,
                             JS_NewFloat64(ctx, ax[i]));
    set_str(ctx, o, "id",
            "AlexSim Pad (simulated) (STANDARD GAMEPAD "
            "Vendor: 1209 Product: 0003)");
    set_int(ctx, o, "index", 0);
    set_bool(ctx, o, "connected", g_md.pad_connected);
    JS_SetPropertyStr(ctx, o, "timestamp",
                      JS_NewFloat64(ctx, md_now()));
    set_str(ctx, o, "mapping", "standard");
    JS_SetPropertyStr(ctx, o, "axes", axes);
    JS_SetPropertyStr(ctx, o, "buttons", btns);
    JS_SetPropertyStr(ctx, o, "vibrationActuator",
                      make_obj(ctx, cls_haptic, 0, 0));
    return o;
}
static JSValue nav_get_gamepads(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    JSValue arr = JS_NewArray(ctx);
    int i;
    (void)this_val; (void)argc; (void)argv;
    JS_SetPropertyUint32(
        ctx, arr, 0,
        g_md.pad_connected ? pad_obj(ctx) : JS_NULL);
    for (i = 1; i < 4; i++)
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i,
                             JS_NULL);
    return arr;
}
static JSValue haptic_play(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    const char *type = 0;
    double dur = 200;
    (void)this_val;
    if (argc >= 1)
        type = JS_ToCString(ctx, argv[0]);
    if (!type || (strcmp(type, "dual-rumble") &&
                  strcmp(type, "trigger-rumble"))) {
        if (type) JS_FreeCString(ctx, type);
        return md_reject(ctx, "TypeError",
                         "unsupported effect type");
    }
    JS_FreeCString(ctx, type);
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[1],
                                      "duration");
        if (JS_IsNumber(v))
            JS_ToFloat64(ctx, &dur, v);
        JS_FreeValue(ctx, v);
    }
    if (dur < 0) dur = 0;
    if (dur > 5000) dur = 5000;
    if (g_md.vib_pending) {
        /* supersede: settle the old one as preempted */
        JSValue ret = JS_Call(
            ctx, g_md.vib_res, JS_UNDEFINED, 1,
            (JSValueConst[]){ JS_NewString(ctx,
                                          "preempted") });
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, g_md.vib_res);
        g_md.vib_pending = 0;
    }
    {
        JSValue prom, resolving[2];
        prom = JS_NewPromiseCapability(ctx, resolving);
        g_md.vib_pending = 1;
        g_md.vib_due = js_host_millis() + (u64)dur;
        g_md.vib_res = resolving[0];
        JS_FreeValue(ctx, resolving[1]);
        g_md.vib_count++;
        md_marker("vibrate", (long)dur);
        return prom;
    }
}
static JSValue haptic_reset(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    if (g_md.vib_pending) {
        JSValue ret = JS_Call(
            ctx, g_md.vib_res, JS_UNDEFINED, 1,
            (JSValueConst[]){ JS_NewString(ctx,
                                          "preempted") });
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, g_md.vib_res);
        g_md.vib_pending = 0;
    }
    md_marker("vibrate-reset", 1);
    return md_resolve(ctx, JS_NewString(ctx, "complete"));
}
static const JSCFunctionListEntry haptic_proto[] = {
    JS_CFUNC_DEF("playEffect", 2, haptic_play),
    JS_CFUNC_DEF("reset", 0, haptic_reset),
};
static void fire_pad_event(JSContext *ctx,
                           const char *type)
{
    JSValue ev = make_obj(ctx, cls_padev, 0, 0);
    char prop[48];
    JSValue handler;
    set_str(ctx, ev, "type", type);
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, g_md.glob));
    JS_SetPropertyStr(ctx, ev, "gamepad", pad_obj(ctx));
    JS_SetPropertyStr(ctx, ev, "timeStamp",
                      JS_NewFloat64(ctx, md_now()));
    snprintf(prop, sizeof prop, "on%s", type);
    handler = JS_GetPropertyStr(ctx, g_md.glob, prop);
    if (JS_IsFunction(ctx, handler)) {
        JSValue ret = JS_Call(ctx, handler, g_md.glob, 1,
                              &ev);
        JS_FreeValue(ctx, ret);
    }
    JS_FreeValue(ctx, handler);
    dispatch_ev(ctx, g_md.glob, g_md.win_listen,
                g_md.win_nlisten, type, ev);
    JS_FreeValue(ctx, ev);
    md_marker(type, 1);
}
/* nonstandard simulation hooks (stated, same family
 * as SPEECH-S1 __alexSimulateResult) */
static JSValue sim_pad_disconnect(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    if (g_md.pad_connected) {
        g_md.pad_connected = 0;
        fire_pad_event(ctx, "gamepaddisconnected");
    }
    return JS_UNDEFINED;
}
static JSValue sim_pad_connect(JSContext *ctx,
                               JSValueConst this_val,
                               int argc,
                               JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    if (!g_md.pad_connected) {
        g_md.pad_connected = 1;
        g_md.pad_since = js_host_millis();
        fire_pad_event(ctx, "gamepadconnected");
    }
    return JS_UNDEFINED;
}
/* window listener wrap (chained, pwa precedent) */
static int md_is_ours(const char *t)
{
    return t && (!strcmp(t, "gamepadconnected") ||
                 !strcmp(t, "gamepaddisconnected"));
}
static JSValue md_win_add(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    const char *t = argc >= 1 ? JS_ToCString(ctx, argv[0])
                              : 0;
    if (md_is_ours(t)) {
        JS_FreeCString(ctx, t);
        return listen_add(ctx, g_md.win_listen,
                          &g_md.win_nlisten, argc, argv);
    }
    if (t) JS_FreeCString(ctx, t);
    if (JS_IsFunction(ctx, g_md.prev_add)) {
        JSValue r = JS_Call(ctx, g_md.prev_add, this_val,
                            argc, argv);
        JS_FreeValue(ctx, r);
    }
    return JS_UNDEFINED;
}
static JSValue md_win_remove(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv)
{
    const char *t = argc >= 1 ? JS_ToCString(ctx, argv[0])
                              : 0;
    if (md_is_ours(t)) {
        JS_FreeCString(ctx, t);
        return listen_remove(ctx, g_md.win_listen,
                             &g_md.win_nlisten, argc, argv);
    }
    if (t) JS_FreeCString(ctx, t);
    if (JS_IsFunction(ctx, g_md.prev_remove)) {
        JSValue r = JS_Call(ctx, g_md.prev_remove, this_val,
                            argc, argv);
        JS_FreeValue(ctx, r);
    }
    return JS_UNDEFINED;
}

/* ================= event ctors ================= */
static JSValue msgev_ctor(JSContext *ctx,
                          JSValueConst new_target, int argc,
                          JSValueConst *argv)
{
    JSValue o = make_obj(ctx, cls_msgev, 0, 0);
    const char *t = argc >= 1 ? JS_ToCString(ctx, argv[0])
                              : 0;
    (void)new_target;
    set_str(ctx, o, "type", t ? t : "midimessage");
    if (t) JS_FreeCString(ctx, t);
    JS_SetPropertyStr(ctx, o, "data",
                      make_u8arr(ctx, (const u8 *)"", 0));
    JS_SetPropertyStr(ctx, o, "timeStamp",
                      JS_NewFloat64(ctx, md_now()));
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue d = JS_GetPropertyStr(ctx, argv[1],
                                      "data");
        if (!JS_IsUndefined(d))
            JS_SetPropertyStr(ctx, o, "data", d);
        else
            JS_FreeValue(ctx, d);
    }
    return o;
}
static JSValue connev_ctor(JSContext *ctx,
                           JSValueConst new_target, int argc,
                           JSValueConst *argv)
{
    JSValue o = make_obj(ctx, cls_connev, 0, 0);
    const char *t = argc >= 1 ? JS_ToCString(ctx, argv[0])
                              : 0;
    (void)new_target;
    set_str(ctx, o, "type", t ? t : "statechange");
    if (t) JS_FreeCString(ctx, t);
    JS_SetPropertyStr(ctx, o, "port", JS_NULL);
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue p = JS_GetPropertyStr(ctx, argv[1],
                                      "port");
        if (!JS_IsUndefined(p))
            JS_SetPropertyStr(ctx, o, "port", p);
        else
            JS_FreeValue(ctx, p);
    }
    JS_SetPropertyStr(ctx, o, "timeStamp",
                      JS_NewFloat64(ctx, md_now()));
    return o;
}
static JSValue padev_ctor(JSContext *ctx,
                          JSValueConst new_target, int argc,
                          JSValueConst *argv)
{
    JSValue o = make_obj(ctx, cls_padev, 0, 0);
    const char *t = argc >= 1 ? JS_ToCString(ctx, argv[0])
                              : 0;
    (void)new_target;
    set_str(ctx, o, "type", t ? t : "gamepadconnected");
    if (t) JS_FreeCString(ctx, t);
    JS_SetPropertyStr(ctx, o, "gamepad", JS_NULL);
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue p = JS_GetPropertyStr(ctx, argv[1],
                                      "gamepad");
        if (!JS_IsUndefined(p))
            JS_SetPropertyStr(ctx, o, "gamepad", p);
        else
            JS_FreeValue(ctx, p);
    }
    JS_SetPropertyStr(ctx, o, "timeStamp",
                      JS_NewFloat64(ctx, md_now()));
    return o;
}
static JSValue perf_now(JSContext *ctx,
                        JSValueConst this_val, int argc,
                        JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_NewFloat64(ctx, md_now());
}

/* ================= tick / lifecycle ================= */
static const u8 md_notes[4] = { 60, 64, 67, 72 };
void midi_tick(void)
{
    JSContext *ctx = g_md.ctx;
    u64 now;
    int i, fired = 0;
    if (!ctx)
        return;
    now = js_host_millis();
    /* sysex prompt settle */
    if (g_md.pend_sysex) {
        int r = midi_host_sysex_result();
        if (r >= 0) {
            JSValue res = g_md.pend_res, rej = g_md.pend_rej;
            JSValue ret, val;
            g_md.pend_sysex = 0;
            g_md.pend_res = g_md.pend_rej = JS_UNDEFINED;
            if (r == 1) {
                g_md.access_sysex = 1;
                val = access_obj(ctx);
                ret = JS_Call(ctx, res, JS_UNDEFINED, 1,
                              &val);
                JS_FreeValue(ctx, val);
            } else {
                val = md_dom_error(ctx, "SecurityError",
                                   "sysex permission "
                                   "denied");
                ret = JS_Call(ctx, rej, JS_UNDEFINED, 1,
                              &val);
                JS_FreeValue(ctx, val);
            }
            JS_FreeValue(ctx, ret);
            JS_FreeValue(ctx, res);
            JS_FreeValue(ctx, rej);
            md_marker("sysex-settle", r);
            fired = 1;
        }
    }
    /* scheduled sends -> loopback into virtual input */
    for (i = 0; i < MD_MAX_SCHED; i++) {
        if (g_md.sched[i].used && now >= g_md.sched[i].due) {
            u8 data[64];
            int len = g_md.sched[i].len;
            memcpy(data, g_md.sched[i].data, (size_t)len);
            g_md.sched[i].used = 0;
            input_deliver(ctx, data, len, md_now());
            fired = 1;
        }
    }
    /* note generator while input open */
    if (g_md.ports[0].connection && g_md.next_note_due &&
        now >= g_md.next_note_due) {
        u8 msg[3];
        g_md.next_note_due = now + 700;
        if (g_md.last_note >= 0) {
            msg[0] = 0x80;
            msg[1] = (u8)g_md.last_note;
            msg[2] = 0;
            input_deliver(ctx, msg, 3, md_now());
            g_md.last_note = -1;
        } else {
            int note = md_notes[g_md.note_idx & 3];
            g_md.note_idx++;
            msg[0] = 0x90;
            msg[1] = (u8)note;
            msg[2] = 100;
            input_deliver(ctx, msg, 3, md_now());
            g_md.last_note = note;
        }
        fired = 1;
    }
    /* virtual pad connect */
    if (g_md.pad_connect_due && now >= g_md.pad_connect_due) {
        g_md.pad_connect_due = 0;
        if (!g_md.pad_connected) {
            g_md.pad_connected = 1;
            g_md.pad_since = now;
            fire_pad_event(ctx, "gamepadconnected");
            fired = 1;
        }
    }
    /* vibration completion */
    if (g_md.vib_pending && now >= g_md.vib_due) {
        JSValue ret;
        g_md.vib_pending = 0;
        ret = JS_Call(ctx, g_md.vib_res, JS_UNDEFINED, 1,
                      (JSValueConst[]){
                          JS_NewString(ctx, "complete") });
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, g_md.vib_res);
        g_md.vib_res = JS_UNDEFINED;
        md_marker("vibrate-done", (long)g_md.vib_count);
        fired = 1;
    }
    if (fired)
        js_burst_call(md_noop_burst, 0);
}
void midi_end_page(void)
{
    int i, j;
    JSContext *ctx = g_md.ctx;
    if (ctx) {
        JS_FreeValue(ctx, g_md.glob);
        JS_FreeValue(ctx, g_md.prev_add);
        JS_FreeValue(ctx, g_md.prev_remove);
        JS_FreeValue(ctx, g_md.access_obj);
        JS_FreeValue(ctx, g_md.pend_res);
        JS_FreeValue(ctx, g_md.pend_rej);
        JS_FreeValue(ctx, g_md.vib_res);
        for (i = 0; i < g_md.access_nlisten; i++)
            JS_FreeValue(ctx, g_md.access_listen[i].fn);
        for (i = 0; i < g_md.win_nlisten; i++)
            JS_FreeValue(ctx, g_md.win_listen[i].fn);
        for (i = 0; i < MD_NPORT; i++) {
            JS_FreeValue(ctx, g_md.ports[i].obj);
            for (j = 0; j < g_md.ports[i].nlisten; j++)
                JS_FreeValue(ctx,
                             g_md.ports[i].listen[j].fn);
        }
    }
    memset(&g_md, 0, sizeof g_md);
    g_md.glob = JS_UNDEFINED;
    g_md.prev_add = JS_UNDEFINED;
    g_md.prev_remove = JS_UNDEFINED;
    g_md.access_obj = JS_UNDEFINED;
    g_md.pend_res = g_md.pend_rej = JS_UNDEFINED;
    g_md.vib_res = JS_UNDEFINED;
    g_md.last_note = -1;
    for (i = 0; i < MD_NPORT; i++)
        g_md.ports[i].obj = JS_UNDEFINED;
}
void *midi_live_table(int *size)
{
    *size = (int)sizeof g_md;
    return &g_md;
}
static void md_ensure_classes(JSContext *ctx, JSRuntime *rt)
{
    struct {
        JSClassID *id; const char *name;
        const JSCFunctionListEntry *proto; int nproto;
    } cls[] = {
        { &cls_access, "MIDIAccess", access_proto,
          (int)(sizeof access_proto /
                sizeof access_proto[0]) },
        { &cls_port, "MIDIPort", 0, 0 },
        { &cls_input, "MIDIInput", input_proto,
          (int)(sizeof input_proto /
                sizeof input_proto[0]) },
        { &cls_output, "MIDIOutput", output_proto,
          (int)(sizeof output_proto /
                sizeof output_proto[0]) },
        { &cls_inmap, "MIDIInputMap", map_proto,
          (int)(sizeof map_proto / sizeof map_proto[0]) },
        { &cls_outmap, "MIDIOutputMap", map_proto,
          (int)(sizeof map_proto / sizeof map_proto[0]) },
        { &cls_msgev, "MIDIMessageEvent", 0, 0 },
        { &cls_connev, "MIDIConnectionEvent", 0, 0 },
        { &cls_pad, "Gamepad", 0, 0 },
        { &cls_padbtn, "GamepadButton", 0, 0 },
        { &cls_padev, "GamepadEvent", 0, 0 },
        { &cls_haptic, "GamepadHapticActuator",
          haptic_proto,
          (int)(sizeof haptic_proto /
                sizeof haptic_proto[0]) },
        { &cls_iter, "MIDIPortMapIterator", iter_proto,
          (int)(sizeof iter_proto /
                sizeof iter_proto[0]) },
    };
    int i;
    for (i = 0; i < 13; i++) {
        JSClassDef def;
        JSValue proto;
        if (!*cls[i].id)
            JS_NewClassID(cls[i].id);
        memset(&def, 0, sizeof def);
        def.class_name = cls[i].name;
        def.finalizer = md_finalizer;
        JS_NewClass(rt, *cls[i].id, &def);
        proto = JS_NewObject(ctx);
        if (cls[i].proto)
            JS_SetPropertyFunctionList(ctx, proto,
                                       cls[i].proto,
                                       cls[i].nproto);
        JS_SetClassProto(ctx, *cls[i].id, proto);
    }
    /* MIDIInput/MIDIOutput inherit MIDIPort */
    JS_SetPrototype(ctx, JS_GetClassProto(ctx, cls_input),
                    JS_GetClassProto(ctx, cls_port));
    JS_SetPrototype(ctx, JS_GetClassProto(ctx, cls_output),
                    JS_GetClassProto(ctx, cls_port));
    /* map iterator protocol: Symbol.iterator on maps
     * returns entries(); iterators return themselves */
    {
        JSValue sym = JS_GetPropertyStr(ctx, g_md.glob,
                                        "Symbol");
        JSValue it = JS_GetPropertyStr(ctx, sym,
                                       "iterator");
        JSValue inmap = JS_GetClassProto(ctx, cls_inmap);
        JSValue outmap = JS_GetClassProto(ctx, cls_outmap);
        JSValue iterp = JS_GetClassProto(ctx, cls_iter);
        JS_SetProperty(ctx, inmap, JS_ValueToAtom(ctx, it),
                       JS_NewCFunction(ctx, map_entries,
                                       "[Symbol.iterator]",
                                       0));
        JS_SetProperty(ctx, outmap, JS_ValueToAtom(ctx, it),
                       JS_NewCFunction(ctx, map_entries,
                                       "[Symbol.iterator]",
                                       0));
        JS_SetProperty(ctx, iterp, JS_ValueToAtom(ctx, it),
                       JS_NewCFunction(ctx, iter_self,
                                       "[Symbol.iterator]",
                                       0));
        JS_FreeValue(ctx, iterp);
        JS_FreeValue(ctx, outmap);
        JS_FreeValue(ctx, inmap);
        JS_FreeValue(ctx, it);
        JS_FreeValue(ctx, sym);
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
void midi_install(JSContext *ctx, JSRuntime *rt,
                  JSValue glob, JSValue nav,
                  const char *url)
{
    int i;
    memset(&g_md, 0, sizeof g_md);
    g_md.ctx = ctx;
    g_md.glob = JS_DupValue(ctx, glob);
    g_md.access_obj = JS_UNDEFINED;
    g_md.pend_res = g_md.pend_rej = JS_UNDEFINED;
    g_md.vib_res = JS_UNDEFINED;
    g_md.last_note = -1;
    g_md.t0 = js_host_millis();
    for (i = 0; i < MD_NPORT; i++)
        g_md.ports[i].obj = JS_UNDEFINED;
    origin_of(url ? url : "", g_md.origin,
              sizeof g_md.origin);
    g_md.secure = url_secure(url);
    md_ensure_classes(ctx, rt);
    /* navigator surface */
    JS_SetPropertyStr(
        ctx, nav, "requestMIDIAccess",
        JS_NewCFunction(ctx, nav_request_midi,
                        "requestMIDIAccess", 1));
    JS_SetPropertyStr(
        ctx, nav, "getGamepads",
        JS_NewCFunction(ctx, nav_get_gamepads,
                        "getGamepads", 0));
    /* nonstandard simulation hooks (stated) */
    JS_SetPropertyStr(
        ctx, nav, "__alexSimulateGamepadDisconnect",
        JS_NewCFunction(ctx, sim_pad_disconnect,
                        "__alexSimulateGamepadDisconnect",
                        0));
    JS_SetPropertyStr(
        ctx, nav, "__alexSimulateGamepadConnect",
        JS_NewCFunction(ctx, sim_pad_connect,
                        "__alexSimulateGamepadConnect", 0));
    /* window gamepad listeners (chained wrap) */
    g_md.prev_add =
        JS_GetPropertyStr(ctx, glob, "addEventListener");
    g_md.prev_remove =
        JS_GetPropertyStr(ctx, glob, "removeEventListener");
    JS_SetPropertyStr(ctx, glob, "addEventListener",
                      JS_NewCFunction(ctx, md_win_add,
                                      "addEventListener", 2));
    JS_SetPropertyStr(ctx, glob, "removeEventListener",
                      JS_NewCFunction(ctx, md_win_remove,
                                      "removeEventListener",
                                      2));
    JS_SetPropertyStr(ctx, glob, "ongamepadconnected",
                      JS_NULL);
    JS_SetPropertyStr(ctx, glob, "ongamepaddisconnected",
                      JS_NULL);
    /* performance.now sharing the MIDI time origin,
     * only when the realm lacks it */
    {
        JSValue perf = JS_GetPropertyStr(ctx, glob,
                                         "performance");
        if (JS_IsUndefined(perf) || JS_IsNull(perf)) {
            JSValue p = JS_NewObject(ctx);
            JS_SetPropertyStr(
                ctx, p, "now",
                JS_NewCFunction(ctx, perf_now, "now", 0));
            JS_SetPropertyStr(
                ctx, p, "timeOrigin",
                JS_NewFloat64(ctx, (double)g_md.t0));
            JS_SetPropertyStr(ctx, glob, "performance", p);
        }
        JS_FreeValue(ctx, perf);
    }
    install_ctor(ctx, glob, "MIDIAccess", cls_access,
                 illegal_ctor);
    install_ctor(ctx, glob, "MIDIPort", cls_port,
                 illegal_ctor);
    install_ctor(ctx, glob, "MIDIInput", cls_input,
                 illegal_ctor);
    install_ctor(ctx, glob, "MIDIOutput", cls_output,
                 illegal_ctor);
    install_ctor(ctx, glob, "MIDIInputMap", cls_inmap,
                 illegal_ctor);
    install_ctor(ctx, glob, "MIDIOutputMap", cls_outmap,
                 illegal_ctor);
    install_ctor(ctx, glob, "MIDIMessageEvent", cls_msgev,
                 msgev_ctor);
    install_ctor(ctx, glob, "MIDIConnectionEvent",
                 cls_connev, connev_ctor);
    install_ctor(ctx, glob, "Gamepad", cls_pad,
                 illegal_ctor);
    install_ctor(ctx, glob, "GamepadButton", cls_padbtn,
                 illegal_ctor);
    install_ctor(ctx, glob, "GamepadEvent", cls_padev,
                 padev_ctor);
    install_ctor(ctx, glob, "GamepadHapticActuator",
                 cls_haptic, illegal_ctor);
    /* virtual pad connects shortly after load (stated;
     * no physical button press exists to wait for) */
    g_md.pad_connect_due = g_md.t0 + 800;
    md_marker("install", g_md.secure);
}