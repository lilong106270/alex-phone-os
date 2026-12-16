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
 *  - NOT supported (compile error): SIMD, threads/
 *    atomics/shared memory, GC, tail calls, exception
 *    handling, memory64/table64, relaxed SIMD,
 *    annotations, custom page sizes, stringref, etc.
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
    WT_UNKNOWN = 0x00
};

enum {
    WASM_OK = 0,
    WASM_ERR_COMPILE = 1, /* malformed / invalid module */
    WASM_ERR_LINK = 2,    /* import mismatch / init trap */
    WASM_ERR_TRAP = 3,    /* runtime trap */
    WASM_ERR_RANGE = 4,   /* stack overflow / resource cap */
    WASM_ERR_NOMEM = 5,
    WASM_ERR_HOST = 6     /* host callback raised (JS exc) */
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
} WasmVal;

typedef struct {
    uint8_t *params;
    uint8_t *results;
    int nparams, nresults;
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
} WasmGlobal;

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
    int kind;                     /* 0 func 1 table 2 mem 3 glob */
    WasmFuncInst *func;
    WasmTable *table;
    WasmMemory *memory;
    WasmGlobal *global;
} WasmImportVal;

/* ---------- decoded instruction ---------- */
typedef struct {
    uint16_t op;
    uint16_t aux;                 /* arity / sub-op / flags */
    int32_t a;                    /* index / target pc */
    int32_t b;                    /* height / second index */
    uint64_t imm;                 /* constant / offset */
} WasmInstr;

/* internal opcodes: real opcode for most, plus: */
enum {
    WOP_END = 0x0b,
    WOP_ELSE_BR = 0x100,          /* else: branch to end */
    WOP_BR_TABLE = 0x101,
    WOP_FC = 0x102,               /* 0xFC prefix, aux = sub */
    WOP_RETURN = 0x0f
};

