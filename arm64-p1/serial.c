/* serial.c - SERIAL-S1: Web Serial + WebHID subset,
 * JS side.  The native device picker sheet lives in
 * ui.c (shared with WEBUSB-S1, kinds 4=serial 5=hid).
 *
 * ALL hardware is SIMULATED (stated in picker UI,
 * device names and here): two virtual serial ports
 * (a loopback port whose writes echo back into its
 * readable stream, and a sensor port that answers
 * every write with a simulated temperature line) and
 * two virtual HID devices (sendReport loops back as
 * an inputreport).  Real serial/HID hardware is
 * real-device-line work; nothing here touches a real
 * bus.  Permission model: secure context only (https
 * or localhost); requestPort/requestDevice open the
 * native picker, user picks a virtual device or
 * cancels (cancel rejects NotFoundError, spec-shaped).
 * Grants persist for the page session only (stated;
 * getPorts/getDevices return granted devices, forget
 * revokes and fires disconnect).  No user-activation
 * gate (stated, same as PAY/CLIP/WEBUSB/MIDI).  One
 * picker at a time across WEBUSB+SERIAL (host busy
 * check).  Streams are a stated subset: one reader /
 * one writer lock, read() pending until data/cancel,
 * no BYOB reader, no pipeTo/tee.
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
static void sr_noop_burst(void *arg) { (void)arg; }

/* ui.c picker bridge (WEBUSB-S1 sheet): kind 4 serial
 * 5 hid; lines \n-joined rows; mode 0 open 2 close.
 * Event: 0 none, 1..n row picked, -1 cancel. */
extern int webusb_host_picker(int kind, const char *origin,
                              const char *lines, int mode);
extern int webusb_host_event(void);
extern int webusb_host_picker_busy(void);

#define SR_MAX_LISTEN 6
struct sr_listen { char type[32]; JSValue fn; };

/* ---- virtual serial ports ---- */
#define SR_NPORT 2
#define SR_RX_CAP 1024
struct sr_port {
    int vid, pid;
    const char *name;
    int granted, opened;
    int baud, data_bits, stop_bits;
    char parity[8], flow[12];
    int buffer_size;
    /* output signals */
    int sig_dtr, sig_rts, sig_break;
    /* rx queue (ring) */
    u8 rx[SR_RX_CAP];
    int rx_head, rx_len;
    /* delayed sensor reply */
    u8 pend_rx[64];
    int pend_rx_len;
    u64 pend_rx_due;
    JSValue obj, readable, writable;
    int reader_locked, writer_locked;
    int read_pending;
    JSValue read_res;
    JSValue reader_closed_res;
    struct sr_listen listen[SR_MAX_LISTEN];
    int nlisten;
};
static const struct { int vid, pid; const char *name; }
sr_port_def[SR_NPORT] = {
    { 0x1209, 0x0004, "Loopback Port (simulated)" },
    { 0x1209, 0x0005, "Sensor Port (simulated)" },
};
/* ---- virtual HID devices ---- */
#define SR_NHID 2
struct sr_hid {
    int vid, pid;
    const char *name;
    int usage_page, usage;
    int granted, opened;
    u8 feature[64];
    int feature_len;
    /* queued inputreport echo */
    int echo_pending, echo_report;
    u8 echo_data[64];
    int echo_len;
    u64 echo_due;
    JSValue obj;
    struct sr_listen listen[SR_MAX_LISTEN];
    int nlisten;
};
static const struct {
    int vid, pid; const char *name; int up, us;
} sr_hid_def[SR_NHID] = {
    { 0x1209, 0x0006, "AlexSim Keyboard (simulated)",
      0x01, 0x06 },
    { 0x1209, 0x0007, "AlexSim Sensor (simulated)",
      0xff00, 0x01 },
};

struct sr_state {
    JSContext *ctx;
    char origin[320];
    int secure;
    JSValue serial_obj, hid_obj;
    struct sr_listen serial_listen[SR_MAX_LISTEN];
    int serial_nlisten;
    struct sr_listen hid_listen[SR_MAX_LISTEN];
    int hid_nlisten;
    /* pending picker: kind 4 serial 5 hid */
    int pend_kind;
    int pend_cand[2], pend_ncand;
    JSValue pend_res, pend_rej;
    long write_count, report_count;
};
/* one contiguous live table for TAB-S2 save/restore */
static struct {
    struct sr_state sr;
    struct sr_port ports[SR_NPORT];
    struct sr_hid hids[SR_NHID];
} g_all;
#define g_sr g_all.sr
#define g_ports g_all.ports
#define g_hids g_all.hids

static JSClassID cls_serial, cls_port, cls_rstream,
    cls_wstream, cls_reader, cls_writer, cls_hid,
    cls_hiddev, cls_hidconn, cls_hidinput;

