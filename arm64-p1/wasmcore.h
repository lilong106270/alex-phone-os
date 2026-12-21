/* wasmcore.h — WASM-S1: WebAssembly interpreter core.
 *
 * Pure C, no JS-engine dependency: the guest JS API
 * binding lives in wasm.c (BUILD_UI float group), and
 * the host testsuite runner (state/wasm-s1/) includes
 * this header directly, so the code that runs the
 * official spec testsuite on the host is byte-for-byte
 * the code that ships in the guest.
 *
 * Scope (stated, anything outside is a compile error,
 * never a silent mis-execution):
 *  - MVP core: i32/i64/f32/f64, control flow, one
 *    memory, tables, globals, imports/exports, start;
 *  - plus the widely-deployed post-MVP pieces real
 *    compilers emit: sign-extension ops, saturating
 *    truncation, multi-value block types, bulk memory
 *    (memory.init/copy/fill, data.drop, table.init/
 *    copy/grow/size/fill, elem.drop) and reference
 *    types (funcref/externref, ref.null/func/is_null,
 *    typed select, multiple tables);
 *  - WASM-S2 adds: fixed-width SIMD (v128, full
 *    instruction set, scalar lane interpreter),
 *    threads/atomics (shared memory, atomic ops,
 *    wait/notify -- single-threaded agent: a matching
 *    wait with finite timeout returns "timed-out", an
 *    infinite wait traps, stated), tail calls
 *    (return_call/_indirect, trampolined) and
 *    exception handling (tags, try_table, throw,
 *    throw_ref, exnref);
 *  - WASM-GC-S1 adds: GC subset (struct/array types,
 *    struct/array ops, i31, ref.test/cast, br_on_cast,
 *    br_on_null/non_null, ref.as_non_null, extern
 *    internalize/externalize) and typed function
 *    references (call_ref/return_call_ref).  Concrete
 *    ref types fold to structref/arrayref/funcref by
 *    target kind (subtype identity of distinct type
 *    indices is not distinguished in validation, the
 *    same stated folding as typed function references
 *    before; runtime casts do check the concrete type
 *    and its declared supertype chain).  GC objects
 *    live in a never-freed arena (no collector, stated;
 *    allocation cap traps).
 *  - NOT supported (compile error): memory64/
 *    table64, relaxed SIMD, annotations, custom page
 *    sizes, stringref, multi-memory, etc.
 *
 * Execution model: each function body is validated
 * with the spec operand-stack algorithm while being
 * decoded into a flat instruction array with branch
 * targets pre-resolved to (pc, stack-height, arity),
 * then run by a switch interpreter over a per-instance
 * value stack (uint64 slots; floats ride as bit
 * patterns, funcref as a WasmFuncInst pointer,
 * externref as an opaque host handle).  No JIT: this
 * is an interpreter, and the measured speed is
 * reported as such.
 *
 * Resource caps (stated): module <= 8 MiB, memory
 * <= WASM_MAX_PAGES pages (65536 spec cap; the guest
 * binding lowers it), value stack 65536 slots per
 * instance, call depth bounded by that stack.  Grow
 * failures return -1 / throw per the JS API, as the
 * spec allows for resource limits.
 */
#ifndef WASMCORE_H
#define WASMCORE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

extern double ceil(double), floor(double), trunc(double);
extern double rint(double), fabs(double);

/* ---------- types & errors ---------- */
enum {
    WT_I32 = 0x7f, WT_I64 = 0x7e, WT_F32 = 0x7d,
    WT_F64 = 0x7c, WT_V128 = 0x7b,
    WT_FUNCREF = 0x70, WT_EXTERNREF = 0x6f,
    WT_EXNREF = 0x69,
    WT_ANYREF = 0x6e, WT_EQREF = 0x6d,
    WT_I31REF = 0x6c, WT_STRUCTREF = 0x6b,
    WT_ARRAYREF = 0x6a,
    WT_NULLREF = 0x71, WT_NULLEXTERNREF = 0x72,
    WT_NULLFUNCREF = 0x73, WT_NULLEXNREF = 0x74,
    WT_I8 = 0x78, WT_I16 = 0x77, /* packed storage only */
    WT_UNKNOWN = 0x00
};

enum {
    WASM_OK = 0,
    WASM_ERR_COMPILE = 1, /* malformed / invalid module */
    WASM_ERR_LINK = 2,    /* import mismatch / init trap */
    WASM_ERR_TRAP = 3,    /* runtime trap */
    WASM_ERR_RANGE = 4,   /* stack overflow / resource cap */
    WASM_ERR_NOMEM = 5,
    WASM_ERR_HOST = 6,    /* host callback raised (JS exc) */
    WASM_ERR_EXN = 7,     /* wasm exception in flight */
    WASM_ERR_TAIL = 8     /* internal: tail-call pending */
};

typedef struct {
    int kind;
    char msg[160];
} WasmError;

static void wasm_err_set(WasmError *e, int kind, const char *msg)
{
    if (!e)
        return;
    e->kind = kind;
    if (!msg)
        msg = "error";
    {
        size_t i = 0;
        while (msg[i] && i < sizeof(e->msg) - 1) {
            e->msg[i] = msg[i];
            i++;
        }
        e->msg[i] = 0;
    }
}

typedef struct {
    uint8_t type;
    uint64_t v;
    uint64_t vhi;                 /* v128 high half */
} WasmVal;

/* one operand-stack / local slot: 128 bits so a v128
 * occupies exactly one slot (branch heights and arities
 * stay in value units).  Scalars use lo, hi = 0. */
typedef struct {
    uint64_t lo, hi;
} WSlot;

typedef struct {
    uint8_t *params;   /* func: params; struct: fields;
                          array: params[0] = elem type */
    uint8_t *results;  /* func only */
    int nparams, nresults;
    int kind;          /* 0 func, 1 struct, 2 array */
    int super_idx;     /* declared supertype or -1 */
    uint8_t *field_mut;/* struct/array field mutability */
} WasmFuncType;

typedef struct WasmModule WasmModule;
typedef struct WasmInstance WasmInstance;
typedef struct WasmFuncInst WasmFuncInst;

/* Host (imported) function.  Return WASM_OK, or an
 * error kind with err filled.  WASM_ERR_HOST means the
 * host already has a pending exception (JS binding). */
typedef int (*WasmHostFn)(void *ctx, int id,
                          const WasmVal *args, int nargs,
                          WasmVal *rets, int nrets,
                          WasmError *err);

typedef struct WasmMemory {
    int ref;
    uint8_t *data;
    uint32_t pages;
    uint32_t max_pages;
    int has_max;
    int shared;                   /* threads: shared mem */
    uint32_t alloc_pages;         /* capacity behind data */
    void *host_data;              /* JS binding: buffer */
    void (*on_grow)(struct WasmMemory *m);
} WasmMemory;

typedef struct WasmTable {
    int ref;
    uint64_t *elems;              /* funcref ptr / extern hdl */
    uint8_t elem_type;
    uint32_t size;
    uint32_t max_size;
    int has_max;
} WasmTable;

typedef struct WasmGlobal {
    int ref;
    uint8_t type;
    int mut;
    uint64_t v;
    uint64_t vhi;                 /* v128 high half */
} WasmGlobal;

/* exception tag: identity + parameter types */
typedef struct WasmTag {
    int ref;
    WasmFuncType sig;             /* params only */
} WasmTag;

/* exception object (exnref payload) */
typedef struct WasmExn {
    int ref;
    WasmTag *tag;
    int nargs;
    WSlot *args;
} WasmExn;

struct WasmFuncInst {
    int ref;
    WasmInstance *inst;           /* defining instance */
    int funcidx;                  /* index in inst funcs */
    int is_host;
    const WasmFuncType *sig;
    WasmFuncType owned_sig;       /* host: owned copies */
    WasmHostFn host_fn;
    void *host_ctx;
    int host_id;
};

/* one import slot, filled by the embedder */
typedef struct {
    int kind;                     /* 0 func 1 table 2 mem 3 glob 4 tag */
    WasmFuncInst *func;
    WasmTable *table;
    WasmMemory *memory;
    WasmGlobal *global;
    WasmTag *tag;
} WasmImportVal;

/* ---------- decoded instruction ---------- */
typedef struct {
    uint16_t op;
    uint16_t aux;                 /* arity / sub-op / flags */
    int32_t a;                    /* index / target pc */
    int32_t b;                    /* height / second index */
    uint64_t imm;                 /* constant / offset */
    uint64_t immhi;               /* v128.const high / shuffle */
} WasmInstr;

/* internal opcodes: real opcode for most, plus: */
enum {
    WOP_END = 0x0b,
    WOP_ELSE_BR = 0x100,          /* else: branch to end */
    WOP_BR_TABLE = 0x101,
    WOP_FB = 0x105,               /* 0xFB GC prefix, aux = sub */
    WOP_FC = 0x102,               /* 0xFC prefix, aux = sub */
    WOP_FD = 0x103,               /* 0xFD SIMD, aux = sub */
    WOP_FE = 0x104,               /* 0xFE atomics, aux = sub */
    WOP_RETURN = 0x0f
};

typedef struct {
    int kind;                     /* 0..7 elem / 0..2 data */
    int table;                    /* elem: table idx */
    int32_t offset_expr;          /* index into const exprs, -1 */
    uint32_t *funcs;              /* elem func indices */
    uint64_t *expr_vals;          /* elem expr values (pre-init) */
    int *expr_kinds;              /* const expr kind */
    int *expr_ce;                 /* const expr index/item */
    int count;
    uint8_t elem_type;
    const uint8_t *data;          /* data segment bytes */
    uint32_t data_len;
    int memory;                   /* data: memory idx */
} WasmSegment;

typedef struct {
    int kind;
    char *module;
    char *name;
    int type_idx;                 /* func */
    uint8_t elem_type;            /* table */
    uint32_t min, max;
    int has_max;
    uint8_t gtype;                /* global */
    int gmut;
    int shared;                   /* memory import */
} WasmImport;

typedef struct {
    char *name;
    int kind;
    int index;
} WasmExport;

typedef struct {
    char *name;
    const uint8_t *data;
    uint32_t len;
} WasmCustom;

typedef struct {
    int type_idx;
    uint8_t *locals;              /* param+declared types */
    int nlocals;
    WasmInstr *code;
    int ncode;
    int max_stack;                /* operand slots needed */
    int32_t *br_pool;             /* br_table (pc,height) pairs */
    int br_pool_len;
} WasmFunc;

struct WasmModule {
    int ref;
    uint8_t *bytes;               /* owned copy */
    uint32_t len;
    WasmFuncType *types;
    int ntypes;
    WasmImport *imports;
    int nimports;
    int nimp_funcs, nimp_tables, nimp_mems, nimp_globals;
    int ntags, nimp_tags;
    int *def_tag_types;           /* defined tags: type idx */
    int ndef_tags;
    int *func_type_idx;           /* all funcs (imp+def) */
    int nfuncs;
    WasmFunc *funcs;              /* defined only */
    int ndef_funcs;
    /* tables / memories / globals: total counts and
     * defined descriptors (imports are in imports[]) */
    int ntables, nmems, nglobals;
    struct { uint8_t elem_type; uint32_t min, max; int has_max; }
        *def_tables;
    int ndef_tables;
    struct { uint32_t min, max; int has_max; int shared; }
        *def_mems;
    int ndef_mems;
    struct { uint8_t type; int mut; int init_expr; } *def_globals;
    int ndef_globals;
    WasmExport *exports;
    int nexports;
    int start_func;               /* -1 none */
    WasmSegment *elems;
    int nelems;
    WasmSegment *datas;
    int ndatas;
    int has_datacount;
    uint32_t datacount;
    /* const expressions (global/elem/data offsets) */
    struct {
        uint8_t type;
        int kind;             /* single-op kind, else 0 */
        uint64_t v;
        uint64_t vhi;
        int index;
        int nops;
        struct { uint8_t op; uint64_t v; uint64_t vhi;
                 int index; } ops[64];
    } *const_exprs;
    int nconst_exprs;
    uint8_t *declared_funcs;      /* nfuncs flags */
    WasmCustom *customs;
    int ncustoms;
    uint32_t max_pages;           /* embedder cap */
};

struct WasmInstance {
    int ref;
    WasmModule *mod;
    WasmFuncInst **funcs;         /* nfuncs */
    WasmTable **tables;
    WasmMemory **mems;
    WasmGlobal **globals;
    WasmTag **tags;
    uint8_t *elem_dropped;
    uint64_t **elem_vals;         /* evaluated once */
    uint8_t *data_dropped;
    WSlot *vstack;
    int vstack_cap;
    int sp_top;                   /* reserved slots */
    int depth;
    /* exception handler stack (all frames, save/restore
     * of htop per frame): pool_off/ncatch index the
     * defining function's br_pool catch entries
     * [kind, tagidx, pc, height, arity] x ncatch */
    struct { int pool_off; int ncatch; int try_pc;
             int end_pc; } *handlers;
    int htop, hcap;
    /* pending exception / tail call live in file-scope
     * globals below: they cross instance boundaries
     * during unwind, and no host code runs while either
     * is in flight */
    int (*interrupt_cb)(void *ctx);
    void *interrupt_ctx;
    uint64_t steps;
    struct WasmInstance *reg_next;
    int detached;
};

/* ---------- small helpers ---------- */
static void *wasm_calloc(size_t n, size_t sz)
{
    if (sz && n > (size_t)-1 / sz)
        return 0;
    return calloc(n ? n : 1, sz ? sz : 1);
}

static char *wasm_strndup(const uint8_t *s, uint32_t n)
{
    char *p = (char *)malloc(n + 1);
    if (!p)
        return 0;
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

static int wasm_is_num(uint8_t t)
{
    return t == WT_I32 || t == WT_I64 ||
           t == WT_F32 || t == WT_F64;
}
static int wasm_is_ref(uint8_t t)
{
    return t == WT_FUNCREF || t == WT_EXTERNREF ||
           t == WT_EXNREF || t == WT_ANYREF ||
           t == WT_EQREF || t == WT_I31REF ||
           t == WT_ARRAYREF || t == WT_STRUCTREF ||
           t == WT_NULLREF || t == WT_NULLEXTERNREF ||
           t == WT_NULLFUNCREF || t == WT_NULLEXNREF;
}
/* subtyping over folded ref types (concrete type
 * identity already folded away; see header note) */
static int wasm_subtype(uint8_t a, uint8_t e)
{
    if (a == e)
        return 1;
    switch (a) {
    case WT_NULLREF:
        return e == WT_ANYREF || e == WT_EQREF ||
               e == WT_I31REF || e == WT_ARRAYREF ||
               e == WT_STRUCTREF;
    case WT_NULLEXTERNREF: return e == WT_EXTERNREF;
    case WT_NULLFUNCREF: return e == WT_FUNCREF;
    case WT_NULLEXNREF: return e == WT_EXNREF;
    case WT_I31REF: case WT_ARRAYREF: case WT_STRUCTREF:
        return e == WT_EQREF || e == WT_ANYREF;
    case WT_EQREF:
        return e == WT_ANYREF;
    default:
        return 0;
    }
}
static int wasm_fold_heaptype(WasmModule *m, int64_t ht,
                              uint8_t *out);
/* storage type -> value type (packed reads as i32) */
static uint8_t wasm_storage_val(uint8_t t)
{
    return (t == WT_I8 || t == WT_I16) ? WT_I32 : t;
}
static int wasm_is_valtype(uint8_t t)
{
    return wasm_is_num(t) || wasm_is_ref(t) ||
           t == WT_V128;
}

static float wasm_f32(uint64_t v)
{
    uint32_t u = (uint32_t)v;
    float f;
    memcpy(&f, &u, 4);
    return f;
}
static double wasm_f64(uint64_t v)
{
    double d;
    memcpy(&d, &v, 8);
    return d;
}
static uint64_t wasm_f32bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}
static uint64_t wasm_f64bits(double d)
{
    uint64_t u;
    memcpy(&u, &d, 8);
    return u;
}
static double wasm_sqrt_d(double x)
{
    if (!(x >= 0))
        return wasm_f64(0x7ff8000000000000ULL);
    if (x == 0)
        return x;
#if defined(__aarch64__)
    {
        double r;
        __asm__("fsqrt %d0, %d1" : "=w"(r) : "w"(x));
        return r;
    }
#else
    return __builtin_sqrt(x);
#endif
}
static float wasm_sqrt_f(float x)
{
    if (!(x >= 0))
        return wasm_f32(0x7fc00000u);
    if (x == 0)
        return x;
#if defined(__aarch64__)
    {
        float r;
        __asm__("fsqrt %s0, %s1" : "=w"(r) : "w"(x));
        return r;
    }
#else
    return __builtin_sqrtf(x);
#endif
}

/* ---------- refcounted objects ---------- */
static WasmMemory *wasm_memory_new(uint32_t pages,
                                   uint32_t max_pages,
                                   int has_max, int shared,
                                   WasmError *err)
{
    WasmMemory *m = (WasmMemory *)wasm_calloc(1, sizeof *m);
    if (!m) {
        wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
        return 0;
    }
    m->ref = 1;
    m->pages = pages;
    m->max_pages = max_pages;
    m->has_max = has_max;
    m->shared = shared;
    /* Shared memory: pre-allocate to the maximum (when
     * bounded small) so grow never moves data -- JS
     * SharedArrayBuffers handed out earlier keep a valid
     * pointer at their fixed length. */
    m->alloc_pages = (shared && has_max && max_pages <= 1024)
                         ? max_pages : pages;
    if (pages > 65536u) {
        free(m);
        wasm_err_set(err, WASM_ERR_RANGE,
                     "memory size exceeds limit");
        return 0;
    }
    if (m->alloc_pages) {
        m->data = (uint8_t *)wasm_calloc(m->alloc_pages,
                                         65536u);
        if (!m->data) {
            free(m);
            wasm_err_set(err, WASM_ERR_RANGE,
                         "memory size exceeds limit");
            return 0;
        }
    }
    return m;
}
static void wasm_memory_ref(WasmMemory *m) { if (m) m->ref++; }
static void wasm_memory_unref(WasmMemory *m)
{
    if (m && --m->ref == 0) {
        free(m->data);
        free(m);
    }
}
/* returns old pages or -1 */
static int64_t wasm_memory_grow(WasmMemory *m, uint32_t delta,
                                uint32_t cap_pages)
{
    uint64_t np = (uint64_t)m->pages + delta;
    uint8_t *nd;
    if (np > 65536u || np > cap_pages)
        return -1;
    if (m->has_max && np > m->max_pages)
        return -1;
    if (delta == 0)
        return m->pages;
    if (np <= m->alloc_pages) {
        memset(m->data + (size_t)m->pages * 65536u, 0,
               (size_t)delta * 65536u);
    } else {
        nd = (uint8_t *)realloc(m->data,
                                (size_t)np * 65536u);
        if (!nd)
            return -1;
        memset(nd + (size_t)m->pages * 65536u, 0,
               (size_t)delta * 65536u);
        m->data = nd;
        m->alloc_pages = (uint32_t)np;
    }
    {
        uint32_t old = m->pages;
        m->pages = (uint32_t)np;
        if (m->on_grow)
            m->on_grow(m);
        return old;
    }
}

static WasmTable *wasm_table_new(uint8_t elem_type, uint32_t size,
                                 uint32_t max_size, int has_max,
                                 WasmError *err)
{
    WasmTable *t = (WasmTable *)wasm_calloc(1, sizeof *t);
    if (!t) {
        wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
        return 0;
    }
    t->ref = 1;
    t->elem_type = elem_type;
    t->size = size;
    t->max_size = max_size;
    t->has_max = has_max;
    if (size > (1u << 25)) {
        free(t);
        wasm_err_set(err, WASM_ERR_RANGE,
                     "table size exceeds limit");
        return 0;
    }
    if (size) {
        t->elems = (uint64_t *)wasm_calloc(size, 8);
        if (!t->elems) {
            free(t);
            wasm_err_set(err, WASM_ERR_RANGE,
                         "table size exceeds limit");
            return 0;
        }
    }
    return t;
}
static void wasm_table_ref(WasmTable *t) { if (t) t->ref++; }
static void wasm_table_unref(WasmTable *t)
{
    if (t && --t->ref == 0) {
        free(t->elems);
        free(t);
    }
}
static int64_t wasm_table_grow(WasmTable *t, uint32_t delta,
                               uint64_t init)
{
    uint64_t ns = (uint64_t)t->size + delta;
    uint64_t *ne;
    uint32_t i;
    if (ns > (1u << 25))
        return -1;
    if (t->has_max && ns > t->max_size)
        return -1;
    if (delta == 0)
        return t->size;
    ne = (uint64_t *)realloc(t->elems, (size_t)ns * 8);
    if (!ne)
        return -1;
    for (i = t->size; i < ns; i++)
        ne[i] = init;
    t->elems = ne;
    {
        uint32_t old = t->size;
        t->size = (uint32_t)ns;
        return old;
    }
}

static WasmGlobal *wasm_global_new(uint8_t type, int mut,
                                   uint64_t v)
{
    WasmGlobal *g = (WasmGlobal *)wasm_calloc(1, sizeof *g);
    if (!g)
        return 0;
    g->ref = 1;
    g->type = type;
    g->mut = mut;
    g->v = v;
    return g;
}
static void wasm_global_ref(WasmGlobal *g) { if (g) g->ref++; }
static void wasm_global_unref(WasmGlobal *g)
{
    if (g && --g->ref == 0)
        free(g);
}

static WasmTag *wasm_tag_new(const uint8_t *params, int nparams)
{
    WasmTag *t = (WasmTag *)wasm_calloc(1, sizeof *t);
    if (!t)
        return 0;
    t->ref = 1;
    t->sig.nparams = nparams;
    t->sig.nresults = 0;
    if (nparams) {
        t->sig.params = (uint8_t *)malloc(nparams);
        if (!t->sig.params) {
            free(t);
            return 0;
        }
        memcpy(t->sig.params, params, nparams);
    }
    return t;
}
static void wasm_tag_ref(WasmTag *t) { if (t) t->ref++; }
static void wasm_tag_unref(WasmTag *t)
{
    if (t && --t->ref == 0) {
        free(t->sig.params);
        free(t);
    }
}
static WasmExn *wasm_pending_exn;
static WasmExn *wasm_exn_new(WasmTag *tag, const WSlot *args)
{
    WasmExn *e = (WasmExn *)wasm_calloc(1, sizeof *e);
    if (!e)
        return 0;
    e->ref = 1;
    e->tag = tag;
    wasm_tag_ref(tag);
    e->nargs = tag->sig.nparams;
    if (e->nargs) {
        e->args = (WSlot *)wasm_calloc(e->nargs,
                                       sizeof(WSlot));
        if (!e->args) {
            wasm_tag_unref(tag);
            free(e);
            return 0;
        }
        memcpy(e->args, args,
               (size_t)e->nargs * sizeof(WSlot));
    }
    return e;
}
static void wasm_exn_ref(WasmExn *e) { if (e) e->ref++; }
static void wasm_exn_unref(WasmExn *e)
{
    if (e && --e->ref == 0) {
        wasm_tag_unref(e->tag);
        free(e->args);
        free(e);
    }
}

/* ---------- GC objects (arena, never freed) ---------- */
typedef struct WasmGcObj {
    int kind;              /* 1 struct, 2 array, 3 extern */
    int type_idx;          /* defining module type index */
    WasmModule *mod;
    uint32_t len;          /* fields / elements */
    struct WasmGcObj *next;
    WSlot fields[1];
} WasmGcObj;
static WasmGcObj *wasm_gc_arena;
static uint32_t wasm_gc_count;
#define WASM_GC_MAX_OBJS (1u << 20)
static WasmGcObj *wasm_gc_new(int kind, WasmModule *mod,
                              int type_idx, uint32_t len)
{
    WasmGcObj *o;
    if (wasm_gc_count >= WASM_GC_MAX_OBJS)
        return 0;
    o = (WasmGcObj *)wasm_calloc(
        1, sizeof(WasmGcObj) +
               (len > 1 ? (size_t)(len - 1) * sizeof(WSlot)
                        : 0));
    if (!o)
        return 0;
    o->kind = kind;
    o->mod = mod;
    o->type_idx = type_idx;
    o->len = len;
    o->next = wasm_gc_arena;
    wasm_gc_arena = o;
    wasm_gc_count++;
    return o;
}
/* externref handle -> anyref wrapper, identity-cached */
static WasmGcObj *wasm_gc_wrap_extern(uint64_t handle)
{
    WasmGcObj *o;
    if (!handle)
        return 0;
    for (o = wasm_gc_arena; o; o = o->next)
        if (o->kind == 3 && o->fields[0].lo == handle)
            return o;
    o = wasm_gc_new(3, 0, -1, 1);
    if (o)
        o->fields[0].lo = handle;
    return o;
}
static int wasm_gc_is_i31(uint64_t v)
{
    return (v & 1) != 0;
}
/* anyref -> externref: internalized extern unwraps to its
 * handle; any other GC value gets an identity-cached
 * kind=4 externalized box so any.convert_extern returns
 * the identical value (spec identity).  The box pointer
 * is the externref value; it never crosses to JS. */
static uint64_t wasm_gc_externalize(uint64_t v)
{
    WasmGcObj *o;
    if (!v)
        return 0;
    if (!wasm_gc_is_i31(v)) {
        o = (WasmGcObj *)(uintptr_t)v;
        if (o->kind == 3)
            return o->fields[0].lo;
    }
    for (o = wasm_gc_arena; o; o = o->next)
        if (o->kind == 4 && o->fields[0].lo == v)
            return (uint64_t)(uintptr_t)o;
    o = wasm_gc_new(4, 0, -1, 1);
    if (!o)
        return 0;
    o->fields[0].lo = v;
    return (uint64_t)(uintptr_t)o;
}
/* externref -> anyref value: externalized box unwraps,
 * plain host handle wraps (identity-cached). */
static uint64_t wasm_gc_internalize(uint64_t handle)
{
    WasmGcObj *o;
    if (!handle)
        return 0;
    for (o = wasm_gc_arena; o; o = o->next)
        if ((uint64_t)(uintptr_t)o == handle && o->kind == 4)
            return o->fields[0].lo;
    return (uint64_t)(uintptr_t)wasm_gc_wrap_extern(handle);
}
static int wasm_gc_is_externalized(uint64_t handle)
{
    WasmGcObj *o;
    if (!handle)
        return 0;
    for (o = wasm_gc_arena; o; o = o->next)
        if ((uint64_t)(uintptr_t)o == handle)
            return o->kind == 4;
    return 0;
}

static void wasm_funcinst_unref(WasmFuncInst *f);

/* ---------- binary reader ---------- */
typedef struct {
    const uint8_t *p;
    const uint8_t *end;
    int fail;
} WReader;

static uint32_t wr_u8(WReader *r)
{
    if (r->p >= r->end) {
        r->fail = 1;
        return 0;
    }
    return *r->p++;
}
static uint32_t wr_u32leb(WReader *r)
{
    uint64_t v = 0;
    int shift = 0, i;
    for (i = 0; i < 5; i++) {
        uint32_t b;
        if (r->p >= r->end) {
            r->fail = 1;
            return 0;
        }
        b = *r->p++;
        if (shift == 28 && (b & 0x7f) > 0x0f) {
            /* overflow bits set: malformed for u32 */
            if (b & 0x70)
                r->fail = 1;
        }
        v |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80))
            return (uint32_t)v;
        shift += 7;
    }
    r->fail = 1; /* overlong */
    return 0;
}
static uint64_t wr_u64leb(WReader *r)
{
    uint64_t v = 0;
    int shift = 0, i;
    for (i = 0; i < 10; i++) {
        uint32_t b;
        if (r->p >= r->end) {
            r->fail = 1;
            return 0;
        }
        b = *r->p++;
        if (shift == 63 && (b & 0x7e))
            r->fail = 1;
        v |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80))
            return v;
        shift += 7;
    }
    r->fail = 1;
    return 0;
}
static int64_t wr_sleb(WReader *r, int bits)
{
    uint64_t v = 0;
    int shift = 0, i, maxbytes = (bits + 6) / 7;
    for (i = 0; i < maxbytes; i++) {
        uint32_t b;
        if (r->p >= r->end) {
            r->fail = 1;
            return 0;
        }
        b = *r->p++;
        v |= (uint64_t)(b & 0x7f) << shift;
        shift += 7;
        if (!(b & 0x80)) {
            if (shift < 64 && (b & 0x40))
                v |= (~(uint64_t)0) << shift;
            /* check unused high bits are sign extension */
            if (bits == 32) {
                int32_t s = (int32_t)v;
                if ((int64_t)s != (int64_t)(int32_t)(v & 0xffffffffu) ||
                    (shift >= 32 &&
                     ((v >> 32) != (s < 0 ? 0xffffffffu : 0))))
                    r->fail = 1;
                return s;
            }
            if (bits == 33) {
                /* block type: sign-extend from bit 32 */
                if (v & ((uint64_t)1 << 32))
                    v |= (~(uint64_t)0) << 33;
                return (int64_t)v;
            }
            /* bits == 64: bits above the sign bit of the
             * final byte must be its sign extension */
            if (i == 9 || shift < 64) {
                if (i == 9) {
                    /* 10th byte: only bit 63 may vary, and
                     * must match the sign bit (0x40 of the
                     * byte is bit 69: must be sign ext) */
                    uint32_t rest = b & 0x7f;
                    if (rest != 0 && rest != 0x7f)
                        r->fail = 1;
                    if ((rest == 0x7f) != ((b & 0x40) != 0) &&
                        rest != 0)
                        r->fail = 1;
                }
            }
            return (int64_t)v;
        }
    }
    r->fail = 1;
    return 0;
}
/* heap type: abstract (negative) / type index, with
 * exact-type prefix 0x62 (-30) + type index */
static int64_t wr_heaptype(WReader *r, int *exact)
{
    int64_t ht = wr_sleb(r, 33);
    if (exact)
        *exact = 0;
    if (ht == -30) {
        if (exact)
            *exact = 1;
        ht = wr_sleb(r, 33);
    }
    return ht;
}
static int wr_utf8_valid(const uint8_t *s, uint32_t n)
{
    uint32_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        uint32_t cp;
        int extra;
        if (c < 0x80) {
            i++;
            continue;
        } else if ((c & 0xe0) == 0xc0) {
            cp = c & 0x1f; extra = 1;
            if (cp < 2) return 0; /* overlong */
        } else if ((c & 0xf0) == 0xe0) {
            cp = c & 0x0f; extra = 2;
        } else if ((c & 0xf8) == 0xf0) {
            cp = c & 0x07; extra = 3;
            if (cp > 4) return 0;
        } else
            return 0;
        if (i + extra >= n + 1 || i + 1 + extra > n)
            return 0;
        {
            int j;
            for (j = 1; j <= extra; j++) {
                uint8_t cc = s[i + j];
                if ((cc & 0xc0) != 0x80)
                    return 0;
                cp = (cp << 6) | (cc & 0x3f);
            }
        }
        if (extra == 2 && cp < 0x800) return 0;
        if (extra == 3 && cp < 0x10000) return 0;
        if (cp > 0x10ffff) return 0;
        if (cp >= 0xd800 && cp <= 0xdfff) return 0;
        i += extra + 1;
    }
    return 1;
}
/* read a name; returns malloc'd string or NULL (fail set) */
static char *wr_name(WReader *r)
{
    uint32_t n = wr_u32leb(r);
    char *s;
    if (r->fail)
        return 0;
    if ((uint64_t)n > (uint64_t)(r->end - r->p)) {
        r->fail = 1;
        return 0;
    }
    if (!wr_utf8_valid(r->p, n)) {
        r->fail = 1;
        return 0;
    }
    s = wasm_strndup(r->p, n);
    if (!s) {
        r->fail = 1;
        return 0;
    }
    r->p += n;
    return s;
}

/* ---------- module free ---------- */
static void wasm_module_free(WasmModule *m)
{
    int i;
    if (!m)
        return;
    for (i = 0; i < m->ntypes; i++) {
        free(m->types[i].params);
        free(m->types[i].results);
        free(m->types[i].field_mut);
    }
    free(m->types);
    for (i = 0; i < m->nimports; i++) {
        free(m->imports[i].module);
        free(m->imports[i].name);
    }
    free(m->imports);
    free(m->func_type_idx);
    for (i = 0; i < m->ndef_funcs; i++) {
        free(m->funcs[i].locals);
        free(m->funcs[i].code);
        free(m->funcs[i].br_pool);
    }
    free(m->funcs);
    free(m->def_tables);
    free(m->def_mems);
    free(m->def_globals);
    free(m->def_tag_types);
    for (i = 0; i < m->nexports; i++)
        free(m->exports[i].name);
    free(m->exports);
    for (i = 0; i < m->nelems; i++) {
        free(m->elems[i].funcs);
        free(m->elems[i].expr_vals);
        free(m->elems[i].expr_kinds);
        free(m->elems[i].expr_ce);
    }
    free(m->elems);
    free(m->datas);
    free(m->const_exprs);
    free(m->declared_funcs);
    for (i = 0; i < m->ncustoms; i++)
        free(m->customs[i].name);
    free(m->customs);
    free(m->bytes);
    free(m);
}
static void wasm_module_ref(WasmModule *m) { if (m) m->ref++; }
static void wasm_module_unref(WasmModule *m)
{
    if (m && --m->ref == 0)
        wasm_module_free(m);
}

/* ---------- validator state (per function) ---------- */
#define WASM_MAX_CTRL 1024
typedef struct {
    uint8_t op;                   /* block/loop/if/else */
    const uint8_t *params;
    int nparams;
    const uint8_t *results;
    int nresults;
    int height;                   /* stack h. below params */
    int unreachable;
    int instr_pc;                 /* pc of block/loop/if */
    int else_pc;                  /* -1 until else seen */
    uint8_t single_result;
    int catch_pool_off;           /* try_table: br_pool off */
    int ncatch;                   /* try_table: clause count */
} WCtrl;

typedef struct {
    WasmModule *m;
    WasmFunc *fn;
    const WasmFuncType *ft;
    uint8_t *vals;                /* operand type stack */
    int nvals, capvals;
    WCtrl *ctrl;
    int nctrl;
    int max_height;
    WasmInstr *code;
    int ncode, capcode;
    int32_t *br_pool;
    int br_pool_len, br_pool_cap;
    int fail;
    char errmsg[96];
} WVal;

