/* WASM-S1/S2: WebAssembly JS API binding (BUILD_UI only).
 *
 * Subset, honestly scoped: Module / Instance / Memory /
 * Table / Global / Tag / Exception, compile /
 * instantiate / validate, and compileStreaming /
 * instantiateStreaming (via arrayBuffer()).  The core
 * implements fixed-width SIMD (+relaxed, deterministic
 * choices), threads/atomics, tail calls and exceptions;
 * GC / memory64 / multi-memory remain compile errors,
 * never silent mis-execution.  The guest is a
 * single-threaded agent: a matching atomic wait with a
 * finite timeout reports timed-out immediately and an
 * infinite wait traps (Atomics.wait likewise throws);
 * notify finds no waiters.  v128 never crosses the JS
 * boundary (TypeError), and neither does exnref (node
 * parity: it only surfaces as a thrown
 * WebAssembly.Exception).  Guest caps: memory
 * <= 256 pages (the JS
 * arena is 16 MiB shared), wrapper tables bounded below;
 * objects are reclaimed at page end (no finalizers, the
 * webgl.c precedent), so dropping a reference mid-page
 * does not free the underlying object until navigation.
 */
#include <string.h>
#include <stdlib.h>
#include "quickjs.h"
#include "coopcoep.h" /* COOPCOEP-S1 */
#include "wasmcore.h"

extern unsigned long long js_host_millis(void);
extern int js_deadline_exceeded(void);

#define WASM_GUEST_MAX_PAGES 256
#define MAX_MODULES 64
#define MAX_INSTANCES 64
#define MAX_MEMORIES 128
#define MAX_TABLES 128
#define MAX_GLOBALS 128
#define MAX_FUNCWRAP 256
#define MAX_HOSTFN 256
#define MAX_EXTERNREF 1024
#define MAX_TAGS 128
#define MAX_EXNS 256

struct wasm_module_wrap {
    WasmModule *mod;
    JSValue val;
};
struct wasm_instance_wrap {
    WasmInstance *inst;
    JSValue val;
    JSValue exports;
};
struct wasm_memory_wrap {
    WasmMemory *mem;
    JSValue val;
    JSValue buffer; /* current ArrayBuffer or JS_UNDEFINED */
    JSContext *ctx;
};
struct wasm_table_wrap {
    WasmTable *tab;
    JSValue val;
};
struct wasm_global_wrap {
    WasmGlobal *glob;
    JSValue val;
};
struct wasm_func_wrap {
    WasmFuncInst *f;
    JSValue val;
};
struct wasm_tag_wrap {
    WasmTag *tag;
    JSValue val;
};
struct wasm_exn_wrap {
    WasmExn *exn;
    JSValue val;
};
struct wasm_host_ctx {
    JSContext *ctx;
    JSValue fn;
};

/* all per-page state in one table: TAB-S2 live-blob copy */
static struct {
    JSContext *ctx;
    JSValue compile_error_proto;
    JSValue link_error_proto;
    JSValue runtime_error_proto;
    struct wasm_module_wrap modules[MAX_MODULES];
    int nmodules;
    struct wasm_instance_wrap instances[MAX_INSTANCES];
    int ninstances;
    struct wasm_memory_wrap memories[MAX_MEMORIES];
    int nmemories;
    struct wasm_table_wrap tables[MAX_TABLES];
    int ntables;
    struct wasm_global_wrap globals[MAX_GLOBALS];
    int nglobals;
    struct wasm_func_wrap funcs[MAX_FUNCWRAP];
    int nfuncs;
    struct wasm_host_ctx *hostfns[MAX_HOSTFN];
    int nhostfns;
    JSValue externrefs[MAX_EXTERNREF];
    int nexternrefs;
    struct wasm_tag_wrap tags[MAX_TAGS];
    int ntags;
    struct wasm_exn_wrap exns[MAX_EXNS];
    int nexns;
} W;

static JSClassID wasm_module_class, wasm_instance_class,
    wasm_memory_class, wasm_table_class, wasm_global_class,
    wasm_func_class, wasm_tag_class, wasm_exn_class;

void *wasm_live_table(int *size)
{
    *size = (int)sizeof W;
    return &W;
}

/* ---------- errors ---------- */
static JSValue wasm_throw(JSContext *ctx, JSValue proto,
                          const char *name, const char *msg)
{
    JSValue e = JS_NewObjectProto(ctx, proto);
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    JS_SetPropertyStr(ctx, e, "name", JS_NewString(ctx, name));
    return JS_Throw(ctx, e);
}
static JSValue wasm_throw_err(JSContext *ctx, WasmError *err)
{
    switch (err->kind) {
    case WASM_ERR_COMPILE:
        return wasm_throw(ctx, W.compile_error_proto,
                          "CompileError", err->msg);
    case WASM_ERR_LINK:
        return wasm_throw(ctx, W.link_error_proto,
                          "LinkError", err->msg);
    case WASM_ERR_RANGE:
        return JS_ThrowRangeError(ctx, "%s", err->msg);
    case WASM_ERR_NOMEM:
        return JS_ThrowOutOfMemory(ctx);
    case WASM_ERR_HOST:
        return JS_EXCEPTION; /* host exception already pending */
    default:
        return wasm_throw(ctx, W.runtime_error_proto,
                          "RuntimeError", err->msg);
    }
}

/* ---------- value conversion ---------- */
static uint64_t wasm_externref_from_js(JSContext *ctx,
                                       JSValueConst v)
{
    int i;
    if (JS_IsNull(v))
        return 0;
    for (i = 0; i < W.nexternrefs; i++)
        if (JS_VALUE_GET_PTR(W.externrefs[i]) ==
                JS_VALUE_GET_PTR(v) &&
            JS_VALUE_GET_TAG(W.externrefs[i]) ==
                JS_VALUE_GET_TAG(v))
            return (uint64_t)(i + 1);
    if (W.nexternrefs >= MAX_EXTERNREF)
        return 0;
    W.externrefs[W.nexternrefs] = JS_DupValue(ctx, v);
    return (uint64_t)(++W.nexternrefs);
}
static JSValue wasm_externref_to_js(JSContext *ctx, uint64_t h)
{
    if (!h || h > (uint64_t)W.nexternrefs)
        return JS_NULL;
    return JS_DupValue(ctx, W.externrefs[h - 1]);
}

static JSValue wasm_wrap_func(JSContext *ctx, WasmFuncInst *f);
static struct wasm_tag_wrap *wasm_wrap_tag(JSContext *ctx,
                                           WasmTag *tag)
{
    int i;
    struct wasm_tag_wrap *w;
    JSValue o;
    for (i = 0; i < W.ntags; i++)
        if (W.tags[i].tag == tag)
            return &W.tags[i];
    if (W.ntags >= MAX_TAGS)
        return 0;
    w = &W.tags[W.ntags];
    w->tag = tag;
    wasm_tag_ref(tag);
    o = JS_NewObjectClass(ctx, wasm_tag_class);
    if (JS_IsException(o)) {
        wasm_tag_unref(tag);
        return 0;
    }
    JS_SetOpaque(o, w);
    w->val = o;
    W.ntags++;
    return w;
}
static struct wasm_exn_wrap *wasm_wrap_exn(JSContext *ctx,
                                           WasmExn *exn)
{
    int i;
    struct wasm_exn_wrap *w;
    JSValue o;
    for (i = 0; i < W.nexns; i++)
        if (W.exns[i].exn == exn)
            return &W.exns[i];
    if (W.nexns >= MAX_EXNS)
        return 0;
    w = &W.exns[W.nexns];
    w->exn = exn;
    wasm_exn_ref(exn);
    o = JS_NewObjectClass(ctx, wasm_exn_class);
    if (JS_IsException(o)) {
        wasm_exn_unref(exn);
        return 0;
    }
    JS_SetOpaque(o, w);
    w->val = o;
    W.nexns++;
    return w;
}
static int wasm_host_call(void *vctx, int id,
                          const WasmVal *args, int nargs,
                          WasmVal *rets, int nrets,
                          WasmError *err);

static JSValue wasm_val_to_js(JSContext *ctx, WasmVal *v)
{
    switch (v->type) {
    case WT_I32:
        return JS_NewInt32(ctx, (int32_t)v->v);
    case WT_I64:
        return JS_NewBigInt64(ctx, (int64_t)v->v);
    case WT_F32:
        return JS_NewFloat64(ctx, (double)wasm_f32(v->v));
    case WT_F64:
        return JS_NewFloat64(ctx, wasm_f64(v->v));
    case WT_FUNCREF:
        if (!v->v)
            return JS_NULL;
        return wasm_wrap_func(
            ctx, (WasmFuncInst *)(uintptr_t)v->v);
    case WT_V128:
        return JS_ThrowTypeError(
            ctx, "v128 value cannot cross the JS boundary");
    case WT_EXNREF:
        return JS_ThrowTypeError(
            ctx, "exnref value cannot cross the JS boundary");
    case WT_ANYREF: case WT_EQREF: case WT_I31REF:
    case WT_ARRAYREF: case WT_STRUCTREF:
    case WT_NULLREF: case WT_NULLEXTERNREF:
    case WT_NULLFUNCREF: case WT_NULLEXNREF:
        /* GC references do not cross to JS (stated,
         * same line as v128/exnref); null is null.
         * An internalized extern unwraps back. */
        if (!v->v)
            return JS_NULL;
        if (v->type == WT_ANYREF &&
            !wasm_gc_is_i31(v->v) &&
            ((WasmGcObj *)(uintptr_t)v->v)->kind == 3)
            return wasm_externref_to_js(
                ctx, ((WasmGcObj *)(uintptr_t)v->v)
                         ->fields[0].lo);
        return JS_ThrowTypeError(
            ctx, "GC reference cannot cross the JS boundary");
    default: /* externref */
        if (wasm_gc_is_externalized(v->v))
            return JS_ThrowTypeError(ctx,
                "GC reference cannot cross the JS boundary");
        return wasm_externref_to_js(ctx, v->v);
    }
}