struct sr_ref { int a, b; };
static void sr_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt; (void)val; /* refs tiny, page-lifetime */
}
static void sr_marker(const char *what, long a)
{
    char buf[96];
    snprintf(buf, sizeof buf, "SERIAL %s %ld", what, a);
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
static void sappend(char *dst, const char *src, int cap)
{
    int i = 0, j = 0;
    while (dst[i] && i < cap - 1) i++;
    while (src[j] && i < cap - 1) dst[i++] = src[j++];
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
static JSValue sr_dom_error(JSContext *ctx,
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
static JSValue sr_promise(JSContext *ctx, JSValue val,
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
static JSValue sr_reject(JSContext *ctx, const char *name,
                         const char *msg)
{
    return sr_promise(ctx, sr_dom_error(ctx, name, msg), 1);
}
static JSValue sr_resolve(JSContext *ctx, JSValue val)
{
    return sr_promise(ctx, val, 0);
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
    struct sr_ref *r = malloc(sizeof *r);
    r->a = a; r->b = b;
    JS_SetOpaque(o, r);
    return o;
}
static struct sr_ref *ref_of(JSValueConst v, JSClassID cid)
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
                          struct sr_listen *tab, int *n,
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
    if (*n < SR_MAX_LISTEN) {
        scopy(tab[*n].type, type, 32);
        tab[*n].fn = JS_DupValue(ctx, argv[1]);
        (*n)++;
    }
    return JS_UNDEFINED;
}
static JSValue listen_remove(JSContext *ctx,
                             struct sr_listen *tab, int *n,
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
                        struct sr_listen *tab, int n,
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
static JSValue make_dataview(JSContext *ctx, const u8 *p,
                             int len)
{
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, glob, "DataView");
    JSValue ab = JS_NewArrayBufferCopy(ctx, p, (size_t)len);
    JSValue r = JS_CallConstructor(ctx, ctor, 1, &ab);
    JS_FreeValue(ctx, ab);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, glob);
    return r;
}
static int arr_len(JSContext *ctx, JSValueConst v)
{
    JSValue lv;
    int32_t n = 0;
    if (!JS_IsArray(ctx, v))
        return -1;
    lv = JS_GetPropertyStr(ctx, v, "length");
    JS_ToInt32(ctx, &n, lv);
    JS_FreeValue(ctx, lv);
    return (int)n;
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
static int opt_bool(JSContext *ctx, JSValueConst o,
                    const char *k, int *out)
{
    JSValue v = JS_GetPropertyStr(ctx, o, k);
    int ok = !JS_IsUndefined(v);
    if (ok)
        *out = JS_ToBool(ctx, v);
    JS_FreeValue(ctx, v);
    return ok;
}

/* ================= serial ports ================= */
static JSValue port_obj(JSContext *ctx, int idx);
static void rx_push(int idx, const u8 *p, int len)
{
    struct sr_port *port = &g_ports[idx];
    int i;
    for (i = 0; i < len; i++) {
        if (port->rx_len >= SR_RX_CAP)
            return; /* drop past cap (stated) */
        port->rx[(port->rx_head + port->rx_len) %
                 SR_RX_CAP] = p[i];
        port->rx_len++;
    }
}
static int rx_pop(int idx, u8 *out, int cap)
{
    struct sr_port *port = &g_ports[idx];
    int n = port->rx_len < cap ? port->rx_len : cap;
    int i;
    for (i = 0; i < n; i++)
        out[i] = port->rx[(port->rx_head + i) % SR_RX_CAP];
    port->rx_head = (port->rx_head + n) % SR_RX_CAP;
    port->rx_len -= n;
    return n;
}
/* settle a pending read() if data is queued */
static void read_settle(JSContext *ctx, int idx)
{
    struct sr_port *port = &g_ports[idx];
    u8 buf[256];
    int n;
    JSValue res, o, ret;
    if (!port->read_pending || port->rx_len <= 0)
        return;
    n = rx_pop(idx, buf, (int)sizeof buf);
    res = port->read_res;
    port->read_pending = 0;
    port->read_res = JS_UNDEFINED;
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "value",
                      make_u8arr(ctx, buf, n));
    set_bool(ctx, o, "done", 0);
    ret = JS_Call(ctx, res, JS_UNDEFINED, 1, &o);
    JS_FreeValue(ctx, ret);
    JS_FreeValue(ctx, o);
    JS_FreeValue(ctx, res);
    sr_marker("read", n);
}
static void port_sync(JSContext *ctx, int idx)
{
    struct sr_port *port = &g_ports[idx];
    if (JS_IsUndefined(port->obj))
        return;
    if (port->opened) {
        JS_SetPropertyStr(ctx, port->obj, "readable",
                          JS_DupValue(ctx, port->readable));
        JS_SetPropertyStr(ctx, port->obj, "writable",
                          JS_DupValue(ctx, port->writable));
    } else {
        JS_SetPropertyStr(ctx, port->obj, "readable",
                          JS_NULL);
        JS_SetPropertyStr(ctx, port->obj, "writable",
                          JS_NULL);
    }
    if (!JS_IsUndefined(port->readable))
        set_bool(ctx, port->readable, "locked",
                 port->reader_locked);
    if (!JS_IsUndefined(port->writable))
        set_bool(ctx, port->writable, "locked",
                 port->writer_locked);
}
static JSValue port_obj(JSContext *ctx, int idx)
{
    struct sr_port *port = &g_ports[idx];
    JSValue o = port->obj;
    if (!JS_IsUndefined(o))
        return JS_DupValue(ctx, o);
    o = make_obj(ctx, cls_port, idx, 0);
    JS_SetPropertyStr(ctx, o, "readable", JS_NULL);
    JS_SetPropertyStr(ctx, o, "writable", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onconnect", JS_NULL);
    JS_SetPropertyStr(ctx, o, "ondisconnect", JS_NULL);
    port->obj = JS_DupValue(ctx, o);
    port_sync(ctx, idx);
    return o;
}
static void fire_serial_event(JSContext *ctx, int idx,
                              const char *type)
{
    JSValue ev = JS_NewObject(ctx);
    JSValue port = port_obj(ctx, idx);
    set_str(ctx, ev, "type", type);
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, port));
    JS_SetPropertyStr(ctx, ev, "currentTarget",
                      JS_DupValue(ctx, g_sr.serial_obj));
    dispatch_ev(ctx, g_sr.serial_obj, g_sr.serial_listen,
                g_sr.serial_nlisten, type, ev);
    /* port-level listeners too */
    JS_SetPropertyStr(ctx, ev, "currentTarget",
                      JS_DupValue(ctx, port));
    dispatch_ev(ctx, port, g_ports[idx].listen,
                g_ports[idx].nlisten, type, ev);
    JS_FreeValue(ctx, ev);
    JS_FreeValue(ctx, port);
    sr_marker(type, idx);
}
static void port_force_close(JSContext *ctx, int idx)
{
    struct sr_port *port = &g_ports[idx];
    if (port->read_pending) {
        JSValue res = port->read_res;
        JSValue o = JS_NewObject(ctx);
        JSValue ret;
        port->read_pending = 0;
        port->read_res = JS_UNDEFINED;
        JS_SetPropertyStr(ctx, o, "value", JS_UNDEFINED);
        set_bool(ctx, o, "done", 1);
        ret = JS_Call(ctx, res, JS_UNDEFINED, 1, &o);
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, o);
        JS_FreeValue(ctx, res);
    }
    if (!JS_IsUndefined(port->reader_closed_res)) {
        JSValue ret = JS_Call(ctx, port->reader_closed_res,
                              JS_UNDEFINED, 0, 0);
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, port->reader_closed_res);
        port->reader_closed_res = JS_UNDEFINED;
    }
    port->opened = 0;
    port->reader_locked = 0;
    port->writer_locked = 0;
    port->rx_head = port->rx_len = 0;
    port->pend_rx_len = 0;
    port->pend_rx_due = 0;
    if (!JS_IsUndefined(port->readable)) {
        JS_FreeValue(ctx, port->readable);
        port->readable = JS_UNDEFINED;
    }
    if (!JS_IsUndefined(port->writable)) {
        JS_FreeValue(ctx, port->writable);
        port->writable = JS_UNDEFINED;
    }
    port_sync(ctx, idx);
}
#define PORT_OR_THROW                                       \
    struct sr_ref *r = ref_of(this_val, cls_port);          \
    if (!r)                                                 \
        return JS_ThrowTypeError(ctx, "not a SerialPort");  \
    struct sr_port *port = &g_ports[r->a];                  \
    int idx = r->a