static void wv_fail(WVal *v, const char *msg)
{
    if (!v->fail) {
        v->fail = 1;
        {
            size_t i = 0;
            while (msg[i] && i < sizeof(v->errmsg) - 1) {
                v->errmsg[i] = msg[i];
                i++;
            }
            v->errmsg[i] = 0;
        }
    }
}
static int wv_emit(WVal *v, uint16_t op, uint16_t aux,
                   int32_t a, int32_t b, uint64_t imm)
{
    WasmInstr *in;
    if (v->ncode >= v->capcode) {
        int nc = v->capcode ? v->capcode * 2 : 256;
        WasmInstr *np = (WasmInstr *)realloc(
            v->code, (size_t)nc * sizeof(WasmInstr));
        if (!np) {
            wv_fail(v, "out of memory");
            return -1;
        }
        v->code = np;
        v->capcode = nc;
    }
    in = &v->code[v->ncode];
    in->op = op;
    in->aux = aux;
    in->a = a;
    in->b = b;
    in->imm = imm;
    in->immhi = 0;
    return v->ncode++;
}
static void wv_push(WVal *v, uint8_t t)
{
    if (v->nvals >= v->capvals) {
        int nc = v->capvals ? v->capvals * 2 : 256;
        uint8_t *np = (uint8_t *)realloc(v->vals, nc);
        if (!np) {
            wv_fail(v, "out of memory");
            return;
        }
        v->vals = np;
        v->capvals = nc;
    }
    v->vals[v->nvals++] = t;
    if (v->nvals > v->max_height)
        v->max_height = v->nvals;
}
static void wv_push_many(WVal *v, const uint8_t *ts, int n)
{
    int i;
    for (i = 0; i < n; i++)
        wv_push(v, ts[i]);
}
static uint8_t wv_pop(WVal *v)
{
    WCtrl *c;
    if (v->nctrl == 0) {
        wv_fail(v, "stack underflow");
        return WT_UNKNOWN;
    }
    c = &v->ctrl[v->nctrl - 1];
    if (v->nvals == c->height) {
        if (c->unreachable)
            return WT_UNKNOWN;
        wv_fail(v, "type mismatch: stack underflow");
        return WT_UNKNOWN;
    }
    return v->vals[--v->nvals];
}
static uint8_t wv_pop_expect(WVal *v, uint8_t expect)
{
    uint8_t actual = wv_pop(v);
    if (actual == WT_UNKNOWN)
        return expect;
    if (expect == WT_UNKNOWN)
        return actual;
    if (!wasm_subtype(actual, expect)) {
        wv_fail(v, "type mismatch");
        return expect;
    }
    return actual;
}
static void wv_pop_many(WVal *v, const uint8_t *ts, int n)
{
    int i;
    for (i = n - 1; i >= 0; i--)
        wv_pop_expect(v, ts[i]);
}
static WCtrl *wv_ctrl_at(WVal *v, int depth)
{
    if (depth < 0 || depth >= v->nctrl) {
        wv_fail(v, "unknown label");
        return 0;
    }
    return &v->ctrl[v->nctrl - 1 - depth];
}
static int wv_label_arity(WCtrl *c)
{
    return c->op == 0x03 ? c->nparams : c->nresults;
}
static const uint8_t *wv_label_types(WCtrl *c)
{
    return c->op == 0x03 ? c->params : c->results;
}
static void wv_unreachable(WVal *v)
{
    WCtrl *c = &v->ctrl[v->nctrl - 1];
    v->nvals = c->height;
    c->unreachable = 1;
}
/* check branch to depth; returns ctrl or NULL */
static WCtrl *wv_check_br(WVal *v, int depth)
{
    WCtrl *c = wv_ctrl_at(v, depth);
    if (!c)
        return 0;
    wv_pop_many(v, wv_label_types(c), wv_label_arity(c));
    wv_push_many(v, wv_label_types(c), wv_label_arity(c));
    return c;
}

/* load/store descriptor: returns 1 if op is load/store */
static int wasm_memop_info(int op, int *is_load, uint8_t *type,
                           int *size, int *sign)
{
    static const struct { uint8_t t; uint8_t sz; int8_t sg; }
    loads[] = {
        {WT_I32,4,0},{WT_I64,8,0},{WT_F32,4,0},{WT_F64,8,0},
        {WT_I32,1,1},{WT_I32,1,0},{WT_I32,2,1},{WT_I32,2,0},
        {WT_I64,1,1},{WT_I64,1,0},{WT_I64,2,1},{WT_I64,2,0},
        {WT_I64,4,1},{WT_I64,4,0}
    };
    static const struct { uint8_t t; uint8_t sz; } stores[] = {
        {WT_I32,4},{WT_I64,8},{WT_F32,4},{WT_F64,8},
        {WT_I32,1},{WT_I32,2},{WT_I64,1},{WT_I64,2},{WT_I64,4}
    };
    if (op >= 0x28 && op <= 0x35) {
        *is_load = 1;
        *type = loads[op - 0x28].t;
        *size = loads[op - 0x28].sz;
        *sign = loads[op - 0x28].sg;
        return 1;
    }
    if (op >= 0x36 && op <= 0x3e) {
        *is_load = 0;
        *type = stores[op - 0x36].t;
        *size = stores[op - 0x36].sz;
        *sign = 0;
        return 1;
    }
    return 0;
}
static int wasm_log2i(int n)
{
    int r = 0;
    while ((1 << r) < n) r++;
    return r;
}

/* numeric op signature; returns 1 if numeric op.
 * in1/in2 = operand types (in2=0 unary), out = result */
static int wasm_numop_sig(int op, uint8_t *in1, uint8_t *in2,
                          uint8_t *out)
{
    *in2 = 0;
    if (op == 0x45) { *in1 = WT_I32; *out = WT_I32; return 1; }
    if (op >= 0x46 && op <= 0x4f) {
        *in1 = *in2 = WT_I32; *out = WT_I32; return 1;
    }
    if (op == 0x50) { *in1 = WT_I64; *out = WT_I32; return 1; }
    if (op >= 0x51 && op <= 0x5a) {
        *in1 = *in2 = WT_I64; *out = WT_I32; return 1;
    }
    if (op >= 0x5b && op <= 0x60) {
        *in1 = *in2 = WT_F32; *out = WT_I32; return 1;
    }
    if (op >= 0x61 && op <= 0x66) {
        *in1 = *in2 = WT_F64; *out = WT_I32; return 1;
    }
    if (op >= 0x67 && op <= 0x69) {
        *in1 = WT_I32; *out = WT_I32; return 1;
    }
    if (op >= 0x6a && op <= 0x78) {
        *in1 = *in2 = WT_I32; *out = WT_I32; return 1;
    }
    if (op >= 0x79 && op <= 0x7b) {
        *in1 = WT_I64; *out = WT_I64; return 1;
    }
    if (op >= 0x7c && op <= 0x8a) {
        *in1 = *in2 = WT_I64; *out = WT_I64; return 1;
    }
    if (op >= 0x8b && op <= 0x91) {
        *in1 = WT_F32; *out = WT_F32; return 1;
    }
    if (op >= 0x92 && op <= 0x98) {
        *in1 = *in2 = WT_F32; *out = WT_F32; return 1;
    }
    if (op >= 0x99 && op <= 0x9f) {
        *in1 = WT_F64; *out = WT_F64; return 1;
    }
    if (op >= 0xa0 && op <= 0xa6) {
        *in1 = *in2 = WT_F64; *out = WT_F64; return 1;
    }
    if (op >= 0xa7 && op <= 0xc4) {
        static const uint8_t conv[][2] = {
            {WT_I64,WT_I32},                       /* a7 wrap */
            {WT_F32,WT_I32},{WT_F32,WT_I32},
            {WT_F64,WT_I32},{WT_F64,WT_I32},       /* a8-ab */
            {WT_I32,WT_I64},{WT_I32,WT_I64},       /* ac-ad */
            {WT_F32,WT_I64},{WT_F32,WT_I64},
            {WT_F64,WT_I64},{WT_F64,WT_I64},       /* ae-b1 */
            {WT_I32,WT_F32},{WT_I32,WT_F32},
            {WT_I64,WT_F32},{WT_I64,WT_F32},
            {WT_F64,WT_F32},                       /* b2-b6 */
            {WT_I32,WT_F64},{WT_I32,WT_F64},
            {WT_I64,WT_F64},{WT_I64,WT_F64},
            {WT_F32,WT_F64},                       /* b7-bb */
            {WT_F32,WT_I32},{WT_F64,WT_I64},
            {WT_I32,WT_F32},{WT_I64,WT_F64},       /* bc-bf */
            {WT_I32,WT_I32},{WT_I32,WT_I32},
            {WT_I64,WT_I64},{WT_I64,WT_I64},
            {WT_I64,WT_I64}                        /* c0-c4 */
        };
        *in1 = conv[op - 0xa7][0];
        *out = conv[op - 0xa7][1];
        return 1;
    }
    return 0;
}

/* patch list for branches to block/if ends */
typedef struct {
    int instr_pc;                 /* or -1-pool_idx */
    int ctrl_pc;                  /* block instr pc (key) */
} WPatch;

typedef struct {
    WPatch *items;
    int n, cap;
} WPatches;

static void wp_add(WVal *v, WPatches *p, int instr_pc, int ctrl_pc)
{
    if (p->n >= p->cap) {
        int nc = p->cap ? p->cap * 2 : 64;
        WPatch *np = (WPatch *)realloc(p->items,
                                       (size_t)nc * sizeof(WPatch));
        if (!np) {
            wv_fail(v, "out of memory");
            return;
        }
        p->items = np;
        p->cap = nc;
    }
    p->items[p->n].instr_pc = instr_pc;
    p->items[p->n].ctrl_pc = ctrl_pc;
    p->n++;
}
static void wp_resolve(WVal *v, WPatches *p, int ctrl_pc,
                       int target_pc)
{
    int i;
    for (i = 0; i < p->n; i++) {
        if (p->items[i].ctrl_pc != ctrl_pc)
            continue;
        if (p->items[i].instr_pc >= 0)
            v->code[p->items[i].instr_pc].a = target_pc;
        else
            v->br_pool[-1 - p->items[i].instr_pc] = target_pc;
        p->items[i].ctrl_pc = -1;
    }
}

/* tag parameter types for tagidx, or NULL */
static const WasmFuncType *wasm_tag_type(WasmModule *m,
                                         uint32_t idx)
{
    if (idx >= (uint32_t)m->ntags)
        return 0;
    if ((int)idx < m->nimp_tags) {
        int seen = -1, j;
        for (j = 0; j < m->nimports; j++)
            if (m->imports[j].kind == 4 &&
                ++seen == (int)idx)
                return &m->types[m->imports[j].type_idx];
        return 0;
    }
    return &m->types[m->def_tag_types[idx - m->nimp_tags]];
}

/* SIMD signature: ins[] bottom..top (0 = absent),
 * out 0 = none.  memsize >= 0: memarg of that access
 * size; lane_max >= 0: lane immediate < lane_max.
 * Returns 0 for an invalid sub-opcode.  Sub-opcode map
 * verified against wabt 1.0.42 wasm2wat probing
 * (state/wasm-s2/opcode-probe.txt). */
static int wasm_simd_info(uint32_t sub, uint8_t ins[3],
                          uint8_t *out, int *memsize,
                          int *lane_max)
{
    static const int8_t load_sz[11] =
        {16,8,8,8,8,8,8,1,2,4,8};
    static const uint8_t splat_t[6] =
        {WT_I32,WT_I32,WT_I32,WT_I64,WT_F32,WT_F64};
    static const uint8_t lane_t[7] =
        {WT_I32,WT_I32,WT_I32,WT_I64,WT_F32,WT_F64,0};
    static const int8_t lane_n[7] = {16,8,4,2,4,2,0};
    ins[0] = ins[1] = ins[2] = 0;
    *out = WT_V128;
    *memsize = -1;
    *lane_max = -1;
    if (sub <= 10) {              /* v128.load* */
        ins[0] = WT_I32;
        *memsize = load_sz[sub];
        return 1;
    }
    if (sub == 11) {              /* v128.store */
        ins[0] = WT_I32; ins[1] = WT_V128;
        *out = 0; *memsize = 16;
        return 1;
    }
    if (sub == 12)                /* v128.const */
        return 1;
    if (sub == 13 || sub == 14) { /* shuffle / swizzle */
        ins[0] = ins[1] = WT_V128;
        return 1;
    }
    if (sub >= 15 && sub <= 20) { /* splat */
        ins[0] = splat_t[sub - 15];
        return 1;
    }
    if (sub >= 21 && sub <= 34) { /* extract/replace lane */
        int shape = (sub - 21) / 2;   /* 0..6 (i8 has s/u) */
        int is_replace;
        if (sub <= 26) {              /* i8/i16 s,u,replace */
            shape = (sub - 21) / 3;
            is_replace = (sub - 21) % 3 == 2;
        } else {
            shape = 2 + (sub - 27) / 2;
            is_replace = (sub - 27) % 2 == 1;
        }
        *lane_max = lane_n[shape];
        ins[0] = WT_V128;
        if (is_replace) {
            ins[1] = lane_t[shape];
        } else {
            *out = lane_t[shape];
        }
        return 1;
    }
    if (sub >= 84 && sub <= 93) { /* load/store lane, zero */
        int sz = 1 << ((sub - 84) % 4);
        if (sub <= 87) {
            ins[0] = WT_I32; ins[1] = WT_V128;
            *memsize = sz; *lane_max = 16 / sz;
        } else if (sub <= 91) {
            ins[0] = WT_I32; ins[1] = WT_V128;
            *out = 0; *memsize = sz; *lane_max = 16 / sz;
        } else {
            ins[0] = WT_I32;
            *memsize = sub == 92 ? 4 : 8;
        }
        return 1;
    }
    if (sub == 82 || (sub >= 261 && sub <= 268) ||
        sub == 275) {             /* bitselect/laneselect/
                                     madd/nmadd/dot_add */
        ins[0] = ins[1] = ins[2] = WT_V128;
        return 1;
    }
    if (sub == 83 || sub == 99 || sub == 100 ||
        sub == 131 || sub == 132 || sub == 163 ||
        sub == 164 || sub == 195 || sub == 196) {
        ins[0] = WT_V128;         /* any/all_true, bitmask */
        *out = WT_I32;
        return 1;
    }
    if ((sub >= 107 && sub <= 109) ||
        (sub >= 139 && sub <= 141) ||
        (sub >= 171 && sub <= 173) ||
        (sub >= 203 && sub <= 205)) {   /* shifts */
        ins[0] = WT_V128; ins[1] = WT_I32;
        return 1;
    }
    if (sub == 77 || sub == 94 || sub == 95 ||
        (sub >= 96 && sub <= 98) ||
        (sub >= 103 && sub <= 106) ||
        sub == 116 || sub == 117 || sub == 122 ||
        (sub >= 124 && sub <= 129) ||
        (sub >= 135 && sub <= 138) || sub == 148 ||
        sub == 160 || sub == 161 ||
        (sub >= 167 && sub <= 170) ||
        sub == 192 || sub == 193 ||
        (sub >= 199 && sub <= 202) ||
        sub == 224 || sub == 225 || sub == 227 ||
        sub == 236 || sub == 237 || sub == 239 ||
        (sub >= 248 && sub <= 255) ||
        (sub >= 257 && sub <= 260)) {   /* unary v128->v128 */
        ins[0] = WT_V128;
        return 1;
    }
    if ((sub >= 35 && sub <= 81) ||
        (sub >= 101 && sub <= 102) ||
        (sub >= 110 && sub <= 115) ||
        (sub >= 118 && sub <= 121) || sub == 123 ||
        sub == 130 || (sub >= 133 && sub <= 134) ||
        (sub >= 142 && sub <= 147) ||
        (sub >= 149 && sub <= 153) || sub == 155 ||
        (sub >= 156 && sub <= 159) ||
        (sub >= 174 && sub <= 255) ||
        sub == 256 || (sub >= 269 && sub <= 274)) {
        /* binary v128,v128->v128; reject the holes */
        switch (sub) {
        case 154: case 162: case 165: case 166:
        case 175: case 176: case 178: case 179:
        case 180: case 187: case 194: case 197:
        case 198: case 207: case 208: case 210:
        case 211: case 212: case 226: case 238:
            return 0;
        }
        if (sub > 255 && sub != 256 &&
            !(sub >= 269 && sub <= 274))
            return 0;
        ins[0] = ins[1] = WT_V128;
        return 1;
    }
    return 0;
}

/* atomic signature: group 0 notify, 1 wait32, 2 wait64,
 * 3 fence, else 0x10..0x4e in groups of 7 variants
 * (i32,i64,i32_8,i32_16,i64_8,i64_16,i64_32) per kind
 * load/store/add/sub/and/or/xor/xchg/cmpxchg. */
static int wasm_atomic_info(uint32_t sub, uint8_t ins[3],
                            uint8_t *out, int *memsize)
{
    static const int8_t var_sz[7] = {4,8,1,2,1,2,4};
    static const uint8_t var_t[7] = {
        WT_I32,WT_I64,WT_I32,WT_I32,WT_I64,WT_I64,WT_I64
    };
    ins[0] = ins[1] = ins[2] = 0;
    *out = 0;
    *memsize = -1;
    if (sub == 0) {               /* notify */
        ins[0] = ins[1] = WT_I32;
        *out = WT_I32; *memsize = 4;
        return 1;
    }
    if (sub == 1 || sub == 2) {   /* wait32 / wait64 */
        ins[0] = WT_I32;
        ins[1] = sub == 1 ? WT_I32 : WT_I64;
        ins[2] = WT_I64;
        *out = WT_I32; *memsize = sub == 1 ? 4 : 8;
        return 1;
    }
    if (sub == 3)                 /* fence */
        return 1;
    if (sub >= 0x10 && sub <= 0x4e) {
        int kind = (sub - 0x10) / 7;   /* 0 load 1 store
                                          2..7 rmw 8 cmpxchg */
        int var = (sub - 0x10) % 7;
        *memsize = var_sz[var];
        ins[0] = WT_I32;
        if (kind == 0) {
            *out = var_t[var];
        } else if (kind == 1) {
            ins[1] = var_t[var];
        } else if (kind == 8) {
            ins[1] = ins[2] = var_t[var];
            *out = var_t[var];
        } else {
            ins[1] = var_t[var];
            *out = var_t[var];
        }
        return 1;
    }
    return 0;
}

/* decode + validate one function body.
 * r spans the body (locals + expr); fn->locals/nlocals
 * already filled (params first). */