/* returns 0 ok, -1 exception pending */
static int wasm_val_from_js(JSContext *ctx, uint8_t type,
                            JSValueConst v, uint64_t *out)
{
    switch (type) {
    case WT_I32: {
        int32_t x;
        if (JS_ToInt32(ctx, &x, v))
            return -1;
        *out = (uint32_t)x;
        return 0;
    }
    case WT_I64: {
        int64_t x;
        if (JS_ToBigInt64(ctx, &x, v)) {
            JS_ThrowTypeError(
                ctx, "i64 value must be a BigInt");
            return -1;
        }
        *out = (uint64_t)x;
        return 0;
    }
    case WT_F32: {
        double d;
        if (JS_ToFloat64(ctx, &d, v))
            return -1;
        *out = wasm_f32bits((float)d);
        return 0;
    }
    case WT_F64: {
        double d;
        if (JS_ToFloat64(ctx, &d, v))
            return -1;
        *out = wasm_f64bits(d);
        return 0;
    }
    case WT_FUNCREF: {
        struct wasm_func_wrap *w;
        if (JS_IsNull(v) || JS_IsUndefined(v)) {
            *out = 0;
            return 0;
        }
        w = (struct wasm_func_wrap *)JS_GetOpaque(
            v, wasm_func_class);
        if (w) {
            *out = (uint64_t)(uintptr_t)w->f;
            return 0;
        }
        if (JS_IsFunction(ctx, v)) {
            /* plain callable: host func, empty signature
             * (context type unknown here) */
            WasmFuncType sig;
            WasmFuncInst *f;
            struct wasm_host_ctx *hc;
            sig.nparams = 0;
            sig.nresults = 0;
            sig.params = 0;
            sig.results = 0;
            hc = (struct wasm_host_ctx *)calloc(1, sizeof *hc);
            if (!hc || W.nhostfns >= MAX_HOSTFN) {
                free(hc);
                JS_ThrowOutOfMemory(ctx);
                return -1;
            }
            hc->ctx = ctx;
            hc->fn = JS_DupValue(ctx, v);
            f = wasm_host_func_new(&sig, wasm_host_call, hc,
                                   W.nhostfns);
            if (!f) {
                JS_FreeValue(ctx, hc->fn);
                free(hc);
                JS_ThrowOutOfMemory(ctx);
                return -1;
            }
            W.hostfns[W.nhostfns++] = hc;
            *out = (uint64_t)(uintptr_t)f;
            return 0;
        }
        JS_ThrowTypeError(ctx, "funcref value must be a function");
        return -1;
    }
    case WT_V128:
        JS_ThrowTypeError(
            ctx, "v128 value cannot cross the JS boundary");
        return -1;
    case WT_EXNREF:
        JS_ThrowTypeError(
            ctx, "exnref value cannot cross the JS boundary");
        return -1;
    case WT_ANYREF:
        /* JS value internalizes as extern (spec);
         * null/undefined is the null anyref */
        if (JS_IsNull(v) || JS_IsUndefined(v)) {
            *out = 0;
            return 0;
        }
        *out = (uint64_t)(uintptr_t)wasm_gc_wrap_extern(
            wasm_externref_from_js(ctx, v));
        return 0;
    case WT_EQREF: case WT_I31REF: case WT_ARRAYREF:
    case WT_STRUCTREF: case WT_NULLREF:
    case WT_NULLEXTERNREF: case WT_NULLFUNCREF:
    case WT_NULLEXNREF:
        if (JS_IsNull(v) || JS_IsUndefined(v)) {
            *out = 0;
            return 0;
        }
        JS_ThrowTypeError(
            ctx, "GC reference cannot cross the JS boundary");
        return -1;
    default:
        *out = wasm_externref_from_js(ctx, v);
        return 0;
    }
}

/* host (JS import) call from wasm */
static int wasm_host_call(void *vctx, int id,
                          const WasmVal *args, int nargs,
                          WasmVal *rets, int nrets,
                          WasmError *err)
{
    struct wasm_host_ctx *hc = (struct wasm_host_ctx *)vctx;
    JSContext *ctx = hc->ctx;
    JSValue argv[32], r;
    int i;
    (void)id;
    if (nargs > 32) {
        wasm_err_set(err, WASM_ERR_TRAP, "too many arguments");
        return WASM_ERR_TRAP;
    }
    for (i = 0; i < nargs; i++) {
        WasmVal a = args[i];
        argv[i] = wasm_val_to_js(ctx, &a);
        if (JS_IsException(argv[i])) {
            int j;
            for (j = 0; j < i; j++)
                JS_FreeValue(ctx, argv[j]);
            wasm_err_set(err, WASM_ERR_HOST, "host exception");
            return WASM_ERR_HOST;
        }
    }
    r = JS_Call(ctx, hc->fn, JS_UNDEFINED, nargs, argv);
    for (i = 0; i < nargs; i++)
        JS_FreeValue(ctx, argv[i]);
    if (JS_IsException(r)) {
        JSValue e = JS_GetException(ctx);
        struct wasm_exn_wrap *ew =
            (struct wasm_exn_wrap *)JS_GetOpaque(
                e, wasm_exn_class);
        if (ew) {
            wasm_exn_ref(ew->exn);
            if (wasm_pending_exn)
                wasm_exn_unref(wasm_pending_exn);
            wasm_pending_exn = ew->exn;
            JS_FreeValue(ctx, e);
            wasm_err_set(err, WASM_ERR_EXN, "exception");
            return WASM_ERR_EXN;
        }
        JS_Throw(ctx, e);
        wasm_err_set(err, WASM_ERR_HOST, "host exception");
        return WASM_ERR_HOST;
    }
    if (nrets == 1) {
        if (wasm_val_from_js(ctx, rets[0].type, r,
                             &rets[0].v)) {
            JS_FreeValue(ctx, r);
            wasm_err_set(err, WASM_ERR_HOST, "host exception");
            return WASM_ERR_HOST;
        }
    } else if (nrets > 1) {
        for (i = 0; i < nrets; i++) {
            JSValue el = JS_GetPropertyUint32(ctx, r, i);
            int bad = wasm_val_from_js(ctx, rets[i].type, el,
                                       &rets[i].v);
            JS_FreeValue(ctx, el);
            if (bad) {
                JS_FreeValue(ctx, r);
                wasm_err_set(err, WASM_ERR_HOST,
                             "host exception");
                return WASM_ERR_HOST;
            }
        }
    }
    JS_FreeValue(ctx, r);
    return WASM_OK;
}

static int wasm_interrupt_cb(void *ctx)
{
    (void)ctx;
    return js_deadline_exceeded();
}

/* exported function call */
static JSValue wasm_func_call(JSContext *ctx, JSValueConst func,
                              JSValueConst this_val, int argc,
                              JSValueConst *argv, int flags)
{
    struct wasm_func_wrap *w =
        (struct wasm_func_wrap *)JS_GetOpaque(func,
                                             wasm_func_class);
    WasmFuncInst *f;
    WasmVal args[32], rets[32];
    WasmError err;
    int i, rc;
    (void)this_val;
    (void)flags;
    if (!w)
        return JS_ThrowTypeError(ctx, "not a wasm function");
    f = w->f;
    if (f->sig->nparams > 32 || f->sig->nresults > 32)
        return JS_ThrowRangeError(ctx, "too many parameters");
    for (i = 0; i < f->sig->nparams; i++) {
        args[i].type = f->sig->params[i];
        if (i < argc) {
            if (wasm_val_from_js(ctx, args[i].type, argv[i],
                                 &args[i].v))
                return JS_EXCEPTION;
        } else {
            /* missing arg converts from undefined */
            if (wasm_val_from_js(ctx, args[i].type,
                                 JS_UNDEFINED, &args[i].v))
                return JS_EXCEPTION;
        }
    }
    err.kind = 0;
    err.msg[0] = 0;
    if (!f->is_host) {
        f->inst->interrupt_cb = wasm_interrupt_cb;
        f->inst->interrupt_ctx = ctx;
    }
    {
        WSlot as[32], rs[32];
        for (i = 0; i < f->sig->nparams; i++) {
            as[i].lo = args[i].v;
            as[i].hi = 0;
        }
        rc = wasm_exec_func(f->is_host ? 0 : f->inst, f, as,
                            rs, &err);
        if (rc == WASM_OK)
            for (i = 0; i < f->sig->nresults; i++) {
                rets[i].type = f->sig->results[i];
                rets[i].v = rs[i].lo;
                rets[i].vhi = rs[i].hi;
            }
    }
    if (rc == WASM_ERR_EXN) {
        WasmExn *exn = wasm_take_pending_exn();
        struct wasm_exn_wrap *ew =
            exn ? wasm_wrap_exn(ctx, exn) : 0;
        JSValue v = ew ? JS_DupValue(ctx, ew->val)
                       : JS_ThrowOutOfMemory(ctx);
        if (exn)
            wasm_exn_unref(exn);
        if (JS_IsException(v))
            return v;
        return JS_Throw(ctx, v);
    }
    if (rc == WASM_ERR_HOST &&
        err.msg[0] == 'i' && err.msg[1] == 'n')
        return JS_ThrowInternalError(ctx, "interrupted");
    if (rc != WASM_OK)
        return wasm_throw_err(ctx, &err);
    if (f->sig->nresults == 0)
        return JS_UNDEFINED;
    if (f->sig->nresults == 1)
        return wasm_val_to_js(ctx, &rets[0]);
    {
        JSValue arr = JS_NewArray(ctx);
        for (i = 0; i < f->sig->nresults; i++)
            JS_SetPropertyUint32(ctx, arr, i,
                                 wasm_val_to_js(ctx, &rets[i]));
        return arr;
    }
}