typedef struct {
    int kind;                     /* 0..7 elem / 0..2 data */
    int table;                    /* elem: table idx */
    int32_t offset_expr;          /* index into const exprs, -1 */
    uint32_t *funcs;              /* elem func indices */
    uint64_t *expr_vals;          /* elem expr values (pre-init) */
    int *expr_kinds;              /* 0 null 1 funcidx 2 extern hdl */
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
    struct { uint32_t min, max; int has_max; } *def_mems;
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
        int index;
        int nops;
        struct { uint8_t op; uint64_t v; int index; }
            ops[16];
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
    uint8_t *elem_dropped;
    uint8_t *data_dropped;
    uint64_t *vstack;
    int vstack_cap;
    int sp_top;                   /* reserved slots */
    int depth;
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
    return t == WT_FUNCREF || t == WT_EXTERNREF;
}
static int wasm_is_valtype(uint8_t t)
{
    return wasm_is_num(t) || wasm_is_ref(t);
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
                                   int has_max, WasmError *err)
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
    if (pages > 65536u) {
        free(m);
        wasm_err_set(err, WASM_ERR_RANGE,
                     "memory size exceeds limit");
        return 0;
    }
    if (pages) {
        m->data = (uint8_t *)wasm_calloc(pages, 65536u);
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
    nd = (uint8_t *)realloc(m->data, (size_t)np * 65536u);
    if (!nd)
        return -1;
    memset(nd + (size_t)m->pages * 65536u, 0,
           (size_t)delta * 65536u);
    m->data = nd;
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
    for (i = 0; i < m->nexports; i++)
        free(m->exports[i].name);
    free(m->exports);
    for (i = 0; i < m->nelems; i++) {
        free(m->elems[i].funcs);
        free(m->elems[i].expr_vals);
        free(m->elems[i].expr_kinds);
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
    if (actual != expect) {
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
        case 0x02: case 0x03: case 0x04: { /* block/loop/if */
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
                int64_t ht = wr_sleb(r, 33);
                if (r->fail)
                    break;
                if (ht == -16 || ht >= 0)
                    single_result = WT_FUNCREF;
                else if (ht == -17)
                    single_result = WT_EXTERNREF;
                else {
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
                if (bt >= m->ntypes) {
                    wv_fail(v, "unknown type");
                    break;
                }
                params = m->types[bt].params;
                nparams = m->types[bt].nparams;
                results = m->types[bt].results;
                nresults = m->types[bt].nresults;
            }
            wv_pop_many(v, params, nparams);
            if (v->nctrl >= WASM_MAX_CTRL) {
                wv_fail(v, "control nesting too deep");
                break;
            }
            pc = wv_emit(v, (uint16_t)op, 0, -1, -1, 0);
            c = &v->ctrl[v->nctrl++];
            memset(c, 0, sizeof *c);
            c->op = (uint8_t)op;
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
            pc = wv_emit(v, WOP_END, 0, 0, 0, 0);
            if (c->instr_pc >= 0) {
                v->code[c->instr_pc].b = pc;
                if (c->op == 0x04 || c->op == 0x05)
                    v->code[c->instr_pc].a =
                        c->else_pc >= 0 ? c->else_pc + 1 : pc;
                else
                    v->code[c->instr_pc].a = pc;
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
            if (t >= (uint32_t)m->ntypes) {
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
            if (t1 != WT_UNKNOWN && !wasm_is_num(t1))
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
                int64_t ht = wr_sleb(r, 33);
                if (ht == -16 || ht >= 0)
                    t = WT_FUNCREF;
                else if (ht == -17)
                    t = WT_EXTERNREF;
                else {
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
            int64_t ht = wr_sleb(r, 33);
            uint8_t t;
            if (r->fail)
                break;
            if (ht == -16 || ht >= 0)
                t = WT_FUNCREF;
            else if (ht == -17)
                t = WT_EXTERNREF;
            else {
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
                    if (et != m->elems[e].elem_type) {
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
/* heap type -> our ref type; typed function references
 * collapse to funcref (execution-identical; subtyping of
 * distinct type indices is not distinguished) */
static int wp_heaptype(WParse *p, WReader *r, uint8_t *out)
{
    int64_t ht = wr_sleb(r, 33);
    if (r->fail) {
        wp_fail(p, "malformed heap type");
        return -1;
    }
    if (ht == -16 || ht >= 0)
        *out = WT_FUNCREF;
    else if (ht == -17)
        *out = WT_EXTERNREF;
    else {
        wp_fail(p, "unsupported heap type");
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
                     uint32_t *max, int *has_max, int is_mem)
{
    uint32_t flags = wr_u32leb(r);
    if (r->fail || flags > 5) {
        wp_fail(p, "invalid limits flags");
        return -1;
    }
    if (flags & 2) {
        wp_fail(p, "shared memory not supported");
        return -1;
    }
    if (flags & 4) {
        wp_fail(p, "64-bit limits not supported");
        return -1;
    }
    *min = wr_u32leb(r);
    *has_max = (flags & 1) != 0;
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
    uint8_t stack[16];
    int sp = 0, nops = 0;
    struct { uint8_t op; uint64_t v; int index; } ops[16];
    for (;;) {
        uint32_t op = wr_u8(r);
        if (r->fail) {
            wp_fail(p, "malformed constant expression");
            return -1;
        }
        if (op == 0x0b)
            break;
        if (nops >= 16) {
            wp_fail(p, "constant expression too long");
            return -1;
        }
        ops[nops].op = (uint8_t)op;
        ops[nops].v = 0;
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
    if (expect && stack[0] != expect) {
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
            m->const_exprs[idx].ops[i].index = ops[i].index;
        }
        if (nops == 1) {
            m->const_exprs[idx].v = ops[0].v;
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

static WasmModule *wasm_module_compile(const uint8_t *bytes,
                                       uint32_t len,
                                       uint32_t max_pages,
                                       WasmError *err)
{
    WParse p;
    WasmModule *m;
    WReader r;
    int last_rank = 0;
    static const int rank_of[13] = {
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 12, 10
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
        if (r.fail || id > 12 ||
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
        case 1: { /* types */
            uint32_t n = wp_count(&p, &s, "types"), i;
            if (p.fail) break;
            m->types = (WasmFuncType *)wasm_calloc(
                n, sizeof(WasmFuncType));
            if (!m->types) { wp_fail(&p, "out of memory"); break; }
            m->ntypes = (int)n;
            for (i = 0; i < n && !p.fail; i++) {
                uint32_t np_, nr, j;
                if (wr_u8(&s) != 0x60) {
                    wp_fail(&p, "unsupported type form");
                    break;
                }
                np_ = wp_count(&p, &s, "params");
                if (p.fail) break;
                if (np_ > 10000) {
                    wp_fail(&p, "too many params");
                    break;
                }
                m->types[i].params =
                    (uint8_t *)wasm_calloc(np_, 1);
                m->types[i].nparams = (int)np_;
                for (j = 0; j < np_; j++)
                    if (wp_valtype(&p, &s,
                                   &m->types[i].params[j]))
                        break;
                if (p.fail) break;
                nr = wp_count(&p, &s, "results");
                if (p.fail) break;
                if (nr > 10000) {
                    wp_fail(&p, "too many results");
                    break;
                }
                m->types[i].results =
                    (uint8_t *)wasm_calloc(nr, 1);
                m->types[i].nresults = (int)nr;
                for (j = 0; j < nr; j++)
                    if (wp_valtype(&p, &s,
                                   &m->types[i].results[j]))
                        break;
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
                    if (s.fail || t >= (uint32_t)m->ntypes) {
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
                                  &im->has_max, 0))
                        break;
                    m->nimp_tables++;
                    break;
                }
                case 2:
                    if (wp_limits(&p, &s, &im->min, &im->max,
                                  &im->has_max, 1))
                        break;
                    m->nimp_mems++;
                    break;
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
                if (s.fail || t >= (uint32_t)m->ntypes) {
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
                          &m->def_tables[i].has_max, 0);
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
                          &m->def_mems[i].has_max, 1);
            m->nmems += (int)n;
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
                if (s.fail || !m->exports[i].name || kind > 3) {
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
                        kind == 2 ? m->nmems : m->nglobals;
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
                    if (et != seg->elem_type) {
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
                        if ((!seg->expr_vals ||
                             !seg->expr_kinds) && cnt) {
                            wp_fail(&p, "out of memory");
                            break;
                        }
                        for (j = 0; j < cnt && !p.fail; j++) {
                            int ce = wp_const_expr(
                                &p, &s, seg->elem_type);
                            if (ce < 0)
                                break;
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

static uint64_t wasm_eval_const(WasmInstance *inst, int ce_idx)
{
    WasmModule *m = inst->mod;
    uint64_t stack[16];
    int sp = 0, i;
    for (i = 0; i < m->const_exprs[ce_idx].nops; i++) {
        uint8_t op = m->const_exprs[ce_idx].ops[i].op;
        uint64_t v = m->const_exprs[ce_idx].ops[i].v;
        int index = m->const_exprs[ce_idx].ops[i].index;
        switch (op) {
        case 0x23:
            stack[sp++] = inst->globals[index]->v;
            break;
        case 0xd2:
            stack[sp++] = (uint64_t)(uintptr_t)
                inst->funcs[index];
            break;
        case 0x6a:
            sp--;
            stack[sp - 1] = (uint32_t)(stack[sp - 1] +
                                       stack[sp]);
            break;
        case 0x6b:
            sp--;
            stack[sp - 1] = (uint32_t)(stack[sp - 1] -
                                       stack[sp]);
            break;
        case 0x6c:
            sp--;
            stack[sp - 1] = (uint32_t)(stack[sp - 1] *
                                       stack[sp]);
            break;
        case 0x7c:
            sp--;
            stack[sp - 1] += stack[sp];
            break;
        case 0x7d:
            sp--;
            stack[sp - 1] -= stack[sp];
            break;
        case 0x7e:
            sp--;
            stack[sp - 1] *= stack[sp];
            break;
        default: /* const / ref.null */
            stack[sp++] = v;
            break;
        }
    }
    return sp ? stack[0] : 0;
}

static int wasm_exec_func(WasmInstance *inst, WasmFuncInst *f,
                          const uint64_t *arg_slots,
                          uint64_t *ret_slots, WasmError *err);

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
    inst->elem_dropped = (uint8_t *)wasm_calloc(m->nelems, 1);
    inst->data_dropped = (uint8_t *)wasm_calloc(m->ndatas, 1);
    inst->vstack_cap = 65536;
    inst->vstack = (uint64_t *)wasm_calloc(
        inst->vstack_cap, 8);
    if ((m->nfuncs && !inst->funcs) ||
        (m->ntables && !inst->tables) ||
        (m->nmems && !inst->mems) ||
        (m->nglobals && !inst->globals) ||
        !inst->vstack) {
        wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
        goto fail;
    }
    /* imports */
    {
        int fi = 0, ti = 0, mi = 0, gi = 0;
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
            m->def_mems[i].has_max, err);
        if (!mem)
            goto fail;
        inst->mems[m->nimp_mems + i] = mem;
    }
    /* defined globals */
    for (i = 0; i < m->ndef_globals; i++) {
        uint64_t val = wasm_eval_const(
            inst, m->def_globals[i].init_expr);
        WasmGlobal *g = wasm_global_new(
            m->def_globals[i].type, m->def_globals[i].mut, val);
        if (!g) {
            wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
            goto fail;
        }
        if (g->type == WT_FUNCREF && val)
            wasm_funcinst_ref((WasmFuncInst *)(uintptr_t)val);
        inst->globals[m->nimp_globals + i] = g;
    }
    /* elem segments */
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
                inst, seg->offset_expr);
            int j;
            if ((uint64_t)off + seg->count > t->size) {
                wasm_err_set(err, WASM_ERR_LINK,
                             "out of bounds table access");
                goto fail;
            }
            for (j = 0; j < seg->count; j++) {
                uint64_t val;
                if (seg->kind <= 3) {
                    val = (uint64_t)(uintptr_t)
                        inst->funcs[seg->funcs[j]];
                } else if (seg->expr_kinds[j] == 2) {
                    val = (uint64_t)(uintptr_t)
                        inst->funcs[(int)seg->expr_vals[j]];
                } else if (seg->expr_kinds[j] == 1) {
                    val = inst->globals
                              [(int)seg->expr_vals[j]]->v;
                } else {
                    val = seg->expr_vals[j];
                }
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
                inst, seg->offset_expr);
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
    int i, nf, nt, nm, ng;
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
    inst->funcs = 0;
    inst->tables = 0;
    inst->mems = 0;
    inst->globals = 0;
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
    free(tables);
    free(mems);
    free(globals);
    free(inst->elem_dropped);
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

static int wasm_exec_host(WasmFuncInst *f,
                          const uint64_t *arg_slots,
                          uint64_t *ret_slots, WasmError *err)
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
        args[i].v = arg_slots[i];
    }
    for (i = 0; i < f->sig->nresults; i++) {
        rets[i].type = f->sig->results[i];
        rets[i].v = 0;
    }
    rc = f->host_fn(f->host_ctx, f->host_id, args,
                    f->sig->nparams, rets, f->sig->nresults,
                    err);
    if (rc == WASM_OK)
        for (i = 0; i < f->sig->nresults; i++)
            ret_slots[i] = rets[i].v;
    if (args != abuf) free(args);
    if (rets != rbuf) free(rets);
    return rc;
}

static int wasm_exec_func(WasmInstance *inst, WasmFuncInst *f,
                          const uint64_t *arg_slots,
                          uint64_t *ret_slots, WasmError *err)
{
    WasmModule *m;
    WasmFunc *fn;
    uint64_t *locals, *stk;
    int base, need, sp = 0, pc = 0, i;
    int budget = 8192;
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
    for (i = f->sig->nparams; i < fn->nlocals; i++)
        locals[i] = 0;
    inst->sp_top = base + need;
    inst->depth++;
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
        case 0x00:
            wasm_trap(err, "unreachable");
            goto trap;
        case 0x01: /* nop */
        case 0x02: /* block */
        case 0x03: /* loop */
        case WOP_END:
            if (pc >= fn->ncode)
                goto finish;
            break;
        case 0x04: /* if */
            if ((uint32_t)stk[--sp] == 0)
                pc = in->a;
            break;
        case WOP_ELSE_BR:
        case 0x0c: { /* br */
            int arity = in->aux;
            int dest = in->b - arity;
            if (arity)
                memmove(stk + dest, stk + sp - arity,
                        (size_t)arity * 8);
            sp = in->b;
            if (in->a == -2)
                goto finish;
            pc = in->a;
            break;
        }
        case 0x0d: /* br_if */
            if ((uint32_t)stk[--sp] != 0) {
                int arity = in->aux;
                int dest = in->b - arity;
                if (arity)
                    memmove(stk + dest, stk + sp - arity,
                            (size_t)arity * 8);
                sp = in->b;
                if (in->a == -2)
                    goto finish;
                pc = in->a;
            }
            break;
        case WOP_BR_TABLE: {
            uint32_t idx = (uint32_t)stk[--sp];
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
                            (size_t)arity * 8);
                sp = height;
                if (target == -2)
                    goto finish;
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
            if (rc != WASM_OK)
                goto trap;
            sp += nr;
            break;
        }
        case 0x11: { /* call_indirect */
            WasmTable *t = inst->tables[in->b];
            uint32_t idx = (uint32_t)stk[--sp];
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
            if (!wasm_type_equal(callee->sig,
                                 &m->types[in->a])) {
                wasm_trap(err, "indirect call type mismatch");
                goto trap;
            }
            np = callee->sig->nparams;
            nr = callee->sig->nresults;
            sp -= np;
            rc = wasm_exec_func(inst, callee, stk + sp,
                                stk + sp, err);
            if (rc != WASM_OK)
                goto trap;
            sp += nr;
            break;
        }
        case 0x1a: /* drop */
            sp--;
            break;
        case 0x1b: case 0x1c: { /* select */
            uint32_t c = (uint32_t)stk[--sp];
            uint64_t v2 = stk[--sp];
            uint64_t v1 = stk[--sp];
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
            stk[sp++] = inst->globals[in->a]->v;
            break;
        case 0x24: {
            WasmGlobal *g = inst->globals[in->a];
            uint64_t val = stk[--sp];
            if (g->type == WT_FUNCREF) {
                if (g->v)
                    wasm_funcinst_unref(
                        (WasmFuncInst *)(uintptr_t)g->v);
                if (val)
                    wasm_funcinst_ref(
                        (WasmFuncInst *)(uintptr_t)val);
            }
            g->v = val;
            break;
        }
        case 0x25: { /* table.get */
            WasmTable *t = inst->tables[in->a];
            uint32_t idx = (uint32_t)stk[--sp];
            if (idx >= t->size) {
                wasm_trap(err, "out of bounds table access");
                goto trap;
            }
            stk[sp++] = t->elems[idx];
            break;
        }
        case 0x26: { /* table.set */
            WasmTable *t = inst->tables[in->a];
            uint64_t val = stk[--sp];
            uint32_t idx = (uint32_t)stk[--sp];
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
            stk[sp++] = inst->mems[0]->pages;
            break;
        case 0x40: { /* memory.grow */
            uint32_t delta = (uint32_t)stk[--sp];
            int64_t old = wasm_memory_grow(
                inst->mems[0], delta, m->max_pages);
            stk[sp++] = (uint64_t)(uint32_t)(int32_t)old;
            break;
        }
        case 0x41: case 0x42: case 0x43: case 0x44:
            stk[sp++] = in->imm;
            break;
        case 0xd0: /* ref.null */
            stk[sp++] = 0;
            break;
        case 0xd1: /* ref.is_null */
            stk[sp - 1] = stk[sp - 1] == 0;
            break;
        case 0xd2: /* ref.func */
            stk[sp++] = (uint64_t)(uintptr_t)
                inst->funcs[in->a];
            break;
        case WOP_FC: {
            int sub = in->aux;
            if (sub <= 7) {
                uint64_t a = stk[--sp];
                int bits = sub < 4 ? 32 : 64;
                int sgn = (sub & 1) == 0;
                double x = (sub == 0 || sub == 1 ||
                            sub == 4 || sub == 5)
                               ? (double)wasm_f32(a)
                               : wasm_f64(a);
                stk[sp++] = wasm_trunc_sat_f64(x, sgn, bits);
            } else if (sub == 8) { /* memory.init */
                WasmSegment *seg = &m->datas[in->a];
                WasmMemory *mem = inst->mems[0];
                uint32_t n = (uint32_t)stk[--sp];
                uint32_t src = (uint32_t)stk[--sp];
                uint32_t dst = (uint32_t)stk[--sp];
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
                uint32_t n = (uint32_t)stk[--sp];
                uint32_t src = (uint32_t)stk[--sp];
                uint32_t dst = (uint32_t)stk[--sp];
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
                uint32_t n = (uint32_t)stk[--sp];
                uint32_t val = (uint32_t)stk[--sp];
                uint32_t dst = (uint32_t)stk[--sp];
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
                uint32_t n = (uint32_t)stk[--sp];
                uint32_t src = (uint32_t)stk[--sp];
                uint32_t dst = (uint32_t)stk[--sp];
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
                    uint64_t val;
                    if (seg->kind <= 3)
                        val = (uint64_t)(uintptr_t)
                            inst->funcs[seg->funcs[src + j]];
                    else if (seg->expr_kinds[src + j] == 2)
                        val = (uint64_t)(uintptr_t)inst->funcs
                            [(int)seg->expr_vals[src + j]];
                    else if (seg->expr_kinds[src + j] == 1)
                        val = inst->globals
                                  [(int)seg->expr_vals[src + j]]
                                  ->v;
                    else
                        val = seg->expr_vals[src + j];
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
                uint32_t n = (uint32_t)stk[--sp];
                uint32_t src = (uint32_t)stk[--sp];
                uint32_t dst = (uint32_t)stk[--sp];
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
                uint32_t delta = (uint32_t)stk[--sp];
                uint64_t init = stk[--sp];
                uint32_t old_size = t->size;
                int64_t old = wasm_table_grow(t, delta, init);
                if (old >= 0 &&
                    t->elem_type == WT_FUNCREF && init) {
                    uint32_t j;
                    for (j = old_size; j < t->size; j++)
                        wasm_funcinst_ref(
                            (WasmFuncInst *)(uintptr_t)init);
                }
                stk[sp++] = (uint64_t)(uint32_t)(int32_t)old;
            } else if (sub == 16) { /* table.size */
                stk[sp++] = inst->tables[in->a]->size;
            } else if (sub == 17) { /* table.fill */
                WasmTable *t = inst->tables[in->a];
                uint32_t n = (uint32_t)stk[--sp];
                uint64_t val = stk[--sp];
                uint32_t dst = (uint32_t)stk[--sp];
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
                    addr = (uint64_t)(uint32_t)stk[--sp] +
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
                    stk[sp++] = v;
                } else {
                    uint64_t val = stk[--sp];
                    int j;
                    addr = (uint64_t)(uint32_t)stk[--sp] +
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
                    b = stk[--sp];
                a = stk[--sp];
                switch (op) {
                /* i32 comparisons */
                case 0x45: stk[sp++] = (uint32_t)a == 0; break;
                case 0x46: stk[sp++] = (uint32_t)a == (uint32_t)b; break;
                case 0x47: stk[sp++] = (uint32_t)a != (uint32_t)b; break;
                case 0x48: stk[sp++] = (int32_t)a < (int32_t)b; break;
                case 0x49: stk[sp++] = (uint32_t)a < (uint32_t)b; break;
                case 0x4a: stk[sp++] = (int32_t)a > (int32_t)b; break;
                case 0x4b: stk[sp++] = (uint32_t)a > (uint32_t)b; break;
                case 0x4c: stk[sp++] = (int32_t)a <= (int32_t)b; break;
                case 0x4d: stk[sp++] = (uint32_t)a <= (uint32_t)b; break;
                case 0x4e: stk[sp++] = (int32_t)a >= (int32_t)b; break;
                case 0x4f: stk[sp++] = (uint32_t)a >= (uint32_t)b; break;
                /* i64 comparisons */
                case 0x50: stk[sp++] = a == 0; break;
                case 0x51: stk[sp++] = a == b; break;
                case 0x52: stk[sp++] = a != b; break;
                case 0x53: stk[sp++] = (int64_t)a < (int64_t)b; break;
                case 0x54: stk[sp++] = a < b; break;
                case 0x55: stk[sp++] = (int64_t)a > (int64_t)b; break;
                case 0x56: stk[sp++] = a > b; break;
                case 0x57: stk[sp++] = (int64_t)a <= (int64_t)b; break;
                case 0x58: stk[sp++] = a <= b; break;
                case 0x59: stk[sp++] = (int64_t)a >= (int64_t)b; break;
                case 0x5a: stk[sp++] = a >= b; break;
                /* f32 comparisons */
                case 0x5b: stk[sp++] = wasm_f32(a) == wasm_f32(b); break;
                case 0x5c: stk[sp++] = wasm_f32(a) != wasm_f32(b); break;
                case 0x5d: stk[sp++] = wasm_f32(a) < wasm_f32(b); break;
                case 0x5e: stk[sp++] = wasm_f32(a) > wasm_f32(b); break;
                case 0x5f: stk[sp++] = wasm_f32(a) <= wasm_f32(b); break;
                case 0x60: stk[sp++] = wasm_f32(a) >= wasm_f32(b); break;
                /* f64 comparisons */
                case 0x61: stk[sp++] = wasm_f64(a) == wasm_f64(b); break;
                case 0x62: stk[sp++] = wasm_f64(a) != wasm_f64(b); break;
                case 0x63: stk[sp++] = wasm_f64(a) < wasm_f64(b); break;
                case 0x64: stk[sp++] = wasm_f64(a) > wasm_f64(b); break;
                case 0x65: stk[sp++] = wasm_f64(a) <= wasm_f64(b); break;
                case 0x66: stk[sp++] = wasm_f64(a) >= wasm_f64(b); break;
                /* i32 arithmetic */
                case 0x67:
                    stk[sp++] = (uint32_t)a
                        ? __builtin_clz((uint32_t)a) : 32;
                    break;
                case 0x68:
                    stk[sp++] = (uint32_t)a
                        ? __builtin_ctz((uint32_t)a) : 32;
                    break;
                case 0x69:
                    stk[sp++] = __builtin_popcount((uint32_t)a);
                    break;
                case 0x6a: stk[sp++] = (uint32_t)(a + b); break;
                case 0x6b: stk[sp++] = (uint32_t)(a - b); break;
                case 0x6c: stk[sp++] = (uint32_t)(a * b); break;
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
                    stk[sp++] = (uint64_t)(uint32_t)
                        ((int32_t)a / (int32_t)b);
                    break;
                case 0x6e:
                    if ((uint32_t)b == 0) {
                        wasm_trap(err, "integer divide by zero");
                        goto trap;
                    }
                    stk[sp++] = (uint32_t)a / (uint32_t)b;
                    break;
                case 0x6f:
                    if ((uint32_t)b == 0) {
                        wasm_trap(err, "integer divide by zero");
                        goto trap;
                    }
                    stk[sp++] = ((int32_t)a == INT32_MIN &&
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
                    stk[sp++] = (uint32_t)a % (uint32_t)b;
                    break;
                case 0x71: stk[sp++] = (uint32_t)(a & b); break;
                case 0x72: stk[sp++] = (uint32_t)(a | b); break;
                case 0x73: stk[sp++] = (uint32_t)(a ^ b); break;
                case 0x74:
                    stk[sp++] = (uint32_t)a << (b & 31);
                    break;
                case 0x75:
                    stk[sp++] = (uint64_t)(uint32_t)
                        ((int32_t)a >> (b & 31));
                    break;
                case 0x76:
                    stk[sp++] = (uint32_t)a >> (b & 31);
                    break;
                case 0x77: {
                    uint32_t x = (uint32_t)a, s = b & 31;
                    stk[sp++] = s ? (x << s) | (x >> (32 - s)) : x;
                    break;
                }
                case 0x78: {
                    uint32_t x = (uint32_t)a, s = b & 31;
                    stk[sp++] = s ? (x >> s) | (x << (32 - s)) : x;
                    break;
                }
                /* i64 arithmetic */
                case 0x79:
                    stk[sp++] = a ? __builtin_clzll(a) : 64;
                    break;
                case 0x7a:
                    stk[sp++] = a ? __builtin_ctzll(a) : 64;
                    break;
                case 0x7b:
                    stk[sp++] = __builtin_popcountll(a);
                    break;
                case 0x7c: stk[sp++] = a + b; break;
                case 0x7d: stk[sp++] = a - b; break;
                case 0x7e: stk[sp++] = a * b; break;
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
                    stk[sp++] = (uint64_t)
                        ((int64_t)a / (int64_t)b);
                    break;
                case 0x80:
                    if (b == 0) {
                        wasm_trap(err, "integer divide by zero");
                        goto trap;
                    }
                    stk[sp++] = a / b;
                    break;
                case 0x81:
                    if (b == 0) {
                        wasm_trap(err, "integer divide by zero");
                        goto trap;
                    }
                    stk[sp++] = ((int64_t)a == INT64_MIN &&
                                 (int64_t)b == -1)
                        ? 0
                        : (uint64_t)((int64_t)a % (int64_t)b);
                    break;
                case 0x82:
                    if (b == 0) {
                        wasm_trap(err, "integer divide by zero");
                        goto trap;
                    }
                    stk[sp++] = a % b;
                    break;
                case 0x83: stk[sp++] = a & b; break;
                case 0x84: stk[sp++] = a | b; break;
                case 0x85: stk[sp++] = a ^ b; break;
                case 0x86: stk[sp++] = a << (b & 63); break;
                case 0x87:
                    stk[sp++] = (uint64_t)
                        ((int64_t)a >> (b & 63));
                    break;
                case 0x88: stk[sp++] = a >> (b & 63); break;
                case 0x89: {
                    int s = b & 63;
                    stk[sp++] = s ? (a << s) | (a >> (64 - s)) : a;
                    break;
                }
                case 0x8a: {
                    int s = b & 63;
                    stk[sp++] = s ? (a >> s) | (a << (64 - s)) : a;
                    break;
                }
                /* f32 unary/binary */
                case 0x8b:
                    stk[sp++] = a & 0x7fffffffu;
                    break;
                case 0x8c:
                    stk[sp++] = (a ^ 0x80000000u) & 0xffffffffu;
                    break;
                case 0x8d:
                    stk[sp++] = wasm_f32bits(
                        (float)ceil((double)wasm_f32(a)));
                    break;
                case 0x8e:
                    stk[sp++] = wasm_f32bits(
                        (float)floor((double)wasm_f32(a)));
                    break;
                case 0x8f:
                    stk[sp++] = wasm_f32bits(
                        (float)trunc((double)wasm_f32(a)));
                    break;
                case 0x90:
                    stk[sp++] = wasm_f32bits(
                        (float)rint((double)wasm_f32(a)));
                    break;
                case 0x91:
                    stk[sp++] = wasm_f32bits(
                        wasm_sqrt_f(wasm_f32(a)));
                    break;
                case 0x92:
                    stk[sp++] = wasm_f32bits(
                        wasm_f32(a) + wasm_f32(b));
                    break;
                case 0x93:
                    stk[sp++] = wasm_f32bits(
                        wasm_f32(a) - wasm_f32(b));
                    break;
                case 0x94:
                    stk[sp++] = wasm_f32bits(
                        wasm_f32(a) * wasm_f32(b));
                    break;
                case 0x95:
                    stk[sp++] = wasm_f32bits(
                        wasm_f32(a) / wasm_f32(b));
                    break;
                case 0x96:
                    stk[sp++] = wasm_f32bits(wasm_fmin_f(
                        wasm_f32(a), wasm_f32(b)));
                    break;
                case 0x97:
                    stk[sp++] = wasm_f32bits(wasm_fmax_f(
                        wasm_f32(a), wasm_f32(b)));
                    break;
                case 0x98:
                    stk[sp++] = (a & 0x7fffffffu) |
                                (b & 0x80000000u);
                    break;
                /* f64 unary/binary */
                case 0x99:
                    stk[sp++] = a & 0x7fffffffffffffffULL;
                    break;
                case 0x9a:
                    stk[sp++] = a ^ 0x8000000000000000ULL;
                    break;
                case 0x9b:
                    stk[sp++] = wasm_f64bits(ceil(wasm_f64(a)));
                    break;
                case 0x9c:
                    stk[sp++] = wasm_f64bits(floor(wasm_f64(a)));
                    break;
                case 0x9d:
                    stk[sp++] = wasm_f64bits(trunc(wasm_f64(a)));
                    break;
                case 0x9e:
                    stk[sp++] = wasm_f64bits(rint(wasm_f64(a)));
                    break;
                case 0x9f:
                    stk[sp++] = wasm_f64bits(
                        wasm_sqrt_d(wasm_f64(a)));
                    break;
                case 0xa0:
                    stk[sp++] = wasm_f64bits(
                        wasm_f64(a) + wasm_f64(b));
                    break;
                case 0xa1:
                    stk[sp++] = wasm_f64bits(
                        wasm_f64(a) - wasm_f64(b));
                    break;
                case 0xa2:
                    stk[sp++] = wasm_f64bits(
                        wasm_f64(a) * wasm_f64(b));
                    break;
                case 0xa3:
                    stk[sp++] = wasm_f64bits(
                        wasm_f64(a) / wasm_f64(b));
                    break;
                case 0xa4:
                    stk[sp++] = wasm_f64bits(wasm_fmin_d(
                        wasm_f64(a), wasm_f64(b)));
                    break;
                case 0xa5:
                    stk[sp++] = wasm_f64bits(wasm_fmax_d(
                        wasm_f64(a), wasm_f64(b)));
                    break;
                case 0xa6:
                    stk[sp++] = (a & 0x7fffffffffffffffULL) |
                                (b & 0x8000000000000000ULL);
                    break;
                /* conversions */
                case 0xa7:
                    stk[sp++] = (uint32_t)a;
                    break;
                case 0xa8: case 0xa9: case 0xaa: case 0xab: {
                    double x = op < 0xaa
                                   ? (double)wasm_f32(a)
                                   : wasm_f64(a);
                    uint64_t v;
                    if (wasm_trunc_f64_i64(
                            x, (op & 1) == 0, 32, &v, err))
                        goto trap;
                    stk[sp++] = v;
                    break;
                }
                case 0xac:
                    stk[sp++] = (uint64_t)(int64_t)(int32_t)a;
                    break;
                case 0xad:
                    stk[sp++] = (uint32_t)a;
                    break;
                case 0xae: case 0xaf: case 0xb0: case 0xb1: {
                    double x = op < 0xb0
                                   ? (double)wasm_f32(a)
                                   : wasm_f64(a);
                    uint64_t v;
                    if (wasm_trunc_f64_i64(
                            x, (op & 1) == 0, 64, &v, err))
                        goto trap;
                    stk[sp++] = v;
                    break;
                }
                case 0xb2:
                    stk[sp++] = wasm_f32bits(
                        (float)(int32_t)a);
                    break;
                case 0xb3:
                    stk[sp++] = wasm_f32bits(
                        (float)(uint32_t)a);
                    break;
                case 0xb4:
                    stk[sp++] = wasm_f32bits(
                        (float)(int64_t)a);
                    break;
                case 0xb5:
                    stk[sp++] = wasm_f32bits((float)a);
                    break;
                case 0xb6:
                    if ((a & 0x7ff0000000000000ULL) ==
                            0x7ff0000000000000ULL &&
                        (a & 0xfffffffffffffULL))
                        stk[sp++] = (uint32_t)(a >> 63) << 31 |
                            0x7fc00000u |
                            (uint32_t)(a >> 29) & 0x3fffffu;
                    else
                        stk[sp++] = wasm_f32bits(
                            (float)wasm_f64(a));
                    break;
                case 0xb7:
                    stk[sp++] = wasm_f64bits(
                        (double)(int32_t)a);
                    break;
                case 0xb8:
                    stk[sp++] = wasm_f64bits(
                        (double)(uint32_t)a);
                    break;
                case 0xb9:
                    stk[sp++] = wasm_f64bits(
                        (double)(int64_t)a);
                    break;
                case 0xba:
                    stk[sp++] = wasm_f64bits((double)a);
                    break;
                case 0xbb:
                    if ((a & 0x7f800000u) == 0x7f800000u &&
                        (a & 0x7fffffu))
                        stk[sp++] =
                            (uint64_t)(uint32_t)(a >> 31) << 63 |
                            0x7ff8000000000000ULL |
                            (uint64_t)(a & 0x3fffffu) << 29;
                    else
                        stk[sp++] = wasm_f64bits(
                            (double)wasm_f32(a));
                    break;
                case 0xbc: case 0xbd: case 0xbe: case 0xbf:
                    stk[sp++] = a;
                    break;
                case 0xc0:
                    stk[sp++] = (uint64_t)(uint32_t)
                        (int32_t)(int8_t)a;
                    break;
                case 0xc1:
                    stk[sp++] = (uint64_t)(uint32_t)
                        (int32_t)(int16_t)a;
                    break;
                case 0xc2:
                    stk[sp++] = (uint64_t)(int64_t)(int8_t)a;
                    break;
                case 0xc3:
                    stk[sp++] = (uint64_t)(int64_t)(int16_t)a;
                    break;
                case 0xc4:
                    stk[sp++] = (uint64_t)(int64_t)(int32_t)a;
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
                    stk[sp - 1] = wasm_qnan32(stk[sp - 1]);
                else if (out == WT_F64 && op != 0x99 &&
                         op != 0x9a && op != 0xa6 && op != 0xbb &&
                         op != 0xbf)
                    stk[sp - 1] = wasm_qnan64(stk[sp - 1]);
            }
            break;
        }
        }
    }
finish:
    if (ret_slots && f->sig->nresults)
        memcpy(ret_slots, stk + sp - f->sig->nresults,
               (size_t)f->sig->nresults * 8);
    inst->sp_top = base;
    inst->depth--;
    return WASM_OK;
trap:
    inst->sp_top = base;
    inst->depth--;
    return err->kind ? err->kind : WASM_ERR_TRAP;
}

/* call an exported function by funcidx with typed vals */
static int wasm_call(WasmInstance *inst, int funcidx,
                     const WasmVal *args, WasmVal *rets,
                     WasmError *err)
{
    WasmFuncInst *f = inst->funcs[funcidx];
    uint64_t abuf[32], rbuf[32];
    uint64_t *as = abuf, *rs = rbuf;
    int i, rc;
    if (f->sig->nparams > 32) {
        as = (uint64_t *)wasm_calloc(f->sig->nparams, 8);
        if (!as) {
            wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
            return WASM_ERR_NOMEM;
        }
    }
    if (f->sig->nresults > 32) {
        rs = (uint64_t *)wasm_calloc(f->sig->nresults, 8);
        if (!rs) {
            if (as != abuf) free(as);
            wasm_err_set(err, WASM_ERR_NOMEM, "out of memory");
            return WASM_ERR_NOMEM;
        }
    }
    for (i = 0; i < f->sig->nparams; i++)
        as[i] = args[i].v;
    rc = wasm_exec_func(inst, f, as, rs, err);
    if (rc == WASM_OK && rets)
        for (i = 0; i < f->sig->nresults; i++) {
            rets[i].type = f->sig->results[i];
            rets[i].v = rs[i];
        }
    if (as != abuf) free(as);
    if (rs != rbuf) free(rs);
    return rc;
}

#endif /* WASMCORE_H */