static int wasm_validate_func(WasmModule *m, WasmFunc *fn,
                              WReader *r, WasmError *err)
{
    WVal *v = (WVal *)wasm_calloc(1, sizeof(WVal));
    WPatches patches;
    const WasmFuncType *ft;
    int done = 0;
    if (!v) {
        wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
        return -1;
    }
    memset(&patches, 0, sizeof patches);
    v->m = m;
    v->fn = fn;
    ft = &m->types[fn->type_idx];
    v->ft = ft;
    v->ctrl = (WCtrl *)wasm_calloc(WASM_MAX_CTRL, sizeof(WCtrl));
    if (!v->ctrl) {
        free(v);
        wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
        return -1;
    }
    /* implicit function block */
    {
        WCtrl *c = &v->ctrl[0];
        c->op = 0x02;
        c->params = 0;
        c->nparams = 0;
        c->results = ft->results;
        c->nresults = ft->nresults;
        c->height = 0;
        c->instr_pc = -1;
        c->else_pc = -1;
        v->nctrl = 1;
    }
    while (!done && !v->fail && !r->fail) {
        uint32_t op = wr_u8(r);
        int pc;
        if (r->fail)
            break;
        switch (op) {
        case 0x00: /* unreachable */
            wv_emit(v, op, 0, 0, 0, 0);
            wv_unreachable(v);
            break;
        case 0x01: /* nop */
            wv_emit(v, op, 0, 0, 0, 0);
            break;
        case 0x02: case 0x03: case 0x04: case 0x1f: {
            /* block/loop/if/try_table */
            int64_t bt = wr_sleb(r, 33);
            WCtrl *c;
            const uint8_t *params = 0, *results = 0;
            int nparams = 0, nresults = 0;
            uint8_t single_result = 0;
            if (r->fail)
                break;
            if (op == 0x04)
                wv_pop_expect(v, WT_I32);
            if (bt == -64) {
                /* empty */
            } else if (bt == -29 || bt == -28) {
                int64_t ht = wr_heaptype(r, 0);
                if (r->fail)
                    break;
                if (wasm_fold_heaptype(m, ht,
                                       &single_result)) {
                    wv_fail(v, "unsupported heap type");
                    break;
                }
                nresults = 1;
            } else if (bt < 0) {
                uint8_t t = (uint8_t)(bt & 0x7f);
                if (!wasm_is_valtype(t)) {
                    wv_fail(v, "invalid block type");
                    break;
                }
                single_result = t;
                nresults = 1;
            } else {
                if (bt >= m->ntypes ||
                    m->types[bt].kind != 0) {
                    wv_fail(v, "unknown type");
                    break;
                }
                params = m->types[bt].params;
                nparams = m->types[bt].nparams;
                results = m->types[bt].results;
                nresults = m->types[bt].nresults;
            }
            {
                int catch_off = -1, ncatch = 0;
                if (op == 0x1f) {
                    uint32_t nc = wr_u32leb(r), ci;
                    if (r->fail || nc > 1024) {
                        wv_fail(v, "invalid catch clauses");
                        break;
                    }
                    ncatch = (int)nc;
                    /* reserve pool entries
                     * [kind,tagidx,pc,height,arity] */
                    if (v->br_pool_len + ncatch * 5 >
                        v->br_pool_cap) {
                        int ncap = v->br_pool_cap ?
                            v->br_pool_cap * 2 : 64;
                        int32_t *np;
                        while (ncap <
                               v->br_pool_len + ncatch * 5)
                            ncap *= 2;
                        np = (int32_t *)realloc(
                            v->br_pool, (size_t)ncap * 4);
                        if (!np) {
                            wv_fail(v, "out of memory");
                            break;
                        }
                        v->br_pool = np;
                        v->br_pool_cap = ncap;
                    }
                    catch_off = v->br_pool_len;
                    v->br_pool_len += ncatch * 5;
                    for (ci = 0; ci < nc && !v->fail; ci++) {
                        uint32_t kind = wr_u8(r);
                        uint32_t tagidx = 0, depth;
                        const WasmFuncType *tt = 0;
                        WCtrl *lc;
                        int arity, j;
                        int32_t *e = &v->br_pool
                            [catch_off + (int)ci * 5];
                        if (kind > 3) {
                            wv_fail(v, "invalid catch kind");
                            break;
                        }
                        if (kind < 2) {
                            tagidx = wr_u32leb(r);
                            tt = wasm_tag_type(m, tagidx);
                            if (!tt) {
                                wv_fail(v, "unknown tag");
                                break;
                            }
                        }
                        depth = wr_u32leb(r);
                        if (r->fail) {
                            wv_fail(v, "malformed try_table");
                            break;
                        }
                        lc = wv_ctrl_at(v, (int)depth);
                        if (!lc)
                            break;
                        arity = (kind == 0) ? tt->nparams :
                                (kind == 1) ? tt->nparams + 1 :
                                (kind == 2) ? 0 : 1;
                        if (wv_label_arity(lc) != arity) {
                            wv_fail(v,
                                "catch label arity mismatch");
                            break;
                        }
                        for (j = 0; j < arity; j++) {
                            uint8_t want =
                                (kind < 2 && j < tt->nparams)
                                    ? tt->params[j]
                                    : WT_EXNREF;
                            if (wv_label_types(lc)[j] != want) {
                                wv_fail(v,
                                    "catch label type mismatch");
                                break;
                            }
                        }
                        if (v->fail)
                            break;
                        e[0] = (int32_t)kind;
                        e[1] = (int32_t)tagidx;
                        e[4] = arity;
                        if (lc->op == 0x03) {
                            e[2] = lc->instr_pc + 1;
                            e[3] = lc->height + arity;
                        } else if (lc->instr_pc < 0) {
                            e[2] = -2;
                            e[3] = arity;
                        } else {
                            e[2] = -1;
                            e[3] = lc->height + arity;
                            wp_add(v, &patches,
                                   -1 - (catch_off +
                                         (int)ci * 5 + 2),
                                   lc->instr_pc);
                        }
                    }
                    if (v->fail)
                        break;
                }
                wv_pop_many(v, params, nparams);
                if (v->nctrl >= WASM_MAX_CTRL) {
                    wv_fail(v, "control nesting too deep");
                    break;
                }
                pc = wv_emit(v, (uint16_t)op,
                             (uint16_t)ncatch, catch_off,
                             -1, 0);
                c = &v->ctrl[v->nctrl++];
                memset(c, 0, sizeof *c);
                c->op = (uint8_t)op;
                c->catch_pool_off = catch_off;
                c->ncatch = ncatch;
            }
            c->nparams = nparams;
            c->nresults = nresults;
            c->single_result = single_result;
            c->params = params;
            c->results = single_result ? &c->single_result
                                       : results;
            c->height = v->nvals;
            c->instr_pc = pc;
            c->else_pc = -1;
            wv_push_many(v, params, nparams);
            break;
        }
        case 0x05: { /* else */
            WCtrl *c;
            if (v->nctrl < 2) {
                wv_fail(v, "else not matching if");
                break;
            }
            c = &v->ctrl[v->nctrl - 1];
            if (c->op != 0x04 || c->else_pc >= 0) {
                wv_fail(v, "else not matching if");
                break;
            }
            wv_pop_many(v, c->results, c->nresults);
            if (v->nvals != c->height)
                wv_fail(v, "type mismatch in if branch");
            pc = wv_emit(v, WOP_ELSE_BR, (uint16_t)c->nresults,
                         -1, c->height + c->nresults, 0);
            wp_add(v, &patches, pc, c->instr_pc);
            c->else_pc = pc;
            c->op = 0x05;
            c->unreachable = 0;
            v->nvals = c->height;
            wv_push_many(v, c->params, c->nparams);
            break;
        }
        case 0x0b: { /* end */
            WCtrl *c = &v->ctrl[v->nctrl - 1];
            if (c->op == 0x04) {
                /* if without else: params must == results */
                int i, same = c->nparams == c->nresults;
                for (i = 0; same && i < c->nparams; i++)
                    if (c->params[i] != c->results[i])
                        same = 0;
                if (!same)
                    wv_fail(v, "if without else type mismatch");
            }
            wv_pop_many(v, c->results, c->nresults);
            if (v->nvals != c->height)
                wv_fail(v, "type mismatch at block end");
            pc = wv_emit(v, WOP_END,
                         c->op == 0x1f ? 1 : 0, 0, 0, 0);
            if (c->instr_pc >= 0) {
                v->code[c->instr_pc].b = pc;
                if (c->op == 0x04 || c->op == 0x05)
                    v->code[c->instr_pc].a =
                        c->else_pc >= 0 ? c->else_pc + 1 : pc;
                else if (c->op != 0x1f)
                    v->code[c->instr_pc].a = pc;
                /* try_table: a = catch pool offset, kept;
                 * b (set above) = end pc */
                wp_resolve(v, &patches, c->instr_pc, pc);
            }
            v->nctrl--;
            if (v->nctrl == 0) {
                done = 1;
            } else {
                wv_push_many(v, c->results, c->nresults);
            }
            break;
        }
        case 0x0c: case 0x0d: { /* br / br_if */
            uint32_t depth = wr_u32leb(r);
            WCtrl *c;
            if (r->fail)
                break;
            if (op == 0x0d)
                wv_pop_expect(v, WT_I32);
            c = wv_check_br(v, (int)depth);
            if (!c)
                break;
            if (c->op == 0x03) {
                wv_emit(v, (uint16_t)op,
                        (uint16_t)wv_label_arity(c),
                        c->instr_pc + 1,
                        c->height + wv_label_arity(c), 0);
            } else if (c->instr_pc < 0) {
                /* branch to function block = return */
                wv_emit(v, op == 0x0c ? WOP_RETURN : 0x0d,
                        (uint16_t)wv_label_arity(c),
                        -2, wv_label_arity(c), 0);
            } else {
                pc = wv_emit(v, (uint16_t)op,
                             (uint16_t)wv_label_arity(c),
                             -1, c->height + wv_label_arity(c), 0);
                wp_add(v, &patches, pc, c->instr_pc);
            }
            if (op == 0x0c)
                wv_unreachable(v);
            break;
        }
        case 0x0e: { /* br_table */
            uint32_t n = wr_u32leb(r), i;
            uint32_t *depths;
            WCtrl *def;
            int arity, pool_off;
            if (r->fail)
                break;
            if (n > 1000000u ||
                (uint64_t)n > (uint64_t)(r->end - r->p)) {
                wv_fail(v, "br_table too large");
                break;
            }
            depths = (uint32_t *)wasm_calloc(n + 1, 4);
            if (!depths) {
                wv_fail(v, "out of memory");
                break;
            }
            for (i = 0; i <= n; i++)
                depths[i] = wr_u32leb(r);
            if (r->fail) {
                free(depths);
                break;
            }
            wv_pop_expect(v, WT_I32);
            def = wv_ctrl_at(v, (int)depths[n]);
            if (!def) {
                free(depths);
                break;
            }
            arity = wv_label_arity(def);
            /* check each target against operand stack;
             * restore the stack between targets (polymorphic
             * unknown slots must not be concretized by the
             * first target checked) */
            {
                int saved_nvals = v->nvals;
                uint8_t *saved = 0;
                if (arity > 0 && saved_nvals > 0) {
                    saved = (uint8_t *)malloc(saved_nvals);
                    if (saved)
                        memcpy(saved, v->vals, saved_nvals);
                }
                for (i = 0; i <= n && !v->fail; i++) {
                    WCtrl *c = wv_ctrl_at(v, (int)depths[i]);
                    if (!c)
                        break;
                    if (wv_label_arity(c) != arity) {
                        wv_fail(v, "br_table arity mismatch");
                        break;
                    }
                    wv_pop_many(v, wv_label_types(c), arity);
                    wv_push_many(v, wv_label_types(c), arity);
                    v->nvals = saved_nvals;
                    if (saved)
                        memcpy(v->vals, saved, saved_nvals);
                }
                free(saved);
            }
            if (v->fail) {
                free(depths);
                break;
            }
            /* pool: (pc,height) per target incl default */
            if (v->br_pool_len + (int)(n + 1) * 2 >
                v->br_pool_cap) {
                int nc = v->br_pool_cap ? v->br_pool_cap * 2 : 64;
                int32_t *np;
                while (nc < v->br_pool_len + (int)(n + 1) * 2)
                    nc *= 2;
                np = (int32_t *)realloc(v->br_pool,
                                        (size_t)nc * 4);
                if (!np) {
                    free(depths);
                    wv_fail(v, "out of memory");
                    break;
                }
                v->br_pool = np;
                v->br_pool_cap = nc;
            }
            pool_off = v->br_pool_len;
            for (i = 0; i <= n; i++) {
                WCtrl *c = wv_ctrl_at(v, (int)depths[i]);
                int slot = v->br_pool_len;
                v->br_pool[v->br_pool_len++] = -1;
                v->br_pool[v->br_pool_len++] =
                    c->height + arity;
                if (c->op == 0x03)
                    v->br_pool[slot] = c->instr_pc + 1;
                else if (c->instr_pc < 0)
                    v->br_pool[slot] = -2; /* return */
                else
                    wp_add(v, &patches, -1 - slot, c->instr_pc);
            }
            wv_emit(v, WOP_BR_TABLE, (uint16_t)arity,
                    pool_off, (int32_t)n, 0);
            free(depths);
            wv_unreachable(v);
            break;
        }
        case 0x0f: /* return */
            wv_pop_many(v, ft->results, ft->nresults);
            wv_push_many(v, ft->results, ft->nresults);
            wv_emit(v, WOP_RETURN, (uint16_t)ft->nresults,
                    -2, ft->nresults, 0);
            wv_unreachable(v);
            break;
        case 0x08: { /* throw */
            uint32_t t = wr_u32leb(r);
            const WasmFuncType *tt;
            if (r->fail)
                break;
            tt = wasm_tag_type(m, t);
            if (!tt) {
                wv_fail(v, "unknown tag");
                break;
            }
            wv_pop_many(v, tt->params, tt->nparams);
            wv_emit(v, op, (uint16_t)tt->nparams,
                    (int32_t)t, 0, 0);
            wv_unreachable(v);
            break;
        }
        case 0x0a: /* throw_ref */
            wv_pop_expect(v, WT_EXNREF);
            wv_emit(v, op, 0, 0, 0, 0);
            wv_unreachable(v);
            break;
        case 0x12: case 0x13: { /* return_call[_indirect] */
            const WasmFuncType *ct;
            uint32_t f = 0, t = 0, table = 0;
            int j, same;
            if (op == 0x12) {
                f = wr_u32leb(r);
                if (r->fail)
                    break;
                if (f >= (uint32_t)m->nfuncs) {
                    wv_fail(v, "unknown function");
                    break;
                }
                ct = &m->types[m->func_type_idx[f]];
            } else {
                t = wr_u32leb(r);
                table = wr_u32leb(r);
                if (r->fail)
                    break;
                if (t >= (uint32_t)m->ntypes) {
                    wv_fail(v, "unknown type");
                    break;
                }
                if (table >= (uint32_t)m->ntables) {
                    wv_fail(v, "unknown table");
                    break;
                }
                {
                    uint8_t et;
                    if ((int)table < m->nimp_tables) {
                        int seen = -1, i;
                        et = 0;
                        for (i = 0; i < m->nimports; i++)
                            if (m->imports[i].kind == 1 &&
                                ++seen == (int)table)
                                et = m->imports[i].elem_type;
                    } else
                        et = m->def_tables
                                 [table - m->nimp_tables]
                                 .elem_type;
                    if (et != WT_FUNCREF) {
                        wv_fail(v,
                            "return_call_indirect on "
                            "non-funcref table");
                        break;
                    }
                }
                ct = &m->types[t];
                wv_pop_expect(v, WT_I32);
            }
            same = ct->nresults == ft->nresults;
            for (j = 0; same && j < ct->nresults; j++)
                if (ct->results[j] != ft->results[j])
                    same = 0;
            if (!same) {
                wv_fail(v, "return_call result mismatch");
                break;
            }
            wv_pop_many(v, ct->params, ct->nparams);
            if (op == 0x12)
                wv_emit(v, op, (uint16_t)ct->nparams,
                        (int32_t)f, 0, 0);
            else
                wv_emit(v, op, (uint16_t)ct->nparams,
                        (int32_t)t, (int32_t)table, 0);
            wv_unreachable(v);
            break;
        }
        case 0x10: { /* call */
            uint32_t f = wr_u32leb(r);
            const WasmFuncType *ct;
            if (r->fail)
                break;
            if (f >= (uint32_t)m->nfuncs) {
                wv_fail(v, "unknown function");
                break;
            }
            ct = &m->types[m->func_type_idx[f]];
            wv_pop_many(v, ct->params, ct->nparams);
            wv_push_many(v, ct->results, ct->nresults);
            wv_emit(v, op, 0, (int32_t)f, 0, 0);
            break;
        }
        case 0x11: { /* call_indirect */
            uint32_t t = wr_u32leb(r);
            uint32_t table = wr_u32leb(r);
            const WasmFuncType *ct;
            if (r->fail)
                break;
            if (t >= (uint32_t)m->ntypes ||
                m->types[t].kind != 0) {
                wv_fail(v, "unknown type");
                break;
            }
            if (table >= (uint32_t)m->ntables) {
                wv_fail(v, "unknown table");
                break;
            }
            /* table elem type check */
            {
                uint8_t et;
                if ((int)table < m->nimp_tables) {
                    int seen = -1, i;
                    et = 0;
                    for (i = 0; i < m->nimports; i++)
                        if (m->imports[i].kind == 1 &&
                            ++seen == (int)table)
                            et = m->imports[i].elem_type;
                } else
                    et = m->def_tables[table - m->nimp_tables]
                             .elem_type;
                if (et != WT_FUNCREF) {
                    wv_fail(v, "call_indirect on non-funcref table");
                    break;
                }
            }
            ct = &m->types[t];
            wv_pop_expect(v, WT_I32);
            wv_pop_many(v, ct->params, ct->nparams);
            wv_push_many(v, ct->results, ct->nresults);
            wv_emit(v, op, 0, (int32_t)t, (int32_t)table, 0);
            break;
        }
        case 0x1a: /* drop */
            wv_pop(v);
            wv_emit(v, op, 0, 0, 0, 0);
            break;
        case 0x1b: { /* select */
            uint8_t t1, t2;
            wv_pop_expect(v, WT_I32);
            t1 = wv_pop(v);
            t2 = wv_pop_expect(v, t1);
            if (t1 == WT_UNKNOWN)
                t1 = t2;
            if (t1 != WT_UNKNOWN && !wasm_is_num(t1) &&
                t1 != WT_V128)
                wv_fail(v, "select on reference type");
            wv_push(v, t1);
            wv_emit(v, op, 0, 0, 0, 0);
            break;
        }
        case 0x1c: { /* select t */
            uint32_t n = wr_u32leb(r);
            uint8_t t;
            if (r->fail)
                break;
            if (n != 1) {
                wv_fail(v, "invalid select type count");
                break;
            }
            t = (uint8_t)wr_u8(r);
            if (t == 0x63 || t == 0x64) {
                int64_t ht = wr_heaptype(r, 0);
                if (r->fail ||
                    wasm_fold_heaptype(m, ht, &t)) {
                    wv_fail(v, "unsupported heap type");
                    break;
                }
            } else if (!wasm_is_valtype(t)) {
                wv_fail(v, "invalid select type");
                break;
            }
            wv_pop_expect(v, WT_I32);
            wv_pop_expect(v, t);
            wv_pop_expect(v, t);
            wv_push(v, t);
            wv_emit(v, op, t, 0, 0, 0);
            break;
        }
        case 0x20: case 0x21: case 0x22: { /* local get/set/tee */
            uint32_t i = wr_u32leb(r);
            if (r->fail)
                break;
            if (i >= (uint32_t)fn->nlocals) {
                wv_fail(v, "unknown local");
                break;
            }
            if (op == 0x20)
                wv_push(v, fn->locals[i]);
            else if (op == 0x21)
                wv_pop_expect(v, fn->locals[i]);
            else {
                wv_pop_expect(v, fn->locals[i]);
                wv_push(v, fn->locals[i]);
            }
            wv_emit(v, op, 0, (int32_t)i, 0, 0);
            break;
        }
        case 0x23: case 0x24: { /* global get/set */
            uint32_t i = wr_u32leb(r);
            uint8_t gt;
            int mut;
            if (r->fail)
                break;
            if (i >= (uint32_t)m->nglobals) {
                wv_fail(v, "unknown global");
                break;
            }
            if ((int)i < m->nimp_globals) {
                int seen = -1, j;
                gt = 0; mut = 0;
                for (j = 0; j < m->nimports; j++)
                    if (m->imports[j].kind == 3 &&
                        ++seen == (int)i) {
                        gt = m->imports[j].gtype;
                        mut = m->imports[j].gmut;
                    }
            } else {
                gt = m->def_globals[i - m->nimp_globals].type;
                mut = m->def_globals[i - m->nimp_globals].mut;
            }
            if (op == 0x23)
                wv_push(v, gt);
            else {
                if (!mut)
                    wv_fail(v, "global is immutable");
                wv_pop_expect(v, gt);
            }
            wv_emit(v, op, 0, (int32_t)i, 0, 0);
            break;
        }
        case 0x25: case 0x26: { /* table get/set */
            uint32_t t = wr_u32leb(r);
            uint8_t et;
            if (r->fail)
                break;
            if (t >= (uint32_t)m->ntables) {
                wv_fail(v, "unknown table");
                break;
            }
            if ((int)t < m->nimp_tables) {
                int seen = -1, j;
                et = 0;
                for (j = 0; j < m->nimports; j++)
                    if (m->imports[j].kind == 1 &&
                        ++seen == (int)t)
                        et = m->imports[j].elem_type;
            } else
                et = m->def_tables[t - m->nimp_tables].elem_type;
            if (op == 0x25) {
                wv_pop_expect(v, WT_I32);
                wv_push(v, et);
            } else {
                wv_pop_expect(v, et);
                wv_pop_expect(v, WT_I32);
            }
            wv_emit(v, op, 0, (int32_t)t, 0, 0);
            break;
        }
        case 0x3f: case 0x40: { /* memory size/grow */
            uint32_t mem = wr_u32leb(r);
            if (r->fail)
                break;
            if (mem != 0 || m->nmems == 0) {
                wv_fail(v, "unknown memory");
                break;
            }
            if (op == 0x40)
                wv_pop_expect(v, WT_I32);
            wv_push(v, WT_I32);
            wv_emit(v, op, 0, 0, 0, 0);
            break;
        }
        case 0x41: {
            int64_t x = wr_sleb(r, 32);
            if (r->fail)
                break;
            wv_push(v, WT_I32);
            wv_emit(v, op, 0, 0, 0, (uint64_t)(uint32_t)x);
            break;
        }
        case 0x42: {
            int64_t x = wr_sleb(r, 64);
            if (r->fail)
                break;
            wv_push(v, WT_I64);
            wv_emit(v, op, 0, 0, 0, (uint64_t)x);
            break;
        }
        case 0x43: {
            uint32_t u = 0;
            int i;
            for (i = 0; i < 4; i++)
                u |= wr_u8(r) << (8 * i);
            if (r->fail)
                break;
            wv_push(v, WT_F32);
            wv_emit(v, op, 0, 0, 0, u);
            break;
        }
        case 0x44: {
            uint64_t u = 0;
            int i;
            for (i = 0; i < 8; i++)
                u |= (uint64_t)wr_u8(r) << (8 * i);
            if (r->fail)
                break;
            wv_push(v, WT_F64);
            wv_emit(v, op, 0, 0, 0, u);
            break;
        }
        case 0xd0: { /* ref.null */
            int64_t ht = wr_heaptype(r, 0);
            uint8_t t;
            if (r->fail)
                break;
            if (wasm_fold_heaptype(m, ht, &t)) {
                wv_fail(v, "unsupported heap type");
                break;
            }
            wv_push(v, t);
            wv_emit(v, op, t, 0, 0, 0);
            break;
        }
        case 0xd1: { /* ref.is_null */
            uint8_t t = wv_pop(v);
            if (t != WT_UNKNOWN && !wasm_is_ref(t))
                wv_fail(v, "ref.is_null on non-reference");
            wv_push(v, WT_I32);
            wv_emit(v, op, 0, 0, 0, 0);
            break;
        }
        case 0xd2: { /* ref.func */
            uint32_t f = wr_u32leb(r);
            if (r->fail)
                break;
            if (f >= (uint32_t)m->nfuncs) {
                wv_fail(v, "unknown function");
                break;
            }
            if (!m->declared_funcs[f]) {
                wv_fail(v, "undeclared function reference");
                break;
            }
            wv_push(v, WT_FUNCREF);
            wv_emit(v, op, 0, (int32_t)f, 0, 0);
            break;
        }

        case 0x14: case 0x15: { /* call_ref/return_call_ref */
            uint32_t t = wr_u32leb(r);
            const WasmFuncType *ct;
            if (r->fail)
                break;
            if (t >= (uint32_t)m->ntypes ||
                m->types[t].kind != 0) {
                wv_fail(v, "unknown type");
                break;
            }
            ct = &m->types[t];
            if (op == 0x15) {
                int j, same =
                    ct->nresults == ft->nresults;
                for (j = 0; same && j < ct->nresults; j++)
                    if (!wasm_subtype(ct->results[j],
                                      ft->results[j]))
                        same = 0;
                if (!same) {
                    wv_fail(v,
                        "return_call_ref result mismatch");
                    break;
                }
            }
            wv_pop_expect(v, WT_FUNCREF);
            wv_pop_many(v, ct->params, ct->nparams);
            if (op == 0x14) {
                wv_push_many(v, ct->results, ct->nresults);
                wv_emit(v, op, (uint16_t)ct->nparams,
                        (int32_t)t, 0, 0);
            } else {
                wv_emit(v, op, (uint16_t)ct->nparams,
                        (int32_t)t, 0, 0);
                wv_unreachable(v);
            }
            break;
        }
        case 0xd3: /* ref.eq */
            wv_pop_expect(v, WT_EQREF);
            wv_pop_expect(v, WT_EQREF);
            wv_push(v, WT_I32);
            wv_emit(v, op, 0, 0, 0, 0);
            break;
        case 0xd4: { /* ref.as_non_null */
            uint8_t t = wv_pop(v);
            if (t != WT_UNKNOWN && !wasm_is_ref(t))
                wv_fail(v, "ref.as_non_null on non-reference");
            wv_push(v, t);
            wv_emit(v, op, 0, 0, 0, 0);
            break;
        }
        case 0xd5: case 0xd6: { /* br_on_null / br_on_non_null */
            uint32_t depth = wr_u32leb(r);
            uint8_t rt;
            WCtrl *c;
            int arity;
            if (r->fail)
                break;
            rt = wv_pop(v);
            if (rt != WT_UNKNOWN && !wasm_is_ref(rt))
                wv_fail(v, "br_on_null on non-reference");
            c = wv_ctrl_at(v, (int)depth);
            if (!c)
                break;
            arity = wv_label_arity(c);
            if (op == 0xd6) {
                /* label carries [..., ref] */
                if (arity < 1) {
                    wv_fail(v, "br_on_non_null arity");
                    break;
                }
                if (rt != WT_UNKNOWN &&
                    !wasm_subtype(rt,
                        wv_label_types(c)[arity - 1]))
                    wv_fail(v, "br_on_non_null type mismatch");
                wv_pop_many(v, wv_label_types(c), arity - 1);
                wv_push_many(v, wv_label_types(c), arity - 1);
            } else {
                wv_pop_many(v, wv_label_types(c), arity);
                wv_push_many(v, wv_label_types(c), arity);
            }
            if (c->op == 0x03) {
                wv_emit(v, (uint16_t)op, (uint16_t)arity,
                        c->instr_pc + 1,
                        c->height + arity, 0);
            } else if (c->instr_pc < 0) {
                wv_emit(v, (uint16_t)op, (uint16_t)arity,
                        -2, arity, 0);
            } else {
                pc = wv_emit(v, (uint16_t)op,
                             (uint16_t)arity, -1,
                             c->height + arity, 0);
                wp_add(v, &patches, pc, c->instr_pc);
            }
            if (op == 0xd5)
                wv_push(v, rt); /* non-null fallthrough */
            break;
        }
        case 0xfb: { /* GC prefix */
            uint32_t sub = wr_u32leb(r);
            if (r->fail)
                break;
            if (sub == 20 || sub == 21 ||   /* ref.test */
                sub == 22 || sub == 23) {   /* ref.cast */
                int exact = 0;
                int64_t ht = wr_heaptype(r, &exact);
                uint8_t dst, actual;
                int cat;
                if (r->fail ||
                    wasm_fold_heaptype(m, ht, &dst)) {
                    wv_fail(v, "unsupported heap type");
                    break;
                }
                actual = wv_pop(v);
                if (actual != WT_UNKNOWN &&
                    !wasm_is_ref(actual))
                    wv_fail(v, "ref.test/cast on "
                               "non-reference");
                cat = (actual == WT_FUNCREF ||
                       actual == WT_NULLFUNCREF) ? 1 :
                      (actual == WT_EXTERNREF ||
                       actual == WT_NULLEXTERNREF) ? 2 :
                      (actual == WT_EXNREF ||
                       actual == WT_NULLEXNREF) ? 3 : 0;
                wv_push(v, sub < 22 ? WT_I32 : dst);
                pc = wv_emit(v, WOP_FB, (uint16_t)sub,
                             0, 0, (uint64_t)ht);
                v->code[pc].immhi =
                    (uint64_t)cat | ((uint64_t)exact << 8);
            } else if (sub == 24 || sub == 25) {
                /* br_on_cast / br_on_cast_fail */
                uint32_t flags = wr_u8(r);
                uint32_t depth = wr_u32leb(r);
                int src_exact = 0, dst_exact = 0;
                int64_t src_ht =
                    wr_heaptype(r, &src_exact);
                int64_t dst_ht =
                    wr_heaptype(r, &dst_exact);
                uint8_t src_t, dst_t, actual;
                WCtrl *c;
                int arity, cat;
                if (r->fail || flags > 3 ||
                    wasm_fold_heaptype(m, src_ht, &src_t) ||
                    wasm_fold_heaptype(m, dst_ht, &dst_t)) {
                    wv_fail(v, "invalid br_on_cast");
                    break;
                }
                actual = wv_pop(v);
                if (actual != WT_UNKNOWN &&
                    !wasm_is_ref(actual))
                    wv_fail(v, "br_on_cast on non-reference");
                cat = (actual == WT_FUNCREF ||
                       actual == WT_NULLFUNCREF) ? 1 :
                      (actual == WT_EXTERNREF ||
                       actual == WT_NULLEXTERNREF) ? 2 :
                      (actual == WT_EXNREF ||
                       actual == WT_NULLEXNREF) ? 3 : 0;
                c = wv_ctrl_at(v, (int)depth);
                if (!c)
                    break;
                arity = wv_label_arity(c);
                if (arity < 1) {
                    wv_fail(v, "br_on_cast arity");
                    break;
                }
                wv_pop_many(v, wv_label_types(c), arity - 1);
                wv_push_many(v, wv_label_types(c), arity - 1);
                if (c->op == 0x03) {
                    pc = wv_emit(v, WOP_FB, (uint16_t)sub,
                                 c->instr_pc + 1,
                                 c->height + arity,
                                 (uint64_t)dst_ht);
                } else if (c->instr_pc < 0) {
                    pc = wv_emit(v, WOP_FB, (uint16_t)sub,
                                 -2, arity,
                                 (uint64_t)dst_ht);
                } else {
                    pc = wv_emit(v, WOP_FB, (uint16_t)sub,
                                 -1, c->height + arity,
                                 (uint64_t)dst_ht);
                    wp_add(v, &patches, pc, c->instr_pc);
                }
                v->code[pc].immhi =
                    (uint64_t)flags | ((uint64_t)cat << 8) |
                    ((uint64_t)(uint16_t)arity << 16) |
                    ((uint64_t)dst_exact << 32);
                /* fallthrough keeps the reference */
                wv_push(v, sub == 24 ? src_t : dst_t);
            } else if (sub == 26) { /* any.convert_extern */
                wv_pop_expect(v, WT_EXTERNREF);
                wv_push(v, WT_ANYREF);
                wv_emit(v, WOP_FB, 26, 0, 0, 0);
            } else if (sub == 27) { /* extern.convert_any */
                wv_pop_expect(v, WT_ANYREF);
                wv_push(v, WT_EXTERNREF);
                wv_emit(v, WOP_FB, 27, 0, 0, 0);
            } else if (sub == 28) { /* ref.i31 */
                wv_pop_expect(v, WT_I32);
                wv_push(v, WT_I31REF);
                wv_emit(v, WOP_FB, 28, 0, 0, 0);
            } else if (sub == 29 || sub == 30) {
                /* i31.get_s / i31.get_u */
                wv_pop_expect(v, WT_I31REF);
                wv_push(v, WT_I32);
                wv_emit(v, WOP_FB, (uint16_t)sub, 0, 0, 0);
            } else if (sub <= 5) { /* struct ops */
                uint32_t t = wr_u32leb(r);
                const WasmFuncType *ct;
                if (r->fail || t >= (uint32_t)m->ntypes ||
                    m->types[t].kind != 1) {
                    wv_fail(v, "invalid struct type");
                    break;
                }
                ct = &m->types[t];
                if (sub == 0) { /* struct.new */
                    int j;
                    for (j = ct->nparams - 1; j >= 0; j--)
                        wv_pop_expect(v, wasm_storage_val(
                                             ct->params[j]));
                    wv_push(v, WT_STRUCTREF);
                    wv_emit(v, WOP_FB, 0, (int32_t)t, 0, 0);
                } else if (sub == 1) { /* new_default */
                    wv_push(v, WT_STRUCTREF);
                    wv_emit(v, WOP_FB, 1, (int32_t)t, 0, 0);
                } else {
                    uint32_t f = wr_u32leb(r);
                    if (r->fail ||
                        f >= (uint32_t)ct->nparams) {
                        wv_fail(v, "unknown field");
                        break;
                    }
                    if (sub == 5) { /* struct.set */
                        if (!ct->field_mut[f])
                            wv_fail(v, "field is immutable");
                        wv_pop_expect(v, wasm_storage_val(
                                             ct->params[f]));
                        wv_pop_expect(v, WT_STRUCTREF);
                        wv_emit(v, WOP_FB, 5, (int32_t)t,
                                (int32_t)f, 0);
                    } else { /* struct.get[_s|_u] */
                        wv_pop_expect(v, WT_STRUCTREF);
                        wv_push(v, wasm_storage_val(
                                       ct->params[f]));
                        wv_emit(v, WOP_FB, (uint16_t)sub,
                                (int32_t)t, (int32_t)f, 0);
                    }
                }
            } else if (sub == 15) { /* array.len */
                wv_pop_expect(v, WT_ARRAYREF);
                wv_push(v, WT_I32);
                wv_emit(v, WOP_FB, 15, 0, 0, 0);
            } else if (sub >= 6 && sub <= 19) {
                /* array ops */
                uint32_t t = wr_u32leb(r);
                const WasmFuncType *ct;
                uint8_t et;
                if (r->fail || t >= (uint32_t)m->ntypes ||
                    m->types[t].kind != 2) {
                    wv_fail(v, "invalid array type");
                    break;
                }
                ct = &m->types[t];
                et = wasm_storage_val(ct->params[0]);
                if (sub == 6) { /* array.new */
                    wv_pop_expect(v, WT_I32);
                    wv_pop_expect(v, et);
                    wv_push(v, WT_ARRAYREF);
                    wv_emit(v, WOP_FB, 6, (int32_t)t, 0, 0);
                } else if (sub == 7) { /* new_default */
                    wv_pop_expect(v, WT_I32);
                    wv_push(v, WT_ARRAYREF);
                    wv_emit(v, WOP_FB, 7, (int32_t)t, 0, 0);
                } else if (sub == 8) { /* new_fixed */
                    uint32_t cnt = wr_u32leb(r), j;
                    if (r->fail || cnt > 100000) {
                        wv_fail(v, "invalid array size");
                        break;
                    }
                    for (j = 0; j < cnt; j++)
                        wv_pop_expect(v, et);
                    wv_push(v, WT_ARRAYREF);
                    wv_emit(v, WOP_FB, 8, (int32_t)t,
                            (int32_t)cnt, 0);
                } else if (sub == 9 || sub == 18) {
                    /* new_data / init_data */
                    uint32_t d = wr_u32leb(r);
                    if (r->fail || !m->has_datacount ||
                        d >= m->datacount) {
                        wv_fail(v, "unknown data segment");
                        break;
                    }
                    if (wasm_is_ref(ct->params[0])) {
                        wv_fail(v, "array.new_data on "
                                   "reference element");
                        break;
                    }
                    if (sub == 9) {
                        wv_pop_expect(v, WT_I32);
                        wv_pop_expect(v, WT_I32);
                        wv_push(v, WT_ARRAYREF);
                    } else {
                        if (!ct->field_mut[0])
                            wv_fail(v, "array is immutable");
                        wv_pop_expect(v, WT_I32);
                        wv_pop_expect(v, WT_I32);
                        wv_pop_expect(v, WT_I32);
                        wv_pop_expect(v, WT_ARRAYREF);
                    }
                    wv_emit(v, WOP_FB, (uint16_t)sub,
                            (int32_t)t, (int32_t)d, 0);
                } else if (sub == 10 || sub == 19) {
                    /* new_elem / init_elem */
                    uint32_t e = wr_u32leb(r);
                    if (r->fail || e >= (uint32_t)m->nelems) {
                        wv_fail(v, "unknown elem segment");
                        break;
                    }
                    if (sub == 10) {
                        wv_pop_expect(v, WT_I32);
                        wv_pop_expect(v, WT_I32);
                        wv_push(v, WT_ARRAYREF);
                    } else {
                        if (!ct->field_mut[0])
                            wv_fail(v, "array is immutable");
                        wv_pop_expect(v, WT_I32);
                        wv_pop_expect(v, WT_I32);
                        wv_pop_expect(v, WT_I32);
                        wv_pop_expect(v, WT_ARRAYREF);
                    }
                    wv_emit(v, WOP_FB, (uint16_t)sub,
                            (int32_t)t, (int32_t)e, 0);
                } else if (sub >= 11 && sub <= 13) {
                    /* array.get[_s|_u] */
                    wv_pop_expect(v, WT_I32);
                    wv_pop_expect(v, WT_ARRAYREF);
                    wv_push(v, et);
                    wv_emit(v, WOP_FB, (uint16_t)sub,
                            (int32_t)t, 0, 0);
                } else if (sub == 14) { /* array.set */
                    if (!ct->field_mut[0])
                        wv_fail(v, "array is immutable");
                    wv_pop_expect(v, et);
                    wv_pop_expect(v, WT_I32);
                    wv_pop_expect(v, WT_ARRAYREF);
                    wv_emit(v, WOP_FB, 14, (int32_t)t, 0, 0);
                } else if (sub == 16) { /* array.fill */
                    if (!ct->field_mut[0])
                        wv_fail(v, "array is immutable");
                    wv_pop_expect(v, WT_I32);
                    wv_pop_expect(v, et);
                    wv_pop_expect(v, WT_I32);
                    wv_pop_expect(v, WT_ARRAYREF);
                    wv_emit(v, WOP_FB, 16, (int32_t)t, 0, 0);
                } else if (sub == 17) { /* array.copy */
                    uint32_t t2 = wr_u32leb(r);
                    if (r->fail ||
                        t2 >= (uint32_t)m->ntypes ||
                        m->types[t2].kind != 2) {
                        wv_fail(v, "invalid array type");
                        break;
                    }
                    if (!ct->field_mut[0])
                        wv_fail(v, "array is immutable");
                    wv_pop_expect(v, WT_I32);
                    wv_pop_expect(v, WT_I32);
                    wv_pop_expect(v, WT_ARRAYREF);
                    wv_pop_expect(v, WT_I32);
                    wv_pop_expect(v, WT_ARRAYREF);
                    wv_emit(v, WOP_FB, 17, (int32_t)t,
                            (int32_t)t2, 0);
                }
            } else {
                wv_fail(v, "unsupported GC opcode");
            }
            break;
        }
        case 0xfc: { /* misc prefix */
            uint32_t sub = wr_u32leb(r);
            if (r->fail)
                break;
            if (sub <= 7) { /* saturating truncation */
                static const uint8_t sig[8][2] = {
                    {WT_F32,WT_I32},{WT_F32,WT_I32},
                    {WT_F64,WT_I32},{WT_F64,WT_I32},
                    {WT_F32,WT_I64},{WT_F32,WT_I64},
                    {WT_F64,WT_I64},{WT_F64,WT_I64}
                };
                wv_pop_expect(v, sig[sub][0]);
                wv_push(v, sig[sub][1]);
                wv_emit(v, WOP_FC, (uint16_t)sub, 0, 0, 0);
            } else if (sub == 8) { /* memory.init */
                uint32_t d = wr_u32leb(r);
                uint32_t mem = wr_u32leb(r);
                if (r->fail)
                    break;
                if (!m->has_datacount) {
                    wv_fail(v, "data count section required");
                    break;
                }
                if (d >= m->datacount) {
                    wv_fail(v, "unknown data segment");
                    break;
                }
                if (mem != 0 || m->nmems == 0) {
                    wv_fail(v, "unknown memory");
                    break;
                }
                wv_pop_expect(v, WT_I32);
                wv_pop_expect(v, WT_I32);
                wv_pop_expect(v, WT_I32);
                wv_emit(v, WOP_FC, 8, (int32_t)d, 0, 0);
            } else if (sub == 9) { /* data.drop */
                uint32_t d = wr_u32leb(r);
                if (r->fail)
                    break;
                if (!m->has_datacount) {
                    wv_fail(v, "data count section required");
                    break;
                }
                if (d >= m->datacount) {
                    wv_fail(v, "unknown data segment");
                    break;
                }
                wv_emit(v, WOP_FC, 9, (int32_t)d, 0, 0);
            } else if (sub == 10) { /* memory.copy */
                uint32_t dst = wr_u32leb(r);
                uint32_t src = wr_u32leb(r);
                if (r->fail)
                    break;
                if (dst != 0 || src != 0 || m->nmems == 0) {
                    wv_fail(v, "unknown memory");
                    break;
                }
                wv_pop_expect(v, WT_I32);
                wv_pop_expect(v, WT_I32);
                wv_pop_expect(v, WT_I32);
                wv_emit(v, WOP_FC, 10, 0, 0, 0);
            } else if (sub == 11) { /* memory.fill */
                uint32_t mem = wr_u32leb(r);
                if (r->fail)
                    break;
                if (mem != 0 || m->nmems == 0) {
                    wv_fail(v, "unknown memory");
                    break;
                }
                wv_pop_expect(v, WT_I32);
                wv_pop_expect(v, WT_I32);
                wv_pop_expect(v, WT_I32);
                wv_emit(v, WOP_FC, 11, 0, 0, 0);
            } else if (sub == 12) { /* table.init */
                uint32_t e = wr_u32leb(r);
                uint32_t t = wr_u32leb(r);
                if (r->fail)
                    break;
                if (e >= (uint32_t)m->nelems) {
                    wv_fail(v, "unknown elem segment");
                    break;
                }
                if (t >= (uint32_t)m->ntables) {
                    wv_fail(v, "unknown table");
                    break;
                }
                {
                    uint8_t et;
                    if ((int)t < m->nimp_tables) {
                        int seen = -1, j;
                        et = 0;
                        for (j = 0; j < m->nimports; j++)
                            if (m->imports[j].kind == 1 &&
                                ++seen == (int)t)
                                et = m->imports[j].elem_type;
                    } else
                        et = m->def_tables[t - m->nimp_tables]
                                 .elem_type;
                    if (!wasm_subtype(m->elems[e].elem_type, et)) {
                        wv_fail(v, "elem segment type mismatch");
                        break;
                    }
                }
                wv_pop_expect(v, WT_I32);
                wv_pop_expect(v, WT_I32);
                wv_pop_expect(v, WT_I32);
                wv_emit(v, WOP_FC, 12, (int32_t)e, (int32_t)t, 0);
            } else if (sub == 13) { /* elem.drop */
                uint32_t e = wr_u32leb(r);
                if (r->fail)
                    break;
                if (e >= (uint32_t)m->nelems) {
                    wv_fail(v, "unknown elem segment");
                    break;
                }
                wv_emit(v, WOP_FC, 13, (int32_t)e, 0, 0);
            } else if (sub == 14) { /* table.copy */
                uint32_t dst = wr_u32leb(r);
                uint32_t src = wr_u32leb(r);
                uint8_t etd, ets;
                if (r->fail)
                    break;
                if (dst >= (uint32_t)m->ntables ||
                    src >= (uint32_t)m->ntables) {
                    wv_fail(v, "unknown table");
                    break;
                }
                {
                    int idxs[2], k;
                    uint8_t ets2[2];
                    idxs[0] = (int)dst; idxs[1] = (int)src;
                    for (k = 0; k < 2; k++) {
                        int t = idxs[k];
                        if (t < m->nimp_tables) {
                            int seen = -1, j;
                            ets2[k] = 0;
                            for (j = 0; j < m->nimports; j++)
                                if (m->imports[j].kind == 1 &&
                                    ++seen == t)
                                    ets2[k] =
                                        m->imports[j].elem_type;
                        } else
                            ets2[k] =
                                m->def_tables[t - m->nimp_tables]
                                    .elem_type;
                    }
                    etd = ets2[0]; ets = ets2[1];
                }
                if (etd != ets) {
                    wv_fail(v, "table type mismatch");
                    break;
                }
                wv_pop_expect(v, WT_I32);
                wv_pop_expect(v, WT_I32);
                wv_pop_expect(v, WT_I32);
                wv_emit(v, WOP_FC, 14, (int32_t)dst,
                        (int32_t)src, 0);
            } else if (sub == 15 || sub == 16 || sub == 17) {
                /* table grow/size/fill */
                uint32_t t = wr_u32leb(r);
                uint8_t et;
                if (r->fail)
                    break;
                if (t >= (uint32_t)m->ntables) {
                    wv_fail(v, "unknown table");
                    break;
                }
                if ((int)t < m->nimp_tables) {
                    int seen = -1, j;
                    et = 0;
                    for (j = 0; j < m->nimports; j++)
                        if (m->imports[j].kind == 1 &&
                            ++seen == (int)t)
                            et = m->imports[j].elem_type;
                } else
                    et = m->def_tables[t - m->nimp_tables]
                             .elem_type;
                if (sub == 15) {
                    wv_pop_expect(v, WT_I32);
                    wv_pop_expect(v, et);
                    wv_push(v, WT_I32);
                } else if (sub == 16) {
                    wv_push(v, WT_I32);
                } else {
                    wv_pop_expect(v, WT_I32);
                    wv_pop_expect(v, et);
                    wv_pop_expect(v, WT_I32);
                }
                wv_emit(v, WOP_FC, (uint16_t)sub, (int32_t)t,
                        0, 0);
            } else {
                wv_fail(v, "unsupported misc opcode");
            }
            break;
        }
        case 0xfd: case 0xfe: { /* SIMD / atomics */
            uint32_t sub = wr_u32leb(r);
            uint8_t ins[3], out;
            int memsize, lane_max = -1, i;
            uint64_t imm = 0, immhi = 0;
            int32_t lane = 0;
            if (r->fail)
                break;
            if (op == 0xfd) {
                if (!wasm_simd_info(sub, ins, &out,
                                    &memsize, &lane_max)) {
                    wv_fail(v, "unsupported SIMD opcode");
                    break;
                }
            } else {
                if (!wasm_atomic_info(sub, ins, &out,
                                      &memsize)) {
                    wv_fail(v, "unsupported atomic opcode");
                    break;
                }
                if (sub == 3) {   /* fence: flags byte */
                    if (wr_u8(r) != 0 || r->fail) {
                        wv_fail(v, "invalid atomic fence");
                        break;
                    }
                    wv_emit(v, WOP_FE, 3, 0, 0, 0);
                    break;
                }
            }
            if (memsize >= 0) {
                uint32_t align = wr_u32leb(r);
                uint32_t memidx = 0;
                uint64_t offset;
                if (r->fail)
                    break;
                if (align & 0x40u) {
                    memidx = wr_u32leb(r);
                    align &= ~0x40u;
                    if (r->fail)
                        break;
                }
                offset = wr_u64leb(r);
                if (r->fail)
                    break;
                if (memidx != 0 || m->nmems == 0) {
                    wv_fail(v, "unknown memory");
                    break;
                }
                if (op == 0xfe) {
                    if ((int)align != wasm_log2i(memsize)) {
                        wv_fail(v,
                            "atomic alignment must be natural");
                        break;
                    }
                } else if (align > 63 ||
                           (int)align > wasm_log2i(memsize)) {
                    wv_fail(v, "alignment too large");
                    break;
                }
                if (offset > 0xffffffffu) {
                    wv_fail(v, "offset out of range");
                    break;
                }
                imm = offset;
            }
            if (op == 0xfd && sub == 12) {  /* v128.const */
                for (i = 0; i < 8; i++)
                    imm |= (uint64_t)wr_u8(r) << (8 * i);
                for (i = 0; i < 8; i++)
                    immhi |= (uint64_t)wr_u8(r) << (8 * i);
                if (r->fail)
                    break;
            } else if (op == 0xfd && sub == 13) {
                for (i = 0; i < 8; i++) {
                    uint32_t l = wr_u8(r);
                    if (l >= 32)
                        wv_fail(v, "shuffle lane out of range");
                    imm |= (uint64_t)l << (8 * i);
                }
                for (i = 0; i < 8; i++) {
                    uint32_t l = wr_u8(r);
                    if (l >= 32)
                        wv_fail(v, "shuffle lane out of range");
                    immhi |= (uint64_t)l << (8 * i);
                }
                if (r->fail || v->fail)
                    break;
            } else if (lane_max >= 0) {
                lane = (int32_t)wr_u8(r);
                if (r->fail || lane >= lane_max) {
                    wv_fail(v, "lane index out of range");
                    break;
                }
            }
            for (i = 2; i >= 0; i--)
                if (ins[i])
                    wv_pop_expect(v, ins[i]);
            if (out)
                wv_push(v, out);
            pc = wv_emit(v, op == 0xfd ? WOP_FD : WOP_FE,
                         (uint16_t)sub, lane, 0, imm);
            v->code[pc].immhi = immhi;
            break;
        }
        default: {
            int is_load, size, sign;
            uint8_t mt, in1, in2, out;
            if (wasm_memop_info((int)op, &is_load, &mt,
                                &size, &sign)) {
                uint32_t align = wr_u32leb(r);
                uint32_t memidx = 0;
                uint64_t offset;
                if (r->fail)
                    break;
                if (align & 0x40u) {
                    memidx = wr_u32leb(r);
                    align &= ~0x40u;
                    if (r->fail)
                        break;
                }
                offset = wr_u64leb(r);
                if (r->fail)
                    break;
                if (memidx != 0 || m->nmems == 0) {
                    wv_fail(v, "unknown memory");
                    break;
                }
                if (align > 63 ||
                    (int)align > wasm_log2i(size)) {
                    wv_fail(v, "alignment too large");
                    break;
                }
                if (offset > 0xffffffffu) {
                    wv_fail(v, "offset out of range");
                    break;
                }
                if (is_load) {
                    wv_pop_expect(v, WT_I32);
                    wv_push(v, mt);
                } else {
                    wv_pop_expect(v, mt);
                    wv_pop_expect(v, WT_I32);
                }
                wv_emit(v, (uint16_t)op, 0, 0, 0, offset);
            } else if (wasm_numop_sig((int)op, &in1, &in2,
                                      &out)) {
                if (in2)
                    wv_pop_expect(v, in2);
                wv_pop_expect(v, in1);
                wv_push(v, out);
                wv_emit(v, (uint16_t)op, 0, 0, 0, 0);
            } else {
                wv_fail(v, "unsupported opcode");
            }
            break;
        }
        }
    }
    if (r->fail && !v->fail)
        wv_fail(v, "malformed function body");
    if (!done && !v->fail)
        wv_fail(v, "missing end opcode");
    if (v->fail) {
        wasm_err_set(err, WASM_ERR_COMPILE, v->errmsg);
        free(v->vals);
        free(v->ctrl);
        free(v->code);
        free(v->br_pool);
        free(patches.items);
        free(v);
        return -1;
    }
    fn->code = v->code;
    fn->ncode = v->ncode;
    fn->br_pool = v->br_pool;
    fn->br_pool_len = v->br_pool_len;
    fn->max_stack = v->max_height + 8;
    free(v->vals);
    free(v->ctrl);
    free(patches.items);
    free(v);
    return 0;
}