static JSValue wasm_wrap_func(JSContext *ctx, WasmFuncInst *f)
{
    int i;
    struct wasm_func_wrap *w;
    JSValue o;
    if (f->is_host && f->host_fn == wasm_host_call) {
        struct wasm_host_ctx *hc =
            (struct wasm_host_ctx *)f->host_ctx;
        return JS_DupValue(ctx, hc->fn);
    }
    for (i = 0; i < W.nfuncs; i++)
        if (W.funcs[i].f == f)
            return JS_DupValue(ctx, W.funcs[i].val);
    if (W.nfuncs >= MAX_FUNCWRAP)
        return JS_ThrowOutOfMemory(ctx);
    w = &W.funcs[W.nfuncs];
    w->f = f;
    wasm_funcinst_ref(f);
    o = JS_NewObjectClass(ctx, wasm_func_class);
    if (JS_IsException(o)) {
        wasm_funcinst_unref(f);
        return o;
    }
    JS_SetOpaque(o, w);
    w->val = JS_DupValue(ctx, o);
    W.nfuncs++;
    return o;
}

/* ---------- bytes from JS ---------- */
static int wasm_bytes_from_js(JSContext *ctx, JSValueConst v,
                              const uint8_t **out, uint32_t *len)
{
    size_t n = 0;
    uint8_t *p = JS_GetArrayBuffer(ctx, &n, v);
    if (!p) {
        JSValue buf = JS_GetTypedArrayBuffer(ctx, v, 0, 0, 0);
        if (JS_IsException(buf))
            return -1;
        p = JS_GetArrayBuffer(ctx, &n, buf);
        JS_FreeValue(ctx, buf);
        if (!p)
            return -1;
    }
    if (n > (8u << 20)) {
        JS_ThrowRangeError(ctx, "module too large");
        return -1;
    }
    *out = p;
    *len = (uint32_t)n;
    return 0;
}

static struct wasm_module_wrap *wasm_wrap_module(JSContext *ctx,
                                                 WasmModule *m)
{
    struct wasm_module_wrap *w;
    JSValue o;
    if (W.nmodules >= MAX_MODULES)
        return 0;
    w = &W.modules[W.nmodules];
    w->mod = m;
    o = JS_NewObjectClass(ctx, wasm_module_class);
    if (JS_IsException(o))
        return 0;
    JS_SetOpaque(o, w);
    w->val = o;
    W.nmodules++;
    return w;
}

static JSValue wasm_module_ctor(JSContext *ctx,
                                JSValueConst this_val, int argc,
                                JSValueConst *argv)
{
    const uint8_t *bytes;
    uint32_t len;
    WasmError err;
    WasmModule *m;
    struct wasm_module_wrap *w;
    (void)this_val;
    if (argc < 1 ||
        wasm_bytes_from_js(ctx, argv[0], &bytes, &len))
        return JS_ThrowTypeError(
            ctx, "Module constructor requires bytes");
    err.kind = 0;
    err.msg[0] = 0;
    m = wasm_module_compile(bytes, len, WASM_GUEST_MAX_PAGES,
                            &err);
    if (!m)
        return wasm_throw_err(ctx, &err);
    w = wasm_wrap_module(ctx, m);
    if (!w) {
        wasm_module_unref(m);
        return JS_ThrowOutOfMemory(ctx);
    }
    return JS_DupValue(ctx, w->val);
}

static const char *wasm_type_name(uint8_t t)
{
    switch (t) {
    case WT_I32: return "i32";
    case WT_I64: return "i64";
    case WT_F32: return "f32";
    case WT_F64: return "f64";
    case WT_FUNCREF: return "funcref";
    case WT_V128: return "v128";
    case WT_EXNREF: return "exnref";
    case WT_ANYREF: return "anyref";
    case WT_EQREF: return "eqref";
    case WT_I31REF: return "i31ref";
    case WT_ARRAYREF: return "arrayref";
    case WT_STRUCTREF: return "structref";
    default: return "externref";
    }
}
static const char *wasm_kind_name(int kind)
{
    return kind == 0 ? "function" :
           kind == 1 ? "table" :
           kind == 2 ? "memory" :
           kind == 4 ? "tag" : "global";
}

static JSValue wasm_module_exports(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    struct wasm_module_wrap *w;
    JSValue arr;
    int i;
    (void)this_val;
    if (argc < 1 ||
        !(w = (struct wasm_module_wrap *)JS_GetOpaque(
              argv[0], wasm_module_class)))
        return JS_ThrowTypeError(ctx, "expected a Module");
    arr = JS_NewArray(ctx);
    for (i = 0; i < w->mod->nexports; i++) {
        JSValue o = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, o, "name",
                          JS_NewString(
                              ctx, w->mod->exports[i].name));
        JS_SetPropertyStr(ctx, o, "kind",
                          JS_NewString(ctx, wasm_kind_name(
                              w->mod->exports[i].kind)));
        JS_SetPropertyUint32(ctx, arr, i, o);
    }
    return arr;
}
static JSValue wasm_module_imports(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    struct wasm_module_wrap *w;
    JSValue arr;
    int i;
    (void)this_val;
    if (argc < 1 ||
        !(w = (struct wasm_module_wrap *)JS_GetOpaque(
              argv[0], wasm_module_class)))
        return JS_ThrowTypeError(ctx, "expected a Module");
    arr = JS_NewArray(ctx);
    for (i = 0; i < w->mod->nimports; i++) {
        JSValue o = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, o, "module",
                          JS_NewString(
                              ctx, w->mod->imports[i].module));
        JS_SetPropertyStr(ctx, o, "name",
                          JS_NewString(
                              ctx, w->mod->imports[i].name));
        JS_SetPropertyStr(ctx, o, "kind",
                          JS_NewString(ctx, wasm_kind_name(
                              w->mod->imports[i].kind)));
        JS_SetPropertyUint32(ctx, arr, i, o);
    }
    return arr;
}
static JSValue wasm_module_custom_sections(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv)
{
    struct wasm_module_wrap *w;
    const char *name;
    JSValue arr;
    int i, n = 0;
    (void)this_val;
    if (argc < 2 ||
        !(w = (struct wasm_module_wrap *)JS_GetOpaque(
              argv[0], wasm_module_class)))
        return JS_ThrowTypeError(ctx, "expected a Module");
    name = JS_ToCString(ctx, argv[1]);
    if (!name)
        return JS_EXCEPTION;
    arr = JS_NewArray(ctx);
    for (i = 0; i < w->mod->ncustoms; i++) {
        if (!strcmp(w->mod->customs[i].name, name)) {
            JSValue buf = JS_NewArrayBufferCopy(
                ctx,
                w->mod->customs[i].data,
                w->mod->customs[i].len);
            JS_SetPropertyUint32(ctx, arr, n++, buf);
        }
    }
    JS_FreeCString(ctx, name);
    return arr;
}

