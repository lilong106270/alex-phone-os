/* pay.c - PAY-S1: Payment Request subset, JS side.
 * The native payment sheet lives in ui.c; this file
 * owns the JS surface:
 *
 *  - PaymentRequest(methodData, details, options)
 *    with spec-shaped synchronous validation:
 *    methodData non-empty, each supportedMethods a
 *    non-empty string; details.total required,
 *    currency a 3-letter code (else RangeError),
 *    amount value a decimal string (else TypeError),
 *    total value non-negative (else TypeError);
 *    displayItems / shippingOptions amounts validated
 *    the same way (negative display items allowed);
 *    options.shippingType enum checked.
 *  - Supported method: "basic-card" only, backed by
 *    a SIMULATED test instrument (test card
 *    4242...4242, stated in the sheet UI and here).
 *    There is NO real payment channel: no real card
 *    is ever collected, charged or transmitted.
 *    URL payment methods (https://...) and any other
 *    method identifier are unsupported (stated):
 *    canMakePayment()/hasEnrolledInstrument()
 *    resolve false and show() rejects
 *    NotSupportedError when no supported method is
 *    present.  With basic-card both resolve true
 *    (the test instrument counts as enrolled,
 *    stated).
 *  - show() opens the native sheet (merchant origin,
 *    total, display items, test card row, shipping
 *    address / options when requested).  Pay resolves
 *    with a PaymentResponse and the sheet stays in
 *    a processing state until complete(result)
 *    closes it; Cancel / abort() reject the show()
 *    promise with AbortError.  show() twice or while
 *    another sheet is up rejects InvalidStateError.
 *    Secure context only (https or localhost):
 *    show() on an insecure origin rejects
 *    NotAllowedError (stated subset shape).
 *  - PaymentResponse: requestId, methodName
 *    "basic-card", details (test card fields +
 *    billingAddress), shippingAddress /
 *    shippingOption, payerName/Email/Phone (only
 *    when requested, simulated test identity),
 *    complete(result), retry(errorFields) reopens
 *    the sheet with the merchant error note and
 *    resolves on the next Pay.
 *  - Shipping subset: requestShipping gives a
 *    simulated test address on the request before
 *    show resolves; tapping the address row cycles
 *    two test addresses and fires
 *    shippingaddresschange; tapping a shipping
 *    option row selects it and fires
 *    shippingoptionchange.  Both events are
 *    PaymentRequestUpdateEvent with updateWith()
 *    applying new total / displayItems /
 *    shippingOptions to the sheet.  on* handlers
 *    and addEventListener both work.
 *    paymentmethodchange is never fired (single
 *    supported method, stated).
 *
 * Caps (stated): 8 requests per page, 4 display
 * items, 4 shipping options, label/value fields
 * truncated at host caps.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "quickjs.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

extern void js_host_marker(const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);
static void pay_noop_burst(void *arg) { (void)arg; }

/* ui.c host bridge: mode 0 open/update sheet,
 * 1 processing, 2 close.  items/ship are \n-joined
 * display lines; ship line 0 is the address row,
 * the rest are option rows ("" when no shipping). */
extern int pay_host_sheet(const char *origin,
                          const char *total,
                          const char *items,
                          const char *ship,
                          const char *note, int mode);
extern int pay_host_event(int *arg); /* 0 none 1 pay
    2 cancel 3 address 4 option(arg=idx) */

#define PAY_MAX_REQ 8
#define PAY_MAX_ITEMS 4
#define PAY_MAX_SHIP 4
#define PAY_MAX_LISTEN 8

struct pay_item {
    char label[96];
    char amount[48]; /* "USD 12.00" */
};
struct pay_shipopt {
    char id[64];
    char label[96];
    char amount[48];
    int selected;
};
struct pay_req {
    int used;
    int state; /* 0 created 1 showing 2 responded
                  3 done */
    int has_basic;
    int req_ship, req_name, req_email, req_phone;
    char ship_type[16];
    char id[64];
    char total_label[96];
    char total_cur[8];
    char total_val[40];
    struct pay_item items[PAY_MAX_ITEMS];
    int nitems;
    struct pay_shipopt ship[PAY_MAX_SHIP];
    int nship;
    int addr_idx;
    JSValue self;      /* PaymentRequest object */
    JSValue response;  /* PaymentResponse object */
    JSValue show_res, show_rej;
    JSValue retry_res, retry_rej;
    int retry_pend;
    int completed;
    struct {
        char type[32];
        JSValue fn;
    } listen[PAY_MAX_LISTEN];
    int nlisten;
};
struct pay_state {
    JSContext *ctx;
    char origin[320];
    int secure;
    struct pay_req reqs[PAY_MAX_REQ];
    struct pay_req *active; /* sheet owner */
    struct pay_req *upd_req; /* updateWith target
        (plain C fn: CFunctionData guard range in
        quickjs.c does not reach pay.c, o151) */
    unsigned id_seq;
};
static struct pay_state g_pay;
static JSClassID pay_req_class_id;
static JSClassID pay_resp_class_id;
static JSClassID pay_addr_class_id;
static JSClassID pay_evt_class_id;