/* ---------- module parser ---------- */
typedef struct {
    WasmModule *m;
    WasmError *err;
    int fail;
} WParse;

static void wp_fail(WParse *p, const char *msg)
{
    if (!p->fail) {
        p->fail = 1;
        wasm_err_set(p->err, WASM_ERR_COMPILE, msg);
    }
}
static uint32_t wp_count(WParse *p, WReader *r, const char *what)
{
    uint32_t n = wr_u32leb(r);
    if (r->fail) {
        wp_fail(p, "malformed module");
        return 0;
    }
    if (n > (1u << 20) ||
        (uint64_t)n > (uint64_t)(r->end - r->p) + 1) {
        (void)what;
        wp_fail(p, "section size mismatch");
        return 0;
    }
    return n;
}
/* heap type -> folded ref type: concrete types fold by
 * target kind (struct/array/func); abstract heap types
 * map to their shorthand ref type.  Returns 0 ok. */
static int wasm_fold_heaptype(WasmModule *m, int64_t ht,
                              uint8_t *out)
{
    if (ht >= 0) {
        if (ht >= m->ntypes)
            return -1;
        *out = m->types[ht].kind == 1 ? WT_STRUCTREF :
               m->types[ht].kind == 2 ? WT_ARRAYREF :
                                        WT_FUNCREF;
        return 0;
    }
    switch ((int)ht) {
    case -16: *out = WT_FUNCREF; return 0;
    case -17: *out = WT_EXTERNREF; return 0;
    case -18: *out = WT_ANYREF; return 0;
    case -19: *out = WT_EQREF; return 0;
    case -20: *out = WT_I31REF; return 0;
    case -21: *out = WT_STRUCTREF; return 0;
    case -22: *out = WT_ARRAYREF; return 0;
    case -23: *out = WT_EXNREF; return 0;
    case -15: *out = WT_NULLREF; return 0;
    case -14: *out = WT_NULLEXTERNREF; return 0;
    case -13: *out = WT_NULLFUNCREF; return 0;
    case -12: *out = WT_NULLEXNREF; return 0;
    default: return -1;
    }
}
static int wp_heaptype(WParse *p, WReader *r, uint8_t *out)
{
    int64_t ht = wr_heaptype(r, 0);
    if (r->fail || wasm_fold_heaptype(p->m, ht, out)) {
        wp_fail(p, "unsupported heap type");
        return -1;
    }
    return 0;
}
static int wp_valtype(WParse *p, WReader *r, uint8_t *out);
static int wp_storagetype(WParse *p, WReader *r,
                          uint8_t *out, uint8_t *mut)
{
    uint32_t t = wr_u8(r);
    if (r->fail) {
        wp_fail(p, "invalid storage type");
        return -1;
    }
    if (t == WT_I8 || t == WT_I16) {
        *out = (uint8_t)t;
    } else {
        /* rewind one byte and read as value type */
        r->p--;
        if (wp_valtype(p, r, out))
            return -1;
    }
    *mut = (uint8_t)wr_u8(r);
    if (r->fail || *mut > 1) {
        wp_fail(p, "invalid field mutability");
        return -1;
    }
    return 0;
}
static int wp_valtype(WParse *p, WReader *r, uint8_t *out)
{
    uint32_t t = wr_u8(r);
    if (r->fail) {
        wp_fail(p, "invalid value type");
        return -1;
    }
    if (t == 0x63 || t == 0x64) /* (ref null ht) / (ref ht) */
        return wp_heaptype(p, r, out);
    if (!wasm_is_valtype((uint8_t)t)) {
        wp_fail(p, "invalid value type");
        return -1;
    }
    *out = (uint8_t)t;
    return 0;
}
static int wp_limits(WParse *p, WReader *r, uint32_t *min,
                     uint32_t *max, int *has_max, int is_mem,
                     int *shared)
{
    uint32_t flags = wr_u32leb(r);
    if (shared)
        *shared = 0;
    if (r->fail || flags > 5) {
        wp_fail(p, "invalid limits flags");
        return -1;
    }
    if ((flags & 2) && !is_mem) {
        wp_fail(p, "invalid limits flags");
        return -1;
    }
    if (flags & 4) {
        wp_fail(p, "64-bit limits not supported");
        return -1;
    }
    *min = wr_u32leb(r);
    *has_max = (flags & 1) != 0;
    if (shared)
        *shared = (flags & 2) != 0;
    if ((flags & 2) && !*has_max) {
        wp_fail(p, "shared memory must have maximum");
        return -1;
    }
    *max = *has_max ? wr_u32leb(r) : 0;
    if (r->fail) {
        wp_fail(p, "malformed limits");
        return -1;
    }
    if (*has_max && *min > *max) {
        wp_fail(p, "limits min greater than max");
        return -1;
    }
    if (is_mem && (*min > 65536u ||
                   (*has_max && *max > 65536u))) {
        wp_fail(p, "memory size too large");
        return -1;
    }
    return 0;
}
/* const expr: returns index into m->const_exprs or -1.
 * expect = required type or 0 for any.  Extended-const
 * i32/i64 add/sub/mul supported; global.get may reference
 * imported or earlier defined immutable globals. */
static int wp_const_expr(WParse *p, WReader *r, uint8_t expect)
{
    WasmModule *m = p->m;
    uint8_t stack[64];
    int sp = 0, nops = 0;
    struct { uint8_t op; uint64_t v; uint64_t vhi;
             int index; } ops[64];
    for (;;) {
        uint32_t op = wr_u8(r);
        if (r->fail) {
            wp_fail(p, "malformed constant expression");
            return -1;
        }
        if (op == 0x0b)
            break;
        if (nops >= 64) {
            wp_fail(p, "constant expression too long");
            return -1;
        }
        ops[nops].op = (uint8_t)op;
        ops[nops].v = 0;
        ops[nops].vhi = 0;
        ops[nops].index = -1;
        switch (op) {
        case 0x41:
            ops[nops].v = (uint64_t)(uint32_t)wr_sleb(r, 32);
            stack[sp++] = WT_I32;
            break;
        case 0x42:
            ops[nops].v = (uint64_t)wr_sleb(r, 64);
            stack[sp++] = WT_I64;
            break;
        case 0x43: {
            uint32_t u = 0;
            int i;
            for (i = 0; i < 4; i++)
                u |= wr_u8(r) << (8 * i);
            ops[nops].v = u;
            stack[sp++] = WT_F32;
            break;
        }
        case 0x44: {
            uint64_t u = 0;
            int i;
            for (i = 0; i < 8; i++)
                u |= (uint64_t)wr_u8(r) << (8 * i);
            ops[nops].v = u;
            stack[sp++] = WT_F64;
            break;
        }
        case 0x23: { /* global.get */
            uint32_t i = wr_u32leb(r);
            uint8_t gt = 0;
            int mut = 1, seen = -1, j;
            if (r->fail ||
                i >= (uint32_t)(m->nimp_globals +
                                m->ndef_globals)) {
                wp_fail(p, "unknown global");
                return -1;
            }
            if ((int)i < m->nimp_globals) {
                for (j = 0; j < m->nimports; j++)
                    if (m->imports[j].kind == 3 &&
                        ++seen == (int)i) {
                        gt = m->imports[j].gtype;
                        mut = m->imports[j].gmut;
                    }
            } else {
                gt = m->def_globals[i - m->nimp_globals].type;
                mut = m->def_globals[i - m->nimp_globals].mut;
            }
            if (mut) {
                wp_fail(p, "constant expression global mutable");
                return -1;
            }
            ops[nops].index = (int)i;
            stack[sp++] = gt;
            break;
        }
        case 0xd0: { /* ref.null */
            uint8_t t;
            if (wp_heaptype(p, r, &t))
                return -1;
            stack[sp++] = t;
            break;
        }
        case 0xfd: { /* v128.const */
            uint32_t sub = wr_u32leb(r);
            int i;
            if (r->fail || sub != 12) {
                wp_fail(p, "invalid constant expression");
                return -1;
            }
            for (i = 0; i < 8; i++)
                ops[nops].v |= (uint64_t)wr_u8(r) << (8 * i);
            for (i = 0; i < 8; i++)
                ops[nops].vhi |= (uint64_t)wr_u8(r) << (8 * i);
            if (r->fail) {
                wp_fail(p, "malformed constant expression");
                return -1;
            }
            stack[sp++] = WT_V128;
            break;
        }
        case 0xd2: { /* ref.func */
            uint32_t f = wr_u32leb(r);
            if (r->fail) {
                wp_fail(p, "malformed constant expression");
                return -1;
            }
            ops[nops].index = (int)f;
            stack[sp++] = WT_FUNCREF;
            break;
        }
        case 0x6a: case 0x6b: case 0x6c:   /* i32 add/sub/mul */
        case 0x7c: case 0x7d: case 0x7e: { /* i64 add/sub/mul */
            uint8_t t = op < 0x70 ? WT_I32 : WT_I64;
            if (sp < 2 || stack[sp - 1] != t ||
                stack[sp - 2] != t) {
                wp_fail(p, "constant expression type mismatch");
                return -1;
            }
            sp--;
            break;
        }
        case 0xfb: { /* GC const ops */
            uint32_t sub = wr_u32leb(r);
            if (r->fail) {
                wp_fail(p, "malformed constant expression");
                return -1;
            }
            ops[nops].v = sub;
            if (sub == 0 || sub == 1) { /* struct.new[_default] */
                uint32_t t = wr_u32leb(r);
                const WasmFuncType *ct;
                int j;
                if (r->fail || t >= (uint32_t)m->ntypes ||
                    m->types[t].kind != 1) {
                    wp_fail(p, "invalid struct type");
                    return -1;
                }
                ct = &m->types[t];
                ops[nops].index = (int)t;
                if (sub == 0) {
                    if (sp < ct->nparams) {
                        wp_fail(p,
                            "constant expression type mismatch");
                        return -1;
                    }
                    for (j = ct->nparams - 1; j >= 0; j--)
                        if (!wasm_subtype(
                                stack[--sp],
                                wasm_storage_val(
                                    ct->params[j]))) {
                            wp_fail(p, "constant expression "
                                       "type mismatch");
                            return -1;
                        }
                }
                stack[sp++] = WT_STRUCTREF;
            } else if (sub == 8) { /* array.new_fixed */
                uint32_t t = wr_u32leb(r);
                uint32_t cnt = wr_u32leb(r);
                const WasmFuncType *ct;
                uint32_t j;
                if (r->fail || t >= (uint32_t)m->ntypes ||
                    m->types[t].kind != 2 || cnt > 60) {
                    wp_fail(p, "invalid array type");
                    return -1;
                }
                ct = &m->types[t];
                ops[nops].index = (int)t;
                ops[nops].vhi = cnt;
                if (sp < (int)cnt) {
                    wp_fail(p,
                        "constant expression type mismatch");
                    return -1;
                }
                for (j = 0; j < cnt; j++)
                    if (!wasm_subtype(
                            stack[--sp],
                            wasm_storage_val(ct->params[0]))) {
                        wp_fail(p, "constant expression "
                                   "type mismatch");
                        return -1;
                    }
                stack[sp++] = WT_ARRAYREF;
            } else if (sub == 6 || sub == 7) {
                /* array.new / array.new_default */
                uint32_t t = wr_u32leb(r);
                const WasmFuncType *ct;
                if (r->fail || t >= (uint32_t)m->ntypes ||
                    m->types[t].kind != 2) {
                    wp_fail(p, "invalid array type");
                    return -1;
                }
                ct = &m->types[t];
                ops[nops].index = (int)t;
                if (sp < 1 || stack[sp - 1] != WT_I32) {
                    wp_fail(p,
                        "constant expression type mismatch");
                    return -1;
                }
                sp--;
                if (sub == 6) {
                    if (sp < 1 || !wasm_subtype(
                            stack[sp - 1],
                            wasm_storage_val(ct->params[0]))) {
                        wp_fail(p, "constant expression "
                                   "type mismatch");
                        return -1;
                    }
                    sp--;
                }
                stack[sp++] = WT_ARRAYREF;
            } else if (sub == 28) { /* ref.i31 */
                if (sp < 1 || stack[sp - 1] != WT_I32) {
                    wp_fail(p,
                        "constant expression type mismatch");
                    return -1;
                }
                stack[sp - 1] = WT_I31REF;
            } else if (sub == 26) { /* any.convert_extern */
                if (sp < 1 ||
                    !wasm_subtype(stack[sp - 1], WT_EXTERNREF)) {
                    wp_fail(p,
                        "constant expression type mismatch");
                    return -1;
                }
                stack[sp - 1] = WT_ANYREF;
            } else if (sub == 27) { /* extern.convert_any */
                if (sp < 1 ||
                    !wasm_subtype(stack[sp - 1], WT_ANYREF)) {
                    wp_fail(p,
                        "constant expression type mismatch");
                    return -1;
                }
                stack[sp - 1] = WT_EXTERNREF;
            } else {
                wp_fail(p, "invalid constant expression");
                return -1;
            }
            break;
        }
        default:
            wp_fail(p, "invalid constant expression");
            return -1;
        }
        if (r->fail) {
            wp_fail(p, "malformed constant expression");
            return -1;
        }
        nops++;
    }
    if (sp != 1) {
        wp_fail(p, "constant expression type mismatch");
        return -1;
    }
    if (expect && !wasm_subtype(stack[0], expect)) {
        wp_fail(p, "constant expression type mismatch");
        return -1;
    }
    {
        int idx = m->nconst_exprs, i;
        void *np = realloc(m->const_exprs,
                           (size_t)(idx + 1) *
                               sizeof(*m->const_exprs));
        if (!np) {
            wp_fail(p, "out of memory");
            return -1;
        }
        m->const_exprs = np;
        memset(&m->const_exprs[idx], 0,
               sizeof m->const_exprs[idx]);
        m->const_exprs[idx].type = stack[0];
        m->const_exprs[idx].nops = nops;
        for (i = 0; i < nops; i++) {
            m->const_exprs[idx].ops[i].op = ops[i].op;
            m->const_exprs[idx].ops[i].v = ops[i].v;
            m->const_exprs[idx].ops[i].vhi = ops[i].vhi;
            m->const_exprs[idx].ops[i].index = ops[i].index;
        }
        if (nops == 1) {
            m->const_exprs[idx].v = ops[0].v;
            m->const_exprs[idx].vhi = ops[0].vhi;
            m->const_exprs[idx].index = ops[0].index;
            m->const_exprs[idx].kind =
                ops[0].op == 0x23 ? 1 :
                ops[0].op == 0xd2 ? 2 :
                ops[0].op == 0xd0 ? 3 : 0;
        }
        m->nconst_exprs++;
        return idx;
    }
}

/* ---- type section: rec/sub/struct/array/func ----
 * Two passes: a scan pass records each type's kind
 * (concrete heap types fold by target kind, and a
 * rec group may forward-reference its own members),
 * then the parse pass fills the definitions. */
static int wp_skip_valtype(WReader *r)
{
    uint32_t t = wr_u8(r);
    if (r->fail)
        return -1;
    if (t == 0x63 || t == 0x64)
        (void)wr_heaptype(r, 0);
    return r->fail ? -1 : 0;
}
static int wp_skip_fieldtype(WReader *r)
{
    uint32_t t = wr_u8(r);
    if (r->fail)
        return -1;
    if (t != WT_I8 && t != WT_I16) {
        r->p--;
        if (wp_skip_valtype(r))
            return -1;
    }
    (void)wr_u8(r); /* mutability */
    return r->fail ? -1 : 0;
}
/* scan one subtype; returns kind 0/1/2 or -1 */
static int wp_scan_subtype(WReader *r)
{
    uint32_t form = wr_u8(r), n, i;
    if (r->fail)
        return -1;
    if (form == 0x50 || form == 0x4f) { /* sub [final] */
        n = wr_u32leb(r);
        if (r->fail || n > 1024)
            return -1;
        for (i = 0; i < n; i++)
            (void)wr_u32leb(r);
        if (r->fail)
            return -1;
        form = wr_u8(r);
        if (r->fail)
            return -1;
    }
    if (form == 0x5f) { /* struct */
        n = wr_u32leb(r);
        if (r->fail || n > 100000)
            return -1;
        for (i = 0; i < n; i++)
            if (wp_skip_fieldtype(r))
                return -1;
        return 1;
    }
    if (form == 0x5e) { /* array */
        return wp_skip_fieldtype(r) ? -1 : 2;
    }
    if (form == 0x60) { /* func */
        int k;
        for (k = 0; k < 2; k++) {
            n = wr_u32leb(r);
            if (r->fail || n > 100000)
                return -1;
            for (i = 0; i < n; i++)
                if (wp_skip_valtype(r))
                    return -1;
        }
        return 0;
    }
    return -1;
}
/* parse one subtype into m->types[idx] (kind preset) */
static int wp_parse_subtype(WParse *p, WReader *r, int idx)
{
    WasmFuncType *t = &p->m->types[idx];
    uint32_t form = wr_u8(r), n, i;
    t->super_idx = -1;
    if (r->fail) {
        wp_fail(p, "malformed type");
        return -1;
    }
    if (form == 0x50 || form == 0x4f) {
        n = wr_u32leb(r);
        if (r->fail || n > 1024) {
            wp_fail(p, "malformed subtype");
            return -1;
        }
        for (i = 0; i < n; i++) {
            uint32_t sup = wr_u32leb(r);
            if (r->fail || sup >= (uint32_t)p->m->ntypes) {
                wp_fail(p, "unknown supertype");
                return -1;
            }
            if (i == 0)
                t->super_idx = (int)sup;
        }
        form = wr_u8(r);
        if (r->fail) {
            wp_fail(p, "malformed type");
            return -1;
        }
    }
    if (form == 0x5f) { /* struct */
        n = wp_count(p, r, "fields");
        if (p->fail)
            return -1;
        if (n > 10000) {
            wp_fail(p, "too many fields");
            return -1;
        }
        t->params = (uint8_t *)wasm_calloc(n, 1);
        t->field_mut = (uint8_t *)wasm_calloc(n, 1);
        t->nparams = (int)n;
        if (n && (!t->params || !t->field_mut)) {
            wp_fail(p, "out of memory");
            return -1;
        }
        for (i = 0; i < n; i++)
            if (wp_storagetype(p, r, &t->params[i],
                               &t->field_mut[i]))
                return -1;
        return 0;
    }
    if (form == 0x5e) { /* array */
        t->params = (uint8_t *)wasm_calloc(1, 1);
        t->field_mut = (uint8_t *)wasm_calloc(1, 1);
        t->nparams = 1;
        if (!t->params || !t->field_mut) {
            wp_fail(p, "out of memory");
            return -1;
        }
        return wp_storagetype(p, r, &t->params[0],
                              &t->field_mut[0]);
    }
    if (form == 0x60) { /* func */
        uint32_t np_, nr, j;
        np_ = wp_count(p, r, "params");
        if (p->fail)
            return -1;
        if (np_ > 10000) {
            wp_fail(p, "too many params");
            return -1;
        }
        t->params = (uint8_t *)wasm_calloc(np_, 1);
        t->nparams = (int)np_;
        for (j = 0; j < np_; j++)
            if (wp_valtype(p, r, &t->params[j]))
                return -1;
        nr = wp_count(p, r, "results");
        if (p->fail)
            return -1;
        if (nr > 10000) {
            wp_fail(p, "too many results");
            return -1;
        }
        t->results = (uint8_t *)wasm_calloc(nr, 1);
        t->nresults = (int)nr;
        for (j = 0; j < nr; j++)
            if (wp_valtype(p, r, &t->results[j]))
                return -1;
        return 0;
    }
    wp_fail(p, "unsupported type form");
    return -1;
}