/* ---------- Memory ---------- */
static void wasm_memory_on_grow(WasmMemory *mem)
{
    struct wasm_memory_wrap *w =
        (struct wasm_memory_wrap *)mem->host_data;
    if (w && !JS_IsUndefined(w->buffer)) {
        /* shared buffers are never detached; the old
         * SharedArrayBuffer keeps its fixed length and
         * the next .buffer access hands out a longer one */
        if (!mem->shared)
            JS_DetachArrayBuffer(w->ctx, w->buffer);
        JS_FreeValue(w->ctx, w->buffer);
        w->buffer = JS_UNDEFINED;
    }
}
static struct wasm_memory_wrap *wasm_wrap_memory(
    JSContext *ctx, WasmMemory *mem)
{
    int i;
    struct wasm_memory_wrap *w;
    JSValue o;
    for (i = 0; i < W.nmemories; i++)
        if (W.memories[i].mem == mem)
            return &W.memories[i];
    if (W.nmemories >= MAX_MEMORIES)
        return 0;
    w = &W.memories[W.nmemories];
    w->mem = mem;
    wasm_memory_ref(mem);
    w->buffer = JS_UNDEFINED;
    w->ctx = ctx;
    mem->host_data = w;
    mem->on_grow = wasm_memory_on_grow;
    o = JS_NewObjectClass(ctx, wasm_memory_class);
    if (JS_IsException(o)) {
        wasm_memory_unref(mem);
        return 0;
    }
    JS_SetOpaque(o, w);
    w->val = o;
    W.nmemories++;
    return w;
}
static void wasm_buffer_free(JSRuntime *rt, void *opaque,
                             void *ptr)
{
    (void)rt;
    (void)ptr;
    wasm_memory_unref((WasmMemory *)opaque);
}
static JSValue wasm_memory_buffer_get(JSContext *ctx,
                                      JSValueConst this_val)
{
    struct wasm_memory_wrap *w =
        (struct wasm_memory_wrap *)JS_GetOpaque(
            this_val, wasm_memory_class);
    if (!w)
        return JS_ThrowTypeError(ctx, "not a Memory");
    if (JS_IsUndefined(w->buffer)) {
        wasm_memory_ref(w->mem);
        w->buffer = JS_NewArrayBuffer(
            ctx, w->mem->data,
            (size_t)w->mem->pages * 65536u, wasm_buffer_free,
            w->mem, w->mem->shared);
        if (JS_IsException(w->buffer)) {
            wasm_memory_unref(w->mem);
            w->buffer = JS_UNDEFINED;
            return JS_EXCEPTION;
        }
        if (w->mem->shared) {
            /* COOPCOEP-S1: point the shared buffer at
               our SharedArrayBuffer.prototype so
               instanceof holds (the native SAB proto
               is no longer adopted; see worker.c). */
            JSValue glob = JS_GetGlobalObject(ctx);
            JSValue ctor = JS_GetPropertyStr(
                ctx, glob, "SharedArrayBuffer");
            if (JS_IsObject(ctor)) {
                JSValue proto = JS_GetPropertyStr(
                    ctx, ctor, "prototype");
                if (JS_IsObject(proto))
                    JS_SetPrototype(ctx, w->buffer,
                                    proto);
                JS_FreeValue(ctx, proto);
            }
            JS_FreeValue(ctx, ctor);
            JS_FreeValue(ctx, glob);
        }
    }
    return JS_DupValue(ctx, w->buffer);
}
static JSValue wasm_memory_grow_js(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    struct wasm_memory_wrap *w =
        (struct wasm_memory_wrap *)JS_GetOpaque(
            this_val, wasm_memory_class);
    uint32_t delta;
    int64_t old;
    if (!w)
        return JS_ThrowTypeError(ctx, "not a Memory");
    if (argc < 1 || JS_ToUint32(ctx, &delta, argv[0]))
        return JS_EXCEPTION;
    old = wasm_memory_grow(w->mem, delta,
                           WASM_GUEST_MAX_PAGES);
    if (old < 0)
        return JS_ThrowRangeError(
            ctx, "failed to grow memory");
    return JS_NewInt32(ctx, (int32_t)old);
}
static int wasm_get_u32_prop(JSContext *ctx, JSValueConst o,
                             const char *name, uint32_t *out,
                             int *present)
{
    JSValue v = JS_GetPropertyStr(ctx, o, name);
    *present = !JS_IsUndefined(v);
    if (!*present) {
        JS_FreeValue(ctx, v);
        return 0;
    }
    if (JS_ToUint32(ctx, out, v)) {
        JS_FreeValue(ctx, v);
        return -1;
    }
    JS_FreeValue(ctx, v);
    return 0;
}
static JSValue wasm_memory_ctor(JSContext *ctx,
                                JSValueConst this_val, int argc,
                                JSValueConst *argv)
{
    uint32_t initial = 0, maximum = 0;
    int has_max = 0, present;
    JSValue shared;
    WasmError err;
    WasmMemory *mem;
    struct wasm_memory_wrap *w;
    (void)this_val;
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(
            ctx, "Memory descriptor required");
    if (wasm_get_u32_prop(ctx, argv[0], "initial", &initial,
                          &present) ||
        !present)
        return JS_ThrowTypeError(
            ctx, "Memory initial required");
    if (wasm_get_u32_prop(ctx, argv[0], "maximum", &maximum,
                          &has_max))
        return JS_EXCEPTION;
    shared = JS_GetPropertyStr(ctx, argv[0], "shared");
    {
        int is_shared = JS_ToBool(ctx, shared);
        JS_FreeValue(ctx, shared);
        /* COOPCOEP-S1: shared memory needs isolation */
        if (is_shared && !coop_isolated())
            return JS_ThrowTypeError(
                ctx,
                "shared memory requires "
                "cross-origin isolation");
        if (is_shared && !has_max)
            return JS_ThrowTypeError(
                ctx, "shared memory must have a maximum");
        if (initial > WASM_GUEST_MAX_PAGES ||
            (has_max && maximum > WASM_GUEST_MAX_PAGES &&
             is_shared))
            return JS_ThrowRangeError(
                ctx, "memory size exceeds limit");
        err.kind = 0;
        err.msg[0] = 0;
        mem = wasm_memory_new(initial, maximum, has_max,
                              is_shared, &err);
        if (!mem)
            return wasm_throw_err(ctx, &err);
        w = wasm_wrap_memory(ctx, mem);
        wasm_memory_unref(mem);
        if (!w)
            return JS_ThrowOutOfMemory(ctx);
        return JS_DupValue(ctx, w->val);
    }
}

/* ---------- Table ---------- */
static struct wasm_table_wrap *wasm_wrap_table(JSContext *ctx,
                                               WasmTable *tab)
{
    int i;
    struct wasm_table_wrap *w;
    JSValue o;
    for (i = 0; i < W.ntables; i++)
        if (W.tables[i].tab == tab)
            return &W.tables[i];
    if (W.ntables >= MAX_TABLES)
        return 0;
    w = &W.tables[W.ntables];
    w->tab = tab;
    wasm_table_ref(tab);
    o = JS_NewObjectClass(ctx, wasm_table_class);
    if (JS_IsException(o)) {
        wasm_table_unref(tab);
        return 0;
    }
    JS_SetOpaque(o, w);
    w->val = o;
    W.ntables++;
    return w;
}
static JSValue wasm_table_length_get(JSContext *ctx,
                                     JSValueConst this_val)
{
    struct wasm_table_wrap *w =
        (struct wasm_table_wrap *)JS_GetOpaque(
            this_val, wasm_table_class);
    if (!w)
        return JS_ThrowTypeError(ctx, "not a Table");
    return JS_NewUint32(ctx, w->tab->size);
}
static JSValue wasm_table_get_js(JSContext *ctx,
                                 JSValueConst this_val, int argc,
                                 JSValueConst *argv)
{
    struct wasm_table_wrap *w =
        (struct wasm_table_wrap *)JS_GetOpaque(
            this_val, wasm_table_class);
    uint32_t idx;
    WasmVal v;
    if (!w)
        return JS_ThrowTypeError(ctx, "not a Table");
    if (argc < 1 || JS_ToUint32(ctx, &idx, argv[0]))
        return JS_EXCEPTION;
    if (idx >= w->tab->size)
        return JS_ThrowRangeError(
            ctx, "table index out of bounds");
    v.type = w->tab->elem_type;
    v.v = w->tab->elems[idx];
    return wasm_val_to_js(ctx, &v);
}
static JSValue wasm_table_set_js(JSContext *ctx,
                                 JSValueConst this_val, int argc,
                                 JSValueConst *argv)
{
    struct wasm_table_wrap *w =
        (struct wasm_table_wrap *)JS_GetOpaque(
            this_val, wasm_table_class);
    uint32_t idx;
    uint64_t val;
    if (!w)
        return JS_ThrowTypeError(ctx, "not a Table");
    if (argc < 1 || JS_ToUint32(ctx, &idx, argv[0]))
        return JS_EXCEPTION;
    if (idx >= w->tab->size)
        return JS_ThrowRangeError(
            ctx, "table index out of bounds");
    if (wasm_val_from_js(ctx, w->tab->elem_type,
                         argc > 1 ? argv[1] : JS_NULL, &val))
        return JS_EXCEPTION;
    if (w->tab->elem_type == WT_FUNCREF) {
        if (w->tab->elems[idx])
            wasm_funcinst_unref(
                (WasmFuncInst *)(uintptr_t)w->tab->elems[idx]);
        if (val)
            wasm_funcinst_ref(
                (WasmFuncInst *)(uintptr_t)val);
    }
    if (w->tab->elem_type == WT_EXNREF) {
        if (w->tab->elems[idx])
            wasm_exn_unref(
                (WasmExn *)(uintptr_t)w->tab->elems[idx]);
        if (val)
            wasm_exn_ref((WasmExn *)(uintptr_t)val);
    }
    w->tab->elems[idx] = val;
    return JS_UNDEFINED;
}
static JSValue wasm_table_grow_js(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc, JSValueConst *argv)
{
    struct wasm_table_wrap *w =
        (struct wasm_table_wrap *)JS_GetOpaque(
            this_val, wasm_table_class);
    uint32_t delta, old_size;
    uint64_t init = 0;
    int64_t old;
    if (!w)
        return JS_ThrowTypeError(ctx, "not a Table");
    if (argc < 1 || JS_ToUint32(ctx, &delta, argv[0]))
        return JS_EXCEPTION;
    if (argc > 1 &&
        wasm_val_from_js(ctx, w->tab->elem_type, argv[1],
                         &init))
        return JS_EXCEPTION;
    old_size = w->tab->size;
    old = wasm_table_grow(w->tab, delta, init);
    if (old < 0)
        return JS_ThrowRangeError(ctx, "failed to grow table");
    if (w->tab->elem_type == WT_FUNCREF && init) {
        uint32_t j;
        for (j = old_size; j < w->tab->size; j++)
            wasm_funcinst_ref(
                (WasmFuncInst *)(uintptr_t)init);
    }
    return JS_NewInt32(ctx, (int32_t)old);
}
static JSValue wasm_table_ctor(JSContext *ctx,
                               JSValueConst this_val, int argc,
                               JSValueConst *argv)
{
    uint32_t initial = 0, maximum = 0;
    int has_max = 0, present;
    JSValue el;
    const char *els;
    uint8_t etype;
    WasmError err;
    WasmTable *tab;
    struct wasm_table_wrap *w;
    (void)this_val;
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(ctx, "Table descriptor required");
    el = JS_GetPropertyStr(ctx, argv[0], "element");
    els = JS_ToCString(ctx, el);
    JS_FreeValue(ctx, el);
    if (!els)
        return JS_EXCEPTION;
    if (!strcmp(els, "funcref"))
        etype = WT_FUNCREF;
    else if (!strcmp(els, "externref"))
        etype = WT_EXTERNREF;
    else if (!strcmp(els, "anyref"))
        etype = WT_ANYREF;
    else if (!strcmp(els, "eqref"))
        etype = WT_EQREF;
    else if (!strcmp(els, "i31ref"))
        etype = WT_I31REF;
    else if (!strcmp(els, "arrayref"))
        etype = WT_ARRAYREF;
    else if (!strcmp(els, "structref"))
        etype = WT_STRUCTREF;
    else {
        JS_FreeCString(ctx, els);
        return JS_ThrowTypeError(ctx, "invalid element type");
    }
    JS_FreeCString(ctx, els);
    if (wasm_get_u32_prop(ctx, argv[0], "initial", &initial,
                          &present) ||
        !present)
        return JS_ThrowTypeError(ctx, "Table initial required");
    if (wasm_get_u32_prop(ctx, argv[0], "maximum", &maximum,
                          &has_max))
        return JS_EXCEPTION;
    err.kind = 0;
    err.msg[0] = 0;
    tab = wasm_table_new(etype, initial, maximum, has_max,
                         &err);
    if (!tab)
        return wasm_throw_err(ctx, &err);
    w = wasm_wrap_table(ctx, tab);
    wasm_table_unref(tab);
    if (!w)
        return JS_ThrowOutOfMemory(ctx);
    if (argc > 1 && !JS_IsUndefined(argv[1])) {
        uint64_t init;
        uint32_t j;
        if (wasm_val_from_js(ctx, etype, argv[1], &init))
            return JS_EXCEPTION;
        for (j = 0; j < tab->size; j++) {
            tab->elems[j] = init;
            if (etype == WT_FUNCREF && init)
                wasm_funcinst_ref(
                    (WasmFuncInst *)(uintptr_t)init);
        }
    }
    return JS_DupValue(ctx, w->val);
}

