/* webusb.c - WEBUSB-S1: WebUSB + Web Bluetooth +
 * Web NFC subset, JS side.  Native device picker
 * sheet lives in ui.c.
 *
 * ALL hardware is SIMULATED (stated in picker UI,
 * device names and here): two virtual USB gadgets
 * (loopback echo + sensor), one virtual BLE
 * peripheral (heart-rate / battery / echo GATT),
 * one virtual NFC tag.  Real USB/BT/NFC radios are
 * real-device-line work; nothing here touches a
 * real bus.  Permission model: secure context only
 * (https or localhost); requestDevice/scan/write
 * open the native picker, user picks a virtual
 * device or cancels (cancel rejects NotFoundError
 * for USB/BT, AbortError for NFC, spec-shaped).
 * USB grants persist for the page session only
 * (stated; getDevices returns granted devices).
 * No user-activation gate (stated, same as
 * PAY/CLIP).  One picker at a time.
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
static void wu_noop_burst(void *arg) { (void)arg; }

/* ui.c picker bridge: kind 1 usb 2 bt 3 nfc;
 * lines \n-joined device rows; mode 0 open 2 close.
 * Event: 0 none, 1..n row picked, -1 cancel. */
extern int webusb_host_picker(int kind, const char *origin,
                              const char *lines, int mode);
extern int webusb_host_event(void);
extern int webusb_host_picker_busy(void);

#define WU_MAX_LISTEN 6
struct wu_listen { char type[40]; JSValue fn; };

/* ---- virtual USB gadgets ---- */
struct usb_dev {
    int vid, pid;
    const char *serial, *mfr, *product;
    int granted, opened, claimed; /* iface 0 */
    u8 echo[256]; int echo_len;
    JSValue obj;
};
static struct usb_dev g_usb_devs[2] = {
    { 0x1209, 0x0001, "SIM-USB-001", "AlexSim",
      "Loopback Gadget (simulated)", 0, 0, 0, {0}, 0,
      JS_UNDEFINED },
    { 0x1209, 0x0002, "SIM-USB-002", "AlexSim",
      "Sensor Gadget (simulated)", 0, 0, 0, {0}, 0,
      JS_UNDEFINED },
};
/* ---- virtual BLE peripheral ---- */
struct bt_char {
    const char *uuid;   /* canonical 128-bit */
    const char *name;
    int props; /* 1 read 2 write 4 notify */
    u8 val[64]; int vlen;
    int notifying;
    JSValue obj;
    struct wu_listen listen[WU_MAX_LISTEN];
    int nlisten;
};
struct bt_svc {
    const char *uuid; const char *name;
    struct bt_char chars[2]; int nchars;
    JSValue obj;
};
static struct bt_svc g_bt_svcs[3] = {
    { "0000180d-0000-1000-8000-00805f9b34fb",
      "heart_rate",
      { { "00002a37-0000-1000-8000-00805f9b34fb",
          "heart_rate_measurement", 1 | 4,
          {0, 72}, 2, 0, JS_UNDEFINED, {{0}}, 0 },
        { "00002a38-0000-1000-8000-00805f9b34fb",
          "body_sensor_location", 1,
          {1}, 1, 0, JS_UNDEFINED, {{0}}, 0 } },
      2, JS_UNDEFINED },
    { "0000180f-0000-1000-8000-00805f9b34fb",
      "battery_service",
      { { "00002a19-0000-1000-8000-00805f9b34fb",
          "battery_level", 1,
          {79}, 1, 0, JS_UNDEFINED, {{0}}, 0 } },
      1, JS_UNDEFINED },
    { "0000fff0-0000-1000-8000-00805f9b34fb",
      "fff0",
      { { "0000fff1-0000-1000-8000-00805f9b34fb",
          "fff1", 1 | 2,
          {'S','I','M'}, 3, 0, JS_UNDEFINED, {{0}}, 0 } },
      1, JS_UNDEFINED },
};
static int g_bt_connected;
static JSValue g_bt_obj = JS_UNDEFINED;
static JSValue g_gatt_obj = JS_UNDEFINED;
static struct wu_listen g_bt_listen[WU_MAX_LISTEN];
static int g_bt_nlisten;
static u64 g_bt_next_notify;
static int g_bt_bpm = 72;

/* ---- virtual NFC tag ---- */
static char g_nfc_text[128] = "Hello NFC (simulated)";
static char g_nfc_url[128] = "https://example.com/sim-tag";
#define NFC_MAX_READERS 4
struct nfc_reader {
    int used, scanning;
    JSValue obj;
    struct wu_listen listen[WU_MAX_LISTEN];
    int nlisten;
    u64 reading_due; /* 0 none */
};
static struct nfc_reader g_nfc[NFC_MAX_READERS];

struct wu_state {
    JSContext *ctx;
    char origin[320];
    int secure;
    /* pending picker */
    int pend_kind; /* 0 none 1 usb 2 bt 3 nfcscan 4 nfcwrite */
    JSValue pend_res, pend_rej;
    int pend_cand[2]; int pend_ncand;
    int pend_reader;
    char pend_write[128];
    struct wu_listen usb_listen[WU_MAX_LISTEN];
    int usb_nlisten;
};
static struct wu_state g_wu;

static JSClassID cls_usb, cls_usbdev, cls_usbcfg,
    cls_usbiface, cls_usbalt, cls_usbep, cls_usbin,
    cls_usbout, cls_bt, cls_btdev, cls_gatt, cls_svc,
    cls_char, cls_ndef, cls_ndefmsg, cls_ndefrec;

struct wu_ref { int a, b; }; /* opaque indices */
static void wu_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    /* opaque freed by class-specific lookup below is
       not available generically; refs are tiny and
       page-lifetime (stated cap by construction) */
    (void)val;
}