static WasmModule *wasm_module_compile(const uint8_t *bytes,
                                       uint32_t len,
                                       uint32_t max_pages,
                                       WasmError *err)
{
    WParse p;
    WasmModule *m;
    WReader r;
    int last_rank = 0;
    static const int rank_of[14] = {
        0, 1, 2, 4, 5, 6, 8, 9, 10, 11, 13, 14, 12, 7
    };
    if (len > (8u << 20)) {
        wasm_err_set(err, WASM_ERR_COMPILE,
                     "module too large");
        return 0;
    }
    m = (WasmModule *)wasm_calloc(1, sizeof *m);
    if (!m) {
        wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
        return 0;
    }
    m->ref = 1;
    m->start_func = -1;
    m->max_pages = max_pages ? max_pages : 65536u;
    m->bytes = (uint8_t *)malloc(len ? len : 1);
    if (!m->bytes) {
        free(m);
        wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
        return 0;
    }
    memcpy(m->bytes, bytes, len);
    m->len = len;
    p.m = m;
    p.err = err;
    p.fail = 0;
    r.p = m->bytes;
    r.end = m->bytes + len;
    r.fail = 0;
    if (len < 8 || memcmp(r.p, "\0asm", 4) != 0 ||
        r.p[4] != 1 || r.p[5] != 0 || r.p[6] != 0 ||
        r.p[7] != 0) {
        wasm_err_set(err, WASM_ERR_COMPILE,
                     "malformed module: bad magic or version");
        wasm_module_free(m);
        return 0;
    }
    r.p += 8;
    while (r.p < r.end && !p.fail) {
        uint32_t id = wr_u8(&r);
        uint32_t size = wr_u32leb(&r);
        WReader s;
        if (r.fail || id > 13 ||
            (uint64_t)size > (uint64_t)(r.end - r.p)) {
            wp_fail(&p, "malformed section");
            break;
        }
        s.p = r.p;
        s.end = r.p + size;
        s.fail = 0;
        r.p += size;
        if (id != 0) {
            if (rank_of[id] <= last_rank) {
                wp_fail(&p, "section out of order");
                break;
            }
            last_rank = rank_of[id];
        }
        switch (id) {
        case 0: { /* custom */
            char *name = wr_name(&s);
            if (s.fail) {
                free(name);
                wp_fail(&p, "malformed custom section");
                break;
            }
            {
                void *np = realloc(
                    m->customs,
                    (size_t)(m->ncustoms + 1) *
                        sizeof(*m->customs));
                if (!np) {
                    free(name);
                    wp_fail(&p, "out of memory");
                    break;
                }
                m->customs = np;
                m->customs[m->ncustoms].name = name;
                m->customs[m->ncustoms].data = s.p;
                m->customs[m->ncustoms].len =
                    (uint32_t)(s.end - s.p);
                m->ncustoms++;
            }
            s.p = s.end;
            break;
        }
        case 1: { /* types (rec/sub/struct/array/func) */
            uint32_t n = wp_count(&p, &s, "types"), i;
            WReader scan = s;
            int total = 0, idx;
            int *kinds = 0;
            if (p.fail) break;
            /* scan pass: count + kinds */
            for (i = 0; i < n && !scan.fail; i++) {
                WReader save = scan;
                if (wr_u8(&scan) == 0x4e) { /* rec group */
                    uint32_t cnt = wr_u32leb(&scan), j;
                    if (scan.fail || cnt > 100000)
                        break;
                    for (j = 0; j < cnt; j++) {
                        int k = wp_scan_subtype(&scan);
                        if (k < 0) { scan.fail = 1; break; }
                        kinds = (int *)realloc(
                            kinds, (size_t)(total + 1) *
                                       sizeof(int));
                        if (!kinds) { scan.fail = 1; break; }
                        kinds[total++] = k;
                    }
                } else {
                    int k;
                    scan = save;
                    k = wp_scan_subtype(&scan);
                    if (k < 0) { scan.fail = 1; break; }
                    kinds = (int *)realloc(
                        kinds, (size_t)(total + 1) *
                                   sizeof(int));
                    if (!kinds) { scan.fail = 1; break; }
                    kinds[total++] = k;
                }
            }
            if (scan.fail) {
                free(kinds);
                wp_fail(&p, "malformed type section");
                break;
            }
            m->types = (WasmFuncType *)wasm_calloc(
                total, sizeof(WasmFuncType));
            if (!m->types && total) {
                free(kinds);
                wp_fail(&p, "out of memory");
                break;
            }
            m->ntypes = total;
            for (idx = 0; idx < total; idx++) {
                m->types[idx].kind = kinds[idx];
                m->types[idx].super_idx = -1;
            }
            free(kinds);
            idx = 0;
            for (i = 0; i < n && !p.fail; i++) {
                WReader save = s;
                if (wr_u8(&s) == 0x4e) {
                    uint32_t cnt = wr_u32leb(&s), j;
                    if (s.fail) {
                        wp_fail(&p, "malformed rec group");
                        break;
                    }
                    for (j = 0; j < cnt && !p.fail; j++)
                        wp_parse_subtype(&p, &s, idx++);
                } else {
                    s = save;
                    wp_parse_subtype(&p, &s, idx++);
                }
            }
            break;
        }
        case 2: { /* imports */
            uint32_t n = wp_count(&p, &s, "imports"), i;
            if (p.fail) break;
            m->imports = (WasmImport *)wasm_calloc(
                n, sizeof(WasmImport));
            if (!m->imports) { wp_fail(&p, "out of memory"); break; }
            m->nimports = (int)n;
            for (i = 0; i < n && !p.fail; i++) {
                WasmImport *im = &m->imports[i];
                im->module = wr_name(&s);
                im->name = wr_name(&s);
                if (s.fail || !im->module || !im->name) {
                    wp_fail(&p, "malformed import");
                    break;
                }
                im->kind = (int)wr_u8(&s);
                switch (im->kind) {
                case 0: {
                    uint32_t t = wr_u32leb(&s);
                    if (s.fail || t >= (uint32_t)m->ntypes ||
                        m->types[t].kind != 0) {
                        wp_fail(&p, "unknown import type");
                        break;
                    }
                    im->type_idx = (int)t;
                    m->nimp_funcs++;
                    break;
                }
                case 1: {
                    uint8_t et;
                    if (wp_valtype(&p, &s, &et) ||
                        !wasm_is_ref(et)) {
                        wp_fail(&p, "invalid table element type");
                        break;
                    }
                    im->elem_type = et;
                    if (wp_limits(&p, &s, &im->min, &im->max,
                                  &im->has_max, 0, 0))
                        break;
                    m->nimp_tables++;
                    break;
                }
                case 2:
                    if (wp_limits(&p, &s, &im->min, &im->max,
                                  &im->has_max, 1, &im->shared))
                        break;
                    m->nimp_mems++;
                    break;
                case 4: { /* tag */
                    uint32_t attr = wr_u8(&s);
                    uint32_t t = wr_u32leb(&s);
                    if (s.fail || attr != 0 ||
                        t >= (uint32_t)m->ntypes ||
                        m->types[t].kind != 0 ||
                        m->types[t].nresults != 0) {
                        wp_fail(&p, "invalid tag import");
                        break;
                    }
                    im->type_idx = (int)t;
                    m->nimp_tags++;
                    break;
                }
                case 3: {
                    uint8_t gt;
                    uint32_t mut;
                    if (wp_valtype(&p, &s, &gt))
                        break;
                    mut = wr_u8(&s);
                    if (s.fail || mut > 1) {
                        wp_fail(&p, "invalid global mutability");
                        break;
                    }
                    im->gtype = gt;
                    im->gmut = (int)mut;
                    m->nimp_globals++;
                    break;
                }
                default:
                    wp_fail(&p, "invalid import kind");
                    break;
                }
            }
            m->nfuncs = m->nimp_funcs;
            m->ntables = m->nimp_tables;
            m->nmems = m->nimp_mems;
            m->nglobals = m->nimp_globals;
            m->ntags = m->nimp_tags;
            if (m->nimp_funcs && !p.fail) {
                int seen = 0, j;
                m->func_type_idx = (int *)wasm_calloc(
                    m->nimp_funcs, sizeof(int));
                if (!m->func_type_idx) {
                    wp_fail(&p, "out of memory");
                    break;
                }
                for (j = 0; j < m->nimports; j++)
                    if (m->imports[j].kind == 0)
                        m->func_type_idx[seen++] =
                            m->imports[j].type_idx;
            }
            break;
        }
        case 3: { /* functions */
            uint32_t n = wp_count(&p, &s, "functions"), i;
            int *np;
            if (p.fail) break;
            m->ndef_funcs = (int)n;
            np = (int *)realloc(
                m->func_type_idx,
                (size_t)(m->nfuncs + (int)n) * sizeof(int));
            if (!np && (m->nfuncs + (int)n) > 0) {
                wp_fail(&p, "out of memory");
                break;
            }
            m->func_type_idx = np;
            m->funcs = (WasmFunc *)wasm_calloc(
                n, sizeof(WasmFunc));
            if (!m->funcs && n) {
                wp_fail(&p, "out of memory");
                break;
            }
            for (i = 0; i < n; i++) {
                uint32_t t = wr_u32leb(&s);
                if (s.fail || t >= (uint32_t)m->ntypes ||
                    m->types[t].kind != 0) {
                    wp_fail(&p, "unknown function type");
                    break;
                }
                m->func_type_idx[m->nfuncs] = (int)t;
                m->funcs[i].type_idx = (int)t;
                m->nfuncs++;
            }
            break;
        }
        case 4: { /* tables */
            uint32_t n = wp_count(&p, &s, "tables"), i;
            if (p.fail) break;
            m->def_tables = wasm_calloc(n, sizeof(*m->def_tables));
            if (!m->def_tables && n) {
                wp_fail(&p, "out of memory");
                break;
            }
            m->ndef_tables = (int)n;
            for (i = 0; i < n && !p.fail; i++) {
                uint8_t et;
                if (wp_valtype(&p, &s, &et) || !wasm_is_ref(et)) {
                    wp_fail(&p, "invalid table element type");
                    break;
                }
                m->def_tables[i].elem_type = et;
                wp_limits(&p, &s, &m->def_tables[i].min,
                          &m->def_tables[i].max,
                          &m->def_tables[i].has_max, 0, 0);
            }
            m->ntables += (int)n;
            break;
        }
        case 5: { /* memories */
            uint32_t n = wp_count(&p, &s, "memories"), i;
            if (p.fail) break;
            m->def_mems = wasm_calloc(n, sizeof(*m->def_mems));
            if (!m->def_mems && n) {
                wp_fail(&p, "out of memory");
                break;
            }
            m->ndef_mems = (int)n;
            for (i = 0; i < n && !p.fail; i++)
                wp_limits(&p, &s, &m->def_mems[i].min,
                          &m->def_mems[i].max,
                          &m->def_mems[i].has_max, 1,
                          &m->def_mems[i].shared);
            m->nmems += (int)n;
            break;
        }
        case 13: { /* tags */
            uint32_t n = wp_count(&p, &s, "tags"), i;
            if (p.fail) break;
            m->def_tag_types = (int *)wasm_calloc(
                n, sizeof(int));
            if (!m->def_tag_types && n) {
                wp_fail(&p, "out of memory");
                break;
            }
            m->ndef_tags = (int)n;
            for (i = 0; i < n && !p.fail; i++) {
                uint32_t attr = wr_u8(&s);
                uint32_t t = wr_u32leb(&s);
                if (s.fail || attr != 0 ||
                    t >= (uint32_t)m->ntypes ||
                    m->types[t].kind != 0 ||
                    m->types[t].nresults != 0) {
                    wp_fail(&p, "invalid tag");
                    break;
                }
                m->def_tag_types[i] = (int)t;
            }
            m->ntags += (int)n;
            break;
        }
        case 6: { /* globals */
            uint32_t n = wp_count(&p, &s, "globals"), i;
            if (p.fail) break;
            m->def_globals = wasm_calloc(
                n, sizeof(*m->def_globals));
            if (!m->def_globals && n) {
                wp_fail(&p, "out of memory");
                break;
            }
            m->ndef_globals = (int)n;
            for (i = 0; i < n && !p.fail; i++) {
                uint8_t gt;
                uint32_t mut;
                int ce;
                if (wp_valtype(&p, &s, &gt))
                    break;
                mut = wr_u8(&s);
                if (s.fail || mut > 1) {
                    wp_fail(&p, "invalid global mutability");
                    break;
                }
                ce = wp_const_expr(&p, &s, gt);
                if (ce < 0)
                    break;
                if (m->const_exprs[ce].kind == 2 &&
                    m->const_exprs[ce].index >= m->nfuncs) {
                    wp_fail(&p, "unknown function");
                    break;
                }
                m->def_globals[i].type = gt;
                m->def_globals[i].mut = (int)mut;
                m->def_globals[i].init_expr = ce;
            }
            m->nglobals += (int)n;
            break;
        }
        case 7: { /* exports */
            uint32_t n = wp_count(&p, &s, "exports"), i;
            if (p.fail) break;
            m->exports = (WasmExport *)wasm_calloc(
                n, sizeof(WasmExport));
            if (!m->exports && n) {
                wp_fail(&p, "out of memory");
                break;
            }
            m->nexports = (int)n;
            for (i = 0; i < n && !p.fail; i++) {
                uint32_t kind, idx, j;
                int limit;
                m->exports[i].name = wr_name(&s);
                kind = wr_u8(&s);
                idx = wr_u32leb(&s);
                if (s.fail || !m->exports[i].name || kind > 4) {
                    wp_fail(&p, "malformed export");
                    break;
                }
                for (j = 0; j < i; j++)
                    if (strcmp(m->exports[j].name,
                               m->exports[i].name) == 0) {
                        wp_fail(&p, "duplicate export name");
                        break;
                    }
                if (p.fail)
                    break;
                limit = kind == 0 ? m->nfuncs :
                        kind == 1 ? m->ntables :
                        kind == 2 ? m->nmems :
                        kind == 3 ? m->nglobals : m->ntags;
                if (idx >= (uint32_t)limit) {
                    wp_fail(&p, "unknown export index");
                    break;
                }
                m->exports[i].kind = (int)kind;
                m->exports[i].index = (int)idx;
            }
            break;
        }
        case 8: { /* start */
            uint32_t f = wr_u32leb(&s);
            const WasmFuncType *ft;
            if (s.fail || f >= (uint32_t)m->nfuncs) {
                wp_fail(&p, "unknown start function");
                break;
            }
            ft = &m->types[m->func_type_idx[f]];
            if (ft->nparams || ft->nresults) {
                wp_fail(&p, "invalid start function type");
                break;
            }
            m->start_func = (int)f;
            break;
        }
        case 9: { /* elems */
            uint32_t n = wp_count(&p, &s, "elems"), i;
            if (p.fail) break;
            m->elems = (WasmSegment *)wasm_calloc(
                n, sizeof(WasmSegment));
            if (!m->elems && n) {
                wp_fail(&p, "out of memory");
                break;
            }
            m->nelems = (int)n;
            for (i = 0; i < n && !p.fail; i++) {
                WasmSegment *seg = &m->elems[i];
                uint32_t flags = wr_u32leb(&s);
                seg->offset_expr = -1;
                seg->table = 0;
                seg->elem_type = WT_FUNCREF;
                if (s.fail || flags > 7) {
                    wp_fail(&p, "invalid elem segment flags");
                    break;
                }
                seg->kind = (int)flags;
                if (flags == 2 || flags == 6) {
                    seg->table = (int)wr_u32leb(&s);
                    if (s.fail)
                        break;
                }
                if (flags == 0 || flags == 2 || flags == 4 ||
                    flags == 6) {
                    seg->offset_expr =
                        wp_const_expr(&p, &s, WT_I32);
                    if (seg->offset_expr < 0)
                        break;
                }
                if (flags == 1 || flags == 2 || flags == 3) {
                    if (wr_u8(&s) != 0) {
                        wp_fail(&p, "invalid elem kind");
                        break;
                    }
                }
                if (flags >= 5) {
                    uint8_t et;
                    if (wp_valtype(&p, &s, &et) ||
                        !wasm_is_ref(et)) {
                        wp_fail(&p, "invalid elem type");
                        break;
                    }
                    seg->elem_type = et;
                }
                if (flags == 0 || flags == 2 || flags == 4 ||
                    flags == 6) {
                    uint8_t et;
                    if (seg->table >= m->ntables) {
                        wp_fail(&p, "unknown table");
                        break;
                    }
                    if (seg->table < m->nimp_tables) {
                        int seen = -1, j;
                        et = 0;
                        for (j = 0; j < m->nimports; j++)
                            if (m->imports[j].kind == 1 &&
                                ++seen == seg->table)
                                et = m->imports[j].elem_type;
                    } else
                        et = m->def_tables[seg->table -
                                           m->nimp_tables]
                                 .elem_type;
                    if (!wasm_subtype(seg->elem_type, et)) {
                        wp_fail(&p, "elem segment type mismatch");
                        break;
                    }
                }
                {
                    uint32_t cnt = wp_count(&p, &s, "elem items");
                    uint32_t j;
                    if (p.fail)
                        break;
                    seg->count = (int)cnt;
                    if (flags <= 3) {
                        seg->funcs = (uint32_t *)wasm_calloc(
                            cnt, 4);
                        if (!seg->funcs && cnt) {
                            wp_fail(&p, "out of memory");
                            break;
                        }
                        for (j = 0; j < cnt; j++) {
                            uint32_t f = wr_u32leb(&s);
                            if (s.fail || f >= (uint32_t)m->nfuncs) {
                                wp_fail(&p, "unknown function");
                                break;
                            }
                            seg->funcs[j] = f;
                        }
                    } else {
                        seg->expr_vals = (uint64_t *)wasm_calloc(
                            cnt, 8);
                        seg->expr_kinds = (int *)wasm_calloc(
                            cnt, sizeof(int));
                        seg->expr_ce = (int *)wasm_calloc(
                            cnt, sizeof(int));
                        if ((!seg->expr_vals ||
                             !seg->expr_kinds ||
                             !seg->expr_ce) && cnt) {
                            wp_fail(&p, "out of memory");
                            break;
                        }
                        for (j = 0; j < cnt && !p.fail; j++) {
                            int ce = wp_const_expr(
                                &p, &s, seg->elem_type);
                            if (ce < 0)
                                break;
                            seg->expr_ce[j] = ce;
                            seg->expr_kinds[j] =
                                m->const_exprs[ce].kind;
                            seg->expr_vals[j] =
                                m->const_exprs[ce].kind == 2
                                    ? (uint64_t)m->const_exprs[ce]
                                          .index
                                    : m->const_exprs[ce].kind == 1
                                          ? (uint64_t)m
                                                ->const_exprs[ce]
                                                .index
                                          : m->const_exprs[ce].v;
                            if (m->const_exprs[ce].kind == 2 &&
                                m->const_exprs[ce].index >=
                                    m->nfuncs) {
                                wp_fail(&p, "unknown function");
                                break;
                            }
                        }
                    }
                }
            }
            break;
        }
        case 12: { /* datacount */
            m->datacount = wr_u32leb(&s);
            m->has_datacount = 1;
            if (s.fail)
                wp_fail(&p, "malformed data count");
            break;
        }
        case 10: { /* code */
            uint32_t n = wp_count(&p, &s, "code"), i;
            if (p.fail) break;
            if ((int)n != m->ndef_funcs) {
                wp_fail(&p, "function and code section mismatch");
                break;
            }
            /* declared functions, needed by validation */
            m->declared_funcs = (uint8_t *)wasm_calloc(
                m->nfuncs, 1);
            if (!m->declared_funcs && m->nfuncs) {
                wp_fail(&p, "out of memory");
                break;
            }
            {
                int j, k;
                for (j = 0; j < m->nexports; j++)
                    if (m->exports[j].kind == 0)
                        m->declared_funcs[m->exports[j].index] = 1;
                for (j = 0; j < m->nelems; j++) {
                    WasmSegment *seg = &m->elems[j];
                    if (seg->kind <= 3) {
                        for (k = 0; k < seg->count; k++)
                            m->declared_funcs[seg->funcs[k]] = 1;
                    } else {
                        for (k = 0; k < seg->count; k++)
                            if (seg->expr_kinds[k] == 2)
                                m->declared_funcs
                                    [(int)seg->expr_vals[k]] = 1;
                    }
                }
                for (j = 0; j < m->ndef_globals; j++) {
                    int ce = m->def_globals[j].init_expr, k;
                    for (k = 0; k < m->const_exprs[ce].nops; k++)
                        if (m->const_exprs[ce].ops[k].op == 0xd2)
                            m->declared_funcs[m->const_exprs[ce]
                                                  .ops[k].index] = 1;
                }
            }
            for (i = 0; i < n && !p.fail; i++) {
                uint32_t body_size = wr_u32leb(&s);
                WReader body;
                WasmFunc *fn = &m->funcs[i];
                const WasmFuncType *ft =
                    &m->types[fn->type_idx];
                uint32_t nruns, j;
                int total_locals = ft->nparams;
                if (s.fail ||
                    (uint64_t)body_size >
                        (uint64_t)(s.end - s.p)) {
                    wp_fail(&p, "malformed function body");
                    break;
                }
                body.p = s.p;
                body.end = s.p + body_size;
                body.fail = 0;
                s.p += body_size;
                nruns = wr_u32leb(&body);
                if (body.fail ||
                    (uint64_t)nruns >
                        (uint64_t)(body.end - body.p) + 1) {
                    wp_fail(&p, "malformed locals");
                    break;
                }
                /* first pass: count locals */
                {
                    WReader save = body;
                    for (j = 0; j < nruns; j++) {
                        uint32_t cnt = wr_u32leb(&body);
                        uint8_t t;
                        if (wp_valtype(&p, &body, &t))
                            break;
                        total_locals += (int)cnt;
                        if (cnt > 100000u ||
                            total_locals > 100000) {
                            wp_fail(&p, "too many locals");
                            break;
                        }
                    }
                    if (p.fail)
                        break;
                    body = save;
                }
                fn->locals = (uint8_t *)wasm_calloc(
                    total_locals, 1);
                if (!fn->locals && total_locals) {
                    wp_fail(&p, "out of memory");
                    break;
                }
                fn->nlocals = total_locals;
                memcpy(fn->locals, ft->params, ft->nparams);
                {
                    int at = ft->nparams;
                    for (j = 0; j < nruns; j++) {
                        uint32_t cnt = wr_u32leb(&body);
                        uint8_t t = 0;
                        uint32_t k;
                        wp_valtype(&p, &body, &t);
                        for (k = 0; k < cnt; k++)
                            fn->locals[at++] = t;
                    }
                }
                if (wasm_validate_func(m, fn, &body, err) != 0) {
                    p.fail = 1;
                    break;
                }
                if (body.p != body.end) {
                    wp_fail(&p, "trailing bytes in function body");
                    break;
                }
            }
            break;
        }
        case 11: { /* data */
            uint32_t n = wp_count(&p, &s, "data"), i;
            if (p.fail) break;
            if (m->has_datacount && n != m->datacount) {
                wp_fail(&p, "data count mismatch");
                break;
            }
            m->datas = (WasmSegment *)wasm_calloc(
                n, sizeof(WasmSegment));
            if (!m->datas && n) {
                wp_fail(&p, "out of memory");
                break;
            }
            m->ndatas = (int)n;
            for (i = 0; i < n && !p.fail; i++) {
                WasmSegment *seg = &m->datas[i];
                uint32_t flags = wr_u32leb(&s);
                uint32_t dlen;
                seg->offset_expr = -1;
                seg->memory = 0;
                if (s.fail || flags > 2) {
                    wp_fail(&p, "invalid data segment flags");
                    break;
                }
                seg->kind = (int)flags;
                if (flags == 2) {
                    seg->memory = (int)wr_u32leb(&s);
                    if (s.fail)
                        break;
                }
                if (flags != 1) {
                    if (seg->memory >= m->nmems) {
                        wp_fail(&p, "unknown memory");
                        break;
                    }
                    seg->offset_expr =
                        wp_const_expr(&p, &s, WT_I32);
                    if (seg->offset_expr < 0)
                        break;
                }
                dlen = wr_u32leb(&s);
                if (s.fail ||
                    (uint64_t)dlen > (uint64_t)(s.end - s.p)) {
                    wp_fail(&p, "malformed data segment");
                    break;
                }
                seg->data = s.p;
                seg->data_len = dlen;
                s.p += dlen;
            }
            break;
        }
        default:
            wp_fail(&p, "invalid section id");
            break;
        }
        if (!p.fail && s.p != s.end)
            wp_fail(&p, "section size mismatch");
    }
    if (!p.fail) {
        if (m->nmems > 1)
            wp_fail(&p, "multiple memories not supported");
        if (m->ndef_funcs > 0 && !m->funcs[0].code &&
            m->ndef_funcs != 0) {
            /* code section missing entirely */
            int i, any = 0;
            for (i = 0; i < m->ndef_funcs; i++)
                if (m->funcs[i].code)
                    any = 1;
            if (!any)
                wp_fail(&p,
                        "function and code section mismatch");
        }
        if (m->has_datacount && m->ndatas == 0 &&
            m->datacount != 0)
            wp_fail(&p, "data count mismatch");
    }
    if (p.fail) {
        wasm_module_free(m);
        return 0;
    }
    return m;
}

/* ---------- instantiation ---------- */
static int wasm_type_equal(const WasmFuncType *a,
                           const WasmFuncType *b)
{
    if (a->nparams != b->nparams ||
        a->nresults != b->nresults)
        return 0;
    if (a->nparams &&
        memcmp(a->params, b->params, a->nparams))
        return 0;
    if (a->nresults &&
        memcmp(a->results, b->results, a->nresults))
        return 0;
    return 1;
}

static WasmInstance *wasm_registry_head;
static void wasm_funcinst_ref(WasmFuncInst *f)
{
    if (f)
        f->ref++;
}
static void wasm_instance_unref(WasmInstance *inst);
static void wasm_instance_teardown(WasmInstance *inst);
static void wasm_funcinst_unref(WasmFuncInst *f)
{
    if (f && --f->ref == 0) {
        WasmInstance *inst = f->is_host ? 0 : f->inst;
        if (f->is_host) {
            free(f->owned_sig.params);
            free(f->owned_sig.results);
        }
        free(f);
        if (inst)
            wasm_instance_unref(inst);
    }
}

static WSlot wasm_eval_const(WasmInstance *inst, int ce_idx)
{
    WasmModule *m = inst->mod;
    WSlot stack[16];
    WSlot zero;
    int sp = 0, i;
    zero.lo = 0;
    zero.hi = 0;
    for (i = 0; i < m->const_exprs[ce_idx].nops; i++) {
        uint8_t op = m->const_exprs[ce_idx].ops[i].op;
        uint64_t v = m->const_exprs[ce_idx].ops[i].v;
        int index = m->const_exprs[ce_idx].ops[i].index;
        switch (op) {
        case 0x23:
            stack[sp].lo = inst->globals[index]->v;
            stack[sp].hi = inst->globals[index]->vhi;
            sp++;
            break;
        case 0xd2:
            stack[sp].lo = (uint64_t)(uintptr_t)
                inst->funcs[index];
            stack[sp].hi = 0;
            sp++;
            break;
        case 0x6a:
            sp--;
            stack[sp - 1].lo = (uint32_t)(stack[sp - 1].lo +
                                          stack[sp].lo);
            break;
        case 0x6b:
            sp--;
            stack[sp - 1].lo = (uint32_t)(stack[sp - 1].lo -
                                          stack[sp].lo);
            break;
        case 0x6c:
            sp--;
            stack[sp - 1].lo = (uint32_t)(stack[sp - 1].lo *
                                          stack[sp].lo);
            break;
        case 0x7c:
            sp--;
            stack[sp - 1].lo += stack[sp].lo;
            break;
        case 0x7d:
            sp--;
            stack[sp - 1].lo -= stack[sp].lo;
            break;
        case 0x7e:
            sp--;
            stack[sp - 1].lo *= stack[sp].lo;
            break;
        case 0xfb: { /* GC const ops */
            if (v == 0 || v == 1) { /* struct.new[_default] */
                const WasmFuncType *ct =
                    &m->types[index];
                WasmGcObj *o = wasm_gc_new(1, m, index,
                                           ct->nparams);
                int j;
                if (o && v == 0)
                    for (j = ct->nparams - 1; j >= 0; j--) {
                        o->fields[j] = stack[--sp];
                        if (ct->params[j] == WT_I8)
                            o->fields[j].lo &= 0xff;
                        else if (ct->params[j] == WT_I16)
                            o->fields[j].lo &= 0xffff;
                    }
                else if (v == 0)
                    sp -= ct->nparams;
                stack[sp].lo = (uint64_t)(uintptr_t)o;
                stack[sp].hi = 0;
                sp++;
            } else if (v == 8) { /* array.new_fixed */
                uint32_t cnt =
                    (uint32_t)m->const_exprs[ce_idx]
                        .ops[i].vhi;
                WasmGcObj *o =
                    wasm_gc_new(2, m, index, cnt);
                uint32_t j;
                if (o)
                    for (j = cnt; j-- > 0;)
                        o->fields[j] = stack[--sp];
                else
                    sp -= (int)cnt;
                stack[sp].lo = (uint64_t)(uintptr_t)o;
                stack[sp].hi = 0;
                sp++;
            } else if (v == 6 || v == 7) {
                /* array.new / array.new_default */
                uint32_t len = (uint32_t)stack[--sp].lo;
                WasmGcObj *o = len <= (1u << 20)
                    ? wasm_gc_new(2, m, index, len) : 0;
                uint32_t j;
                if (v == 6) {
                    WSlot val = stack[--sp];
                    if (o)
                        for (j = 0; j < len; j++)
                            o->fields[j] = val;
                }
                stack[sp].lo = (uint64_t)(uintptr_t)o;
                stack[sp].hi = 0;
                sp++;
            } else if (v == 28) { /* ref.i31 */
                stack[sp - 1].lo =
                    ((stack[sp - 1].lo & 0x7fffffffu) << 1)
                    | 1;
            } else if (v == 26) { /* any.convert_extern */
                stack[sp - 1].lo =
                    wasm_gc_internalize(stack[sp - 1].lo);
            } else if (v == 27) { /* extern.convert_any */
                stack[sp - 1].lo =
                    wasm_gc_externalize(stack[sp - 1].lo);
            }
            break;
        }
        default: /* const / ref.null / v128.const */
            stack[sp].lo = v;
            stack[sp].hi = m->const_exprs[ce_idx].ops[i].vhi;
            sp++;
            break;
        }
    }
    return sp ? stack[0] : zero;
}

static int wasm_exec_func(WasmInstance *inst, WasmFuncInst *f,
                          const WSlot *arg_slots,
                          WSlot *ret_slots, WasmError *err);

static WasmInstance *wasm_instantiate(WasmModule *m,
                                      WasmImportVal *imports,
                                      WasmError *err)
{
    WasmInstance *inst;
    int i, seen;
    inst = (WasmInstance *)wasm_calloc(1, sizeof *inst);
    if (!inst) {
        wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
        return 0;
    }
    inst->ref = 1;
    inst->mod = m;
    wasm_module_ref(m);
    /* registered from birth: funcs may escape into imported
     * tables/globals even if instantiation later fails, and
     * stay callable; force-detach happens at page end */
    inst->reg_next = wasm_registry_head;
    wasm_registry_head = inst;
    inst->funcs = (WasmFuncInst **)wasm_calloc(
        m->nfuncs, sizeof(void *));
    inst->tables = (WasmTable **)wasm_calloc(
        m->ntables, sizeof(void *));
    inst->mems = (WasmMemory **)wasm_calloc(
        m->nmems, sizeof(void *));
    inst->globals = (WasmGlobal **)wasm_calloc(
        m->nglobals, sizeof(void *));
    inst->tags = (WasmTag **)wasm_calloc(
        m->ntags, sizeof(void *));
    inst->elem_dropped = (uint8_t *)wasm_calloc(m->nelems, 1);
    inst->elem_vals = (uint64_t **)wasm_calloc(
        m->nelems ? m->nelems : 1, sizeof(uint64_t *));
    inst->data_dropped = (uint8_t *)wasm_calloc(m->ndatas, 1);
    inst->vstack_cap = 65536;
    inst->vstack = (WSlot *)wasm_calloc(
        inst->vstack_cap, sizeof(WSlot));
    if ((m->nfuncs && !inst->funcs) ||
        (m->ntables && !inst->tables) ||
        (m->nmems && !inst->mems) ||
        (m->nglobals && !inst->globals) ||
        (m->ntags && !inst->tags) ||
        !inst->vstack) {
        wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
        goto fail;
    }
    /* imports */
    {
        int fi = 0, ti = 0, mi = 0, gi = 0, tgi = 0;
        for (i = 0; i < m->nimports; i++) {
            WasmImport *im = &m->imports[i];
            WasmImportVal *v = &imports[i];
            if (v->kind != im->kind) {
                wasm_err_set(err, WASM_ERR_LINK,
                             "import kind mismatch");
                goto fail;
            }
            switch (im->kind) {
            case 0:
                if (!v->func ||
                    !wasm_type_equal(
                        v->func->sig,
                        &m->types[im->type_idx])) {
                    wasm_err_set(err, WASM_ERR_LINK,
                                 "incompatible import type");
                    goto fail;
                }
                inst->funcs[fi++] = v->func;
                wasm_funcinst_ref(v->func);
                break;
            case 1:
                if (!v->table ||
                    v->table->elem_type != im->elem_type ||
                    v->table->size < im->min ||
                    (im->has_max &&
                     (!v->table->has_max ||
                      v->table->max_size > im->max))) {
                    wasm_err_set(err, WASM_ERR_LINK,
                                 "incompatible import type");
                    goto fail;
                }
                inst->tables[ti++] = v->table;
                wasm_table_ref(v->table);
                break;
            case 2:
                if (!v->memory ||
                    v->memory->shared != im->shared ||
                    v->memory->pages < im->min ||
                    (im->has_max &&
                     (!v->memory->has_max ||
                      v->memory->max_pages > im->max))) {
                    wasm_err_set(err, WASM_ERR_LINK,
                                 "incompatible import type");
                    goto fail;
                }
                inst->mems[mi++] = v->memory;
                wasm_memory_ref(v->memory);
                break;
            case 3:
                if (!v->global ||
                    v->global->type != im->gtype ||
                    v->global->mut != im->gmut) {
                    wasm_err_set(err, WASM_ERR_LINK,
                                 "incompatible import type");
                    goto fail;
                }
                inst->globals[gi++] = v->global;
                wasm_global_ref(v->global);
                break;
            case 4:
                if (!v->tag ||
                    v->tag->sig.nparams !=
                        m->types[im->type_idx].nparams ||
                    (v->tag->sig.nparams &&
                     memcmp(v->tag->sig.params,
                            m->types[im->type_idx].params,
                            v->tag->sig.nparams))) {
                    wasm_err_set(err, WASM_ERR_LINK,
                                 "incompatible import type");
                    goto fail;
                }
                inst->tags[tgi++] = v->tag;
                wasm_tag_ref(v->tag);
                break;
            }
        }
    }
    /* defined funcs */
    for (i = 0; i < m->ndef_funcs; i++) {
        WasmFuncInst *f = (WasmFuncInst *)wasm_calloc(
            1, sizeof *f);
        if (!f) {
            wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
            goto fail;
        }
        f->ref = 1;
        f->inst = inst;
        inst->ref++;
        f->funcidx = m->nimp_funcs + i;
        f->sig = &m->types[m->funcs[i].type_idx];
        inst->funcs[m->nimp_funcs + i] = f;
    }
    /* defined tables / memories */
    for (i = 0; i < m->ndef_tables; i++) {
        WasmTable *t = wasm_table_new(
            m->def_tables[i].elem_type, m->def_tables[i].min,
            m->def_tables[i].max, m->def_tables[i].has_max,
            err);
        if (!t)
            goto fail;
        inst->tables[m->nimp_tables + i] = t;
    }
    for (i = 0; i < m->ndef_mems; i++) {
        WasmMemory *mem;
        if (m->def_mems[i].min > m->max_pages) {
            wasm_err_set(err, WASM_ERR_RANGE,
                         "memory size exceeds limit");
            goto fail;
        }
        mem = wasm_memory_new(
            m->def_mems[i].min, m->def_mems[i].max,
            m->def_mems[i].has_max, m->def_mems[i].shared,
            err);
        if (!mem)
            goto fail;
        inst->mems[m->nimp_mems + i] = mem;
    }
    /* defined tags */
    for (i = 0; i < m->ndef_tags; i++) {
        const WasmFuncType *tt =
            &m->types[m->def_tag_types[i]];
        WasmTag *tg = wasm_tag_new(tt->params, tt->nparams);
        if (!tg) {
            wasm_err_set(err, WASM_ERR_NOMEM,
                         "out of memory");
            goto fail;
        }
        inst->tags[m->nimp_tags + i] = tg;
    }
    /* defined globals */
    for (i = 0; i < m->ndef_globals; i++) {
        WSlot val = wasm_eval_const(
            inst, m->def_globals[i].init_expr);
        WasmGlobal *g = wasm_global_new(
            m->def_globals[i].type, m->def_globals[i].mut,
            val.lo);
        if (!g) {
            wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
            goto fail;
        }
        g->vhi = val.hi;
        if (g->type == WT_FUNCREF && val.lo)
            wasm_funcinst_ref(
                (WasmFuncInst *)(uintptr_t)val.lo);
        if (g->type == WT_EXNREF && val.lo)
            wasm_exn_ref((WasmExn *)(uintptr_t)val.lo);
        inst->globals[m->nimp_globals + i] = g;
    }
    /* elem segments: items evaluated exactly once */
    for (i = 0; i < m->nelems; i++) {
        WasmSegment *seg = &m->elems[i];
        int j;
        inst->elem_vals[i] = (uint64_t *)wasm_calloc(
            seg->count ? seg->count : 1, 8);
        if (!inst->elem_vals[i]) {
            wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
            goto fail;
        }
        for (j = 0; j < seg->count; j++)
            inst->elem_vals[i][j] =
                seg->kind <= 3
                    ? (uint64_t)(uintptr_t)
                          inst->funcs[seg->funcs[j]]
                    : wasm_eval_const(inst, seg->expr_ce[j]).lo;
    }
    for (i = 0; i < m->nelems; i++) {
        WasmSegment *seg = &m->elems[i];
        int active = (seg->kind == 0 || seg->kind == 2 ||
                      seg->kind == 4 || seg->kind == 6);
        if (!active) {
            if (seg->kind == 3 || seg->kind == 7)
                inst->elem_dropped[i] = 1;
            continue;
        }
        {
            WasmTable *t = inst->tables[seg->table];
            uint32_t off = (uint32_t)wasm_eval_const(
                inst, seg->offset_expr).lo;
            int j;
            if ((uint64_t)off + seg->count > t->size) {
                wasm_err_set(err, WASM_ERR_LINK,
                             "out of bounds table access");
                goto fail;
            }
            for (j = 0; j < seg->count; j++) {
                uint64_t val = inst->elem_vals[i][j];
                if (t->elem_type == WT_FUNCREF) {
                    if (t->elems[off + j])
                        wasm_funcinst_unref(
                            (WasmFuncInst *)(uintptr_t)
                                t->elems[off + j]);
                    if (val)
                        wasm_funcinst_ref(
                            (WasmFuncInst *)(uintptr_t)val);
                }
                t->elems[off + j] = val;
            }
            inst->elem_dropped[i] = 1;
        }
    }
    /* data segments */
    for (i = 0; i < m->ndatas; i++) {
        WasmSegment *seg = &m->datas[i];
        if (seg->kind == 1)
            continue;
        {
            WasmMemory *mem = inst->mems[seg->memory];
            uint32_t off = (uint32_t)wasm_eval_const(
                inst, seg->offset_expr).lo;
            if ((uint64_t)off + seg->data_len >
                (uint64_t)mem->pages * 65536u) {
                wasm_err_set(err, WASM_ERR_LINK,
                             "out of bounds memory access");
                goto fail;
            }
            if (seg->data_len)
                memcpy(mem->data + off, seg->data,
                       seg->data_len);
            inst->data_dropped[i] = 1;
        }
    }
    /* start */
    if (m->start_func >= 0) {
        WasmError e2;
        e2.kind = WASM_OK;
        e2.msg[0] = 0;
        if (wasm_exec_func(inst, inst->funcs[m->start_func],
                           0, 0, &e2) != WASM_OK) {
            if (wasm_pending_exn) {
                wasm_exn_unref(wasm_pending_exn);
                wasm_pending_exn = 0;
            }
            if (err) {
                *err = e2;
                if (err->kind == WASM_ERR_TRAP)
                    err->kind = WASM_ERR_LINK;
            }
            goto fail_registered;
        }
    }
    (void)seen;
    return inst;
fail_registered:
fail:
    /* drop the embedder ref only; escaped funcs keep the
     * instance alive, registry detach reclaims the rest */
    wasm_instance_unref(inst);
    return 0;
}


/* Detach: break cycles and drop everything the instance
 * owns.  The struct itself is freed when the last reference
 * (embedder + defined funcinsts) goes away.  Safe to call
 * more than once; execution after detach is not supported
 * (page teardown / failed instantiation only). */
static void wasm_instance_teardown(WasmInstance *inst)
{
    WasmModule *m;
    WasmFuncInst **funcs;
    WasmTable **tables;
    WasmMemory **mems;
    WasmGlobal **globals;
    WasmTag **tags;
    int i, nf, nt, nm, ng, ntg;
    if (!inst || inst->detached)
        return;
    inst->detached = 1;
    inst->ref++; /* guard against funcinst unref recursion */
    m = inst->mod;
    {
        WasmInstance **pp = &wasm_registry_head;
        while (*pp) {
            if (*pp == inst) {
                *pp = inst->reg_next;
                break;
            }
            pp = &(*pp)->reg_next;
        }
    }
    funcs = inst->funcs;   nf = m->nfuncs;
    tables = inst->tables; nt = m->ntables;
    mems = inst->mems;     nm = m->nmems;
    globals = inst->globals; ng = m->nglobals;
    tags = inst->tags;       ntg = m->ntags;
    inst->funcs = 0;
    inst->tables = 0;
    inst->mems = 0;
    inst->globals = 0;
    inst->tags = 0;
    /* break cycles through defined tables/globals */
    for (i = 0; i < m->ndef_tables && tables; i++) {
        WasmTable *t = tables[m->nimp_tables + i];
        if (t && t->elem_type == WT_FUNCREF) {
            uint32_t j;
            for (j = 0; j < t->size; j++) {
                if (t->elems[j])
                    wasm_funcinst_unref(
                        (WasmFuncInst *)(uintptr_t)t->elems[j]);
                t->elems[j] = 0;
            }
        }
    }
    for (i = 0; i < m->ndef_globals && globals; i++) {
        WasmGlobal *g = globals[m->nimp_globals + i];
        if (g && g->type == WT_FUNCREF && g->v) {
            wasm_funcinst_unref(
                (WasmFuncInst *)(uintptr_t)g->v);
            g->v = 0;
        }
    }
    for (i = 0; i < nt && tables; i++)
        wasm_table_unref(tables[i]);
    for (i = 0; i < nm && mems; i++)
        wasm_memory_unref(mems[i]);
    for (i = 0; i < ng && globals; i++)
        wasm_global_unref(globals[i]);
    for (i = 0; i < ntg && tags; i++)
        wasm_tag_unref(tags[i]);
    free(tables);
    free(mems);
    free(globals);
    free(tags);
    free(inst->handlers);
    inst->handlers = 0;
    inst->htop = inst->hcap = 0;
    free(inst->elem_dropped);
    if (inst->elem_vals) {
        int i;
        for (i = 0; i < inst->mod->nelems; i++)
            free(inst->elem_vals[i]);
        free(inst->elem_vals);
        inst->elem_vals = 0;
    }
    free(inst->data_dropped);
    free(inst->vstack);
    inst->elem_dropped = 0;
    inst->data_dropped = 0;
    inst->vstack = 0;
    /* module stays held until the struct is freed: live
     * funcinsts point into its type table */
    /* funcs last: unref may drop the final instance ref */
    for (i = 0; i < nf && funcs; i++)
        wasm_funcinst_unref(funcs[i]);
    free(funcs);
    if (--inst->ref == 0) {
        wasm_module_unref(inst->mod);
        free(inst);
    }
}
static void wasm_instance_unref(WasmInstance *inst)
{
    if (inst && --inst->ref == 0) {
        if (!inst->detached)
            wasm_instance_teardown(inst);
        else {
            wasm_module_unref(inst->mod);
            free(inst);
        }
    }
}
static void wasm_free_all_instances(void)
{
    while (wasm_registry_head)
        wasm_instance_teardown(wasm_registry_head);
}

/* create a host funcinst (sig copied) */
static WasmFuncInst *wasm_host_func_new(
    const WasmFuncType *sig, WasmHostFn fn, void *ctx, int id)
{
    WasmFuncInst *f = (WasmFuncInst *)wasm_calloc(1, sizeof *f);
    if (!f)
        return 0;
    f->ref = 1;
    f->is_host = 1;
    f->host_fn = fn;
    f->host_ctx = ctx;
    f->host_id = id;
    f->owned_sig.nparams = sig->nparams;
    f->owned_sig.nresults = sig->nresults;
    f->owned_sig.params = (uint8_t *)wasm_calloc(
        sig->nparams, 1);
    f->owned_sig.results = (uint8_t *)wasm_calloc(
        sig->nresults, 1);
    if (sig->nparams)
        memcpy(f->owned_sig.params, sig->params, sig->nparams);
    if (sig->nresults)
        memcpy(f->owned_sig.results, sig->results,
               sig->nresults);
    f->sig = &f->owned_sig;
    return f;
}

/* ---------- execution ---------- */
#define WASM_MAX_DEPTH 512

static int wasm_trap(WasmError *err, const char *msg)
{
    wasm_err_set(err, WASM_ERR_TRAP, msg);
    return WASM_ERR_TRAP;
}

static float wasm_fmin_f(float a, float b)
{
    if (a != a) return a;
    if (b != b) return b;
    if (a == b && a == 0) {
        uint32_t ua, ub;
        memcpy(&ua, &a, 4);
        memcpy(&ub, &b, 4);
        return (ua | ub) & 0x80000000u ? -0.0f : a;
    }
    return a < b ? a : b;
}
static float wasm_fmax_f(float a, float b)
{
    if (a != a) return a;
    if (b != b) return b;
    if (a == b && a == 0) {
        uint32_t ua, ub;
        memcpy(&ua, &a, 4);
        memcpy(&ub, &b, 4);
        return (ua & ub) & 0x80000000u ? a : 0.0f;
    }
    return a > b ? a : b;
}
static double wasm_fmin_d(double a, double b)
{
    if (a != a) return a;
    if (b != b) return b;
    if (a == b && a == 0) {
        uint64_t ua, ub;
        memcpy(&ua, &a, 8);
        memcpy(&ub, &b, 8);
        return (ua | ub) >> 63 ? -0.0 : a;
    }
    return a < b ? a : b;
}
static double wasm_fmax_d(double a, double b)
{
    if (a != a) return a;
    if (b != b) return b;
    if (a == b && a == 0) {
        uint64_t ua, ub;
        memcpy(&ua, &a, 8);
        memcpy(&ub, &b, 8);
        return (ua & ub) >> 63 ? a : 0.0;
    }
    return a > b ? a : b;
}