/* ---------- Global ---------- */
static struct wasm_global_wrap *wasm_wrap_global(
    JSContext *ctx, WasmGlobal *g)
{
    int i;
    struct wasm_global_wrap *w;
    JSValue o;
    for (i = 0; i < W.nglobals; i++)
        if (W.globals[i].glob == g)
            return &W.globals[i];
    if (W.nglobals >= MAX_GLOBALS)
        return 0;
    w = &W.globals[W.nglobals];
    w->glob = g;
    wasm_global_ref(g);
    o = JS_NewObjectClass(ctx, wasm_global_class);
    if (JS_IsException(o)) {
        wasm_global_unref(g);
        return 0;
    }
    JS_SetOpaque(o, w);
    w->val = o;
    W.nglobals++;
    return w;
}
static JSValue wasm_global_value_get(JSContext *ctx,
                                     JSValueConst this_val)
{
    struct wasm_global_wrap *w =
        (struct wasm_global_wrap *)JS_GetOpaque(
            this_val, wasm_global_class);
    WasmVal v;
    if (!w)
        return JS_ThrowTypeError(ctx, "not a Global");
    if (w->glob->type == WT_V128 ||
        w->glob->type == WT_EXNREF)
        return JS_ThrowTypeError(
            ctx, "global value type cannot cross the "
                 "JS boundary");
    v.type = w->glob->type;
    v.v = w->glob->v;
    v.vhi = w->glob->vhi;
    return wasm_val_to_js(ctx, &v);
}
static JSValue wasm_global_value_set(JSContext *ctx,
                                     JSValueConst this_val,
                                     JSValueConst val)
{
    struct wasm_global_wrap *w =
        (struct wasm_global_wrap *)JS_GetOpaque(
            this_val, wasm_global_class);
    uint64_t v;
    if (!w)
        return JS_ThrowTypeError(ctx, "not a Global");
    if (w->glob->type == WT_V128 ||
        w->glob->type == WT_EXNREF)
        return JS_ThrowTypeError(
            ctx, "global value type cannot cross the "
                 "JS boundary");
    if (!w->glob->mut)
        return JS_ThrowTypeError(ctx, "global is immutable");
    if (wasm_val_from_js(ctx, w->glob->type, val, &v))
        return JS_EXCEPTION;
    if (w->glob->type == WT_FUNCREF) {
        if (w->glob->v)
            wasm_funcinst_unref(
                (WasmFuncInst *)(uintptr_t)w->glob->v);
        if (v)
            wasm_funcinst_ref((WasmFuncInst *)(uintptr_t)v);
    }
    if (w->glob->type == WT_EXNREF) {
        if (w->glob->v)
            wasm_exn_unref((WasmExn *)(uintptr_t)w->glob->v);
        if (v)
            wasm_exn_ref((WasmExn *)(uintptr_t)v);
    }
    w->glob->v = v;
    return JS_UNDEFINED;
}
static JSValue wasm_global_ctor(JSContext *ctx,
                                JSValueConst this_val, int argc,
                                JSValueConst *argv)
{
    JSValue tv, mv;
    const char *ts;
    uint8_t type;
    int mut = 0;
    uint64_t init = 0;
    WasmGlobal *g;
    struct wasm_global_wrap *w;
    (void)this_val;
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(
            ctx, "Global descriptor required");
    tv = JS_GetPropertyStr(ctx, argv[0], "value");
    ts = JS_ToCString(ctx, tv);
    JS_FreeValue(ctx, tv);
    if (!ts)
        return JS_EXCEPTION;
    if (!strcmp(ts, "i32")) type = WT_I32;
    else if (!strcmp(ts, "i64")) type = WT_I64;
    else if (!strcmp(ts, "f32")) type = WT_F32;
    else if (!strcmp(ts, "f64")) type = WT_F64;
    else if (!strcmp(ts, "funcref")) type = WT_FUNCREF;
    else if (!strcmp(ts, "externref")) type = WT_EXTERNREF;
    else if (!strcmp(ts, "exnref")) type = WT_EXNREF;
    else if (!strcmp(ts, "anyref")) type = WT_ANYREF;
    else if (!strcmp(ts, "eqref")) type = WT_EQREF;
    else if (!strcmp(ts, "i31ref")) type = WT_I31REF;
    else if (!strcmp(ts, "arrayref")) type = WT_ARRAYREF;
    else if (!strcmp(ts, "structref")) type = WT_STRUCTREF;
    else if (!strcmp(ts, "v128")) {
        JS_FreeCString(ctx, ts);
        return JS_ThrowTypeError(
            ctx, "a global of type 'v128' cannot be "
                 "created in JavaScript");
    }
    else {
        JS_FreeCString(ctx, ts);
        return JS_ThrowTypeError(ctx, "invalid global type");
    }
    JS_FreeCString(ctx, ts);
    mv = JS_GetPropertyStr(ctx, argv[0], "mutable");
    mut = JS_ToBool(ctx, mv);
    JS_FreeValue(ctx, mv);
    if (argc > 1 && !JS_IsUndefined(argv[1])) {
        if (wasm_val_from_js(ctx, type, argv[1], &init))
            return JS_EXCEPTION;
    } else if (type == WT_I64) {
        init = 0;
    }
    g = wasm_global_new(type, mut, init);
    if (!g)
        return JS_ThrowOutOfMemory(ctx);
    if (type == WT_FUNCREF && init)
        wasm_funcinst_ref((WasmFuncInst *)(uintptr_t)init);
    w = wasm_wrap_global(ctx, g);
    wasm_global_unref(g);
    if (!w)
        return JS_ThrowOutOfMemory(ctx);
    return JS_DupValue(ctx, w->val);
}


/* ---------- Tag / Exception ---------- */
static int wasm_type_from_name(const char *ts, uint8_t *out)
{
    if (!strcmp(ts, "i32")) *out = WT_I32;
    else if (!strcmp(ts, "i64")) *out = WT_I64;
    else if (!strcmp(ts, "f32")) *out = WT_F32;
    else if (!strcmp(ts, "f64")) *out = WT_F64;
    else if (!strcmp(ts, "v128")) *out = WT_V128;
    else if (!strcmp(ts, "funcref")) *out = WT_FUNCREF;
    else if (!strcmp(ts, "externref")) *out = WT_EXTERNREF;
    else if (!strcmp(ts, "exnref")) *out = WT_EXNREF;
    else if (!strcmp(ts, "anyref")) *out = WT_ANYREF;
    else if (!strcmp(ts, "eqref")) *out = WT_EQREF;
    else if (!strcmp(ts, "i31ref")) *out = WT_I31REF;
    else if (!strcmp(ts, "arrayref")) *out = WT_ARRAYREF;
    else if (!strcmp(ts, "structref")) *out = WT_STRUCTREF;
    else return -1;
    return 0;
}
static JSValue wasm_tag_ctor(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv)
{
    JSValue params, len_v;
    uint32_t n, i;
    uint8_t types[32];
    WasmFuncType sig;
    WasmTag *tag;
    struct wasm_tag_wrap *w;
    (void)this_val;
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(
            ctx, "Tag descriptor required");
    params = JS_GetPropertyStr(ctx, argv[0], "parameters");
    if (!JS_IsArray(ctx, params)) {
        JS_FreeValue(ctx, params);
        return JS_ThrowTypeError(
            ctx, "Tag descriptor must have 'parameters'");
    }
    len_v = JS_GetPropertyStr(ctx, params, "length");
    if (JS_ToUint32(ctx, &n, len_v) || n > 32) {
        JS_FreeValue(ctx, len_v);
        JS_FreeValue(ctx, params);
        return JS_ThrowTypeError(ctx, "invalid parameters");
    }
    JS_FreeValue(ctx, len_v);
    for (i = 0; i < n; i++) {
        JSValue el = JS_GetPropertyUint32(ctx, params, i);
        const char *ts = JS_ToCString(ctx, el);
        int bad = !ts || wasm_type_from_name(ts, &types[i]);
        if (ts)
            JS_FreeCString(ctx, ts);
        JS_FreeValue(ctx, el);
        if (bad) {
            JS_FreeValue(ctx, params);
            return JS_ThrowTypeError(
                ctx, "invalid parameter type");
        }
    }
    JS_FreeValue(ctx, params);
    (void)sig;
    tag = wasm_tag_new(types, (int)n);
    if (!tag)
        return JS_ThrowOutOfMemory(ctx);
    w = wasm_wrap_tag(ctx, tag);
    wasm_tag_unref(tag);
    if (!w)
        return JS_ThrowOutOfMemory(ctx);
    return JS_DupValue(ctx, w->val);
}
static JSValue wasm_exn_ctor(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv)
{
    struct wasm_tag_wrap *tw;
    struct wasm_exn_wrap *w;
    WasmExn *exn;
    WSlot args[32];
    int i, n;
    (void)this_val;
    if (argc < 1 ||
        !(tw = (struct wasm_tag_wrap *)JS_GetOpaque(
              argv[0], wasm_tag_class)))
        return JS_ThrowTypeError(ctx, "expected a Tag");
    n = tw->tag->sig.nparams;
    if (argc < 2 || !JS_IsArray(ctx, argv[1])) {
        if (n)
            return JS_ThrowTypeError(
                ctx, "Exception payload array required");
    } else {
        JSValue len_v =
            JS_GetPropertyStr(ctx, argv[1], "length");
        uint32_t len = 0;
        int bad = JS_ToUint32(ctx, &len, len_v);
        JS_FreeValue(ctx, len_v);
        if (bad || (int)len != n)
            return JS_ThrowTypeError(
                ctx, "Exception payload length mismatch");
        for (i = 0; i < n; i++) {
            JSValue el = JS_GetPropertyUint32(ctx, argv[1], i);
            uint64_t v = 0;
            int rc = wasm_val_from_js(
                ctx, tw->tag->sig.params[i], el, &v);
            JS_FreeValue(ctx, el);
            if (rc)
                return JS_EXCEPTION;
            args[i].lo = v;
            args[i].hi = 0;
        }
    }
    exn = wasm_exn_new(tw->tag, args);
    if (!exn)
        return JS_ThrowOutOfMemory(ctx);
    w = wasm_wrap_exn(ctx, exn);
    wasm_exn_unref(exn);
    if (!w)
        return JS_ThrowOutOfMemory(ctx);
    return JS_DupValue(ctx, w->val);
}
static JSValue wasm_exn_is_js(JSContext *ctx,
                              JSValueConst this_val, int argc,
                              JSValueConst *argv)
{
    struct wasm_exn_wrap *w =
        (struct wasm_exn_wrap *)JS_GetOpaque(this_val,
                                             wasm_exn_class);
    struct wasm_tag_wrap *tw;
    if (!w)
        return JS_ThrowTypeError(ctx, "not an Exception");
    if (argc < 1 ||
        !(tw = (struct wasm_tag_wrap *)JS_GetOpaque(
              argv[0], wasm_tag_class)))
        return JS_ThrowTypeError(ctx, "expected a Tag");
    return w->exn->tag == tw->tag ? JS_TRUE : JS_FALSE;
}
static JSValue wasm_exn_get_arg_js(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    struct wasm_exn_wrap *w =
        (struct wasm_exn_wrap *)JS_GetOpaque(this_val,
                                             wasm_exn_class);
    struct wasm_tag_wrap *tw;
    uint32_t idx;
    WasmVal v;
    if (!w)
        return JS_ThrowTypeError(ctx, "not an Exception");
    if (argc < 1 ||
        !(tw = (struct wasm_tag_wrap *)JS_GetOpaque(
              argv[0], wasm_tag_class)))
        return JS_ThrowTypeError(ctx, "expected a Tag");
    if (w->exn->tag != tw->tag)
        return JS_ThrowTypeError(
            ctx, "exception tag does not match");
    if (argc < 2 || JS_ToUint32(ctx, &idx, argv[1]))
        return JS_EXCEPTION;
    if ((int)idx >= w->exn->nargs)
        return JS_ThrowRangeError(
            ctx, "exception argument index out of bounds");
    v.type = tw->tag->sig.params[idx];
    v.v = w->exn->args[idx].lo;
    v.vhi = w->exn->args[idx].hi;
    return wasm_val_to_js(ctx, &v);
}