static JSValue port_open(JSContext *ctx,
                         JSValueConst this_val, int argc,
                         JSValueConst *argv)
{
    int baud = 0, v;
    char s[16];
    PORT_OR_THROW;
    if (port->opened)
        return sr_reject(ctx, "InvalidStateError",
                         "port is already open");
    if (argc < 1 || !JS_IsObject(argv[0]) ||
        !opt_int(ctx, argv[0], "baudRate", &baud) ||
        baud <= 0)
        return sr_reject(ctx, "TypeError",
                         "baudRate is required");
    port->baud = baud;
    port->data_bits = 8;
    port->stop_bits = 1;
    scopy(port->parity, "none", sizeof port->parity);
    scopy(port->flow, "none", sizeof port->flow);
    port->buffer_size = 255;
    if (opt_int(ctx, argv[0], "dataBits", &v)) {
        if (v != 7 && v != 8)
            return sr_reject(ctx, "TypeError",
                             "dataBits must be 7 or 8");
        port->data_bits = v;
    }
    if (opt_int(ctx, argv[0], "stopBits", &v)) {
        if (v != 1 && v != 2)
            return sr_reject(ctx, "TypeError",
                             "stopBits must be 1 or 2");
        port->stop_bits = v;
    }
    if (opt_str(ctx, argv[0], "parity", s, sizeof s)) {
        if (strcmp(s, "none") && strcmp(s, "even") &&
            strcmp(s, "odd"))
            return sr_reject(ctx, "TypeError",
                             "bad parity");
        scopy(port->parity, s, sizeof port->parity);
    }
    if (opt_str(ctx, argv[0], "flowControl", s, sizeof s)) {
        if (strcmp(s, "none") && strcmp(s, "hardware"))
            return sr_reject(ctx, "TypeError",
                             "bad flowControl");
        scopy(port->flow, s, sizeof port->flow);
    }
    if (opt_int(ctx, argv[0], "bufferSize", &v) && v > 0)
        port->buffer_size = v > 65536 ? 65536 : v;
    port->opened = 1;
    port->sig_dtr = 1;
    port->sig_rts = 1;
    port->sig_break = 0;
    port->readable = make_obj(ctx, cls_rstream, idx, 0);
    set_bool(ctx, port->readable, "locked", 0);
    port->writable = make_obj(ctx, cls_wstream, idx, 0);
    set_bool(ctx, port->writable, "locked", 0);
    port_sync(ctx, idx);
    sr_marker("open", baud);
    return sr_resolve(ctx, JS_UNDEFINED);
}
static JSValue port_close(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    (void)argc; (void)argv;
    PORT_OR_THROW;
    if (!port->opened)
        return sr_reject(ctx, "InvalidStateError",
                         "port is not open");
    if (port->reader_locked || port->writer_locked)
        return sr_reject(ctx, "InvalidStateError",
                         "streams are locked");
    port_force_close(ctx, idx);
    sr_marker("close", idx);
    return sr_resolve(ctx, JS_UNDEFINED);
}
static JSValue port_get_info(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    JSValue o;
    (void)argc; (void)argv;
    PORT_OR_THROW;
    o = JS_NewObject(ctx);
    set_int(ctx, o, "usbVendorId", port->vid);
    set_int(ctx, o, "usbProductId", port->pid);
    return o;
}
static JSValue port_set_signals(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    int v;
    PORT_OR_THROW;
    if (!port->opened)
        return sr_reject(ctx, "InvalidStateError",
                         "port is not open");
    if (argc >= 1 && JS_IsObject(argv[0])) {
        if (opt_bool(ctx, argv[0], "dataTerminalReady", &v))
            port->sig_dtr = v;
        if (opt_bool(ctx, argv[0], "requestToSend", &v))
            port->sig_rts = v;
        if (opt_bool(ctx, argv[0], "break", &v))
            port->sig_break = v;
    }
    sr_marker("set-signals", port->sig_dtr * 4 +
                                 port->sig_rts * 2 +
                                 port->sig_break);
    return sr_resolve(ctx, JS_UNDEFINED);
}
static JSValue port_get_signals(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    JSValue o;
    (void)argc; (void)argv;
    PORT_OR_THROW;
    if (!port->opened)
        return sr_reject(ctx, "InvalidStateError",
                         "port is not open");
    o = JS_NewObject(ctx);
    /* simulated modem lines: clearToSend follows
     * requestToSend (loopback), dataSetReady and
     * dataCarrierDetect asserted, ringIndicator off */
    set_bool(ctx, o, "clearToSend", port->sig_rts);
    set_bool(ctx, o, "dataCarrierDetect", 1);
    set_bool(ctx, o, "dataSetReady", 1);
    set_bool(ctx, o, "ringIndicator", 0);
    return sr_resolve(ctx, o);
}
static JSValue port_forget(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    (void)argc; (void)argv;
    PORT_OR_THROW;
    if (port->opened)
        port_force_close(ctx, idx);
    if (port->granted) {
        port->granted = 0;
        fire_serial_event(ctx, idx, "disconnect");
    }
    sr_marker("forget", idx);
    return sr_resolve(ctx, JS_UNDEFINED);
}
static JSValue port_add(JSContext *ctx,
                        JSValueConst this_val, int argc,
                        JSValueConst *argv)
{
    PORT_OR_THROW;
    return listen_add(ctx, port->listen, &port->nlisten,
                      argc, argv);
}
static JSValue port_remove(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    PORT_OR_THROW;
    return listen_remove(ctx, port->listen, &port->nlisten,
                         argc, argv);
}
static const JSCFunctionListEntry port_proto[] = {
    JS_CFUNC_DEF("open", 1, port_open),
    JS_CFUNC_DEF("close", 0, port_close),
    JS_CFUNC_DEF("getInfo", 0, port_get_info),
    JS_CFUNC_DEF("setSignals", 1, port_set_signals),
    JS_CFUNC_DEF("getSignals", 0, port_get_signals),
    JS_CFUNC_DEF("forget", 0, port_forget),
    JS_CFUNC_DEF("addEventListener", 2, port_add),
    JS_CFUNC_DEF("removeEventListener", 2, port_remove),
};