static uint64_t wasm_qnan32(uint64_t bits)
{
    if ((bits & 0x7f800000u) == 0x7f800000u &&
        (bits & 0x7fffffu))
        bits |= 0x400000u;
    return bits & 0xffffffffu;
}
static uint64_t wasm_qnan64(uint64_t bits)
{
    if ((bits & 0x7ff0000000000000ULL) ==
            0x7ff0000000000000ULL &&
        (bits & 0xfffffffffffffULL))
        bits |= 0x8000000000000ULL;
    return bits;
}

/* float -> int truncating conversion; returns 0 ok */
static int wasm_trunc_f64_i64(double x, int is_signed,
                              int bits, uint64_t *out,
                              WasmError *err)
{
    double t;
    if (x != x)
        return wasm_trap(err, "invalid conversion to integer");
    t = trunc(x);
    if (bits == 32) {
        if (is_signed) {
            if (t >= 2147483648.0 || t < -2147483648.0)
                return wasm_trap(err, "integer overflow");
            *out = (uint64_t)(uint32_t)(int32_t)t;
        } else {
            if (t >= 4294967296.0 || t <= -1.0)
                return wasm_trap(err, "integer overflow");
            *out = (uint64_t)(uint32_t)t;
        }
    } else {
        if (is_signed) {
            if (t >= 9223372036854775808.0 ||
                t < -9223372036854775808.0)
                return wasm_trap(err, "integer overflow");
            *out = (uint64_t)(int64_t)t;
        } else {
            if (t >= 18446744073709551616.0 || t <= -1.0)
                return wasm_trap(err, "integer overflow");
            *out = (uint64_t)t;
        }
    }
    return 0;
}
static uint64_t wasm_trunc_sat_f64(double x, int is_signed,
                                   int bits)
{
    double t;
    if (x != x)
        return 0;
    t = trunc(x);
    if (bits == 32) {
        if (is_signed) {
            if (t >= 2147483648.0) return 0x7fffffffu;
            if (t < -2147483648.0) return 0x80000000u;
            return (uint64_t)(uint32_t)(int32_t)t;
        }
        if (t >= 4294967296.0) return 0xffffffffu;
        if (t <= -1.0) return 0;
        return (uint64_t)(uint32_t)t;
    }
    if (is_signed) {
        if (t >= 9223372036854775808.0)
            return 0x7fffffffffffffffULL;
        if (t < -9223372036854775808.0)
            return 0x8000000000000000ULL;
        return (uint64_t)(int64_t)t;
    }
    if (t >= 18446744073709551616.0)
        return 0xffffffffffffffffULL;
    if (t <= -1.0)
        return 0;
    return (uint64_t)t;
}


/* exception in flight / tail-call pending (see instance
 * struct note).  Ownership: pending_exn holds one ref;
 * catch_ref/catch_all_ref transfer it to the stack slot,
 * other catches release it after copying args. */
static WasmFuncInst *wasm_tail_callee;
static WSlot *wasm_tail_args;

/* ---------- SIMD lane helpers ---------- */
static void wasm_v128_bytes(WSlot v, uint8_t b[16])
{
    int i;
    for (i = 0; i < 8; i++) {
        b[i] = (uint8_t)(v.lo >> (8 * i));
        b[8 + i] = (uint8_t)(v.hi >> (8 * i));
    }
}
static WSlot wasm_v128_slot(const uint8_t b[16])
{
    WSlot v;
    int i;
    v.lo = 0;
    v.hi = 0;
    for (i = 0; i < 8; i++) {
        v.lo |= (uint64_t)b[i] << (8 * i);
        v.hi |= (uint64_t)b[8 + i] << (8 * i);
    }
    return v;
}
static uint64_t wasm_lane_get(const uint8_t b[16], int lane,
                              int size)
{
    uint64_t v = 0;
    int i;
    for (i = size - 1; i >= 0; i--)
        v = (v << 8) | b[lane * size + i];
    return v;
}
static void wasm_lane_put(uint8_t b[16], int lane, int size,
                          uint64_t v)
{
    int i;
    for (i = 0; i < size; i++)
        b[lane * size + i] = (uint8_t)(v >> (8 * i));
}
static int64_t wasm_lane_sext(uint64_t v, int bits)
{
    if (bits >= 64)
        return (int64_t)v;
    if (v & (1ULL << (bits - 1)))
        v |= (~(uint64_t)0) << bits;
    return (int64_t)v;
}
static uint64_t wasm_lane_mask(int bits)
{
    return bits >= 64 ? ~(uint64_t)0
                      : ((1ULL << bits) - 1);
}
static uint64_t wasm_sat_s(int64_t v, int bits)
{
    int64_t hi = (bits >= 64) ? INT64_MAX
                              : ((1LL << (bits - 1)) - 1);
    int64_t lo = (bits >= 64) ? INT64_MIN
                              : (-(1LL << (bits - 1)));
    if (v > hi) v = hi;
    if (v < lo) v = lo;
    return (uint64_t)v & wasm_lane_mask(bits);
}
static uint64_t wasm_sat_u(int64_t v, int bits)
{
    uint64_t hi = wasm_lane_mask(bits);
    if (v < 0) return 0;
    if ((uint64_t)v > hi) return hi;
    return (uint64_t)v;
}

/* integer lane binary/unary ops; op codes local */
enum {
    VL_ABS, VL_NEG, VL_POPCNT, VL_ADD, VL_ADD_SAT_S,
    VL_ADD_SAT_U, VL_SUB, VL_SUB_SAT_S, VL_SUB_SAT_U,
    VL_MUL, VL_MIN_S, VL_MIN_U, VL_MAX_S, VL_MAX_U,
    VL_AVGR_U, VL_Q15MULR, VL_EQ, VL_NE, VL_LT_S, VL_LT_U,
    VL_GT_S, VL_GT_U, VL_LE_S, VL_LE_U, VL_GE_S, VL_GE_U
};
static uint64_t wasm_lane_op(int op, uint64_t a, uint64_t b,
                             int bits)
{
    uint64_t mask = wasm_lane_mask(bits);
    int64_t sa = wasm_lane_sext(a, bits);
    int64_t sb = wasm_lane_sext(b, bits);
    a &= mask;
    b &= mask;
    switch (op) {
    case VL_ABS: return (uint64_t)(sa < 0 ? -sa : sa) & mask;
    case VL_NEG: return (0 - a) & mask;
    case VL_POPCNT: return __builtin_popcount((uint32_t)a);
    case VL_ADD: return (a + b) & mask;
    case VL_ADD_SAT_S: return wasm_sat_s(sa + sb, bits);
    case VL_ADD_SAT_U: {
        uint64_t r = a + b;
        return r > mask ? mask : r;
    }
    case VL_SUB: return (a - b) & mask;
    case VL_SUB_SAT_S: return wasm_sat_s(sa - sb, bits);
    case VL_SUB_SAT_U: return a < b ? 0 : a - b;
    case VL_MUL: return (a * b) & mask;
    case VL_MIN_S: return (uint64_t)(sa < sb ? sa : sb) & mask;
    case VL_MIN_U: return a < b ? a : b;
    case VL_MAX_S: return (uint64_t)(sa > sb ? sa : sb) & mask;
    case VL_MAX_U: return a > b ? a : b;
    case VL_AVGR_U: return (a + b + 1) >> 1;
    case VL_Q15MULR: {
        int64_t r = ((int64_t)sa * sb + (1 << 14)) >> 15;
        return wasm_sat_s(r, 16);
    }
    case VL_EQ: return a == b ? mask : 0;
    case VL_NE: return a != b ? mask : 0;
    case VL_LT_S: return sa < sb ? mask : 0;
    case VL_LT_U: return a < b ? mask : 0;
    case VL_GT_S: return sa > sb ? mask : 0;
    case VL_GT_U: return a > b ? mask : 0;
    case VL_LE_S: return sa <= sb ? mask : 0;
    case VL_LE_U: return a <= b ? mask : 0;
    case VL_GE_S: return sa >= sb ? mask : 0;
    case VL_GE_U: return a >= b ? mask : 0;
    }
    return 0;
}

static float wasm_f32_round(float x, int mode)
{
    double d = x, r;
    if (x != x || x == 0)
        return x;
    switch (mode) {
    case 0: r = ceil(d); break;
    case 1: r = floor(d); break;
    case 2: r = trunc(d); break;
    default: r = rint(d); break;
    }
    if (r == 0)
        return x < 0 ? -0.0f : 0.0f;
    return (float)r;
}
static double wasm_f64_round(double x, int mode)
{
    double r;
    if (x != x || x == 0)
        return x;
    switch (mode) {
    case 0: r = ceil(x); break;
    case 1: r = floor(x); break;
    case 2: r = trunc(x); break;
    default: r = rint(x); break;
    }
    if (r == 0)
        return x < 0 ? -0.0 : 0.0;
    return r;
}

/* Execute one SIMD instruction.  stk/sp are the frame
 * operand stack; returns WASM_OK or a trap kind. */
static int wasm_simd_exec(WasmInstance *inst, WasmInstr *in,
                          WSlot *stk, int *spp,
                          WasmError *err)
{
    uint32_t sub = in->aux;
    int sp = *spp;
    uint8_t a[16], b[16], c[16], r[16];
    int i;
    memset(r, 0, 16);
    /* memory forms first */
    if (sub <= 11 || (sub >= 84 && sub <= 93)) {
        WasmMemory *mem = inst->mems[0];
        uint64_t mlen = (uint64_t)mem->pages * 65536u;
        uint64_t addr;
        int size;
        static const int8_t load_sz[11] =
            {16,8,8,8,8,8,8,1,2,4,8};
        if (sub <= 10)
            size = load_sz[sub];
        else if (sub == 11)
            size = 16;
        else if (sub <= 91)
            size = 1 << ((sub - 84) % 4);
        else
            size = sub == 92 ? 4 : 8;
        if (sub == 11 || (sub >= 88 && sub <= 91)) {
            /* store: [addr, vec] */
            wasm_v128_bytes(stk[sp - 1], a);
            addr = (uint64_t)(uint32_t)stk[sp - 2].lo +
                   in->imm;
            sp -= 2;
            if (addr + size > mlen)
                return wasm_trap(err,
                    "out of bounds memory access");
            if (sub == 11)
                memcpy(mem->data + addr, a, 16);
            else
                memcpy(mem->data + addr,
                       a + in->a * size, size);
            *spp = sp;
            return WASM_OK;
        }
        addr = (uint64_t)(uint32_t)stk[sp - 1].lo + in->imm;
        if (sub >= 84 && sub <= 87) {
            /* load_lane: [addr, vec] -> vec */
            wasm_v128_bytes(stk[sp - 1], r);
            addr = (uint64_t)(uint32_t)stk[sp - 2].lo +
                   in->imm;
            sp -= 2;
            if (addr + size > mlen)
                return wasm_trap(err,
                    "out of bounds memory access");
            memcpy(r + in->a * size, mem->data + addr, size);
            stk[sp++] = wasm_v128_slot(r);
            *spp = sp;
            return WASM_OK;
        }
        sp--;
        if (addr + size > mlen)
            return wasm_trap(err,
                "out of bounds memory access");
        if (sub == 0) {
            memcpy(r, mem->data + addr, 16);
        } else if (sub >= 1 && sub <= 6) {
            /* loadNxM_s/u: extend lanes */
            int esz = sub <= 2 ? 1 : sub <= 4 ? 2 : 4;
            int sgn = (sub & 1) == 1;
            int n = 8 / esz;
            for (i = 0; i < n; i++) {
                uint64_t v = 0;
                int j;
                for (j = esz - 1; j >= 0; j--)
                    v = (v << 8) |
                        mem->data[addr + i * esz + j];
                if (sgn)
                    v = (uint64_t)wasm_lane_sext(v,
                                                 esz * 8);
                wasm_lane_put(r, i, esz * 2, v);
            }
        } else if (sub >= 7 && sub <= 10) {
            int n = 16 / size;
            uint64_t v = 0;
            int j;
            for (j = size - 1; j >= 0; j--)
                v = (v << 8) | mem->data[addr + j];
            for (i = 0; i < n; i++)
                wasm_lane_put(r, i, size, v);
        } else {                  /* load32/64_zero */
            memcpy(r, mem->data + addr, size);
        }
        stk[sp++] = wasm_v128_slot(r);
        *spp = sp;
        return WASM_OK;
    }
    if (sub == 12) {              /* v128.const */
        stk[sp].lo = in->imm;
        stk[sp].hi = in->immhi;
        sp++;
        *spp = sp;
        return WASM_OK;
    }
    if (sub == 13) {              /* shuffle */
        uint8_t lanes[16];
        wasm_v128_bytes(stk[sp - 2], a);
        wasm_v128_bytes(stk[sp - 1], b);
        for (i = 0; i < 8; i++) {
            lanes[i] = (uint8_t)(in->imm >> (8 * i));
            lanes[8 + i] = (uint8_t)(in->immhi >> (8 * i));
        }
        for (i = 0; i < 16; i++)
            r[i] = lanes[i] < 16 ? a[lanes[i]]
                                 : b[lanes[i] - 16];
        sp -= 2;
        stk[sp++] = wasm_v128_slot(r);
        *spp = sp;
        return WASM_OK;
    }
    if (sub == 14 || sub == 256) { /* swizzle / relaxed */
        wasm_v128_bytes(stk[sp - 2], a);
        wasm_v128_bytes(stk[sp - 1], b);
        for (i = 0; i < 16; i++)
            r[i] = b[i] < 16 ? a[b[i]] : 0;
        sp -= 2;
        stk[sp++] = wasm_v128_slot(r);
        *spp = sp;
        return WASM_OK;
    }
    if (sub >= 15 && sub <= 20) { /* splat */
        static const int8_t sz[6] = {1,2,4,8,4,8};
        int size = sz[sub - 15];
        uint64_t v = stk[sp - 1].lo;
        sp--;
        for (i = 0; i < 16 / size; i++)
            wasm_lane_put(r, i, size, v);
        stk[sp++] = wasm_v128_slot(r);
        *spp = sp;
        return WASM_OK;
    }
    if (sub >= 21 && sub <= 34) { /* extract/replace */
        static const int8_t sz[7] = {1,2,4,8,4,8,0};
        int shape, is_replace, size;
        if (sub <= 26) {
            shape = (sub - 21) / 3;
            is_replace = (sub - 21) % 3 == 2;
        } else {
            shape = 2 + (sub - 27) / 2;
            is_replace = (sub - 27) % 2 == 1;
        }
        size = sz[shape];
        if (is_replace) {
            uint64_t v = stk[sp - 1].lo;
            wasm_v128_bytes(stk[sp - 2], r);
            wasm_lane_put(r, in->a, size, v);
            sp -= 2;
            stk[sp++] = wasm_v128_slot(r);
        } else {
            uint64_t v;
            wasm_v128_bytes(stk[sp - 1], a);
            v = wasm_lane_get(a, in->a, size);
            if ((sub == 21 || sub == 24) &&
                (v & (1ULL << (size * 8 - 1))))
                v |= (~(uint64_t)0) << (size * 8);
            if (size == 4 && shape == 2)
                v &= 0xffffffffu;
            sp--;
            stk[sp].hi = 0;
            stk[sp++].lo = v;
        }
        *spp = sp;
        return WASM_OK;
    }
    /* everything else: pop operands into a (and b, c) */
    {
        uint8_t ins[3], out;
        int memsize, lane_max, nin = 0;
        wasm_simd_info(sub, ins, &out, &memsize, &lane_max);
        for (i = 0; i < 3; i++)
            if (ins[i])
                nin++;
        if (nin >= 1)
            wasm_v128_bytes(stk[sp - nin], a);
        if (nin >= 2 && ins[1] == WT_V128)
            wasm_v128_bytes(stk[sp - nin + 1], b);
        if (nin >= 3)
            wasm_v128_bytes(stk[sp - nin + 2], c);
        /* shift amount rides in b slot scalar */
        if ((sub >= 107 && sub <= 109) ||
            (sub >= 139 && sub <= 141) ||
            (sub >= 171 && sub <= 173) ||
            (sub >= 203 && sub <= 205)) {
            int size = sub < 128 ? 1 : sub < 160 ? 2 :
                       sub < 192 ? 4 : 8;
            int bits = size * 8;
            uint32_t sh = (uint32_t)stk[sp - 1].lo % bits;
            int kind = sub % 32;  /* 11 shl 12 shr_s 13 shr_u
                                     within each shape base
                                     96/128/160/192: offsets
                                     11,12,13 */
            for (i = 0; i < 16 / size; i++) {
                uint64_t v = wasm_lane_get(a, i, size);
                if (kind == 11)
                    v = (v << sh) & wasm_lane_mask(bits);
                else if (kind == 12)
                    v = (uint64_t)(wasm_lane_sext(v, bits)
                                   >> sh);
                else
                    v = v >> sh;
                wasm_lane_put(r, i, size, v);
            }
            sp -= 2;
            stk[sp++] = wasm_v128_slot(r);
            *spp = sp;
            return WASM_OK;
        }
        sp -= nin;
    }
    /* float shapes */
    if ((sub >= 65 && sub <= 76) ||
        (sub >= 103 && sub <= 106) ||
        sub == 116 || sub == 117 || sub == 122 ||
        sub == 148 ||
        (sub >= 224 && sub <= 247) ||
        (sub >= 261 && sub <= 264) ||
        (sub >= 269 && sub <= 272)) {
        int is64 = (sub >= 71 && sub <= 76) ||
                   sub == 116 || sub == 117 ||
                   sub == 122 || sub == 148 ||
                   (sub >= 236 && sub <= 247) ||
                   sub == 263 || sub == 264 ||
                   sub == 271 || sub == 272;
        int n = is64 ? 2 : 4;
        int size = is64 ? 8 : 4;
        for (i = 0; i < n; i++) {
            uint64_t ab = wasm_lane_get(a, i, size);
            uint64_t bb = wasm_lane_get(b, i, size);
            uint64_t rb = 0;
            if (!is64) {
                float x = wasm_f32(ab), y = wasm_f32(bb), z = 0;
                if (sub >= 65 && sub <= 70) {
                    int t = sub - 65;
                    int res = t == 0 ? x == y : t == 1 ? x != y :
                              t == 2 ? x < y : t == 3 ? x > y :
                              t == 4 ? x <= y : x >= y;
                    rb = res ? 0xffffffffu : 0;
                    wasm_lane_put(r, i, 4, rb);
                    continue;
                }
                switch (sub) {
                case 103: z = wasm_f32_round(x, 0); break;
                case 104: z = wasm_f32_round(x, 1); break;
                case 105: z = wasm_f32_round(x, 2); break;
                case 106: z = wasm_f32_round(x, 3); break;
                case 224: rb = ab & 0x7fffffffu; break;
                case 225: rb = ab ^ 0x80000000u; break;
                case 227:
                    z = x < 0 ? wasm_f32(0x7fc00000u)
                              : wasm_sqrt_f(x);
                    break;
                case 228: z = x + y; break;
                case 229: z = x - y; break;
                case 230: z = x * y; break;
                case 231: z = x / y; break;
                case 232: case 269: z = wasm_fmin_f(x, y); break;
                case 233: case 270: z = wasm_fmax_f(x, y); break;
                case 234: z = y < x ? y : x; break;
                case 235: z = x < y ? y : x; break;
                case 261: case 262: {
                    float w = wasm_f32(wasm_lane_get(c, i, 4));
                    z = sub == 261 ? x * y + w
                                   : -(x * y) + w;
                    break;
                }
                default: z = x; break;
                }
                if (sub != 224 && sub != 225) {
                    rb = wasm_qnan32(wasm_f32bits(z));
                    if (sub == 234 || sub == 235)
                        rb = wasm_f32bits(z);
                }
                wasm_lane_put(r, i, 4, rb);
            } else {
                double x = wasm_f64(ab), y = wasm_f64(bb), z = 0;
                if (sub >= 71 && sub <= 76) {
                    int t = sub - 71;
                    int res = t == 0 ? x == y : t == 1 ? x != y :
                              t == 2 ? x < y : t == 3 ? x > y :
                              t == 4 ? x <= y : x >= y;
                    rb = res ? ~(uint64_t)0 : 0;
                    wasm_lane_put(r, i, 8, rb);
                    continue;
                }
                switch (sub) {
                case 116: z = wasm_f64_round(x, 0); break;
                case 117: z = wasm_f64_round(x, 1); break;
                case 122: z = wasm_f64_round(x, 2); break;
                case 148: z = wasm_f64_round(x, 3); break;
                case 236: rb = ab & 0x7fffffffffffffffULL; break;
                case 237: rb = ab ^ 0x8000000000000000ULL; break;
                case 239:
                    z = x < 0 ? wasm_f64(0x7ff8000000000000ULL)
                              : wasm_sqrt_d(x);
                    break;
                case 240: z = x + y; break;
                case 241: z = x - y; break;
                case 242: z = x * y; break;
                case 243: z = x / y; break;
                case 244: case 271: z = wasm_fmin_d(x, y); break;
                case 245: case 272: z = wasm_fmax_d(x, y); break;
                case 246: z = y < x ? y : x; break;
                case 247: z = x < y ? y : x; break;
                case 263: case 264: {
                    double w = wasm_f64(wasm_lane_get(c, i, 8));
                    z = sub == 263 ? x * y + w
                                   : -(x * y) + w;
                    break;
                }
                default: z = x; break;
                }
                if (sub != 236 && sub != 237) {
                    rb = wasm_qnan64(wasm_f64bits(z));
                    if (sub == 246 || sub == 247)
                        rb = wasm_f64bits(z);
                }
                wasm_lane_put(r, i, 8, rb);
            }
        }
        stk[sp++] = wasm_v128_slot(r);
        *spp = sp;
        return WASM_OK;
    }
    /* conversions */
    if (sub == 94) {              /* demote */
        for (i = 0; i < 2; i++) {
            double x = wasm_f64(wasm_lane_get(a, i, 8));
            uint64_t rb;
            if (x != x) {
                uint64_t ab = wasm_lane_get(a, i, 8);
                rb = (uint32_t)(ab >> 63) << 31 | 0x7fc00000u |
                     ((uint32_t)(ab >> 29) & 0x3fffffu);
            } else
                rb = wasm_f32bits((float)x);
            wasm_lane_put(r, i, 4, rb);
        }
        stk[sp++] = wasm_v128_slot(r);
        *spp = sp;
        return WASM_OK;
    }
    if (sub == 95) {              /* promote low */
        for (i = 0; i < 2; i++) {
            uint64_t ab = wasm_lane_get(a, i, 4);
            float x = wasm_f32(ab);
            uint64_t rb;
            if (x != x)
                rb = (uint64_t)(uint32_t)(ab >> 31) << 63 |
                     0x7ff8000000000000ULL |
                     ((uint64_t)(ab & 0x3fffffu) << 29);
            else
                rb = wasm_f64bits((double)x);
            wasm_lane_put(r, i, 8, rb);
        }
        stk[sp++] = wasm_v128_slot(r);
        *spp = sp;
        return WASM_OK;
    }
    if (sub >= 248 && sub <= 255 || sub >= 257 && sub <= 260) {
        for (i = 0; i < 4; i++) {
            uint64_t rb = 0;
            switch (sub) {
            case 248: case 257:
                rb = wasm_trunc_sat_f64(
                    (double)wasm_f32(wasm_lane_get(a, i, 4)),
                    1, 32);
                break;
            case 249: case 258:
                rb = wasm_trunc_sat_f64(
                    (double)wasm_f32(wasm_lane_get(a, i, 4)),
                    0, 32);
                break;
            case 250:
                rb = wasm_f32bits((float)(int32_t)
                    wasm_lane_get(a, i, 4));
                break;
            case 251:
                rb = wasm_f32bits((float)(uint32_t)
                    wasm_lane_get(a, i, 4));
                break;
            case 252: case 259:
                rb = i < 2 ? wasm_trunc_sat_f64(
                    wasm_f64(wasm_lane_get(a, i, 8)), 1, 32)
                           : 0;
                break;
            case 253: case 260:
                rb = i < 2 ? wasm_trunc_sat_f64(
                    wasm_f64(wasm_lane_get(a, i, 8)), 0, 32)
                           : 0;
                break;
            case 254:
                if (i < 2)
                    wasm_lane_put(r, i, 8, wasm_f64bits(
                        (double)(int32_t)
                            wasm_lane_get(a, i, 4)));
                continue;
            case 255:
                if (i < 2)
                    wasm_lane_put(r, i, 8, wasm_f64bits(
                        (double)(uint32_t)
                            wasm_lane_get(a, i, 4)));
                continue;
            }
            wasm_lane_put(r, i, 4, rb & 0xffffffffu);
        }
        stk[sp++] = wasm_v128_slot(r);
        *spp = sp;
        return WASM_OK;
    }
    /* bitwise / bitselect / laneselect */
    if (sub >= 77 && sub <= 83 || sub >= 265 && sub <= 268) {
        if (sub == 83) {          /* any_true */
            uint64_t any = 0;
            for (i = 0; i < 16; i++)
                any |= a[i];
            stk[sp].hi = 0;
            stk[sp++].lo = any != 0;
            *spp = sp;
            return WASM_OK;
        }
        for (i = 0; i < 16; i++) {
            switch (sub) {
            case 77: r[i] = ~a[i]; break;
            case 78: r[i] = a[i] & b[i]; break;
            case 79: r[i] = a[i] & ~b[i]; break;
            case 80: r[i] = a[i] | b[i]; break;
            case 81: r[i] = a[i] ^ b[i]; break;
            default:              /* bitselect/laneselect */
                r[i] = (a[i] & c[i]) | (b[i] & ~c[i]);
                break;
            }
        }
        stk[sp++] = wasm_v128_slot(r);
        *spp = sp;
        return WASM_OK;
    }
    /* extadd pairwise */
    if (sub >= 124 && sub <= 127) {
        int esz = sub <= 125 ? 1 : 2;
        int sgn = (sub & 1) == 0;
        for (i = 0; i < 8 / esz; i++) {
            uint64_t x = wasm_lane_get(a, 2 * i, esz);
            uint64_t y = wasm_lane_get(a, 2 * i + 1, esz);
            uint64_t v;
            if (sgn)
                v = (uint64_t)(wasm_lane_sext(x, esz * 8) +
                               wasm_lane_sext(y, esz * 8));
            else
                v = x + y;
            wasm_lane_put(r, i, esz * 2, v);
        }
        stk[sp++] = wasm_v128_slot(r);
        *spp = sp;
        return WASM_OK;
    }
    /* relaxed dot */
    if (sub == 274 || sub == 275) {
        for (i = 0; i < (sub == 274 ? 8 : 4); i++) {
            int64_t acc = sub == 275
                ? (int32_t)wasm_lane_get(c, i, 4) : 0;
            int j, pairs = sub == 274 ? 2 : 4;
            for (j = 0; j < pairs; j++) {
                int idx = i * pairs + j;
                int64_t x = wasm_lane_sext(a[idx], 8);
                int64_t y = wasm_lane_sext(b[idx], 8);
                acc += x * y;
            }
            wasm_lane_put(r, i, sub == 274 ? 2 : 4,
                          (uint64_t)acc);
        }
        stk[sp++] = wasm_v128_slot(r);
        *spp = sp;
        return WASM_OK;
    }
    /* integer shapes */
    {
        int base, size, bits, off, op = -1;
        if (sub >= 35 && sub <= 64) {     /* i8/i16/i32 cmp */
            static const int8_t cmpop[10] = {
                VL_EQ, VL_NE, VL_LT_S, VL_LT_U, VL_GT_S,
                VL_GT_U, VL_LE_S, VL_LE_U, VL_GE_S, VL_GE_U
            };
            size = 1 << ((sub - 35) / 10);
            op = cmpop[(sub - 35) % 10];
            bits = size * 8;
            for (i = 0; i < 16 / size; i++)
                wasm_lane_put(r, i, size, wasm_lane_op(
                    op, wasm_lane_get(a, i, size),
                    wasm_lane_get(b, i, size), bits));
            stk[sp++] = wasm_v128_slot(r);
            *spp = sp;
            return WASM_OK;
        }
        if (sub >= 214 && sub <= 219) {   /* i64 cmp */
            static const int8_t cmpop[6] = {
                VL_EQ, VL_NE, VL_LT_S, VL_GT_S, VL_LE_S,
                VL_GE_S
            };
            op = cmpop[sub - 214];
            for (i = 0; i < 2; i++)
                wasm_lane_put(r, i, 8, wasm_lane_op(
                    op, wasm_lane_get(a, i, 8),
                    wasm_lane_get(b, i, 8), 64));
            stk[sp++] = wasm_v128_slot(r);
            *spp = sp;
            return WASM_OK;
        }
        base = sub < 128 ? 96 : sub < 160 ? 128 :
               sub < 192 ? 160 : 192;
        size = base == 96 ? 1 : base == 128 ? 2 :
               base == 160 ? 4 : 8;
        bits = size * 8;
        off = (int)sub - base;
        if (sub == 273) {         /* relaxed q15mulr */
            base = 128; size = 2; bits = 16; off = 2;
        }
        switch (off) {
        case 0: op = VL_ABS; break;
        case 1: op = VL_NEG; break;
        case 2: op = base == 96 ? VL_POPCNT : VL_Q15MULR;
            break;
        case 3: case 4: {         /* all_true / bitmask */
            uint64_t res = off == 3 ? 1 : 0;
            for (i = 0; i < 16 / size; i++) {
                uint64_t v = wasm_lane_get(a, i, size);
                if (off == 3) {
                    if (!v)
                        res = 0;
                } else if (v >> (bits - 1))
                    res |= 1ULL << i;
            }
            stk[sp].hi = 0;
            stk[sp++].lo = res;
            *spp = sp;
            return WASM_OK;
        }
        case 5: case 6: {         /* narrow */
            int sgn = off == 5;
            for (i = 0; i < 16 / size; i++) {
                const uint8_t *src = i < 8 / size ? a : b;
                int idx = i % (8 / size);
                int64_t v = wasm_lane_sext(
                    wasm_lane_get(src, idx, size * 2),
                    bits * 2);
                wasm_lane_put(r, i, size,
                              sgn ? wasm_sat_s(v, bits)
                                  : wasm_sat_u(v, bits));
            }
            stk[sp++] = wasm_v128_slot(r);
            *spp = sp;
            return WASM_OK;
        }
        case 7: case 8: case 9: case 10: {  /* extend */
            int high = off == 8 || off == 10;
            int sgn = off == 7 || off == 8;
            int esz = size / 2;
            for (i = 0; i < 16 / size; i++) {
                uint64_t v = wasm_lane_get(
                    a, i + (high ? 8 / esz : 0), esz);
                if (sgn)
                    v = (uint64_t)wasm_lane_sext(v, bits / 2);
                wasm_lane_put(r, i, size, v);
            }
            stk[sp++] = wasm_v128_slot(r);
            *spp = sp;
            return WASM_OK;
        }
        case 14: op = VL_ADD; break;
        case 15: op = VL_ADD_SAT_S; break;
        case 16: op = VL_ADD_SAT_U; break;
        case 17: op = VL_SUB; break;
        case 18: op = VL_SUB_SAT_S; break;
        case 19: op = VL_SUB_SAT_U; break;
        case 21: op = VL_MUL; break;
        case 22: op = VL_MIN_S; break;
        case 23: op = VL_MIN_U; break;
        case 24: op = VL_MAX_S; break;
        case 25: op = VL_MAX_U; break;
        case 26:
            if (base == 160) {    /* dot_i16x8_s */
                for (i = 0; i < 4; i++) {
                    int64_t x0 = wasm_lane_sext(
                        wasm_lane_get(a, 2 * i, 2), 16);
                    int64_t y0 = wasm_lane_sext(
                        wasm_lane_get(b, 2 * i, 2), 16);
                    int64_t x1 = wasm_lane_sext(
                        wasm_lane_get(a, 2 * i + 1, 2), 16);
                    int64_t y1 = wasm_lane_sext(
                        wasm_lane_get(b, 2 * i + 1, 2), 16);
                    wasm_lane_put(r, i, 4,
                        (uint64_t)(x0 * y0 + x1 * y1));
                }
                stk[sp++] = wasm_v128_slot(r);
                *spp = sp;
                return WASM_OK;
            }
            op = VL_AVGR_U;
            break;
        case 27: op = VL_AVGR_U; break;
        case 28: case 29: case 30: case 31: { /* extmul */
            int high = off == 29 || off == 31;
            int sgn = off == 28 || off == 29;
            int esz = size / 2;
            for (i = 0; i < 16 / size; i++) {
                int idx = i + (high ? 8 / esz : 0);
                uint64_t x = wasm_lane_get(a, idx, esz);
                uint64_t y = wasm_lane_get(b, idx, esz);
                uint64_t v;
                if (sgn)
                    v = (uint64_t)(wasm_lane_sext(x, bits / 2) *
                                   wasm_lane_sext(y, bits / 2));
                else
                    v = x * y;
                wasm_lane_put(r, i, size, v);
            }
            stk[sp++] = wasm_v128_slot(r);
            *spp = sp;
            return WASM_OK;
        }
        default:
            return wasm_trap(err, "unsupported SIMD opcode");
        }
        for (i = 0; i < 16 / size; i++)
            wasm_lane_put(r, i, size, wasm_lane_op(
                op, wasm_lane_get(a, i, size),
                wasm_lane_get(b, i, size), bits));
        stk[sp++] = wasm_v128_slot(r);
        *spp = sp;
        return WASM_OK;
    }
}

/* Execute one atomic instruction (single-threaded agent:
 * ops are plain memory accesses with natural-alignment
 * traps; notify finds no waiters; a matching wait with a
 * finite timeout reports timed-out immediately and an
 * infinite wait traps, both stated). */