/* ---------- Instance ---------- */
static JSValue wasm_build_exports(JSContext *ctx,
                                  WasmInstance *inst)
{
    JSValue o = JS_NewObject(ctx);
    int i;
    for (i = 0; i < inst->mod->nexports; i++) {
        WasmExport *ex = &inst->mod->exports[i];
        JSValue v = JS_UNDEFINED;
        if (ex->kind == 0)
            v = wasm_wrap_func(ctx, inst->funcs[ex->index]);
        else if (ex->kind == 1) {
            struct wasm_table_wrap *w =
                wasm_wrap_table(ctx, inst->tables[ex->index]);
            v = w ? JS_DupValue(ctx, w->val)
                  : JS_ThrowOutOfMemory(ctx);
        } else if (ex->kind == 2) {
            struct wasm_memory_wrap *w =
                wasm_wrap_memory(ctx, inst->mems[ex->index]);
            v = w ? JS_DupValue(ctx, w->val)
                  : JS_ThrowOutOfMemory(ctx);
        } else if (ex->kind == 4) {
            struct wasm_tag_wrap *w =
                wasm_wrap_tag(ctx, inst->tags[ex->index]);
            v = w ? JS_DupValue(ctx, w->val)
                  : JS_ThrowOutOfMemory(ctx);
        } else {
            struct wasm_global_wrap *w =
                wasm_wrap_global(ctx, inst->globals[ex->index]);
            v = w ? JS_DupValue(ctx, w->val)
                  : JS_ThrowOutOfMemory(ctx);
        }
        if (JS_IsException(v)) {
            JS_FreeValue(ctx, o);
            return v;
        }
        JS_SetPropertyStr(ctx, o, ex->name, v);
    }
    /* exports object is frozen in the spec */
    {
        JSValue glob = JS_GetGlobalObject(ctx);
        JSValue obj = JS_GetPropertyStr(ctx, glob, "Object");
        JSValue freeze = JS_GetPropertyStr(ctx, obj, "freeze");
        JSValue r = JS_Call(ctx, freeze, obj, 1, &o);
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, freeze);
        JS_FreeValue(ctx, obj);
        JS_FreeValue(ctx, glob);
    }
    return o;
}

static JSValue wasm_instantiate_js(JSContext *ctx,
                                   WasmModule *mod,
                                   JSValueConst import_obj)
{
    WasmImportVal *vals;
    WasmError err;
    WasmInstance *inst;
    struct wasm_instance_wrap *w;
    JSValue o;
    int i;
    vals = (WasmImportVal *)calloc(
        mod->nimports ? mod->nimports : 1, sizeof *vals);
    if (!vals)
        return JS_ThrowOutOfMemory(ctx);
    for (i = 0; i < mod->nimports; i++) {
        WasmImport *im = &mod->imports[i];
        JSValue mod_obj, v;
        vals[i].kind = im->kind;
        if (!JS_IsObject(import_obj)) {
            free(vals);
            return wasm_throw(ctx, W.link_error_proto,
                              "LinkError",
                              "import object required");
        }
        mod_obj = JS_GetPropertyStr(ctx, import_obj,
                                    im->module);
        if (JS_IsException(mod_obj)) {
            free(vals);
            return JS_EXCEPTION;
        }
        v = JS_GetPropertyStr(ctx, mod_obj, im->name);
        JS_FreeValue(ctx, mod_obj);
        if (JS_IsException(v)) {
            free(vals);
            return JS_EXCEPTION;
        }
        if (JS_IsUndefined(v)) {
            JS_FreeValue(ctx, v);
            free(vals);
            return wasm_throw(ctx, W.link_error_proto,
                              "LinkError", "missing import");
        }
        if (im->kind == 0) {
            struct wasm_func_wrap *fw =
                (struct wasm_func_wrap *)JS_GetOpaque(
                    v, wasm_func_class);
            if (fw) {
                vals[i].func = fw->f;
            } else if (JS_IsFunction(ctx, v)) {
                struct wasm_host_ctx *hc =
                    (struct wasm_host_ctx *)calloc(1, sizeof *hc);
                WasmFuncInst *f;
                if (!hc || W.nhostfns >= MAX_HOSTFN) {
                    free(hc);
                    JS_FreeValue(ctx, v);
                    free(vals);
                    return JS_ThrowOutOfMemory(ctx);
                }
                hc->ctx = ctx;
                hc->fn = JS_DupValue(ctx, v);
                f = wasm_host_func_new(
                    &mod->types[im->type_idx], wasm_host_call,
                    hc, W.nhostfns);
                if (!f) {
                    JS_FreeValue(ctx, hc->fn);
                    free(hc);
                    JS_FreeValue(ctx, v);
                    free(vals);
                    return JS_ThrowOutOfMemory(ctx);
                }
                W.hostfns[W.nhostfns++] = hc;
                vals[i].func = f;
                /* host funcinst ref owned by instance after
                 * instantiate; drop ours then */
                vals[i].kind = 0;
                /* mark for post-unref via func ref count:
                 * instantiate refs it, we unref after */
            } else {
                JS_FreeValue(ctx, v);
                free(vals);
                return wasm_throw(ctx, W.link_error_proto,
                                  "LinkError",
                                  "import is not a function");
            }
        } else if (im->kind == 1) {
            struct wasm_table_wrap *tw =
                (struct wasm_table_wrap *)JS_GetOpaque(
                    v, wasm_table_class);
            if (!tw) {
                JS_FreeValue(ctx, v);
                free(vals);
                return wasm_throw(ctx, W.link_error_proto,
                                  "LinkError",
                                  "import is not a Table");
            }
            vals[i].table = tw->tab;
        } else if (im->kind == 2) {
            struct wasm_memory_wrap *mw =
                (struct wasm_memory_wrap *)JS_GetOpaque(
                    v, wasm_memory_class);
            if (!mw) {
                JS_FreeValue(ctx, v);
                free(vals);
                return wasm_throw(ctx, W.link_error_proto,
                                  "LinkError",
                                  "import is not a Memory");
            }
            vals[i].memory = mw->mem;
        } else if (im->kind == 4) {
            struct wasm_tag_wrap *tw =
                (struct wasm_tag_wrap *)JS_GetOpaque(
                    v, wasm_tag_class);
            if (!tw) {
                JS_FreeValue(ctx, v);
                free(vals);
                return wasm_throw(ctx, W.link_error_proto,
                                  "LinkError",
                                  "import is not a Tag");
            }
            vals[i].tag = tw->tag;
        } else {
            struct wasm_global_wrap *gw =
                (struct wasm_global_wrap *)JS_GetOpaque(
                    v, wasm_global_class);
            if (gw) {
                vals[i].global = gw->glob;
            } else if (!im->gmut &&
                       im->gtype != WT_FUNCREF &&
                       im->gtype != WT_EXTERNREF &&
                       im->gtype != WT_V128 &&
                       im->gtype != WT_EXNREF) {
                /* plain value for immutable numeric global */
                uint64_t init;
                WasmGlobal *g;
                if (wasm_val_from_js(ctx, im->gtype, v,
                                     &init)) {
                    JS_FreeValue(ctx, v);
                    free(vals);
                    return JS_EXCEPTION;
                }
                g = wasm_global_new(im->gtype, 0, init);
                if (!g) {
                    JS_FreeValue(ctx, v);
                    free(vals);
                    return JS_ThrowOutOfMemory(ctx);
                }
                vals[i].global = g;
                /* unref after instantiate (see func note);
                 * tracked by ref count drop below */
            } else {
                JS_FreeValue(ctx, v);
                free(vals);
                return wasm_throw(ctx, W.link_error_proto,
                                  "LinkError",
                                  "import is not a Global");
            }
        }
        JS_FreeValue(ctx, v);
    }
    err.kind = 0;
    err.msg[0] = 0;
    inst = wasm_instantiate(mod, vals, &err);
    /* drop creation refs for host funcs / plain globals:
     * instantiate took its own references */
    for (i = 0; i < mod->nimports; i++) {
        WasmImport *im = &mod->imports[i];
        if (im->kind == 0 && vals[i].func &&
            vals[i].func->is_host &&
            vals[i].func->host_fn == wasm_host_call)
            wasm_funcinst_unref(vals[i].func);
        if (im->kind == 3 && vals[i].global &&
            !wasm_wrap_global(ctx, vals[i].global))
            wasm_global_unref(vals[i].global);
    }
    free(vals);
    if (!inst)
        return wasm_throw_err(ctx, &err);
    inst->interrupt_cb = wasm_interrupt_cb;
    inst->interrupt_ctx = ctx;
    if (W.ninstances >= MAX_INSTANCES) {
        wasm_instance_unref(inst);
        return JS_ThrowOutOfMemory(ctx);
    }
    w = &W.instances[W.ninstances];
    w->inst = inst;
    o = JS_NewObjectClass(ctx, wasm_instance_class);
    if (JS_IsException(o)) {
        wasm_instance_unref(inst);
        return o;
    }
    JS_SetOpaque(o, w);
    w->val = o;
    w->exports = wasm_build_exports(ctx, inst);
    if (JS_IsException(w->exports)) {
        JSValue e = w->exports;
        w->exports = JS_UNDEFINED;
        W.ninstances++;
        return e;
    }
    W.ninstances++;
    return JS_DupValue(ctx, w->val);
}