/* ---- streams (stated subset) ---- */
static JSValue rstream_get_reader(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    struct sr_ref *r = ref_of(this_val, cls_rstream);
    struct sr_port *port;
    JSValue reader, prom, resolving[2];
    (void)argc; (void)argv;
    if (!r)
        return JS_ThrowTypeError(ctx, "not a stream");
    port = &g_ports[r->a];
    if (!port->opened)
        return JS_ThrowTypeError(ctx, "port is not open");
    if (port->reader_locked) {
        JSValue e = sr_dom_error(ctx, "TypeError",
                                 "ReadableStream is "
                                 "locked");
        return JS_Throw(ctx, e);
    }
    port->reader_locked = 1;
    reader = make_obj(ctx, cls_reader, r->a, 0);
    prom = JS_NewPromiseCapability(ctx, resolving);
    JS_SetPropertyStr(ctx, reader, "closed", prom);
    if (!JS_IsUndefined(port->reader_closed_res))
        JS_FreeValue(ctx, port->reader_closed_res);
    port->reader_closed_res = resolving[0];
    JS_FreeValue(ctx, resolving[1]);
    port_sync(ctx, r->a);
    return reader;
}
static JSValue rstream_cancel(JSContext *ctx,
                              JSValueConst this_val,
                              int argc,
                              JSValueConst *argv)
{
    struct sr_ref *r = ref_of(this_val, cls_rstream);
    (void)argc; (void)argv;
    if (!r)
        return sr_reject(ctx, "TypeError", "not a stream");
    if (g_ports[r->a].reader_locked)
        return sr_reject(ctx, "TypeError",
                         "ReadableStream is locked");
    g_ports[r->a].rx_head = g_ports[r->a].rx_len = 0;
    return sr_resolve(ctx, JS_UNDEFINED);
}
static const JSCFunctionListEntry rstream_proto[] = {
    JS_CFUNC_DEF("getReader", 0, rstream_get_reader),
    JS_CFUNC_DEF("cancel", 0, rstream_cancel),
};
static JSValue reader_read(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    struct sr_ref *r = ref_of(this_val, cls_reader);
    struct sr_port *port;
    JSValue prom, resolving[2];
    (void)argc; (void)argv;
    if (!r)
        return sr_reject(ctx, "TypeError", "not a reader");
    port = &g_ports[r->a];
    if (!port->opened || !port->reader_locked) {
        JSValue o = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, o, "value", JS_UNDEFINED);
        set_bool(ctx, o, "done", 1);
        return sr_resolve(ctx, o);
    }
    if (port->rx_len > 0) {
        u8 buf[256];
        int n = rx_pop(r->a, buf, (int)sizeof buf);
        JSValue o = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, o, "value",
                          make_u8arr(ctx, buf, n));
        set_bool(ctx, o, "done", 0);
        sr_marker("read", n);
        return sr_resolve(ctx, o);
    }
    if (port->read_pending)
        return sr_reject(ctx, "TypeError",
                         "a read is already pending "
                         "(stated subset)");
    prom = JS_NewPromiseCapability(ctx, resolving);
    port->read_pending = 1;
    port->read_res = resolving[0];
    JS_FreeValue(ctx, resolving[1]);
    return prom;
}
static JSValue reader_cancel(JSContext *ctx,
                             JSValueConst this_val,
                             int argc,
                             JSValueConst *argv)
{
    struct sr_ref *r = ref_of(this_val, cls_reader);
    struct sr_port *port;
    (void)argc; (void)argv;
    if (!r)
        return sr_reject(ctx, "TypeError", "not a reader");
    port = &g_ports[r->a];
    port->rx_head = port->rx_len = 0;
    if (port->read_pending) {
        JSValue res = port->read_res;
        JSValue o = JS_NewObject(ctx);
        JSValue ret;
        port->read_pending = 0;
        port->read_res = JS_UNDEFINED;
        JS_SetPropertyStr(ctx, o, "value", JS_UNDEFINED);
        set_bool(ctx, o, "done", 1);
        ret = JS_Call(ctx, res, JS_UNDEFINED, 1, &o);
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, o);
        JS_FreeValue(ctx, res);
    }
    if (!JS_IsUndefined(port->reader_closed_res)) {
        JSValue ret = JS_Call(ctx, port->reader_closed_res,
                              JS_UNDEFINED, 0, 0);
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, port->reader_closed_res);
        port->reader_closed_res = JS_UNDEFINED;
    }
    sr_marker("reader-cancel", r->a);
    return sr_resolve(ctx, JS_UNDEFINED);
}
static JSValue reader_release(JSContext *ctx,
                              JSValueConst this_val,
                              int argc,
                              JSValueConst *argv)
{
    struct sr_ref *r = ref_of(this_val, cls_reader);
    (void)argc; (void)argv;
    if (!r)
        return JS_ThrowTypeError(ctx, "not a reader");
    if (g_ports[r->a].read_pending) {
        JSValue e = sr_dom_error(ctx, "TypeError",
                                 "a read is pending");
        return JS_Throw(ctx, e);
    }
    g_ports[r->a].reader_locked = 0;
    port_sync(ctx, r->a);
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry reader_proto[] = {
    JS_CFUNC_DEF("read", 0, reader_read),
    JS_CFUNC_DEF("cancel", 0, reader_cancel),
    JS_CFUNC_DEF("releaseLock", 0, reader_release),
};
static JSValue wstream_get_writer(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    struct sr_ref *r = ref_of(this_val, cls_wstream);
    struct sr_port *port;
    JSValue writer;
    (void)argc; (void)argv;
    if (!r)
        return JS_ThrowTypeError(ctx, "not a stream");
    port = &g_ports[r->a];
    if (!port->opened)
        return JS_ThrowTypeError(ctx, "port is not open");
    if (port->writer_locked) {
        JSValue e = sr_dom_error(ctx, "TypeError",
                                 "WritableStream is "
                                 "locked");
        return JS_Throw(ctx, e);
    }
    port->writer_locked = 1;
    writer = make_obj(ctx, cls_writer, r->a, 0);
    JS_SetPropertyStr(ctx, writer, "ready",
                      sr_resolve(ctx, JS_UNDEFINED));
    JS_SetPropertyStr(ctx, writer, "closed",
                      sr_resolve(ctx, JS_UNDEFINED));
    set_int(ctx, writer, "desiredSize", 1);
    port_sync(ctx, r->a);
    return writer;
}
static const JSCFunctionListEntry wstream_proto[] = {
    JS_CFUNC_DEF("getWriter", 0, wstream_get_writer),
};
static JSValue writer_write(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    struct sr_ref *r = ref_of(this_val, cls_writer);
    struct sr_port *port;
    u8 buf[512];
    int len;
    if (!r)
        return sr_reject(ctx, "TypeError", "not a writer");
    port = &g_ports[r->a];
    if (!port->opened || !port->writer_locked)
        return sr_reject(ctx, "InvalidStateError",
                         "port is not open");
    if (argc < 1)
        return sr_reject(ctx, "TypeError",
                         "data required");
    len = get_bytes(ctx, argv[0], buf, (int)sizeof buf);
    if (len < 0)
        return sr_reject(ctx, "TypeError",
                         "invalid data");
    g_sr.write_count++;
    sr_marker("write", len);
    if (r->a == 0) {
        /* loopback: echo straight into readable */
        rx_push(0, buf, len);
        read_settle(ctx, 0);
    } else {
        /* sensor: answer with a simulated line */
        const char *reply = "TEMP=25.0\r\n";
        int n = (int)strlen(reply);
        memcpy(port->pend_rx, reply, (size_t)n);
        port->pend_rx_len = n;
        port->pend_rx_due = js_host_millis() + 200;
    }
    return sr_resolve(ctx, JS_UNDEFINED);
}
static JSValue writer_close(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    struct sr_ref *r = ref_of(this_val, cls_writer);
    (void)argc; (void)argv;
    if (!r)
        return sr_reject(ctx, "TypeError", "not a writer");
    g_ports[r->a].writer_locked = 0;
    port_sync(ctx, r->a);
    return sr_resolve(ctx, JS_UNDEFINED);
}
static JSValue writer_release(JSContext *ctx,
                              JSValueConst this_val,
                              int argc,
                              JSValueConst *argv)
{
    struct sr_ref *r = ref_of(this_val, cls_writer);
    (void)argc; (void)argv;
    if (!r)
        return JS_ThrowTypeError(ctx, "not a writer");
    g_ports[r->a].writer_locked = 0;
    port_sync(ctx, r->a);
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry writer_proto[] = {
    JS_CFUNC_DEF("write", 1, writer_write),
    JS_CFUNC_DEF("close", 0, writer_close),
    JS_CFUNC_DEF("abort", 0, writer_close),
    JS_CFUNC_DEF("releaseLock", 0, writer_release),
};

/* ================= picker ================= */
static JSValue picker_open(JSContext *ctx, int kind,
                           const char *lines,
                           const int *cand, int ncand)
{
    JSValue prom, resolving[2];
    int i;
    if (g_sr.pend_kind || webusb_host_picker_busy())
        return sr_reject(ctx, "InvalidStateError",
                         "another picker is open");
    prom = JS_NewPromiseCapability(ctx, resolving);
    g_sr.pend_kind = kind;
    g_sr.pend_res = resolving[0];
    g_sr.pend_rej = resolving[1];
    g_sr.pend_ncand = ncand;
    for (i = 0; i < ncand && i < 2; i++)
        g_sr.pend_cand[i] = cand[i];
    webusb_host_picker(kind, g_sr.origin, lines, 0);
    sr_marker("picker-open", kind);
    return prom;
}
extern int pp_allows(const char *feature); /* PERMPOL-S1 */
static JSValue serial_request_port(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    int cand[2], ncand = 0, i;
    char lines[256];
    (void)this_val;
    if (!g_sr.secure)
        return sr_reject(ctx, "NotAllowedError",
                         "Web Serial requires a secure "
                         "context");
    if (!pp_allows("serial"))
        return sr_reject(
            ctx, "NotAllowedError",
            "serial blocked by Permissions Policy");
    /* filters optional; each may pin vid/pid */
    for (i = 0; i < SR_NPORT; i++) {
        int match = 1;
        if (argc >= 1 && JS_IsObject(argv[0])) {
            JSValue filters = JS_GetPropertyStr(
                ctx, argv[0], "filters");
            if (!JS_IsUndefined(filters)) {
                int n = arr_len(ctx, filters), j;
                match = 0;
                if (n < 0) {
                    JS_FreeValue(ctx, filters);
                    return sr_reject(ctx, "TypeError",
                                     "filters must be "
                                     "an array");
                }
                for (j = 0; j < n && !match; j++) {
                    JSValue f = JS_GetPropertyUint32(
                        ctx, filters, (uint32_t)j);
                    int vid = -1, pid = -1;
                    if (JS_IsObject(f)) {
                        opt_int(ctx, f, "usbVendorId",
                                &vid);
                        opt_int(ctx, f, "usbProductId",
                                &pid);
                        if ((vid < 0 ||
                             vid == g_ports[i].vid) &&
                            (pid < 0 ||
                             pid == g_ports[i].pid))
                            match = 1;
                    }
                    JS_FreeValue(ctx, f);
                }
            }
            JS_FreeValue(ctx, filters);
        }
        if (match)
            cand[ncand++] = i;
    }
    if (ncand == 0) {
        sr_marker("request-nomatch", 0);
        return sr_reject(ctx, "NotFoundError",
                         "no port matches the filters");
    }
    lines[0] = 0;
    for (i = 0; i < ncand; i++) {
        char row[128];
        snprintf(row, sizeof row, "%s%s  %04x:%04x",
                 i ? "\n" : "", g_ports[cand[i]].name,
                 g_ports[cand[i]].vid,
                 g_ports[cand[i]].pid);
        sappend(lines, row, (int)sizeof lines);
    }
    return picker_open(ctx, 4, lines, cand, ncand);
}
static JSValue serial_get_ports(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    JSValue arr = JS_NewArray(ctx);
    int i, n = 0;
    (void)this_val; (void)argc; (void)argv;
    if (!g_sr.secure)
        return sr_reject(ctx, "NotAllowedError",
                         "Web Serial requires a secure "
                         "context");
    for (i = 0; i < SR_NPORT; i++)
        if (g_ports[i].granted)
            JS_SetPropertyUint32(ctx, arr, (uint32_t)n++,
                                 port_obj(ctx, i));
    return sr_resolve(ctx, arr);
}
static JSValue serial_add(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    (void)this_val;
    return listen_add(ctx, g_sr.serial_listen,
                      &g_sr.serial_nlisten, argc, argv);
}
static JSValue serial_remove(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    (void)this_val;
    return listen_remove(ctx, g_sr.serial_listen,
                         &g_sr.serial_nlisten, argc, argv);
}
static const JSCFunctionListEntry serial_proto[] = {
    JS_CFUNC_DEF("requestPort", 0, serial_request_port),
    JS_CFUNC_DEF("getPorts", 0, serial_get_ports),
    JS_CFUNC_DEF("addEventListener", 2, serial_add),
    JS_CFUNC_DEF("removeEventListener", 2, serial_remove),
};

/* ================= HID ================= */
static JSValue hid_obj(JSContext *ctx, int idx);
static JSValue hid_collections(JSContext *ctx, int idx)
{
    JSValue arr = JS_NewArray(ctx);
    JSValue col = JS_NewObject(ctx);
    JSValue in = JS_NewArray(ctx);
    JSValue out = JS_NewArray(ctx);
    JSValue feat = JS_NewArray(ctx);
    JSValue rep;
    rep = JS_NewObject(ctx);
    set_int(ctx, rep, "reportId", 1);
    JS_SetPropertyStr(ctx, rep, "items",
                      JS_NewArray(ctx));
    JS_SetPropertyUint32(ctx, in, 0, rep);
    rep = JS_NewObject(ctx);
    set_int(ctx, rep, "reportId", 1);
    JS_SetPropertyStr(ctx, rep, "items",
                      JS_NewArray(ctx));
    JS_SetPropertyUint32(ctx, out, 0, rep);
    rep = JS_NewObject(ctx);
    set_int(ctx, rep, "reportId", 2);
    JS_SetPropertyStr(ctx, rep, "items",
                      JS_NewArray(ctx));
    JS_SetPropertyUint32(ctx, feat, 0, rep);
    set_int(ctx, col, "usagePage", g_hids[idx].usage_page);
    set_int(ctx, col, "usage", g_hids[idx].usage);
    JS_SetPropertyStr(ctx, col, "children",
                      JS_NewArray(ctx));
    JS_SetPropertyStr(ctx, col, "inputReports", in);
    JS_SetPropertyStr(ctx, col, "outputReports", out);
    JS_SetPropertyStr(ctx, col, "featureReports", feat);
    JS_SetPropertyUint32(ctx, arr, 0, col);
    return arr;
}
static void hid_sync(JSContext *ctx, int idx)
{
    if (JS_IsUndefined(g_hids[idx].obj))
        return;
    set_bool(ctx, g_hids[idx].obj, "opened",
             g_hids[idx].opened);
}
static JSValue hid_obj(JSContext *ctx, int idx)
{
    JSValue o = g_hids[idx].obj;
    if (!JS_IsUndefined(o)) {
        hid_sync(ctx, idx);
        return JS_DupValue(ctx, o);
    }
    o = make_obj(ctx, cls_hiddev, idx, 0);
    set_bool(ctx, o, "opened", 0);
    set_int(ctx, o, "vendorId", g_hids[idx].vid);
    set_int(ctx, o, "productId", g_hids[idx].pid);
    set_str(ctx, o, "productName", g_hids[idx].name);
    JS_SetPropertyStr(ctx, o, "collections",
                      hid_collections(ctx, idx));
    JS_SetPropertyStr(ctx, o, "oninputreport", JS_NULL);
    g_hids[idx].obj = JS_DupValue(ctx, o);
    return o;
}
static void fire_hid_conn(JSContext *ctx, int idx,
                          const char *type)
{
    JSValue ev = make_obj(ctx, cls_hidconn, 0, 0);
    JSValue dev = hid_obj(ctx, idx);
    set_str(ctx, ev, "type", type);
    JS_SetPropertyStr(ctx, ev, "device",
                      JS_DupValue(ctx, dev));
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, g_sr.hid_obj));
    JS_SetPropertyStr(ctx, ev, "currentTarget",
                      JS_DupValue(ctx, g_sr.hid_obj));
    dispatch_ev(ctx, g_sr.hid_obj, g_sr.hid_listen,
                g_sr.hid_nlisten, type, ev);
    JS_FreeValue(ctx, ev);
    JS_FreeValue(ctx, dev);
    sr_marker(type, idx + 10);
}
#define HID_OR_THROW                                        \
    struct sr_ref *r = ref_of(this_val, cls_hiddev);        \
    if (!r)                                                 \
        return JS_ThrowTypeError(ctx, "not a HIDDevice");   \
    struct sr_hid *dev = &g_hids[r->a];                     \
    int idx = r->a