static void wu_marker(const char *what, long a)
{
    char buf[96];
    snprintf(buf, sizeof buf, "WEBUSB %s %ld", what, a);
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
static JSValue wu_dom_error(JSContext *ctx,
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
static JSValue wu_promise(JSContext *ctx, JSValue val,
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
static JSValue wu_reject(JSContext *ctx, const char *name,
                         const char *msg)
{
    return wu_promise(ctx, wu_dom_error(ctx, name, msg), 1);
}
static JSValue wu_resolve(JSContext *ctx, JSValue val)
{
    return wu_promise(ctx, val, 0);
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
static int get_int(JSContext *ctx, JSValueConst o,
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
static int arr_len(JSContext *ctx, JSValueConst v)
{
    JSValue lv = JS_GetPropertyStr(ctx, v, "length");
    int32_t n = 0;
    JS_ToInt32(ctx, &n, lv);
    JS_FreeValue(ctx, lv);
    return n < 0 ? 0 : (int)n;
}
static int get_bytes(JSContext *ctx, JSValueConst v,
                     u8 *out, int cap)
{
    size_t len = 0, off = 0, tlen = 0;
    uint8_t *p = JS_GetArrayBuffer(ctx, &len, v);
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
static JSValue make_dataview(JSContext *ctx, const u8 *p,
                             int len)
{
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, glob, "DataView");
    JSValue ab = JS_NewArrayBufferCopy(ctx, p, (size_t)len);
    JSValue dv = JS_CallConstructor(ctx, ctor, 1, &ab);
    JS_FreeValue(ctx, ab);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, glob);
    return dv;
}
static JSValue make_obj(JSContext *ctx, JSClassID cid,
                        int a, int b)
{
    JSValue o = JS_NewObjectClass(ctx, cid);
    struct wu_ref *r = malloc(sizeof *r);
    r->a = a; r->b = b;
    JS_SetOpaque(o, r);
    return o;
}
static struct wu_ref *ref_of(JSValueConst v, JSClassID cid)
{
    return JS_GetOpaque(v, cid);
}
/* generic listener add/remove/dispatch */
static JSValue listen_add(JSContext *ctx,
                          struct wu_listen *tab, int *n,
                          int argc, JSValueConst *argv)
{
    char type[40];
    if (argc < 2 || !JS_IsString(argv[0]) ||
        !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    {
        const char *s = JS_ToCString(ctx, argv[0]);
        scopy(type, s ? s : "", sizeof type);
        if (s) JS_FreeCString(ctx, s);
    }
    if (*n < WU_MAX_LISTEN) {
        scopy(tab[*n].type, type, 40);
        tab[*n].fn = JS_DupValue(ctx, argv[1]);
        (*n)++;
    }
    return JS_UNDEFINED;
}
static JSValue listen_remove(JSContext *ctx,
                             struct wu_listen *tab, int *n,
                             int argc, JSValueConst *argv)
{
    char type[40];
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
static void dispatch(JSContext *ctx, JSValue target,
                     struct wu_listen *tab, int n,
                     const char *type, JSValue extra)
{
    JSValue ev = JS_NewObject(ctx);
    char prop[56];
    JSValue handler;
    int i;
    set_str(ctx, ev, "type", type);
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, target));
    JS_SetPropertyStr(ctx, ev, "currentTarget",
                      JS_DupValue(ctx, target));
    if (!JS_IsUndefined(extra))
        JS_SetPropertyStr(ctx, ev, "device", extra);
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
    JS_FreeValue(ctx, ev);
}
static JSValue illegal_ctor(JSContext *ctx,
                            JSValueConst new_target,
                            int argc, JSValueConst *argv)
{
    (void)new_target; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
/* open picker; returns promise or NULL-ish via *err */
static JSValue picker_open(JSContext *ctx, int kind,
                           const char *lines,
                           const int *cand, int ncand,
                           int reader)
{
    JSValue prom, resolving[2];
    int i;
    if (g_wu.pend_kind || webusb_host_picker_busy())
        return wu_reject(ctx, "InvalidStateError",
                         "another picker is open");
    prom = JS_NewPromiseCapability(ctx, resolving);
    g_wu.pend_kind = kind;
    g_wu.pend_res = resolving[0];
    g_wu.pend_rej = resolving[1];
    g_wu.pend_ncand = ncand;
    for (i = 0; i < ncand && i < 2; i++)
        g_wu.pend_cand[i] = cand[i];
    g_wu.pend_reader = reader;
    webusb_host_picker(kind == 4 ? 3 : kind, g_wu.origin,
                       lines, 0);
    wu_marker("picker-open", kind);
    return prom;
}

/* ================= WebUSB ================= */
static JSValue usb_device_obj(JSContext *ctx, int idx);
static JSValue usb_config_obj(JSContext *ctx, int idx)
{
    JSValue cfg = make_obj(ctx, cls_usbcfg, idx, 0);
    JSValue ifaces = JS_NewArray(ctx);
    JSValue iface = make_obj(ctx, cls_usbiface, idx, 0);
    JSValue alts = JS_NewArray(ctx);
    JSValue alt = make_obj(ctx, cls_usbalt, idx, 0);
    JSValue eps = JS_NewArray(ctx);
    int e;
    static const struct { int num; const char *dir; }
    epdef[2] = { {1, "in"}, {2, "out"} };
    for (e = 0; e < 2; e++) {
        JSValue ep = make_obj(ctx, cls_usbep, idx, e);
        set_int(ctx, ep, "endpointNumber", epdef[e].num);
        set_str(ctx, ep, "direction", epdef[e].dir);
        set_str(ctx, ep, "type", "bulk");
        set_int(ctx, ep, "packetSize", 64);
        JS_SetPropertyUint32(ctx, eps, (uint32_t)e, ep);
    }
    set_int(ctx, alt, "alternateSetting", 0);
    set_int(ctx, alt, "interfaceClass", 0xff);
    set_int(ctx, alt, "interfaceSubclass", 0);
    set_int(ctx, alt, "interfaceProtocol", 0);
    JS_SetPropertyStr(ctx, alt, "endpoints", eps);
    JS_SetPropertyUint32(ctx, alts, 0, alt);
    set_int(ctx, iface, "interfaceNumber", 0);
    set_bool(ctx, iface, "claimed",
             g_usb_devs[idx].claimed);
    JS_SetPropertyStr(ctx, iface, "alternate",
                      JS_DupValue(ctx, alt));
    JS_SetPropertyStr(ctx, iface, "alternates", alts);
    JS_SetPropertyUint32(ctx, ifaces, 0, iface);
    set_int(ctx, cfg, "configurationValue", 1);
    JS_SetPropertyStr(ctx, cfg, "interfaces", ifaces);
    return cfg;
}
static void usb_sync_props(JSContext *ctx, int idx)
{
    struct usb_dev *d = &g_usb_devs[idx];
    if (JS_IsUndefined(d->obj))
        return;
    set_bool(ctx, d->obj, "opened", d->opened);
    if (d->opened)
        JS_SetPropertyStr(ctx, d->obj, "configuration",
                          usb_config_obj(ctx, idx));
    else
        JS_SetPropertyStr(ctx, d->obj, "configuration",
                          JS_NULL);
    JSValue cfgs = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, cfgs, 0,
                         usb_config_obj(ctx, idx));
    JS_SetPropertyStr(ctx, d->obj, "configurations", cfgs);
}
static JSValue usb_device_obj(JSContext *ctx, int idx)
{
    struct usb_dev *d = &g_usb_devs[idx];
    JSValue o;
    if (!JS_IsUndefined(d->obj))
        return JS_DupValue(ctx, d->obj);
    o = make_obj(ctx, cls_usbdev, idx, 0);
    set_int(ctx, o, "usbVersionMajor", 2);
    set_int(ctx, o, "usbVersionMinor", 0);
    set_int(ctx, o, "usbVersionSubminor", 0);
    set_int(ctx, o, "deviceClass", 0xff);
    set_int(ctx, o, "deviceSubclass", 0);
    set_int(ctx, o, "deviceProtocol", 0);
    set_int(ctx, o, "vendorId", d->vid);
    set_int(ctx, o, "productId", d->pid);
    set_int(ctx, o, "deviceVersionMajor", 1);
    set_int(ctx, o, "deviceVersionMinor", 0);
    set_int(ctx, o, "deviceVersionSubminor", 0);
    set_str(ctx, o, "manufacturerName", d->mfr);
    set_str(ctx, o, "productName", d->product);
    set_str(ctx, o, "serialNumber", d->serial);
    d->obj = JS_DupValue(ctx, o);
    usb_sync_props(ctx, idx);
    return o;
}
static struct usb_dev *usbdev_of(JSContext *ctx,
                                 JSValueConst v, int *idx)
{
    struct wu_ref *r = ref_of(v, cls_usbdev);
    (void)ctx;
    if (!r) return 0;
    *idx = r->a;
    return &g_usb_devs[r->a];
}
#define USBDEV_OR_THROW \
    int idx = 0; \
    struct usb_dev *d = usbdev_of(ctx, this_val, &idx); \
    if (!d) return JS_ThrowTypeError(ctx, \
                                     "Illegal invocation")
static JSValue usbdev_open(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    USBDEV_OR_THROW; (void)argc; (void)argv;
    d->opened = 1;
    usb_sync_props(ctx, idx);
    wu_marker("usb-open", idx);
    return wu_resolve(ctx, JS_UNDEFINED);
}
static JSValue usbdev_close(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    USBDEV_OR_THROW; (void)argc; (void)argv;
    d->opened = 0;
    d->claimed = 0;
    usb_sync_props(ctx, idx);
    return wu_resolve(ctx, JS_UNDEFINED);
}
static JSValue usbdev_reset(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    USBDEV_OR_THROW; (void)argc; (void)argv;
    if (!d->opened)
        return wu_reject(ctx, "InvalidStateError",
                         "device not open");
    d->echo_len = 0;
    return wu_resolve(ctx, JS_UNDEFINED);
}
static JSValue usbdev_select_config(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    USBDEV_OR_THROW;
    int32_t n = 0;
    if (!d->opened)
        return wu_reject(ctx, "InvalidStateError",
                         "device not open");
    if (argc > 0) JS_ToInt32(ctx, &n, argv[0]);
    if (n != 1)
        return wu_reject(ctx, "NotFoundError",
                         "no such configuration");
    usb_sync_props(ctx, idx);
    return wu_resolve(ctx, JS_UNDEFINED);
}
static JSValue usbdev_claim(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    USBDEV_OR_THROW;
    int32_t n = 0;
    if (!d->opened)
        return wu_reject(ctx, "InvalidStateError",
                         "device not open");
    if (argc > 0) JS_ToInt32(ctx, &n, argv[0]);
    if (n != 0)
        return wu_reject(ctx, "NotFoundError",
                         "no such interface");
    d->claimed = 1;
    usb_sync_props(ctx, idx);
    wu_marker("usb-claim", idx);
    return wu_resolve(ctx, JS_UNDEFINED);
}
static JSValue usbdev_release(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    USBDEV_OR_THROW;
    int32_t n = 0;
    if (argc > 0) JS_ToInt32(ctx, &n, argv[0]);
    if (n != 0)
        return wu_reject(ctx, "NotFoundError",
                         "no such interface");
    d->claimed = 0;
    usb_sync_props(ctx, idx);
    return wu_resolve(ctx, JS_UNDEFINED);
}
static JSValue usbdev_select_alt(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    USBDEV_OR_THROW;
    int32_t n = -1;
    if (!d->claimed)
        return wu_reject(ctx, "InvalidStateError",
                         "interface not claimed");
    if (argc > 1) JS_ToInt32(ctx, &n, argv[1]);
    if (n != 0)
        return wu_reject(ctx, "NotFoundError",
                         "no such alternate setting");
    return wu_resolve(ctx, JS_UNDEFINED);
}
static JSValue usb_in_result(JSContext *ctx,
                             const u8 *p, int len,
                             const char *status)
{
    JSValue o = make_obj(ctx, cls_usbin, 0, 0);
    set_str(ctx, o, "status", status);
    if (!strcmp(status, "ok"))
        JS_SetPropertyStr(ctx, o, "data",
                          make_dataview(ctx, p, len));
    else
        JS_SetPropertyStr(ctx, o, "data", JS_UNDEFINED);
    return o;
}
static JSValue usb_out_result(JSContext *ctx, int written,
                              const char *status)
{
    JSValue o = make_obj(ctx, cls_usbout, 0, 0);
    set_str(ctx, o, "status", status);
    set_int(ctx, o, "bytesWritten", written);
    return o;
}
static int usb_setup_req(JSContext *ctx, JSValueConst setup,
                         char *rtype, int cap, int *req,
                         int *val, int *index)
{
    *req = *val = *index = -1;
    rtype[0] = 0;
    if (!JS_IsObject(setup))
        return 0;
    get_str(ctx, setup, "requestType", rtype, cap);
    get_int(ctx, setup, "request", req);
    get_int(ctx, setup, "value", val);
    get_int(ctx, setup, "index", index);
    return rtype[0] && *req >= 0;
}
static JSValue usbdev_ctrl_in(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    USBDEV_OR_THROW;
    char rtype[24];
    int req, val, index;
    int32_t len = 0;
    u8 buf[64];
    int n = 0;
    if (!d->opened)
        return wu_reject(ctx, "InvalidStateError",
                         "device not open");
    if (argc < 2 ||
        !usb_setup_req(ctx, argv[0], rtype, sizeof rtype,
                       &req, &val, &index))
        return wu_reject(ctx, "TypeError",
                         "bad control setup");
    JS_ToInt32(ctx, &len, argv[1]);
    if (!strcmp(rtype, "vendor") && req == 0x01) {
        /* simulated firmware string */
        const char *s = idx == 0 ? "SIM-LOOPBACK-1.0"
                                 : "SIM-SENSOR-1.0";
        n = (int)strlen(s);
        memcpy(buf, s, (size_t)n);
    } else if (!strcmp(rtype, "vendor") && req == 0x02) {
        buf[0] = 25; buf[1] = 0; /* 25.0 C simulated */
        n = 2;
    } else {
        return wu_resolve(ctx,
                          usb_in_result(ctx, buf, 0,
                                        "stall"));
    }
    if (len >= 0 && n > len) n = (int)len;
    wu_marker("usb-ctrl-in", req);
    return wu_resolve(ctx, usb_in_result(ctx, buf, n, "ok"));
}
static JSValue usbdev_ctrl_out(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    USBDEV_OR_THROW;
    char rtype[24];
    int req, val, index, n = 0;
    u8 buf[256];
    if (!d->opened)
        return wu_reject(ctx, "InvalidStateError",
                         "device not open");
    if (argc < 1 ||
        !usb_setup_req(ctx, argv[0], rtype, sizeof rtype,
                       &req, &val, &index))
        return wu_reject(ctx, "TypeError",
                         "bad control setup");
    if (argc > 1 && !JS_IsUndefined(argv[1])) {
        n = get_bytes(ctx, argv[1], buf, sizeof buf);
        if (n < 0)
            return wu_reject(ctx, "TypeError",
                             "bad data buffer");
    }
    if (strcmp(rtype, "vendor") || req != 0x03)
        return wu_resolve(ctx,
                          usb_out_result(ctx, 0, "stall"));
    /* vendor LED/state write: stash into echo */
    memcpy(d->echo, buf, (size_t)n);
    d->echo_len = n;
    wu_marker("usb-ctrl-out", n);
    return wu_resolve(ctx, usb_out_result(ctx, n, "ok"));
}
static JSValue usbdev_transfer_out(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    USBDEV_OR_THROW;
    int32_t ep = 0;
    int n;
    u8 buf[256];
    if (!d->opened)
        return wu_reject(ctx, "InvalidStateError",
                         "device not open");
    if (!d->claimed)
        return wu_reject(ctx, "InvalidStateError",
                         "interface not claimed");
    if (argc > 0) JS_ToInt32(ctx, &ep, argv[0]);
    if (ep != 2)
        return wu_resolve(ctx,
                          usb_out_result(ctx, 0, "stall"));
    n = argc > 1 ? get_bytes(ctx, argv[1], buf,
                             sizeof buf) : -1;
    if (n < 0)
        return wu_reject(ctx, "TypeError",
                         "bad data buffer");
    memcpy(d->echo, buf, (size_t)n);
    d->echo_len = n;
    wu_marker("usb-out", n);
    return wu_resolve(ctx, usb_out_result(ctx, n, "ok"));
}
static JSValue usbdev_transfer_in(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    USBDEV_OR_THROW;
    int32_t ep = 0, len = 0;
    int n;
    if (!d->opened)
        return wu_reject(ctx, "InvalidStateError",
                         "device not open");
    if (!d->claimed)
        return wu_reject(ctx, "InvalidStateError",
                         "interface not claimed");
    if (argc > 0) JS_ToInt32(ctx, &ep, argv[0]);
    if (argc > 1) JS_ToInt32(ctx, &len, argv[1]);
    if (ep != 1)
        return wu_resolve(ctx, usb_in_result(ctx, d->echo,
                                             0, "stall"));
    n = d->echo_len;
    if (len >= 0 && n > len) n = (int)len;
    wu_marker("usb-in", n);
    return wu_resolve(ctx,
                      usb_in_result(ctx, d->echo, n, "ok"));
}
static JSValue usbdev_clear_halt(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    USBDEV_OR_THROW; (void)argc; (void)argv;
    if (!d->opened)
        return wu_reject(ctx, "InvalidStateError",
                         "device not open");
    return wu_resolve(ctx, JS_UNDEFINED);
}
static JSValue usbdev_forget(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv)
{
    USBDEV_OR_THROW; (void)argc; (void)argv;
    d->granted = 0;
    d->opened = 0;
    d->claimed = 0;
    usb_sync_props(ctx, idx);
    wu_marker("usb-forget", idx);
    return wu_resolve(ctx, JS_UNDEFINED);
}
static const JSCFunctionListEntry usbdev_proto[] = {
    JS_CFUNC_DEF("open", 0, usbdev_open),
    JS_CFUNC_DEF("close", 0, usbdev_close),
    JS_CFUNC_DEF("reset", 0, usbdev_reset),
    JS_CFUNC_DEF("selectConfiguration", 1,
                 usbdev_select_config),
    JS_CFUNC_DEF("claimInterface", 1, usbdev_claim),
    JS_CFUNC_DEF("releaseInterface", 1, usbdev_release),
    JS_CFUNC_DEF("selectAlternateInterface", 2,
                 usbdev_select_alt),
    JS_CFUNC_DEF("controlTransferIn", 2, usbdev_ctrl_in),
    JS_CFUNC_DEF("controlTransferOut", 2, usbdev_ctrl_out),
    JS_CFUNC_DEF("transferIn", 2, usbdev_transfer_in),
    JS_CFUNC_DEF("transferOut", 2, usbdev_transfer_out),
    JS_CFUNC_DEF("clearHalt", 2, usbdev_clear_halt),
    JS_CFUNC_DEF("forget", 0, usbdev_forget),
};
static JSValue usb_get_devices(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    JSValue arr = JS_NewArray(ctx);
    int i, n = 0;
    (void)this_val; (void)argc; (void)argv;
    for (i = 0; i < 2; i++)
        if (g_usb_devs[i].granted)
            JS_SetPropertyUint32(
                ctx, arr, (uint32_t)n++,
                usb_device_obj(ctx, i));
    wu_marker("usb-getDevices", n);
    return wu_resolve(ctx, arr);
}
static int usb_filter_match(JSContext *ctx,
                            JSValueConst filters, int idx)
{
    int i, n = arr_len(ctx, filters);
    struct usb_dev *d = &g_usb_devs[idx];
    for (i = 0; i < n; i++) {
        JSValue f = JS_GetPropertyUint32(ctx, filters,
                                         (uint32_t)i);
        int vid = -1, pid = -1, ok = 1;
        if (JS_IsObject(f)) {
            if (get_int(ctx, f, "vendorId", &vid) &&
                vid != d->vid) ok = 0;
            if (get_int(ctx, f, "productId", &pid) &&
                pid != d->pid) ok = 0;
        } else ok = 0;
        JS_FreeValue(ctx, f);
        if (ok) return 1;
    }
    return 0;
}
extern int pp_allows(const char *feature); /* PERMPOL-S1 */
static JSValue usb_request_device(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    JSValue filters;
    int cand[2], ncand = 0, i;
    char lines[512];
    (void)this_val;
    if (!g_wu.secure)
        return wu_reject(ctx, "NotAllowedError",
                         "secure context required");
    if (!pp_allows("usb"))
        return wu_reject(
            ctx, "NotAllowedError",
            "usb blocked by Permissions Policy");
    if (argc < 1 || !JS_IsObject(argv[0]))
        return wu_reject(ctx, "TypeError",
                         "options required");
    filters = JS_GetPropertyStr(ctx, argv[0], "filters");
    if (!JS_IsArray(ctx, filters) ||
        arr_len(ctx, filters) < 1) {
        JS_FreeValue(ctx, filters);
        return wu_reject(ctx, "TypeError",
                         "filters must be a non-empty array");
    }
    for (i = 0; i < 2; i++)
        if (usb_filter_match(ctx, filters, i))
            cand[ncand++] = i;
    JS_FreeValue(ctx, filters);
    if (!ncand) {
        wu_marker("usb-request-nomatch", 0);
        return wu_reject(ctx, "NotFoundError",
                         "no matching device");
    }
    lines[0] = 0;
    for (i = 0; i < ncand; i++) {
        struct usb_dev *d = &g_usb_devs[cand[i]];
        char row[192];
        snprintf(row, sizeof row, "%s%s  %04x:%04x",
                 i ? "\n" : "", d->product, d->vid, d->pid);
        {
            int lo = (int)strlen(lines), j = 0;
            while (row[j] && lo < (int)sizeof lines - 1)
                lines[lo++] = row[j++];
            lines[lo] = 0;
        }
    }
    return picker_open(ctx, 1, lines, cand, ncand, -1);
}
static JSValue usb_add_listener(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    (void)this_val;
    return listen_add(ctx, g_wu.usb_listen,
                      &g_wu.usb_nlisten, argc, argv);
}
static JSValue usb_remove_listener(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    (void)this_val;
    return listen_remove(ctx, g_wu.usb_listen,
                         &g_wu.usb_nlisten, argc, argv);
}
static const JSCFunctionListEntry usb_proto[] = {
    JS_CFUNC_DEF("getDevices", 0, usb_get_devices),
    JS_CFUNC_DEF("requestDevice", 1, usb_request_device),
    JS_CFUNC_DEF("addEventListener", 2, usb_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 usb_remove_listener),
};

/* ================= Web Bluetooth ================= */
static int uuid_eq(const char *a, const char *b)
{
    /* case-insensitive compare */
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return 0;
        a++; b++;
    }
    return *a == *b;
}
/* resolve uuid arg (name / 16-bit / 128-bit string)
   to canonical string in out; 0 fail */
static int bt_uuid_of(JSContext *ctx, JSValueConst v,
                      char *out, int cap)
{
    static const struct { const char *name; int id; }
    names[] = {
        { "heart_rate", 0x180d },
        { "heart_rate_measurement", 0x2a37 },
        { "body_sensor_location", 0x2a38 },
        { "battery_service", 0x180f },
        { "battery_level", 0x2a19 },
        { "device_information", 0x180a },
        { 0, 0 }
    };
    int i;
    if (JS_IsNumber(v)) {
        int32_t n = 0;
        JS_ToInt32(ctx, &n, v);
        snprintf(out, (size_t)cap,
                 "0000%04x-0000-1000-8000-00805f9b34fb",
                 (unsigned)(n & 0xffff));
        return 1;
    }
    if (JS_IsString(v)) {
        char buf[64];
        const char *s = JS_ToCString(ctx, v);
        if (!s) return 0;
        scopy(buf, s, sizeof buf);
        JS_FreeCString(ctx, s);
        for (i = 0; names[i].name; i++)
            if (!strcmp(buf, names[i].name)) {
                snprintf(out, (size_t)cap,
                         "0000%04x-0000-1000-8000-"
                         "00805f9b34fb", names[i].id);
                return 1;
            }
        if (strlen(buf) == 36) {
            scopy(out, buf, cap);
            return 1;
        }
    }
    return 0;
}
static JSValue bt_char_obj(JSContext *ctx, int si, int ci);
static JSValue bt_svc_obj(JSContext *ctx, int si)
{
    struct bt_svc *s = &g_bt_svcs[si];
    JSValue o;
    if (!JS_IsUndefined(s->obj))
        return JS_DupValue(ctx, s->obj);
    o = make_obj(ctx, cls_svc, si, 0);
    set_str(ctx, o, "uuid", s->uuid);
    set_bool(ctx, o, "isPrimary", 1);
    JS_SetPropertyStr(ctx, o, "device",
                      JS_DupValue(ctx, g_bt_obj));
    s->obj = JS_DupValue(ctx, o);
    return o;
}
static void bt_char_sync(JSContext *ctx, int si, int ci)
{
    struct bt_char *c = &g_bt_svcs[si].chars[ci];
    JSValue props;
    if (JS_IsUndefined(c->obj))
        return;
    props = JS_NewObject(ctx);
    set_bool(ctx, props, "read", !!(c->props & 1));
    set_bool(ctx, props, "write", !!(c->props & 2));
    set_bool(ctx, props, "writeWithoutResponse",
             !!(c->props & 2));
    set_bool(ctx, props, "notify", !!(c->props & 4));
    set_bool(ctx, props, "indicate", 0);
    set_bool(ctx, props, "broadcast", 0);
    set_bool(ctx, props, "authenticatedSignedWrites", 0);
    set_bool(ctx, props, "reliableWrite", 0);
    set_bool(ctx, props, "writableAuxiliaries", 0);
    JS_SetPropertyStr(ctx, c->obj, "properties", props);
    JS_SetPropertyStr(ctx, c->obj, "value",
                      make_dataview(ctx, c->val, c->vlen));
}
static JSValue bt_char_obj(JSContext *ctx, int si, int ci)
{
    struct bt_char *c = &g_bt_svcs[si].chars[ci];
    JSValue o;
    if (!JS_IsUndefined(c->obj))
        return JS_DupValue(ctx, c->obj);
    o = make_obj(ctx, cls_char, si, ci);
    set_str(ctx, o, "uuid", c->uuid);
    JS_SetPropertyStr(ctx, o, "service",
                      bt_svc_obj(ctx, si));
    JS_SetPropertyStr(ctx, o, "oncharacteristicvaluechanged",
                      JS_NULL);
    c->obj = JS_DupValue(ctx, o);
    bt_char_sync(ctx, si, ci);
    return o;
}
#define CHAR_OR_THROW \
    struct wu_ref *cr = ref_of(this_val, cls_char); \
    if (!cr) return JS_ThrowTypeError(ctx, \
                                      "Illegal invocation"); \
    struct bt_char *c = &g_bt_svcs[cr->a].chars[cr->b]
static JSValue char_read(JSContext *ctx,
                         JSValueConst this_val, int argc,
                         JSValueConst *argv)
{
    CHAR_OR_THROW; (void)argc; (void)argv;
    if (!g_bt_connected)
        return wu_reject(ctx, "NetworkError",
                         "GATT not connected");
    if (!(c->props & 1))
        return wu_reject(ctx, "NotSupportedError",
                         "not readable");
    bt_char_sync(ctx, cr->a, cr->b);
    wu_marker("bt-read", c->vlen);
    return wu_resolve(ctx,
                      make_dataview(ctx, c->val, c->vlen));
}
static JSValue char_write(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    CHAR_OR_THROW;
    int n;
    u8 buf[64];
    if (!g_bt_connected)
        return wu_reject(ctx, "NetworkError",
                         "GATT not connected");
    if (!(c->props & 2))
        return wu_reject(ctx, "NotSupportedError",
                         "not writable");
    n = argc > 0 ? get_bytes(ctx, argv[0], buf,
                             sizeof buf) : -1;
    if (n < 0)
        return wu_reject(ctx, "TypeError",
                         "bad data buffer");
    memcpy(c->val, buf, (size_t)n);
    c->vlen = n;
    bt_char_sync(ctx, cr->a, cr->b);
    wu_marker("bt-write", n);
    return wu_resolve(ctx, JS_UNDEFINED);
}
static JSValue char_start_notify(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    CHAR_OR_THROW; (void)argc; (void)argv;
    if (!g_bt_connected)
        return wu_reject(ctx, "NetworkError",
                         "GATT not connected");
    if (!(c->props & 4))
        return wu_reject(ctx, "NotSupportedError",
                         "notify not supported");
    c->notifying = 1;
    g_bt_next_notify = js_host_millis() + 400;
    wu_marker("bt-notify-start", 1);
    return wu_resolve(ctx, JS_DupValue(ctx, c->obj));
}
static JSValue char_stop_notify(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    CHAR_OR_THROW; (void)argc; (void)argv;
    c->notifying = 0;
    wu_marker("bt-notify-stop", 1);
    return wu_resolve(ctx, JS_DupValue(ctx, c->obj));
}
static JSValue char_add_listener(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    CHAR_OR_THROW;
    return listen_add(ctx, c->listen, &c->nlisten, argc,
                      argv);
}
static JSValue char_remove_listener(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    CHAR_OR_THROW;
    return listen_remove(ctx, c->listen, &c->nlisten, argc,
                         argv);
}
static const JSCFunctionListEntry char_proto[] = {
    JS_CFUNC_DEF("readValue", 0, char_read),
    JS_CFUNC_DEF("writeValueWithResponse", 1, char_write),
    JS_CFUNC_DEF("writeValueWithoutResponse", 1,
                 char_write),
    JS_CFUNC_DEF("writeValue", 1, char_write),
    JS_CFUNC_DEF("startNotifications", 0,
                 char_start_notify),
    JS_CFUNC_DEF("stopNotifications", 0, char_stop_notify),
    JS_CFUNC_DEF("addEventListener", 2, char_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 char_remove_listener),
};
#define SVC_OR_THROW \
    struct wu_ref *sr = ref_of(this_val, cls_svc); \
    if (!sr) return JS_ThrowTypeError(ctx, \
                                      "Illegal invocation"); \
    struct bt_svc *s = &g_bt_svcs[sr->a]
static JSValue svc_get_char(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    SVC_OR_THROW;
    char uuid[48];
    int i;
    if (!g_bt_connected)
        return wu_reject(ctx, "NetworkError",
                         "GATT not connected");
    if (argc < 1 ||
        !bt_uuid_of(ctx, argv[0], uuid, sizeof uuid))
        return wu_reject(ctx, "TypeError", "bad uuid");
    for (i = 0; i < s->nchars; i++)
        if (uuid_eq(uuid, s->chars[i].uuid))
            return wu_resolve(ctx,
                              bt_char_obj(ctx, sr->a, i));
    return wu_reject(ctx, "NotFoundError",
                     "no such characteristic");
}
static JSValue svc_get_chars(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv)
{
    SVC_OR_THROW;
    JSValue arr = JS_NewArray(ctx);
    int i, n = 0;
    char uuid[48];
    int filter = argc > 0 &&
                 bt_uuid_of(ctx, argv[0], uuid,
                            sizeof uuid);
    if (!g_bt_connected)
        return wu_reject(ctx, "NetworkError",
                         "GATT not connected");
    for (i = 0; i < s->nchars; i++)
        if (!filter || uuid_eq(uuid, s->chars[i].uuid))
            JS_SetPropertyUint32(
                ctx, arr, (uint32_t)n++,
                bt_char_obj(ctx, sr->a, i));
    return wu_resolve(ctx, arr);
}
static const JSCFunctionListEntry svc_proto[] = {
    JS_CFUNC_DEF("getCharacteristic", 1, svc_get_char),
    JS_CFUNC_DEF("getCharacteristics", 0, svc_get_chars),
};
static void bt_sync_gatt(JSContext *ctx)
{
    if (!JS_IsUndefined(g_gatt_obj))
        set_bool(ctx, g_gatt_obj, "connected",
                 g_bt_connected);
}
static JSValue gatt_connect(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    g_bt_connected = 1;
    bt_sync_gatt(ctx);
    wu_marker("bt-connect", 1);
    return wu_resolve(ctx, JS_DupValue(ctx, g_gatt_obj));
}
static JSValue gatt_disconnect(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    int was = g_bt_connected;
    (void)this_val; (void)argc; (void)argv;
    g_bt_connected = 0;
    bt_sync_gatt(ctx);
    wu_marker("bt-disconnect", was);
    if (was && !JS_IsUndefined(g_bt_obj)) {
        /* sync dispatch; no burst re-entry from inside
           JS execution (DEVICE-S1 lesson) */
        dispatch(ctx, g_bt_obj, g_bt_listen, g_bt_nlisten,
                 "gattserverdisconnected", JS_UNDEFINED);
    }
    return JS_UNDEFINED;
}
static JSValue gatt_get_svc(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    char uuid[48];
    int i;
    (void)this_val;
    if (!g_bt_connected)
        return wu_reject(ctx, "NetworkError",
                         "GATT not connected");
    if (argc < 1 ||
        !bt_uuid_of(ctx, argv[0], uuid, sizeof uuid))
        return wu_reject(ctx, "TypeError", "bad uuid");
    for (i = 0; i < 3; i++)
        if (uuid_eq(uuid, g_bt_svcs[i].uuid))
            return wu_resolve(ctx, bt_svc_obj(ctx, i));
    return wu_reject(ctx, "NotFoundError",
                     "no such service");
}
static JSValue gatt_get_svcs(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv)
{
    JSValue arr = JS_NewArray(ctx);
    int i, n = 0;
    char uuid[48];
    int filter = argc > 0 &&
                 bt_uuid_of(ctx, argv[0], uuid,
                            sizeof uuid);
    (void)this_val;
    if (!g_bt_connected)
        return wu_reject(ctx, "NetworkError",
                         "GATT not connected");
    for (i = 0; i < 3; i++)
        if (!filter || uuid_eq(uuid, g_bt_svcs[i].uuid))
            JS_SetPropertyUint32(ctx, arr, (uint32_t)n++,
                                 bt_svc_obj(ctx, i));
    return wu_resolve(ctx, arr);
}
static const JSCFunctionListEntry gatt_proto[] = {
    JS_CFUNC_DEF("connect", 0, gatt_connect),
    JS_CFUNC_DEF("disconnect", 0, gatt_disconnect),
    JS_CFUNC_DEF("getPrimaryService", 1, gatt_get_svc),
    JS_CFUNC_DEF("getPrimaryServices", 0, gatt_get_svcs),
};
static JSValue bt_device_obj(JSContext *ctx)
{
    JSValue o, gatt;
    if (!JS_IsUndefined(g_bt_obj))
        return JS_DupValue(ctx, g_bt_obj);
    o = make_obj(ctx, cls_btdev, 0, 0);
    set_str(ctx, o, "id", "sim-bt-0001");
    set_str(ctx, o, "name",
            "AlexSim Sensor (simulated)");
    JS_SetPropertyStr(ctx, o, "ongattserverdisconnected",
                      JS_NULL);
    g_bt_obj = JS_DupValue(ctx, o);
    gatt = make_obj(ctx, cls_gatt, 0, 0);
    JS_SetPropertyStr(ctx, gatt, "device",
                      JS_DupValue(ctx, o));
    set_bool(ctx, gatt, "connected", g_bt_connected);
    g_gatt_obj = JS_DupValue(ctx, gatt);
    JS_SetPropertyStr(ctx, o, "gatt", gatt);
    return o;
}
static JSValue btdev_add_listener(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    (void)this_val;
    return listen_add(ctx, g_bt_listen, &g_bt_nlisten,
                      argc, argv);
}
static JSValue btdev_remove_listener(JSContext *ctx,
                                     JSValueConst this_val,
                                     int argc,
                                     JSValueConst *argv)
{
    (void)this_val;
    return listen_remove(ctx, g_bt_listen, &g_bt_nlisten,
                         argc, argv);
}
static JSValue btdev_forget(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    g_bt_connected = 0;
    bt_sync_gatt(ctx);
    return wu_resolve(ctx, JS_UNDEFINED);
}
static const JSCFunctionListEntry btdev_proto[] = {
    JS_CFUNC_DEF("addEventListener", 2,
                 btdev_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 btdev_remove_listener),
    JS_CFUNC_DEF("forget", 0, btdev_forget),
};
static JSValue bt_get_availability(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    /* virtual adapter present (simulated, stated) */
    return wu_resolve(ctx, JS_NewBool(ctx, 1));
}
static JSValue bt_get_devices(JSContext *ctx,
                              JSValueConst this_val, int argc,
                              JSValueConst *argv)
{
    JSValue arr = JS_NewArray(ctx);
    (void)this_val; (void)argc; (void)argv;
    if (!JS_IsUndefined(g_bt_obj))
        JS_SetPropertyUint32(ctx, arr, 0,
                             bt_device_obj(ctx));
    return wu_resolve(ctx, arr);
}
static int bt_filter_match(JSContext *ctx,
                           JSValueConst options)
{
    JSValue filters, accept;
    int i, n, match = 0;
    accept = JS_GetPropertyStr(ctx, options,
                               "acceptAllDevices");
    if (JS_ToBool(ctx, accept) > 0)
        match = 1;
    JS_FreeValue(ctx, accept);
    if (match)
        return 1;
    filters = JS_GetPropertyStr(ctx, options, "filters");
    if (!JS_IsArray(ctx, filters)) {
        JS_FreeValue(ctx, filters);
        return -1;
    }
    n = arr_len(ctx, filters);
    for (i = 0; i < n && !match; i++) {
        JSValue f = JS_GetPropertyUint32(ctx, filters,
                                         (uint32_t)i);
        char name[64], prefix[64];
        JSValue svcs;
        int j, ok = 1, any = 0;
        if (get_str(ctx, f, "name", name, sizeof name)) {
            any = 1;
            if (strcmp(name, "AlexSim Sensor (simulated)"))
                ok = 0;
        }
        if (get_str(ctx, f, "namePrefix", prefix,
                    sizeof prefix)) {
            any = 1;
            if (strncmp("AlexSim Sensor (simulated)",
                        prefix, strlen(prefix)))
                ok = 0;
        }
        svcs = JS_GetPropertyStr(ctx, f, "services");
        if (JS_IsArray(ctx, svcs)) {
            int m = arr_len(ctx, svcs);
            any = 1;
            for (j = 0; j < m; j++) {
                JSValue sv = JS_GetPropertyUint32(
                    ctx, svcs, (uint32_t)j);
                char uuid[48];
                int found = 0, k;
                if (bt_uuid_of(ctx, sv, uuid, sizeof uuid))
                    for (k = 0; k < 3; k++)
                        if (uuid_eq(uuid,
                                    g_bt_svcs[k].uuid))
                            found = 1;
                JS_FreeValue(ctx, sv);
                if (!found) ok = 0;
            }
        }
        JS_FreeValue(ctx, svcs);
        JS_FreeValue(ctx, f);
        if (any && ok)
            match = 1;
    }
    JS_FreeValue(ctx, filters);
    return match;
}
static JSValue bt_request_device(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    int m, cand[1] = {0};
    (void)this_val;
    if (!g_wu.secure)
        return wu_reject(ctx, "NotAllowedError",
                         "secure context required");
    if (!pp_allows("bluetooth"))
        return wu_reject(
            ctx, "NotAllowedError",
            "bluetooth blocked by Permissions Policy");
    if (argc < 1 || !JS_IsObject(argv[0]))
        return wu_reject(ctx, "TypeError",
                         "options required");
    m = bt_filter_match(ctx, argv[0]);
    if (m < 0)
        return wu_reject(ctx, "TypeError",
                         "filters or acceptAllDevices "
                         "required");
    if (!m) {
        wu_marker("bt-request-nomatch", 0);
        return wu_reject(ctx, "NotFoundError",
                         "no matching device");
    }
    return picker_open(
        ctx, 2, "AlexSim Sensor (simulated)  BLE", cand, 1,
        -1);
}
static const JSCFunctionListEntry bt_proto[] = {
    JS_CFUNC_DEF("getAvailability", 0,
                 bt_get_availability),
    JS_CFUNC_DEF("getDevices", 0, bt_get_devices),
    JS_CFUNC_DEF("requestDevice", 1, bt_request_device),
    JS_CFUNC_DEF("addEventListener", 2,
                 btdev_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 btdev_remove_listener),
};

/* ================= Web NFC ================= */
static JSValue ndef_record_obj(JSContext *ctx,
                               const char *rtype,
                               const char *media,
                               const char *data)
{
    JSValue o = make_obj(ctx, cls_ndefrec, 0, 0);
    set_str(ctx, o, "recordType", rtype);
    if (media)
        set_str(ctx, o, "mediaType", media);
    else
        JS_SetPropertyStr(ctx, o, "mediaType", JS_NULL);
    set_str(ctx, o, "id", "");
    set_str(ctx, o, "encoding", "utf-8");
    set_str(ctx, o, "lang", "en");
    JS_SetPropertyStr(
        ctx, o, "data",
        make_dataview(ctx, (const u8 *)data,
                      (int)strlen(data)));
    return o;
}
static void nfc_fire_reading(JSContext *ctx, int ri)
{
    struct nfc_reader *r = &g_nfc[ri];
    JSValue ev = JS_NewObject(ctx);
    JSValue msg = make_obj(ctx, cls_ndefmsg, 0, 0);
    JSValue recs = JS_NewArray(ctx);
    JS_SetPropertyUint32(
        ctx, recs, 0,
        ndef_record_obj(ctx, "text", 0, g_nfc_text));
    JS_SetPropertyUint32(
        ctx, recs, 1,
        ndef_record_obj(ctx, "url", 0, g_nfc_url));
    JS_SetPropertyStr(ctx, msg, "records", recs);
    set_str(ctx, ev, "type", "reading");
    set_str(ctx, ev, "serialNumber", "04:53:49:4d:01");
    JS_SetPropertyStr(ctx, ev, "message", msg);
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, r->obj));
    /* onreading + listeners */
    {
        JSValue handler = JS_GetPropertyStr(ctx, r->obj,
                                            "onreading");
        int i;
        if (JS_IsFunction(ctx, handler)) {
            JSValue ret = JS_Call(ctx, handler, r->obj, 1,
                                  &ev);
            JS_FreeValue(ctx, ret);
        }
        JS_FreeValue(ctx, handler);
        for (i = 0; i < r->nlisten; i++)
            if (!strcmp(r->listen[i].type, "reading")) {
                JSValue ret = JS_Call(ctx, r->listen[i].fn,
                                      r->obj, 1, &ev);
                JS_FreeValue(ctx, ret);
            }
    }
    JS_FreeValue(ctx, ev);
    wu_marker("nfc-reading", ri);
    js_burst_call(wu_noop_burst, 0);
}
#define NFC_OR_THROW \
    struct wu_ref *nr = ref_of(this_val, cls_ndef); \
    if (!nr) return JS_ThrowTypeError(ctx, \
                                      "Illegal invocation"); \
    struct nfc_reader *r = &g_nfc[nr->a]
static JSValue ndef_scan(JSContext *ctx,
                         JSValueConst this_val, int argc,
                         JSValueConst *argv)
{
    NFC_OR_THROW;
    int cand[1] = {0};
    char lines[192];
    (void)argc; (void)argv;
    if (!g_wu.secure)
        return wu_reject(ctx, "NotAllowedError",
                         "secure context required");
    if (!pp_allows("nfc"))
        return wu_reject(
            ctx, "NotAllowedError",
            "nfc blocked by Permissions Policy");
    if (r->scanning)
        return wu_reject(ctx, "InvalidStateError",
                         "scan already active");
    snprintf(lines, sizeof lines,
             "Virtual NFC Tag (simulated)  %s", g_nfc_text);
    return picker_open(ctx, 3, lines, cand, 1, nr->a);
}
static JSValue ndef_write(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    NFC_OR_THROW;
    int cand[1] = {0};
    (void)r;
    if (!g_wu.secure)
        return wu_reject(ctx, "NotAllowedError",
                         "secure context required");
    if (argc < 1)
        return wu_reject(ctx, "TypeError",
                         "message required");
    g_wu.pend_write[0] = 0;
    if (JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) {
            scopy(g_wu.pend_write, s,
                  sizeof g_wu.pend_write);
            JS_FreeCString(ctx, s);
        }
    } else if (JS_IsObject(argv[0])) {
        JSValue recs = JS_GetPropertyStr(ctx, argv[0],
                                         "records");
        if (JS_IsArray(ctx, recs) &&
            arr_len(ctx, recs) > 0) {
            JSValue rec0 = JS_GetPropertyUint32(ctx, recs, 0);
            char rt[24];
            if (JS_IsObject(rec0) &&
                get_str(ctx, rec0, "recordType", rt,
                        sizeof rt) &&
                !strcmp(rt, "text")) {
                JSValue dv = JS_GetPropertyStr(ctx, rec0,
                                               "data");
                if (JS_IsString(dv)) {
                    const char *s = JS_ToCString(ctx, dv);
                    if (s) {
                        scopy(g_wu.pend_write, s,
                              sizeof g_wu.pend_write);
                        JS_FreeCString(ctx, s);
                    }
                }
                JS_FreeValue(ctx, dv);
            }
            JS_FreeValue(ctx, rec0);
        }
        JS_FreeValue(ctx, recs);
    }
    if (!g_wu.pend_write[0])
        return wu_reject(ctx, "NotSupportedError",
                         "only text record write "
                         "(simulated subset)");
    return picker_open(ctx, 4,
                       "Write to Virtual NFC Tag "
                       "(simulated)",
                       cand, 1, nr->a);
}
static JSValue ndef_readonly(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv)
{
    NFC_OR_THROW; (void)r; (void)argc; (void)argv;
    /* simulated tag: accepted, no-op (stated) */
    wu_marker("nfc-readonly", 1);
    return wu_resolve(ctx, JS_UNDEFINED);
}
static JSValue ndef_add_listener(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    NFC_OR_THROW;
    return listen_add(ctx, r->listen, &r->nlisten, argc,
                      argv);
}
static JSValue ndef_remove_listener(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    NFC_OR_THROW;
    return listen_remove(ctx, r->listen, &r->nlisten, argc,
                         argv);
}
static const JSCFunctionListEntry ndef_proto[] = {
    JS_CFUNC_DEF("scan", 0, ndef_scan),
    JS_CFUNC_DEF("write", 1, ndef_write),
    JS_CFUNC_DEF("makeReadOnly", 0, ndef_readonly),
    JS_CFUNC_DEF("addEventListener", 2, ndef_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 ndef_remove_listener),
};
static JSValue ndef_ctor(JSContext *ctx,
                         JSValueConst new_target, int argc,
                         JSValueConst *argv)
{
    int i;
    JSValue o;
    (void)new_target; (void)argc; (void)argv;
    for (i = 0; i < NFC_MAX_READERS; i++)
        if (!g_nfc[i].used)
            break;
    if (i >= NFC_MAX_READERS)
        return JS_ThrowTypeError(ctx,
                                 "too many NDEFReaders");
    memset(&g_nfc[i], 0, sizeof g_nfc[i]);
    g_nfc[i].used = 1;
    g_nfc[i].obj = JS_UNDEFINED;
    o = make_obj(ctx, cls_ndef, i, 0);
    JS_SetPropertyStr(ctx, o, "onreading", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onreadingerror", JS_NULL);
    g_nfc[i].obj = JS_DupValue(ctx, o);
    wu_marker("nfc-ctor", i);
    return o;
}

/* ================= tick / lifecycle ================= */
static void settle(JSContext *ctx, JSValue *fn, JSValue val)
{
    JSValue ret = JS_Call(ctx, *fn, JS_UNDEFINED, 1, &val);
    JS_FreeValue(ctx, ret);
    JS_FreeValue(ctx, val);
}
void webusb_tick(void)
{
    JSContext *ctx = g_wu.ctx;
    int ev, i;
    u64 now;
    if (!ctx)
        return;
    now = js_host_millis();
    /* BLE notifications ~1 Hz while started */
    if (g_bt_connected && g_bt_next_notify &&
        now >= g_bt_next_notify) {
        struct bt_char *c = &g_bt_svcs[0].chars[0];
        g_bt_next_notify = now + 1000;
        if (c->notifying) {
            g_bt_bpm = 72 + (int)((now / 1000) % 5);
            c->val[0] = 0;
            c->val[1] = (u8)g_bt_bpm;
            c->vlen = 2;
            bt_char_sync(ctx, 0, 0);
            dispatch(ctx, c->obj, c->listen, c->nlisten,
                     "characteristicvaluechanged",
                     JS_UNDEFINED);
            wu_marker("bt-notify", g_bt_bpm);
            js_burst_call(wu_noop_burst, 0);
        }
    }
    /* NFC reading events due */
    for (i = 0; i < NFC_MAX_READERS; i++)
        if (g_nfc[i].used && g_nfc[i].reading_due &&
            now >= g_nfc[i].reading_due) {
            g_nfc[i].reading_due = 0;
            nfc_fire_reading(ctx, i);
        }
    if (!g_wu.pend_kind)
        return;
    ev = webusb_host_event();
    if (!ev)
        return;
    {
        int kind = g_wu.pend_kind;
        int reader = g_wu.pend_reader;
        JSValue res = g_wu.pend_res, rej = g_wu.pend_rej;
        g_wu.pend_kind = 0;
        g_wu.pend_res = g_wu.pend_rej = JS_UNDEFINED;
        webusb_host_picker(0, "", "", 2);
        if (ev < 0) { /* cancel */
            wu_marker("picker-cancel", kind);
            settle(ctx, &rej,
                   wu_dom_error(
                       ctx,
                       kind >= 3 ? "AbortError"
                                 : "NotFoundError",
                       "user cancelled the picker"));
        } else if (kind == 1) {
            int idx = g_wu.pend_cand[ev - 1];
            g_usb_devs[idx].granted = 1;
            wu_marker("usb-grant", idx);
            settle(ctx, &res, usb_device_obj(ctx, idx));
            /* connect event on navigator.usb */
            {
                JSValue glob = JS_GetGlobalObject(ctx);
                JSValue nav = JS_GetPropertyStr(ctx, glob,
                                                "navigator");
                JSValue usb = JS_GetPropertyStr(ctx, nav,
                                                "usb");
                dispatch(ctx, usb, g_wu.usb_listen,
                         g_wu.usb_nlisten, "connect",
                         usb_device_obj(ctx, idx));
                JS_FreeValue(ctx, usb);
                JS_FreeValue(ctx, nav);
                JS_FreeValue(ctx, glob);
            }
        } else if (kind == 2) {
            wu_marker("bt-grant", 1);
            settle(ctx, &res, bt_device_obj(ctx));
        } else if (kind == 3) {
            g_nfc[reader].scanning = 1;
            g_nfc[reader].reading_due = now + 300;
            wu_marker("nfc-scan", reader);
            settle(ctx, &res, JS_UNDEFINED);
        } else if (kind == 4) {
            scopy(g_nfc_text, g_wu.pend_write,
                  sizeof g_nfc_text);
            wu_marker("nfc-write", (long)strlen(g_nfc_text));
            settle(ctx, &res, JS_UNDEFINED);
        }
        JS_FreeValue(ctx, res);
        JS_FreeValue(ctx, rej);
        js_burst_call(wu_noop_burst, 0);
    }
}
void webusb_end_page(void)
{
    int i, j, k;
    JSContext *ctx = g_wu.ctx;
    if (g_wu.pend_kind) {
        webusb_host_picker(0, "", "", 2);
        g_wu.pend_kind = 0;
    }
    if (ctx) {
        JS_FreeValue(ctx, g_wu.pend_res);
        JS_FreeValue(ctx, g_wu.pend_rej);
        for (i = 0; i < g_wu.usb_nlisten; i++)
            JS_FreeValue(ctx, g_wu.usb_listen[i].fn);
        for (i = 0; i < 2; i++) {
            JS_FreeValue(ctx, g_usb_devs[i].obj);
            g_usb_devs[i].obj = JS_UNDEFINED;
            g_usb_devs[i].granted = 0;
            g_usb_devs[i].opened = 0;
            g_usb_devs[i].claimed = 0;
            g_usb_devs[i].echo_len = 0;
        }
        JS_FreeValue(ctx, g_bt_obj);
        JS_FreeValue(ctx, g_gatt_obj);
        g_bt_obj = g_gatt_obj = JS_UNDEFINED;
        g_bt_connected = 0;
        for (i = 0; i < g_bt_nlisten; i++)
            JS_FreeValue(ctx, g_bt_listen[i].fn);
        g_bt_nlisten = 0;
        for (i = 0; i < 3; i++) {
            JS_FreeValue(ctx, g_bt_svcs[i].obj);
            g_bt_svcs[i].obj = JS_UNDEFINED;
            for (j = 0; j < g_bt_svcs[i].nchars; j++) {
                struct bt_char *c = &g_bt_svcs[i].chars[j];
                JS_FreeValue(ctx, c->obj);
                c->obj = JS_UNDEFINED;
                c->notifying = 0;
                for (k = 0; k < c->nlisten; k++)
                    JS_FreeValue(ctx, c->listen[k].fn);
                c->nlisten = 0;
            }
        }
        /* reset echo char value */
        memcpy(g_bt_svcs[2].chars[0].val, "SIM", 3);
        g_bt_svcs[2].chars[0].vlen = 3;
        g_bt_svcs[0].chars[0].val[0] = 0;
        g_bt_svcs[0].chars[0].val[1] = 72;
        g_bt_svcs[0].chars[0].vlen = 2;
        for (i = 0; i < NFC_MAX_READERS; i++) {
            if (!g_nfc[i].used) continue;
            JS_FreeValue(ctx, g_nfc[i].obj);
            for (j = 0; j < g_nfc[i].nlisten; j++)
                JS_FreeValue(ctx, g_nfc[i].listen[j].fn);
        }
        memset(g_nfc, 0, sizeof g_nfc);
        for (i = 0; i < NFC_MAX_READERS; i++)
            g_nfc[i].obj = JS_UNDEFINED;
    }
    memset(&g_wu, 0, sizeof g_wu);
    g_wu.pend_res = g_wu.pend_rej = JS_UNDEFINED;
}
void *webusb_live_table(int *size)
{
    *size = (int)sizeof g_wu;
    return &g_wu;
}
static void wu_ensure_classes(JSContext *ctx, JSRuntime *rt)
{
    struct {
        JSClassID *id; const char *name;
        const JSCFunctionListEntry *proto; int nproto;
    } cls[] = {
        { &cls_usb, "USB", usb_proto,
          (int)(sizeof usb_proto / sizeof usb_proto[0]) },
        { &cls_usbdev, "USBDevice", usbdev_proto,
          (int)(sizeof usbdev_proto /
                sizeof usbdev_proto[0]) },
        { &cls_usbcfg, "USBConfiguration", 0, 0 },
        { &cls_usbiface, "USBInterface", 0, 0 },
        { &cls_usbalt, "USBAlternateInterface", 0, 0 },
        { &cls_usbep, "USBEndpoint", 0, 0 },
        { &cls_usbin, "USBInTransferResult", 0, 0 },
        { &cls_usbout, "USBOutTransferResult", 0, 0 },
        { &cls_bt, "Bluetooth", bt_proto,
          (int)(sizeof bt_proto / sizeof bt_proto[0]) },
        { &cls_btdev, "BluetoothDevice", btdev_proto,
          (int)(sizeof btdev_proto /
                sizeof btdev_proto[0]) },
        { &cls_gatt, "BluetoothRemoteGATTServer",
          gatt_proto,
          (int)(sizeof gatt_proto / sizeof gatt_proto[0]) },
        { &cls_svc, "BluetoothRemoteGATTService", svc_proto,
          (int)(sizeof svc_proto / sizeof svc_proto[0]) },
        { &cls_char, "BluetoothRemoteGATTCharacteristic",
          char_proto,
          (int)(sizeof char_proto / sizeof char_proto[0]) },
        { &cls_ndef, "NDEFReader", ndef_proto,
          (int)(sizeof ndef_proto / sizeof ndef_proto[0]) },
        { &cls_ndefmsg, "NDEFMessage", 0, 0 },
        { &cls_ndefrec, "NDEFRecord", 0, 0 },
    };
    int i;
    for (i = 0; i < 16; i++) {
        JSClassDef def;
        JSValue proto;
        if (!*cls[i].id)
            JS_NewClassID(cls[i].id);
        memset(&def, 0, sizeof def);
        def.class_name = cls[i].name;
        def.finalizer = wu_finalizer;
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
                         JSCFunction *fn, int is_ctor)
{
    JSValue ctor = JS_NewCFunction2(
        ctx, fn, name, 0,
        is_ctor ? JS_CFUNC_constructor : JS_CFUNC_generic,
        0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_GetClassProto(ctx, cid));
    JS_SetPropertyStr(ctx, glob, name, ctor);
}
void webusb_install(JSContext *ctx, JSRuntime *rt,
                    JSValue glob, JSValue nav,
                    const char *url)
{
    JSValue usb, bt;
    memset(&g_wu, 0, sizeof g_wu);
    g_wu.ctx = ctx;
    g_wu.pend_res = g_wu.pend_rej = JS_UNDEFINED;
    origin_of(url ? url : "", g_wu.origin,
              sizeof g_wu.origin);
    g_wu.secure = url_secure(url);
    wu_ensure_classes(ctx, rt);
    usb = make_obj(ctx, cls_usb, 0, 0);
    JS_SetPropertyStr(ctx, usb, "onconnect", JS_NULL);
    JS_SetPropertyStr(ctx, usb, "ondisconnect", JS_NULL);
    JS_SetPropertyStr(ctx, nav, "usb", usb);
    bt = make_obj(ctx, cls_bt, 0, 0);
    JS_SetPropertyStr(ctx, bt, "onavailabilitychanged",
                      JS_NULL);
    JS_SetPropertyStr(ctx, nav, "bluetooth", bt);
    install_ctor(ctx, glob, "USB", cls_usb, illegal_ctor, 1);
    install_ctor(ctx, glob, "USBDevice", cls_usbdev,
                 illegal_ctor, 1);
    install_ctor(ctx, glob, "USBConfiguration", cls_usbcfg,
                 illegal_ctor, 1);
    install_ctor(ctx, glob, "USBInterface", cls_usbiface,
                 illegal_ctor, 1);
    install_ctor(ctx, glob, "USBAlternateInterface",
                 cls_usbalt, illegal_ctor, 1);
    install_ctor(ctx, glob, "USBEndpoint", cls_usbep,
                 illegal_ctor, 1);
    install_ctor(ctx, glob, "USBInTransferResult", cls_usbin,
                 illegal_ctor, 1);
    install_ctor(ctx, glob, "USBOutTransferResult",
                 cls_usbout, illegal_ctor, 1);
    install_ctor(ctx, glob, "Bluetooth", cls_bt,
                 illegal_ctor, 1);
    install_ctor(ctx, glob, "BluetoothDevice", cls_btdev,
                 illegal_ctor, 1);
    install_ctor(ctx, glob, "BluetoothRemoteGATTServer",
                 cls_gatt, illegal_ctor, 1);
    install_ctor(ctx, glob, "BluetoothRemoteGATTService",
                 cls_svc, illegal_ctor, 1);
    install_ctor(ctx, glob,
                 "BluetoothRemoteGATTCharacteristic",
                 cls_char, illegal_ctor, 1);
    install_ctor(ctx, glob, "NDEFReader", cls_ndef,
                 ndef_ctor, 1);
    install_ctor(ctx, glob, "NDEFMessage", cls_ndefmsg,
                 illegal_ctor, 1);
    install_ctor(ctx, glob, "NDEFRecord", cls_ndefrec,
                 illegal_ctor, 1);
    wu_marker("install", g_wu.secure);
}