static JSValue wasm_instance_ctor(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc, JSValueConst *argv)
{
    struct wasm_module_wrap *mw;
    (void)this_val;
    if (argc < 1 ||
        !(mw = (struct wasm_module_wrap *)JS_GetOpaque(
              argv[0], wasm_module_class)))
        return JS_ThrowTypeError(ctx, "expected a Module");
    return wasm_instantiate_js(
        ctx, mw->mod, argc > 1 ? argv[1] : JS_UNDEFINED);
}
static JSValue wasm_instance_exports_get(JSContext *ctx,
                                         JSValueConst this_val)
{
    struct wasm_instance_wrap *w =
        (struct wasm_instance_wrap *)JS_GetOpaque(
            this_val, wasm_instance_class);
    if (!w)
        return JS_ThrowTypeError(ctx, "not an Instance");
    return JS_DupValue(ctx, w->exports);
}

/* ---------- async API ---------- */
static JSValue wasm_promise_resolved(JSContext *ctx, JSValue v)
{
    JSValue fns[2];
    JSValue prom = JS_NewPromiseCapability(ctx, fns);
    JSValue r;
    if (JS_IsException(prom)) {
        JS_FreeValue(ctx, v);
        return prom;
    }
    if (JS_IsException(v)) {
        JSValue e = JS_GetException(ctx);
        r = JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
        JS_FreeValue(ctx, e);
    } else {
        r = JS_Call(ctx, fns[0], JS_UNDEFINED, 1, &v);
        JS_FreeValue(ctx, v);
    }
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, fns[0]);
    JS_FreeValue(ctx, fns[1]);
    return prom;
}
static JSValue wasm_compile_js(JSContext *ctx,
                               JSValueConst this_val, int argc,
                               JSValueConst *argv)
{
    JSValue m;
    (void)this_val;
    m = wasm_module_ctor(ctx, this_val, argc, argv);
    return wasm_promise_resolved(ctx, m);
}
static JSValue wasm_instantiate_async(JSContext *ctx,
                                      JSValueConst this_val,
                                      int argc,
                                      JSValueConst *argv)
{
    struct wasm_module_wrap *mw;
    (void)this_val;
    if (argc >= 1 &&
        (mw = (struct wasm_module_wrap *)JS_GetOpaque(
             argv[0], wasm_module_class))) {
        JSValue inst = wasm_instantiate_js(
            ctx, mw->mod, argc > 1 ? argv[1] : JS_UNDEFINED);
        return wasm_promise_resolved(ctx, inst);
    }
    /* bytes form: resolves {module, instance} */
    {
        JSValue m = wasm_module_ctor(ctx, this_val, argc, argv);
        JSValue inst, o;
        if (JS_IsException(m))
            return wasm_promise_resolved(ctx, m);
        mw = (struct wasm_module_wrap *)JS_GetOpaque(
            m, wasm_module_class);
        inst = wasm_instantiate_js(
            ctx, mw->mod, argc > 1 ? argv[1] : JS_UNDEFINED);
        if (JS_IsException(inst)) {
            JS_FreeValue(ctx, m);
            return wasm_promise_resolved(ctx, inst);
        }
        o = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, o, "module", m);
        JS_SetPropertyStr(ctx, o, "instance", inst);
        return wasm_promise_resolved(ctx, o);
    }
}
static JSValue wasm_validate_js(JSContext *ctx,
                                JSValueConst this_val, int argc,
                                JSValueConst *argv)
{
    const uint8_t *bytes;
    uint32_t len;
    WasmError err;
    WasmModule *m;
    (void)this_val;
    if (argc < 1 ||
        wasm_bytes_from_js(ctx, argv[0], &bytes, &len)) {
        JSValue e = JS_GetException(ctx);
        JS_FreeValue(ctx, e);
        return JS_FALSE;
    }
    err.kind = 0;
    err.msg[0] = 0;
    m = wasm_module_compile(bytes, len, WASM_GUEST_MAX_PAGES,
                            &err);
    if (!m)
        return JS_FALSE;
    wasm_module_unref(m);
    return JS_TRUE;
}

/* ---------- install / teardown ---------- */
static JSValue wasm_make_error_ctor(JSContext *ctx,
                                    const char *name,
                                    JSValue *proto_out)
{
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue err_ctor = JS_GetPropertyStr(ctx, glob, "Error");
    JSValue err_proto =
        JS_GetPropertyStr(ctx, err_ctor, "prototype");
    JSValue proto = JS_NewObjectProto(ctx, err_proto);
    JSValue ctor;
    JS_FreeValue(ctx, err_proto);
    JS_FreeValue(ctx, err_ctor);
    JS_FreeValue(ctx, glob);
    JS_SetPropertyStr(ctx, proto, "name",
                      JS_NewString(ctx, name));
    ctor = JS_NewCFunction2(ctx, wasm_module_ctor, name, 1,
                            JS_CFUNC_constructor, 0);
    /* error constructors are not really constructible in
     * this subset beyond instanceof checks; replace the
     * function body via a JS shim at install time */
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, proto));
    *proto_out = proto;
    return ctor;
}