static JSValue hiddev_open(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    (void)argc; (void)argv;
    HID_OR_THROW;
    dev->opened = 1;
    hid_sync(ctx, idx);
    sr_marker("hid-open", idx);
    return sr_resolve(ctx, JS_UNDEFINED);
}
static JSValue hiddev_close(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HID_OR_THROW;
    dev->opened = 0;
    dev->echo_pending = 0;
    hid_sync(ctx, idx);
    sr_marker("hid-close", idx);
    return sr_resolve(ctx, JS_UNDEFINED);
}
static JSValue hiddev_forget(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    (void)argc; (void)argv;
    HID_OR_THROW;
    dev->opened = 0;
    dev->echo_pending = 0;
    hid_sync(ctx, idx);
    if (dev->granted) {
        dev->granted = 0;
        fire_hid_conn(ctx, idx, "disconnect");
    }
    sr_marker("hid-forget", idx);
    return sr_resolve(ctx, JS_UNDEFINED);
}
static JSValue hiddev_send_report(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    int32_t report = -1;
    int len;
    HID_OR_THROW;
    if (!dev->opened)
        return sr_reject(ctx, "InvalidStateError",
                         "device is not open");
    if (argc < 2)
        return sr_reject(ctx, "TypeError",
                         "reportId and data required");
    JS_ToInt32(ctx, &report, argv[0]);
    len = get_bytes(ctx, argv[1], dev->echo_data,
                    (int)sizeof dev->echo_data);
    if (len < 0)
        return sr_reject(ctx, "TypeError",
                         "invalid report data");
    dev->echo_report = (int)report;
    dev->echo_len = len;
    dev->echo_pending = 1;
    dev->echo_due = js_host_millis() + 150;
    g_sr.report_count++;
    sr_marker("hid-send", (long)report);
    return sr_resolve(ctx, JS_UNDEFINED);
}
static JSValue hiddev_send_feature(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    int32_t report = -1;
    int len;
    HID_OR_THROW;
    if (!dev->opened)
        return sr_reject(ctx, "InvalidStateError",
                         "device is not open");
    if (argc < 2)
        return sr_reject(ctx, "TypeError",
                         "reportId and data required");
    JS_ToInt32(ctx, &report, argv[0]);
    len = get_bytes(ctx, argv[1], dev->feature,
                    (int)sizeof dev->feature);
    if (len < 0)
        return sr_reject(ctx, "TypeError",
                         "invalid report data");
    dev->feature_len = len;
    sr_marker("hid-feature", (long)report);
    return sr_resolve(ctx, JS_UNDEFINED);
}
static JSValue hiddev_recv_feature(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    (void)argc; (void)argv;
    HID_OR_THROW;
    if (!dev->opened)
        return sr_reject(ctx, "InvalidStateError",
                         "device is not open");
    return sr_resolve(ctx, make_dataview(ctx, dev->feature,
                                         dev->feature_len));
}
static JSValue hiddev_add(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    HID_OR_THROW;
    return listen_add(ctx, dev->listen, &dev->nlisten,
                      argc, argv);
}
static JSValue hiddev_remove(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    HID_OR_THROW;
    return listen_remove(ctx, dev->listen, &dev->nlisten,
                         argc, argv);
}
static const JSCFunctionListEntry hiddev_proto[] = {
    JS_CFUNC_DEF("open", 0, hiddev_open),
    JS_CFUNC_DEF("close", 0, hiddev_close),
    JS_CFUNC_DEF("forget", 0, hiddev_forget),
    JS_CFUNC_DEF("sendReport", 2, hiddev_send_report),
    JS_CFUNC_DEF("sendFeatureReport", 2,
                 hiddev_send_feature),
    JS_CFUNC_DEF("receiveFeatureReport", 1,
                 hiddev_recv_feature),
    JS_CFUNC_DEF("addEventListener", 2, hiddev_add),
    JS_CFUNC_DEF("removeEventListener", 2, hiddev_remove),
};
static JSValue hid_request_device(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    JSValue filters;
    int cand[2], ncand = 0, i, n;
    char lines[256];
    (void)this_val;
    if (!g_sr.secure)
        return sr_reject(ctx, "NotAllowedError",
                         "WebHID requires a secure "
                         "context");
    if (!pp_allows("hid"))
        return sr_reject(
            ctx, "NotAllowedError",
            "hid blocked by Permissions Policy");
    if (argc < 1 || !JS_IsObject(argv[0]))
        return sr_reject(ctx, "TypeError",
                         "options with filters required");
    filters = JS_GetPropertyStr(ctx, argv[0], "filters");
    n = arr_len(ctx, filters);
    if (n < 1) {
        JS_FreeValue(ctx, filters);
        return sr_reject(ctx, "TypeError",
                         "filters must be a non-empty "
                         "array");
    }
    for (i = 0; i < SR_NHID; i++) {
        int match = 0, j;
        for (j = 0; j < n && !match; j++) {
            JSValue f = JS_GetPropertyUint32(ctx, filters,
                                             (uint32_t)j);
            int vid = -1, pid = -1, up = -1, us = -1;
            if (JS_IsObject(f)) {
                opt_int(ctx, f, "vendorId", &vid);
                opt_int(ctx, f, "productId", &pid);
                opt_int(ctx, f, "usagePage", &up);
                opt_int(ctx, f, "usage", &us);
                if ((vid < 0 || vid == g_hids[i].vid) &&
                    (pid < 0 || pid == g_hids[i].pid) &&
                    (up < 0 ||
                     up == g_hids[i].usage_page) &&
                    (us < 0 || us == g_hids[i].usage))
                    match = 1;
            }
            JS_FreeValue(ctx, f);
        }
        if (match)
            cand[ncand++] = i;
    }
    JS_FreeValue(ctx, filters);
    if (ncand == 0) {
        sr_marker("hid-nomatch", 0);
        return sr_reject(ctx, "NotFoundError",
                         "no device matches the filters");
    }
    lines[0] = 0;
    for (i = 0; i < ncand; i++) {
        char row[128];
        snprintf(row, sizeof row, "%s%s  %04x:%04x",
                 i ? "\n" : "", g_hids[cand[i]].name,
                 g_hids[cand[i]].vid, g_hids[cand[i]].pid);
        sappend(lines, row, (int)sizeof lines);
    }
    return picker_open(ctx, 5, lines, cand, ncand);
}
static JSValue hid_get_devices(JSContext *ctx,
                               JSValueConst this_val,
                               int argc,
                               JSValueConst *argv)
{
    JSValue arr = JS_NewArray(ctx);
    int i, n = 0;
    (void)this_val; (void)argc; (void)argv;
    if (!g_sr.secure)
        return sr_reject(ctx, "NotAllowedError",
                         "WebHID requires a secure "
                         "context");
    for (i = 0; i < SR_NHID; i++)
        if (g_hids[i].granted)
            JS_SetPropertyUint32(ctx, arr, (uint32_t)n++,
                                 hid_obj(ctx, i));
    return sr_resolve(ctx, arr);
}
static JSValue hid_add(JSContext *ctx,
                       JSValueConst this_val, int argc,
                       JSValueConst *argv)
{
    (void)this_val;
    return listen_add(ctx, g_sr.hid_listen,
                      &g_sr.hid_nlisten, argc, argv);
}
static JSValue hid_remove(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    (void)this_val;
    return listen_remove(ctx, g_sr.hid_listen,
                         &g_sr.hid_nlisten, argc, argv);
}
static const JSCFunctionListEntry hid_proto[] = {
    JS_CFUNC_DEF("requestDevice", 1, hid_request_device),
    JS_CFUNC_DEF("getDevices", 0, hid_get_devices),
    JS_CFUNC_DEF("addEventListener", 2, hid_add),
    JS_CFUNC_DEF("removeEventListener", 2, hid_remove),
};
static JSValue hidconn_ctor(JSContext *ctx,
                            JSValueConst new_target, int argc,
                            JSValueConst *argv)
{
    JSValue o = make_obj(ctx, cls_hidconn, 0, 0);
    const char *t = argc >= 1 ? JS_ToCString(ctx, argv[0])
                              : 0;
    (void)new_target;
    set_str(ctx, o, "type", t ? t : "connect");
    if (t) JS_FreeCString(ctx, t);
    JS_SetPropertyStr(ctx, o, "device", JS_NULL);
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue d = JS_GetPropertyStr(ctx, argv[1],
                                      "device");
        if (!JS_IsUndefined(d))
            JS_SetPropertyStr(ctx, o, "device", d);
        else
            JS_FreeValue(ctx, d);
    }
    return o;
}
static JSValue hidinput_ctor(JSContext *ctx,
                             JSValueConst new_target,
                             int argc, JSValueConst *argv)
{
    JSValue o = make_obj(ctx, cls_hidinput, 0, 0);
    const char *t = argc >= 1 ? JS_ToCString(ctx, argv[0])
                              : 0;
    (void)new_target;
    set_str(ctx, o, "type", t ? t : "inputreport");
    if (t) JS_FreeCString(ctx, t);
    JS_SetPropertyStr(ctx, o, "device", JS_NULL);
    set_int(ctx, o, "reportId", 0);
    JS_SetPropertyStr(ctx, o, "data",
                      make_dataview(ctx, (const u8 *)"", 0));
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue d = JS_GetPropertyStr(ctx, argv[1],
                                      "device");
        int rid = 0;
        if (!JS_IsUndefined(d))
            JS_SetPropertyStr(ctx, o, "device", d);
        else
            JS_FreeValue(ctx, d);
        if (opt_int(ctx, argv[1], "reportId", &rid))
            set_int(ctx, o, "reportId", rid);
        d = JS_GetPropertyStr(ctx, argv[1], "data");
        if (!JS_IsUndefined(d))
            JS_SetPropertyStr(ctx, o, "data", d);
        else
            JS_FreeValue(ctx, d);
    }
    return o;
}