static int wasm_atomic_exec(WasmInstance *inst, WasmInstr *in,
                            WSlot *stk, int *spp,
                            WasmError *err)
{
    uint32_t sub = in->aux;
    int sp = *spp;
    WasmMemory *mem;
    uint64_t mlen, addr;
    uint8_t ins[3], out;
    int memsize, nin = 0, i;
    if (sub == 3)                 /* fence */
        return WASM_OK;
    wasm_atomic_info(sub, ins, &out, &memsize);
    for (i = 0; i < 3; i++)
        if (ins[i])
            nin++;
    mem = inst->mems[0];
    mlen = (uint64_t)mem->pages * 65536u;
    addr = (uint64_t)(uint32_t)stk[sp - nin].lo + in->imm;
    if (addr + memsize > mlen)
        return wasm_trap(err, "out of bounds memory access");
    if (addr % (uint64_t)memsize != 0)
        return wasm_trap(err, "unaligned atomic access");
    if (sub == 0) {               /* notify */
        sp -= 2;
        stk[sp].hi = 0;
        stk[sp++].lo = 0;
        *spp = sp;
        return WASM_OK;
    }
    if (sub == 1 || sub == 2) {   /* wait32/64 */
        uint64_t cur = 0, expect = stk[sp - 2].lo;
        int64_t timeout = (int64_t)stk[sp - 1].lo;
        for (i = memsize - 1; i >= 0; i--)
            cur = (cur << 8) | mem->data[addr + i];
        if (memsize == 4)
            expect &= 0xffffffffu;
        sp -= 3;
        if (cur != expect) {
            stk[sp].hi = 0;
            stk[sp++].lo = 1;     /* not-equal */
            *spp = sp;
            return WASM_OK;
        }
        if (timeout < 0)
            return wasm_trap(err,
                "atomic wait would block single-threaded agent");
        stk[sp].hi = 0;
        stk[sp++].lo = 2;         /* timed-out */
        *spp = sp;
        return WASM_OK;
    }
    {
        int kind = (sub - 0x10) / 7;
        uint64_t mask = wasm_lane_mask(memsize * 8);
        uint64_t cur = 0, val, res;
        for (i = memsize - 1; i >= 0; i--)
            cur = (cur << 8) | mem->data[addr + i];
        if (kind == 0) {          /* load */
            sp -= 1;
            stk[sp].hi = 0;
            stk[sp++].lo = cur;
            *spp = sp;
            return WASM_OK;
        }
        val = stk[sp - 1].lo & mask;
        if (kind == 1) {          /* store */
            sp -= 2;
            for (i = 0; i < memsize; i++)
                mem->data[addr + i] =
                    (uint8_t)(val >> (8 * i));
            *spp = sp;
            return WASM_OK;
        }
        if (kind == 8) {          /* cmpxchg */
            uint64_t expect = stk[sp - 2].lo & mask;
            res = cur == expect ? val : cur;
            sp -= 3;
        } else {
            switch (kind) {
            case 2: res = cur + val; break;
            case 3: res = cur - val; break;
            case 4: res = cur & val; break;
            case 5: res = cur | val; break;
            case 6: res = cur ^ val; break;
            default: res = val; break;   /* xchg */
            }
            sp -= 2;
        }
        res &= mask;
        for (i = 0; i < memsize; i++)
            mem->data[addr + i] = (uint8_t)(res >> (8 * i));
        stk[sp].hi = 0;
        stk[sp++].lo = cur;
        *spp = sp;
        return WASM_OK;
    }
}

static int wasm_exec_host(WasmFuncInst *f,
                          const WSlot *arg_slots,
                          WSlot *ret_slots, WasmError *err)
{
    WasmVal abuf[32], rbuf[32];
    WasmVal *args = abuf, *rets = rbuf;
    int i, rc;
    if (f->sig->nparams > 32) {
        args = (WasmVal *)wasm_calloc(f->sig->nparams,
                                      sizeof(WasmVal));
        if (!args)
            return wasm_trap(err, "out of memory");
    }
    if (f->sig->nresults > 32) {
        rets = (WasmVal *)wasm_calloc(f->sig->nresults,
                                      sizeof(WasmVal));
        if (!rets) {
            if (args != abuf) free(args);
            return wasm_trap(err, "out of memory");
        }
    }
    for (i = 0; i < f->sig->nparams; i++) {
        args[i].type = f->sig->params[i];
        args[i].v = arg_slots[i].lo;
        args[i].vhi = arg_slots[i].hi;
    }
    for (i = 0; i < f->sig->nresults; i++) {
        rets[i].type = f->sig->results[i];
        rets[i].v = 0;
        rets[i].vhi = 0;
    }
    rc = f->host_fn(f->host_ctx, f->host_id, args,
                    f->sig->nparams, rets, f->sig->nresults,
                    err);
    if (rc == WASM_OK)
        for (i = 0; i < f->sig->nresults; i++) {
            ret_slots[i].lo = rets[i].v;
            ret_slots[i].hi = rets[i].vhi;
        }
    if (args != abuf) free(args);
    if (rets != rbuf) free(rets);
    return rc;
}

/* ---------- GC execution ---------- */
/* runtime type test: cat = operand category
 * (0 GC value, 1 funcref, 2 externref, 3 exnref) */
/* callee's declared type is a subtype of m->types[t]
 * (same-module identity via super chain; cross-module
 * falls back to folded structural equality, stated) */
static int wasm_func_subtype_of(WasmFuncInst *f,
                                WasmModule *m, int t)
{
    if (f->inst && f->inst->mod == m &&
        f->funcidx >= 0 && f->funcidx < m->nfuncs) {
        int ct = m->func_type_idx[f->funcidx], guard = 0;
        while (ct >= 0 && guard++ < 10000) {
            if (ct == t)
                return 1;
            ct = m->types[ct].super_idx;
        }
        return 0;
    }
    return wasm_type_equal(f->sig, &m->types[t]);
}
static int wasm_gc_test(WasmModule *m, uint64_t val, int cat,
                        int64_t ht, int nullable, int exact)
{
    WasmGcObj *o;
    if (!val)
        return nullable;
    if (ht >= 0) {
        const WasmFuncType *ct;
        if (ht >= m->ntypes)
            return 0;
        ct = &m->types[ht];
        if (ct->kind == 0) { /* concrete func type */
            WasmFuncInst *f;
            if (cat != 1)
                return 0;
            f = (WasmFuncInst *)(uintptr_t)val;
            (void)ct;
            if (exact)
                return f->inst && f->inst->mod == m &&
                       f->funcidx >= 0 &&
                       f->funcidx < m->nfuncs &&
                       m->func_type_idx[f->funcidx] == (int)ht;
            return wasm_func_subtype_of(f, m, (int)ht);
        }
        if (cat != 0 || wasm_gc_is_i31(val))
            return 0;
        o = (WasmGcObj *)(uintptr_t)val;
        if (o->kind != ct->kind)
            return 0;
        if (o->mod != m)
            return !exact; /* cross-module: kind match
                              only, canonical equivalence
                              not distinguished (stated) */
        if (exact)
            return o->type_idx == (int)ht;
        {
            int t = o->type_idx, guard = 0;
            while (t >= 0 && guard++ < 10000) {
                if (t == (int)ht)
                    return 1;
                t = m->types[t].super_idx;
            }
            return 0;
        }
    }
    switch ((int)ht) {
    case -18: /* any */
        return cat == 0;
    case -19: /* eq */
        if (cat != 0)
            return 0;
        if (wasm_gc_is_i31(val))
            return 1;
        return ((WasmGcObj *)(uintptr_t)val)->kind <= 2;
    case -20: /* i31 */
        return cat == 0 && wasm_gc_is_i31(val);
    case -21: /* struct */
        return cat == 0 && !wasm_gc_is_i31(val) &&
               ((WasmGcObj *)(uintptr_t)val)->kind == 1;
    case -22: /* array */
        return cat == 0 && !wasm_gc_is_i31(val) &&
               ((WasmGcObj *)(uintptr_t)val)->kind == 2;
    case -16: return cat == 1;   /* func */
    case -17: return cat == 2;   /* extern */
    case -23: return cat == 3;   /* exn */
    default: return 0;           /* none/nofunc/... */
    }
}
static uint64_t wasm_gc_pack(uint8_t storage, uint64_t v)
{
    if (storage == WT_I8)
        return v & 0xff;
    if (storage == WT_I16)
        return v & 0xffff;
    return v;
}
static int wasm_gc_elem_size(uint8_t storage)
{
    switch (storage) {
    case WT_I8: return 1;
    case WT_I16: return 2;
    case WT_I32: case WT_F32: return 4;
    case WT_I64: case WT_F64: return 8;
    case WT_V128: return 16;
    default: return 0;
    }
}
static WasmGcObj *wasm_gc_array_new(WasmModule *m, int t,
                                    uint32_t len,
                                    WasmError *err)
{
    WasmGcObj *o;
    if (len > (1u << 20)) {
        wasm_trap(err, "array too large");
        return 0;
    }
    o = wasm_gc_new(2, m, t, len);
    if (!o)
        wasm_trap(err, "out of memory");
    return o;
}
/* execute one 0xFB instruction except br_on_cast[_fail]
 * (handled in the frame for pc control) */
static int wasm_gc_exec(WasmInstance *inst, WasmInstr *in,
                        WSlot *stk, int *spp,
                        WasmError *err)
{
    WasmModule *m = inst->mod;
    int sub = in->aux;
    int sp = *spp;
    if (sub == 20 || sub == 21 || sub == 22 || sub == 23) {
        int64_t ht = (int64_t)in->imm;
        int nullable = (sub & 1) != 0;
        int ok = wasm_gc_test(
            m, stk[sp - 1].lo, (int)(in->immhi & 0xff), ht,
            nullable, (int)((in->immhi >> 8) & 1));
        if (sub < 22) { /* ref.test */
            stk[sp - 1].lo = (uint64_t)ok;
            stk[sp - 1].hi = 0;
        } else if (!ok) { /* ref.cast */
            return wasm_trap(err, "cast failure");
        }
        return WASM_OK;
    }
    if (sub == 26) { /* any.convert_extern */
        stk[sp - 1].lo = wasm_gc_internalize(stk[sp - 1].lo);
        return WASM_OK;
    }
    if (sub == 27) { /* extern.convert_any */
        stk[sp - 1].lo = wasm_gc_externalize(stk[sp - 1].lo);
        return WASM_OK;
    }
    if (sub == 28) { /* ref.i31 */
        stk[sp - 1].lo =
            ((stk[sp - 1].lo & 0x7fffffffu) << 1) | 1;
        stk[sp - 1].hi = 0;
        return WASM_OK;
    }
    if (sub == 29 || sub == 30) { /* i31.get_s/u */
        uint64_t v = stk[sp - 1].lo;
        if (!v || !wasm_gc_is_i31(v))
            return wasm_trap(err, "null i31 reference");
        v = (v >> 1) & 0x7fffffffu;
        if (sub == 29 && (v & 0x40000000u))
            v |= 0xffffffff80000000ULL;
        stk[sp - 1].lo = v;
        stk[sp - 1].hi = 0;
        return WASM_OK;
    }
    if (sub <= 5) { /* struct ops */
        const WasmFuncType *ct = &m->types[in->a];
        if (sub == 0 || sub == 1) {
            WasmGcObj *o = wasm_gc_new(1, m, in->a,
                                       ct->nparams);
            int j;
            if (!o)
                return wasm_trap(err, "out of memory");
            if (sub == 0)
                for (j = ct->nparams - 1; j >= 0; j--) {
                    o->fields[j] = stk[--sp];
                    o->fields[j].lo = wasm_gc_pack(
                        ct->params[j], o->fields[j].lo);
                }
            stk[sp].lo = (uint64_t)(uintptr_t)o;
            stk[sp].hi = 0;
            sp++;
        } else if (sub == 5) { /* struct.set */
            WSlot val = stk[--sp];
            WasmGcObj *o =
                (WasmGcObj *)(uintptr_t)stk[--sp].lo;
            if (!o || wasm_gc_is_i31((uint64_t)
                                     (uintptr_t)o) ||
                o->kind != 1 ||
                in->b >= (int32_t)o->len)
                return wasm_trap(err,
                                 "null struct reference");
            val.lo = wasm_gc_pack(ct->params[in->b],
                                  val.lo);
            o->fields[in->b] = val;
        } else { /* struct.get[_s|_u] */
            WasmGcObj *o =
                (WasmGcObj *)(uintptr_t)stk[sp - 1].lo;
            uint64_t v;
            if (!o || wasm_gc_is_i31(stk[sp - 1].lo) ||
                o->kind != 1 ||
                in->b >= (int32_t)o->len)
                return wasm_trap(err,
                                 "null struct reference");
            stk[sp - 1] = o->fields[in->b];
            v = stk[sp - 1].lo;
            if (sub == 3) { /* get_s */
                if (ct->params[in->b] == WT_I8 &&
                    (v & 0x80))
                    v |= ~0xffULL;
                else if (ct->params[in->b] == WT_I16 &&
                         (v & 0x8000))
                    v |= ~0xffffULL;
                stk[sp - 1].lo = v;
            }
        }
        *spp = sp;
        return WASM_OK;
    }
    /* array ops */
    {
        const WasmFuncType *ct =
            sub == 15 ? 0 : &m->types[in->a];
        if (sub == 15) { /* array.len */
            WasmGcObj *o =
                (WasmGcObj *)(uintptr_t)stk[sp - 1].lo;
            if (!o || wasm_gc_is_i31(stk[sp - 1].lo) ||
                o->kind != 2)
                return wasm_trap(err,
                                 "null array reference");
            stk[sp - 1].lo = o->len;
            stk[sp - 1].hi = 0;
            return WASM_OK;
        }
        if (sub == 6 || sub == 7) { /* new / new_default */
            uint32_t len = (uint32_t)stk[--sp].lo;
            WasmGcObj *o =
                wasm_gc_array_new(m, in->a, len, err);
            uint32_t j;
            if (!o)
                return WASM_ERR_TRAP;
            if (sub == 6) {
                WSlot val = stk[--sp];
                val.lo = wasm_gc_pack(ct->params[0],
                                      val.lo);
                for (j = 0; j < len; j++)
                    o->fields[j] = val;
            }
            stk[sp].lo = (uint64_t)(uintptr_t)o;
            stk[sp].hi = 0;
            sp++;
        } else if (sub == 8) { /* new_fixed */
            uint32_t cnt = (uint32_t)in->b, j;
            WasmGcObj *o =
                wasm_gc_array_new(m, in->a, cnt, err);
            if (!o)
                return WASM_ERR_TRAP;
            for (j = cnt; j-- > 0;) {
                o->fields[j] = stk[--sp];
                o->fields[j].lo = wasm_gc_pack(
                    ct->params[0], o->fields[j].lo);
            }
            stk[sp].lo = (uint64_t)(uintptr_t)o;
            stk[sp].hi = 0;
            sp++;
        } else if (sub == 9 || sub == 18) {
            /* new_data / init_data */
            WasmSegment *seg = &m->datas[in->b];
            uint32_t slen = inst->data_dropped[in->b]
                                ? 0 : seg->data_len;
            int esz = wasm_gc_elem_size(ct->params[0]);
            uint32_t n = (uint32_t)stk[--sp].lo;
            uint32_t src = (uint32_t)stk[--sp].lo;
            WasmGcObj *o;
            uint32_t dst = 0, j;
            if (sub == 18) {
                dst = (uint32_t)stk[--sp].lo;
                o = (WasmGcObj *)(uintptr_t)stk[--sp].lo;
                if (!o || o->kind != 2)
                    return wasm_trap(err,
                                     "null array reference");
            } else {
                o = wasm_gc_array_new(m, in->a, n, err);
                if (!o)
                    return WASM_ERR_TRAP;
            }
            if (!esz ||
                (uint64_t)src + (uint64_t)n * esz > slen ||
                (uint64_t)dst + n > o->len)
                return wasm_trap(err,
                                 "out of bounds array access");
            for (j = 0; j < n; j++) {
                uint64_t lo = 0, hi = 0;
                int k;
                const uint8_t *p =
                    seg->data + src + (size_t)j * esz;
                for (k = esz - 1; k >= 0; k--) {
                    if (k >= 8)
                        hi = (hi << 8) | p[k];
                    else
                        lo = (lo << 8) | p[k];
                }
                o->fields[dst + j].lo = lo;
                o->fields[dst + j].hi = hi;
            }
            if (sub == 9) {
                stk[sp].lo = (uint64_t)(uintptr_t)o;
                stk[sp].hi = 0;
                sp++;
            }
        } else if (sub == 10 || sub == 19) {
            /* new_elem / init_elem */
            WasmSegment *seg = &m->elems[in->b];
            uint32_t slen = inst->elem_dropped[in->b]
                                ? 0 : (uint32_t)seg->count;
            uint32_t n = (uint32_t)stk[--sp].lo;
            uint32_t src = (uint32_t)stk[--sp].lo;
            WasmGcObj *o;
            uint32_t dst = 0, j;
            if (sub == 19) {
                dst = (uint32_t)stk[--sp].lo;
                o = (WasmGcObj *)(uintptr_t)stk[--sp].lo;
                if (!o || o->kind != 2)
                    return wasm_trap(err,
                                     "null array reference");
            } else {
                o = wasm_gc_array_new(m, in->a, n, err);
                if (!o)
                    return WASM_ERR_TRAP;
            }
            if ((uint64_t)src + n > slen ||
                (uint64_t)dst + n > o->len)
                return wasm_trap(err,
                                 "out of bounds array access");
            for (j = 0; j < n; j++) {
                uint64_t v = inst->elem_vals[in->b][src + j];
                o->fields[dst + j].lo = v;
                o->fields[dst + j].hi = 0;
            }
            if (sub == 10) {
                stk[sp].lo = (uint64_t)(uintptr_t)o;
                stk[sp].hi = 0;
                sp++;
            }
        } else if (sub >= 11 && sub <= 13) {
            /* array.get[_s|_u] */
            uint32_t idx = (uint32_t)stk[--sp].lo;
            WasmGcObj *o =
                (WasmGcObj *)(uintptr_t)stk[sp - 1].lo;
            uint64_t v;
            if (!o || wasm_gc_is_i31(stk[sp - 1].lo) ||
                o->kind != 2 || idx >= o->len)
                return wasm_trap(err,
                                 "out of bounds array access");
            stk[sp - 1] = o->fields[idx];
            v = stk[sp - 1].lo;
            if (sub == 12) { /* get_s */
                if (ct->params[0] == WT_I8 && (v & 0x80))
                    v |= ~0xffULL;
                else if (ct->params[0] == WT_I16 &&
                         (v & 0x8000))
                    v |= ~0xffffULL;
                stk[sp - 1].lo = v;
            }
        } else if (sub == 14) { /* array.set */
            WSlot val = stk[--sp];
            uint32_t idx = (uint32_t)stk[--sp].lo;
            WasmGcObj *o =
                (WasmGcObj *)(uintptr_t)stk[--sp].lo;
            if (!o || o->kind != 2 || idx >= o->len)
                return wasm_trap(err,
                                 "out of bounds array access");
            val.lo = wasm_gc_pack(ct->params[0], val.lo);
            o->fields[idx] = val;
        } else if (sub == 16) { /* array.fill */
            uint32_t n = (uint32_t)stk[--sp].lo;
            WSlot val = stk[--sp];
            uint32_t dst = (uint32_t)stk[--sp].lo;
            WasmGcObj *o =
                (WasmGcObj *)(uintptr_t)stk[--sp].lo;
            uint32_t j;
            if (!o || o->kind != 2 ||
                (uint64_t)dst + n > o->len)
                return wasm_trap(err,
                                 "out of bounds array access");
            val.lo = wasm_gc_pack(ct->params[0], val.lo);
            for (j = 0; j < n; j++)
                o->fields[dst + j] = val;
        } else if (sub == 17) { /* array.copy */
            uint32_t n = (uint32_t)stk[--sp].lo;
            uint32_t src = (uint32_t)stk[--sp].lo;
            WasmGcObj *so =
                (WasmGcObj *)(uintptr_t)stk[--sp].lo;
            uint32_t dst = (uint32_t)stk[--sp].lo;
            WasmGcObj *o =
                (WasmGcObj *)(uintptr_t)stk[--sp].lo;
            if (!o || o->kind != 2 || !so ||
                so->kind != 2 ||
                (uint64_t)dst + n > o->len ||
                (uint64_t)src + n > so->len)
                return wasm_trap(err,
                                 "out of bounds array access");
            memmove(o->fields + dst, so->fields + src,
                    (size_t)n * sizeof(WSlot));
        } else {
            return wasm_trap(err, "unsupported GC opcode");
        }
        *spp = sp;
        return WASM_OK;
    }
}