void wasm_install_classes(JSContext *ctx, JSRuntime *rt)
{
    JSClassDef def;
    JSValue proto, glob, wa, ctor;
    static const JSCFunctionListEntry memory_funcs[] = {
        JS_CFUNC_DEF("grow", 1, wasm_memory_grow_js),
        JS_CGETSET_DEF("buffer", wasm_memory_buffer_get, 0),
    };
    static const JSCFunctionListEntry table_funcs[] = {
        JS_CFUNC_DEF("get", 1, wasm_table_get_js),
        JS_CFUNC_DEF("set", 2, wasm_table_set_js),
        JS_CFUNC_DEF("grow", 1, wasm_table_grow_js),
        JS_CGETSET_DEF("length", wasm_table_length_get, 0),
    };
    static const JSCFunctionListEntry global_funcs[] = {
        JS_CGETSET_DEF("value", wasm_global_value_get,
                       wasm_global_value_set),
    };
    static const JSCFunctionListEntry instance_funcs[] = {
        JS_CGETSET_DEF("exports", wasm_instance_exports_get, 0),
    };
    static const JSCFunctionListEntry exn_funcs[] = {
        JS_CFUNC_DEF("is", 1, wasm_exn_is_js),
        JS_CFUNC_DEF("getArg", 2, wasm_exn_get_arg_js),
    };
    memset(&W, 0, sizeof W);
    W.ctx = ctx;
    if (!wasm_module_class) {
        JS_NewClassID(&wasm_module_class);
        JS_NewClassID(&wasm_instance_class);
        JS_NewClassID(&wasm_memory_class);
        JS_NewClassID(&wasm_table_class);
        JS_NewClassID(&wasm_global_class);
        JS_NewClassID(&wasm_func_class);
        JS_NewClassID(&wasm_tag_class);
        JS_NewClassID(&wasm_exn_class);
    }
#define REG_CLASS(id, name, funcs, nfuncs, callfn)             \
    do {                                                       \
        memset(&def, 0, sizeof def);                           \
        def.class_name = name;                                 \
        def.call = callfn;                                     \
        JS_NewClass(rt, id, &def);                             \
        proto = JS_NewObject(ctx);                             \
        if (funcs)                                             \
            JS_SetPropertyFunctionList(ctx, proto, funcs,      \
                                       nfuncs);                \
        JS_SetClassProto(ctx, id, proto);                      \
    } while (0)
    REG_CLASS(wasm_module_class, "Module", 0, 0, 0);
    REG_CLASS(wasm_instance_class, "Instance", instance_funcs,
              1, 0);
    REG_CLASS(wasm_memory_class, "Memory", memory_funcs, 2, 0);
    REG_CLASS(wasm_table_class, "Table", table_funcs, 4, 0);
    REG_CLASS(wasm_global_class, "Global", global_funcs, 1, 0);
    REG_CLASS(wasm_func_class, "Function", 0, 0,
              wasm_func_call);
    REG_CLASS(wasm_tag_class, "Tag", 0, 0, 0);
    REG_CLASS(wasm_exn_class, "Exception", exn_funcs, 2, 0);
#undef REG_CLASS
    glob = JS_GetGlobalObject(ctx);
    wa = JS_NewObject(ctx);
    /* Module */
    ctor = JS_NewCFunction2(ctx, wasm_module_ctor, "Module", 1,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(
        ctx, ctor, "prototype",
        JS_GetClassProto(ctx, wasm_module_class));
    JS_SetPropertyStr(ctx, ctor, "exports",
                      JS_NewCFunction(ctx,
                                      wasm_module_exports,
                                      "exports", 1));
    JS_SetPropertyStr(ctx, ctor, "imports",
                      JS_NewCFunction(ctx,
                                      wasm_module_imports,
                                      "imports", 1));
    JS_SetPropertyStr(ctx, ctor, "customSections",
                      JS_NewCFunction(
                          ctx, wasm_module_custom_sections,
                          "customSections", 2));
    JS_SetPropertyStr(ctx, wa, "Module", ctor);
    /* Instance */
    ctor = JS_NewCFunction2(ctx, wasm_instance_ctor,
                            "Instance", 1,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(
        ctx, ctor, "prototype",
        JS_GetClassProto(ctx, wasm_instance_class));
    JS_SetPropertyStr(ctx, wa, "Instance", ctor);
    /* Memory / Table / Global */
    ctor = JS_NewCFunction2(ctx, wasm_memory_ctor, "Memory", 1,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(
        ctx, ctor, "prototype",
        JS_GetClassProto(ctx, wasm_memory_class));
    JS_SetPropertyStr(ctx, wa, "Memory", ctor);
    ctor = JS_NewCFunction2(ctx, wasm_table_ctor, "Table", 1,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(
        ctx, ctor, "prototype",
        JS_GetClassProto(ctx, wasm_table_class));
    JS_SetPropertyStr(ctx, wa, "Table", ctor);
    ctor = JS_NewCFunction2(ctx, wasm_global_ctor, "Global", 1,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(
        ctx, ctor, "prototype",
        JS_GetClassProto(ctx, wasm_global_class));
    JS_SetPropertyStr(ctx, wa, "Global", ctor);
    ctor = JS_NewCFunction2(ctx, wasm_tag_ctor, "Tag", 1,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_GetClassProto(ctx, wasm_tag_class));
    JS_SetPropertyStr(ctx, wa, "Tag", ctor);
    ctor = JS_NewCFunction2(ctx, wasm_exn_ctor, "Exception",
                            2, JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_GetClassProto(ctx, wasm_exn_class));
    JS_SetPropertyStr(ctx, wa, "Exception", ctor);
    /* errors */
    JS_SetPropertyStr(ctx, wa, "CompileError",
                      wasm_make_error_ctor(
                          ctx, "CompileError",
                          &W.compile_error_proto));
    JS_SetPropertyStr(ctx, wa, "LinkError",
                      wasm_make_error_ctor(
                          ctx, "LinkError",
                          &W.link_error_proto));
    JS_SetPropertyStr(ctx, wa, "RuntimeError",
                      wasm_make_error_ctor(
                          ctx, "RuntimeError",
                          &W.runtime_error_proto));
    /* async */
    JS_SetPropertyStr(ctx, wa, "compile",
                      JS_NewCFunction(ctx, wasm_compile_js,
                                      "compile", 1));
    JS_SetPropertyStr(ctx, wa, "instantiate",
                      JS_NewCFunction(ctx,
                                      wasm_instantiate_async,
                                      "instantiate", 1));
    JS_SetPropertyStr(ctx, wa, "validate",
                      JS_NewCFunction(ctx, wasm_validate_js,
                                      "validate", 1));
    JS_SetPropertyStr(ctx, glob, "WebAssembly", wa);
    /* streaming via arrayBuffer(); error constructors
     * constructible via JS shim */
    {
        static const char shim[] =
            "(function(){"
            "var WA=WebAssembly;"
            "WA.compileStreaming=function(s){"
            "return Promise.resolve(s).then(function(r){"
            "return r.arrayBuffer();}).then(function(b){"
            "return WA.compile(b);});};"
            "WA.instantiateStreaming=function(s,i){"
            "return Promise.resolve(s).then(function(r){"
            "return r.arrayBuffer();}).then(function(b){"
            "return WA.instantiate(b,i);});};"
            "['CompileError','LinkError','RuntimeError']"
            ".forEach(function(n){"
            "var proto=WA[n].prototype;"
            "var C=function(m){"
            "var e=new Error(m);"
            "Object.setPrototypeOf(e,proto);"
            "e.name=n;return e;};"
            "C.prototype=proto;"
            "Object.setPrototypeOf(C,Error);"
            "WA[n]=C;});"
            /* single-threaded agent: wait never blocks */
            "var waitFn=function(ta,i,v,t){"
            "if(!(ta instanceof Int32Array)&&"
            "!(typeof BigInt64Array!=='undefined'&&"
            "ta instanceof BigInt64Array))"
            "throw new TypeError('Atomics.wait requires "
            "an Int32Array or BigInt64Array');"
            "if(i<0||i>=ta.length)"
            "throw new RangeError('index out of bounds');"
            "var cur=ta[i];"
            "var same=(typeof cur==='bigint')"
            "?cur===BigInt(v):cur===(v|0);"
            "if(!same)return 'not-equal';"
            "if(t===undefined||t===Infinity)"
            "throw new TypeError('Atomics.wait would block "
            "the single-threaded agent');"
            /* RESIDUAL-S2: finite wait truly blocks */
            "var dl=Date.now()+Math.max(0,t);"
            "while(Date.now()<dl){"
            "var c2=ta[i];"
            "var s2=(typeof c2==='bigint')"
            "?c2===BigInt(v):c2===(v|0);"
            "if(!s2)return 'ok';}"
            "return 'timed-out';};"
            "if(typeof Atomics!=='undefined'){"
            "Atomics.wait=waitFn;"
            "Atomics.notify=function(){return 0;};"
            "}else{"
            "var chk=function(ta,i){"
            "if(!ArrayBuffer.isView(ta)||ta instanceof "
            "DataView||ta instanceof Float32Array||"
            "ta instanceof Float64Array)"
            "throw new TypeError('Atomics requires an "
            "integer typed array');"
            "if(i<0||i>=ta.length)"
            "throw new RangeError('index out of bounds');};"
            "var bin=function(f){return function(ta,i,v){"
            "chk(ta,i);var o=ta[i];ta[i]=f(o,v);return o;};};"
            "globalThis.Atomics={"
            "load:function(ta,i){chk(ta,i);return ta[i];},"
            "store:function(ta,i,v){chk(ta,i);ta[i]=v;"
            "return ta[i];},"
            "add:bin(function(o,v){return o+v;}),"
            "sub:bin(function(o,v){return o-v;}),"
            "and:bin(function(o,v){return o&v;}),"
            "or:bin(function(o,v){return o|v;}),"
            "xor:bin(function(o,v){return o^v;}),"
            "exchange:bin(function(o,v){return v;}),"
            "compareExchange:function(ta,i,e,r){chk(ta,i);"
            "var o=ta[i];"
            "var same=(typeof o==='bigint')"
            "?o===BigInt(e):o===(e|0);"
            "if(same)ta[i]=r;return o;},"
            "isLockFree:function(n){"
            "return n===1||n===2||n===4||n===8;},"
            "wait:waitFn,"
            "notify:function(){return 0;}};"
            "}"
            "if(typeof SharedArrayBuffer==='undefined'){"
            "globalThis.SharedArrayBuffer=function(n){"
            "return new ArrayBuffer(n);};"
            "}"
            "})()";
        JSValue r = JS_Eval(ctx, shim, sizeof(shim) - 1,
                            "<wasm>", JS_EVAL_TYPE_GLOBAL);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, glob);
}

void wasm_end_page(JSContext *ctx)
{
    int i;
    (void)ctx;
    for (i = 0; i < W.ninstances; i++)
        wasm_instance_teardown(W.instances[i].inst);
    for (i = 0; i < W.ninstances; i++)
        wasm_instance_unref(W.instances[i].inst);
    for (i = 0; i < W.nfuncs; i++)
        wasm_funcinst_unref(W.funcs[i].f);
    for (i = 0; i < W.nmemories; i++) {
        if (!JS_IsUndefined(W.memories[i].buffer))
            JS_FreeValue(ctx, W.memories[i].buffer);
        wasm_memory_unref(W.memories[i].mem);
    }
    for (i = 0; i < W.ntables; i++)
        wasm_table_unref(W.tables[i].tab);
    for (i = 0; i < W.nglobals; i++)
        wasm_global_unref(W.globals[i].glob);
    for (i = 0; i < W.nmodules; i++)
        wasm_module_unref(W.modules[i].mod);
    for (i = 0; i < W.nexns; i++)
        wasm_exn_unref(W.exns[i].exn);
    for (i = 0; i < W.ntags; i++)
        wasm_tag_unref(W.tags[i].tag);
    for (i = 0; i < W.nhostfns; i++) {
        JS_FreeValue(ctx, W.hostfns[i]->fn);
        free(W.hostfns[i]);
    }
    for (i = 0; i < W.nexternrefs; i++)
        JS_FreeValue(ctx, W.externrefs[i]);
    /* wrapper JSValues themselves are owned by the runtime
     * being freed; do not JS_FreeValue them here (the
     * webgl_end_page precedent frees only its table val,
     * ours are reachable from JS heap) */
    memset(&W, 0, sizeof W);
}