/* ================= tick / lifecycle ================= */
void serial_tick(void)
{
    JSContext *ctx = g_sr.ctx;
    u64 now;
    int i, fired = 0;
    if (!ctx)
        return;
    now = js_host_millis();
    /* sensor replies due */
    for (i = 0; i < SR_NPORT; i++) {
        struct sr_port *port = &g_ports[i];
        if (port->pend_rx_len && now >= port->pend_rx_due) {
            rx_push(i, port->pend_rx, port->pend_rx_len);
            port->pend_rx_len = 0;
            port->pend_rx_due = 0;
            read_settle(ctx, i);
            fired = 1;
        }
    }
    /* HID inputreport echoes due */
    for (i = 0; i < SR_NHID; i++) {
        struct sr_hid *dev = &g_hids[i];
        if (dev->echo_pending && now >= dev->echo_due) {
            JSValue ev, obj;
            dev->echo_pending = 0;
            if (!dev->opened)
                continue;
            obj = hid_obj(ctx, i);
            ev = make_obj(ctx, cls_hidinput, 0, 0);
            set_str(ctx, ev, "type", "inputreport");
            JS_SetPropertyStr(ctx, ev, "device",
                              JS_DupValue(ctx, obj));
            set_int(ctx, ev, "reportId", dev->echo_report);
            JS_SetPropertyStr(
                ctx, ev, "data",
                make_dataview(ctx, dev->echo_data,
                              dev->echo_len));
            JS_SetPropertyStr(ctx, ev, "target",
                              JS_DupValue(ctx, obj));
            JS_SetPropertyStr(ctx, ev, "currentTarget",
                              JS_DupValue(ctx, obj));
            dispatch_ev(ctx, obj, dev->listen, dev->nlisten,
                        "inputreport", ev);
            JS_FreeValue(ctx, ev);
            JS_FreeValue(ctx, obj);
            sr_marker("hid-input", dev->echo_report);
            fired = 1;
        }
    }
    /* picker settle */
    if (g_sr.pend_kind) {
        int ev = webusb_host_event();
        if (ev) {
            int kind = g_sr.pend_kind;
            JSValue res = g_sr.pend_res, rej = g_sr.pend_rej;
            JSValue ret, val;
            g_sr.pend_kind = 0;
            g_sr.pend_res = g_sr.pend_rej = JS_UNDEFINED;
            webusb_host_picker(0, "", "", 2);
            if (ev < 0) {
                sr_marker("picker-cancel", kind);
                val = sr_dom_error(ctx, "NotFoundError",
                                   "user cancelled the "
                                   "picker");
                ret = JS_Call(ctx, rej, JS_UNDEFINED, 1,
                              &val);
            } else if (kind == 4) {
                int idx = g_sr.pend_cand[ev - 1];
                int was = g_ports[idx].granted;
                g_ports[idx].granted = 1;
                sr_marker("grant", idx);
                val = port_obj(ctx, idx);
                ret = JS_Call(ctx, res, JS_UNDEFINED, 1,
                              &val);
                if (!was)
                    fire_serial_event(ctx, idx, "connect");
            } else {
                int idx = g_sr.pend_cand[ev - 1];
                int was = g_hids[idx].granted;
                JSValue arr = JS_NewArray(ctx);
                g_hids[idx].granted = 1;
                sr_marker("hid-grant", idx);
                JS_SetPropertyUint32(ctx, arr, 0,
                                     hid_obj(ctx, idx));
                val = arr;
                ret = JS_Call(ctx, res, JS_UNDEFINED, 1,
                              &val);
                if (!was)
                    fire_hid_conn(ctx, idx, "connect");
            }
            JS_FreeValue(ctx, ret);
            JS_FreeValue(ctx, val);
            JS_FreeValue(ctx, res);
            JS_FreeValue(ctx, rej);
            fired = 1;
        }
    }
    if (fired)
        js_burst_call(sr_noop_burst, 0);
}
void serial_end_page(void)
{
    int i, j;
    JSContext *ctx = g_sr.ctx;
    if (g_sr.pend_kind) {
        webusb_host_picker(0, "", "", 2);
        g_sr.pend_kind = 0;
    }
    if (ctx) {
        JS_FreeValue(ctx, g_sr.serial_obj);
        JS_FreeValue(ctx, g_sr.hid_obj);
        JS_FreeValue(ctx, g_sr.pend_res);
        JS_FreeValue(ctx, g_sr.pend_rej);
        for (i = 0; i < g_sr.serial_nlisten; i++)
            JS_FreeValue(ctx, g_sr.serial_listen[i].fn);
        for (i = 0; i < g_sr.hid_nlisten; i++)
            JS_FreeValue(ctx, g_sr.hid_listen[i].fn);
        for (i = 0; i < SR_NPORT; i++) {
            struct sr_port *port = &g_ports[i];
            JS_FreeValue(ctx, port->obj);
            JS_FreeValue(ctx, port->readable);
            JS_FreeValue(ctx, port->writable);
            JS_FreeValue(ctx, port->read_res);
            JS_FreeValue(ctx, port->reader_closed_res);
            for (j = 0; j < port->nlisten; j++)
                JS_FreeValue(ctx, port->listen[j].fn);
        }
        for (i = 0; i < SR_NHID; i++) {
            JS_FreeValue(ctx, g_hids[i].obj);
            for (j = 0; j < g_hids[i].nlisten; j++)
                JS_FreeValue(ctx, g_hids[i].listen[j].fn);
        }
    }
    /* reset virtual hardware to power-on state */
    for (i = 0; i < SR_NPORT; i++) {
        memset(&g_ports[i], 0, sizeof g_ports[i]);
        g_ports[i].vid = sr_port_def[i].vid;
        g_ports[i].pid = sr_port_def[i].pid;
        g_ports[i].name = sr_port_def[i].name;
        g_ports[i].obj = JS_UNDEFINED;
        g_ports[i].readable = JS_UNDEFINED;
        g_ports[i].writable = JS_UNDEFINED;
        g_ports[i].read_res = JS_UNDEFINED;
        g_ports[i].reader_closed_res = JS_UNDEFINED;
    }
    for (i = 0; i < SR_NHID; i++) {
        memset(&g_hids[i], 0, sizeof g_hids[i]);
        g_hids[i].vid = sr_hid_def[i].vid;
        g_hids[i].pid = sr_hid_def[i].pid;
        g_hids[i].usage_page = sr_hid_def[i].up;
        g_hids[i].usage = sr_hid_def[i].us;
        g_hids[i].name = sr_hid_def[i].name;
        g_hids[i].obj = JS_UNDEFINED;
    }
    memset(&g_sr, 0, sizeof g_sr);
    g_sr.serial_obj = JS_UNDEFINED;
    g_sr.hid_obj = JS_UNDEFINED;
    g_sr.pend_res = g_sr.pend_rej = JS_UNDEFINED;
}
void *serial_live_table(int *size)
{
    *size = (int)sizeof g_all;
    return &g_all;
}
static void sr_ensure_classes(JSContext *ctx, JSRuntime *rt)
{
    struct {
        JSClassID *id; const char *name;
        const JSCFunctionListEntry *proto; int nproto;
    } cls[] = {
        { &cls_serial, "Serial", serial_proto,
          (int)(sizeof serial_proto /
                sizeof serial_proto[0]) },
        { &cls_port, "SerialPort", port_proto,
          (int)(sizeof port_proto / sizeof port_proto[0]) },
        { &cls_rstream, "ReadableStream", rstream_proto,
          (int)(sizeof rstream_proto /
                sizeof rstream_proto[0]) },
        { &cls_wstream, "WritableStream", wstream_proto,
          (int)(sizeof wstream_proto /
                sizeof wstream_proto[0]) },
        { &cls_reader, "ReadableStreamDefaultReader",
          reader_proto,
          (int)(sizeof reader_proto /
                sizeof reader_proto[0]) },
        { &cls_writer, "WritableStreamDefaultWriter",
          writer_proto,
          (int)(sizeof writer_proto /
                sizeof writer_proto[0]) },
        { &cls_hid, "HID", hid_proto,
          (int)(sizeof hid_proto / sizeof hid_proto[0]) },
        { &cls_hiddev, "HIDDevice", hiddev_proto,
          (int)(sizeof hiddev_proto /
                sizeof hiddev_proto[0]) },
        { &cls_hidconn, "HIDConnectionEvent", 0, 0 },
        { &cls_hidinput, "HIDInputReportEvent", 0, 0 },
    };
    int i;
    for (i = 0; i < 10; i++) {
        JSClassDef def;
        JSValue proto;
        if (!*cls[i].id)
            JS_NewClassID(cls[i].id);
        memset(&def, 0, sizeof def);
        def.class_name = cls[i].name;
        def.finalizer = sr_finalizer;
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
void serial_install(JSContext *ctx, JSRuntime *rt,
                    JSValue glob, JSValue nav,
                    const char *url)
{
    {
        int i;
        memset(&g_all, 0, sizeof g_all);
        for (i = 0; i < SR_NPORT; i++) {
            g_ports[i].vid = sr_port_def[i].vid;
            g_ports[i].pid = sr_port_def[i].pid;
            g_ports[i].name = sr_port_def[i].name;
            g_ports[i].obj = JS_UNDEFINED;
            g_ports[i].readable = JS_UNDEFINED;
            g_ports[i].writable = JS_UNDEFINED;
            g_ports[i].read_res = JS_UNDEFINED;
            g_ports[i].reader_closed_res = JS_UNDEFINED;
        }
        for (i = 0; i < SR_NHID; i++) {
            g_hids[i].vid = sr_hid_def[i].vid;
            g_hids[i].pid = sr_hid_def[i].pid;
            g_hids[i].usage_page = sr_hid_def[i].up;
            g_hids[i].usage = sr_hid_def[i].us;
            g_hids[i].name = sr_hid_def[i].name;
            g_hids[i].obj = JS_UNDEFINED;
        }
    }
    g_sr.ctx = ctx;
    g_sr.serial_obj = JS_UNDEFINED;
    g_sr.hid_obj = JS_UNDEFINED;
    g_sr.pend_res = g_sr.pend_rej = JS_UNDEFINED;
    origin_of(url ? url : "", g_sr.origin,
              sizeof g_sr.origin);
    g_sr.secure = url_secure(url);
    sr_ensure_classes(ctx, rt);
    g_sr.serial_obj = make_obj(ctx, cls_serial, 0, 0);
    JS_SetPropertyStr(ctx, g_sr.serial_obj, "onconnect",
                      JS_NULL);
    JS_SetPropertyStr(ctx, g_sr.serial_obj, "ondisconnect",
                      JS_NULL);
    JS_SetPropertyStr(ctx, nav, "serial",
                      JS_DupValue(ctx, g_sr.serial_obj));
    g_sr.hid_obj = make_obj(ctx, cls_hid, 0, 0);
    JS_SetPropertyStr(ctx, g_sr.hid_obj, "onconnect",
                      JS_NULL);
    JS_SetPropertyStr(ctx, g_sr.hid_obj, "ondisconnect",
                      JS_NULL);
    JS_SetPropertyStr(ctx, nav, "hid",
                      JS_DupValue(ctx, g_sr.hid_obj));
    install_ctor(ctx, glob, "Serial", cls_serial,
                 illegal_ctor);
    install_ctor(ctx, glob, "SerialPort", cls_port,
                 illegal_ctor);
    install_ctor(ctx, glob, "HID", cls_hid, illegal_ctor);
    install_ctor(ctx, glob, "HIDDevice", cls_hiddev,
                 illegal_ctor);
    install_ctor(ctx, glob, "HIDConnectionEvent",
                 cls_hidconn, hidconn_ctor);
    install_ctor(ctx, glob, "HIDInputReportEvent",
                 cls_hidinput, hidinput_ctor);
    sr_marker("install", g_sr.secure);
}