static int wasm_exec_frame(WasmInstance *inst, WasmFuncInst *f,
                           const WSlot *arg_slots,
                           WSlot *ret_slots, WasmError *err)
{
    WasmModule *m;
    WasmFunc *fn;
    WSlot *locals, *stk;
    int base, need, sp = 0, pc = 0, i;
    int budget = 8192;
    int frame_hbase;
    if (f->is_host)
        return wasm_exec_host(f, arg_slots, ret_slots, err);
    inst = f->inst;
    m = inst->mod;
    fn = &m->funcs[f->funcidx - m->nimp_funcs];
    if (inst->depth >= WASM_MAX_DEPTH) {
        wasm_err_set(err, WASM_ERR_RANGE,
                     "call stack exhausted");
        return WASM_ERR_RANGE;
    }
    need = fn->nlocals + fn->max_stack;
    base = inst->sp_top;
    if (base + need > inst->vstack_cap) {
        wasm_err_set(err, WASM_ERR_RANGE,
                     "call stack exhausted");
        return WASM_ERR_RANGE;
    }
    locals = inst->vstack + base;
    stk = locals + fn->nlocals;
    for (i = 0; i < f->sig->nparams; i++)
        locals[i] = arg_slots[i];
    for (i = f->sig->nparams; i < fn->nlocals; i++) {
        locals[i].lo = 0;
        locals[i].hi = 0;
    }
    inst->sp_top = base + need;
    inst->depth++;
    frame_hbase = inst->htop;
exec_loop:
    for (;;) {
        WasmInstr *in;
        if (--budget == 0) {
            budget = 8192;
            inst->steps += 8192;
            if (inst->interrupt_cb &&
                inst->interrupt_cb(inst->interrupt_ctx)) {
                wasm_err_set(err, WASM_ERR_HOST, "interrupted");
                goto trap;
            }
        }
        in = &fn->code[pc++];
        switch (in->op) {
        case 0x1f: { /* try_table: push handler */
            if (inst->htop >= inst->hcap) {
                int ncap = inst->hcap ? inst->hcap * 2 : 64;
                void *np = realloc(inst->handlers,
                    (size_t)ncap * sizeof(*inst->handlers));
                if (!np) {
                    wasm_err_set(err, WASM_ERR_NOMEM,
                                 "out of memory");
                    goto trap;
                }
                inst->handlers = np;
                inst->hcap = ncap;
            }
            inst->handlers[inst->htop].pool_off = in->a;
            inst->handlers[inst->htop].ncatch = in->aux;
            inst->handlers[inst->htop].try_pc = pc - 1;
            inst->handlers[inst->htop].end_pc = in->b;
            inst->htop++;
            break;
        }
        case 0x08: case 0x0a: { /* throw / throw_ref */
            WasmExn *exn;
            if (in->op == 0x08) {
                exn = wasm_exn_new(inst->tags[in->a],
                                   stk + sp - in->aux);
                sp -= in->aux;
                if (!exn) {
                    wasm_err_set(err, WASM_ERR_NOMEM,
                                 "out of memory");
                    goto trap;
                }
            } else {
                exn = (WasmExn *)(uintptr_t)stk[--sp].lo;
                if (!exn) {
                    wasm_trap(err, "null exception");
                    goto trap;
                }
                wasm_exn_ref(exn);
            }
            if (wasm_pending_exn)
                wasm_exn_unref(wasm_pending_exn);
            wasm_pending_exn = exn;
            wasm_err_set(err, WASM_ERR_EXN, "exception");
            goto raise;
        }
        case 0x12: case 0x13: { /* return_call[_indirect] */
            WasmFuncInst *callee;
            int np = in->aux;
            if (in->op == 0x12) {
                callee = inst->funcs[in->a];
            } else {
                WasmTable *t = inst->tables[in->b];
                uint32_t idx = (uint32_t)stk[--sp].lo;
                if (idx >= t->size) {
                    wasm_trap(err, "undefined element");
                    goto trap;
                }
                callee = (WasmFuncInst *)(uintptr_t)
                    t->elems[idx];
                if (!callee) {
                    wasm_trap(err, "uninitialized element");
                    goto trap;
                }
                if (!wasm_func_subtype_of(callee, m,
                                          in->a)) {
                    wasm_trap(err,
                        "indirect call type mismatch");
                    goto trap;
                }
            }
            wasm_tail_args = (WSlot *)wasm_calloc(
                np, sizeof(WSlot));
            if (np && !wasm_tail_args) {
                wasm_err_set(err, WASM_ERR_NOMEM,
                             "out of memory");
                goto trap;
            }
            if (np)
                memcpy(wasm_tail_args, stk + sp - np,
                       (size_t)np * sizeof(WSlot));
            wasm_tail_callee = callee;
            wasm_err_set(err, WASM_ERR_TAIL, "tail call");
            goto trap;
        }
        case WOP_FD: {
            int rc = wasm_simd_exec(inst, in, stk, &sp, err);
            if (rc != WASM_OK)
                goto trap;
            break;
        }
        case WOP_FE: {
            int rc = wasm_atomic_exec(inst, in, stk, &sp, err);
            if (rc != WASM_OK)
                goto trap;
            break;
        }
        case 0x00:
            wasm_trap(err, "unreachable");
            goto trap;
        case 0x01: /* nop */
        case 0x02: /* block */
        case 0x03: /* loop */
            break;
        case WOP_END:
            if (in->aux && inst->htop > frame_hbase)
                inst->htop--;
            if (pc >= fn->ncode)
                goto finish;
            break;
        case 0x04: /* if */
            if ((uint32_t)stk[--sp].lo == 0)
                pc = in->a;
            break;
        case WOP_ELSE_BR:
        case 0x0c: { /* br */
            int arity = in->aux;
            int dest = in->b - arity;
            if (arity)
                memmove(stk + dest, stk + sp - arity,
                        (size_t)arity * sizeof(WSlot));
            sp = in->b;
            if (in->a == -2)
                goto finish;
            while (inst->htop > frame_hbase &&
                   (in->a >= inst->handlers[inst->htop - 1]
                                 .end_pc ||
                    in->a < inst->handlers[inst->htop - 1]
                                .try_pc))
                inst->htop--;
            pc = in->a;
            break;
        }
        case 0x0d: /* br_if */
            if ((uint32_t)stk[--sp].lo != 0) {
                int arity = in->aux;
                int dest = in->b - arity;
                if (arity)
                    memmove(stk + dest, stk + sp - arity,
                            (size_t)arity * sizeof(WSlot));
                sp = in->b;
                if (in->a == -2)
                    goto finish;
                while (inst->htop > frame_hbase &&
                       (in->a >= inst->handlers[inst->htop - 1]
                                     .end_pc ||
                        in->a < inst->handlers[inst->htop - 1]
                                    .try_pc))
                    inst->htop--;
                pc = in->a;
            }
            break;
        case WOP_BR_TABLE: {
            uint32_t idx = (uint32_t)stk[--sp].lo;
            int arity = in->aux;
            int slot;
            if (idx > (uint32_t)in->b)
                idx = (uint32_t)in->b;
            slot = in->a + (int)idx * 2;
            {
                int target = fn->br_pool[slot];
                int height = fn->br_pool[slot + 1];
                int dest = height - arity;
                if (arity)
                    memmove(stk + dest, stk + sp - arity,
                            (size_t)arity * sizeof(WSlot));
                sp = height;
                if (target == -2)
                    goto finish;
                while (inst->htop > frame_hbase &&
                       (target >= inst->handlers[inst->htop - 1]
                                      .end_pc ||
                        target < inst->handlers[inst->htop - 1]
                                     .try_pc))
                    inst->htop--;
                pc = target;
            }
            break;
        }
        case WOP_RETURN:
            goto finish;
        case 0x10: { /* call */
            WasmFuncInst *callee = inst->funcs[in->a];
            int np = callee->sig->nparams;
            int nr = callee->sig->nresults;
            int rc;
            sp -= np;
            rc = wasm_exec_func(inst, callee, stk + sp,
                                stk + sp, err);
            if (rc == WASM_ERR_EXN)
                goto raise;
            if (rc != WASM_OK)
                goto trap;
            sp += nr;
            break;
        }
        case 0x11: { /* call_indirect */
            WasmTable *t = inst->tables[in->b];
            uint32_t idx = (uint32_t)stk[--sp].lo;
            WasmFuncInst *callee;
            int np, nr, rc;
            if (idx >= t->size) {
                wasm_trap(err, "undefined element");
                goto trap;
            }
            callee = (WasmFuncInst *)(uintptr_t)t->elems[idx];
            if (!callee) {
                wasm_trap(err, "uninitialized element");
                goto trap;
            }
            if (!wasm_func_subtype_of(callee, m, in->a)) {
                wasm_trap(err, "indirect call type mismatch");
                goto trap;
            }
            np = callee->sig->nparams;
            nr = callee->sig->nresults;
            sp -= np;
            rc = wasm_exec_func(inst, callee, stk + sp,
                                stk + sp, err);
            if (rc == WASM_ERR_EXN)
                goto raise;
            if (rc != WASM_OK)
                goto trap;
            sp += nr;
            break;
        }
        case 0x1a: /* drop */
            sp--;
            break;
        case 0x1b: case 0x1c: { /* select */
            uint32_t c = (uint32_t)stk[--sp].lo;
            WSlot v2 = stk[--sp];
            WSlot v1 = stk[--sp];
            stk[sp++] = c ? v1 : v2;
            break;
        }
        case 0x20:
            stk[sp++] = locals[in->a];
            break;
        case 0x21:
            locals[in->a] = stk[--sp];
            break;
        case 0x22:
            locals[in->a] = stk[sp - 1];
            break;
        case 0x23:
            stk[sp].lo = inst->globals[in->a]->v;
            stk[sp].hi = inst->globals[in->a]->vhi;
            sp++;
            break;
        case 0x24: {
            WasmGlobal *g = inst->globals[in->a];
            uint64_t val = stk[sp - 1].lo;
            uint64_t valhi = stk[sp - 1].hi;
            sp--;
            if (g->type == WT_FUNCREF) {
                if (g->v)
                    wasm_funcinst_unref(
                        (WasmFuncInst *)(uintptr_t)g->v);
                if (val)
                    wasm_funcinst_ref(
                        (WasmFuncInst *)(uintptr_t)val);
            }
            g->v = val;
            g->vhi = valhi;
            break;
        }
        case 0x25: { /* table.get */
            WasmTable *t = inst->tables[in->a];
            uint32_t idx = (uint32_t)stk[--sp].lo;
            if (idx >= t->size) {
                wasm_trap(err, "out of bounds table access");
                goto trap;
            }
            stk[sp].hi = 0; stk[sp++].lo = t->elems[idx];
            break;
        }
        case 0x26: { /* table.set */
            WasmTable *t = inst->tables[in->a];
            uint64_t val = stk[--sp].lo;
            uint32_t idx = (uint32_t)stk[--sp].lo;
            if (idx >= t->size) {
                wasm_trap(err, "out of bounds table access");
                goto trap;
            }
            if (t->elem_type == WT_FUNCREF) {
                if (t->elems[idx])
                    wasm_funcinst_unref(
                        (WasmFuncInst *)(uintptr_t)
                            t->elems[idx]);
                if (val)
                    wasm_funcinst_ref(
                        (WasmFuncInst *)(uintptr_t)val);
            }
            t->elems[idx] = val;
            break;
        }
        case 0x3f: /* memory.size */
            stk[sp].hi = 0; stk[sp++].lo = inst->mems[0]->pages;
            break;
        case 0x40: { /* memory.grow */
            uint32_t delta = (uint32_t)stk[--sp].lo;
            int64_t old = wasm_memory_grow(
                inst->mems[0], delta, m->max_pages);
            stk[sp].hi = 0; stk[sp++].lo = (uint64_t)(uint32_t)(int32_t)old;
            break;
        }
        case 0x41: case 0x42: case 0x43: case 0x44:
            stk[sp].hi = 0; stk[sp++].lo = in->imm;
            break;
        case 0xd0: /* ref.null */
            stk[sp].hi = 0; stk[sp++].lo = 0;
            break;
        case 0xd1: /* ref.is_null */
            stk[sp - 1].lo = stk[sp - 1].lo == 0;
            break;
        case 0xd2: /* ref.func */
            stk[sp].hi = 0; stk[sp++].lo = (uint64_t)(uintptr_t)
                inst->funcs[in->a];
            break;

        case WOP_FB: {
            int rc;
            if (in->aux == 24 || in->aux == 25) {
                /* br_on_cast / br_on_cast_fail */
                int flags = (int)(in->immhi & 0xff);
                int cat = (int)((in->immhi >> 8) & 0xff);
                int arity = (int)((in->immhi >> 16) & 0xffff);
                int ok = wasm_gc_test(
                    m, stk[sp - 1].lo, cat, (int64_t)in->imm,
                    (flags & 2) != 0,
                    (int)((in->immhi >> 32) & 1));
                int take = in->aux == 24 ? ok : !ok;
                if (take) {
                    int dest = in->b - arity;
                    if (arity)
                        memmove(stk + dest, stk + sp - arity,
                                (size_t)arity *
                                    sizeof(WSlot));
                    sp = in->b;
                    if (in->a == -2)
                        goto finish;
                    while (inst->htop > frame_hbase &&
                           (in->a >= inst->handlers
                                         [inst->htop - 1]
                                         .end_pc ||
                            in->a < inst->handlers
                                        [inst->htop - 1]
                                        .try_pc))
                        inst->htop--;
                    pc = in->a;
                }
                break;
            }
            rc = wasm_gc_exec(inst, in, stk, &sp, err);
            if (rc != WASM_OK)
                goto trap;
            break;
        }
        case 0x14: { /* call_ref */
            WasmFuncInst *callee =
                (WasmFuncInst *)(uintptr_t)stk[--sp].lo;
            int np, nr, rc;
            if (!callee) {
                wasm_trap(err, "null function reference");
                goto trap;
            }
            if (!wasm_func_subtype_of(callee, m, in->a)) {
                wasm_trap(err, "call_ref type mismatch");
                goto trap;
            }
            np = callee->sig->nparams;
            nr = callee->sig->nresults;
            sp -= np;
            rc = wasm_exec_func(inst, callee, stk + sp,
                                stk + sp, err);
            if (rc == WASM_ERR_EXN)
                goto raise;
            if (rc != WASM_OK)
                goto trap;
            sp += nr;
            break;
        }
        case 0x15: { /* return_call_ref */
            WasmFuncInst *callee =
                (WasmFuncInst *)(uintptr_t)stk[--sp].lo;
            int np = in->aux;
            if (!callee) {
                wasm_trap(err, "null function reference");
                goto trap;
            }
            if (!wasm_func_subtype_of(callee, m, in->a)) {
                wasm_trap(err, "call_ref type mismatch");
                goto trap;
            }
            wasm_tail_args = (WSlot *)wasm_calloc(
                np, sizeof(WSlot));
            if (np && !wasm_tail_args) {
                wasm_err_set(err, WASM_ERR_NOMEM,
                             "out of memory");
                goto trap;
            }
            if (np)
                memcpy(wasm_tail_args, stk + sp - np,
                       (size_t)np * sizeof(WSlot));
            wasm_tail_callee = callee;
            wasm_err_set(err, WASM_ERR_TAIL, "tail call");
            goto trap;
        }
        case 0xd3: /* ref.eq */
            sp--;
            stk[sp - 1].lo =
                stk[sp - 1].lo == stk[sp].lo;
            stk[sp - 1].hi = 0;
            break;
        case 0xd4: /* ref.as_non_null */
            if (!stk[sp - 1].lo) {
                wasm_trap(err, "null reference");
                goto trap;
            }
            break;
        case 0xd5: case 0xd6: {
            /* br_on_null / br_on_non_null */
            int is_null = stk[sp - 1].lo == 0;
            int take = in->op == 0xd5 ? is_null : !is_null;
            if (take) {
                int arity = in->aux;
                int dest = in->b - arity;
                /* stack top is the reference; label
                 * values sit below it (br_on_null) or
                 * include it as last (br_on_non_null) */
                if (arity)
                    memmove(stk + dest,
                            stk + sp - arity -
                                (in->op == 0xd5 ? 1 : 0),
                            (size_t)arity * sizeof(WSlot));
                sp = in->b;
                if (in->a == -2)
                    goto finish;
                while (inst->htop > frame_hbase &&
                       (in->a >= inst->handlers
                                     [inst->htop - 1]
                                     .end_pc ||
                        in->a < inst->handlers[inst->htop - 1]
                                    .try_pc))
                    inst->htop--;
                pc = in->a;
            } else if (in->op == 0xd6) {
                sp--; /* null reference consumed */
            }
            break;
        }
        case WOP_FC: {
            int sub = in->aux;
            if (sub <= 7) {
                uint64_t a = stk[--sp].lo;
                int bits = sub < 4 ? 32 : 64;
                int sgn = (sub & 1) == 0;
                double x = (sub == 0 || sub == 1 ||
                            sub == 4 || sub == 5)
                               ? (double)wasm_f32(a)
                               : wasm_f64(a);
                stk[sp].hi = 0; stk[sp++].lo = wasm_trunc_sat_f64(x, sgn, bits);
            } else if (sub == 8) { /* memory.init */
                WasmSegment *seg = &m->datas[in->a];
                WasmMemory *mem = inst->mems[0];
                uint32_t n = (uint32_t)stk[--sp].lo;
                uint32_t src = (uint32_t)stk[--sp].lo;
                uint32_t dst = (uint32_t)stk[--sp].lo;
                uint32_t slen = inst->data_dropped[in->a]
                                    ? 0
                                    : seg->data_len;
                if ((uint64_t)src + n > slen ||
                    (uint64_t)dst + n >
                        (uint64_t)mem->pages * 65536u) {
                    wasm_trap(err,
                              "out of bounds memory access");
                    goto trap;
                }
                if (n)
                    memcpy(mem->data + dst, seg->data + src, n);
            } else if (sub == 9) {
                inst->data_dropped[in->a] = 1;
            } else if (sub == 10) { /* memory.copy */
                WasmMemory *mem = inst->mems[0];
                uint32_t n = (uint32_t)stk[--sp].lo;
                uint32_t src = (uint32_t)stk[--sp].lo;
                uint32_t dst = (uint32_t)stk[--sp].lo;
                uint64_t mlen = (uint64_t)mem->pages * 65536u;
                if ((uint64_t)src + n > mlen ||
                    (uint64_t)dst + n > mlen) {
                    wasm_trap(err,
                              "out of bounds memory access");
                    goto trap;
                }
                if (n)
                    memmove(mem->data + dst, mem->data + src, n);
            } else if (sub == 11) { /* memory.fill */
                WasmMemory *mem = inst->mems[0];
                uint32_t n = (uint32_t)stk[--sp].lo;
                uint32_t val = (uint32_t)stk[--sp].lo;
                uint32_t dst = (uint32_t)stk[--sp].lo;
                if ((uint64_t)dst + n >
                    (uint64_t)mem->pages * 65536u) {
                    wasm_trap(err,
                              "out of bounds memory access");
                    goto trap;
                }
                if (n)
                    memset(mem->data + dst, (int)val, n);
            } else if (sub == 12) { /* table.init */
                WasmSegment *seg = &m->elems[in->a];
                WasmTable *t = inst->tables[in->b];
                uint32_t n = (uint32_t)stk[--sp].lo;
                uint32_t src = (uint32_t)stk[--sp].lo;
                uint32_t dst = (uint32_t)stk[--sp].lo;
                uint32_t slen = inst->elem_dropped[in->a]
                                    ? 0
                                    : (uint32_t)seg->count;
                uint32_t j;
                if ((uint64_t)src + n > slen ||
                    (uint64_t)dst + n > t->size) {
                    wasm_trap(err,
                              "out of bounds table access");
                    goto trap;
                }
                for (j = 0; j < n; j++) {
                    uint64_t val =
                        inst->elem_vals[in->a][src + j];
                    if (t->elem_type == WT_FUNCREF) {
                        if (t->elems[dst + j])
                            wasm_funcinst_unref(
                                (WasmFuncInst *)(uintptr_t)
                                    t->elems[dst + j]);
                        if (val)
                            wasm_funcinst_ref(
                                (WasmFuncInst *)(uintptr_t)val);
                    }
                    t->elems[dst + j] = val;
                }
            } else if (sub == 13) {
                inst->elem_dropped[in->a] = 1;
            } else if (sub == 14) { /* table.copy */
                WasmTable *dt = inst->tables[in->a];
                WasmTable *st = inst->tables[in->b];
                uint32_t n = (uint32_t)stk[--sp].lo;
                uint32_t src = (uint32_t)stk[--sp].lo;
                uint32_t dst = (uint32_t)stk[--sp].lo;
                uint32_t j;
                if ((uint64_t)src + n > st->size ||
                    (uint64_t)dst + n > dt->size) {
                    wasm_trap(err,
                              "out of bounds table access");
                    goto trap;
                }
                if (dst <= src) {
                    for (j = 0; j < n; j++) {
                        uint64_t val = st->elems[src + j];
                        if (dt->elem_type == WT_FUNCREF) {
                            if (dt->elems[dst + j])
                                wasm_funcinst_unref(
                                    (WasmFuncInst *)(uintptr_t)
                                        dt->elems[dst + j]);
                            if (val)
                                wasm_funcinst_ref(
                                    (WasmFuncInst *)(uintptr_t)
                                        val);
                        }
                        dt->elems[dst + j] = val;
                    }
                } else {
                    for (j = n; j-- > 0;) {
                        uint64_t val = st->elems[src + j];
                        if (dt->elem_type == WT_FUNCREF) {
                            if (dt->elems[dst + j])
                                wasm_funcinst_unref(
                                    (WasmFuncInst *)(uintptr_t)
                                        dt->elems[dst + j]);
                            if (val)
                                wasm_funcinst_ref(
                                    (WasmFuncInst *)(uintptr_t)
                                        val);
                        }
                        dt->elems[dst + j] = val;
                    }
                }
            } else if (sub == 15) { /* table.grow */
                WasmTable *t = inst->tables[in->a];
                uint32_t delta = (uint32_t)stk[--sp].lo;
                uint64_t init = stk[--sp].lo;
                uint32_t old_size = t->size;
                int64_t old = wasm_table_grow(t, delta, init);
                if (old >= 0 &&
                    t->elem_type == WT_FUNCREF && init) {
                    uint32_t j;
                    for (j = old_size; j < t->size; j++)
                        wasm_funcinst_ref(
                            (WasmFuncInst *)(uintptr_t)init);
                }
                stk[sp].hi = 0; stk[sp++].lo = (uint64_t)(uint32_t)(int32_t)old;
            } else if (sub == 16) { /* table.size */
                stk[sp].hi = 0; stk[sp++].lo = inst->tables[in->a]->size;
            } else if (sub == 17) { /* table.fill */
                WasmTable *t = inst->tables[in->a];
                uint32_t n = (uint32_t)stk[--sp].lo;
                uint64_t val = stk[--sp].lo;
                uint32_t dst = (uint32_t)stk[--sp].lo;
                uint32_t j;
                if ((uint64_t)dst + n > t->size) {
                    wasm_trap(err,
                              "out of bounds table access");
                    goto trap;
                }
                for (j = 0; j < n; j++) {
                    if (t->elem_type == WT_FUNCREF) {
                        if (t->elems[dst + j])
                            wasm_funcinst_unref(
                                (WasmFuncInst *)(uintptr_t)
                                    t->elems[dst + j]);
                        if (val)
                            wasm_funcinst_ref(
                                (WasmFuncInst *)(uintptr_t)val);
                    }
                    t->elems[dst + j] = val;
                }
            }
            break;
        }
        default: {
            int is_load, size, sign;
            uint8_t mt;
            if (wasm_memop_info(in->op, &is_load, &mt,
                                &size, &sign)) {
                WasmMemory *mem = inst->mems[0];
                uint64_t addr;
                if (is_load) {
                    uint64_t v = 0;
                    int j;
                    addr = (uint64_t)(uint32_t)stk[--sp].lo +
                           in->imm;
                    if (addr + size >
                        (uint64_t)mem->pages * 65536u) {
                        wasm_trap(
                            err, "out of bounds memory access");
                        goto trap;
                    }
                    for (j = size - 1; j >= 0; j--)
                        v = (v << 8) | mem->data[addr + j];
                    if (sign) {
                        if (size == 1)
                            v = (uint64_t)(int64_t)(int8_t)v;
                        else if (size == 2)
                            v = (uint64_t)(int64_t)(int16_t)v;
                        else if (size == 4)
                            v = (uint64_t)(int64_t)(int32_t)v;
                    }
                    if (mt == WT_I32)
                        v &= 0xffffffffu;
                    stk[sp].hi = 0; stk[sp++].lo = v;
                } else {
                    uint64_t val = stk[--sp].lo;
                    int j;
                    addr = (uint64_t)(uint32_t)stk[--sp].lo +
                           in->imm;
                    if (addr + size >
                        (uint64_t)mem->pages * 65536u) {
                        wasm_trap(
                            err, "out of bounds memory access");
                        goto trap;
                    }
                    for (j = 0; j < size; j++)
                        mem->data[addr + j] =
                            (uint8_t)(val >> (8 * j));
                }
                break;
            }
            /* numeric */
            {
                int op = in->op;
                uint64_t b = 0, a;
                uint8_t in1, in2, out;
                wasm_numop_sig(op, &in1, &in2, &out);
                if (in2)
                    b = stk[--sp].lo;
                a = stk[--sp].lo;
                switch (op) {
                /* i32 comparisons */
                case 0x45: stk[sp].hi = 0; stk[sp++].lo = (uint32_t)a == 0; break;
                case 0x46: stk[sp].hi = 0; stk[sp++].lo = (uint32_t)a == (uint32_t)b; break;
                case 0x47: stk[sp].hi = 0; stk[sp++].lo = (uint32_t)a != (uint32_t)b; break;
                case 0x48: stk[sp].hi = 0; stk[sp++].lo = (int32_t)a < (int32_t)b; break;
                case 0x49: stk[sp].hi = 0; stk[sp++].lo = (uint32_t)a < (uint32_t)b; break;
                case 0x4a: stk[sp].hi = 0; stk[sp++].lo = (int32_t)a > (int32_t)b; break;
                case 0x4b: stk[sp].hi = 0; stk[sp++].lo = (uint32_t)a > (uint32_t)b; break;
                case 0x4c: stk[sp].hi = 0; stk[sp++].lo = (int32_t)a <= (int32_t)b; break;
                case 0x4d: stk[sp].hi = 0; stk[sp++].lo = (uint32_t)a <= (uint32_t)b; break;
                case 0x4e: stk[sp].hi = 0; stk[sp++].lo = (int32_t)a >= (int32_t)b; break;
                case 0x4f: stk[sp].hi = 0; stk[sp++].lo = (uint32_t)a >= (uint32_t)b; break;
                /* i64 comparisons */
                case 0x50: stk[sp].hi = 0; stk[sp++].lo = a == 0; break;
                case 0x51: stk[sp].hi = 0; stk[sp++].lo = a == b; break;
                case 0x52: stk[sp].hi = 0; stk[sp++].lo = a != b; break;
                case 0x53: stk[sp].hi = 0; stk[sp++].lo = (int64_t)a < (int64_t)b; break;
                case 0x54: stk[sp].hi = 0; stk[sp++].lo = a < b; break;
                case 0x55: stk[sp].hi = 0; stk[sp++].lo = (int64_t)a > (int64_t)b; break;
                case 0x56: stk[sp].hi = 0; stk[sp++].lo = a > b; break;
                case 0x57: stk[sp].hi = 0; stk[sp++].lo = (int64_t)a <= (int64_t)b; break;
                case 0x58: stk[sp].hi = 0; stk[sp++].lo = a <= b; break;
                case 0x59: stk[sp].hi = 0; stk[sp++].lo = (int64_t)a >= (int64_t)b; break;
                case 0x5a: stk[sp].hi = 0; stk[sp++].lo = a >= b; break;
                /* f32 comparisons */
                case 0x5b: stk[sp].hi = 0; stk[sp++].lo = wasm_f32(a) == wasm_f32(b); break;
                case 0x5c: stk[sp].hi = 0; stk[sp++].lo = wasm_f32(a) != wasm_f32(b); break;
                case 0x5d: stk[sp].hi = 0; stk[sp++].lo = wasm_f32(a) < wasm_f32(b); break;
                case 0x5e: stk[sp].hi = 0; stk[sp++].lo = wasm_f32(a) > wasm_f32(b); break;
                case 0x5f: stk[sp].hi = 0; stk[sp++].lo = wasm_f32(a) <= wasm_f32(b); break;
                case 0x60: stk[sp].hi = 0; stk[sp++].lo = wasm_f32(a) >= wasm_f32(b); break;
                /* f64 comparisons */
                case 0x61: stk[sp].hi = 0; stk[sp++].lo = wasm_f64(a) == wasm_f64(b); break;
                case 0x62: stk[sp].hi = 0; stk[sp++].lo = wasm_f64(a) != wasm_f64(b); break;
                case 0x63: stk[sp].hi = 0; stk[sp++].lo = wasm_f64(a) < wasm_f64(b); break;
                case 0x64: stk[sp].hi = 0; stk[sp++].lo = wasm_f64(a) > wasm_f64(b); break;
                case 0x65: stk[sp].hi = 0; stk[sp++].lo = wasm_f64(a) <= wasm_f64(b); break;
                case 0x66: stk[sp].hi = 0; stk[sp++].lo = wasm_f64(a) >= wasm_f64(b); break;
                /* i32 arithmetic */
                case 0x67:
                    stk[sp].hi = 0; stk[sp++].lo = (uint32_t)a
                        ? __builtin_clz((uint32_t)a) : 32;
                    break;
                case 0x68:
                    stk[sp].hi = 0; stk[sp++].lo = (uint32_t)a
                        ? __builtin_ctz((uint32_t)a) : 32;
                    break;
                case 0x69:
                    stk[sp].hi = 0; stk[sp++].lo = __builtin_popcount((uint32_t)a);
                    break;
                case 0x6a: stk[sp].hi = 0; stk[sp++].lo = (uint32_t)(a + b); break;
                case 0x6b: stk[sp].hi = 0; stk[sp++].lo = (uint32_t)(a - b); break;
                case 0x6c: stk[sp].hi = 0; stk[sp++].lo = (uint32_t)(a * b); break;
                case 0x6d:
                    if ((uint32_t)b == 0) {
                        wasm_trap(err, "integer divide by zero");
                        goto trap;
                    }
                    if ((int32_t)a == INT32_MIN &&
                        (int32_t)b == -1) {
                        wasm_trap(err, "integer overflow");
                        goto trap;
                    }
                    stk[sp].hi = 0; stk[sp++].lo = (uint64_t)(uint32_t)
                        ((int32_t)a / (int32_t)b);
                    break;
                case 0x6e:
                    if ((uint32_t)b == 0) {
                        wasm_trap(err, "integer divide by zero");
                        goto trap;
                    }
                    stk[sp].hi = 0; stk[sp++].lo = (uint32_t)a / (uint32_t)b;
                    break;
                case 0x6f:
                    if ((uint32_t)b == 0) {
                        wasm_trap(err, "integer divide by zero");
                        goto trap;
                    }
                    stk[sp].hi = 0; stk[sp++].lo = ((int32_t)a == INT32_MIN &&
                                 (int32_t)b == -1)
                        ? 0
                        : (uint64_t)(uint32_t)
                              ((int32_t)a % (int32_t)b);
                    break;
                case 0x70:
                    if ((uint32_t)b == 0) {
                        wasm_trap(err, "integer divide by zero");
                        goto trap;
                    }
                    stk[sp].hi = 0; stk[sp++].lo = (uint32_t)a % (uint32_t)b;
                    break;
                case 0x71: stk[sp].hi = 0; stk[sp++].lo = (uint32_t)(a & b); break;
                case 0x72: stk[sp].hi = 0; stk[sp++].lo = (uint32_t)(a | b); break;
                case 0x73: stk[sp].hi = 0; stk[sp++].lo = (uint32_t)(a ^ b); break;
                case 0x74:
                    stk[sp].hi = 0; stk[sp++].lo = (uint32_t)a << (b & 31);
                    break;
                case 0x75:
                    stk[sp].hi = 0; stk[sp++].lo = (uint64_t)(uint32_t)
                        ((int32_t)a >> (b & 31));
                    break;
                case 0x76:
                    stk[sp].hi = 0; stk[sp++].lo = (uint32_t)a >> (b & 31);
                    break;
                case 0x77: {
                    uint32_t x = (uint32_t)a, s = b & 31;
                    stk[sp].hi = 0; stk[sp++].lo = s ? (x << s) | (x >> (32 - s)) : x;
                    break;
                }
                case 0x78: {
                    uint32_t x = (uint32_t)a, s = b & 31;
                    stk[sp].hi = 0; stk[sp++].lo = s ? (x >> s) | (x << (32 - s)) : x;
                    break;
                }
                /* i64 arithmetic */
                case 0x79:
                    stk[sp].hi = 0; stk[sp++].lo = a ? __builtin_clzll(a) : 64;
                    break;
                case 0x7a:
                    stk[sp].hi = 0; stk[sp++].lo = a ? __builtin_ctzll(a) : 64;
                    break;
                case 0x7b:
                    stk[sp].hi = 0; stk[sp++].lo = __builtin_popcountll(a);
                    break;
                case 0x7c: stk[sp].hi = 0; stk[sp++].lo = a + b; break;
                case 0x7d: stk[sp].hi = 0; stk[sp++].lo = a - b; break;
                case 0x7e: stk[sp].hi = 0; stk[sp++].lo = a * b; break;
                case 0x7f:
                    if (b == 0) {
                        wasm_trap(err, "integer divide by zero");
                        goto trap;
                    }
                    if ((int64_t)a == INT64_MIN &&
                        (int64_t)b == -1) {
                        wasm_trap(err, "integer overflow");
                        goto trap;
                    }
                    stk[sp].hi = 0; stk[sp++].lo = (uint64_t)
                        ((int64_t)a / (int64_t)b);
                    break;
                case 0x80:
                    if (b == 0) {
                        wasm_trap(err, "integer divide by zero");
                        goto trap;
                    }
                    stk[sp].hi = 0; stk[sp++].lo = a / b;
                    break;
                case 0x81:
                    if (b == 0) {
                        wasm_trap(err, "integer divide by zero");
                        goto trap;
                    }
                    stk[sp].hi = 0; stk[sp++].lo = ((int64_t)a == INT64_MIN &&
                                 (int64_t)b == -1)
                        ? 0
                        : (uint64_t)((int64_t)a % (int64_t)b);
                    break;
                case 0x82:
                    if (b == 0) {
                        wasm_trap(err, "integer divide by zero");
                        goto trap;
                    }
                    stk[sp].hi = 0; stk[sp++].lo = a % b;
                    break;
                case 0x83: stk[sp].hi = 0; stk[sp++].lo = a & b; break;
                case 0x84: stk[sp].hi = 0; stk[sp++].lo = a | b; break;
                case 0x85: stk[sp].hi = 0; stk[sp++].lo = a ^ b; break;
                case 0x86: stk[sp].hi = 0; stk[sp++].lo = a << (b & 63); break;
                case 0x87:
                    stk[sp].hi = 0; stk[sp++].lo = (uint64_t)
                        ((int64_t)a >> (b & 63));
                    break;
                case 0x88: stk[sp].hi = 0; stk[sp++].lo = a >> (b & 63); break;
                case 0x89: {
                    int s = b & 63;
                    stk[sp].hi = 0; stk[sp++].lo = s ? (a << s) | (a >> (64 - s)) : a;
                    break;
                }
                case 0x8a: {
                    int s = b & 63;
                    stk[sp].hi = 0; stk[sp++].lo = s ? (a >> s) | (a << (64 - s)) : a;
                    break;
                }
                /* f32 unary/binary */
                case 0x8b:
                    stk[sp].hi = 0; stk[sp++].lo = a & 0x7fffffffu;
                    break;
                case 0x8c:
                    stk[sp].hi = 0; stk[sp++].lo = (a ^ 0x80000000u) & 0xffffffffu;
                    break;
                case 0x8d:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f32bits(
                        (float)ceil((double)wasm_f32(a)));
                    break;
                case 0x8e:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f32bits(
                        (float)floor((double)wasm_f32(a)));
                    break;
                case 0x8f:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f32bits(
                        (float)trunc((double)wasm_f32(a)));
                    break;
                case 0x90:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f32bits(
                        (float)rint((double)wasm_f32(a)));
                    break;
                case 0x91:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f32bits(
                        wasm_sqrt_f(wasm_f32(a)));
                    break;
                case 0x92:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f32bits(
                        wasm_f32(a) + wasm_f32(b));
                    break;
                case 0x93:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f32bits(
                        wasm_f32(a) - wasm_f32(b));
                    break;
                case 0x94:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f32bits(
                        wasm_f32(a) * wasm_f32(b));
                    break;
                case 0x95:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f32bits(
                        wasm_f32(a) / wasm_f32(b));
                    break;
                case 0x96:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f32bits(wasm_fmin_f(
                        wasm_f32(a), wasm_f32(b)));
                    break;
                case 0x97:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f32bits(wasm_fmax_f(
                        wasm_f32(a), wasm_f32(b)));
                    break;
                case 0x98:
                    stk[sp].hi = 0; stk[sp++].lo = (a & 0x7fffffffu) |
                                (b & 0x80000000u);
                    break;
                /* f64 unary/binary */
                case 0x99:
                    stk[sp].hi = 0; stk[sp++].lo = a & 0x7fffffffffffffffULL;
                    break;
                case 0x9a:
                    stk[sp].hi = 0; stk[sp++].lo = a ^ 0x8000000000000000ULL;
                    break;
                case 0x9b:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f64bits(ceil(wasm_f64(a)));
                    break;
                case 0x9c:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f64bits(floor(wasm_f64(a)));
                    break;
                case 0x9d:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f64bits(trunc(wasm_f64(a)));
                    break;
                case 0x9e:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f64bits(rint(wasm_f64(a)));
                    break;
                case 0x9f:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f64bits(
                        wasm_sqrt_d(wasm_f64(a)));
                    break;
                case 0xa0:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f64bits(
                        wasm_f64(a) + wasm_f64(b));
                    break;
                case 0xa1:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f64bits(
                        wasm_f64(a) - wasm_f64(b));
                    break;
                case 0xa2:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f64bits(
                        wasm_f64(a) * wasm_f64(b));
                    break;
                case 0xa3:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f64bits(
                        wasm_f64(a) / wasm_f64(b));
                    break;
                case 0xa4:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f64bits(wasm_fmin_d(
                        wasm_f64(a), wasm_f64(b)));
                    break;
                case 0xa5:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f64bits(wasm_fmax_d(
                        wasm_f64(a), wasm_f64(b)));
                    break;
                case 0xa6:
                    stk[sp].hi = 0; stk[sp++].lo = (a & 0x7fffffffffffffffULL) |
                                (b & 0x8000000000000000ULL);
                    break;
                /* conversions */
                case 0xa7:
                    stk[sp].hi = 0; stk[sp++].lo = (uint32_t)a;
                    break;
                case 0xa8: case 0xa9: case 0xaa: case 0xab: {
                    double x = op < 0xaa
                                   ? (double)wasm_f32(a)
                                   : wasm_f64(a);
                    uint64_t v;
                    if (wasm_trunc_f64_i64(
                            x, (op & 1) == 0, 32, &v, err))
                        goto trap;
                    stk[sp].hi = 0; stk[sp++].lo = v;
                    break;
                }
                case 0xac:
                    stk[sp].hi = 0; stk[sp++].lo = (uint64_t)(int64_t)(int32_t)a;
                    break;
                case 0xad:
                    stk[sp].hi = 0; stk[sp++].lo = (uint32_t)a;
                    break;
                case 0xae: case 0xaf: case 0xb0: case 0xb1: {
                    double x = op < 0xb0
                                   ? (double)wasm_f32(a)
                                   : wasm_f64(a);
                    uint64_t v;
                    if (wasm_trunc_f64_i64(
                            x, (op & 1) == 0, 64, &v, err))
                        goto trap;
                    stk[sp].hi = 0; stk[sp++].lo = v;
                    break;
                }
                case 0xb2:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f32bits(
                        (float)(int32_t)a);
                    break;
                case 0xb3:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f32bits(
                        (float)(uint32_t)a);
                    break;
                case 0xb4:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f32bits(
                        (float)(int64_t)a);
                    break;
                case 0xb5:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f32bits((float)a);
                    break;
                case 0xb6:
                    if ((a & 0x7ff0000000000000ULL) ==
                            0x7ff0000000000000ULL &&
                        (a & 0xfffffffffffffULL)) {
                        stk[sp].hi = 0; stk[sp++].lo = (uint32_t)(a >> 63) << 31 |
                            0x7fc00000u |
                            (uint32_t)(a >> 29) & 0x3fffffu;
                    } else {
                        stk[sp].hi = 0; stk[sp++].lo = wasm_f32bits(
                            (float)wasm_f64(a));
                    }
                    break;
                case 0xb7:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f64bits(
                        (double)(int32_t)a);
                    break;
                case 0xb8:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f64bits(
                        (double)(uint32_t)a);
                    break;
                case 0xb9:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f64bits(
                        (double)(int64_t)a);
                    break;
                case 0xba:
                    stk[sp].hi = 0; stk[sp++].lo = wasm_f64bits((double)a);
                    break;
                case 0xbb:
                    if ((a & 0x7f800000u) == 0x7f800000u &&
                        (a & 0x7fffffu)) {
                        stk[sp].hi = 0; stk[sp++].lo =
                            (uint64_t)(uint32_t)(a >> 31) << 63 |
                            0x7ff8000000000000ULL |
                            (uint64_t)(a & 0x3fffffu) << 29;
                    } else {
                        stk[sp].hi = 0; stk[sp++].lo = wasm_f64bits(
                            (double)wasm_f32(a));
                    }
                    break;
                case 0xbc: case 0xbd: case 0xbe: case 0xbf:
                    stk[sp].hi = 0; stk[sp++].lo = a;
                    break;
                case 0xc0:
                    stk[sp].hi = 0; stk[sp++].lo = (uint64_t)(uint32_t)
                        (int32_t)(int8_t)a;
                    break;
                case 0xc1:
                    stk[sp].hi = 0; stk[sp++].lo = (uint64_t)(uint32_t)
                        (int32_t)(int16_t)a;
                    break;
                case 0xc2:
                    stk[sp].hi = 0; stk[sp++].lo = (uint64_t)(int64_t)(int8_t)a;
                    break;
                case 0xc3:
                    stk[sp].hi = 0; stk[sp++].lo = (uint64_t)(int64_t)(int16_t)a;
                    break;
                case 0xc4:
                    stk[sp].hi = 0; stk[sp++].lo = (uint64_t)(int64_t)(int32_t)a;
                    break;
                default:
                    wasm_trap(err, "unreachable");
                    goto trap;
                }
                /* arithmetic NaNs carry the quiet bit;
                 * abs/neg/copysign are bitwise and exempt */
                if (out == WT_F32 && op != 0x8b &&
                    op != 0x8c && op != 0x98 && op != 0xb6 &&
                    op != 0xbe)
                    stk[sp - 1].lo = wasm_qnan32(stk[sp - 1].lo);
                else if (out == WT_F64 && op != 0x99 &&
                         op != 0x9a && op != 0xa6 && op != 0xbb &&
                         op != 0xbf)
                    stk[sp - 1].lo = wasm_qnan64(stk[sp - 1].lo);
            }
            break;
        }
        }
    }
raise:
    /* search this frame's handlers, innermost first */
    while (inst->htop > frame_hbase) {
        int pool_off = inst->handlers[inst->htop - 1].pool_off;
        int ncatch = inst->handlers[inst->htop - 1].ncatch;
        int ci;
        inst->htop--;
        for (ci = 0; ci < ncatch; ci++) {
            int32_t *e = &fn->br_pool[pool_off + ci * 5];
            int kind = e[0], arity = e[4];
            int dest = e[3] - arity;
            if (kind < 2 &&
                inst->tags[e[1]] != wasm_pending_exn->tag)
                continue;
            /* match: copy args (+exnref) to label height;
             * catch_all[_ref] deliver no args */
            if (kind < 2 && wasm_pending_exn->nargs)
                memcpy(stk + dest, wasm_pending_exn->args,
                       (size_t)wasm_pending_exn->nargs *
                           sizeof(WSlot));
            if (kind == 1 || kind == 3) {
                int at = dest + (kind == 1
                                     ? wasm_pending_exn->nargs
                                     : 0);
                stk[at].lo =
                    (uint64_t)(uintptr_t)wasm_pending_exn;
                stk[at].hi = 0;
                wasm_pending_exn = 0;  /* ref transferred */
            } else {
                wasm_exn_unref(wasm_pending_exn);
                wasm_pending_exn = 0;
            }
            sp = e[3];
            err->kind = WASM_OK;
            err->msg[0] = 0;
            if (e[2] == -2)
                goto finish;
            while (inst->htop > frame_hbase &&
                   (e[2] >= inst->handlers[inst->htop - 1]
                                .end_pc ||
                    e[2] < inst->handlers[inst->htop - 1]
                               .try_pc))
                inst->htop--;
            pc = e[2];
            goto exec_loop;
        }
    }
    goto trap;
finish:
    inst->htop = frame_hbase;
    if (ret_slots && f->sig->nresults)
        memcpy(ret_slots, stk + sp - f->sig->nresults,
               (size_t)f->sig->nresults * sizeof(WSlot));
    inst->sp_top = base;
    inst->depth--;
    return WASM_OK;
trap:
    inst->htop = frame_hbase;
    inst->sp_top = base;
    inst->depth--;
    return err->kind ? err->kind : WASM_ERR_TRAP;
}

/* Tail-call trampoline: a frame that executes
 * return_call exits (freeing its vstack region and
 * depth) and reports WASM_ERR_TAIL; this wrapper then
 * runs the callee in its place, so tail-call chains use
 * constant stack.  The nearest normal caller frame
 * remains, which is unobservable. */
static int wasm_exec_func(WasmInstance *inst, WasmFuncInst *f,
                          const WSlot *arg_slots,
                          WSlot *ret_slots, WasmError *err)
{
    int rc = wasm_exec_frame(inst, f, arg_slots, ret_slots,
                             err);
    while (rc == WASM_ERR_TAIL) {
        WasmFuncInst *callee = wasm_tail_callee;
        WSlot *args = wasm_tail_args;
        wasm_tail_callee = 0;
        wasm_tail_args = 0;
        err->kind = WASM_OK;
        err->msg[0] = 0;
        rc = wasm_exec_frame(inst, callee, args, ret_slots,
                             err);
        free(args);
    }
    return rc;
}

/* call an exported function by funcidx with typed vals */
/* Take ownership of the exception in flight (after a
 * call returned WASM_ERR_EXN); clears the global. */
static WasmExn *wasm_take_pending_exn(void)
{
    WasmExn *e = wasm_pending_exn;
    wasm_pending_exn = 0;
    return e;
}

static int wasm_call(WasmInstance *inst, int funcidx,
                     const WasmVal *args, WasmVal *rets,
                     WasmError *err)
{
    WasmFuncInst *f = inst->funcs[funcidx];
    WSlot abuf[32], rbuf[32];
    WSlot *as = abuf, *rs = rbuf;
    int i, rc;
    if (f->sig->nparams > 32) {
        as = (WSlot *)wasm_calloc(f->sig->nparams,
                                      sizeof(WSlot));
        if (!as) {
            wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
            return WASM_ERR_NOMEM;
        }
    }
    if (f->sig->nresults > 32) {
        rs = (WSlot *)wasm_calloc(f->sig->nresults,
                                      sizeof(WSlot));
        if (!rs) {
            if (as != abuf) free(as);
            wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
            return WASM_ERR_NOMEM;
        }
    }
    for (i = 0; i < f->sig->nparams; i++) {
        as[i].lo = args[i].v;
        as[i].hi = args[i].vhi;
    }
    rc = wasm_exec_func(inst, f, as, rs, err);
    if (rc == WASM_OK && rets)
        for (i = 0; i < f->sig->nresults; i++) {
            rets[i].type = f->sig->results[i];
            rets[i].v = rs[i].lo;
            rets[i].vhi = rs[i].hi;
        }
    if (as != abuf) free(as);
    if (rs != rbuf) free(rs);
    return rc;
}

#endif /* WASMCORE_H */