static void pay_marker(const char *what, long a)
{
    char buf[96];
    snprintf(buf, sizeof buf, "PAY %s %ld", what, a);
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
static JSValue pay_dom_error(JSContext *ctx,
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
static JSValue pay_promise(JSContext *ctx, JSValue val,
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
static JSValue pay_reject(JSContext *ctx, const char *name,
                          const char *msg)
{
    return pay_promise(ctx, pay_dom_error(ctx, name, msg),
                       1);
}
static JSValue pay_resolve(JSContext *ctx, JSValue val)
{
    return pay_promise(ctx, val, 0);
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
static int get_bool(JSContext *ctx, JSValueConst o,
                    const char *k)
{
    JSValue v = JS_GetPropertyStr(ctx, o, k);
    int r = JS_ToBool(ctx, v);
    JS_FreeValue(ctx, v);
    return r > 0;
}
static int is_array(JSContext *ctx, JSValueConst v)
{
    return JS_IsArray(ctx, v);
}
static int arr_len(JSContext *ctx, JSValueConst v)
{
    JSValue lv = JS_GetPropertyStr(ctx, v, "length");
    int32_t n = 0;
    JS_ToInt32(ctx, &n, lv);
    JS_FreeValue(ctx, lv);
    return n < 0 ? 0 : (int)n;
}

/* ---------- validation ------------------------------ */
static int valid_currency(const char *s)
{
    int i;
    if (!s || strlen(s) != 3)
        return 0;
    for (i = 0; i < 3; i++) {
        char c = s[i];
        if (!((c >= 'A' && c <= 'Z') ||
              (c >= 'a' && c <= 'z')))
            return 0;
    }
    return 1;
}
static int valid_value(const char *s, int *negative)
{
    int i = 0, digits = 0;
    *negative = 0;
    if (!s || !s[0])
        return 0;
    if (s[i] == '-') {
        *negative = 1;
        i++;
    }
    while (s[i] >= '0' && s[i] <= '9') {
        i++;
        digits++;
    }
    if (!digits)
        return 0;
    if (s[i] == '.') {
        int fd = 0;
        i++;
        while (s[i] >= '0' && s[i] <= '9') {
            i++;
            fd++;
        }
        if (!fd)
            return 0;
    }
    return s[i] == 0;
}
/* Parse {label, amount:{currency,value}}.
 * Returns 0 ok, 1 TypeError, 2 RangeError. */
static int parse_item(JSContext *ctx, JSValueConst item,
                      char *label, int lcap, char *cur,
                      int ccap, char *val, int vcap,
                      int *negative)
{
    JSValue amt;
    char cbuf[16], vbuf[64];
    int i;
    if (!JS_IsObject(item))
        return 1;
    if (!get_str(ctx, item, "label", label, lcap))
        label[0] = 0;
    amt = JS_GetPropertyStr(ctx, item, "amount");
    if (!JS_IsObject(amt)) {
        JS_FreeValue(ctx, amt);
        return 1;
    }
    if (!get_str(ctx, amt, "currency", cbuf, sizeof cbuf)) {
        JS_FreeValue(ctx, amt);
        return 1;
    }
    if (!valid_currency(cbuf)) {
        JS_FreeValue(ctx, amt);
        return 2;
    }
    if (!get_str(ctx, amt, "value", vbuf, sizeof vbuf)) {
        JS_FreeValue(ctx, amt);
        return 1;
    }
    JS_FreeValue(ctx, amt);
    if (!valid_value(vbuf, negative))
        return 1;
    for (i = 0; cbuf[i] && i < ccap - 1; i++)
        cur[i] = (cbuf[i] >= 'a' && cbuf[i] <= 'z')
                     ? (char)(cbuf[i] - 32)
                     : cbuf[i];
    cur[i] = 0;
    scopy(val, vbuf, vcap);
    return 0;
}
static void fmt_amount(char *out, int cap, const char *cur,
                       const char *val)
{
    snprintf(out, (size_t)cap, "%s %s", cur, val);
}

/* Apply a details object (ctor or updateWith).
 * Returns 0 ok, 1 TypeError, 2 RangeError. */
static int apply_details(JSContext *ctx,
                         struct pay_req *r,
                         JSValueConst details, int is_ctor)
{
    JSValue total, items, ship;
    char label[96], cur[8], val[40];
    int neg = 0, rc, i, n;
    if (!JS_IsObject(details))
        return 1;
    total = JS_GetPropertyStr(ctx, details, "total");
    if (JS_IsUndefined(total) || JS_IsNull(total)) {
        JS_FreeValue(ctx, total);
        return is_ctor ? 1 : 0; /* update may omit */
    }
    rc = parse_item(ctx, total, label, sizeof label, cur,
                    sizeof cur, val, sizeof val, &neg);
    JS_FreeValue(ctx, total);
    if (rc)
        return rc;
    if (neg)
        return 1; /* total must be non-negative */
    scopy(r->total_label, label, sizeof r->total_label);
    scopy(r->total_cur, cur, sizeof r->total_cur);
    scopy(r->total_val, val, sizeof r->total_val);
    items = JS_GetPropertyStr(ctx, details,
                              "displayItems");
    if (is_array(ctx, items)) {
        n = arr_len(ctx, items);
        r->nitems = 0;
        for (i = 0; i < n && r->nitems < PAY_MAX_ITEMS;
             i++) {
            JSValue it = JS_GetPropertyUint32(
                ctx, items, (uint32_t)i);
            rc = parse_item(ctx, it, label, sizeof label,
                            cur, sizeof cur, val,
                            sizeof val, &neg);
            JS_FreeValue(ctx, it);
            if (rc) {
                JS_FreeValue(ctx, items);
                return rc;
            }
            scopy(r->items[r->nitems].label, label,
                  sizeof r->items[0].label);
            fmt_amount(r->items[r->nitems].amount,
                       sizeof r->items[0].amount, cur,
                       val);
            r->nitems++;
        }
    }
    JS_FreeValue(ctx, items);
    ship = JS_GetPropertyStr(ctx, details,
                             "shippingOptions");
    if (is_array(ctx, ship)) {
        n = arr_len(ctx, ship);
        r->nship = 0;
        for (i = 0; i < n && r->nship < PAY_MAX_SHIP;
             i++) {
            JSValue so = JS_GetPropertyUint32(
                ctx, ship, (uint32_t)i);
            struct pay_shipopt *o = &r->ship[r->nship];
            if (!JS_IsObject(so) ||
                !get_str(ctx, so, "id", o->id,
                         sizeof o->id) || !o->id[0]) {
                JS_FreeValue(ctx, so);
                JS_FreeValue(ctx, ship);
                return 1;
            }
            rc = parse_item(ctx, so, label, sizeof label,
                            cur, sizeof cur, val,
                            sizeof val, &neg);
            o->selected = get_bool(ctx, so, "selected");
            JS_FreeValue(ctx, so);
            if (rc) {
                JS_FreeValue(ctx, ship);
                return rc;
            }
            scopy(o->label, label, sizeof o->label);
            fmt_amount(o->amount, sizeof o->amount, cur,
                       val);
            r->nship++;
        }
    }
    JS_FreeValue(ctx, ship);
    return 0;
}

/* ---------- test identity / addresses --------------- */
static const char *addr_field(int idx, const char *k)
{
    if (idx == 0) {
        if (!strcmp(k, "country")) return "US";
        if (!strcmp(k, "region")) return "CA";
        if (!strcmp(k, "city")) return "Mountain View";
        if (!strcmp(k, "postalCode")) return "94043";
        if (!strcmp(k, "recipient")) return "Test User";
        if (!strcmp(k, "phone")) return "+1 555 0100";
        if (!strcmp(k, "line")) return "1600 Test Way";
    } else {
        if (!strcmp(k, "country")) return "CN";
        if (!strcmp(k, "region")) return "Jiangsu";
        if (!strcmp(k, "city")) return "Wuxi";
        if (!strcmp(k, "postalCode")) return "214000";
        if (!strcmp(k, "recipient")) return "Test User";
        if (!strcmp(k, "phone")) return "+86 138 0000 0000";
        if (!strcmp(k, "line")) return "1 Test Road";
    }
    return "";
}
static JSValue make_address(JSContext *ctx, int idx)
{
    JSValue o = JS_NewObjectClass(ctx, pay_addr_class_id);
    JSValue lines = JS_NewArray(ctx);
    JS_SetPropertyUint32(
        ctx, lines, 0,
        JS_NewString(ctx, addr_field(idx, "line")));
    set_str(ctx, o, "country", addr_field(idx, "country"));
    JS_SetPropertyStr(ctx, o, "addressLine", lines);
    set_str(ctx, o, "region", addr_field(idx, "region"));
    set_str(ctx, o, "city", addr_field(idx, "city"));
    set_str(ctx, o, "dependentLocality", "");
    set_str(ctx, o, "postalCode",
            addr_field(idx, "postalCode"));
    set_str(ctx, o, "sortingCode", "");
    set_str(ctx, o, "organization", "");
    set_str(ctx, o, "recipient",
            addr_field(idx, "recipient"));
    set_str(ctx, o, "phone", addr_field(idx, "phone"));
    return o;
}
static JSValue addr_tojson(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    static const char *keys[] = {
        "country", "addressLine", "region", "city",
        "dependentLocality", "postalCode", "sortingCode",
        "organization", "recipient", "phone", 0};
    JSValue o = JS_NewObject(ctx);
    int i;
    (void)argc;
    (void)argv;
    for (i = 0; keys[i]; i++)
        JS_SetPropertyStr(
            ctx, o, keys[i],
            JS_GetPropertyStr(ctx, this_val, keys[i]));
    return o;
}
static const JSCFunctionListEntry pay_addr_proto[] = {
    JS_CFUNC_DEF("toJSON", 0, addr_tojson),
};

/* ---------- sheet text ------------------------------ */
static void sheet_refresh(struct pay_req *r,
                          const char *note, int mode)
{
    char total[160], items[640], ship[768];
    int i, off;
    snprintf(total, sizeof total, "%s  %s %s",
             r->total_label[0] ? r->total_label : "Total",
             r->total_cur, r->total_val);
    items[0] = 0;
    off = 0;
    for (i = 0; i < r->nitems; i++)
        off += snprintf(items + off,
                        sizeof items - (size_t)off,
                        "%s%s  %s", i ? "\n" : "",
                        r->items[i].label,
                        r->items[i].amount);
    ship[0] = 0;
    if (r->req_ship) {
        off = snprintf(ship, sizeof ship,
                       "Ship to: %s, %s %s",
                       addr_field(r->addr_idx, "city"),
                       addr_field(r->addr_idx, "region"),
                       addr_field(r->addr_idx,
                                  "postalCode"));
        for (i = 0; i < r->nship; i++)
            off += snprintf(
                ship + off, sizeof ship - (size_t)off,
                "\n%s %s  %s",
                r->ship[i].selected ? "[x]" : "[ ]",
                r->ship[i].label, r->ship[i].amount);
    }
    pay_host_sheet(g_pay.origin, total, items, ship,
                   note ? note : "", mode);
}
static const char *selected_ship_id(struct pay_req *r)
{
    int i;
    for (i = 0; i < r->nship; i++)
        if (r->ship[i].selected)
            return r->ship[i].id;
    return 0;
}
static void sync_request_props(JSContext *ctx,
                               struct pay_req *r)
{
    const char *sid;
    if (JS_IsUndefined(r->self))
        return;
    if (r->req_ship)
        JS_SetPropertyStr(ctx, r->self, "shippingAddress",
                          make_address(ctx, r->addr_idx));
    sid = selected_ship_id(r);
    JS_SetPropertyStr(
        ctx, r->self, "shippingOption",
        sid ? JS_NewString(ctx, sid) : JS_NULL);
}

/* ---------- events ---------------------------------- */
static JSValue evt_update_with(JSContext *ctx,
                               JSValueConst this_val,
                               int argc,
                               JSValueConst *argv);
static const JSCFunctionListEntry pay_evt_proto[] = {
    JS_CFUNC_DEF("updateWith", 1, evt_update_with),
};
struct pay_evt {
    struct pay_req *req;
    int updated;
};
static void dispatch_event(JSContext *ctx,
                           struct pay_req *r,
                           const char *type)
{
    JSValue ev = JS_NewObjectClass(ctx, pay_evt_class_id);
    struct pay_evt *pe = malloc(sizeof *pe);
    JSValue handler;
    char prop[48];
    int i;
    pe->req = r;
    pe->updated = 0;
    JS_SetOpaque(ev, pe);
    set_str(ctx, ev, "type", type);
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, r->self));
    JS_SetPropertyStr(ctx, ev, "currentTarget",
                      JS_DupValue(ctx, r->self));
    snprintf(prop, sizeof prop, "on%s", type);
    handler = JS_GetPropertyStr(ctx, r->self, prop);
    if (JS_IsFunction(ctx, handler)) {
        JSValue ret = JS_Call(ctx, handler, r->self, 1,
                              &ev);
        JS_FreeValue(ctx, ret);
    }
    JS_FreeValue(ctx, handler);
    for (i = 0; i < r->nlisten; i++) {
        if (!strcmp(r->listen[i].type, type)) {
            JSValue ret = JS_Call(ctx, r->listen[i].fn,
                                  r->self, 1, &ev);
            JS_FreeValue(ctx, ret);
        }
    }
    JS_FreeValue(ctx, ev);
    pay_marker("event", (long)strlen(type));
}
/* updateWith(promise): apply resolved details */
static JSValue upd_then(JSContext *ctx,
                        JSValueConst this_val, int argc,
                        JSValueConst *argv)
{
    struct pay_req *r = g_pay.upd_req;
    (void)this_val;
    if (r && argc > 0 && JS_IsObject(argv[0])) {
        int rc = apply_details(ctx, r, argv[0], 0);
        pay_marker("updateWith", rc);
        if (!rc && g_pay.active == r) {
            sync_request_props(ctx, r);
            sheet_refresh(r, "", 0);
        }
    }
    return JS_UNDEFINED;
}
static JSValue evt_update_with(JSContext *ctx,
                               JSValueConst this_val,
                               int argc,
                               JSValueConst *argv)
{
    struct pay_evt *pe =
        JS_GetOpaque(this_val, pay_evt_class_id);
    JSValue then_fn, fn, ret;
    if (!pe)
        return JS_ThrowTypeError(ctx, "Illegal invocation");
    if (pe->updated)
        return JS_ThrowTypeError(
            ctx, "updateWith already called");
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(
            ctx, "updateWith needs a promise");
    pe->updated = 1;
    g_pay.upd_req = pe->req;
    fn = JS_NewCFunction(ctx, upd_then, "payUpdate", 1);
    then_fn = JS_GetPropertyStr(ctx, argv[0], "then");
    if (JS_IsFunction(ctx, then_fn)) {
        ret = JS_Call(ctx, then_fn, argv[0], 1, &fn);
        JS_FreeValue(ctx, ret);
    } else {
        /* plain details object accepted too */
        int rc = apply_details(ctx, pe->req, argv[0], 0);
        if (!rc && g_pay.active == pe->req) {
            sync_request_props(ctx, pe->req);
            sheet_refresh(pe->req, "", 0);
        }
    }
    JS_FreeValue(ctx, then_fn);
    JS_FreeValue(ctx, fn);
    return JS_UNDEFINED;
}

/* ---------- response -------------------------------- */
static JSValue resp_complete(JSContext *ctx,
                             JSValueConst this_val,
                             int argc,
                             JSValueConst *argv);
static JSValue resp_retry(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv);
static JSValue resp_tojson(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv);
static const JSCFunctionListEntry pay_resp_proto[] = {
    JS_CFUNC_DEF("complete", 1, resp_complete),
    JS_CFUNC_DEF("retry", 1, resp_retry),
    JS_CFUNC_DEF("toJSON", 0, resp_tojson),
};
static struct pay_req *req_of(JSValueConst v,
                              JSClassID cid)
{
    return JS_GetOpaque(v, cid);
}
static JSValue make_response(JSContext *ctx,
                             struct pay_req *r)
{
    JSValue o = JS_NewObjectClass(ctx, pay_resp_class_id);
    JSValue d = JS_NewObject(ctx);
    const char *sid;
    JS_SetOpaque(o, r);
    set_str(ctx, o, "requestId", r->id);
    set_str(ctx, o, "methodName", "basic-card");
    /* simulated test card only, stated */
    set_str(ctx, d, "cardNumber", "4242424242424242");
    set_str(ctx, d, "cardholderName", "TEST USER");
    set_str(ctx, d, "expiryMonth", "12");
    set_str(ctx, d, "expiryYear", "2030");
    set_str(ctx, d, "cardSecurityCode", "123");
    JS_SetPropertyStr(ctx, d, "billingAddress",
                      make_address(ctx, r->addr_idx));
    JS_SetPropertyStr(ctx, o, "details", d);
    if (r->req_ship)
        JS_SetPropertyStr(ctx, o, "shippingAddress",
                          make_address(ctx, r->addr_idx));
    else
        JS_SetPropertyStr(ctx, o, "shippingAddress",
                          JS_NULL);
    sid = selected_ship_id(r);
    JS_SetPropertyStr(
        ctx, o, "shippingOption",
        sid ? JS_NewString(ctx, sid) : JS_NULL);
    JS_SetPropertyStr(
        ctx, o, "payerName",
        r->req_name ? JS_NewString(ctx, "Test User")
                    : JS_NULL);
    JS_SetPropertyStr(
        ctx, o, "payerEmail",
        r->req_email
            ? JS_NewString(ctx, "test@example.com")
            : JS_NULL);
    JS_SetPropertyStr(
        ctx, o, "payerPhone",
        r->req_phone ? JS_NewString(ctx, "+1 555 0100")
                     : JS_NULL);
    return o;
}
static JSValue resp_complete(JSContext *ctx,
                             JSValueConst this_val,
                             int argc,
                             JSValueConst *argv)
{
    struct pay_req *r = req_of(this_val, pay_resp_class_id);
    char result[16] = "";
    if (!r)
        return JS_ThrowTypeError(ctx, "Illegal invocation");
    if (argc > 0 && JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) {
            scopy(result, s, sizeof result);
            JS_FreeCString(ctx, s);
        }
    }
    if (strcmp(result, "success") &&
        strcmp(result, "fail") &&
        strcmp(result, "unknown") && result[0])
        return JS_ThrowTypeError(
            ctx, "invalid complete result");
    if (r->completed)
        return pay_reject(ctx, "InvalidStateError",
                          "complete already called");
    r->completed = 1;
    r->state = 3;
    if (g_pay.active == r) {
        pay_host_sheet("", "", "", "", "", 2);
        g_pay.active = 0;
    }
    pay_marker("complete",
               !strcmp(result, "success") ? 1 : 0);
    return pay_resolve(ctx, JS_UNDEFINED);
}
static JSValue resp_retry(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    struct pay_req *r = req_of(this_val, pay_resp_class_id);
    char note[160] = "Please check payment details";
    JSValue prom, resolving[2];
    if (!r)
        return JS_ThrowTypeError(ctx, "Illegal invocation");
    if (r->completed || r->state != 2)
        return pay_reject(ctx, "InvalidStateError",
                          "retry not allowed now");
    if (argc > 0 && JS_IsObject(argv[0])) {
        char buf[160];
        if (get_str(ctx, argv[0], "error", buf,
                    sizeof buf) && buf[0])
            scopy(note, buf, sizeof note);
    }
    prom = JS_NewPromiseCapability(ctx, resolving);
    r->retry_res = resolving[0];
    r->retry_rej = resolving[1];
    r->retry_pend = 1;
    r->state = 1; /* sheet interactive again */
    g_pay.active = r;
    sheet_refresh(r, note, 0);
    pay_marker("retry", 1);
    return prom;
}
static JSValue resp_tojson(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    static const char *keys[] = {
        "requestId", "methodName", "details",
        "shippingAddress", "shippingOption", "payerName",
        "payerEmail", "payerPhone", 0};
    JSValue o = JS_NewObject(ctx);
    int i;
    (void)argc;
    (void)argv;
    for (i = 0; keys[i]; i++)
        JS_SetPropertyStr(
            ctx, o, keys[i],
            JS_GetPropertyStr(ctx, this_val, keys[i]));
    return o;
}

/* ---------- request --------------------------------- */
static JSValue req_can_make(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    struct pay_req *r = req_of(this_val, pay_req_class_id);
    (void)argc;
    (void)argv;
    if (!r)
        return JS_ThrowTypeError(ctx, "Illegal invocation");
    return pay_resolve(ctx,
                       JS_NewBool(ctx, r->has_basic));
}
static JSValue req_has_enrolled(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    struct pay_req *r = req_of(this_val, pay_req_class_id);
    (void)argc;
    (void)argv;
    if (!r)
        return JS_ThrowTypeError(ctx, "Illegal invocation");
    /* simulated test instrument counts as enrolled */
    return pay_resolve(ctx,
                       JS_NewBool(ctx, r->has_basic));
}
extern int pp_allows(const char *feature); /* PERMPOL-S1 */
static JSValue req_show(JSContext *ctx,
                        JSValueConst this_val, int argc,
                        JSValueConst *argv)
{
    struct pay_req *r = req_of(this_val, pay_req_class_id);
    JSValue prom, resolving[2];
    (void)argc;
    (void)argv;
    if (!r)
        return JS_ThrowTypeError(ctx, "Illegal invocation");
    if (!g_pay.secure)
        return pay_reject(ctx, "NotAllowedError",
                          "secure context required");
    if (!pp_allows("payment"))
        return pay_reject(
            ctx, "NotAllowedError",
            "payment blocked by Permissions Policy");
    if (!r->has_basic)
        return pay_reject(ctx, "NotSupportedError",
                          "no supported payment method");
    if (r->state != 0 || g_pay.active)
        return pay_reject(ctx, "InvalidStateError",
                          "already showing or used");
    prom = JS_NewPromiseCapability(ctx, resolving);
    r->show_res = resolving[0];
    r->show_rej = resolving[1];
    r->state = 1;
    g_pay.active = r;
    sync_request_props(ctx, r);
    sheet_refresh(r, "", 0);
    pay_marker("show", 1);
    return prom;
}
static JSValue req_abort(JSContext *ctx,
                         JSValueConst this_val, int argc,
                         JSValueConst *argv)
{
    struct pay_req *r = req_of(this_val, pay_req_class_id);
    (void)argc;
    (void)argv;
    if (!r)
        return JS_ThrowTypeError(ctx, "Illegal invocation");
    if (r->state != 1 || g_pay.active != r)
        return pay_reject(ctx, "InvalidStateError",
                          "not showing");
    pay_host_sheet("", "", "", "", "", 2);
    g_pay.active = 0;
    r->state = 3;
    if (r->retry_pend) {
        JSValue ret = JS_Call(
            ctx, r->retry_rej, JS_UNDEFINED, 1,
            (JSValue[]){pay_dom_error(ctx, "AbortError",
                                      "aborted")});
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, r->retry_res);
        JS_FreeValue(ctx, r->retry_rej);
        r->retry_res = r->retry_rej = JS_UNDEFINED;
        r->retry_pend = 0;
    } else {
        JSValue err =
            pay_dom_error(ctx, "AbortError", "aborted");
        JSValue ret = JS_Call(ctx, r->show_rej,
                              JS_UNDEFINED, 1, &err);
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, err);
        JS_FreeValue(ctx, r->show_res);
        JS_FreeValue(ctx, r->show_rej);
        r->show_res = r->show_rej = JS_UNDEFINED;
    }
    pay_marker("abort", 1);
    js_burst_call(pay_noop_burst, 0);
    return pay_resolve(ctx, JS_UNDEFINED);
}
static JSValue req_add_listener(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    struct pay_req *r = req_of(this_val, pay_req_class_id);
    char type[32];
    if (!r || argc < 2 || !JS_IsString(argv[0]) ||
        !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    {
        const char *s = JS_ToCString(ctx, argv[0]);
        scopy(type, s ? s : "", sizeof type);
        if (s)
            JS_FreeCString(ctx, s);
    }
    if (r->nlisten < PAY_MAX_LISTEN) {
        scopy(r->listen[r->nlisten].type, type, 32);
        r->listen[r->nlisten].fn =
            JS_DupValue(ctx, argv[1]);
        r->nlisten++;
    }
    return JS_UNDEFINED;
}
static JSValue req_remove_listener(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    struct pay_req *r = req_of(this_val, pay_req_class_id);
    char type[32];
    int i;
    if (!r || argc < 2 || !JS_IsString(argv[0]))
        return JS_UNDEFINED;
    {
        const char *s = JS_ToCString(ctx, argv[0]);
        scopy(type, s ? s : "", sizeof type);
        if (s)
            JS_FreeCString(ctx, s);
    }
    for (i = 0; i < r->nlisten; i++) {
        if (!strcmp(r->listen[i].type, type) &&
            JS_VALUE_GET_PTR(r->listen[i].fn) ==
                JS_VALUE_GET_PTR(argv[1])) {
            JS_FreeValue(ctx, r->listen[i].fn);
            r->listen[i] = r->listen[--r->nlisten];
            break;
        }
    }
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry pay_req_proto[] = {
    JS_CFUNC_DEF("canMakePayment", 0, req_can_make),
    JS_CFUNC_DEF("hasEnrolledInstrument", 0,
                 req_has_enrolled),
    JS_CFUNC_DEF("show", 0, req_show),
    JS_CFUNC_DEF("abort", 0, req_abort),
    JS_CFUNC_DEF("addEventListener", 2, req_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 req_remove_listener),
};

static JSValue pay_ctor(JSContext *ctx,
                        JSValueConst new_target, int argc,
                        JSValueConst *argv)
{
    struct pay_req *r = 0;
    JSValue o;
    int i, n, rc;
    (void)new_target;
    if (argc < 2)
        return JS_ThrowTypeError(
            ctx, "PaymentRequest needs methodData+details");
    if (!is_array(ctx, argv[0]) ||
        arr_len(ctx, argv[0]) < 1)
        return JS_ThrowTypeError(
            ctx, "methodData must be a non-empty array");
    for (i = 0; i < PAY_MAX_REQ; i++)
        if (!g_pay.reqs[i].used) {
            r = &g_pay.reqs[i];
            break;
        }
    if (!r)
        return JS_ThrowTypeError(
            ctx, "too many PaymentRequests (cap 8)");
    memset(r, 0, sizeof *r);
    r->self = JS_UNDEFINED;
    r->response = JS_UNDEFINED;
    r->show_res = r->show_rej = JS_UNDEFINED;
    r->retry_res = r->retry_rej = JS_UNDEFINED;
    n = arr_len(ctx, argv[0]);
    for (i = 0; i < n; i++) {
        JSValue m = JS_GetPropertyUint32(ctx, argv[0],
                                         (uint32_t)i);
        char sm[160];
        int ok = JS_IsObject(m) &&
                 get_str(ctx, m, "supportedMethods", sm,
                         sizeof sm) && sm[0];
        JS_FreeValue(ctx, m);
        if (!ok)
            return JS_ThrowTypeError(
                ctx, "supportedMethods required");
        if (!strcmp(sm, "basic-card"))
            r->has_basic = 1;
        /* URL / other methods: unsupported, stated */
    }
    rc = apply_details(ctx, r, argv[1], 1);
    if (rc == 2)
        return JS_ThrowRangeError(
            ctx, "invalid currency code");
    if (rc)
        return JS_ThrowTypeError(
            ctx, "invalid payment details");
    {
        char idbuf[64];
        if (get_str(ctx, argv[1], "id", idbuf,
                    sizeof idbuf) && idbuf[0])
            scopy(r->id, idbuf, sizeof r->id);
        else
            snprintf(r->id, sizeof r->id,
                     "pay-%u-%d", ++g_pay.id_seq,
                     (int)(r - g_pay.reqs));
    }
    scopy(r->ship_type, "shipping",
          sizeof r->ship_type);
    if (argc > 2 && JS_IsObject(argv[2])) {
        char st[16];
        r->req_name = get_bool(ctx, argv[2],
                               "requestPayerName");
        r->req_email = get_bool(ctx, argv[2],
                                "requestPayerEmail");
        r->req_phone = get_bool(ctx, argv[2],
                                "requestPayerPhone");
        r->req_ship = get_bool(ctx, argv[2],
                               "requestShipping");
        if (get_str(ctx, argv[2], "shippingType", st,
                    sizeof st)) {
            if (strcmp(st, "shipping") &&
                strcmp(st, "delivery") &&
                strcmp(st, "pickup"))
                return JS_ThrowTypeError(
                    ctx, "invalid shippingType");
            scopy(r->ship_type, st, sizeof r->ship_type);
        }
    }
    r->used = 1;
    o = JS_NewObjectClass(ctx, pay_req_class_id);
    JS_SetOpaque(o, r);
    r->self = JS_DupValue(ctx, o);
    set_str(ctx, o, "id", r->id);
    JS_SetPropertyStr(ctx, o, "shippingAddress", JS_NULL);
    JS_SetPropertyStr(ctx, o, "shippingOption", JS_NULL);
    set_str(ctx, o, "shippingType",
            r->req_ship ? r->ship_type : "");
    if (!r->req_ship)
        JS_SetPropertyStr(ctx, o, "shippingType", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onshippingaddresschange",
                      JS_NULL);
    JS_SetPropertyStr(ctx, o, "onshippingoptionchange",
                      JS_NULL);
    JS_SetPropertyStr(ctx, o, "onpaymentmethodchange",
                      JS_NULL);
    pay_marker("ctor", r->has_basic);
    return o;
}
static JSValue illegal_ctor(JSContext *ctx,
                            JSValueConst new_target,
                            int argc, JSValueConst *argv)
{
    (void)new_target;
    (void)argc;
    (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}

/* ---------- tick / lifecycle ------------------------ */
static void settle(JSContext *ctx, JSValue *fn,
                   JSValue val)
{
    JSValue ret = JS_Call(ctx, *fn, JS_UNDEFINED, 1, &val);
    JS_FreeValue(ctx, ret);
    JS_FreeValue(ctx, val);
}
void pay_tick(void)
{
    JSContext *ctx = g_pay.ctx;
    struct pay_req *r = g_pay.active;
    int arg = 0, ev;
    if (!ctx || !r)
        return;
    ev = pay_host_event(&arg);
    if (!ev)
        return;
    if (ev == 3 && r->req_ship && r->state == 1) {
        r->addr_idx ^= 1;
        sync_request_props(ctx, r);
        sheet_refresh(r, "", 0);
        dispatch_event(ctx, r, "shippingaddresschange");
        js_burst_call(pay_noop_burst, 0);
        return;
    }
    if (ev == 4 && r->req_ship && r->state == 1 &&
        arg >= 0 && arg < r->nship) {
        int i;
        for (i = 0; i < r->nship; i++)
            r->ship[i].selected = (i == arg);
        sync_request_props(ctx, r);
        sheet_refresh(r, "", 0);
        dispatch_event(ctx, r, "shippingoptionchange");
        js_burst_call(pay_noop_burst, 0);
        return;
    }
    if (ev == 1 && r->state == 1) { /* Pay */
        r->state = 2;
        sheet_refresh(r, "Processing...", 1);
        if (JS_IsUndefined(r->response))
            r->response = make_response(ctx, r);
        else {
            /* retry: refresh shipping fields */
            const char *sid = selected_ship_id(r);
            if (r->req_ship)
                JS_SetPropertyStr(
                    ctx, r->response, "shippingAddress",
                    make_address(ctx, r->addr_idx));
            JS_SetPropertyStr(
                ctx, r->response, "shippingOption",
                sid ? JS_NewString(ctx, sid) : JS_NULL);
        }
        pay_marker("pay", r->retry_pend ? 2 : 1);
        if (r->retry_pend) {
            settle(ctx, &r->retry_res, JS_UNDEFINED);
            JS_FreeValue(ctx, r->retry_res);
            JS_FreeValue(ctx, r->retry_rej);
            r->retry_res = r->retry_rej = JS_UNDEFINED;
            r->retry_pend = 0;
        } else {
            settle(ctx, &r->show_res,
                   JS_DupValue(ctx, r->response));
            JS_FreeValue(ctx, r->show_res);
            JS_FreeValue(ctx, r->show_rej);
            r->show_res = r->show_rej = JS_UNDEFINED;
        }
        js_burst_call(pay_noop_burst, 0);
        return;
    }
    if (ev == 2 && r->state == 1) { /* Cancel */
        pay_host_sheet("", "", "", "", "", 2);
        g_pay.active = 0;
        r->state = 3;
        pay_marker("cancel", 1);
        if (r->retry_pend) {
            settle(ctx, &r->retry_rej,
                   pay_dom_error(ctx, "AbortError",
                                 "user cancelled"));
            JS_FreeValue(ctx, r->retry_res);
            JS_FreeValue(ctx, r->retry_rej);
            r->retry_res = r->retry_rej = JS_UNDEFINED;
            r->retry_pend = 0;
        } else {
            settle(ctx, &r->show_rej,
                   pay_dom_error(ctx, "AbortError",
                                 "user cancelled"));
            JS_FreeValue(ctx, r->show_res);
            JS_FreeValue(ctx, r->show_rej);
            r->show_res = r->show_rej = JS_UNDEFINED;
        }
        js_burst_call(pay_noop_burst, 0);
        return;
    }
}
void pay_end_page(void)
{
    int i, j;
    JSContext *ctx = g_pay.ctx;
    if (g_pay.active) {
        pay_host_sheet("", "", "", "", "", 2);
        g_pay.active = 0;
    }
    if (ctx) {
        for (i = 0; i < PAY_MAX_REQ; i++) {
            struct pay_req *r = &g_pay.reqs[i];
            if (!r->used)
                continue;
            JS_FreeValue(ctx, r->self);
            JS_FreeValue(ctx, r->response);
            JS_FreeValue(ctx, r->show_res);
            JS_FreeValue(ctx, r->show_rej);
            JS_FreeValue(ctx, r->retry_res);
            JS_FreeValue(ctx, r->retry_rej);
            for (j = 0; j < r->nlisten; j++)
                JS_FreeValue(ctx, r->listen[j].fn);
        }
    }
    memset(&g_pay, 0, sizeof g_pay);
}
void *pay_live_table(int *size)
{
    *size = (int)sizeof g_pay;
    return &g_pay;
}
static void pay_ensure_classes(JSContext *ctx,
                               JSRuntime *rt)
{
    JSValue proto;
    JSClassDef def;
    struct {
        JSClassID *id;
        const char *name;
        const JSCFunctionListEntry *proto;
        int nproto;
    } cls[] = {
        {&pay_req_class_id, "PaymentRequest",
         pay_req_proto,
         (int)(sizeof pay_req_proto /
               sizeof pay_req_proto[0])},
        {&pay_resp_class_id, "PaymentResponse",
         pay_resp_proto,
         (int)(sizeof pay_resp_proto /
               sizeof pay_resp_proto[0])},
        {&pay_addr_class_id, "PaymentAddress",
         pay_addr_proto,
         (int)(sizeof pay_addr_proto /
               sizeof pay_addr_proto[0])},
        {&pay_evt_class_id, "PaymentRequestUpdateEvent",
         pay_evt_proto,
         (int)(sizeof pay_evt_proto /
               sizeof pay_evt_proto[0])},
    };
    int i;
    for (i = 0; i < 4; i++) {
        if (!*cls[i].id)
            JS_NewClassID(cls[i].id);
        memset(&def, 0, sizeof def);
        def.class_name = cls[i].name;
        JS_NewClass(rt, *cls[i].id, &def);
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(ctx, proto,
                                   cls[i].proto,
                                   cls[i].nproto);
        JS_SetClassProto(ctx, *cls[i].id, proto);
    }
}
void pay_install(JSContext *ctx, JSRuntime *rt,
                 JSValue glob, JSValue nav,
                 const char *url)
{
    JSValue ctor;
    (void)nav;
    memset(&g_pay, 0, sizeof g_pay);
    g_pay.ctx = ctx;
    origin_of(url ? url : "", g_pay.origin,
              sizeof g_pay.origin);
    g_pay.secure = url_secure(url);
    pay_ensure_classes(ctx, rt);
    ctor = JS_NewCFunction2(ctx, pay_ctor,
                            "PaymentRequest", 3,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_GetClassProto(ctx,
                                       pay_req_class_id));
    JS_SetPropertyStr(ctx, glob, "PaymentRequest", ctor);
    ctor = JS_NewCFunction2(ctx, illegal_ctor,
                            "PaymentResponse", 0,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_GetClassProto(ctx,
                                       pay_resp_class_id));
    JS_SetPropertyStr(ctx, glob, "PaymentResponse", ctor);
    ctor = JS_NewCFunction2(ctx, illegal_ctor,
                            "PaymentAddress", 0,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_GetClassProto(ctx,
                                       pay_addr_class_id));
    JS_SetPropertyStr(ctx, glob, "PaymentAddress", ctor);
    ctor = JS_NewCFunction2(
        ctx, illegal_ctor, "PaymentRequestUpdateEvent", 0,
        JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_GetClassProto(ctx,
                                       pay_evt_class_id));
    JS_SetPropertyStr(ctx, glob,
                      "PaymentRequestUpdateEvent", ctor);
    pay_marker("install", g_pay.secure);
}
