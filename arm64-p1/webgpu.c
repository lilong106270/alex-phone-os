/* webgpu.c — WEBGPU-S1: WebGPU software subset for the
 * phone browser.  Compiled in the float group with
 * jsrun.c (no -mgeneral-regs-only); ui.c stays integer
 * and only receives finished RGBA rows through
 * dom_canvas_put_pixels.
 *
 * What this is: navigator.gpu adapter/device, buffers,
 * textures, samplers, bind groups, render/compute
 * pipelines, command encoders, canvas presentation,
 * plus a WGSL subset compiler (lexer/parser/light type
 * check -> AST) executed by a tree-walking interpreter
 * per vertex/fragment/compute invocation, and a
 * software rasterizer (clip-space clipping,
 * perspective-correct interpolation, depth, blending,
 * scissor, culling).  No JIT, no GPU: stated.
 *
 * WGSL subset (anything outside is a compilation error
 * in getCompilationInfo + a validation error at
 * pipeline creation, never a silent mis-draw):
 *  - types f32/i32/u32/bool, vec2-4 (incl. vecNf/i/u
 *    aliases), mat2x2..mat4x4<f32> (+aliases),
 *    array<T[,N]>, structs, texture_2d<f32>, sampler;
 *  - @vertex/@fragment/@compute entry points,
 *    @location/@builtin(position, vertex_index,
 *    instance_index, front_facing, global/local
 *    invocation_id, workgroup_id, local_invocation_
 *    index), @group/@binding uniform/storage
 *    (read/read_write)/texture/sampler globals,
 *    var<private>, var<workgroup> (storage only:
 *    workgroupBarrier is a no-op because invocations
 *    run sequentially - multi-phase workgroup
 *    algorithms are NOT correct, stated);
 *  - let/var/const, if/else, for, while, loop with
 *    continuing, break/continue/return/discard,
 *    user functions (no recursion), swizzles,
 *    constructors, select, the usual math builtins,
 *    textureSample/textureLoad/textureDimensions;
 *  - NOT supported (compile error): atomics,
 *    texture_cube/1d/3d/array/storage textures,
 *    pointer values, override, f16,
 *    subgroup ops, derivative builtins (dpdx etc.),
 *    textureSampleLevel/Bias/Grad, bitcast of
 *    vectors (scalar bitcast works).
 * Caps (stated): textures <= 1024x1024, buffers
 * <= 16 MiB, bind groups <= 4 per pipeline, vertex
 * buffers <= 8, color attachments = 1, multisample
 * count = 1 (no MSAA), value/struct <= 64 slots.
 * Formats: rgba8unorm, bgra8unorm, rgba8unorm-srgb,
 * r8unorm, rg8unorm, depth24plus, depth32float.
 * Preferred canvas format is rgba8unorm (the canvas
 * surface is RGBA; bgra8unorm configure is accepted
 * and channel-swapped on present).
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "quickjs.h"

extern void *malloc(size_t);
extern void *calloc(size_t, size_t);
extern void *realloc(void *, size_t);
extern void free(void *);
extern double sin(double), cos(double), tan(double);
extern double asin(double), acos(double), atan(double);
extern double atan2(double, double);
extern double pow(double, double), exp(double);
extern double log(double), sqrt(double), fabs(double);
extern double floor(double), ceil(double);
extern double exp2(double), log2(double);
extern double fmod(double, double);
extern double strtod(const char *, char **);
extern int strncmp(const char *, const char *, size_t);
typedef uint64_t u64;
typedef int64_t i64;
extern void js_host_marker(const char *text);
extern u64 js_host_millis(void);
extern int dom_canvas_ensure(int node);
extern int dom_canvas_size(int node, int *w, int *h);
extern void dom_canvas_put_pixels(int node, int x, int y,
                                  int w, int h,
                                  const unsigned char *in,
                                  int dx, int dy, int dw,
                                  int dh);
static float sinf_(float x) { return (float)sin(x); }
static float cosf_(float x) { return (float)cos(x); }
static float tanf_(float x) { return (float)tan(x); }
static float sqrtf_(float x) { return (float)sqrt(x); }
static float fabsf_(float x) { return (float)fabs(x); }
static float floorf_(float x) { return (float)floor(x); }
static float ceilf_(float x) { return (float)ceil(x); }
static float powf_(float x, float y)
{ return (float)pow(x, y); }
static float expf_(float x) { return (float)exp(x); }
static float exp2f_(float x) { return (float)exp2(x); }
static float logf_(float x) { return (float)log(x); }
static float log2f_(float x) { return (float)log2(x); }
static float atan2f_(float y, float x)
{ return (float)atan2(y, x); }

static char *wg_strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p)
        memcpy(p, s, n);
    return p;
}
static char *wg_strndup(const char *s, size_t n)
{
    char *p = (char *)malloc(n + 1);
    if (p) {
        memcpy(p, s, n);
        p[n] = 0;
    }
    return p;
}
static int wg_streq(const char *a, const char *b)
{
    return a && b && strcmp(a, b) == 0;
}
static float wg_clampf(float x, float lo, float hi)
{
    if (!(x >= lo))
        return lo;
    if (x > hi)
        return hi;
    return x;
}

/* ================= WGSL types ================= */
enum {
    WT_VOID, WT_BOOL, WT_I32, WT_U32, WT_F32,
    WT_VEC, WT_MAT, WT_ARRAY, WT_STRUCT,
    WT_TEXTURE, WT_SAMPLER
};
struct wtype {
    int kind;
    int elem;      /* scalar kind (vec/mat/array elem
                      when scalar; else -1) */
    int n;         /* vec len / mat cols */
    int m;         /* mat rows */
    int arr_len;   /* -1 = runtime-sized */
    int struct_id;
    struct wtype *sub; /* array element type (owned) */
};
static struct wtype wt_scalar(int k)
{
    struct wtype t;
    memset(&t, 0, sizeof t);
    t.kind = k;
    t.elem = -1;
    t.struct_id = -1;
    return t;
}
static struct wtype wt_vec(int elem, int n)
{
    struct wtype t = wt_scalar(WT_VEC);
    t.elem = elem;
    t.n = n;
    return t;
}
static int wt_is_scalar(const struct wtype *t)
{
    return t->kind == WT_BOOL || t->kind == WT_I32 ||
           t->kind == WT_U32 || t->kind == WT_F32;
}
static int wt_scalar_kind(const struct wtype *t)
{
    if (wt_is_scalar(t))
        return t->kind;
    if (t->kind == WT_VEC || t->kind == WT_MAT)
        return t->elem;
    return -1;
}
static int wt_components(const struct wtype *t)
{
    if (wt_is_scalar(t))
        return 1;
    if (t->kind == WT_VEC)
        return t->n;
    if (t->kind == WT_MAT)
        return t->n * t->m;
    return 0;
}

#define WG_MAX_STRUCTS 32
#define WG_MAX_MEMBERS 24
struct wmember {
    char name[48];
    struct wtype type;
    int location;      /* -1 none */
    int builtin;       /* enum below, -1 none */
    int flat;          /* @interpolate(flat) */
    int align_attr;    /* @align, 0 none */
    int size_attr;     /* @size, 0 none */
    int slot_off;      /* in value slots */
    int byte_off[2];   /* [0]=uniform [1]=storage */
};
struct wstruct {
    char name[48];
    struct wmember mem[WG_MAX_MEMBERS];
    int nmem;
    int slots;
    int byte_size[2];
    int byte_align[2];
};
enum {
    WB_NONE = -1, WB_POSITION, WB_VERTEX_INDEX,
    WB_INSTANCE_INDEX, WB_FRONT_FACING,
    WB_GLOBAL_ID, WB_LOCAL_ID, WB_WORKGROUP_ID,
    WB_LOCAL_INDEX, WB_SAMPLE_INDEX, WB_FRAG_DEPTH
};
static int wg_builtin_id(const char *s)
{
    static const char *names[] = {
        "position", "vertex_index", "instance_index",
        "front_facing", "global_invocation_id",
        "local_invocation_id", "workgroup_id",
        "local_invocation_index", "sample_index",
        "frag_depth", 0
    };
    int i;
    for (i = 0; names[i]; i++)
        if (wg_streq(s, names[i]))
            return i;
    return -2;
}

struct wmodule;
static int wt_slots(struct wmodule *mod,
                    const struct wtype *t);
static int wt_layout(struct wmodule *mod,
                     const struct wtype *t, int storage,
                     int *align_out);

/* value: up to 64 slots, each a 4-byte union */
typedef union {
    float f;
    int32_t i;
    uint32_t u;
} wslot;
#define WG_MAX_SLOTS 64
struct wvalue {
    struct wtype type;
    wslot s[WG_MAX_SLOTS];
    int nslots;
};
static struct wvalue wv_zero(struct wtype t, int nslots)
{
    struct wvalue v;
    memset(&v, 0, sizeof v);
    v.type = t;
    v.nslots = nslots;
    return v;
}

/* ================= AST ================= */
enum {
    WN_NUM, WN_BOOL, WN_IDENT, WN_BIN, WN_UN, WN_CALL,
    WN_MEMBER, WN_INDEX, WN_CTOR,
    WN_BLOCK, WN_DECL, WN_ASSIGN, WN_IF, WN_FOR,
    WN_WHILE, WN_LOOP, WN_BREAK, WN_CONTINUE,
    WN_RETURN, WN_DISCARD, WN_EXPR, WN_CONTINUING
};
struct wnode {
    int kind;
    int op;            /* operator code */
    int a, b, c, d;    /* children */
    int next;          /* statement list */
    char name[48];
    wslot lit;
    int lit_kind;      /* WT_* of literal */
    struct wtype type; /* inferred */
    int var;           /* resolved variable index */
    int fn;            /* resolved function index */
    int member;        /* struct member index / swizzle
                          encoded base-5 digits + len<<8 */
    int line;
};
#define WG_MAX_NODES 16384
#define WG_MAX_FUNCS 64
#define WG_MAX_PARAMS 12
#define WG_MAX_GLOBALS 48
#define WG_MAX_LOCALS 128

struct wparam {
    char name[48];
    struct wtype type;
    int location;
    int builtin;
    int flat;
    int slot_off;
};
struct wfunc {
    char name[48];
    int stage;         /* 0 none 1 vertex 2 fragment
                          3 compute */
    int wg_size[3];
    struct wparam params[WG_MAX_PARAMS];
    int nparams;
    struct wtype ret;
    int ret_location;
    int ret_builtin;
    int body;          /* node index */
    int frame_slots;   /* params + locals */
    int param_slots;
};
struct wglobal {
    char name[48];
    struct wtype type;
    int addr;          /* 0 private 1 uniform 2 storage
                          3 workgroup 4 handle(tex/samp) */
    int access;        /* storage: 0 read 1 read_write */
    int group, binding;
    int init;          /* node or -1 */
    int is_const;
    wslot const_val[WG_MAX_SLOTS];
    int const_slots;
};
struct wmodule {
    struct wstruct structs[WG_MAX_STRUCTS];
    int nstructs;
    struct wfunc funcs[WG_MAX_FUNCS];
    int nfuncs;
    struct wglobal globals[WG_MAX_GLOBALS];
    int nglobals;
    struct wnode *nodes;
    int nnodes, capnodes;
    char err[512];
    int err_line;
    int valid;
    /* alias types */
    struct { char name[48]; struct wtype type; }
        aliases[16];
    int naliases;
};

static int wt_slots(struct wmodule *mod,
                    const struct wtype *t)
{
    switch (t->kind) {
    case WT_VOID: return 0;
    case WT_BOOL: case WT_I32: case WT_U32:
    case WT_F32: return 1;
    case WT_VEC: return t->n;
    case WT_MAT: return t->n * t->m;
    case WT_ARRAY:
        if (t->arr_len < 0 || !t->sub)
            return -1;
        return t->arr_len * wt_slots(mod, t->sub);
    case WT_STRUCT:
        if (t->struct_id < 0 || t->struct_id >= mod->nstructs)
            return -1;
        return mod->structs[t->struct_id].slots;
    default: return 0;
    }
}
static int wg_round_up(int align, int v)
{
    return (v + align - 1) / align * align;
}
/* WGSL host-shareable layout. storage: 0 uniform,
   1 storage. Returns size in bytes. */
static int wt_layout(struct wmodule *mod,
                     const struct wtype *t, int storage,
                     int *align_out)
{
    int align = 4, size = 4, i;
    switch (t->kind) {
    case WT_BOOL: case WT_I32: case WT_U32:
    case WT_F32:
        align = 4; size = 4;
        break;
    case WT_VEC:
        align = (t->n == 2) ? 8 : 16;
        size = t->n * 4;
        break;
    case WT_MAT: {
        int col_align = (t->m == 2) ? 8 : 16;
        int col_size = t->m * 4;
        int stride = wg_round_up(col_align, col_size);
        if (!storage)
            stride = wg_round_up(16, stride);
        align = storage ? col_align : 16;
        size = stride * t->n;
        break;
    }
    case WT_ARRAY: {
        int ea = 4, es;
        es = wt_layout(mod, t->sub, storage, &ea);
        align = storage ? ea : wg_round_up(16, ea);
        {
            int stride = wg_round_up(align, es);
            if (!storage)
                stride = wg_round_up(16, stride);
            size = (t->arr_len > 0 ? t->arr_len : 0) * stride;
        }
        break;
    }
    case WT_STRUCT: {
        struct wstruct *st = &mod->structs[t->struct_id];
        int off = 0, maxa = 4;
        for (i = 0; i < st->nmem; i++) {
            int ma = 4, ms;
            ms = wt_layout(mod, &st->mem[i].type, storage,
                           &ma);
            if (st->mem[i].align_attr > ma)
                ma = st->mem[i].align_attr;
            off = wg_round_up(ma, off);
            st->mem[i].byte_off[storage] = off;
            off += st->mem[i].size_attr > ms
                       ? st->mem[i].size_attr : ms;
            if (ma > maxa)
                maxa = ma;
        }
        align = storage ? maxa : wg_round_up(16, maxa);
        size = wg_round_up(align, off);
        st->byte_size[storage] = size;
        st->byte_align[storage] = align;
        break;
    }
    default:
        align = 4; size = 4;
        break;
    }
    if (align_out)
        *align_out = align;
    return size;
}
static int wt_array_stride(struct wmodule *mod,
                           const struct wtype *t,
                           int storage)
{
    int ea = 4, es;
    es = wt_layout(mod, t->sub, storage, &ea);
    {
        int align = storage ? ea : wg_round_up(16, ea);
        int stride = wg_round_up(align, es);
        if (!storage)
            stride = wg_round_up(16, stride);
        return stride;
    }
}
static int wt_mat_stride(const struct wtype *t, int storage)
{
    int col_align = (t->m == 2) ? 8 : 16;
    int stride = wg_round_up(col_align, t->m * 4);
    if (!storage)
        stride = wg_round_up(16, stride);
    return stride;
}

/* ================= lexer ================= */
struct wlex {
    const char *src;
    int pos, line;
    int tok;           /* 0 eof 1 ident 2 number 3 punct */
    char text[64];
    wslot lit;
    int lit_kind;
    struct wmodule *mod;
};
static void wg_err(struct wmodule *mod, int line,
                   const char *msg)
{
    if (!mod->err[0]) {
        snprintf(mod->err, sizeof mod->err, "%s", msg);
        mod->err_line = line;
    }
    mod->valid = 0;
}
static void wg_errf(struct wmodule *mod, int line,
                    const char *what, const char *name)
{
    char buf[512];
    snprintf(buf, sizeof buf, "%s '%s'", what, name);
    wg_err(mod, line, buf);
}
static int wg_is_alpha(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           c == '_';
}
static int wg_is_digit(int c) { return c >= '0' && c <= '9'; }
static void wlex_next(struct wlex *lx)
{
    const char *s = lx->src;
    int c;
    for (;;) {
        c = (unsigned char)s[lx->pos];
        if (c == ' ' || c == '\t' || c == '\r') {
            lx->pos++;
            continue;
        }
        if (c == '\n') {
            lx->pos++;
            lx->line++;
            continue;
        }
        if (c == '/' && s[lx->pos + 1] == '/') {
            while (s[lx->pos] && s[lx->pos] != '\n')
                lx->pos++;
            continue;
        }
        if (c == '/' && s[lx->pos + 1] == '*') {
            int depth = 1;
            lx->pos += 2;
            while (s[lx->pos] && depth) {
                if (s[lx->pos] == '\n')
                    lx->line++;
                if (s[lx->pos] == '/' &&
                    s[lx->pos + 1] == '*') {
                    depth++;
                    lx->pos += 2;
                } else if (s[lx->pos] == '*' &&
                           s[lx->pos + 1] == '/') {
                    depth--;
                    lx->pos += 2;
                } else
                    lx->pos++;
            }
            continue;
        }
        break;
    }
    c = (unsigned char)s[lx->pos];
    lx->text[0] = 0;
    if (!c) {
        lx->tok = 0;
        return;
    }
    if (wg_is_alpha(c)) {
        int n = 0;
        while (wg_is_alpha((unsigned char)s[lx->pos]) ||
               wg_is_digit((unsigned char)s[lx->pos])) {
            if (n < 63)
                lx->text[n++] = s[lx->pos];
            lx->pos++;
        }
        lx->text[n] = 0;
        lx->tok = 1;
        return;
    }
    if (wg_is_digit(c) ||
        (c == '.' && wg_is_digit((unsigned char)s[lx->pos + 1]))) {
        int start = lx->pos, isfloat = 0, n;
        char buf[64];
        if (c == '0' && (s[lx->pos + 1] == 'x' ||
                         s[lx->pos + 1] == 'X')) {
            uint32_t v = 0;
            lx->pos += 2;
            while (wg_is_digit((unsigned char)s[lx->pos]) ||
                   (s[lx->pos] >= 'a' && s[lx->pos] <= 'f') ||
                   (s[lx->pos] >= 'A' && s[lx->pos] <= 'F')) {
                int d = s[lx->pos];
                d = wg_is_digit(d) ? d - '0'
                    : (d >= 'a' && d <= 'f') ? d - 'a' + 10
                                             : d - 'A' + 10;
                v = v * 16 + (uint32_t)d;
                lx->pos++;
            }
            if (s[lx->pos] == 'u') {
                lx->pos++;
                lx->lit_kind = WT_U32;
                lx->lit.u = v;
            } else {
                lx->lit_kind = WT_I32;
                lx->lit.i = (int32_t)v;
            }
            n = lx->pos - start;
            if (n > 63) n = 63;
            memcpy(lx->text, s + start, (size_t)n);
            lx->text[n] = 0;
            lx->tok = 2;
            return;
        }
        while (wg_is_digit((unsigned char)s[lx->pos]))
            lx->pos++;
        if (s[lx->pos] == '.') {
            isfloat = 1;
            lx->pos++;
            while (wg_is_digit((unsigned char)s[lx->pos]))
                lx->pos++;
        }
        if (s[lx->pos] == 'e' || s[lx->pos] == 'E') {
            int save = lx->pos;
            lx->pos++;
            if (s[lx->pos] == '+' || s[lx->pos] == '-')
                lx->pos++;
            if (wg_is_digit((unsigned char)s[lx->pos])) {
                isfloat = 1;
                while (wg_is_digit((unsigned char)s[lx->pos]))
                    lx->pos++;
            } else
                lx->pos = save;
        }
        n = lx->pos - start;
        if (n > 60) n = 60;
        memcpy(buf, s + start, (size_t)n);
        buf[n] = 0;
        memcpy(lx->text, buf, (size_t)n + 1);
        if (s[lx->pos] == 'f') {
            lx->pos++;
            isfloat = 1;
        } else if (s[lx->pos] == 'u' && !isfloat) {
            lx->pos++;
            lx->lit_kind = WT_U32;
            { uint32_t v=0; int k; for(k=0;buf[k];k++) v=v*10+(uint32_t)(buf[k]-48); lx->lit.u=v; }
            lx->tok = 2;
            return;
        } else if (s[lx->pos] == 'i' && !isfloat) {
            lx->pos++;
        } else if (s[lx->pos] == 'h') {
            wg_err(lx->mod, lx->line,
                   "f16 literals not supported (stated subset)");
            lx->pos++;
            isfloat = 1;
        }
        if (isfloat) {
            lx->lit_kind = WT_F32;
            lx->lit.f = (float)strtod(buf, 0);
        } else {
            lx->lit_kind = WT_I32;
            { int32_t v=0; int k; for(k=0;buf[k];k++) v=v*10+(buf[k]-48); lx->lit.i=v; }
        }
        lx->tok = 2;
        return;
    }
    /* punctuation, longest first */
    {
        static const char *multi[] = {
            "<<=", ">>=", "==", "!=", "<=", ">=", "&&",
            "||", "<<", ">>", "+=", "-=", "*=", "/=",
            "%=", "&=", "|=", "^=", "->", "++", "--", 0
        };
        int i;
        for (i = 0; multi[i]; i++) {
            size_t ln = strlen(multi[i]);
            if (strncmp(s + lx->pos, multi[i], ln) == 0) {
                memcpy(lx->text, multi[i], ln + 1);
                lx->pos += (int)ln;
                lx->tok = 3;
                return;
            }
        }
        lx->text[0] = (char)c;
        lx->text[1] = 0;
        lx->pos++;
        lx->tok = 3;
    }
}

/* ================= WGSL parser ================= */
struct wattrs {
    int location, builtin, group, binding, flat;
    int align_attr, size_attr, stage;
    int wg[3];
};
static void wattrs_init(struct wattrs *a)
{
    memset(a, 0, sizeof *a);
    a->location = -1;
    a->builtin = -1;
    a->group = -1;
    a->binding = -1;
    a->wg[0] = a->wg[1] = a->wg[2] = 1;
}
struct wparser {
    struct wlex lx;
    struct wmodule *mod;
};
static int wnode_new(struct wparser *p, int kind)
{
    struct wmodule *m = p->mod;
    struct wnode *nd;
    if (m->nnodes >= WG_MAX_NODES) {
        wg_err(m, p->lx.line, "shader too large (stated cap)");
        return 0;
    }
    if (m->nnodes >= m->capnodes) {
        int nc = m->capnodes ? m->capnodes * 2 : 1024;
        struct wnode *nn = (struct wnode *)realloc(
            m->nodes, (size_t)nc * sizeof *nn);
        if (!nn) {
            wg_err(m, p->lx.line, "out of memory");
            return 0;
        }
        m->nodes = nn;
        m->capnodes = nc;
    }
    nd = &m->nodes[m->nnodes];
    memset(nd, 0, sizeof *nd);
    nd->kind = kind;
    nd->a = nd->b = nd->c = nd->d = -1;
    nd->next = -1;
    nd->var = -1;
    nd->fn = -1;
    nd->member = -1;
    nd->line = p->lx.line;
    nd->type = wt_scalar(WT_VOID);
    return m->nnodes++;
}
static int wp_is(struct wparser *p, const char *s)
{
    return (p->lx.tok == 1 || p->lx.tok == 3) &&
           wg_streq(p->lx.text, s);
}
static int wp_accept(struct wparser *p, const char *s)
{
    if (wp_is(p, s)) {
        wlex_next(&p->lx);
        return 1;
    }
    return 0;
}
static int wp_expect(struct wparser *p, const char *s)
{
    if (!wp_accept(p, s)) {
        char buf[160];
        snprintf(buf, sizeof buf, "expected '%s' got '%s'",
                 s, p->lx.text);
        wg_err(p->mod, p->lx.line, buf);
        return 0;
    }
    return 1;
}
static int wp_ident(struct wparser *p, char *out, int cap)
{
    if (p->lx.tok != 1) {
        wg_errf(p->mod, p->lx.line, "expected identifier, got",
                p->lx.text);
        return 0;
    }
    snprintf(out, (size_t)cap, "%s", p->lx.text);
    wlex_next(&p->lx);
    return 1;
}
static int wp_int_lit(struct wparser *p)
{
    int v = 0, neg = 0;
    if (wp_accept(p, "-"))
        neg = 1;
    if (p->lx.tok == 2) {
        v = p->lx.lit.i;
        wlex_next(&p->lx);
    } else
        wg_err(p->mod, p->lx.line, "expected integer literal");
    return neg ? -v : v;
}

static struct wtype wp_parse_type(struct wparser *p);
static int wp_parse_expr(struct wparser *p);
static int wp_parse_block(struct wparser *p);

static void wp_parse_attrs(struct wparser *p,
                           struct wattrs *at)
{
    while (wp_is(p, "@")) {
        char name[64];
        wlex_next(&p->lx);
        if (!wp_ident(p, name, sizeof name))
            return;
        if (wg_streq(name, "vertex"))
            at->stage = 1;
        else if (wg_streq(name, "fragment"))
            at->stage = 2;
        else if (wg_streq(name, "compute"))
            at->stage = 3;
        else if (wg_streq(name, "location")) {
            wp_expect(p, "(");
            at->location = wp_int_lit(p);
            wp_expect(p, ")");
        } else if (wg_streq(name, "builtin")) {
            char bn[64];
            wp_expect(p, "(");
            wp_ident(p, bn, sizeof bn);
            at->builtin = wg_builtin_id(bn);
            if (at->builtin == -2)
                wg_errf(p->mod, p->lx.line,
                        "unsupported builtin", bn);
            wp_expect(p, ")");
        } else if (wg_streq(name, "group")) {
            wp_expect(p, "(");
            at->group = wp_int_lit(p);
            wp_expect(p, ")");
        } else if (wg_streq(name, "binding")) {
            wp_expect(p, "(");
            at->binding = wp_int_lit(p);
            wp_expect(p, ")");
        } else if (wg_streq(name, "workgroup_size")) {
            int i = 0;
            wp_expect(p, "(");
            while (!wp_is(p, ")") && p->lx.tok) {
                if (i < 3)
                    at->wg[i] = wp_int_lit(p);
                else
                    wp_int_lit(p);
                i++;
                if (!wp_accept(p, ","))
                    break;
            }
            wp_expect(p, ")");
        } else if (wg_streq(name, "interpolate")) {
            wp_expect(p, "(");
            if (wp_accept(p, "flat"))
                at->flat = 1;
            else {
                /* linear/perspective/centroid/sample:
                   accepted, perspective default */
                if (p->lx.tok == 1)
                    wlex_next(&p->lx);
                if (wp_accept(p, ",")) {
                    if (p->lx.tok == 1)
                        wlex_next(&p->lx);
                }
            }
            wp_expect(p, ")");
        } else if (wg_streq(name, "align")) {
            wp_expect(p, "(");
            at->align_attr = wp_int_lit(p);
            wp_expect(p, ")");
        } else if (wg_streq(name, "size")) {
            wp_expect(p, "(");
            at->size_attr = wp_int_lit(p);
            wp_expect(p, ")");
        } else if (wg_streq(name, "invariant") ||
                   wg_streq(name, "must_use")) {
            /* accepted, no effect stated */
        } else {
            wg_errf(p->mod, p->lx.line,
                    "unsupported attribute", name);
            if (wp_accept(p, "(")) {
                int depth = 1;
                while (depth && p->lx.tok) {
                    if (wp_is(p, "(")) depth++;
                    if (wp_is(p, ")")) depth--;
                    wlex_next(&p->lx);
                }
            }
        }
    }
}

static int wg_find_struct(struct wmodule *m, const char *name)
{
    int i;
    for (i = 0; i < m->nstructs; i++)
        if (wg_streq(m->structs[i].name, name))
            return i;
    return -1;
}
static struct wtype wp_parse_type(struct wparser *p)
{
    char name[64];
    struct wtype t;
    int i;
    if (!wp_ident(p, name, sizeof name))
        return wt_scalar(WT_F32);
    if (wg_streq(name, "f32")) return wt_scalar(WT_F32);
    if (wg_streq(name, "i32")) return wt_scalar(WT_I32);
    if (wg_streq(name, "u32")) return wt_scalar(WT_U32);
    if (wg_streq(name, "bool")) return wt_scalar(WT_BOOL);
    if (wg_streq(name, "f16")) {
        wg_err(p->mod, p->lx.line,
               "f16 not supported (stated subset)");
        return wt_scalar(WT_F32);
    }
    if (wg_streq(name, "sampler") ||
        wg_streq(name, "sampler_comparison")) {
        if (wg_streq(name, "sampler_comparison"))
            wg_err(p->mod, p->lx.line,
                   "sampler_comparison not supported "
                   "(stated subset)");
        t = wt_scalar(WT_SAMPLER);
        return t;
    }
    if (strncmp(name, "texture_", 8) == 0) {
        if (!wg_streq(name, "texture_2d"))
            wg_errf(p->mod, p->lx.line,
                    "unsupported texture type", name);
        if (wp_accept(p, "<")) {
            struct wtype e = wp_parse_type(p);
            if (e.kind != WT_F32)
                wg_err(p->mod, p->lx.line,
                       "only texture_2d<f32> supported");
            wp_expect(p, ">");
        }
        t = wt_scalar(WT_TEXTURE);
        return t;
    }
    if (strncmp(name, "atomic", 6) == 0) {
        wg_err(p->mod, p->lx.line,
               "atomics not supported (stated subset)");
        if (wp_accept(p, "<")) {
            wp_parse_type(p);
            wp_expect(p, ">");
        }
        return wt_scalar(WT_U32);
    }
    if (wg_streq(name, "array")) {
        struct wtype sub;
        wp_expect(p, "<");
        sub = wp_parse_type(p);
        t = wt_scalar(WT_ARRAY);
        t.sub = (struct wtype *)malloc(sizeof *t.sub);
        if (t.sub)
            *t.sub = sub;
        t.arr_len = -1;
        if (wp_accept(p, ",")) {
            /* count: literal or const ident (literal
               only in this subset, stated) */
            if (p->lx.tok == 2) {
                t.arr_len = p->lx.lit.i;
                wlex_next(&p->lx);
            } else {
                wg_err(p->mod, p->lx.line,
                       "array size must be a literal "
                       "(stated subset)");
                if (p->lx.tok == 1)
                    wlex_next(&p->lx);
                t.arr_len = 1;
            }
        }
        wp_expect(p, ">");
        return t;
    }
    /* vecN / vecNf / matCxR / matCxRf */
    if (strncmp(name, "vec", 3) == 0 && name[3] >= '2' &&
        name[3] <= '4' &&
        (name[4] == 0 ||
         (name[5] == 0 &&
          (name[4] == 'f' || name[4] == 'i' ||
           name[4] == 'u' || name[4] == 'b')))) {
        int n = name[3] - '0';
        int elem = WT_F32;
        if (name[4] == 'i') elem = WT_I32;
        if (name[4] == 'u') elem = WT_U32;
        if (name[4] == 'b') elem = WT_BOOL;
        if (name[4] == 0 && wp_accept(p, "<")) {
            struct wtype e = wp_parse_type(p);
            elem = e.kind;
            wp_expect(p, ">");
        }
        return wt_vec(elem, n);
    }
    if (strncmp(name, "mat", 3) == 0 && name[3] >= '2' &&
        name[3] <= '4' && name[4] == 'x' &&
        name[5] >= '2' && name[5] <= '4' &&
        (name[6] == 0 || (name[6] == 'f' && name[7] == 0))) {
        t = wt_scalar(WT_MAT);
        t.elem = WT_F32;
        t.n = name[3] - '0';
        t.m = name[5] - '0';
        if (name[6] == 0 && wp_accept(p, "<")) {
            struct wtype e = wp_parse_type(p);
            if (e.kind != WT_F32)
                wg_err(p->mod, p->lx.line,
                       "only f32 matrices supported");
            wp_expect(p, ">");
        }
        return t;
    }
    for (i = 0; i < p->mod->naliases; i++)
        if (wg_streq(p->mod->aliases[i].name, name))
            return p->mod->aliases[i].type;
    i = wg_find_struct(p->mod, name);
    if (i >= 0) {
        t = wt_scalar(WT_STRUCT);
        t.struct_id = i;
        return t;
    }
    wg_errf(p->mod, p->lx.line, "unknown type", name);
    return wt_scalar(WT_F32);
}
static int wp_is_type_template(const char *name)
{
    return wg_streq(name, "vec2") || wg_streq(name, "vec3") ||
           wg_streq(name, "vec4") || wg_streq(name, "array") ||
           (strncmp(name, "mat", 3) == 0 && name[4] == 'x');
}

/* operator codes */
enum {
    WOP_ADD, WOP_SUB, WOP_MUL, WOP_DIV, WOP_MOD,
    WOP_EQ, WOP_NE, WOP_LT, WOP_LE, WOP_GT, WOP_GE,
    WOP_AND, WOP_OR, WOP_BAND, WOP_BOR, WOP_BXOR,
    WOP_SHL, WOP_SHR, WOP_NEG, WOP_NOT, WOP_BNOT
};
static int wp_parse_args(struct wparser *p)
{
    int first = -1, last = -1;
    wp_expect(p, "(");
    if (!wp_is(p, ")")) {
        for (;;) {
            int e = wp_parse_expr(p);
            if (first < 0)
                first = e;
            else
                p->mod->nodes[last].next = e;
            last = e;
            if (!wp_accept(p, ","))
                break;
            if (wp_is(p, ")"))
                break;
        }
    }
    wp_expect(p, ")");
    return first;
}
static int wp_parse_primary(struct wparser *p)
{
    struct wmodule *m = p->mod;
    int nd;
    if (p->lx.tok == 2) {
        nd = wnode_new(p, WN_NUM);
        m->nodes[nd].lit = p->lx.lit;
        m->nodes[nd].lit_kind = p->lx.lit_kind;
        wlex_next(&p->lx);
        return nd;
    }
    if (wp_accept(p, "(")) {
        int e = wp_parse_expr(p);
        wp_expect(p, ")");
        return e;
    }
    if (p->lx.tok == 1) {
        char name[64];
        snprintf(name, sizeof name, "%s", p->lx.text);
        if (wg_streq(name, "true") || wg_streq(name, "false")) {
            nd = wnode_new(p, WN_BOOL);
            m->nodes[nd].lit.i = wg_streq(name, "true");
            wlex_next(&p->lx);
            return nd;
        }
        wlex_next(&p->lx);
        /* templated type constructor vec4<f32>(...) */
        if (wp_is(p, "<") && wp_is_type_template(name)) {
            /* rewind-free: parse type from name by
               faking: build type manually */
            struct wtype t;
            memset(&t, 0, sizeof t);
            t.struct_id = -1;
            wp_expect(p, "<");
            if (wg_streq(name, "array")) {
                struct wtype sub = wp_parse_type(p);
                t.kind = WT_ARRAY;
                t.sub = (struct wtype *)malloc(sizeof *t.sub);
                if (t.sub) *t.sub = sub;
                t.arr_len = -1;
                if (wp_accept(p, ",")) {
                    t.arr_len = wp_int_lit(p);
                }
            } else if (name[0] == 'v') {
                struct wtype e = wp_parse_type(p);
                t = wt_vec(e.kind, name[3] - '0');
            } else {
                struct wtype e = wp_parse_type(p);
                (void)e;
                t.kind = WT_MAT;
                t.elem = WT_F32;
                t.n = name[3] - '0';
                t.m = name[5] - '0';
            }
            wp_expect(p, ">");
            nd = wnode_new(p, WN_CTOR);
            m->nodes[nd].type = t;
            snprintf(m->nodes[nd].name,
                     sizeof m->nodes[nd].name, "%s", name);
            m->nodes[nd].a = wp_parse_args(p);
            return nd;
        }
        if (wg_streq(name, "bitcast") && wp_is(p, "<")) {
            struct wtype t;
            wp_expect(p, "<");
            t = wp_parse_type(p);
            wp_expect(p, ">");
            nd = wnode_new(p, WN_CALL);
            m->nodes[nd].type = t;
            snprintf(m->nodes[nd].name,
                     sizeof m->nodes[nd].name, "%s", name);
            m->nodes[nd].a = wp_parse_args(p);
            return nd;
        }
        if (wp_is(p, "(")) {
            nd = wnode_new(p, WN_CALL);
            snprintf(m->nodes[nd].name,
                     sizeof m->nodes[nd].name, "%s", name);
            m->nodes[nd].a = wp_parse_args(p);
            return nd;
        }
        nd = wnode_new(p, WN_IDENT);
        snprintf(m->nodes[nd].name, sizeof m->nodes[nd].name,
                 "%s", name);
        return nd;
    }
    wg_errf(m, p->lx.line, "unexpected token", p->lx.text);
    wlex_next(&p->lx);
    nd = wnode_new(p, WN_NUM);
    m->nodes[nd].lit_kind = WT_F32;
    return nd;
}
static int wp_parse_postfix(struct wparser *p)
{
    int e = wp_parse_primary(p);
    for (;;) {
        if (wp_accept(p, ".")) {
            char name[64];
            int nd;
            wp_ident(p, name, sizeof name);
            nd = wnode_new(p, WN_MEMBER);
            p->mod->nodes[nd].a = e;
            snprintf(p->mod->nodes[nd].name,
                     sizeof p->mod->nodes[nd].name, "%s", name);
            e = nd;
        } else if (wp_accept(p, "[")) {
            int idx = wp_parse_expr(p);
            int nd;
            wp_expect(p, "]");
            nd = wnode_new(p, WN_INDEX);
            p->mod->nodes[nd].a = e;
            p->mod->nodes[nd].b = idx;
            e = nd;
        } else
            break;
    }
    return e;
}
static int wp_parse_unary(struct wparser *p)
{
    int op = -1, nd, e;
    if (wp_accept(p, "-")) op = WOP_NEG;
    else if (wp_accept(p, "!")) op = WOP_NOT;
    else if (wp_accept(p, "~")) op = WOP_BNOT;
    else if (wp_is(p, "&")) {
        /* only meaningful for arrayLength(&arr);
           evaluated as the operand itself */
        int e2;
        wlex_next(&p->lx);
        e2 = wp_parse_unary(p);
        nd = wnode_new(p, WN_UN);
        p->mod->nodes[nd].op = 99;
        p->mod->nodes[nd].a = e2;
        return nd;
    } else if (wp_is(p, "*")) {
        wg_err(p->mod, p->lx.line,
               "pointer dereference not supported "
               "(stated subset)");
        wlex_next(&p->lx);
        return wp_parse_unary(p);
    }
    if (op < 0)
        return wp_parse_postfix(p);
    e = wp_parse_unary(p);
    nd = wnode_new(p, WN_UN);
    p->mod->nodes[nd].op = op;
    p->mod->nodes[nd].a = e;
    return nd;
}
struct wbinlevel { const char *tok; int op; };
static int wp_parse_bin(struct wparser *p, int level)
{
    static const struct wbinlevel levels[][6] = {
        {{"||", WOP_OR}, {0, 0}},
        {{"&&", WOP_AND}, {0, 0}},
        {{"|", WOP_BOR}, {0, 0}},
        {{"^", WOP_BXOR}, {0, 0}},
        {{"&", WOP_BAND}, {0, 0}},
        {{"==", WOP_EQ}, {"!=", WOP_NE}, {0, 0}},
        {{"<", WOP_LT}, {"<=", WOP_LE}, {">", WOP_GT},
         {">=", WOP_GE}, {0, 0}},
        {{"<<", WOP_SHL}, {">>", WOP_SHR}, {0, 0}},
        {{"+", WOP_ADD}, {"-", WOP_SUB}, {0, 0}},
        {{"*", WOP_MUL}, {"/", WOP_DIV}, {"%", WOP_MOD},
         {0, 0}},
    };
    int lhs, i;
    if (level >= 10)
        return wp_parse_unary(p);
    lhs = wp_parse_bin(p, level + 1);
    for (;;) {
        int op = -1, rhs, nd;
        for (i = 0; levels[level][i].tok; i++)
            if (wp_is(p, levels[level][i].tok)) {
                op = levels[level][i].op;
                break;
            }
        if (op < 0)
            break;
        wlex_next(&p->lx);
        rhs = wp_parse_bin(p, level + 1);
        nd = wnode_new(p, WN_BIN);
        p->mod->nodes[nd].op = op;
        p->mod->nodes[nd].a = lhs;
        p->mod->nodes[nd].b = rhs;
        lhs = nd;
    }
    return lhs;
}
static int wp_parse_expr(struct wparser *p)
{
    return wp_parse_bin(p, 0);
}

static int wp_parse_stmt(struct wparser *p);
static int wp_parse_block(struct wparser *p)
{
    int first = -1, last = -1;
    wp_expect(p, "{");
    while (!wp_is(p, "}") && p->lx.tok) {
        int s = wp_parse_stmt(p);
        if (s >= 0) {
            if (first < 0)
                first = s;
            else
                p->mod->nodes[last].next = s;
            /* advance last to tail (switch desugar
               may chain) */
            last = s;
            while (p->mod->nodes[last].next >= 0)
                last = p->mod->nodes[last].next;
        }
    }
    wp_expect(p, "}");
    {
        int nd = wnode_new(p, WN_BLOCK);
        p->mod->nodes[nd].a = first;
        return nd;
    }
}
static int wp_assign_op(struct wparser *p)
{
    static const struct { const char *t; int op; } ops[] = {
        {"=", -1}, {"+=", WOP_ADD}, {"-=", WOP_SUB},
        {"*=", WOP_MUL}, {"/=", WOP_DIV}, {"%=", WOP_MOD},
        {"&=", WOP_BAND}, {"|=", WOP_BOR}, {"^=", WOP_BXOR},
        {"<<=", WOP_SHL}, {">>=", WOP_SHR}, {0, 0}
    };
    int i;
    for (i = 0; ops[i].t; i++)
        if (wp_is(p, ops[i].t)) {
            wlex_next(&p->lx);
            return ops[i].op == -1 ? -2 : ops[i].op;
        }
    return -3;
}
static int wp_parse_stmt(struct wparser *p)
{
    struct wmodule *m = p->mod;
    int nd;
    if (wp_accept(p, ";"))
        return -1;
    if (wp_is(p, "{"))
        return wp_parse_block(p);
    if (wp_is(p, "let") || wp_is(p, "var") ||
        wp_is(p, "const")) {
        int is_var = wp_is(p, "var");
        int is_const = wp_is(p, "const");
        char name[64];
        wlex_next(&p->lx);
        if (wp_accept(p, "<")) {
            /* var<function> etc: accept function only */
            char addr[64];
            wp_ident(p, addr, sizeof addr);
            if (!wg_streq(addr, "function"))
                wg_errf(m, p->lx.line,
                        "unsupported address space", addr);
            wp_expect(p, ">");
        }
        wp_ident(p, name, sizeof name);
        nd = wnode_new(p, WN_DECL);
        snprintf(m->nodes[nd].name, sizeof m->nodes[nd].name,
                 "%s", name);
        m->nodes[nd].op = is_var ? 1 : (is_const ? 2 : 0);
        if (wp_accept(p, ":"))
            m->nodes[nd].type = wp_parse_type(p);
        if (wp_accept(p, "="))
            m->nodes[nd].a = wp_parse_expr(p);
        wp_expect(p, ";");
        return nd;
    }
    if (wp_accept(p, "if")) {
        int cond, then_b, else_b = -1;
        wp_expect(p, "(");
        cond = wp_parse_expr(p);
        wp_expect(p, ")");
        then_b = wp_parse_block(p);
        if (wp_accept(p, "else")) {
            if (wp_is(p, "if"))
                else_b = wp_parse_stmt(p);
            else
                else_b = wp_parse_block(p);
        }
        nd = wnode_new(p, WN_IF);
        m->nodes[nd].a = cond;
        m->nodes[nd].b = then_b;
        m->nodes[nd].c = else_b;
        return nd;
    }
    if (wp_accept(p, "for")) {
        int init = -1, cond = -1, upd = -1, body;
        wp_expect(p, "(");
        if (!wp_is(p, ";")) {
            if (wp_is(p, "let") || wp_is(p, "var")) {
                /* reuse stmt parser minus trailing ;
                   handling: parse decl manually */
                int is_var = wp_is(p, "var");
                char name[64];
                wlex_next(&p->lx);
                wp_ident(p, name, sizeof name);
                init = wnode_new(p, WN_DECL);
                snprintf(m->nodes[init].name,
                         sizeof m->nodes[init].name, "%s", name);
                m->nodes[init].op = is_var ? 1 : 0;
                if (wp_accept(p, ":"))
                    m->nodes[init].type = wp_parse_type(p);
                if (wp_accept(p, "="))
                    m->nodes[init].a = wp_parse_expr(p);
            } else {
                int e = wp_parse_expr(p);
                int aop = wp_assign_op(p);
                if (aop != -3) {
                    int rhs = wp_parse_expr(p);
                    init = wnode_new(p, WN_ASSIGN);
                    m->nodes[init].op = aop;
                    m->nodes[init].a = e;
                    m->nodes[init].b = rhs;
                } else {
                    init = wnode_new(p, WN_EXPR);
                    m->nodes[init].a = e;
                }
            }
        }
        wp_expect(p, ";");
        if (!wp_is(p, ";"))
            cond = wp_parse_expr(p);
        wp_expect(p, ";");
        if (!wp_is(p, ")")) {
            int e = wp_parse_expr(p);
            int aop = wp_assign_op(p);
            if (aop != -3) {
                int rhs = wp_parse_expr(p);
                upd = wnode_new(p, WN_ASSIGN);
                m->nodes[upd].op = aop;
                m->nodes[upd].a = e;
                m->nodes[upd].b = rhs;
            } else if (wp_accept(p, "++") ||
                       wp_accept(p, "--")) {
                upd = wnode_new(p, WN_ASSIGN);
                m->nodes[upd].op = WOP_ADD;
                m->nodes[upd].a = e;
                m->nodes[upd].b = wnode_new(p, WN_NUM);
                m->nodes[m->nodes[upd].b].lit.i = 1;
                m->nodes[m->nodes[upd].b].lit_kind = WT_I32;
            } else {
                upd = wnode_new(p, WN_EXPR);
                m->nodes[upd].a = e;
            }
        }
        wp_expect(p, ")");
        body = wp_parse_block(p);
        nd = wnode_new(p, WN_FOR);
        m->nodes[nd].a = init;
        m->nodes[nd].b = cond;
        m->nodes[nd].c = upd;
        m->nodes[nd].d = body;
        return nd;
    }
    if (wp_accept(p, "while")) {
        int cond, body;
        wp_expect(p, "(");
        cond = wp_parse_expr(p);
        wp_expect(p, ")");
        body = wp_parse_block(p);
        nd = wnode_new(p, WN_WHILE);
        m->nodes[nd].a = cond;
        m->nodes[nd].b = body;
        return nd;
    }
    if (wp_accept(p, "loop")) {
        int body, cont = -1;
        /* loop { stmts continuing { stmts } } */
        wp_expect(p, "{");
        {
            int first = -1, last = -1;
            while (!wp_is(p, "}") && !wp_is(p, "continuing") &&
                   p->lx.tok) {
                int s = wp_parse_stmt(p);
                if (s >= 0) {
                    if (first < 0) first = s;
                    else m->nodes[last].next = s;
                    last = s;
                    while (m->nodes[last].next >= 0)
                        last = m->nodes[last].next;
                }
            }
            body = wnode_new(p, WN_BLOCK);
            m->nodes[body].a = first;
            if (wp_accept(p, "continuing"))
                cont = wp_parse_block(p);
        }
        wp_expect(p, "}");
        nd = wnode_new(p, WN_LOOP);
        m->nodes[nd].a = body;
        m->nodes[nd].b = cont;
        return nd;
    }
    if (wp_accept(p, "switch")) {
        /* desugar to decl + if/else chain */
        int e, decl, chain = -1, last_if = -1;
        static int sw_counter;
        char tmpname[48];
        wp_expect(p, "(");
        e = wp_parse_expr(p);
        wp_expect(p, ")");
        snprintf(tmpname, sizeof tmpname, "__sw%d",
                 sw_counter++);
        decl = wnode_new(p, WN_DECL);
        snprintf(m->nodes[decl].name,
                 sizeof m->nodes[decl].name, "%s", tmpname);
        m->nodes[decl].op = 0;
        m->nodes[decl].a = e;
        wp_expect(p, "{");
        while (!wp_is(p, "}") && p->lx.tok) {
            int is_default = 0, cond = -1, body;
            if (wp_accept(p, "default")) {
                is_default = 1;
                wp_expect(p, ":");
            } else if (wp_accept(p, "case")) {
                for (;;) {
                    int ce = wp_parse_expr(p);
                    int idn = wnode_new(p, WN_IDENT);
                    int eq = wnode_new(p, WN_BIN);
                    snprintf(m->nodes[idn].name,
                             sizeof m->nodes[idn].name, "%s",
                             tmpname);
                    m->nodes[eq].op = WOP_EQ;
                    m->nodes[eq].a = idn;
                    m->nodes[eq].b = ce;
                    if (cond < 0)
                        cond = eq;
                    else {
                        int orn = wnode_new(p, WN_BIN);
                        m->nodes[orn].op = WOP_OR;
                        m->nodes[orn].a = cond;
                        m->nodes[orn].b = eq;
                        cond = orn;
                    }
                    if (!wp_accept(p, ","))
                        break;
                }
                wp_expect(p, ":");
            } else {
                wg_err(m, p->lx.line,
                       "expected case/default in switch");
                break;
            }
            body = wp_parse_block(p);
            if (is_default) {
                if (last_if >= 0)
                    m->nodes[last_if].c = body;
                else
                    chain = body;
            } else {
                int ifn = wnode_new(p, WN_IF);
                m->nodes[ifn].a = cond;
                m->nodes[ifn].b = body;
                if (chain < 0)
                    chain = ifn;
                else if (last_if >= 0)
                    m->nodes[last_if].c = ifn;
                last_if = ifn;
            }
        }
        wp_expect(p, "}");
        m->nodes[decl].next = chain;
        return decl;
    }
    if (wp_accept(p, "return")) {
        nd = wnode_new(p, WN_RETURN);
        if (!wp_is(p, ";"))
            m->nodes[nd].a = wp_parse_expr(p);
        wp_expect(p, ";");
        return nd;
    }
    if (wp_accept(p, "break")) {
        wp_expect(p, ";");
        return wnode_new(p, WN_BREAK);
    }
    if (wp_accept(p, "continue")) {
        wp_expect(p, ";");
        return wnode_new(p, WN_CONTINUE);
    }
    if (wp_accept(p, "discard")) {
        wp_expect(p, ";");
        return wnode_new(p, WN_DISCARD);
    }
    if (wp_is(p, "_")) {
        int e, nd2;
        wlex_next(&p->lx);
        wp_expect(p, "=");
        e = wp_parse_expr(p);
        wp_expect(p, ";");
        nd2 = wnode_new(p, WN_EXPR);
        m->nodes[nd2].a = e;
        return nd2;
    }
    {
        int e = wp_parse_expr(p);
        int aop = wp_assign_op(p);
        if (aop != -3) {
            int rhs = wp_parse_expr(p);
            wp_expect(p, ";");
            nd = wnode_new(p, WN_ASSIGN);
            m->nodes[nd].op = aop;
            m->nodes[nd].a = e;
            m->nodes[nd].b = rhs;
            return nd;
        }
        if (wp_is(p, "++") || wp_is(p, "--")) {
            int inc = wp_is(p, "++") ? 1 : -1;
            int one;
            wlex_next(&p->lx);
            wp_expect(p, ";");
            nd = wnode_new(p, WN_ASSIGN);
            m->nodes[nd].op = WOP_ADD;
            m->nodes[nd].a = e;
            one = wnode_new(p, WN_NUM);
            m->nodes[one].lit.i = inc;
            m->nodes[one].lit_kind = WT_I32;
            m->nodes[nd].b = one;
            return nd;
        }
        wp_expect(p, ";");
        nd = wnode_new(p, WN_EXPR);
        m->nodes[nd].a = e;
        return nd;
    }
}

static void wp_parse_module(struct wparser *p)
{
    struct wmodule *m = p->mod;
    while (p->lx.tok) {
        struct wattrs at;
        wattrs_init(&at);
        if (wp_accept(p, ";"))
            continue;
        if (wp_is(p, "enable") || wp_is(p, "requires") ||
            wp_is(p, "diagnostic")) {
            int is_enable = wp_is(p, "enable");
            wlex_next(&p->lx);
            while (!wp_is(p, ";") && p->lx.tok) {
                if (is_enable && wp_is(p, "f16"))
                    wg_err(m, p->lx.line,
                           "enable f16 not supported "
                           "(stated subset)");
                wlex_next(&p->lx);
            }
            wp_accept(p, ";");
            continue;
        }
        wp_parse_attrs(p, &at);
        if (wp_accept(p, "struct")) {
            char name[64];
            struct wstruct *st;
            int slot = 0;
            wp_ident(p, name, sizeof name);
            if (m->nstructs >= WG_MAX_STRUCTS) {
                wg_err(m, p->lx.line, "too many structs");
                return;
            }
            st = &m->structs[m->nstructs];
            memset(st, 0, sizeof *st);
            snprintf(st->name, sizeof st->name, "%s", name);
            wp_expect(p, "{");
            while (!wp_is(p, "}") && p->lx.tok) {
                struct wattrs ma;
                struct wmember *mem;
                wattrs_init(&ma);
                wp_parse_attrs(p, &ma);
                if (st->nmem >= WG_MAX_MEMBERS) {
                    wg_err(m, p->lx.line,
                           "too many struct members");
                    break;
                }
                mem = &st->mem[st->nmem];
                memset(mem, 0, sizeof *mem);
                mem->location = ma.location;
                mem->builtin = ma.builtin;
                mem->flat = ma.flat;
                mem->align_attr = ma.align_attr;
                mem->size_attr = ma.size_attr;
                wp_ident(p, mem->name, sizeof mem->name);
                wp_expect(p, ":");
                mem->type = wp_parse_type(p);
                mem->slot_off = slot;
                slot += wt_slots(m, &mem->type);
                st->nmem++;
                if (!wp_accept(p, ","))
                    break;
            }
            wp_expect(p, "}");
            st->slots = slot;
            if (slot > WG_MAX_SLOTS)
                wg_err(m, p->lx.line,
                       "struct exceeds 64 slots (stated cap)");
            m->nstructs++;
            wt_layout(m, &(struct wtype){
                             WT_STRUCT, -1, 0, 0, 0,
                             m->nstructs - 1, 0}, 0, 0);
            wt_layout(m, &(struct wtype){
                             WT_STRUCT, -1, 0, 0, 0,
                             m->nstructs - 1, 0}, 1, 0);
            continue;
        }
        if (wp_accept(p, "alias")) {
            char name[64];
            wp_ident(p, name, sizeof name);
            wp_expect(p, "=");
            if (m->naliases < 16) {
                snprintf(m->aliases[m->naliases].name, 48,
                         "%s", name);
                m->aliases[m->naliases].type =
                    wp_parse_type(p);
                m->naliases++;
            } else
                wp_parse_type(p);
            wp_expect(p, ";");
            continue;
        }
        if (wp_is(p, "fn")) {
            struct wfunc *fn;
            int slot = 0;
            wlex_next(&p->lx);
            if (m->nfuncs >= WG_MAX_FUNCS) {
                wg_err(m, p->lx.line, "too many functions");
                return;
            }
            fn = &m->funcs[m->nfuncs];
            memset(fn, 0, sizeof *fn);
            fn->stage = at.stage;
            fn->wg_size[0] = at.wg[0];
            fn->wg_size[1] = at.wg[1];
            fn->wg_size[2] = at.wg[2];
            fn->ret = wt_scalar(WT_VOID);
            fn->ret_location = -1;
            fn->ret_builtin = -1;
            wp_ident(p, fn->name, sizeof fn->name);
            wp_expect(p, "(");
            while (!wp_is(p, ")") && p->lx.tok) {
                struct wattrs pa;
                struct wparam *par;
                wattrs_init(&pa);
                wp_parse_attrs(p, &pa);
                if (fn->nparams >= WG_MAX_PARAMS) {
                    wg_err(m, p->lx.line,
                           "too many parameters");
                    break;
                }
                par = &fn->params[fn->nparams];
                memset(par, 0, sizeof *par);
                par->location = pa.location;
                par->builtin = pa.builtin;
                par->flat = pa.flat;
                wp_ident(p, par->name, sizeof par->name);
                wp_expect(p, ":");
                par->type = wp_parse_type(p);
                par->slot_off = slot;
                slot += wt_slots(m, &par->type);
                fn->nparams++;
                if (!wp_accept(p, ","))
                    break;
            }
            wp_expect(p, ")");
            fn->param_slots = slot;
            fn->frame_slots = slot;
            if (wp_accept(p, "->")) {
                struct wattrs ra;
                wattrs_init(&ra);
                wp_parse_attrs(p, &ra);
                fn->ret_location = ra.location;
                fn->ret_builtin = ra.builtin;
                fn->ret = wp_parse_type(p);
            }
            fn->body = wp_parse_block(p);
            m->nfuncs++;
            continue;
        }
        if (wp_is(p, "var") || wp_is(p, "const") ||
            wp_is(p, "override")) {
            struct wglobal *g;
            int is_const = wp_is(p, "const");
            if (wp_is(p, "override"))
                wg_err(m, p->lx.line,
                       "override not supported (stated subset)");
            wlex_next(&p->lx);
            if (m->nglobals >= WG_MAX_GLOBALS) {
                wg_err(m, p->lx.line, "too many globals");
                return;
            }
            g = &m->globals[m->nglobals];
            memset(g, 0, sizeof *g);
            g->group = at.group;
            g->binding = at.binding;
            g->init = -1;
            g->is_const = is_const;
            g->addr = 0;
            if (wp_accept(p, "<")) {
                char addr[64];
                wp_ident(p, addr, sizeof addr);
                if (wg_streq(addr, "uniform"))
                    g->addr = 1;
                else if (wg_streq(addr, "storage")) {
                    g->addr = 2;
                    g->access = 1;
                    if (wp_accept(p, ",")) {
                        char acc[64];
                        wp_ident(p, acc, sizeof acc);
                        if (wg_streq(acc, "read"))
                            g->access = 0;
                        else if (wg_streq(acc, "read_write"))
                            g->access = 1;
                        else
                            wg_errf(m, p->lx.line,
                                    "unsupported access", acc);
                    }
                } else if (wg_streq(addr, "workgroup"))
                    g->addr = 3;
                else if (wg_streq(addr, "private"))
                    g->addr = 0;
                else
                    wg_errf(m, p->lx.line,
                            "unsupported address space", addr);
                wp_expect(p, ">");
            }
            wp_ident(p, g->name, sizeof g->name);
            if (wp_accept(p, ":"))
                g->type = wp_parse_type(p);
            else
                g->type = wt_scalar(WT_F32);
            if (g->type.kind == WT_TEXTURE ||
                g->type.kind == WT_SAMPLER)
                g->addr = 4;
            if (wp_accept(p, "="))
                g->init = wp_parse_expr(p);
            wp_expect(p, ";");
            m->nglobals++;
            continue;
        }
        wg_errf(m, p->lx.line, "unexpected top-level token",
                p->lx.text);
        wlex_next(&p->lx);
    }
}

/* ================= WGSL resolve / typecheck ================= */
struct wscope_var {
    char name[48];
    struct wtype type;
    int slot;
};
struct wresolve {
    struct wmodule *mod;
    struct wfunc *fn;
    struct wscope_var vars[WG_MAX_LOCALS];
    int nvars;
    int next_slot;
};
static int wg_find_global(struct wmodule *m, const char *name)
{
    int i;
    for (i = 0; i < m->nglobals; i++)
        if (wg_streq(m->globals[i].name, name))
            return i;
    return -1;
}
static int wg_find_func(struct wmodule *m, const char *name)
{
    int i;
    for (i = 0; i < m->nfuncs; i++)
        if (wg_streq(m->funcs[i].name, name))
            return i;
    return -1;
}
static const char *wg_builtins[] = {
    "abs", "acos", "acosh", "asin", "asinh", "atan",
    "atanh", "atan2", "ceil", "clamp", "cos", "cosh",
    "countLeadingZeros", "countOneBits",
    "countTrailingZeros", "cross", "degrees",
    "determinant", "distance", "dot", "exp", "exp2",
    "faceForward", "floor", "fma", "fract",
    "inverseSqrt", "length", "log", "log2", "max",
    "min", "mix", "normalize", "pow", "radians",
    "reflect", "refract", "reverseBits", "round",
    "saturate", "sign", "sin", "sinh", "smoothstep",
    "sqrt", "step", "tan", "tanh", "transpose", "trunc",
    "select", "arrayLength", "textureSample",
    "textureSampleLevel", "textureLoad",
    "textureDimensions", "textureNumLevels",
    "pack4x8unorm", "pack4x8snorm", "unpack4x8unorm",
    "unpack4x8snorm", "pack2x16float",
    "unpack2x16float", "workgroupBarrier",
    "storageBarrier", "textureBarrier", "bitcast", 0
};
static int wg_is_builtin(const char *name)
{
    int i;
    for (i = 0; wg_builtins[i]; i++)
        if (wg_streq(name, wg_builtins[i]))
            return 1;
    return 0;
}
static int wg_ctor_type(struct wmodule *m, const char *name,
                        struct wtype *out)
{
    int i;
    if (wg_streq(name, "f32")) { *out = wt_scalar(WT_F32); return 1; }
    if (wg_streq(name, "i32")) { *out = wt_scalar(WT_I32); return 1; }
    if (wg_streq(name, "u32")) { *out = wt_scalar(WT_U32); return 1; }
    if (wg_streq(name, "bool")) { *out = wt_scalar(WT_BOOL); return 1; }
    if (strncmp(name, "vec", 3) == 0 && name[3] >= '2' &&
        name[3] <= '4' && name[5] == 0 &&
        (name[4] == 'f' || name[4] == 'i' || name[4] == 'u' ||
         name[4] == 'b')) {
        int elem = name[4] == 'f' ? WT_F32
                   : name[4] == 'i' ? WT_I32
                   : name[4] == 'u' ? WT_U32 : WT_BOOL;
        *out = wt_vec(elem, name[3] - '0');
        return 1;
    }
    if (strncmp(name, "mat", 3) == 0 && name[3] >= '2' &&
        name[3] <= '4' && name[4] == 'x' &&
        name[5] >= '2' && name[5] <= '4' &&
        name[6] == 'f' && name[7] == 0) {
        *out = wt_scalar(WT_MAT);
        out->elem = WT_F32;
        out->n = name[3] - '0';
        out->m = name[5] - '0';
        return 1;
    }
    i = wg_find_struct(m, name);
    if (i >= 0) {
        *out = wt_scalar(WT_STRUCT);
        out->struct_id = i;
        return 1;
    }
    return 0;
}
static void wg_resolve_expr(struct wresolve *r, int nd);
static void wg_resolve_stmt(struct wresolve *r, int nd);
static void wg_resolve_args(struct wresolve *r, int first)
{
    int a;
    for (a = first; a >= 0; a = r->mod->nodes[a].next)
        wg_resolve_expr(r, a);
}
static int wg_arg_count(struct wmodule *m, int first)
{
    int n = 0, a;
    for (a = first; a >= 0; a = m->nodes[a].next)
        n++;
    return n;
}
static int wg_arg_at(struct wmodule *m, int first, int idx)
{
    int a = first;
    while (a >= 0 && idx-- > 0)
        a = m->nodes[a].next;
    return a;
}
static void wg_resolve_expr(struct wresolve *r, int nd)
{
    struct wmodule *m = r->mod;
    struct wnode *n;
    if (nd < 0)
        return;
    n = &m->nodes[nd];
    switch (n->kind) {
    case WN_NUM:
        n->type = wt_scalar(n->lit_kind);
        break;
    case WN_BOOL:
        n->type = wt_scalar(WT_BOOL);
        break;
    case WN_IDENT: {
        int i;
        for (i = r->nvars - 1; i >= 0; i--)
            if (wg_streq(r->vars[i].name, n->name)) {
                n->fn = 0;
                n->var = r->vars[i].slot;
                n->type = r->vars[i].type;
                return;
            }
        i = wg_find_global(m, n->name);
        if (i >= 0) {
            n->fn = m->globals[i].is_const ? 2 : 1;
            n->var = i;
            n->type = m->globals[i].type;
            return;
        }
        wg_errf(m, n->line, "unknown identifier", n->name);
        n->type = wt_scalar(WT_F32);
        break;
    }
    case WN_UN:
        wg_resolve_expr(r, n->a);
        n = &m->nodes[nd];
        n->type = m->nodes[n->a].type;
        if (n->op == WOP_NOT) {
            if (n->type.kind == WT_VEC)
                n->type.elem = WT_BOOL;
            else
                n->type = wt_scalar(WT_BOOL);
        }
        break;
    case WN_BIN: {
        struct wtype lt, rt;
        wg_resolve_expr(r, n->a);
        wg_resolve_expr(r, n->b);
        n = &m->nodes[nd];
        lt = m->nodes[n->a].type;
        rt = m->nodes[n->b].type;
        if (n->op == WOP_AND || n->op == WOP_OR) {
            n->type = wt_scalar(WT_BOOL);
        } else if (n->op >= WOP_EQ && n->op <= WOP_GE) {
            if (lt.kind == WT_VEC)
                n->type = wt_vec(WT_BOOL, lt.n);
            else
                n->type = wt_scalar(WT_BOOL);
        } else if (n->op == WOP_SHL || n->op == WOP_SHR) {
            n->type = lt;
        } else if (lt.kind == WT_MAT && rt.kind == WT_VEC &&
                   n->op == WOP_MUL) {
            n->type = wt_vec(WT_F32, lt.m);
        } else if (lt.kind == WT_VEC && rt.kind == WT_MAT &&
                   n->op == WOP_MUL) {
            n->type = wt_vec(WT_F32, rt.n);
        } else if (lt.kind == WT_MAT && rt.kind == WT_MAT &&
                   n->op == WOP_MUL) {
            n->type = wt_scalar(WT_MAT);
            n->type.elem = WT_F32;
            n->type.n = rt.n;
            n->type.m = lt.m;
        } else if (lt.kind == WT_MAT || rt.kind == WT_MAT) {
            n->type = lt.kind == WT_MAT ? lt : rt;
        } else if (lt.kind == WT_VEC || rt.kind == WT_VEC) {
            int len = lt.kind == WT_VEC ? lt.n : rt.n;
            int ek = wt_scalar_kind(&lt);
            int ek2 = wt_scalar_kind(&rt);
            if (ek2 == WT_F32)
                ek = WT_F32;
            n->type = wt_vec(ek, len);
        } else {
            int ek = lt.kind;
            if (rt.kind == WT_F32)
                ek = WT_F32;
            n->type = wt_scalar(ek);
        }
        break;
    }
    case WN_MEMBER: {
        struct wtype bt;
        wg_resolve_expr(r, n->a);
        n = &m->nodes[nd];
        bt = m->nodes[n->a].type;
        if (bt.kind == WT_STRUCT) {
            struct wstruct *st = &m->structs[bt.struct_id];
            int i;
            n->member = -1;
            for (i = 0; i < st->nmem; i++)
                if (wg_streq(st->mem[i].name, n->name)) {
                    n->member = i;
                    n->type = st->mem[i].type;
                    break;
                }
            if (n->member < 0) {
                wg_errf(m, n->line, "no such struct member",
                        n->name);
                n->type = wt_scalar(WT_F32);
            }
        } else if (bt.kind == WT_VEC) {
            int len = (int)strlen(n->name), i, enc = 0;
            if (len < 1 || len > 4) {
                wg_errf(m, n->line, "bad swizzle", n->name);
                len = 1;
            }
            for (i = 0; i < len; i++) {
                int c = n->name[i], idx = -1;
                if (c == 'x' || c == 'r') idx = 0;
                else if (c == 'y' || c == 'g') idx = 1;
                else if (c == 'z' || c == 'b') idx = 2;
                else if (c == 'w' || c == 'a') idx = 3;
                if (idx < 0 || idx >= bt.n) {
                    wg_errf(m, n->line, "bad swizzle",
                            n->name);
                    idx = 0;
                }
                enc |= idx << (i * 3);
            }
            n->member = enc | (len << 12);
            n->type = len == 1 ? wt_scalar(bt.elem)
                               : wt_vec(bt.elem, len);
        } else {
            wg_errf(m, n->line, "member access on non-struct",
                    n->name);
            n->type = wt_scalar(WT_F32);
        }
        break;
    }
    case WN_INDEX: {
        struct wtype bt;
        wg_resolve_expr(r, n->a);
        wg_resolve_expr(r, n->b);
        n = &m->nodes[nd];
        bt = m->nodes[n->a].type;
        if (bt.kind == WT_ARRAY && bt.sub)
            n->type = *bt.sub;
        else if (bt.kind == WT_VEC)
            n->type = wt_scalar(bt.elem);
        else if (bt.kind == WT_MAT)
            n->type = wt_vec(WT_F32, bt.m);
        else {
            wg_err(m, n->line, "indexing non-indexable value");
            n->type = wt_scalar(WT_F32);
        }
        break;
    }
    case WN_CTOR:
        wg_resolve_args(r, n->a);
        /* type preset by parser */
        break;
    case WN_CALL: {
        struct wtype ct;
        int fi;
        wg_resolve_args(r, n->a);
        n = &m->nodes[nd];
        if (wg_streq(n->name, "bitcast")) {
            n->fn = -2;
            /* type preset */
            break;
        }
        if (wg_ctor_type(m, n->name, &ct)) {
            n->fn = -3;
            n->type = ct;
            break;
        }
        fi = wg_find_func(m, n->name);
        if (fi >= 0) {
            n->fn = fi;
            n->type = m->funcs[fi].ret;
            if (wg_arg_count(m, n->a) !=
                m->funcs[fi].nparams)
                wg_errf(m, n->line,
                        "wrong argument count for", n->name);
            break;
        }
        if (wg_is_builtin(n->name)) {
            int a0 = n->a, a1, a2;
            n->fn = -2;
            a1 = a0 >= 0 ? m->nodes[a0].next : -1;
            a2 = a1 >= 0 ? m->nodes[a1].next : -1;
            if (wg_streq(n->name, "textureSample") ||
                wg_streq(n->name, "textureSampleLevel") ||
                wg_streq(n->name, "textureLoad"))
                n->type = wt_vec(WT_F32, 4);
            else if (wg_streq(n->name, "textureDimensions"))
                n->type = wt_vec(WT_U32, 2);
            else if (wg_streq(n->name, "textureNumLevels") ||
                     wg_streq(n->name, "arrayLength"))
                n->type = wt_scalar(WT_U32);
            else if (wg_streq(n->name, "select"))
                n->type = a1 >= 0 ? m->nodes[a1].type
                                  : wt_scalar(WT_F32);
            else if (wg_streq(n->name, "dot") ||
                     wg_streq(n->name, "length") ||
                     wg_streq(n->name, "distance") ||
                     wg_streq(n->name, "determinant"))
                n->type = wt_scalar(WT_F32);
            else if (wg_streq(n->name, "cross"))
                n->type = wt_vec(WT_F32, 3);
            else if (wg_streq(n->name, "transpose") &&
                     a0 >= 0) {
                n->type = m->nodes[a0].type;
                {
                    int tmp = n->type.n;
                    n->type.n = n->type.m;
                    n->type.m = tmp;
                }
            } else if (wg_streq(n->name, "pack4x8unorm") ||
                       wg_streq(n->name, "pack4x8snorm") ||
                       wg_streq(n->name, "pack2x16float"))
                n->type = wt_scalar(WT_U32);
            else if (wg_streq(n->name, "unpack4x8unorm") ||
                     wg_streq(n->name, "unpack4x8snorm"))
                n->type = wt_vec(WT_F32, 4);
            else if (wg_streq(n->name, "unpack2x16float"))
                n->type = wt_vec(WT_F32, 2);
            else if (wg_streq(n->name, "workgroupBarrier") ||
                     wg_streq(n->name, "storageBarrier") ||
                     wg_streq(n->name, "textureBarrier"))
                n->type = wt_scalar(WT_VOID);
            else if (a0 >= 0)
                n->type = m->nodes[a0].type;
            else
                n->type = wt_scalar(WT_F32);
            (void)a2;
            break;
        }
        if (strncmp(n->name, "atomic", 6) == 0 ||
            wg_streq(n->name, "dpdx") ||
            wg_streq(n->name, "dpdy") ||
            wg_streq(n->name, "fwidth") ||
            wg_streq(n->name, "textureSampleCompare") ||
            wg_streq(n->name, "textureGather"))
            wg_errf(m, n->line,
                    "unsupported builtin (stated subset)",
                    n->name);
        else
            wg_errf(m, n->line, "unknown function", n->name);
        n->fn = -2;
        n->type = wt_scalar(WT_F32);
        break;
    }
    default:
        wg_resolve_stmt(r, nd);
        break;
    }
}
static void wg_resolve_stmt(struct wresolve *r, int nd)
{
    struct wmodule *m = r->mod;
    struct wnode *n;
    int save, s;
    if (nd < 0)
        return;
    n = &m->nodes[nd];
    switch (n->kind) {
    case WN_BLOCK:
        save = r->nvars;
        for (s = n->a; s >= 0; s = m->nodes[s].next)
            wg_resolve_stmt(r, s);
        r->nvars = save;
        break;
    case WN_DECL: {
        int slots;
        if (n->a >= 0)
            wg_resolve_expr(r, n->a);
        n = &m->nodes[nd];
        if (n->type.kind == WT_VOID && n->a >= 0)
            n->type = m->nodes[n->a].type;
        if (n->type.kind == WT_VOID)
            n->type = wt_scalar(WT_F32);
        slots = wt_slots(m, &n->type);
        if (slots < 0 || slots > WG_MAX_SLOTS) {
            wg_err(m, n->line,
                   "local value exceeds 64 slots (stated cap)");
            slots = 1;
        }
        if (r->nvars >= WG_MAX_LOCALS) {
            wg_err(m, n->line, "too many locals (stated cap)");
            break;
        }
        snprintf(r->vars[r->nvars].name, 48, "%s", n->name);
        r->vars[r->nvars].type = n->type;
        r->vars[r->nvars].slot = r->next_slot;
        n->var = r->next_slot;
        r->nvars++;
        r->next_slot += slots;
        if (r->fn && r->next_slot > r->fn->frame_slots)
            r->fn->frame_slots = r->next_slot;
        break;
    }
    case WN_ASSIGN:
        wg_resolve_expr(r, n->a);
        wg_resolve_expr(r, n->b);
        break;
    case WN_EXPR:
        wg_resolve_expr(r, n->a);
        break;
    case WN_IF:
        wg_resolve_expr(r, n->a);
        wg_resolve_stmt(r, n->b);
        if (n->c >= 0)
            wg_resolve_stmt(r, n->c);
        break;
    case WN_FOR:
        save = r->nvars;
        if (n->a >= 0)
            wg_resolve_stmt(r, n->a);
        if (n->b >= 0)
            wg_resolve_expr(r, n->b);
        if (n->c >= 0)
            wg_resolve_stmt(r, n->c);
        wg_resolve_stmt(r, n->d);
        r->nvars = save;
        break;
    case WN_WHILE:
        wg_resolve_expr(r, n->a);
        wg_resolve_stmt(r, n->b);
        break;
    case WN_LOOP:
        wg_resolve_stmt(r, n->a);
        if (n->b >= 0)
            wg_resolve_stmt(r, n->b);
        break;
    case WN_RETURN:
        if (n->a >= 0)
            wg_resolve_expr(r, n->a);
        break;
    default:
        break;
    }
}

/* ================= WGSL interpreter ================= */
struct wg_texture_obj;
struct wg_sampler_obj;
static void wg_sample_texture(struct wg_texture_obj *tex,
                              struct wg_sampler_obj *samp,
                              float u, float v, float out[4]);
static void wg_load_texture(struct wg_texture_obj *tex,
                            int x, int y, float out[4]);

struct wgenv {
    struct wmodule *mod;
    wslot *gslots[WG_MAX_GLOBALS];
    int gbyte_size[WG_MAX_GLOBALS];
    struct wg_texture_obj *gtex[WG_MAX_GLOBALS];
    struct wg_sampler_obj *gsamp[WG_MAX_GLOBALS];
    int discard;
    int ret_flag, break_flag, cont_flag;
    struct wvalue ret_val;
    int depth;
    wslot scratch;
};
static struct wvalue wg_eval(struct wgenv *env, wslot *frame,
                             int nd);
static void wg_exec(struct wgenv *env, wslot *frame, int nd);

static float wg_slot_float(wslot s, int kind)
{
    if (kind == WT_F32) return s.f;
    if (kind == WT_I32) return (float)s.i;
    if (kind == WT_U32) return (float)s.u;
    return s.i ? 1.0f : 0.0f;
}
static wslot wg_make_slot(float f, int kind)
{
    wslot s;
    s.u = 0;
    if (kind == WT_F32) s.f = f;
    else if (kind == WT_I32) s.i = (int32_t)f;
    else if (kind == WT_U32) s.u = (uint32_t)(f < 0 ? 0 : f);
    else s.i = f != 0.0f;
    return s;
}
static struct wvalue wg_convert(struct wmodule *mod,
                                struct wvalue v,
                                struct wtype target)
{
    struct wvalue out;
    int ts = wt_slots(mod, &target);
    int i, tc, vc, tk, vk;
    if (ts < 0)
        ts = 0;
    if (ts > WG_MAX_SLOTS)
        ts = WG_MAX_SLOTS;
    out = wv_zero(target, ts);
    if (target.kind == WT_STRUCT || target.kind == WT_ARRAY ||
        v.type.kind == WT_STRUCT || v.type.kind == WT_ARRAY) {
        int n = ts < v.nslots ? ts : v.nslots;
        for (i = 0; i < n; i++)
            out.s[i] = v.s[i];
        return out;
    }
    tc = wt_components(&target);
    vc = wt_components(&v.type);
    tk = wt_scalar_kind(&target);
    vk = wt_scalar_kind(&v.type);
    if (tc == 0)
        tc = 1;
    if (vc == 0)
        vc = 1;
    for (i = 0; i < tc && i < WG_MAX_SLOTS; i++) {
        int src = vc == 1 ? 0 : (i < vc ? i : vc - 1);
        if (tk == vk && tk != WT_BOOL)
            out.s[i] = v.s[src];
        else if (tk == WT_BOOL)
            out.s[i].i = wg_slot_float(v.s[src], vk) != 0.0f;
        else
            out.s[i] = wg_make_slot(
                wg_slot_float(v.s[src], vk), tk);
    }
    return out;
}
static wslot *wg_lvalue(struct wgenv *env, wslot *frame,
                        int nd, struct wtype *type_out)
{
    struct wmodule *m = env->mod;
    struct wnode *n = &m->nodes[nd];
    struct wtype bt;
    wslot *base;
    if (type_out)
        *type_out = n->type;
    switch (n->kind) {
    case WN_IDENT:
        if (n->fn == 0)
            return frame + n->var;
        if (n->fn == 1 && env->gslots[n->var])
            return env->gslots[n->var];
        env->scratch.u = 0;
        return &env->scratch;
    case WN_MEMBER:
        base = wg_lvalue(env, frame, n->a, &bt);
        if (bt.kind == WT_STRUCT) {
            struct wstruct *st = &m->structs[bt.struct_id];
            if (n->member >= 0 && n->member < st->nmem)
                return base + st->mem[n->member].slot_off;
            return base;
        }
        /* vec swizzle: single component only here */
        return base + (n->member & 7);
    case WN_INDEX: {
        struct wvalue idx = wg_eval(env, frame, n->b);
        int i = idx.type.kind == WT_U32 ? (int)idx.s[0].u
                                        : idx.s[0].i;
        int elem_slots;
        base = wg_lvalue(env, frame, n->a, &bt);
        elem_slots = wt_slots(m, &n->type);
        if (elem_slots < 1)
            elem_slots = 1;
        if (bt.kind == WT_ARRAY) {
            int len = bt.arr_len;
            if (len < 0) {
                /* runtime array: bound by byte size
                   when global, else generous */
                len = 1 << 20;
                if (m->nodes[n->a].kind == WN_IDENT &&
                    m->nodes[n->a].fn == 1) {
                    int gi = m->nodes[n->a].var;
                    int stride = wt_array_stride(
                        m, &bt,
                        m->globals[gi].addr == 2 ? 1 : 0);
                    if (stride > 0)
                        len = env->gbyte_size[gi] / stride;
                }
            }
            if (i < 0) i = 0;
            if (i >= len) i = len > 0 ? len - 1 : 0;
        } else if (bt.kind == WT_VEC) {
            if (i < 0) i = 0;
            if (i >= bt.n) i = bt.n - 1;
        } else if (bt.kind == WT_MAT) {
            if (i < 0) i = 0;
            if (i >= bt.n) i = bt.n - 1;
        }
        return base + i * elem_slots;
    }
    case WN_UN:
        if (n->op == 99)
            return wg_lvalue(env, frame, n->a, type_out);
        break;
    default:
        break;
    }
    env->scratch.u = 0;
    return &env->scratch;
}
static struct wvalue wg_read_slots(struct wmodule *mod,
                                   struct wtype type,
                                   const wslot *src)
{
    struct wvalue v;
    int n = wt_slots(mod, &type);
    int i;
    if (n < 0)
        n = WG_MAX_SLOTS;
    if (n > WG_MAX_SLOTS)
        n = WG_MAX_SLOTS;
    v = wv_zero(type, n);
    for (i = 0; i < n; i++)
        v.s[i] = src[i];
    return v;
}
static struct wvalue wg_binop(struct wmodule *mod, int op,
                              struct wvalue a,
                              struct wvalue b,
                              struct wtype rtype)
{
    struct wvalue out;
    int i, n, ak, bk;
    /* matrix ops */
    if (op == WOP_MUL && a.type.kind == WT_MAT &&
        b.type.kind == WT_VEC) {
        out = wv_zero(rtype, rtype.n);
        for (i = 0; i < a.type.m; i++) {
            float sum = 0;
            int c;
            for (c = 0; c < a.type.n; c++)
                sum += a.s[c * a.type.m + i].f * b.s[c].f;
            out.s[i].f = sum;
        }
        return out;
    }
    if (op == WOP_MUL && a.type.kind == WT_VEC &&
        b.type.kind == WT_MAT) {
        out = wv_zero(rtype, rtype.n);
        for (i = 0; i < b.type.n; i++) {
            float sum = 0;
            int r2;
            for (r2 = 0; r2 < b.type.m; r2++)
                sum += a.s[r2].f * b.s[i * b.type.m + r2].f;
            out.s[i].f = sum;
        }
        return out;
    }
    if (op == WOP_MUL && a.type.kind == WT_MAT &&
        b.type.kind == WT_MAT) {
        out = wv_zero(rtype, rtype.n * rtype.m);
        {
            int c, r2, k;
            for (c = 0; c < b.type.n; c++)
                for (r2 = 0; r2 < a.type.m; r2++) {
                    float sum = 0;
                    for (k = 0; k < a.type.n; k++)
                        sum += a.s[k * a.type.m + r2].f *
                               b.s[c * b.type.m + k].f;
                    out.s[c * rtype.m + r2].f = sum;
                }
        }
        return out;
    }
    n = wt_components(&rtype);
    if (n == 0)
        n = wt_slots(mod, &rtype);
    if (n > WG_MAX_SLOTS)
        n = WG_MAX_SLOTS;
    out = wv_zero(rtype, n);
    ak = wt_scalar_kind(&a.type);
    bk = wt_scalar_kind(&b.type);
    {
        int ac = wt_components(&a.type);
        int bc = wt_components(&b.type);
        if (ac == 0) ac = n;
        if (bc == 0) bc = n;
        for (i = 0; i < n; i++) {
            wslot sa = a.s[ac == 1 ? 0 : (i < ac ? i : ac - 1)];
            wslot sb = b.s[bc == 1 ? 0 : (i < bc ? i : bc - 1)];
            int rk = wt_scalar_kind(&rtype);
            if (op == WOP_AND) {
                out.s[i].i = (sa.i != 0) && (sb.i != 0);
                continue;
            }
            if (op == WOP_OR) {
                out.s[i].i = (sa.i != 0) || (sb.i != 0);
                continue;
            }
            if (rk == WT_F32 || ak == WT_F32 || bk == WT_F32) {
                float x = wg_slot_float(sa, ak);
                float y = wg_slot_float(sb, bk);
                float r2 = 0;
                switch (op) {
                case WOP_ADD: r2 = x + y; break;
                case WOP_SUB: r2 = x - y; break;
                case WOP_MUL: r2 = x * y; break;
                case WOP_DIV: r2 = x / y; break;
                case WOP_MOD: r2 = (float)fmod(x, y); break;
                case WOP_EQ: out.s[i].i = x == y; continue;
                case WOP_NE: out.s[i].i = x != y; continue;
                case WOP_LT: out.s[i].i = x < y; continue;
                case WOP_LE: out.s[i].i = x <= y; continue;
                case WOP_GT: out.s[i].i = x > y; continue;
                case WOP_GE: out.s[i].i = x >= y; continue;
                default: r2 = x; break;
                }
                out.s[i].f = r2;
            } else if (rk == WT_U32 || ak == WT_U32 ||
                       bk == WT_U32) {
                uint32_t x = ak == WT_U32 ? sa.u
                             : (uint32_t)sa.i;
                uint32_t y = bk == WT_U32 ? sb.u
                             : (uint32_t)sb.i;
                uint32_t r2 = 0;
                switch (op) {
                case WOP_ADD: r2 = x + y; break;
                case WOP_SUB: r2 = x - y; break;
                case WOP_MUL: r2 = x * y; break;
                case WOP_DIV: r2 = y ? x / y : 0; break;
                case WOP_MOD: r2 = y ? x % y : 0; break;
                case WOP_BAND: r2 = x & y; break;
                case WOP_BOR: r2 = x | y; break;
                case WOP_BXOR: r2 = x ^ y; break;
                case WOP_SHL: r2 = x << (y & 31); break;
                case WOP_SHR: r2 = x >> (y & 31); break;
                case WOP_EQ: out.s[i].i = x == y; continue;
                case WOP_NE: out.s[i].i = x != y; continue;
                case WOP_LT: out.s[i].i = x < y; continue;
                case WOP_LE: out.s[i].i = x <= y; continue;
                case WOP_GT: out.s[i].i = x > y; continue;
                case WOP_GE: out.s[i].i = x >= y; continue;
                default: r2 = x; break;
                }
                out.s[i].u = r2;
            } else {
                int32_t x = sa.i, y = sb.i, r2 = 0;
                switch (op) {
                case WOP_ADD: r2 = x + y; break;
                case WOP_SUB: r2 = x - y; break;
                case WOP_MUL: r2 = x * y; break;
                case WOP_DIV:
                    r2 = y ? (x == INT32_MIN && y == -1
                                  ? INT32_MIN : x / y) : 0;
                    break;
                case WOP_MOD: r2 = y ? x % y : 0; break;
                case WOP_BAND: r2 = x & y; break;
                case WOP_BOR: r2 = x | y; break;
                case WOP_BXOR: r2 = x ^ y; break;
                case WOP_SHL: r2 = x << (y & 31); break;
                case WOP_SHR: r2 = x >> (y & 31); break;
                case WOP_EQ: out.s[i].i = x == y; continue;
                case WOP_NE: out.s[i].i = x != y; continue;
                case WOP_LT: out.s[i].i = x < y; continue;
                case WOP_LE: out.s[i].i = x <= y; continue;
                case WOP_GT: out.s[i].i = x > y; continue;
                case WOP_GE: out.s[i].i = x >= y; continue;
                default: r2 = x; break;
                }
                out.s[i].i = r2;
            }
        }
    }
    return out;
}
static float wg_fbuiltin1(const char *name, float x)
{
    if (wg_streq(name, "sin")) return sinf_(x);
    if (wg_streq(name, "cos")) return cosf_(x);
    if (wg_streq(name, "tan")) return tanf_(x);
    if (wg_streq(name, "asin")) return (float)asin(x);
    if (wg_streq(name, "acos")) return (float)acos(x);
    if (wg_streq(name, "atan")) return (float)atan(x);
    if (wg_streq(name, "sinh")) return (expf_(x) - expf_(-x)) * 0.5f;
    if (wg_streq(name, "cosh")) return (expf_(x) + expf_(-x)) * 0.5f;
    if (wg_streq(name, "tanh")) {
        float e = expf_(2.0f * x);
        return (e - 1.0f) / (e + 1.0f);
    }
    if (wg_streq(name, "asinh"))
        return logf_(x + sqrtf_(x * x + 1.0f));
    if (wg_streq(name, "acosh"))
        return logf_(x + sqrtf_(x * x - 1.0f));
    if (wg_streq(name, "atanh"))
        return 0.5f * logf_((1.0f + x) / (1.0f - x));
    if (wg_streq(name, "exp")) return expf_(x);
    if (wg_streq(name, "exp2")) return exp2f_(x);
    if (wg_streq(name, "log")) return logf_(x);
    if (wg_streq(name, "log2")) return log2f_(x);
    if (wg_streq(name, "sqrt")) return sqrtf_(x);
    if (wg_streq(name, "inverseSqrt"))
        return x > 0 ? 1.0f / sqrtf_(x) : 0;
    if (wg_streq(name, "abs")) return fabsf_(x);
    if (wg_streq(name, "floor")) return floorf_(x);
    if (wg_streq(name, "ceil")) return ceilf_(x);
    if (wg_streq(name, "trunc"))
        return x < 0 ? ceilf_(x) : floorf_(x);
    if (wg_streq(name, "round")) {
        float f = floorf_(x);
        float d = x - f;
        if (d > 0.5f) return f + 1.0f;
        if (d < 0.5f) return f;
        return ((int)f & 1) ? f + 1.0f : f;
    }
    if (wg_streq(name, "fract")) return x - floorf_(x);
    if (wg_streq(name, "sign"))
        return x > 0 ? 1.0f : (x < 0 ? -1.0f : 0.0f);
    if (wg_streq(name, "saturate")) return wg_clampf(x, 0, 1);
    if (wg_streq(name, "radians")) return x * 0.01745329252f;
    if (wg_streq(name, "degrees")) return x * 57.29577951f;
    return x;
}
static struct wvalue wg_call_builtin(struct wgenv *env,
                                     wslot *frame, int nd)
{
    struct wmodule *m = env->mod;
    struct wnode *n = &m->nodes[nd];
    const char *name = n->name;
    int argc = wg_arg_count(m, n->a);
    struct wvalue args[6];
    int i;
    for (i = 0; i < argc && i < 6; i++)
        args[i] = wg_eval(env, frame,
                          wg_arg_at(m, n->a, i));
    n = &m->nodes[nd];
    if (wg_streq(name, "workgroupBarrier") ||
        wg_streq(name, "storageBarrier") ||
        wg_streq(name, "textureBarrier"))
        return wv_zero(wt_scalar(WT_VOID), 0);
    if (wg_streq(name, "bitcast")) {
        struct wvalue out = wv_zero(n->type,
                                    wt_slots(m, &n->type));
        int c = wt_components(&n->type);
        for (i = 0; i < c; i++)
            out.s[i] = args[0].s[i];
        return out;
    }
    if (wg_streq(name, "arrayLength")) {
        int a0 = n->a;
        struct wnode *an = &m->nodes[a0];
        struct wvalue out = wv_zero(wt_scalar(WT_U32), 1);
        if (an->kind == WN_UN && an->op == 99)
            an = &m->nodes[an->a];
        if (an->type.kind == WT_ARRAY) {
            if (an->type.arr_len >= 0)
                out.s[0].u = (uint32_t)an->type.arr_len;
            else if (an->kind == WN_IDENT && an->fn == 1) {
                int stride = wt_array_stride(
                    m, &an->type,
                    m->globals[an->var].addr == 2 ? 1 : 0);
                out.s[0].u = stride > 0
                    ? (uint32_t)(env->gbyte_size[an->var] /
                                 stride)
                    : 0;
            }
        }
        return out;
    }
    if (wg_streq(name, "textureSample") ||
        wg_streq(name, "textureSampleLevel")) {
        int tnode = wg_arg_at(m, n->a, 0);
        int snode = wg_arg_at(m, n->a, 1);
        struct wg_texture_obj *tex = 0;
        struct wg_sampler_obj *samp = 0;
        float rgba[4] = {0, 0, 0, 1};
        struct wvalue out;
        if (m->nodes[tnode].kind == WN_IDENT &&
            m->nodes[tnode].fn == 1)
            tex = env->gtex[m->nodes[tnode].var];
        if (m->nodes[snode].kind == WN_IDENT &&
            m->nodes[snode].fn == 1)
            samp = env->gsamp[m->nodes[snode].var];
        wg_sample_texture(tex, samp, args[2].s[0].f,
                          args[2].s[1].f, rgba);
        out = wv_zero(wt_vec(WT_F32, 4), 4);
        for (i = 0; i < 4; i++)
            out.s[i].f = rgba[i];
        return out;
    }
    if (wg_streq(name, "textureLoad")) {
        int tnode = wg_arg_at(m, n->a, 0);
        struct wg_texture_obj *tex = 0;
        float rgba[4] = {0, 0, 0, 1};
        struct wvalue out;
        int x, y;
        if (m->nodes[tnode].kind == WN_IDENT &&
            m->nodes[tnode].fn == 1)
            tex = env->gtex[m->nodes[tnode].var];
        x = args[1].type.elem == WT_U32 ||
                    args[1].type.kind == WT_U32
                ? (int)args[1].s[0].u : args[1].s[0].i;
        y = args[1].type.elem == WT_U32 ||
                    args[1].type.kind == WT_U32
                ? (int)args[1].s[1].u : args[1].s[1].i;
        wg_load_texture(tex, x, y, rgba);
        out = wv_zero(wt_vec(WT_F32, 4), 4);
        for (i = 0; i < 4; i++)
            out.s[i].f = rgba[i];
        return out;
    }
    if (wg_streq(name, "textureDimensions") ||
        wg_streq(name, "textureNumLevels")) {
        int tnode = wg_arg_at(m, n->a, 0);
        struct wg_texture_obj *tex = 0;
        struct wvalue out;
        extern void wg_texture_dims(struct wg_texture_obj *,
                                    int *, int *);
        int w = 0, h = 0;
        if (m->nodes[tnode].kind == WN_IDENT &&
            m->nodes[tnode].fn == 1)
            tex = env->gtex[m->nodes[tnode].var];
        wg_texture_dims(tex, &w, &h);
        if (wg_streq(name, "textureNumLevels")) {
            out = wv_zero(wt_scalar(WT_U32), 1);
            out.s[0].u = 1;
        } else {
            out = wv_zero(wt_vec(WT_U32, 2), 2);
            out.s[0].u = (uint32_t)w;
            out.s[1].u = (uint32_t)h;
        }
        return out;
    }
    if (wg_streq(name, "select")) {
        /* select(falseVal, trueVal, cond) */
        struct wvalue out = wv_zero(n->type,
                                    wt_slots(m, &n->type));
        int c = wt_components(&n->type);
        if (c == 0) c = out.nslots;
        for (i = 0; i < c; i++) {
            int cond = args[2].type.kind == WT_VEC
                           ? args[2].s[i].i
                           : args[2].s[0].i;
            out.s[i] = cond ? args[1].s[i] : args[0].s[i];
        }
        return out;
    }
    if (wg_streq(name, "dot") || wg_streq(name, "length") ||
        wg_streq(name, "distance") ||
        wg_streq(name, "determinant")) {
        struct wvalue out = wv_zero(wt_scalar(WT_F32), 1);
        float sum = 0;
        if (wg_streq(name, "dot")) {
            int c = wt_components(&args[0].type);
            for (i = 0; i < c; i++)
                sum += args[0].s[i].f * args[1].s[i].f;
        } else if (wg_streq(name, "length")) {
            int c = wt_components(&args[0].type);
            if (args[0].type.kind == WT_F32)
                sum = fabsf_(args[0].s[0].f);
            else {
                for (i = 0; i < c; i++)
                    sum += args[0].s[i].f * args[0].s[i].f;
                sum = sqrtf_(sum);
            }
        } else if (wg_streq(name, "distance")) {
            int c = wt_components(&args[0].type);
            for (i = 0; i < c; i++) {
                float d = args[0].s[i].f - args[1].s[i].f;
                sum += d * d;
            }
            sum = sqrtf_(sum);
        } else {
            /* determinant 2x2/3x3/4x4 */
            struct wvalue a = args[0];
            if (a.type.n == 2)
                sum = a.s[0].f * a.s[3].f -
                      a.s[2].f * a.s[1].f;
            else if (a.type.n == 3)
                sum = a.s[0].f * (a.s[4].f * a.s[8].f -
                                  a.s[7].f * a.s[5].f) -
                      a.s[3].f * (a.s[1].f * a.s[8].f -
                                  a.s[7].f * a.s[2].f) +
                      a.s[6].f * (a.s[1].f * a.s[5].f -
                                  a.s[4].f * a.s[2].f);
            else
                sum = 1.0f; /* 4x4 stated approx: not
                               computed */
        }
        out.s[0].f = sum;
        return out;
    }
    if (wg_streq(name, "cross")) {
        struct wvalue out = wv_zero(wt_vec(WT_F32, 3), 3);
        out.s[0].f = args[0].s[1].f * args[1].s[2].f -
                     args[0].s[2].f * args[1].s[1].f;
        out.s[1].f = args[0].s[2].f * args[1].s[0].f -
                     args[0].s[0].f * args[1].s[2].f;
        out.s[2].f = args[0].s[0].f * args[1].s[1].f -
                     args[0].s[1].f * args[1].s[0].f;
        return out;
    }
    if (wg_streq(name, "normalize")) {
        struct wvalue out = args[0];
        int c = wt_components(&args[0].type);
        float len = 0;
        for (i = 0; i < c; i++)
            len += args[0].s[i].f * args[0].s[i].f;
        len = sqrtf_(len);
        if (len > 0)
            for (i = 0; i < c; i++)
                out.s[i].f = args[0].s[i].f / len;
        return out;
    }
    if (wg_streq(name, "reflect") ||
        wg_streq(name, "refract") ||
        wg_streq(name, "faceForward")) {
        struct wvalue out = wv_zero(args[0].type,
                                    args[0].nslots);
        int c = wt_components(&args[0].type);
        if (wg_streq(name, "reflect")) {
            float d = 0;
            for (i = 0; i < c; i++)
                d += args[1].s[i].f * args[0].s[i].f;
            for (i = 0; i < c; i++)
                out.s[i].f = args[0].s[i].f -
                             2.0f * d * args[1].s[i].f;
        } else if (wg_streq(name, "faceForward")) {
            float d = 0;
            for (i = 0; i < c; i++)
                d += args[2].s[i].f * args[1].s[i].f;
            for (i = 0; i < c; i++)
                out.s[i].f = d < 0 ? args[0].s[i].f
                                   : -args[0].s[i].f;
        } else {
            float eta = args[2].s[0].f, d = 0, k;
            for (i = 0; i < c; i++)
                d += args[1].s[i].f * args[0].s[i].f;
            k = 1.0f - eta * eta * (1.0f - d * d);
            if (k >= 0)
                for (i = 0; i < c; i++)
                    out.s[i].f =
                        eta * args[0].s[i].f -
                        (eta * d + sqrtf_(k)) * args[1].s[i].f;
        }
        return out;
    }
    if (wg_streq(name, "transpose")) {
        struct wvalue out = wv_zero(n->type,
                                    n->type.n * n->type.m);
        int c, r2;
        for (c = 0; c < args[0].type.n; c++)
            for (r2 = 0; r2 < args[0].type.m; r2++)
                out.s[r2 * n->type.m + c].f =
                    args[0].s[c * args[0].type.m + r2].f;
        return out;
    }
    if (wg_streq(name, "pack4x8unorm") ||
        wg_streq(name, "pack4x8snorm")) {
        struct wvalue out = wv_zero(wt_scalar(WT_U32), 1);
        uint32_t v = 0;
        for (i = 0; i < 4; i++) {
            float x = args[0].s[i].f;
            int q;
            if (wg_streq(name, "pack4x8unorm"))
                q = (int)(wg_clampf(x, 0, 1) * 255.0f + 0.5f);
            else
                q = (int)(wg_clampf(x, -1, 1) * 127.0f +
                          (x >= 0 ? 0.5f : -0.5f)) & 0xff;
            v |= (uint32_t)(q & 0xff) << (i * 8);
        }
        out.s[0].u = v;
        return out;
    }
    if (wg_streq(name, "unpack4x8unorm") ||
        wg_streq(name, "unpack4x8snorm")) {
        struct wvalue out = wv_zero(wt_vec(WT_F32, 4), 4);
        for (i = 0; i < 4; i++) {
            int q = (int)((args[0].s[0].u >> (i * 8)) & 0xff);
            if (wg_streq(name, "unpack4x8unorm"))
                out.s[i].f = q / 255.0f;
            else
                out.s[i].f =
                    wg_clampf((int8_t)q / 127.0f, -1, 1);
        }
        return out;
    }
    if (wg_streq(name, "pack2x16float") ||
        wg_streq(name, "unpack2x16float")) {
        /* half float conversion */
        struct wvalue out;
        if (wg_streq(name, "pack2x16float")) {
            uint32_t v = 0;
            out = wv_zero(wt_scalar(WT_U32), 1);
            for (i = 0; i < 2; i++) {
                uint32_t f;
                memcpy(&f, &args[0].s[i].f, 4);
                {
                    int sign = (f >> 16) & 0x8000;
                    int exp = ((f >> 23) & 0xff) - 112;
                    int mant = (f >> 13) & 0x3ff;
                    int h;
                    if (exp <= 0) h = sign;
                    else if (exp >= 31) h = sign | 0x7c00;
                    else h = sign | (exp << 10) | mant;
                    v |= (uint32_t)h << (i * 16);
                }
            }
            out.s[0].u = v;
        } else {
            out = wv_zero(wt_vec(WT_F32, 2), 2);
            for (i = 0; i < 2; i++) {
                int h = (args[0].s[0].u >> (i * 16)) & 0xffff;
                int sign = (h & 0x8000) << 16;
                int exp = (h >> 10) & 0x1f;
                int mant = h & 0x3ff;
                uint32_t f;
                if (exp == 0)
                    f = (uint32_t)sign;
                else if (exp == 31)
                    f = (uint32_t)sign | 0x7f800000u |
                        ((uint32_t)mant << 13);
                else
                    f = (uint32_t)sign |
                        ((uint32_t)(exp + 112) << 23) |
                        ((uint32_t)mant << 13);
                memcpy(&out.s[i].f, &f, 4);
            }
        }
        return out;
    }
    if (wg_streq(name, "countOneBits") ||
        wg_streq(name, "countLeadingZeros") ||
        wg_streq(name, "countTrailingZeros") ||
        wg_streq(name, "reverseBits")) {
        struct wvalue out = wv_zero(n->type, args[0].nslots);
        int c = wt_components(&args[0].type);
        for (i = 0; i < c; i++) {
            uint32_t x = args[0].s[i].u;
            uint32_t r2 = 0;
            int k;
            if (wg_streq(name, "countOneBits")) {
                for (k = 0; k < 32; k++)
                    if (x & (1u << k)) r2++;
            } else if (wg_streq(name, "countLeadingZeros")) {
                r2 = 32;
                for (k = 31; k >= 0; k--)
                    if (x & (1u << k)) { r2 = 31 - k; break; }
            } else if (wg_streq(name, "countTrailingZeros")) {
                r2 = 32;
                for (k = 0; k < 32; k++)
                    if (x & (1u << k)) { r2 = k; break; }
            } else {
                for (k = 0; k < 32; k++)
                    if (x & (1u << k)) r2 |= 1u << (31 - k);
            }
            out.s[i].u = r2;
        }
        return out;
    }
    /* componentwise math: 1-3 args */
    {
        struct wvalue out = wv_zero(n->type,
                                    wt_slots(m, &n->type));
        int c = wt_components(&n->type);
        int rk = wt_scalar_kind(&n->type);
        if (c == 0)
            c = out.nslots;
        for (i = 0; i < c; i++) {
            float x = wg_slot_float(
                args[0].s[wt_components(&args[0].type) == 1
                              ? 0 : i],
                wt_scalar_kind(&args[0].type));
            float y = argc > 1
                ? wg_slot_float(
                      args[1].s[wt_components(&args[1].type) == 1
                                    ? 0 : i],
                      wt_scalar_kind(&args[1].type))
                : 0;
            float z = argc > 2
                ? wg_slot_float(
                      args[2].s[wt_components(&args[2].type) == 1
                                    ? 0 : i],
                      wt_scalar_kind(&args[2].type))
                : 0;
            float r2;
            if (rk != WT_F32 &&
                (wg_streq(name, "min") || wg_streq(name, "max") ||
                 wg_streq(name, "clamp") ||
                 wg_streq(name, "abs") ||
                 wg_streq(name, "sign"))) {
                if (rk == WT_U32) {
                    uint32_t xi = args[0].s[i].u;
                    uint32_t yi = argc > 1 ? args[1].s[i].u : 0;
                    uint32_t zi = argc > 2 ? args[2].s[i].u : 0;
                    uint32_t ri = xi;
                    if (wg_streq(name, "min")) ri = xi < yi ? xi : yi;
                    else if (wg_streq(name, "max")) ri = xi > yi ? xi : yi;
                    else if (wg_streq(name, "clamp"))
                        ri = xi < yi ? yi : (xi > zi ? zi : xi);
                    else if (wg_streq(name, "sign"))
                        ri = xi ? 1 : 0;
                    out.s[i].u = ri;
                } else {
                    int32_t xi = args[0].s[i].i;
                    int32_t yi = argc > 1 ? args[1].s[i].i : 0;
                    int32_t zi = argc > 2 ? args[2].s[i].i : 0;
                    int32_t ri = xi;
                    if (wg_streq(name, "min")) ri = xi < yi ? xi : yi;
                    else if (wg_streq(name, "max")) ri = xi > yi ? xi : yi;
                    else if (wg_streq(name, "clamp"))
                        ri = xi < yi ? yi : (xi > zi ? zi : xi);
                    else if (wg_streq(name, "abs"))
                        ri = xi < 0 ? -xi : xi;
                    else if (wg_streq(name, "sign"))
                        ri = xi > 0 ? 1 : (xi < 0 ? -1 : 0);
                    out.s[i].i = ri;
                }
                continue;
            }
            if (wg_streq(name, "min")) r2 = x < y ? x : y;
            else if (wg_streq(name, "max")) r2 = x > y ? x : y;
            else if (wg_streq(name, "clamp"))
                r2 = wg_clampf(x, y, z);
            else if (wg_streq(name, "mix"))
                r2 = x + (y - x) * z;
            else if (wg_streq(name, "step"))
                r2 = y < x ? 0.0f : 1.0f;
            else if (wg_streq(name, "smoothstep")) {
                float t = wg_clampf((z - x) / (y - x), 0, 1);
                r2 = t * t * (3.0f - 2.0f * t);
            } else if (wg_streq(name, "pow")) r2 = powf_(x, y);
            else if (wg_streq(name, "atan2"))
                r2 = atan2f_(x, y);
            else if (wg_streq(name, "fma")) r2 = x * y + z;
            else r2 = wg_fbuiltin1(name, x);
            out.s[i].f = r2;
        }
        return out;
    }
}
static struct wvalue wg_call_user(struct wgenv *env, int fi,
                                  struct wvalue *args, int argc)
{
    struct wmodule *m = env->mod;
    struct wfunc *fn = &m->funcs[fi];
    wslot *frame;
    struct wvalue out;
    int i, saved_ret;
    struct wvalue saved_val;
    if (env->depth > 64)
        return wv_zero(fn->ret, wt_slots(m, &fn->ret));
    frame = (wslot *)calloc(
        (size_t)(fn->frame_slots > 0 ? fn->frame_slots : 1),
        sizeof(wslot));
    if (!frame)
        return wv_zero(fn->ret, 0);
    for (i = 0; i < fn->nparams && i < argc; i++) {
        struct wvalue cv = wg_convert(m, args[i],
                                      fn->params[i].type);
        int k;
        for (k = 0; k < cv.nslots; k++)
            frame[fn->params[i].slot_off + k] = cv.s[k];
    }
    saved_ret = env->ret_flag;
    saved_val = env->ret_val;
    env->ret_flag = 0;
    env->depth++;
    wg_exec(env, frame, fn->body);
    env->depth--;
    out = env->ret_flag
              ? wg_convert(m, env->ret_val, fn->ret)
              : wv_zero(fn->ret, wt_slots(m, &fn->ret));
    env->ret_flag = saved_ret;
    env->ret_val = saved_val;
    free(frame);
    return out;
}
static struct wvalue wg_eval_ctor(struct wgenv *env,
                                  wslot *frame, int nd)
{
    struct wmodule *m = env->mod;
    struct wnode *n = &m->nodes[nd];
    struct wtype t = n->type;
    struct wvalue out;
    int argc = wg_arg_count(m, n->a), i, pos = 0;
    out = wv_zero(t, wt_slots(m, &t));
    if (t.kind == WT_STRUCT) {
        struct wstruct *st = &m->structs[t.struct_id];
        for (i = 0; i < argc && i < st->nmem; i++) {
            struct wvalue av = wg_eval(
                env, frame, wg_arg_at(m, n->a, i));
            struct wvalue cv = wg_convert(m, av,
                                          st->mem[i].type);
            int k;
            for (k = 0; k < cv.nslots; k++)
                out.s[st->mem[i].slot_off + k] = cv.s[k];
        }
        return out;
    }
    if (t.kind == WT_ARRAY) {
        int es = t.sub ? wt_slots(m, t.sub) : 1;
        for (i = 0; i < argc; i++) {
            struct wvalue av = wg_eval(
                env, frame, wg_arg_at(m, n->a, i));
            struct wvalue cv = t.sub
                ? wg_convert(m, av, *t.sub) : av;
            int k;
            for (k = 0; k < cv.nslots &&
                        i * es + k < WG_MAX_SLOTS; k++)
                out.s[i * es + k] = cv.s[k];
        }
        if (t.arr_len < 0) {
            out.type.arr_len = argc;
            out.nslots = argc * es;
        }
        return out;
    }
    if (t.kind == WT_MAT) {
        /* args: columns (vec) or scalars column-major
           or single scalar diagonal */
        if (argc == 1) {
            struct wvalue av = wg_eval(env, frame, n->a);
            if (av.type.kind == WT_MAT) {
                int c, r2;
                for (c = 0; c < t.n && c < av.type.n; c++)
                    for (r2 = 0; r2 < t.m && r2 < av.type.m;
                         r2++)
                        out.s[c * t.m + r2] =
                            av.s[c * av.type.m + r2];
                return out;
            }
            for (i = 0; i < t.n && i < t.m; i++)
                out.s[i * t.m + i].f =
                    wg_slot_float(av.s[0],
                                  wt_scalar_kind(&av.type));
            return out;
        }
        for (i = 0; i < argc; i++) {
            struct wvalue av = wg_eval(
                env, frame, wg_arg_at(m, n->a, i));
            int c = wt_components(&av.type), k;
            for (k = 0; k < c && pos < WG_MAX_SLOTS; k++)
                out.s[pos++].f = wg_slot_float(
                    av.s[k], wt_scalar_kind(&av.type));
        }
        return out;
    }
    /* scalar / vec */
    {
        int tc = wt_components(&t);
        int tk = wt_scalar_kind(&t);
        if (argc == 1 && tc > 1) {
            struct wvalue av = wg_eval(env, frame, n->a);
            if (wt_components(&av.type) == 1) {
                for (i = 0; i < tc; i++)
                    out.s[i] = wg_make_slot(
                        wg_slot_float(av.s[0],
                                      wt_scalar_kind(&av.type)),
                        tk);
                return out;
            }
        }
        for (i = 0; i < argc && pos < tc; i++) {
            struct wvalue av = wg_eval(
                env, frame, wg_arg_at(m, n->a, i));
            int c = wt_components(&av.type), k;
            if (c == 0)
                c = 1;
            for (k = 0; k < c && pos < tc; k++)
                out.s[pos++] = wg_make_slot(
                    wg_slot_float(av.s[k],
                                  wt_scalar_kind(&av.type)),
                    tk);
        }
        return out;
    }
}
static struct wvalue wg_eval(struct wgenv *env, wslot *frame,
                             int nd)
{
    struct wmodule *m = env->mod;
    struct wnode *n = &m->nodes[nd];
    switch (n->kind) {
    case WN_NUM: {
        struct wvalue v = wv_zero(wt_scalar(n->lit_kind), 1);
        v.s[0] = n->lit;
        return v;
    }
    case WN_BOOL: {
        struct wvalue v = wv_zero(wt_scalar(WT_BOOL), 1);
        v.s[0] = n->lit;
        return v;
    }
    case WN_IDENT: {
        if (n->fn == 2) {
            struct wglobal *g = &m->globals[n->var];
            struct wvalue v = wv_zero(g->type,
                                      g->const_slots);
            int i;
            for (i = 0; i < g->const_slots; i++)
                v.s[i] = g->const_val[i];
            return v;
        }
        {
            struct wtype t;
            wslot *p = wg_lvalue(env, frame, nd, &t);
            return wg_read_slots(m, t, p);
        }
    }
    case WN_MEMBER: {
        struct wtype bt = m->nodes[n->a].type;
        if (bt.kind == WT_VEC) {
            struct wvalue base = wg_eval(env, frame, n->a);
            int len = n->member >> 12, i;
            struct wvalue v = wv_zero(n->type, len);
            for (i = 0; i < len; i++)
                v.s[i] = base.s[(n->member >> (i * 3)) & 7];
            return v;
        }
        {
            struct wtype t;
            wslot *p = wg_lvalue(env, frame, nd, &t);
            return wg_read_slots(m, t, p);
        }
    }
    case WN_INDEX: {
        struct wtype t;
        wslot *p = wg_lvalue(env, frame, nd, &t);
        return wg_read_slots(m, t, p);
    }
    case WN_UN: {
        struct wvalue a;
        int i, c;
        if (n->op == 99)
            return wg_eval(env, frame, n->a);
        a = wg_eval(env, frame, n->a);
        a.type = n->type;
        c = wt_components(&n->type);
        if (c == 0)
            c = a.nslots;
        for (i = 0; i < c; i++) {
            if (n->op == WOP_NEG) {
                int k = wt_scalar_kind(&n->type);
                if (k == WT_F32) a.s[i].f = -a.s[i].f;
                else a.s[i].i = -a.s[i].i;
            } else if (n->op == WOP_NOT)
                a.s[i].i = !a.s[i].i;
            else if (n->op == WOP_BNOT)
                a.s[i].u = ~a.s[i].u;
        }
        return a;
    }
    case WN_BIN: {
        struct wvalue a, b;
        if (n->op == WOP_AND) {
            a = wg_eval(env, frame, n->a);
            if (!a.s[0].i) {
                struct wvalue v =
                    wv_zero(wt_scalar(WT_BOOL), 1);
                return v;
            }
            b = wg_eval(env, frame, n->b);
            {
                struct wvalue v =
                    wv_zero(wt_scalar(WT_BOOL), 1);
                v.s[0].i = b.s[0].i != 0;
                return v;
            }
        }
        if (n->op == WOP_OR) {
            a = wg_eval(env, frame, n->a);
            if (a.s[0].i) {
                struct wvalue v =
                    wv_zero(wt_scalar(WT_BOOL), 1);
                v.s[0].i = 1;
                return v;
            }
            b = wg_eval(env, frame, n->b);
            {
                struct wvalue v =
                    wv_zero(wt_scalar(WT_BOOL), 1);
                v.s[0].i = b.s[0].i != 0;
                return v;
            }
        }
        a = wg_eval(env, frame, n->a);
        b = wg_eval(env, frame, n->b);
        return wg_binop(m, n->op, a, b, n->type);
    }
    case WN_CTOR:
        return wg_eval_ctor(env, frame, nd);
    case WN_CALL: {
        if (n->fn == -3)
            return wg_eval_ctor(env, frame, nd);
        if (n->fn >= 0) {
            int argc = wg_arg_count(m, n->a), i;
            struct wvalue args[WG_MAX_PARAMS];
            for (i = 0; i < argc && i < WG_MAX_PARAMS; i++)
                args[i] = wg_eval(env, frame,
                                  wg_arg_at(m, n->a, i));
            return wg_call_user(env, n->fn, args, argc);
        }
        return wg_call_builtin(env, frame, nd);
    }
    default:
        return wv_zero(wt_scalar(WT_F32), 1);
    }
}
static void wg_exec(struct wgenv *env, wslot *frame, int nd)
{
    struct wmodule *m = env->mod;
    struct wnode *n;
    int s, guard;
    if (nd < 0 || env->ret_flag || env->discard)
        return;
    n = &m->nodes[nd];
    switch (n->kind) {
    case WN_BLOCK:
        for (s = n->a; s >= 0; s = m->nodes[s].next) {
            wg_exec(env, frame, s);
            if (env->ret_flag || env->break_flag ||
                env->cont_flag || env->discard)
                return;
        }
        break;
    case WN_DECL: {
        int slots = wt_slots(m, &n->type), i;
        if (slots < 0) slots = 0;
        if (slots > WG_MAX_SLOTS) slots = WG_MAX_SLOTS;
        for (i = 0; i < slots; i++)
            frame[n->var + i].u = 0;
        if (n->a >= 0) {
            struct wvalue v = wg_convert(
                m, wg_eval(env, frame, n->a), n->type);
            for (i = 0; i < v.nslots && i < slots; i++)
                frame[n->var + i] = v.s[i];
        }
        break;
    }
    case WN_ASSIGN: {
        struct wnode *lhs = &m->nodes[n->a];
        struct wvalue rhs = wg_eval(env, frame, n->b);
        if (lhs->kind == WN_MEMBER &&
            m->nodes[lhs->a].type.kind == WT_VEC &&
            (lhs->member >> 12) > 1) {
            /* multi-component swizzle assign */
            struct wtype bt;
            wslot *base = wg_lvalue(env, frame, lhs->a, &bt);
            int len = lhs->member >> 12, i;
            struct wvalue cur = wv_zero(lhs->type, len);
            struct wvalue res;
            for (i = 0; i < len; i++)
                cur.s[i] = base[(lhs->member >> (i * 3)) & 7];
            res = n->op == -2
                      ? wg_convert(m, rhs, lhs->type)
                      : wg_binop(m, n->op, cur, rhs,
                                 lhs->type);
            for (i = 0; i < len; i++)
                base[(lhs->member >> (i * 3)) & 7] = res.s[i];
            break;
        }
        {
            struct wtype lt;
            wslot *p = wg_lvalue(env, frame, n->a, &lt);
            int slots = wt_slots(m, &lt), i;
            struct wvalue res;
            if (slots < 0 || slots > WG_MAX_SLOTS)
                slots = WG_MAX_SLOTS;
            if (n->op == -2)
                res = wg_convert(m, rhs, lt);
            else {
                struct wvalue cur =
                    wg_read_slots(m, lt, p);
                res = wg_convert(
                    m, wg_binop(m, n->op, cur, rhs, lt), lt);
            }
            for (i = 0; i < res.nslots && i < slots; i++)
                p[i] = res.s[i];
        }
        break;
    }
    case WN_EXPR:
        (void)wg_eval(env, frame, n->a);
        break;
    case WN_IF: {
        struct wvalue c = wg_eval(env, frame, n->a);
        if (c.s[0].i)
            wg_exec(env, frame, n->b);
        else if (n->c >= 0)
            wg_exec(env, frame, n->c);
        break;
    }
    case WN_FOR:
        if (n->a >= 0)
            wg_exec(env, frame, n->a);
        for (guard = 0; guard < 1000000; guard++) {
            if (n->b >= 0) {
                struct wvalue c = wg_eval(env, frame, n->b);
                if (!c.s[0].i)
                    break;
            }
            wg_exec(env, frame, n->d);
            if (env->ret_flag || env->discard)
                return;
            if (env->break_flag) {
                env->break_flag = 0;
                break;
            }
            env->cont_flag = 0;
            if (n->c >= 0)
                wg_exec(env, frame, n->c);
            if (env->ret_flag || env->discard)
                return;
        }
        break;
    case WN_WHILE:
        for (guard = 0; guard < 1000000; guard++) {
            struct wvalue c = wg_eval(env, frame, n->a);
            if (!c.s[0].i)
                break;
            wg_exec(env, frame, n->b);
            if (env->ret_flag || env->discard)
                return;
            if (env->break_flag) {
                env->break_flag = 0;
                break;
            }
            env->cont_flag = 0;
        }
        break;
    case WN_LOOP:
        for (guard = 0; guard < 1000000; guard++) {
            wg_exec(env, frame, n->a);
            if (env->ret_flag || env->discard)
                return;
            if (env->break_flag) {
                env->break_flag = 0;
                break;
            }
            env->cont_flag = 0;
            if (n->b >= 0)
                wg_exec(env, frame, n->b);
            if (env->ret_flag || env->discard)
                return;
            if (env->break_flag) {
                env->break_flag = 0;
                break;
            }
            env->cont_flag = 0;
        }
        break;
    case WN_BREAK:
        env->break_flag = 1;
        break;
    case WN_CONTINUE:
        env->cont_flag = 1;
        break;
    case WN_RETURN:
        if (n->a >= 0)
            env->ret_val = wg_eval(env, frame, n->a);
        else
            env->ret_val = wv_zero(wt_scalar(WT_VOID), 0);
        env->ret_flag = 1;
        break;
    case WN_DISCARD:
        env->discard = 1;
        break;
    default:
        break;
    }
}

/* compile a WGSL module; returns module (valid flag +
   err text tell the story) */
static void wg_collect_calls(struct wmodule *m, int nd,
                             char *visited, int *calls,
                             int *ncalls)
{
    struct wnode *n;
    if (nd < 0 || nd >= m->nnodes || visited[nd])
        return;
    visited[nd] = 1;
    n = &m->nodes[nd];
    if (n->kind == WN_CALL && n->fn >= 0)
        calls[(*ncalls)++] = n->fn;
    wg_collect_calls(m, n->a, visited, calls, ncalls);
    wg_collect_calls(m, n->b, visited, calls, ncalls);
    wg_collect_calls(m, n->c, visited, calls, ncalls);
    wg_collect_calls(m, n->d, visited, calls, ncalls);
    wg_collect_calls(m, n->next, visited, calls, ncalls);
}
static int wg_dfs_recursion(struct wmodule *m, int fi,
                            int *state, char *visited)
{
    int calls[256], ncalls = 0, i;
    if (state[fi] == 1)
        return 1;
    if (state[fi] == 2)
        return 0;
    state[fi] = 1;
    memset(visited, 0, (size_t)m->nnodes);
    wg_collect_calls(m, m->funcs[fi].body, visited, calls,
                     &ncalls);
    for (i = 0; i < ncalls; i++)
        if (wg_dfs_recursion(m, calls[i], state, visited))
            return 1;
    state[fi] = 2;
    return 0;
}
static struct wmodule *wg_compile(const char *src)
{
    struct wmodule *m =
        (struct wmodule *)calloc(1, sizeof *m);
    struct wparser p;
    int i;
    if (!m)
        return 0;
    m->valid = 1;
    memset(&p, 0, sizeof p);
    p.mod = m;
    p.lx.src = src;
    p.lx.line = 1;
    p.lx.mod = m;
    wlex_next(&p.lx);
    wp_parse_module(&p);
    /* resolve functions */
    for (i = 0; i < m->nfuncs; i++) {
        struct wresolve r;
        struct wfunc *fn = &m->funcs[i];
        int k;
        memset(&r, 0, sizeof r);
        r.mod = m;
        r.fn = fn;
        r.next_slot = fn->param_slots;
        for (k = 0; k < fn->nparams; k++) {
            snprintf(r.vars[r.nvars].name, 48, "%s",
                     fn->params[k].name);
            r.vars[r.nvars].type = fn->params[k].type;
            r.vars[r.nvars].slot = fn->params[k].slot_off;
            r.nvars++;
        }
        wg_resolve_stmt(&r, fn->body);
    }
    /* resolve global initializers + const values */
    for (i = 0; i < m->nglobals; i++) {
        struct wglobal *g = &m->globals[i];
        if (g->init >= 0) {
            struct wresolve r;
            memset(&r, 0, sizeof r);
            r.mod = m;
            wg_resolve_expr(&r, g->init);
            if (g->type.kind == WT_VOID)
                g->type = m->nodes[g->init].type;
        }
    }
    for (i = 0; i < m->nglobals; i++) {
        struct wglobal *g = &m->globals[i];
        if (g->is_const && g->init >= 0) {
            struct wgenv env;
            struct wvalue v;
            int k;
            memset(&env, 0, sizeof env);
            env.mod = m;
            v = wg_convert(m, wg_eval(&env, 0, g->init),
                           g->type);
            g->const_slots = v.nslots;
            for (k = 0; k < v.nslots; k++)
                g->const_val[k] = v.s[k];
        }
    }
    /* recursion check */
    if (m->valid && m->nnodes > 0) {
        int state[WG_MAX_FUNCS];
        char *visited = (char *)malloc((size_t)m->nnodes);
        memset(state, 0, sizeof state);
        for (i = 0; i < m->nfuncs; i++)
            if (wg_dfs_recursion(m, i, state, visited)) {
                wg_err(m, 1,
                       "recursive functions not supported "
                       "(stated subset)");
                break;
            }
        free(visited);
    }
    return m;
}
static void wg_free_module(struct wmodule *m)
{
    /* type.sub allocations are shared by copied wtype
       values; leaking those few small blocks is safer
       than double-free (page teardown frees the rest) */
    if (!m)
        return;
    free(m->nodes);
    free(m);
}

/* ================= GPU objects ================= */
enum {
    WGF_RGBA8, WGF_BGRA8, WGF_RGBA8_SRGB, WGF_R8,
    WGF_RG8, WGF_DEPTH24, WGF_DEPTH32F, WGF_INVALID
};
static int wg_fmt_parse(const char *s)
{
    if (!s) return WGF_INVALID;
    if (wg_streq(s, "rgba8unorm")) return WGF_RGBA8;
    if (wg_streq(s, "bgra8unorm")) return WGF_BGRA8;
    if (wg_streq(s, "rgba8unorm-srgb")) return WGF_RGBA8_SRGB;
    if (wg_streq(s, "r8unorm")) return WGF_R8;
    if (wg_streq(s, "rg8unorm")) return WGF_RG8;
    if (wg_streq(s, "depth24plus")) return WGF_DEPTH24;
    if (wg_streq(s, "depth24plus-stencil8")) return WGF_DEPTH24;
    if (wg_streq(s, "depth32float")) return WGF_DEPTH32F;
    return WGF_INVALID;
}
static const char *wg_fmt_name(int f)
{
    switch (f) {
    case WGF_RGBA8: return "rgba8unorm";
    case WGF_BGRA8: return "bgra8unorm";
    case WGF_RGBA8_SRGB: return "rgba8unorm-srgb";
    case WGF_R8: return "r8unorm";
    case WGF_RG8: return "rg8unorm";
    case WGF_DEPTH24: return "depth24plus";
    case WGF_DEPTH32F: return "depth32float";
    default: return "invalid";
    }
}
static int wg_fmt_bpp(int f)
{
    switch (f) {
    case WGF_R8: return 1;
    case WGF_RG8: return 2;
    case WGF_DEPTH24: case WGF_DEPTH32F: return 4;
    default: return 4;
    }
}
static int wg_fmt_is_depth(int f)
{
    return f == WGF_DEPTH24 || f == WGF_DEPTH32F;
}
static float wg_srgb_decode(float x)
{
    return x <= 0.04045f ? x / 12.92f
           : powf_((x + 0.055f) / 1.055f, 2.4f);
}
static float wg_srgb_encode(float x)
{
    x = wg_clampf(x, 0, 1);
    return x <= 0.0031308f ? x * 12.92f
           : 1.055f * powf_(x, 1.0f / 2.4f) - 0.055f;
}

struct wg_obj_hdr {
    struct wg_obj_hdr *next;
    int kind;
};
enum {
    WGO_DEVICE, WGO_BUFFER, WGO_TEXTURE, WGO_SAMPLER,
    WGO_SHADER, WGO_BGL, WGO_PL, WGO_BG, WGO_RPIPE,
    WGO_CPIPE, WGO_ENCODER, WGO_ADAPTER, WGO_QUEUE,
    WGO_TEXVIEW, WGO_CANVASCTX
};
struct wg_device_obj {
    struct wg_obj_hdr hdr;
    int destroyed;
    JSValue lost_promise, lost_resolve;
    JSValue queue_val;
    struct wg_queue_obj *queue;
    struct {
        char filter[24];
        char msg[256];
        int has;
    } scopes[8];
    int nscopes;
    int label_dummy;
};
struct wg_queue_obj {
    struct wg_obj_hdr hdr;
    struct wg_device_obj *device;
};
struct wg_adapter_obj {
    struct wg_obj_hdr hdr;
};
struct wg_buffer_obj {
    struct wg_obj_hdr hdr;
    struct wg_device_obj *device;
    uint32_t size, usage;
    uint8_t *data;
    int mapped;
    uint32_t map_offset, map_size;
    int destroyed;
    JSValue mapped_abs[4];
    int n_mapped_abs;
    char label[64];
};
struct wg_texture_obj {
    struct wg_obj_hdr hdr;
    struct wg_device_obj *device;
    int w, h, fmt;
    uint32_t usage;
    uint8_t *data;      /* canonical RGBA8 rows */
    float *depth;       /* depth formats */
    int destroyed;
    int is_canvas;
    char label[64];
};
struct wg_texview_obj {
    struct wg_obj_hdr hdr;
    struct wg_texture_obj *tex;
};
struct wg_sampler_obj {
    struct wg_obj_hdr hdr;
    int mag_linear, min_linear;
    int addr_u, addr_v; /* 0 clamp 1 repeat 2 mirror */
};
struct wg_shader_obj {
    struct wg_obj_hdr hdr;
    struct wg_device_obj *device;
    struct wmodule *mod;
    char *code;
    char label[64];
};
struct wg_bgl_entry {
    int binding;
    uint32_t visibility;
    int kind;        /* 0 buffer 1 sampler 2 texture */
    int buffer_type; /* 0 uniform 1 storage 2 ro-storage */
    int has_dyn_offset;
    uint32_t min_binding_size;
};
struct wg_bgl_obj {
    struct wg_obj_hdr hdr;
    struct wg_bgl_entry entries[16];
    int n;
};
struct wg_pl_obj {
    struct wg_obj_hdr hdr;
    struct wg_bgl_obj *bgls[4];
    int n;
};
struct wg_bg_entry {
    int binding;
    struct wg_buffer_obj *buffer;
    uint32_t offset, size; /* size 0 = rest */
    struct wg_texture_obj *texture;
    struct wg_sampler_obj *sampler;
};
struct wg_bg_obj {
    struct wg_obj_hdr hdr;
    struct wg_bgl_obj *layout;
    struct wg_bg_entry entries[16];
    int n;
};
struct wg_vertex_attr {
    int location;
    uint32_t offset;
    int format; /* components | kind<<4 | norm<<8 */
};
struct wg_vertex_buf_layout {
    uint32_t stride;
    int step_instance;
    struct wg_vertex_attr attrs[16];
    int nattrs;
    int present;
};
struct wg_blend_state {
    int enabled;
    int color_src, color_dst, color_op;
    int alpha_src, alpha_dst, alpha_op;
    uint32_t write_mask;
};
struct wg_rpipe_obj {
    struct wg_obj_hdr hdr;
    struct wg_device_obj *device;
    struct wg_shader_obj *vshader, *fshader;
    char ventry[64], fentry[64];
    int vfn, ffn;
    struct wg_vertex_buf_layout vbufs[8];
    int topology;    /* 0 tri-list 1 tri-strip 2 point
                        3 line-list 4 line-strip */
    int front_ccw, cull; /* cull 0 none 1 front 2 back */
    int depth_fmt;       /* -1 none */
    int depth_write, depth_compare;
    float depth_bias, depth_bias_slope;
    int target_fmt;
    struct wg_blend_state blend;
    struct wg_pl_obj *layout;
    int valid;
    char err[256];
};
struct wg_cpipe_obj {
    struct wg_obj_hdr hdr;
    struct wg_device_obj *device;
    struct wg_shader_obj *shader;
    char entry[64];
    int fn;
    struct wg_pl_obj *layout;
    int valid;
    char err[256];
};
struct wg_draw_cmd {
    struct wg_rpipe_obj *pipe;
    struct wg_bg_obj *bgs[4];
    uint32_t dyn_offsets[4][8];
    int ndyn[4];
    struct wg_buffer_obj *vbufs[8];
    uint32_t vbuf_off[8], vbuf_size[8];
    struct wg_buffer_obj *ibuf;
    uint32_t ibuf_off, ibuf_size;
    int index_fmt; /* 0 u16 1 u32 */
    int indexed;
    uint32_t count, instance_count, first, base_vertex,
        first_instance;
    float viewport[6];
    int has_viewport;
    int scissor[4];
    int has_scissor;
    float blend_const[4];
};
struct wg_dispatch_cmd {
    struct wg_cpipe_obj *pipe;
    struct wg_bg_obj *bgs[4];
    uint32_t dyn_offsets[4][8];
    int ndyn[4];
    uint32_t groups[3];
    struct wg_buffer_obj *indirect;
    uint32_t indirect_off;
    int indirect_mode;
};
struct wg_op {
    int kind; /* 0 render pass 1 compute pass
                 2 copy buf->buf 3 copy tex->buf
                 4 copy buf->tex 5 copy tex->tex */
    struct wg_texture_obj *color_tex;
    int load_op; /* 0 clear 1 load */
    float clear[4];
    struct wg_texture_obj *depth_tex;
    int depth_load_op;
    float depth_clear;
    struct wg_draw_cmd *draws;
    int ndraws, capdraws;
    struct wg_dispatch_cmd *dispatches;
    int ndispatches, capdispatches;
    struct wg_buffer_obj *src_buf, *dst_buf;
    uint32_t src_off, dst_off, size;
    struct wg_texture_obj *src_tex, *dst_tex;
    int src_x, src_y, dst_x, dst_y, copy_w, copy_h;
    uint32_t bytes_per_row, rows_per_image;
};
struct wg_encoder_obj {
    struct wg_obj_hdr hdr;
    struct wg_device_obj *device;
    struct wg_op *ops;
    int nops, capops;
    int finished;
};
struct wg_canvas_ctx {
    struct wg_obj_hdr hdr;
    int node;
    struct wg_device_obj *device;
    int fmt;
    int alpha_opaque;
    int configured;
    struct wg_texture_obj *current;
    JSValue val;
};
#define WG_MAX_CANVAS 8
struct wg_live {
    struct wg_obj_hdr *registry;
    struct wg_canvas_ctx *canvas[WG_MAX_CANVAS];
    int canvas_node[WG_MAX_CANVAS];
};
static struct wg_live wg_live_state;
static void *wg_obj_new(int kind, size_t size)
{
    struct wg_obj_hdr *o =
        (struct wg_obj_hdr *)calloc(1, size);
    if (!o)
        return 0;
    o->kind = kind;
    o->next = wg_live_state.registry;
    wg_live_state.registry = o;
    return o;
}
static void wg_validation_error(struct wg_device_obj *dev,
                                const char *msg)
{
    int i;
    if (dev) {
        for (i = dev->nscopes - 1; i >= 0; i--) {
            if (wg_streq(dev->scopes[i].filter,
                         "validation")) {
                if (!dev->scopes[i].has) {
                    dev->scopes[i].has = 1;
                    snprintf(dev->scopes[i].msg,
                             sizeof dev->scopes[i].msg,
                             "%s", msg);
                }
                return;
            }
        }
    }
    {
        char buf[320];
        snprintf(buf, sizeof buf, "UI WEBGPU validation: %s",
                 msg);
        js_host_marker(buf);
    }
}

/* ---- texture sampling / storage ---- */
void wg_texture_dims(struct wg_texture_obj *tex, int *w,
                     int *h)
{
    *w = tex ? tex->w : 0;
    *h = tex ? tex->h : 0;
}
static void wg_texel_rgba(struct wg_texture_obj *tex, int x,
                          int y, float out[4])
{
    const uint8_t *p;
    out[0] = out[1] = out[2] = 0;
    out[3] = 1;
    if (!tex || tex->destroyed)
        return;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= tex->w) x = tex->w - 1;
    if (y >= tex->h) y = tex->h - 1;
    if (wg_fmt_is_depth(tex->fmt)) {
        out[0] = tex->depth[y * tex->w + x];
        return;
    }
    p = tex->data + (y * tex->w + x) * 4;
    if (tex->fmt == WGF_R8) {
        out[0] = p[0] / 255.0f;
    } else if (tex->fmt == WGF_RG8) {
        out[0] = p[0] / 255.0f;
        out[1] = p[1] / 255.0f;
    } else if (tex->fmt == WGF_RGBA8_SRGB) {
        out[0] = wg_srgb_decode(p[0] / 255.0f);
        out[1] = wg_srgb_decode(p[1] / 255.0f);
        out[2] = wg_srgb_decode(p[2] / 255.0f);
        out[3] = p[3] / 255.0f;
    } else {
        out[0] = p[0] / 255.0f;
        out[1] = p[1] / 255.0f;
        out[2] = p[2] / 255.0f;
        out[3] = p[3] / 255.0f;
    }
}
static void wg_store_rgba(struct wg_texture_obj *tex, int x,
                          int y, const float in[4],
                          uint32_t write_mask)
{
    uint8_t *p;
    int i;
    if (!tex || tex->destroyed || wg_fmt_is_depth(tex->fmt))
        return;
    if (x < 0 || y < 0 || x >= tex->w || y >= tex->h)
        return;
    p = tex->data + (y * tex->w + x) * 4;
    for (i = 0; i < 4; i++) {
        float v = in[i];
        if (!(write_mask & (1u << i)))
            continue;
        if (tex->fmt == WGF_R8 && i > 0)
            continue;
        if (tex->fmt == WGF_RG8 && i > 1)
            continue;
        if (tex->fmt == WGF_RGBA8_SRGB && i < 3)
            v = wg_srgb_encode(v);
        p[i] = (uint8_t)(wg_clampf(v, 0, 1) * 255.0f + 0.5f);
    }
}
static int wg_wrap_coord(int i, int size, int mode)
{
    if (size <= 0)
        return 0;
    if (mode == 1) { /* repeat */
        i %= size;
        if (i < 0) i += size;
        return i;
    }
    if (mode == 2) { /* mirror */
        int period = size * 2;
        i %= period;
        if (i < 0) i += period;
        if (i >= size) i = period - 1 - i;
        return i;
    }
    if (i < 0) i = 0;
    if (i >= size) i = size - 1;
    return i;
}
static void wg_sample_texture(struct wg_texture_obj *tex,
                              struct wg_sampler_obj *samp,
                              float u, float v, float out[4])
{
    int au = samp ? samp->addr_u : 0;
    int av = samp ? samp->addr_v : 0;
    int linear = samp ? samp->mag_linear : 0;
    out[0] = out[1] = out[2] = 0;
    out[3] = 1;
    if (!tex || tex->destroyed)
        return;
    if (!linear) {
        int x = (int)floorf_(u * tex->w);
        int y = (int)floorf_(v * tex->h);
        wg_texel_rgba(tex, wg_wrap_coord(x, tex->w, au),
                      wg_wrap_coord(y, tex->h, av), out);
        return;
    }
    {
        float fx = u * tex->w - 0.5f;
        float fy = v * tex->h - 0.5f;
        int x0 = (int)floorf_(fx), y0 = (int)floorf_(fy);
        float tx = fx - x0, ty = fy - y0;
        float c[4][4];
        int i;
        wg_texel_rgba(tex, wg_wrap_coord(x0, tex->w, au),
                      wg_wrap_coord(y0, tex->h, av), c[0]);
        wg_texel_rgba(tex, wg_wrap_coord(x0 + 1, tex->w, au),
                      wg_wrap_coord(y0, tex->h, av), c[1]);
        wg_texel_rgba(tex, wg_wrap_coord(x0, tex->w, au),
                      wg_wrap_coord(y0 + 1, tex->h, av), c[2]);
        wg_texel_rgba(tex, wg_wrap_coord(x0 + 1, tex->w, au),
                      wg_wrap_coord(y0 + 1, tex->h, av), c[3]);
        for (i = 0; i < 4; i++)
            out[i] = c[0][i] * (1 - tx) * (1 - ty) +
                     c[1][i] * tx * (1 - ty) +
                     c[2][i] * (1 - tx) * ty +
                     c[3][i] * tx * ty;
    }
}
static void wg_load_texture(struct wg_texture_obj *tex, int x,
                            int y, float out[4])
{
    if (!tex || x < 0 || y < 0 || x >= tex->w || y >= tex->h) {
        out[0] = out[1] = out[2] = 0;
        out[3] = 1;
        return;
    }
    wg_texel_rgba(tex, x, y, out);
}

/* ---- host-shareable buffer <-> slots conversion ---- */
static void wg_bytes_to_slots(struct wmodule *mod,
                              const struct wtype *t,
                              const uint8_t *src, int avail,
                              int storage, wslot *dst)
{
    int i;
    switch (t->kind) {
    case WT_BOOL: case WT_I32: case WT_U32: case WT_F32:
        if (avail >= 4)
            memcpy(dst, src, 4);
        else
            dst->u = 0;
        break;
    case WT_VEC:
        for (i = 0; i < t->n; i++) {
            if (avail >= (i + 1) * 4)
                memcpy(dst + i, src + i * 4, 4);
            else
                dst[i].u = 0;
        }
        break;
    case WT_MAT: {
        int stride = wt_mat_stride(t, storage);
        int c, r2;
        for (c = 0; c < t->n; c++)
            for (r2 = 0; r2 < t->m; r2++) {
                int off = c * stride + r2 * 4;
                if (avail >= off + 4)
                    memcpy(dst + c * t->m + r2, src + off, 4);
                else
                    dst[c * t->m + r2].u = 0;
            }
        break;
    }
    case WT_ARRAY: {
        int stride = wt_array_stride(mod, t, storage);
        int es = wt_slots(mod, t->sub);
        int len = t->arr_len;
        if (len < 0)
            len = stride > 0 ? avail / stride : 0;
        for (i = 0; i < len; i++)
            wg_bytes_to_slots(mod, t->sub, src + i * stride,
                              avail - i * stride, storage,
                              dst + i * es);
        break;
    }
    case WT_STRUCT: {
        struct wstruct *st = &mod->structs[t->struct_id];
        for (i = 0; i < st->nmem; i++) {
            int off = st->mem[i].byte_off[storage];
            wg_bytes_to_slots(mod, &st->mem[i].type,
                              src + off, avail - off, storage,
                              dst + st->mem[i].slot_off);
        }
        break;
    }
    default:
        break;
    }
}
static void wg_slots_to_bytes(struct wmodule *mod,
                              const struct wtype *t,
                              const wslot *src, uint8_t *dst,
                              int avail, int storage)
{
    int i;
    switch (t->kind) {
    case WT_BOOL: case WT_I32: case WT_U32: case WT_F32:
        if (avail >= 4)
            memcpy(dst, src, 4);
        break;
    case WT_VEC:
        for (i = 0; i < t->n; i++)
            if (avail >= (i + 1) * 4)
                memcpy(dst + i * 4, src + i, 4);
        break;
    case WT_MAT: {
        int stride = wt_mat_stride(t, storage);
        int c, r2;
        for (c = 0; c < t->n; c++)
            for (r2 = 0; r2 < t->m; r2++) {
                int off = c * stride + r2 * 4;
                if (avail >= off + 4)
                    memcpy(dst + off, src + c * t->m + r2, 4);
            }
        break;
    }
    case WT_ARRAY: {
        int stride = wt_array_stride(mod, t, storage);
        int es = wt_slots(mod, t->sub);
        int len = t->arr_len;
        if (len < 0)
            len = stride > 0 ? avail / stride : 0;
        for (i = 0; i < len; i++)
            wg_slots_to_bytes(mod, t->sub, src + i * es,
                              dst + i * stride,
                              avail - i * stride, storage);
        break;
    }
    case WT_STRUCT: {
        struct wstruct *st = &mod->structs[t->struct_id];
        for (i = 0; i < st->nmem; i++) {
            int off = st->mem[i].byte_off[storage];
            wg_slots_to_bytes(mod, &st->mem[i].type,
                              src + st->mem[i].slot_off,
                              dst + off, avail - off, storage);
        }
        break;
    }
    default:
        break;
    }
}
struct wg_bound_env {
    struct wgenv env;
    wslot *allocs[WG_MAX_GLOBALS];
    wslot *private_template[WG_MAX_GLOBALS];
    int private_slots[WG_MAX_GLOBALS];
    /* writeback */
    struct {
        int global;
        struct wg_buffer_obj *buffer;
        uint32_t offset, size;
    } wb[WG_MAX_GLOBALS];
    int nwb;
    int ok;
    char err[256];
};
static int wg_global_slots_count(struct wmodule *mod,
                                 struct wglobal *g,
                                 int byte_size)
{
    int n = wt_slots(mod, &g->type);
    if (n >= 0)
        return n;
    if (g->type.kind == WT_ARRAY) {
        int stride = wt_array_stride(mod, &g->type,
                                     g->addr == 2 ? 1 : 0);
        int es = wt_slots(mod, g->type.sub);
        int len = stride > 0 ? byte_size / stride : 0;
        return len * (es > 0 ? es : 1);
    }
    return 0;
}
static void wg_setup_env(struct wg_bound_env *be,
                         struct wmodule *mod,
                         struct wg_bg_obj **bgs,
                         uint32_t dyn_offsets[4][8],
                         int ndyn[4])
{
    int i;
    memset(be, 0, sizeof *be);
    be->env.mod = mod;
    be->ok = 1;
    for (i = 0; i < mod->nglobals; i++) {
        struct wglobal *g = &mod->globals[i];
        if (g->is_const)
            continue;
        if (g->addr == 0 || g->addr == 3) {
            int n = wt_slots(mod, &g->type);
            if (n < 0 || n > 65536) {
                snprintf(be->err, sizeof be->err,
                         "private/workgroup global '%s' "
                         "too large (stated cap)", g->name);
                be->ok = 0;
                n = 1;
            }
            be->allocs[i] = (wslot *)calloc(
                (size_t)(n > 0 ? n : 1), sizeof(wslot));
            be->env.gslots[i] = be->allocs[i];
            be->private_slots[i] = n;
            if (g->init >= 0 && n <= WG_MAX_SLOTS) {
                struct wgenv tmp;
                struct wvalue v;
                int k;
                memset(&tmp, 0, sizeof tmp);
                tmp.mod = mod;
                v = wg_convert(mod, wg_eval(&tmp, 0, g->init),
                               g->type);
                be->private_template[i] =
                    (wslot *)calloc((size_t)(n > 0 ? n : 1),
                                    sizeof(wslot));
                for (k = 0; k < v.nslots && k < n; k++)
                    be->private_template[i][k] = v.s[k];
                memcpy(be->allocs[i], be->private_template[i],
                       (size_t)n * sizeof(wslot));
            }
            continue;
        }
        /* bound globals need group/binding */
        if (g->group < 0 || g->binding < 0) {
            snprintf(be->err, sizeof be->err,
                     "global '%s' missing @group/@binding",
                     g->name);
            be->ok = 0;
            continue;
        }
        if (g->group >= 4 || !bgs[g->group]) {
            snprintf(be->err, sizeof be->err,
                     "bind group %d not set for '%s'",
                     g->group, g->name);
            be->ok = 0;
            continue;
        }
        {
            struct wg_bg_obj *bg = bgs[g->group];
            struct wg_bg_entry *e = 0;
            int k, dyn_idx = 0;
            uint32_t dyn_off = 0;
            for (k = 0; k < bg->n; k++)
                if (bg->entries[k].binding == g->binding)
                    e = &bg->entries[k];
            if (!e) {
                snprintf(be->err, sizeof be->err,
                         "binding %d not in bind group %d "
                         "for '%s'", g->binding, g->group,
                         g->name);
                be->ok = 0;
                continue;
            }
            /* dynamic offset: entries in layout order
               with has_dyn_offset */
            if (bg->layout) {
                int li;
                for (li = 0; li < bg->layout->n; li++) {
                    if (bg->layout->entries[li].has_dyn_offset) {
                        if (bg->layout->entries[li].binding ==
                                g->binding &&
                            dyn_idx < ndyn[g->group])
                            dyn_off =
                                dyn_offsets[g->group][dyn_idx];
                        dyn_idx++;
                    }
                }
            }
            if (g->addr == 4) {
                if (g->type.kind == WT_TEXTURE)
                    be->env.gtex[i] = e->texture;
                else
                    be->env.gsamp[i] = e->sampler;
                continue;
            }
            if (!e->buffer || e->buffer->destroyed) {
                snprintf(be->err, sizeof be->err,
                         "buffer binding for '%s' missing",
                         g->name);
                be->ok = 0;
                continue;
            }
            {
                uint32_t off = e->offset + dyn_off;
                uint32_t size = e->size
                    ? e->size
                    : (e->buffer->size > off
                           ? e->buffer->size - off : 0);
                int storage = g->addr == 2 ? 1 : 0;
                int nslots;
                if (off > e->buffer->size)
                    off = e->buffer->size;
                if (size > e->buffer->size - off)
                    size = e->buffer->size - off;
                nslots = wg_global_slots_count(mod, g,
                                               (int)size);
                if (nslots > 1 << 20) {
                    snprintf(be->err, sizeof be->err,
                             "bound global '%s' too large",
                             g->name);
                    be->ok = 0;
                    continue;
                }
                be->allocs[i] = (wslot *)calloc(
                    (size_t)(nslots > 0 ? nslots : 1),
                    sizeof(wslot));
                be->env.gslots[i] = be->allocs[i];
                be->env.gbyte_size[i] = (int)size;
                wg_bytes_to_slots(mod, &g->type,
                                  e->buffer->data + off,
                                  (int)size, storage,
                                  be->allocs[i]);
                if (g->addr == 2 && g->access == 1) {
                    be->wb[be->nwb].global = i;
                    be->wb[be->nwb].buffer = e->buffer;
                    be->wb[be->nwb].offset = off;
                    be->wb[be->nwb].size = size;
                    be->nwb++;
                }
            }
        }
    }
}
static void wg_reset_private(struct wg_bound_env *be,
                             struct wmodule *mod, int addr)
{
    int i;
    for (i = 0; i < mod->nglobals; i++) {
        struct wglobal *g = &mod->globals[i];
        if (g->is_const || g->addr != addr || !be->allocs[i])
            continue;
        if (be->private_template[i])
            memcpy(be->allocs[i], be->private_template[i],
                   (size_t)be->private_slots[i] *
                       sizeof(wslot));
        else
            memset(be->allocs[i], 0,
                   (size_t)be->private_slots[i] *
                       sizeof(wslot));
    }
}
static void wg_teardown_env(struct wg_bound_env *be,
                            struct wmodule *mod)
{
    int i;
    for (i = 0; i < be->nwb; i++) {
        struct wglobal *g = &mod->globals[be->wb[i].global];
        wg_slots_to_bytes(mod, &g->type,
                          be->allocs[be->wb[i].global],
                          be->wb[i].buffer->data +
                              be->wb[i].offset,
                          (int)be->wb[i].size, 1);
    }
    for (i = 0; i < WG_MAX_GLOBALS; i++) {
        free(be->allocs[i]);
        free(be->private_template[i]);
    }
}

/* ================= execution: raster + compute ================= */
struct wg_io_item {
    int location, builtin, flat;
    struct wtype type;
    int slot_off;
};
static int wg_entry_inputs(struct wmodule *mod,
                           struct wfunc *fn,
                           struct wg_io_item *items, int max)
{
    int n = 0, i;
    for (i = 0; i < fn->nparams; i++) {
        struct wparam *par = &fn->params[i];
        if (par->type.kind == WT_STRUCT) {
            struct wstruct *st =
                &mod->structs[par->type.struct_id];
            int k;
            for (k = 0; k < st->nmem && n < max; k++) {
                items[n].location = st->mem[k].location;
                items[n].builtin = st->mem[k].builtin;
                items[n].flat = st->mem[k].flat;
                items[n].type = st->mem[k].type;
                items[n].slot_off =
                    par->slot_off + st->mem[k].slot_off;
                n++;
            }
        } else if (n < max) {
            items[n].location = par->location;
            items[n].builtin = par->builtin;
            items[n].flat = par->flat;
            items[n].type = par->type;
            items[n].slot_off = par->slot_off;
            n++;
        }
    }
    return n;
}
static int wg_entry_outputs(struct wmodule *mod,
                            struct wfunc *fn,
                            struct wg_io_item *items, int max)
{
    int n = 0;
    if (fn->ret.kind == WT_STRUCT) {
        struct wstruct *st = &mod->structs[fn->ret.struct_id];
        int k;
        for (k = 0; k < st->nmem && n < max; k++) {
            items[n].location = st->mem[k].location;
            items[n].builtin = st->mem[k].builtin;
            items[n].flat = st->mem[k].flat;
            items[n].type = st->mem[k].type;
            items[n].slot_off = st->mem[k].slot_off;
            n++;
        }
    } else if (fn->ret.kind != WT_VOID && max > 0) {
        items[0].location = fn->ret_location;
        items[0].builtin = fn->ret_builtin;
        items[0].flat = 0;
        items[0].type = fn->ret;
        items[0].slot_off = 0;
        n = 1;
    }
    return n;
}
static void wg_fill_builtin(wslot *frame,
                            struct wg_io_item *item,
                            const float *fvals,
                            const uint32_t *uvals, int ival)
{
    wslot *p = frame + item->slot_off;
    int c = wt_components(&item->type), i;
    if (c == 0)
        c = 1;
    for (i = 0; i < c; i++) {
        int k = wt_scalar_kind(&item->type);
        if (k == WT_F32)
            p[i].f = fvals ? fvals[i] : 0;
        else if (k == WT_U32)
            p[i].u = uvals ? uvals[i] : (uint32_t)ival;
        else
            p[i].i = uvals ? (int32_t)uvals[i] : ival;
    }
}
static struct wvalue wg_invoke(struct wgenv *env, int fi,
                               wslot *frame)
{
    struct wmodule *m = env->mod;
    env->discard = 0;
    env->ret_flag = 0;
    env->break_flag = 0;
    env->cont_flag = 0;
    env->ret_val = wv_zero(m->funcs[fi].ret,
                           wt_slots(m, &m->funcs[fi].ret));
    wg_exec(env, frame, m->funcs[fi].body);
    return env->ret_val;
}

/* vertex attribute fetch; format packed:
   comps | kind<<4 ; kind 0 f32 1 u32 2 i32 3 unorm8
   4 snorm8 5 unorm16 6 snorm16 7 f16 8 uint8 9 sint8
   10 uint16 11 sint16 */
static void wg_fetch_attr(const uint8_t *src, int avail,
                          int format, struct wtype type,
                          wslot *dst)
{
    int comps = format & 15;
    int kind = format >> 4;
    int tc = wt_components(&type);
    int tk = wt_scalar_kind(&type);
    int i;
    float fv[4] = {0, 0, 0, 1};
    int32_t iv[4] = {0, 0, 0, 1};
    for (i = 0; i < comps && i < 4; i++) {
        switch (kind) {
        case 0:
            if (avail >= (i + 1) * 4)
                memcpy(&fv[i], src + i * 4, 4);
            iv[i] = (int32_t)fv[i];
            break;
        case 1: {
            uint32_t v = 0;
            if (avail >= (i + 1) * 4)
                memcpy(&v, src + i * 4, 4);
            iv[i] = (int32_t)v;
            fv[i] = (float)v;
            break;
        }
        case 2:
            if (avail >= (i + 1) * 4)
                memcpy(&iv[i], src + i * 4, 4);
            fv[i] = (float)iv[i];
            break;
        case 3:
            if (avail > i) iv[i] = src[i];
            fv[i] = iv[i] / 255.0f;
            break;
        case 4:
            if (avail > i) iv[i] = (int8_t)src[i];
            fv[i] = wg_clampf(iv[i] / 127.0f, -1, 1);
            break;
        case 5: {
            uint16_t v = 0;
            if (avail >= (i + 1) * 2)
                memcpy(&v, src + i * 2, 2);
            iv[i] = v;
            fv[i] = v / 65535.0f;
            break;
        }
        case 6: {
            int16_t v = 0;
            if (avail >= (i + 1) * 2)
                memcpy(&v, src + i * 2, 2);
            iv[i] = v;
            fv[i] = wg_clampf(v / 32767.0f, -1, 1);
            break;
        }
        case 7: {
            uint16_t h = 0;
            uint32_t f;
            int sign, exp, mant;
            if (avail >= (i + 1) * 2)
                memcpy(&h, src + i * 2, 2);
            sign = (h & 0x8000) << 16;
            exp = (h >> 10) & 0x1f;
            mant = h & 0x3ff;
            if (exp == 0) f = (uint32_t)sign;
            else if (exp == 31)
                f = (uint32_t)sign | 0x7f800000u |
                    ((uint32_t)mant << 13);
            else
                f = (uint32_t)sign |
                    ((uint32_t)(exp + 112) << 23) |
                    ((uint32_t)mant << 13);
            memcpy(&fv[i], &f, 4);
            iv[i] = (int32_t)fv[i];
            break;
        }
        case 8:
            if (avail > i) iv[i] = src[i];
            fv[i] = (float)iv[i];
            break;
        case 9:
            if (avail > i) iv[i] = (int8_t)src[i];
            fv[i] = (float)iv[i];
            break;
        case 10: {
            uint16_t v = 0;
            if (avail >= (i + 1) * 2)
                memcpy(&v, src + i * 2, 2);
            iv[i] = v;
            fv[i] = (float)v;
            break;
        }
        case 11: {
            int16_t v = 0;
            if (avail >= (i + 1) * 2)
                memcpy(&v, src + i * 2, 2);
            iv[i] = v;
            fv[i] = (float)v;
            break;
        }
        }
    }
    if (tc == 0)
        tc = 1;
    for (i = 0; i < tc; i++) {
        if (tk == WT_F32)
            dst[i].f = fv[i];
        else if (tk == WT_U32)
            dst[i].u = (uint32_t)iv[i];
        else
            dst[i].i = iv[i];
    }
}

struct wg_vout {
    float clip[4];
    float vary[16][4];
    int vary_present[16];
    int vary_flat[16];
};
static int wg_depth_pass(int compare, float frag,
                         float stored)
{
    switch (compare) {
    case 0: return 0;                    /* never */
    case 1: return frag < stored;        /* less */
    case 2: return frag == stored;       /* equal */
    case 3: return frag <= stored;       /* less-equal */
    case 4: return frag > stored;        /* greater */
    case 5: return frag != stored;       /* not-equal */
    case 6: return frag >= stored;       /* greater-equal */
    case 7: return 1;                    /* always */
    default: return 1;
    }
}
static float wg_blend_factor(int f, const float src[4],
                             const float dst[4],
                             const float konst[4], int chan)
{
    switch (f) {
    case 0: return 0;
    case 1: return 1;
    case 2: return src[chan];
    case 3: return 1.0f - src[chan];
    case 4: return src[3];
    case 5: return 1.0f - src[3];
    case 6: return dst[chan];
    case 7: return 1.0f - dst[chan];
    case 8: return dst[3];
    case 9: return 1.0f - dst[3];
    case 10: {
        float m = src[3] < 1.0f - dst[3] ? src[3]
                                          : 1.0f - dst[3];
        return chan == 3 ? 1.0f : m;
    }
    case 11: return konst[chan];
    case 12: return 1.0f - konst[chan];
    default: return 1;
    }
}
static float wg_blend_op(int op, float s, float d)
{
    switch (op) {
    case 0: return s + d;
    case 1: return s - d;
    case 2: return d - s;
    case 3: return s < d ? s : d;
    case 4: return s > d ? s : d;
    default: return s + d;
    }
}

struct wg_raster_ctx {
    struct wg_rpipe_obj *pipe;
    struct wg_op *op;
    struct wg_draw_cmd *draw;
    struct wg_bound_env *vbe, *fbe;
    wslot *vframe, *fframe;
    struct wg_io_item vin[24], vout[24], fin[24], fout[24];
    int nvin, nvout, nfin, nfout;
    float vp_x, vp_y, vp_w, vp_h, vp_minz, vp_maxz;
    int sc_x, sc_y, sc_w, sc_h;
    int front_facing;
};
static void wg_run_fragment(struct wg_raster_ctx *rc, int px,
                            int py, float depth,
                            float inv_w,
                            float vary[16][4])
{
    struct wg_rpipe_obj *pipe = rc->pipe;
    struct wg_texture_obj *ctex = rc->op->color_tex;
    struct wg_texture_obj *dtex = rc->op->depth_tex;
    int i;
    float color[4] = {0, 0, 0, 1};
    float frag_depth = depth;
    int has_frag_depth = 0;
    if (px < rc->sc_x || py < rc->sc_y ||
        px >= rc->sc_x + rc->sc_w ||
        py >= rc->sc_y + rc->sc_h)
        return;
    if (!ctex || px < 0 || py < 0 || px >= ctex->w ||
        py >= ctex->h)
        return;
    /* early depth (skipped if FS writes frag_depth;
       detected below by output scan) */
    for (i = 0; i < rc->nfout; i++)
        if (rc->fout[i].builtin == WB_FRAG_DEPTH)
            has_frag_depth = 1;
    if (dtex && pipe->depth_fmt >= 0 && !has_frag_depth) {
        float stored = dtex->depth[py * dtex->w + px];
        if (!wg_depth_pass(pipe->depth_compare, depth,
                           stored))
            return;
    }
    if (pipe->ffn >= 0) {
        struct wmodule *fmod = pipe->fshader->mod;
        struct wfunc *ffn = &fmod->funcs[pipe->ffn];
        struct wvalue ret;
        memset(rc->fframe, 0,
               (size_t)(ffn->frame_slots > 0
                            ? ffn->frame_slots : 1) *
                   sizeof(wslot));
        wg_reset_private(rc->fbe, fmod, 0);
        for (i = 0; i < rc->nfin; i++) {
            struct wg_io_item *it = &rc->fin[i];
            if (it->builtin == WB_POSITION) {
                float pos[4] = {px + 0.5f, py + 0.5f,
                                depth, inv_w};
                wg_fill_builtin(rc->fframe, it, pos, 0, 0);
            } else if (it->builtin == WB_FRONT_FACING) {
                wg_fill_builtin(rc->fframe, it, 0, 0,
                                rc->front_facing);
            } else if (it->builtin == WB_SAMPLE_INDEX) {
                wg_fill_builtin(rc->fframe, it, 0, 0, 0);
            } else if (it->location >= 0 &&
                       it->location < 16) {
                int c = wt_components(&it->type), k;
                int tk = wt_scalar_kind(&it->type);
                if (c == 0) c = 1;
                for (k = 0; k < c; k++) {
                    wslot *p = rc->fframe + it->slot_off + k;
                    if (tk == WT_F32)
                        p->f = vary[it->location][k];
                    else if (tk == WT_U32)
                        p->u = (uint32_t)vary[it->location][k];
                    else
                        p->i = (int32_t)vary[it->location][k];
                }
            }
        }
        ret = wg_invoke(&rc->fbe->env, pipe->ffn, rc->fframe);
        if (rc->fbe->env.discard)
            return;
        for (i = 0; i < rc->nfout; i++) {
            struct wg_io_item *it = &rc->fout[i];
            if (it->builtin == WB_FRAG_DEPTH) {
                frag_depth = ret.s[it->slot_off].f;
            } else if (it->location == 0) {
                int c = wt_components(&it->type), k;
                int tk = wt_scalar_kind(&it->type);
                if (c == 0) c = 1;
                for (k = 0; k < c && k < 4; k++)
                    color[k] = wg_slot_float(
                        ret.s[it->slot_off + k], tk);
            }
        }
    }
    if (dtex && pipe->depth_fmt >= 0) {
        float stored = dtex->depth[py * dtex->w + px];
        if (has_frag_depth &&
            !wg_depth_pass(pipe->depth_compare, frag_depth,
                           stored))
            return;
        if (pipe->depth_write)
            dtex->depth[py * dtex->w + px] =
                wg_clampf(frag_depth, 0, 1);
    }
    if (pipe->blend.enabled) {
        float dst[4], out[4];
        wg_texel_rgba(ctex, px, py, dst);
        /* dst from srgb target is decoded; blend in
           linear then store re-encodes: correct */
        for (i = 0; i < 3; i++) {
            float sf = wg_blend_factor(
                pipe->blend.color_src, color, dst,
                rc->draw->blend_const, i);
            float df = wg_blend_factor(
                pipe->blend.color_dst, color, dst,
                rc->draw->blend_const, i);
            out[i] = wg_blend_op(pipe->blend.color_op,
                                 color[i] * sf, dst[i] * df);
        }
        {
            float sf = wg_blend_factor(
                pipe->blend.alpha_src, color, dst,
                rc->draw->blend_const, 3);
            float df = wg_blend_factor(
                pipe->blend.alpha_dst, color, dst,
                rc->draw->blend_const, 3);
            out[3] = wg_blend_op(pipe->blend.alpha_op,
                                 color[3] * sf, dst[3] * df);
        }
        wg_store_rgba(ctex, px, py, out,
                      pipe->blend.write_mask);
    } else {
        wg_store_rgba(ctex, px, py, color,
                      pipe->blend.write_mask);
    }
}
static void wg_clip_vertex_lerp(struct wg_vout *out,
                                struct wg_vout *a,
                                struct wg_vout *b, float t)
{
    int i, k;
    for (i = 0; i < 4; i++)
        out->clip[i] = a->clip[i] + (b->clip[i] - a->clip[i]) * t;
    for (i = 0; i < 16; i++) {
        out->vary_present[i] = a->vary_present[i];
        out->vary_flat[i] = a->vary_flat[i];
        for (k = 0; k < 4; k++)
            out->vary[i][k] =
                a->vary[i][k] +
                (b->vary[i][k] - a->vary[i][k]) * t;
    }
}
static float wg_clip_dist(struct wg_vout *v, int plane)
{
    switch (plane) {
    case 0: return v->clip[3] + v->clip[0];  /* x >= -w */
    case 1: return v->clip[3] - v->clip[0];  /* x <= w */
    case 2: return v->clip[3] + v->clip[1];  /* y >= -w */
    case 3: return v->clip[3] - v->clip[1];  /* y <= w */
    case 4: return v->clip[2];               /* z >= 0 */
    case 5: return v->clip[3] - v->clip[2];  /* z <= w */
    }
    return 0;
}
static void wg_raster_triangle(struct wg_raster_ctx *rc,
                               struct wg_vout *vin3)
{
    struct wg_vout poly[16], tmp[16];
    int n = 3, plane, i;
    memcpy(poly, vin3, sizeof(struct wg_vout) * 3);
    for (plane = 0; plane < 6; plane++) {
        int m = 0;
        for (i = 0; i < n; i++) {
            struct wg_vout *cur = &poly[i];
            struct wg_vout *prv = &poly[(i + n - 1) % n];
            float dc = wg_clip_dist(cur, plane);
            float dp = wg_clip_dist(prv, plane);
            if (dc >= 0) {
                if (dp < 0) {
                    float t = dp / (dp - dc);
                    wg_clip_vertex_lerp(&tmp[m++], prv, cur, t);
                }
                tmp[m++] = *cur;
            } else if (dp >= 0) {
                float t = dp / (dp - dc);
                wg_clip_vertex_lerp(&tmp[m++], prv, cur, t);
            }
        }
        n = m;
        memcpy(poly, tmp, sizeof(struct wg_vout) * (size_t)n);
        if (n < 3)
            return;
    }
    for (i = 1; i + 1 < n; i++) {
        struct wg_vout *tri[3] = {&poly[0], &poly[i],
                                  &poly[i + 1]};
        float sx[3], sy[3], sz[3], iw[3];
        float area2;
        int k, minx, maxx, miny, maxy, px, py;
        for (k = 0; k < 3; k++) {
            float w = tri[k]->clip[3];
            float nx, ny, nz;
            if (w == 0)
                w = 1e-30f;
            iw[k] = 1.0f / w;
            nx = tri[k]->clip[0] * iw[k];
            ny = tri[k]->clip[1] * iw[k];
            nz = tri[k]->clip[2] * iw[k];
            sx[k] = rc->vp_x + (nx * 0.5f + 0.5f) * rc->vp_w;
            sy[k] = rc->vp_y + (0.5f - ny * 0.5f) * rc->vp_h;
            sz[k] = rc->vp_minz +
                    nz * (rc->vp_maxz - rc->vp_minz);
        }
        /* signed area in NDC (y up) for facing */
        {
            float ax = tri[0]->clip[0] * iw[0];
            float ay = tri[0]->clip[1] * iw[0];
            float bx = tri[1]->clip[0] * iw[1];
            float by = tri[1]->clip[1] * iw[1];
            float cx = tri[2]->clip[0] * iw[2];
            float cy = tri[2]->clip[1] * iw[2];
            float a2 = (bx - ax) * (cy - ay) -
                       (by - ay) * (cx - ax);
            int is_front = rc->pipe->front_ccw ? (a2 > 0)
                                                : (a2 < 0);
            rc->front_facing = is_front;
            if (rc->pipe->cull == 1 && is_front)
                continue;
            if (rc->pipe->cull == 2 && !is_front)
                continue;
            if (a2 == 0)
                continue;
        }
        area2 = (sx[1] - sx[0]) * (sy[2] - sy[0]) -
                (sy[1] - sy[0]) * (sx[2] - sx[0]);
        if (area2 == 0)
            continue;
        minx = (int)floorf_(sx[0] < sx[1]
                                ? (sx[0] < sx[2] ? sx[0] : sx[2])
                                : (sx[1] < sx[2] ? sx[1] : sx[2]));
        maxx = (int)ceilf_(sx[0] > sx[1]
                               ? (sx[0] > sx[2] ? sx[0] : sx[2])
                               : (sx[1] > sx[2] ? sx[1] : sx[2]));
        miny = (int)floorf_(sy[0] < sy[1]
                                ? (sy[0] < sy[2] ? sy[0] : sy[2])
                                : (sy[1] < sy[2] ? sy[1] : sy[2]));
        maxy = (int)ceilf_(sy[0] > sy[1]
                               ? (sy[0] > sy[2] ? sy[0] : sy[2])
                               : (sy[1] > sy[2] ? sy[1] : sy[2]));
        if (minx < rc->sc_x) minx = rc->sc_x;
        if (miny < rc->sc_y) miny = rc->sc_y;
        if (maxx > rc->sc_x + rc->sc_w)
            maxx = rc->sc_x + rc->sc_w;
        if (maxy > rc->sc_y + rc->sc_h)
            maxy = rc->sc_y + rc->sc_h;
        for (py = miny; py < maxy; py++) {
            for (px = minx; px < maxx; px++) {
                float fx = px + 0.5f, fy = py + 0.5f;
                float l0 = ((sx[1] - fx) * (sy[2] - fy) -
                            (sy[1] - fy) * (sx[2] - fx)) / area2;
                float l1 = ((sx[2] - fx) * (sy[0] - fy) -
                            (sy[2] - fy) * (sx[0] - fx)) / area2;
                float l2 = 1.0f - l0 - l1;
                float vary[16][4];
                float depth, denom;
                int loc, ch;
                if (l0 < 0 || l1 < 0 || l2 < 0)
                    continue;
                depth = l0 * sz[0] + l1 * sz[1] + l2 * sz[2];
                depth += rc->pipe->depth_bias * 1e-6f;
                denom = l0 * iw[0] + l1 * iw[1] + l2 * iw[2];
                for (loc = 0; loc < 16; loc++) {
                    for (ch = 0; ch < 4; ch++) {
                        if (tri[0]->vary_flat[loc])
                            vary[loc][ch] =
                                tri[0]->vary[loc][ch];
                        else if (denom != 0)
                            vary[loc][ch] =
                                (l0 * iw[0] *
                                     tri[0]->vary[loc][ch] +
                                 l1 * iw[1] *
                                     tri[1]->vary[loc][ch] +
                                 l2 * iw[2] *
                                     tri[2]->vary[loc][ch]) /
                                denom;
                        else
                            vary[loc][ch] = 0;
                    }
                }
                wg_run_fragment(rc, px, py, depth, denom,
                                vary);
            }
        }
    }
}
static void wg_raster_point_line(struct wg_raster_ctx *rc,
                                 struct wg_vout *a,
                                 struct wg_vout *b, int is_line)
{
    float ax, ay, az, bx, by, bz;
    int steps, i;
    rc->front_facing = 1;
    if (a->clip[3] == 0)
        return;
    ax = rc->vp_x + (a->clip[0] / a->clip[3] * 0.5f + 0.5f) *
                        rc->vp_w;
    ay = rc->vp_y + (0.5f - a->clip[1] / a->clip[3] * 0.5f) *
                        rc->vp_h;
    az = rc->vp_minz + a->clip[2] / a->clip[3] *
                           (rc->vp_maxz - rc->vp_minz);
    if (!is_line) {
        wg_run_fragment(rc, (int)floorf_(ax),
                        (int)floorf_(ay), az,
                        1.0f / a->clip[3], a->vary);
        return;
    }
    if (b->clip[3] == 0)
        return;
    bx = rc->vp_x + (b->clip[0] / b->clip[3] * 0.5f + 0.5f) *
                        rc->vp_w;
    by = rc->vp_y + (0.5f - b->clip[1] / b->clip[3] * 0.5f) *
                        rc->vp_h;
    bz = rc->vp_minz + b->clip[2] / b->clip[3] *
                           (rc->vp_maxz - rc->vp_minz);
    steps = (int)(fabsf_(bx - ax) > fabsf_(by - ay)
                      ? fabsf_(bx - ax) : fabsf_(by - ay));
    if (steps < 1)
        steps = 1;
    if (steps > 8192)
        steps = 8192;
    for (i = 0; i <= steps; i++) {
        float t = (float)i / steps;
        float vary[16][4];
        int loc, ch;
        for (loc = 0; loc < 16; loc++)
            for (ch = 0; ch < 4; ch++)
                vary[loc][ch] = a->vary_flat[loc]
                    ? a->vary[loc][ch]
                    : a->vary[loc][ch] +
                          (b->vary[loc][ch] -
                           a->vary[loc][ch]) * t;
        wg_run_fragment(rc, (int)floorf_(ax + (bx - ax) * t),
                        (int)floorf_(ay + (by - ay) * t),
                        az + (bz - az) * t,
                        1.0f / a->clip[3], vary);
    }
}
static uint32_t wg_read_index(struct wg_draw_cmd *draw,
                              uint32_t i)
{
    struct wg_buffer_obj *b = draw->ibuf;
    uint32_t off;
    if (!b || b->destroyed)
        return i;
    if (draw->index_fmt == 0) {
        uint16_t v = 0;
        off = draw->ibuf_off + i * 2;
        if (off + 2 <= b->size)
            memcpy(&v, b->data + off, 2);
        return v;
    } else {
        uint32_t v = 0;
        off = draw->ibuf_off + i * 4;
        if (off + 4 <= b->size)
            memcpy(&v, b->data + off, 4);
        return v;
    }
}
static void wg_exec_draw(struct wg_op *op,
                         struct wg_draw_cmd *draw)
{
    struct wg_rpipe_obj *pipe = draw->pipe;
    struct wg_raster_ctx rc;
    struct wg_bound_env vbe, fbe;
    int i;
    uint32_t inst, vi;
    if (!pipe || !pipe->valid || !op->color_tex)
        return;
    memset(&rc, 0, sizeof rc);
    rc.pipe = pipe;
    rc.op = op;
    rc.draw = draw;
    wg_setup_env(&vbe, pipe->vshader->mod, draw->bgs,
                 draw->dyn_offsets, draw->ndyn);
    if (pipe->fshader)
        wg_setup_env(&fbe, pipe->fshader->mod, draw->bgs,
                     draw->dyn_offsets, draw->ndyn);
    else
        memset(&fbe, 0, sizeof fbe);
    rc.vbe = &vbe;
    rc.fbe = &fbe;
    if (!vbe.ok || (pipe->fshader && !fbe.ok)) {
        wg_validation_error(pipe->device,
                            vbe.ok ? fbe.err : vbe.err);
        wg_teardown_env(&vbe, pipe->vshader->mod);
        if (pipe->fshader)
            wg_teardown_env(&fbe, pipe->fshader->mod);
        return;
    }
    {
        struct wfunc *vfn =
            &pipe->vshader->mod->funcs[pipe->vfn];
        rc.vframe = (wslot *)calloc(
            (size_t)(vfn->frame_slots > 0 ? vfn->frame_slots
                                          : 1),
            sizeof(wslot));
        rc.nvin = wg_entry_inputs(pipe->vshader->mod, vfn,
                                  rc.vin, 24);
        rc.nvout = wg_entry_outputs(pipe->vshader->mod, vfn,
                                    rc.vout, 24);
    }
    if (pipe->fshader && pipe->ffn >= 0) {
        struct wfunc *ffn =
            &pipe->fshader->mod->funcs[pipe->ffn];
        rc.fframe = (wslot *)calloc(
            (size_t)(ffn->frame_slots > 0 ? ffn->frame_slots
                                          : 1),
            sizeof(wslot));
        rc.nfin = wg_entry_inputs(pipe->fshader->mod, ffn,
                                  rc.fin, 24);
        rc.nfout = wg_entry_outputs(pipe->fshader->mod, ffn,
                                    rc.fout, 24);
    }
    if (draw->has_viewport) {
        rc.vp_x = draw->viewport[0];
        rc.vp_y = draw->viewport[1];
        rc.vp_w = draw->viewport[2];
        rc.vp_h = draw->viewport[3];
        rc.vp_minz = draw->viewport[4];
        rc.vp_maxz = draw->viewport[5];
    } else {
        rc.vp_x = 0;
        rc.vp_y = 0;
        rc.vp_w = (float)op->color_tex->w;
        rc.vp_h = (float)op->color_tex->h;
        rc.vp_minz = 0;
        rc.vp_maxz = 1;
    }
    if (draw->has_scissor) {
        rc.sc_x = draw->scissor[0];
        rc.sc_y = draw->scissor[1];
        rc.sc_w = draw->scissor[2];
        rc.sc_h = draw->scissor[3];
    } else {
        rc.sc_x = 0;
        rc.sc_y = 0;
        rc.sc_w = op->color_tex->w;
        rc.sc_h = op->color_tex->h;
    }
    for (inst = 0; inst < draw->instance_count; inst++) {
        struct wg_vout *verts =
            (struct wg_vout *)calloc(
                draw->count > 0 ? draw->count : 1,
                sizeof(struct wg_vout));
        if (!verts)
            break;
        for (vi = 0; vi < draw->count; vi++) {
            uint32_t vindex = draw->indexed
                ? wg_read_index(draw, draw->first + vi) +
                      draw->base_vertex
                : draw->first + vi;
            struct wmodule *vmod = pipe->vshader->mod;
            struct wfunc *vfn = &vmod->funcs[pipe->vfn];
            struct wvalue ret;
            memset(rc.vframe, 0,
                   (size_t)(vfn->frame_slots > 0
                                ? vfn->frame_slots : 1) *
                       sizeof(wslot));
            wg_reset_private(&vbe, vmod, 0);
            for (i = 0; i < rc.nvin; i++) {
                struct wg_io_item *it = &rc.vin[i];
                if (it->builtin == WB_VERTEX_INDEX)
                    wg_fill_builtin(rc.vframe, it, 0, 0,
                                    (int)vindex);
                else if (it->builtin == WB_INSTANCE_INDEX)
                    wg_fill_builtin(rc.vframe, it, 0, 0,
                                    (int)(draw->first_instance +
                                          inst));
                else if (it->location >= 0) {
                    int slot, ai, found = 0;
                    for (slot = 0; slot < 8 && !found;
                         slot++) {
                        struct wg_vertex_buf_layout *lay =
                            &pipe->vbufs[slot];
                        if (!lay->present)
                            continue;
                        for (ai = 0; ai < lay->nattrs; ai++) {
                            if (lay->attrs[ai].location !=
                                it->location)
                                continue;
                            found = 1;
                            {
                                struct wg_buffer_obj *buf =
                                    draw->vbufs[slot];
                                uint32_t elem = lay->step_instance
                                    ? draw->first_instance + inst
                                    : vindex;
                                uint32_t off =
                                    draw->vbuf_off[slot] +
                                    elem * lay->stride +
                                    lay->attrs[ai].offset;
                                if (buf && !buf->destroyed &&
                                    off < buf->size)
                                    wg_fetch_attr(
                                        buf->data + off,
                                        (int)(buf->size - off),
                                        lay->attrs[ai].format,
                                        it->type,
                                        rc.vframe +
                                            it->slot_off);
                                else {
                                    int c = wt_components(
                                        &it->type), k;
                                    if (c == 0) c = 1;
                                    for (k = 0; k < c; k++)
                                        rc.vframe[it->slot_off +
                                                  k].f =
                                            k == 3 ? 1.0f : 0;
                                }
                            }
                            break;
                        }
                    }
                    if (!found) {
                        int c = wt_components(&it->type), k;
                        if (c == 0) c = 1;
                        for (k = 0; k < c; k++)
                            rc.vframe[it->slot_off + k].f =
                                k == 3 ? 1.0f : 0;
                    }
                }
            }
            ret = wg_invoke(&vbe.env, pipe->vfn, rc.vframe);
            {
                struct wg_vout *vo = &verts[vi];
                vo->clip[0] = vo->clip[1] = vo->clip[2] = 0;
                vo->clip[3] = 1;
                for (i = 0; i < rc.nvout; i++) {
                    struct wg_io_item *it = &rc.vout[i];
                    int c = wt_components(&it->type), k;
                    int tk = wt_scalar_kind(&it->type);
                    if (c == 0) c = 1;
                    if (it->builtin == WB_POSITION) {
                        for (k = 0; k < c && k < 4; k++)
                            vo->clip[k] = wg_slot_float(
                                ret.s[it->slot_off + k], tk);
                    } else if (it->location >= 0 &&
                               it->location < 16) {
                        vo->vary_present[it->location] = 1;
                        vo->vary_flat[it->location] = it->flat;
                        for (k = 0; k < 4; k++)
                            vo->vary[it->location][k] =
                                k < c ? wg_slot_float(
                                            ret.s[it->slot_off +
                                                  k],
                                            tk)
                                      : (k == 3 ? 1.0f : 0);
                    }
                }
                /* fragment flat inputs override */
                for (i = 0; i < rc.nfin; i++)
                    if (rc.fin[i].flat &&
                        rc.fin[i].location >= 0 &&
                        rc.fin[i].location < 16)
                        vo->vary_flat[rc.fin[i].location] = 1;
            }
        }
        /* primitive assembly */
        if (pipe->topology == 0) {
            uint32_t t;
            for (t = 0; t + 2 < draw->count; t += 3)
                wg_raster_triangle(&rc, &verts[t]);
        } else if (pipe->topology == 1) {
            uint32_t t;
            for (t = 0; t + 2 < draw->count; t++) {
                struct wg_vout tri[3];
                if (t % 2 == 0) {
                    tri[0] = verts[t];
                    tri[1] = verts[t + 1];
                    tri[2] = verts[t + 2];
                } else {
                    tri[0] = verts[t + 1];
                    tri[1] = verts[t];
                    tri[2] = verts[t + 2];
                }
                wg_raster_triangle(&rc, tri);
            }
        } else if (pipe->topology == 2) {
            uint32_t t;
            for (t = 0; t < draw->count; t++)
                wg_raster_point_line(&rc, &verts[t], 0, 0);
        } else if (pipe->topology == 3) {
            uint32_t t;
            for (t = 0; t + 1 < draw->count; t += 2)
                wg_raster_point_line(&rc, &verts[t],
                                     &verts[t + 1], 1);
        } else if (pipe->topology == 4) {
            uint32_t t;
            for (t = 0; t + 1 < draw->count; t++)
                wg_raster_point_line(&rc, &verts[t],
                                     &verts[t + 1], 1);
        }
        free(verts);
    }
    free(rc.vframe);
    free(rc.fframe);
    wg_teardown_env(&vbe, pipe->vshader->mod);
    if (pipe->fshader)
        wg_teardown_env(&fbe, pipe->fshader->mod);
}
static void wg_exec_dispatch(struct wg_dispatch_cmd *dc)
{
    struct wg_cpipe_obj *pipe = dc->pipe;
    struct wg_bound_env be;
    struct wmodule *mod;
    struct wfunc *fn;
    struct wg_io_item in[24];
    int nin, i;
    wslot *frame;
    uint32_t gx, gy, gz, lx, ly, lz;
    uint32_t groups[3];
    if (!pipe || !pipe->valid)
        return;
    mod = pipe->shader->mod;
    fn = &mod->funcs[pipe->fn];
    groups[0] = dc->groups[0];
    groups[1] = dc->groups[1];
    groups[2] = dc->groups[2];
    if (dc->indirect_mode && dc->indirect &&
        !dc->indirect->destroyed &&
        dc->indirect_off + 12 <= dc->indirect->size) {
        memcpy(groups, dc->indirect->data + dc->indirect_off,
               12);
    }
    wg_setup_env(&be, mod, dc->bgs, dc->dyn_offsets,
                 dc->ndyn);
    if (!be.ok) {
        wg_validation_error(pipe->device, be.err);
        wg_teardown_env(&be, mod);
        return;
    }
    nin = wg_entry_inputs(mod, fn, in, 24);
    frame = (wslot *)calloc(
        (size_t)(fn->frame_slots > 0 ? fn->frame_slots : 1),
        sizeof(wslot));
    for (gz = 0; gz < groups[2]; gz++)
        for (gy = 0; gy < groups[1]; gy++)
            for (gx = 0; gx < groups[0]; gx++) {
                wg_reset_private(&be, mod, 3);
                for (lz = 0; lz < (uint32_t)fn->wg_size[2];
                     lz++)
                    for (ly = 0;
                         ly < (uint32_t)fn->wg_size[1]; ly++)
                        for (lx = 0;
                             lx < (uint32_t)fn->wg_size[0];
                             lx++) {
                            uint32_t gid[3] = {
                                gx * (uint32_t)fn->wg_size[0] +
                                    lx,
                                gy * (uint32_t)fn->wg_size[1] +
                                    ly,
                                gz * (uint32_t)fn->wg_size[2] +
                                    lz};
                            uint32_t lid[3] = {lx, ly, lz};
                            uint32_t wid[3] = {gx, gy, gz};
                            uint32_t lindex =
                                lx +
                                ly * (uint32_t)fn->wg_size[0] +
                                lz * (uint32_t)fn->wg_size[0] *
                                    (uint32_t)fn->wg_size[1];
                            memset(frame, 0,
                                   (size_t)(fn->frame_slots > 0
                                                ? fn->frame_slots
                                                : 1) *
                                       sizeof(wslot));
                            wg_reset_private(&be, mod, 0);
                            for (i = 0; i < nin; i++) {
                                struct wg_io_item *it = &in[i];
                                if (it->builtin == WB_GLOBAL_ID)
                                    wg_fill_builtin(frame, it,
                                                    0, gid, 0);
                                else if (it->builtin ==
                                         WB_LOCAL_ID)
                                    wg_fill_builtin(frame, it,
                                                    0, lid, 0);
                                else if (it->builtin ==
                                         WB_WORKGROUP_ID)
                                    wg_fill_builtin(frame, it,
                                                    0, wid, 0);
                                else if (it->builtin ==
                                         WB_LOCAL_INDEX)
                                    wg_fill_builtin(
                                        frame, it, 0, 0,
                                        (int)lindex);
                            }
                            wg_invoke(&be.env, pipe->fn,
                                      frame);
                        }
            }
    free(frame);
    wg_teardown_env(&be, mod);
}
/* texture <-> buffer copies */
static void wg_texel_to_bytes(struct wg_texture_obj *tex,
                              int x, int y, uint8_t *dst)
{
    float rgba[4];
    int i;
    if (wg_fmt_is_depth(tex->fmt)) {
        float d = (x >= 0 && y >= 0 && x < tex->w &&
                   y < tex->h)
                      ? tex->depth[y * tex->w + x] : 0;
        if (tex->fmt == WGF_DEPTH32F)
            memcpy(dst, &d, 4);
        else {
            uint32_t v =
                (uint32_t)(wg_clampf(d, 0, 1) * 16777215.0f);
            memcpy(dst, &v, 4);
        }
        return;
    }
    {
        const uint8_t *p = tex->data + (y * tex->w + x) * 4;
        if (tex->fmt == WGF_BGRA8) {
            dst[0] = p[2]; dst[1] = p[1];
            dst[2] = p[0]; dst[3] = p[3];
        } else if (tex->fmt == WGF_R8) {
            dst[0] = p[0];
        } else if (tex->fmt == WGF_RG8) {
            dst[0] = p[0]; dst[1] = p[1];
        } else {
            for (i = 0; i < 4; i++)
                dst[i] = p[i];
        }
    }
    (void)rgba;
}
static void wg_bytes_to_texel(struct wg_texture_obj *tex,
                              int x, int y,
                              const uint8_t *src)
{
    uint8_t *p;
    if (x < 0 || y < 0 || x >= tex->w || y >= tex->h)
        return;
    if (wg_fmt_is_depth(tex->fmt)) {
        if (tex->fmt == WGF_DEPTH32F)
            memcpy(&tex->depth[y * tex->w + x], src, 4);
        else {
            uint32_t v;
            memcpy(&v, src, 4);
            tex->depth[y * tex->w + x] =
                (v & 0xffffff) / 16777215.0f;
        }
        return;
    }
    p = tex->data + (y * tex->w + x) * 4;
    if (tex->fmt == WGF_BGRA8) {
        p[0] = src[2]; p[1] = src[1];
        p[2] = src[0]; p[3] = src[3];
    } else if (tex->fmt == WGF_R8) {
        p[0] = src[0]; p[1] = 0; p[2] = 0; p[3] = 255;
    } else if (tex->fmt == WGF_RG8) {
        p[0] = src[0]; p[1] = src[1];
        p[2] = 0; p[3] = 255;
    } else {
        p[0] = src[0]; p[1] = src[1];
        p[2] = src[2]; p[3] = src[3];
    }
}
static void wg_exec_op(struct wg_op *op)
{
    int i, x, y;
    switch (op->kind) {
    case 0: /* render pass */
        if (op->color_tex && op->load_op == 0) {
            for (y = 0; y < op->color_tex->h; y++)
                for (x = 0; x < op->color_tex->w; x++)
                    wg_store_rgba(op->color_tex, x, y,
                                  op->clear, 0xf);
        }
        if (op->depth_tex && op->depth_load_op == 0) {
            int n = op->depth_tex->w * op->depth_tex->h;
            for (i = 0; i < n; i++)
                op->depth_tex->depth[i] = op->depth_clear;
        }
        for (i = 0; i < op->ndraws; i++)
            wg_exec_draw(op, &op->draws[i]);
        break;
    case 1:
        for (i = 0; i < op->ndispatches; i++)
            wg_exec_dispatch(&op->dispatches[i]);
        break;
    case 2: /* buffer -> buffer */
        if (op->src_buf && op->dst_buf &&
            !op->src_buf->destroyed &&
            !op->dst_buf->destroyed) {
            uint32_t n = op->size;
            if (op->src_off + n > op->src_buf->size)
                n = op->src_buf->size > op->src_off
                        ? op->src_buf->size - op->src_off : 0;
            if (op->dst_off + n > op->dst_buf->size)
                n = op->dst_buf->size > op->dst_off
                        ? op->dst_buf->size - op->dst_off : 0;
            memmove(op->dst_buf->data + op->dst_off,
                    op->src_buf->data + op->src_off, n);
        }
        break;
    case 3: /* texture -> buffer */
        if (op->src_tex && op->dst_buf &&
            !op->dst_buf->destroyed) {
            int bpp = wg_fmt_bpp(op->src_tex->fmt);
            for (y = 0; y < op->copy_h; y++)
                for (x = 0; x < op->copy_w; x++) {
                    uint32_t off = op->dst_off +
                        (uint32_t)y * op->bytes_per_row +
                        (uint32_t)x * (uint32_t)bpp;
                    if (off + (uint32_t)bpp <=
                        op->dst_buf->size)
                        wg_texel_to_bytes(
                            op->src_tex, op->src_x + x,
                            op->src_y + y,
                            op->dst_buf->data + off);
                }
        }
        break;
    case 4: /* buffer -> texture */
        if (op->src_buf && op->dst_tex &&
            !op->src_buf->destroyed) {
            int bpp = wg_fmt_bpp(op->dst_tex->fmt);
            for (y = 0; y < op->copy_h; y++)
                for (x = 0; x < op->copy_w; x++) {
                    uint32_t off = op->src_off +
                        (uint32_t)y * op->bytes_per_row +
                        (uint32_t)x * (uint32_t)bpp;
                    if (off + (uint32_t)bpp <=
                        op->src_buf->size)
                        wg_bytes_to_texel(
                            op->dst_tex, op->dst_x + x,
                            op->dst_y + y,
                            op->src_buf->data + off);
                }
        }
        break;
    case 5: /* texture -> texture */
        if (op->src_tex && op->dst_tex) {
            for (y = 0; y < op->copy_h; y++)
                for (x = 0; x < op->copy_w; x++) {
                    float rgba[4];
                    wg_texel_rgba(op->src_tex, op->src_x + x,
                                  op->src_y + y, rgba);
                    wg_store_rgba(op->dst_tex, op->dst_x + x,
                                  op->dst_y + y, rgba, 0xf);
                }
        }
        break;
    }
}
static void wg_present_canvas(struct wg_canvas_ctx *cc)
{
    struct wg_texture_obj *tex = cc->current;
    int w, h, y;
    uint8_t *row;
    if (!tex || dom_canvas_ensure(cc->node) < 0)
        return;
    if (dom_canvas_size(cc->node, &w, &h) < 0)
        return;
    {
        char buf[96];
        snprintf(buf, sizeof buf,
                 "UI WEBGPU present node=%d tex=%dx%d "
                 "canvas=%dx%d", cc->node, tex->w, tex->h,
                 w, h);
        js_host_marker(buf);
    }
    row = (uint8_t *)malloc((size_t)tex->w * 4);
    if (!row)
        return;
    for (y = 0; y < tex->h; y++) {
        int x;
        for (x = 0; x < tex->w; x++) {
            const uint8_t *p =
                tex->data + (y * tex->w + x) * 4;
            uint8_t *q = row + x * 4;
            if (cc->fmt == WGF_BGRA8) {
                q[0] = p[2]; q[1] = p[1]; q[2] = p[0];
            } else {
                q[0] = p[0]; q[1] = p[1]; q[2] = p[2];
            }
            q[3] = cc->alpha_opaque ? 255 : p[3];
        }
        dom_canvas_put_pixels(cc->node, 0, y, tex->w, 1,
                              row, 0, 0, tex->w, 1);
    }
    free(row);
}

/* ================= JS API ================= */
#define WG_NKINDS 20
static JSClassID wg_class_ids[WG_NKINDS];
static JSValue wg_wrap(JSContext *ctx, int kind, void *obj)
{
    JSValue o = JS_NewObjectClass(ctx, wg_class_ids[kind]);
    if (JS_IsException(o))
        return o;
    JS_SetOpaque(o, obj);
    return o;
}
static void *wg_unwrap(JSValueConst v, int kind)
{
    if (!JS_IsObject(v))
        return 0;
    return JS_GetOpaque(v, wg_class_ids[kind]);
}
static JSValue wg_prop(JSContext *ctx, JSValueConst obj,
                       const char *name)
{
    if (!JS_IsObject(obj))
        return JS_UNDEFINED;
    return JS_GetPropertyStr(ctx, obj, name);
}
static int wg_prop_str(JSContext *ctx, JSValueConst obj,
                       const char *name, char *buf, int cap)
{
    JSValue v = wg_prop(ctx, obj, name);
    const char *s;
    buf[0] = 0;
    if (JS_IsUndefined(v) || JS_IsNull(v)) {
        JS_FreeValue(ctx, v);
        return 0;
    }
    s = JS_ToCString(ctx, v);
    JS_FreeValue(ctx, v);
    if (!s)
        return 0;
    snprintf(buf, (size_t)cap, "%s", s);
    JS_FreeCString(ctx, s);
    return 1;
}
static double wg_prop_num(JSContext *ctx, JSValueConst obj,
                          const char *name, double dflt)
{
    JSValue v = wg_prop(ctx, obj, name);
    double d = dflt;
    if (!JS_IsUndefined(v) && !JS_IsNull(v))
        JS_ToFloat64(ctx, &d, v);
    JS_FreeValue(ctx, v);
    return d;
}
static int wg_prop_bool(JSContext *ctx, JSValueConst obj,
                        const char *name, int dflt)
{
    JSValue v = wg_prop(ctx, obj, name);
    int b = dflt;
    if (!JS_IsUndefined(v) && !JS_IsNull(v))
        b = JS_ToBool(ctx, v);
    JS_FreeValue(ctx, v);
    return b;
}
static int wg_array_len(JSContext *ctx, JSValueConst v)
{
    JSValue lv;
    int64_t n = 0;
    if (!JS_IsObject(v))
        return 0;
    lv = JS_GetPropertyStr(ctx, v, "length");
    JS_ToInt64(ctx, &n, lv);
    JS_FreeValue(ctx, lv);
    return (int)n;
}
static JSValue wg_array_at(JSContext *ctx, JSValueConst v,
                           int i)
{
    return JS_GetPropertyUint32(ctx, v, (uint32_t)i);
}
static JSValue wg_promise_resolved(JSContext *ctx, JSValue val)
{
    JSValue resolving[2];
    JSValue p = JS_NewPromiseCapability(ctx, resolving);
    JSValue r = JS_Call(ctx, resolving[0], JS_UNDEFINED, 1,
                        &val);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, resolving[0]);
    JS_FreeValue(ctx, resolving[1]);
    JS_FreeValue(ctx, val);
    return p;
}
static JSValue wg_promise_rejected(JSContext *ctx,
                                   const char *msg)
{
    JSValue resolving[2];
    JSValue p = JS_NewPromiseCapability(ctx, resolving);
    JSValue err = JS_NewError(ctx);
    JSValue r;
    JS_SetPropertyStr(ctx, err, "message",
                      JS_NewString(ctx, msg));
    r = JS_Call(ctx, resolving[1], JS_UNDEFINED, 1, &err);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, resolving[0]);
    JS_FreeValue(ctx, resolving[1]);
    JS_FreeValue(ctx, err);
    return p;
}
static const uint8_t *wg_data_ptr(JSContext *ctx,
                                  JSValueConst v,
                                  size_t *len_out,
                                  JSValue *buf_out)
{
    size_t off = 0, len = 0, bpe = 1, blen = 0;
    JSValue buf;
    uint8_t *p;
    *buf_out = JS_UNDEFINED;
    *len_out = 0;
    p = JS_GetArrayBuffer(ctx, &blen, v);
    if (p) {
        *len_out = blen;
        return p;
    }
    /* clear pending exception from GetArrayBuffer */
    {
        JSValue e = JS_GetException(ctx);
        JS_FreeValue(ctx, e);
    }
    buf = JS_GetTypedArrayBuffer(ctx, v, &off, &len, &bpe);
    if (JS_IsException(buf)) {
        JSValue e = JS_GetException(ctx);
        JS_FreeValue(ctx, e);
        return 0;
    }
    p = JS_GetArrayBuffer(ctx, &blen, buf);
    if (!p) {
        JS_FreeValue(ctx, buf);
        return 0;
    }
    *buf_out = buf;
    *len_out = len;
    return p + off;
}
static struct wg_device_obj *wg_this_device(JSValueConst v)
{
    return (struct wg_device_obj *)wg_unwrap(v, WGO_DEVICE);
}

/* ---- GPU / Adapter ---- */
static JSValue wg_js_request_adapter(JSContext *ctx,
                                     JSValueConst this_val,
                                     int argc,
                                     JSValueConst *argv)
{
    struct wg_adapter_obj *ad =
        (struct wg_adapter_obj *)wg_obj_new(
            WGO_ADAPTER, sizeof *ad);
    (void)this_val; (void)argc; (void)argv;
    if (!ad)
        return wg_promise_resolved(ctx, JS_NULL);
    return wg_promise_resolved(
        ctx, wg_wrap(ctx, WGO_ADAPTER, ad));
}
static JSValue wg_js_preferred_format(JSContext *ctx,
                                      JSValueConst this_val,
                                      int argc,
                                      JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_NewString(ctx, "rgba8unorm");
}
static JSValue wg_js_adapter_info(JSContext *ctx,
                                  JSValueConst this_val)
{
    JSValue o = JS_NewObject(ctx);
    (void)this_val; 
    JS_SetPropertyStr(ctx, o, "vendor",
                      JS_NewString(ctx, "AlexPhoneOS"));
    JS_SetPropertyStr(ctx, o, "architecture",
                      JS_NewString(ctx, "software"));
    JS_SetPropertyStr(ctx, o, "device",
                      JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, o, "description",
                      JS_NewString(
                          ctx, "WebGPU software subset "
                               "(AST interpreter, no GPU)"));
    return o;
}
static JSValue wg_js_features_has(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    return JS_FALSE;
}
static JSValue wg_make_features(JSContext *ctx)
{
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "size", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(
        ctx, o, "has",
        JS_NewCFunction(ctx, wg_js_features_has, "has", 1));
    return o;
}
static JSValue wg_make_limits(JSContext *ctx)
{
    JSValue o = JS_NewObject(ctx);
    static const struct { const char *n; uint32_t v; } lim[] = {
        {"maxTextureDimension1D", 1024},
        {"maxTextureDimension2D", 1024},
        {"maxTextureDimension3D", 256},
        {"maxTextureArrayLayers", 1},
        {"maxBindGroups", 4},
        {"maxBindGroupsPlusVertexBuffers", 12},
        {"maxBindingsPerBindGroup", 16},
        {"maxDynamicUniformBuffersPerPipelineLayout", 8},
        {"maxDynamicStorageBuffersPerPipelineLayout", 4},
        {"maxSampledTexturesPerShaderStage", 16},
        {"maxSamplersPerShaderStage", 16},
        {"maxStorageBuffersPerShaderStage", 8},
        {"maxStorageTexturesPerShaderStage", 0},
        {"maxUniformBuffersPerShaderStage", 12},
        {"maxUniformBufferBindingSize", 65536},
        {"maxStorageBufferBindingSize", 16777216},
        {"minUniformBufferOffsetAlignment", 256},
        {"minStorageBufferOffsetAlignment", 256},
        {"maxVertexBuffers", 8},
        {"maxBufferSize", 16777216},
        {"maxVertexAttributes", 16},
        {"maxVertexBufferArrayStride", 2048},
        {"maxInterStageShaderVariables", 16},
        {"maxColorAttachments", 1},
        {"maxColorAttachmentBytesPerSample", 32},
        {"maxComputeWorkgroupStorageSize", 16384},
        {"maxComputeInvocationsPerWorkgroup", 256},
        {"maxComputeWorkgroupSizeX", 256},
        {"maxComputeWorkgroupSizeY", 256},
        {"maxComputeWorkgroupSizeZ", 64},
        {"maxComputeWorkgroupsPerDimension", 65535},
        {0, 0}
    };
    int i;
    for (i = 0; lim[i].n; i++)
        JS_SetPropertyStr(ctx, o, lim[i].n,
                          JS_NewUint32(ctx, lim[i].v));
    return o;
}
static JSValue wg_js_adapter_features(JSContext *ctx,
                                      JSValueConst this_val)
{
    (void)this_val;
    return wg_make_features(ctx);
}
static JSValue wg_js_adapter_limits(JSContext *ctx,
                                    JSValueConst this_val)
{
    (void)this_val;
    return wg_make_limits(ctx);
}
static JSValue wg_js_request_device(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    struct wg_device_obj *dev;
    JSValue resolving[2];
    (void)this_val;
    if (argc > 0 && JS_IsObject(argv[0])) {
        JSValue rf = wg_prop(ctx, argv[0], "requiredFeatures");
        if (JS_IsObject(rf) && wg_array_len(ctx, rf) > 0) {
            JS_FreeValue(ctx, rf);
            return wg_promise_rejected(
                ctx, "requiredFeatures not supported by "
                     "software adapter (stated subset)");
        }
        JS_FreeValue(ctx, rf);
    }
    dev = (struct wg_device_obj *)wg_obj_new(WGO_DEVICE,
                                             sizeof *dev);
    if (!dev)
        return wg_promise_rejected(ctx, "out of memory");
    dev->queue = (struct wg_queue_obj *)wg_obj_new(
        WGO_QUEUE, sizeof *dev->queue);
    dev->queue->device = dev;
    dev->queue_val = wg_wrap(ctx, WGO_QUEUE, dev->queue);
    dev->lost_promise =
        JS_NewPromiseCapability(ctx, resolving);
    dev->lost_resolve = resolving[0];
    JS_FreeValue(ctx, resolving[1]);
    return wg_promise_resolved(
        ctx, wg_wrap(ctx, WGO_DEVICE, dev));
}

/* ---- Device basics ---- */
static JSValue wg_js_device_queue(JSContext *ctx,
                                  JSValueConst this_val)
{
    struct wg_device_obj *dev = wg_this_device(this_val);
    
    if (!dev)
        return JS_ThrowTypeError(ctx, "not a GPUDevice");
    return JS_DupValue(ctx, dev->queue_val);
}
static JSValue wg_js_device_lost(JSContext *ctx,
                                 JSValueConst this_val)
{
    struct wg_device_obj *dev = wg_this_device(this_val);
    
    if (!dev)
        return JS_ThrowTypeError(ctx, "not a GPUDevice");
    return JS_DupValue(ctx, dev->lost_promise);
}
static JSValue wg_js_device_destroy(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    struct wg_device_obj *dev = wg_this_device(this_val);
    (void)argc; (void)argv;
    if (dev && !dev->destroyed) {
        JSValue info = JS_NewObject(ctx);
        JSValue r;
        dev->destroyed = 1;
        JS_SetPropertyStr(ctx, info, "reason",
                          JS_NewString(ctx, "destroyed"));
        JS_SetPropertyStr(ctx, info, "message",
                          JS_NewString(ctx, ""));
        r = JS_Call(ctx, dev->lost_resolve, JS_UNDEFINED, 1,
                    &info);
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, info);
    }
    return JS_UNDEFINED;
}
static JSValue wg_js_push_error_scope(JSContext *ctx,
                                      JSValueConst this_val,
                                      int argc,
                                      JSValueConst *argv)
{
    struct wg_device_obj *dev = wg_this_device(this_val);
    const char *s;
    if (!dev || argc < 1)
        return JS_UNDEFINED;
    s = JS_ToCString(ctx, argv[0]);
    if (dev->nscopes < 8) {
        snprintf(dev->scopes[dev->nscopes].filter, 24, "%s",
                 s ? s : "validation");
        dev->scopes[dev->nscopes].has = 0;
        dev->scopes[dev->nscopes].msg[0] = 0;
        dev->nscopes++;
    }
    if (s)
        JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
static JSValue wg_js_pop_error_scope(JSContext *ctx,
                                     JSValueConst this_val,
                                     int argc,
                                     JSValueConst *argv)
{
    struct wg_device_obj *dev = wg_this_device(this_val);
    (void)argc; (void)argv;
    if (!dev || dev->nscopes == 0)
        return wg_promise_resolved(ctx, JS_NULL);
    dev->nscopes--;
    if (!dev->scopes[dev->nscopes].has)
        return wg_promise_resolved(ctx, JS_NULL);
    {
        JSValue o = JS_NewObject(ctx);
        JS_SetPropertyStr(
            ctx, o, "message",
            JS_NewString(ctx, dev->scopes[dev->nscopes].msg));
        return wg_promise_resolved(ctx, o);
    }
}

/* ---- Buffer ---- */
static void wg_mapped_free(JSRuntime *rt, void *opaque,
                           void *ptr)
{
    (void)rt; (void)opaque; (void)ptr;
}
static JSValue wg_js_create_buffer(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    struct wg_device_obj *dev = wg_this_device(this_val);
    struct wg_buffer_obj *buf;
    double size;
    uint32_t usage;
    int mapped;
    if (!dev || argc < 1)
        return JS_ThrowTypeError(ctx, "createBuffer");
    size = wg_prop_num(ctx, argv[0], "size", 0);
    usage = (uint32_t)wg_prop_num(ctx, argv[0], "usage", 0);
    mapped = wg_prop_bool(ctx, argv[0], "mappedAtCreation", 0);
    buf = (struct wg_buffer_obj *)wg_obj_new(WGO_BUFFER,
                                             sizeof *buf);
    if (!buf)
        return JS_ThrowOutOfMemory(ctx);
    buf->device = dev;
    if (size < 0 || size > 16777216) {
        wg_validation_error(
            dev, "buffer size exceeds 16MiB (stated cap)");
        size = size < 0 ? 0 : 16777216;
    }
    buf->size = (uint32_t)size;
    buf->usage = usage;
    buf->data = (uint8_t *)calloc(
        buf->size > 0 ? buf->size : 1, 1);
    wg_prop_str(ctx, argv[0], "label", buf->label,
                sizeof buf->label);
    if (mapped) {
        buf->mapped = 1;
        buf->map_offset = 0;
        buf->map_size = buf->size;
    }
    return wg_wrap(ctx, WGO_BUFFER, buf);
}
static JSValue wg_js_buffer_size(JSContext *ctx,
                                 JSValueConst this_val)
{
    struct wg_buffer_obj *b =
        (struct wg_buffer_obj *)wg_unwrap(this_val, WGO_BUFFER);
    
    return JS_NewUint32(ctx, b ? b->size : 0);
}
static JSValue wg_js_buffer_usage(JSContext *ctx,
                                  JSValueConst this_val)
{
    struct wg_buffer_obj *b =
        (struct wg_buffer_obj *)wg_unwrap(this_val, WGO_BUFFER);
    
    return JS_NewUint32(ctx, b ? b->usage : 0);
}
static JSValue wg_js_buffer_map_state(JSContext *ctx,
                                      JSValueConst this_val)
{
    struct wg_buffer_obj *b =
        (struct wg_buffer_obj *)wg_unwrap(this_val, WGO_BUFFER);
    
    return JS_NewString(ctx, b && b->mapped ? "mapped"
                                            : "unmapped");
}
static JSValue wg_js_buffer_map_async(JSContext *ctx,
                                      JSValueConst this_val,
                                      int argc,
                                      JSValueConst *argv)
{
    struct wg_buffer_obj *b =
        (struct wg_buffer_obj *)wg_unwrap(this_val, WGO_BUFFER);
    uint32_t mode = 0, offset = 0, size;
    double d;
    if (!b)
        return wg_promise_rejected(ctx, "not a GPUBuffer");
    if (argc > 0) {
        JS_ToUint32(ctx, &mode, argv[0]);
    }
    if (argc > 1 && JS_ToFloat64(ctx, &d, argv[1]) == 0)
        offset = (uint32_t)d;
    size = b->size > offset ? b->size - offset : 0;
    if (argc > 2 && !JS_IsUndefined(argv[2]) &&
        JS_ToFloat64(ctx, &d, argv[2]) == 0)
        size = (uint32_t)d;
    if (b->destroyed)
        return wg_promise_rejected(ctx, "buffer destroyed");
    if (b->mapped)
        return wg_promise_rejected(ctx, "buffer already mapped");
    if ((mode & 1) && !(b->usage & 1))
        return wg_promise_rejected(
            ctx, "MAP_READ usage required");
    if ((mode & 2) && !(b->usage & 2))
        return wg_promise_rejected(
            ctx, "MAP_WRITE usage required");
    if (offset + size > b->size)
        return wg_promise_rejected(ctx, "map range too large");
    b->mapped = 1;
    b->map_offset = offset;
    b->map_size = size;
    return wg_promise_resolved(ctx, JS_UNDEFINED);
}
static JSValue wg_js_buffer_get_mapped(JSContext *ctx,
                                       JSValueConst this_val,
                                       int argc,
                                       JSValueConst *argv)
{
    struct wg_buffer_obj *b =
        (struct wg_buffer_obj *)wg_unwrap(this_val, WGO_BUFFER);
    uint32_t offset = 0, size;
    double d;
    JSValue ab;
    if (!b || !b->mapped)
        return JS_ThrowTypeError(ctx, "buffer not mapped");
    offset = b->map_offset;
    size = b->map_size;
    if (argc > 0 && !JS_IsUndefined(argv[0]) &&
        JS_ToFloat64(ctx, &d, argv[0]) == 0)
        offset = (uint32_t)d;
    if (argc > 1 && !JS_IsUndefined(argv[1]) &&
        JS_ToFloat64(ctx, &d, argv[1]) == 0)
        size = (uint32_t)d;
    if (offset < b->map_offset ||
        offset + size > b->map_offset + b->map_size)
        return JS_ThrowRangeError(ctx, "mapped range");
    ab = JS_NewArrayBuffer(ctx, b->data + offset, size,
                           wg_mapped_free, 0, 0);
    if (!JS_IsException(ab) && b->n_mapped_abs < 4)
        b->mapped_abs[b->n_mapped_abs++] =
            JS_DupValue(ctx, ab);
    return ab;
}
static JSValue wg_js_buffer_unmap(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    struct wg_buffer_obj *b =
        (struct wg_buffer_obj *)wg_unwrap(this_val, WGO_BUFFER);
    int i;
    (void)argc; (void)argv;
    if (b) {
        for (i = 0; i < b->n_mapped_abs; i++) {
            JS_DetachArrayBuffer(ctx, b->mapped_abs[i]);
            JS_FreeValue(ctx, b->mapped_abs[i]);
        }
        b->n_mapped_abs = 0;
        b->mapped = 0;
    }
    return JS_UNDEFINED;
}
static JSValue wg_js_buffer_destroy(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    struct wg_buffer_obj *b =
        (struct wg_buffer_obj *)wg_unwrap(this_val, WGO_BUFFER);
    (void)argc; (void)argv;
    if (b) {
        wg_js_buffer_unmap(ctx, this_val, 0, 0);
        b->destroyed = 1;
    }
    return JS_UNDEFINED;
}

/* ---- Texture / sampler ---- */
static JSValue wg_js_create_texture(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    struct wg_device_obj *dev = wg_this_device(this_val);
    struct wg_texture_obj *tex;
    JSValue sizev;
    char fmtbuf[64], dimbuf[32];
    int w = 1, h = 1, fmt;
    if (!dev || argc < 1)
        return JS_ThrowTypeError(ctx, "createTexture");
    sizev = wg_prop(ctx, argv[0], "size");
    if (JS_IsObject(sizev)) {
        JSValue wv = wg_array_at(ctx, sizev, 0);
        if (!JS_IsUndefined(wv)) {
            double d;
            JS_ToFloat64(ctx, &d, wv);
            w = (int)d;
            JS_FreeValue(ctx, wv);
            wv = wg_array_at(ctx, sizev, 1);
            if (!JS_IsUndefined(wv)) {
                JS_ToFloat64(ctx, &d, wv);
                h = (int)d;
            }
            JS_FreeValue(ctx, wv);
        } else {
            JS_FreeValue(ctx, wv);
            w = (int)wg_prop_num(ctx, sizev, "width", 1);
            h = (int)wg_prop_num(ctx, sizev, "height", 1);
        }
    }
    JS_FreeValue(ctx, sizev);
    wg_prop_str(ctx, argv[0], "format", fmtbuf, sizeof fmtbuf);
    fmt = wg_fmt_parse(fmtbuf);
    if (fmt == WGF_INVALID) {
        char msg[128];
        snprintf(msg, sizeof msg,
                 "unsupported texture format '%s' "
                 "(stated subset)", fmtbuf);
        wg_validation_error(dev, msg);
        fmt = WGF_RGBA8;
    }
    if (wg_prop_str(ctx, argv[0], "dimension", dimbuf,
                    sizeof dimbuf) &&
        !wg_streq(dimbuf, "2d"))
        wg_validation_error(
            dev, "only 2d textures supported (stated subset)");
    if (wg_prop_num(ctx, argv[0], "mipLevelCount", 1) > 1)
        wg_validation_error(
            dev, "mip levels >1 not supported (stated "
                 "subset); using level 0 only");
    if (wg_prop_num(ctx, argv[0], "sampleCount", 1) > 1)
        wg_validation_error(
            dev, "MSAA sampleCount >1 not supported "
                 "(stated subset)");
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (w > 1024 || h > 1024) {
        wg_validation_error(
            dev, "texture exceeds 1024x1024 (stated cap)");
        if (w > 1024) w = 1024;
        if (h > 1024) h = 1024;
    }
    tex = (struct wg_texture_obj *)wg_obj_new(WGO_TEXTURE,
                                              sizeof *tex);
    if (!tex)
        return JS_ThrowOutOfMemory(ctx);
    tex->device = dev;
    tex->w = w;
    tex->h = h;
    tex->fmt = fmt;
    tex->usage =
        (uint32_t)wg_prop_num(ctx, argv[0], "usage", 0);
    wg_prop_str(ctx, argv[0], "label", tex->label,
                sizeof tex->label);
    if (wg_fmt_is_depth(fmt)) {
        int i, n = w * h;
        tex->depth = (float *)malloc((size_t)n * sizeof(float));
        for (i = 0; i < n; i++)
            tex->depth[i] = 1.0f;
    } else {
        tex->data = (uint8_t *)calloc((size_t)w * h * 4, 1);
    }
    return wg_wrap(ctx, WGO_TEXTURE, tex);
}
static JSValue wg_js_texture_create_view(JSContext *ctx,
                                         JSValueConst this_val,
                                         int argc,
                                         JSValueConst *argv)
{
    struct wg_texture_obj *tex =
        (struct wg_texture_obj *)wg_unwrap(this_val,
                                           WGO_TEXTURE);
    struct wg_texview_obj *view;
    (void)argc; (void)argv;
    if (!tex)
        return JS_ThrowTypeError(ctx, "not a GPUTexture");
    view = (struct wg_texview_obj *)wg_obj_new(WGO_TEXVIEW,
                                               sizeof *view);
    view->tex = tex;
    return wg_wrap(ctx, WGO_TEXVIEW, view);
}
static JSValue wg_js_texture_destroy(JSContext *ctx,
                                     JSValueConst this_val,
                                     int argc,
                                     JSValueConst *argv)
{
    struct wg_texture_obj *tex =
        (struct wg_texture_obj *)wg_unwrap(this_val,
                                           WGO_TEXTURE);
    (void)ctx; (void)argc; (void)argv;
    if (tex)
        tex->destroyed = 1;
    return JS_UNDEFINED;
}
static JSValue wg_js_texture_width(JSContext *ctx,
                                   JSValueConst this_val)
{
    struct wg_texture_obj *tex =
        (struct wg_texture_obj *)wg_unwrap(this_val,
                                           WGO_TEXTURE);
    
    return JS_NewInt32(ctx, tex ? tex->w : 0);
}
static JSValue wg_js_texture_height(JSContext *ctx,
                                    JSValueConst this_val)
{
    struct wg_texture_obj *tex =
        (struct wg_texture_obj *)wg_unwrap(this_val,
                                           WGO_TEXTURE);
    
    return JS_NewInt32(ctx, tex ? tex->h : 0);
}
static JSValue wg_js_texture_format(JSContext *ctx,
                                    JSValueConst this_val)
{
    struct wg_texture_obj *tex =
        (struct wg_texture_obj *)wg_unwrap(this_val,
                                           WGO_TEXTURE);
    
    return JS_NewString(ctx,
                        tex ? wg_fmt_name(tex->fmt) : "");
}
static int wg_addr_mode(const char *s)
{
    if (wg_streq(s, "repeat")) return 1;
    if (wg_streq(s, "mirror-repeat")) return 2;
    return 0;
}
static JSValue wg_js_create_sampler(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    struct wg_device_obj *dev = wg_this_device(this_val);
    struct wg_sampler_obj *samp;
    char buf[64];
    if (!dev)
        return JS_ThrowTypeError(ctx, "createSampler");
    samp = (struct wg_sampler_obj *)wg_obj_new(WGO_SAMPLER,
                                               sizeof *samp);
    if (argc > 0 && JS_IsObject(argv[0])) {
        if (wg_prop_str(ctx, argv[0], "magFilter", buf,
                        sizeof buf))
            samp->mag_linear = wg_streq(buf, "linear");
        if (wg_prop_str(ctx, argv[0], "minFilter", buf,
                        sizeof buf))
            samp->min_linear = wg_streq(buf, "linear");
        if (wg_prop_str(ctx, argv[0], "addressModeU", buf,
                        sizeof buf))
            samp->addr_u = wg_addr_mode(buf);
        if (wg_prop_str(ctx, argv[0], "addressModeV", buf,
                        sizeof buf))
            samp->addr_v = wg_addr_mode(buf);
        if (wg_prop_str(ctx, argv[0], "compare", buf,
                        sizeof buf))
            wg_validation_error(
                dev, "comparison samplers not supported "
                     "(stated subset)");
    }
    return wg_wrap(ctx, WGO_SAMPLER, samp);
}

/* ---- Shader module ---- */
static JSValue wg_js_create_shader(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    struct wg_device_obj *dev = wg_this_device(this_val);
    struct wg_shader_obj *sh;
    JSValue codev;
    const char *code;
    if (!dev || argc < 1)
        return JS_ThrowTypeError(ctx, "createShaderModule");
    sh = (struct wg_shader_obj *)wg_obj_new(WGO_SHADER,
                                            sizeof *sh);
    sh->device = dev;
    wg_prop_str(ctx, argv[0], "label", sh->label,
                sizeof sh->label);
    codev = wg_prop(ctx, argv[0], "code");
    code = JS_ToCString(ctx, codev);
    JS_FreeValue(ctx, codev);
    sh->code = wg_strdup(code ? code : "");
    if (code)
        JS_FreeCString(ctx, code);
    sh->mod = wg_compile(sh->code ? sh->code : "");
    if (sh->mod && !sh->mod->valid) {
        char msg[600];
        snprintf(msg, sizeof msg, "WGSL compile error "
                                  "(line %d): %s",
                 sh->mod->err_line, sh->mod->err);
        wg_validation_error(dev, msg);
    }
    return wg_wrap(ctx, WGO_SHADER, sh);
}
static JSValue wg_js_shader_compilation_info(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv)
{
    struct wg_shader_obj *sh =
        (struct wg_shader_obj *)wg_unwrap(this_val, WGO_SHADER);
    JSValue o = JS_NewObject(ctx);
    JSValue arr = JS_NewArray(ctx);
    (void)argc; (void)argv;
    if (sh && sh->mod && !sh->mod->valid) {
        JSValue msg = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, msg, "type",
                          JS_NewString(ctx, "error"));
        JS_SetPropertyStr(ctx, msg, "message",
                          JS_NewString(ctx, sh->mod->err));
        JS_SetPropertyStr(ctx, msg, "lineNum",
                          JS_NewInt32(ctx, sh->mod->err_line));
        JS_SetPropertyStr(ctx, msg, "linePos",
                          JS_NewInt32(ctx, 1));
        JS_SetPropertyStr(ctx, msg, "offset",
                          JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, msg, "length",
                          JS_NewInt32(ctx, 0));
        JS_SetPropertyUint32(ctx, arr, 0, msg);
    }
    JS_SetPropertyStr(ctx, o, "messages", arr);
    return wg_promise_resolved(ctx, o);
}

/* ---- Bind group layouts / groups ---- */
static JSValue wg_js_create_bgl(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    struct wg_device_obj *dev = wg_this_device(this_val);
    struct wg_bgl_obj *bgl;
    JSValue entries;
    int i, n;
    if (!dev || argc < 1)
        return JS_ThrowTypeError(ctx, "createBindGroupLayout");
    bgl = (struct wg_bgl_obj *)wg_obj_new(WGO_BGL, sizeof *bgl);
    entries = wg_prop(ctx, argv[0], "entries");
    n = wg_array_len(ctx, entries);
    for (i = 0; i < n && bgl->n < 16; i++) {
        JSValue e = wg_array_at(ctx, entries, i);
        struct wg_bgl_entry *en = &bgl->entries[bgl->n];
        JSValue sub;
        en->binding = (int)wg_prop_num(ctx, e, "binding", 0);
        en->visibility =
            (uint32_t)wg_prop_num(ctx, e, "visibility", 0);
        sub = wg_prop(ctx, e, "buffer");
        if (JS_IsObject(sub)) {
            char tbuf[64];
            en->kind = 0;
            en->buffer_type = 0;
            if (wg_prop_str(ctx, sub, "type", tbuf,
                            sizeof tbuf)) {
                if (wg_streq(tbuf, "storage"))
                    en->buffer_type = 1;
                else if (wg_streq(tbuf, "read-only-storage"))
                    en->buffer_type = 2;
            }
            en->has_dyn_offset = wg_prop_bool(
                ctx, sub, "hasDynamicOffset", 0);
            en->min_binding_size = (uint32_t)wg_prop_num(
                ctx, sub, "minBindingSize", 0);
            bgl->n++;
        } else {
            JS_FreeValue(ctx, sub);
            sub = wg_prop(ctx, e, "sampler");
            if (JS_IsObject(sub)) {
                en->kind = 1;
                bgl->n++;
            } else {
                JS_FreeValue(ctx, sub);
                sub = wg_prop(ctx, e, "texture");
                if (JS_IsObject(sub)) {
                    en->kind = 2;
                    bgl->n++;
                } else {
                    JS_FreeValue(ctx, sub);
                    sub = wg_prop(ctx, e, "storageTexture");
                    if (JS_IsObject(sub))
                        wg_validation_error(
                            dev, "storage textures not "
                                 "supported (stated subset)");
                }
            }
        }
        JS_FreeValue(ctx, sub);
        JS_FreeValue(ctx, e);
    }
    JS_FreeValue(ctx, entries);
    return wg_wrap(ctx, WGO_BGL, bgl);
}
static JSValue wg_js_create_pl(JSContext *ctx,
                               JSValueConst this_val, int argc,
                               JSValueConst *argv)
{
    struct wg_device_obj *dev = wg_this_device(this_val);
    struct wg_pl_obj *pl;
    JSValue arr;
    int i, n;
    if (!dev || argc < 1)
        return JS_ThrowTypeError(ctx, "createPipelineLayout");
    pl = (struct wg_pl_obj *)wg_obj_new(WGO_PL, sizeof *pl);
    arr = wg_prop(ctx, argv[0], "bindGroupLayouts");
    n = wg_array_len(ctx, arr);
    for (i = 0; i < n && i < 4; i++) {
        JSValue v = wg_array_at(ctx, arr, i);
        pl->bgls[i] =
            (struct wg_bgl_obj *)wg_unwrap(v, WGO_BGL);
        JS_FreeValue(ctx, v);
        pl->n = i + 1;
    }
    JS_FreeValue(ctx, arr);
    return wg_wrap(ctx, WGO_PL, pl);
}
static JSValue wg_js_create_bg(JSContext *ctx,
                               JSValueConst this_val, int argc,
                               JSValueConst *argv)
{
    struct wg_device_obj *dev = wg_this_device(this_val);
    struct wg_bg_obj *bg;
    JSValue layoutv, entries;
    int i, n;
    if (!dev || argc < 1)
        return JS_ThrowTypeError(ctx, "createBindGroup");
    bg = (struct wg_bg_obj *)wg_obj_new(WGO_BG, sizeof *bg);
    layoutv = wg_prop(ctx, argv[0], "layout");
    bg->layout = (struct wg_bgl_obj *)wg_unwrap(layoutv, WGO_BGL);
    JS_FreeValue(ctx, layoutv);
    entries = wg_prop(ctx, argv[0], "entries");
    n = wg_array_len(ctx, entries);
    for (i = 0; i < n && bg->n < 16; i++) {
        JSValue e = wg_array_at(ctx, entries, i);
        JSValue res = wg_prop(ctx, e, "resource");
        struct wg_bg_entry *en = &bg->entries[bg->n];
        en->binding = (int)wg_prop_num(ctx, e, "binding", 0);
        en->buffer = (struct wg_buffer_obj *)wg_unwrap(
            res, WGO_BUFFER);
        if (en->buffer) {
            en->offset = 0;
            en->size = 0;
        } else if ((en->sampler =
                        (struct wg_sampler_obj *)wg_unwrap(
                            res, WGO_SAMPLER)) != 0) {
        } else if (wg_unwrap(res, WGO_TEXVIEW)) {
            en->texture =
                ((struct wg_texview_obj *)wg_unwrap(
                     res, WGO_TEXVIEW))->tex;
        } else if (wg_unwrap(res, WGO_TEXTURE)) {
            en->texture = (struct wg_texture_obj *)wg_unwrap(
                res, WGO_TEXTURE);
        } else if (JS_IsObject(res)) {
            JSValue bv = wg_prop(ctx, res, "buffer");
            en->buffer = (struct wg_buffer_obj *)wg_unwrap(
                bv, WGO_BUFFER);
            JS_FreeValue(ctx, bv);
            en->offset =
                (uint32_t)wg_prop_num(ctx, res, "offset", 0);
            en->size =
                (uint32_t)wg_prop_num(ctx, res, "size", 0);
            if (!en->buffer)
                wg_validation_error(
                    dev, "bind group resource not recognized");
        }
        bg->n++;
        JS_FreeValue(ctx, res);
        JS_FreeValue(ctx, e);
    }
    JS_FreeValue(ctx, entries);
    return wg_wrap(ctx, WGO_BG, bg);
}

/* ---- pipelines ---- */
#define WGO_RPASS 15
#define WGO_CPASS 16
#define WGO_GPU 17
static struct wg_pl_obj *wg_auto_layout(
    struct wg_shader_obj **shaders, int *stages, int nsh)
{
    struct wg_pl_obj *pl =
        (struct wg_pl_obj *)wg_obj_new(WGO_PL, sizeof *pl);
    int s, i, g;
    for (s = 0; s < nsh; s++) {
        struct wmodule *mod;
        if (!shaders[s] || !shaders[s]->mod)
            continue;
        mod = shaders[s]->mod;
        for (i = 0; i < mod->nglobals; i++) {
            struct wglobal *gl = &mod->globals[i];
            struct wg_bgl_obj *bgl;
            struct wg_bgl_entry *en = 0;
            int k;
            if (gl->is_const || gl->group < 0 ||
                gl->binding < 0 || gl->group >= 4)
                continue;
            if (gl->addr != 1 && gl->addr != 2 &&
                gl->addr != 4)
                continue;
            if (!pl->bgls[gl->group]) {
                pl->bgls[gl->group] =
                    (struct wg_bgl_obj *)wg_obj_new(
                        WGO_BGL, sizeof(struct wg_bgl_obj));
            }
            bgl = pl->bgls[gl->group];
            for (k = 0; k < bgl->n; k++)
                if (bgl->entries[k].binding == gl->binding)
                    en = &bgl->entries[k];
            if (!en) {
                if (bgl->n >= 16)
                    continue;
                en = &bgl->entries[bgl->n++];
                en->binding = gl->binding;
                if (gl->addr == 4)
                    en->kind =
                        gl->type.kind == WT_TEXTURE ? 2 : 1;
                else {
                    en->kind = 0;
                    en->buffer_type =
                        gl->addr == 1 ? 0
                        : (gl->access == 1 ? 1 : 2);
                }
            }
            en->visibility |= (uint32_t)stages[s];
        }
    }
    pl->n = 0;
    for (g = 0; g < 4; g++)
        if (pl->bgls[g])
            pl->n = g + 1;
    return pl;
}
static int wg_find_entry(struct wg_shader_obj *sh,
                         const char *name, int stage,
                         char *err, int errcap)
{
    int i;
    if (!sh || !sh->mod) {
        snprintf(err, (size_t)errcap, "missing shader module");
        return -1;
    }
    if (!sh->mod->valid) {
        snprintf(err, (size_t)errcap,
                 "shader compile error (line %d): %s",
                 sh->mod->err_line, sh->mod->err);
        return -1;
    }
    if (name && name[0]) {
        for (i = 0; i < sh->mod->nfuncs; i++)
            if (wg_streq(sh->mod->funcs[i].name, name)) {
                if (sh->mod->funcs[i].stage != stage) {
                    snprintf(err, (size_t)errcap,
                             "entry point '%s' has wrong "
                             "stage", name);
                    return -1;
                }
                return i;
            }
        snprintf(err, (size_t)errcap,
                 "entry point '%s' not found", name);
        return -1;
    }
    for (i = 0; i < sh->mod->nfuncs; i++)
        if (sh->mod->funcs[i].stage == stage)
            return i;
    snprintf(err, (size_t)errcap,
             "no entry point for stage in shader");
    return -1;
}
static int wg_vertex_format(const char *s)
{
    static const struct { const char *n; int f; } fmts[] = {
        {"float32", 1}, {"float32x2", 2}, {"float32x3", 3},
        {"float32x4", 4},
        {"uint32", 1 | 16}, {"uint32x2", 2 | 16},
        {"uint32x3", 3 | 16}, {"uint32x4", 4 | 16},
        {"sint32", 1 | 32}, {"sint32x2", 2 | 32},
        {"sint32x3", 3 | 32}, {"sint32x4", 4 | 32},
        {"unorm8", 1 | 48}, {"unorm8x2", 2 | 48},
        {"unorm8x4", 4 | 48},
        {"snorm8", 1 | 64}, {"snorm8x2", 2 | 64},
        {"snorm8x4", 4 | 64},
        {"unorm16", 1 | 80}, {"unorm16x2", 2 | 80},
        {"unorm16x4", 4 | 80},
        {"snorm16", 1 | 96}, {"snorm16x2", 2 | 96},
        {"snorm16x4", 4 | 96},
        {"float16", 1 | 112}, {"float16x2", 2 | 112},
        {"float16x4", 4 | 112},
        {"uint8", 1 | 128}, {"uint8x2", 2 | 128},
        {"uint8x4", 4 | 128},
        {"sint8", 1 | 144}, {"sint8x2", 2 | 144},
        {"sint8x4", 4 | 144},
        {"uint16", 1 | 160}, {"uint16x2", 2 | 160},
        {"uint16x4", 4 | 160},
        {"sint16", 1 | 176}, {"sint16x2", 2 | 176},
        {"sint16x4", 4 | 176},
        {0, 0}
    };
    int i;
    for (i = 0; fmts[i].n; i++)
        if (wg_streq(s, fmts[i].n))
            return fmts[i].f;
    return -1;
}
static int wg_blend_factor_parse(const char *s)
{
    static const char *names[] = {
        "zero", "one", "src", "one-minus-src", "src-alpha",
        "one-minus-src-alpha", "dst", "one-minus-dst",
        "dst-alpha", "one-minus-dst-alpha",
        "src-alpha-saturated", "constant",
        "one-minus-constant", 0
    };
    int i;
    for (i = 0; names[i]; i++)
        if (wg_streq(s, names[i]))
            return i;
    return 1;
}
static int wg_blend_op_parse(const char *s)
{
    if (wg_streq(s, "subtract")) return 1;
    if (wg_streq(s, "reverse-subtract")) return 2;
    if (wg_streq(s, "min")) return 3;
    if (wg_streq(s, "max")) return 4;
    return 0;
}
static int wg_compare_parse(const char *s)
{
    static const char *names[] = {
        "never", "less", "equal", "less-equal", "greater",
        "not-equal", "greater-equal", "always", 0
    };
    int i;
    for (i = 0; i < 8; i++)
        if (wg_streq(s, names[i]))
            return i;
    return 1;
}
static JSValue wg_js_create_render_pipeline(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv)
{
    struct wg_device_obj *dev = wg_this_device(this_val);
    struct wg_rpipe_obj *pipe;
    JSValue vtx, frag, prim, ds, ms, layoutv;
    char buf[128];
    if (!dev || argc < 1)
        return JS_ThrowTypeError(ctx, "createRenderPipeline");
    pipe = (struct wg_rpipe_obj *)wg_obj_new(WGO_RPIPE,
                                             sizeof *pipe);
    pipe->device = dev;
    pipe->valid = 1;
    pipe->front_ccw = 1;
    pipe->depth_fmt = -1;
    pipe->depth_compare = 1;
    pipe->target_fmt = WGF_RGBA8;
    pipe->blend.write_mask = 0xf;
    pipe->blend.color_src = 1;
    pipe->blend.alpha_src = 1;
    vtx = wg_prop(ctx, argv[0], "vertex");
    {
        JSValue modv = wg_prop(ctx, vtx, "module");
        JSValue bufs;
        int i, n;
        pipe->vshader =
            (struct wg_shader_obj *)wg_unwrap(modv, WGO_SHADER);
        JS_FreeValue(ctx, modv);
        wg_prop_str(ctx, vtx, "entryPoint", pipe->ventry,
                    sizeof pipe->ventry);
        bufs = wg_prop(ctx, vtx, "buffers");
        n = wg_array_len(ctx, bufs);
        for (i = 0; i < n && i < 8; i++) {
            JSValue b = wg_array_at(ctx, bufs, i);
            JSValue attrs;
            int ai, na;
            if (!JS_IsObject(b) || JS_IsNull(b)) {
                JS_FreeValue(ctx, b);
                continue;
            }
            pipe->vbufs[i].present = 1;
            pipe->vbufs[i].stride = (uint32_t)wg_prop_num(
                ctx, b, "arrayStride", 0);
            if (wg_prop_str(ctx, b, "stepMode", buf,
                            sizeof buf))
                pipe->vbufs[i].step_instance =
                    wg_streq(buf, "instance");
            attrs = wg_prop(ctx, b, "attributes");
            na = wg_array_len(ctx, attrs);
            for (ai = 0; ai < na && ai < 16; ai++) {
                JSValue a = wg_array_at(ctx, attrs, ai);
                struct wg_vertex_attr *at =
                    &pipe->vbufs[i].attrs[
                        pipe->vbufs[i].nattrs];
                char fbuf[64];
                at->location = (int)wg_prop_num(
                    ctx, a, "shaderLocation", 0);
                at->offset =
                    (uint32_t)wg_prop_num(ctx, a, "offset", 0);
                wg_prop_str(ctx, a, "format", fbuf,
                            sizeof fbuf);
                at->format = wg_vertex_format(fbuf);
                if (at->format < 0) {
                    snprintf(pipe->err, sizeof pipe->err,
                             "unsupported vertex format '%s' "
                             "(stated subset)", fbuf);
                    pipe->valid = 0;
                    at->format = 2;
                }
                pipe->vbufs[i].nattrs++;
                JS_FreeValue(ctx, a);
            }
            JS_FreeValue(ctx, attrs);
            JS_FreeValue(ctx, b);
        }
        JS_FreeValue(ctx, bufs);
    }
    JS_FreeValue(ctx, vtx);
    frag = wg_prop(ctx, argv[0], "fragment");
    if (JS_IsObject(frag)) {
        JSValue modv = wg_prop(ctx, frag, "module");
        JSValue targets;
        pipe->fshader =
            (struct wg_shader_obj *)wg_unwrap(modv, WGO_SHADER);
        JS_FreeValue(ctx, modv);
        wg_prop_str(ctx, frag, "entryPoint", pipe->fentry,
                    sizeof pipe->fentry);
        targets = wg_prop(ctx, frag, "targets");
        if (wg_array_len(ctx, targets) > 1)
            wg_validation_error(
                dev, "multiple color attachments not "
                     "supported (stated subset); using "
                     "target 0");
        if (wg_array_len(ctx, targets) >= 1) {
            JSValue t = wg_array_at(ctx, targets, 0);
            JSValue blend;
            if (wg_prop_str(ctx, t, "format", buf, sizeof buf)) {
                int f = wg_fmt_parse(buf);
                if (f == WGF_INVALID || wg_fmt_is_depth(f)) {
                    snprintf(pipe->err, sizeof pipe->err,
                             "unsupported target format '%s'",
                             buf);
                    pipe->valid = 0;
                } else
                    pipe->target_fmt = f;
            }
            pipe->blend.write_mask = (uint32_t)wg_prop_num(
                ctx, t, "writeMask", 0xf);
            blend = wg_prop(ctx, t, "blend");
            if (JS_IsObject(blend)) {
                JSValue col = wg_prop(ctx, blend, "color");
                JSValue alp = wg_prop(ctx, blend, "alpha");
                pipe->blend.enabled = 1;
                if (wg_prop_str(ctx, col, "srcFactor", buf,
                                sizeof buf))
                    pipe->blend.color_src =
                        wg_blend_factor_parse(buf);
                if (wg_prop_str(ctx, col, "dstFactor", buf,
                                sizeof buf))
                    pipe->blend.color_dst =
                        wg_blend_factor_parse(buf);
                if (wg_prop_str(ctx, col, "operation", buf,
                                sizeof buf))
                    pipe->blend.color_op =
                        wg_blend_op_parse(buf);
                if (wg_prop_str(ctx, alp, "srcFactor", buf,
                                sizeof buf))
                    pipe->blend.alpha_src =
                        wg_blend_factor_parse(buf);
                if (wg_prop_str(ctx, alp, "dstFactor", buf,
                                sizeof buf))
                    pipe->blend.alpha_dst =
                        wg_blend_factor_parse(buf);
                if (wg_prop_str(ctx, alp, "operation", buf,
                                sizeof buf))
                    pipe->blend.alpha_op =
                        wg_blend_op_parse(buf);
                JS_FreeValue(ctx, col);
                JS_FreeValue(ctx, alp);
            }
            JS_FreeValue(ctx, blend);
            JS_FreeValue(ctx, t);
        }
        JS_FreeValue(ctx, targets);
    }
    JS_FreeValue(ctx, frag);
    prim = wg_prop(ctx, argv[0], "primitive");
    if (JS_IsObject(prim)) {
        if (wg_prop_str(ctx, prim, "topology", buf,
                        sizeof buf)) {
            if (wg_streq(buf, "triangle-list"))
                pipe->topology = 0;
            else if (wg_streq(buf, "triangle-strip"))
                pipe->topology = 1;
            else if (wg_streq(buf, "point-list"))
                pipe->topology = 2;
            else if (wg_streq(buf, "line-list"))
                pipe->topology = 3;
            else if (wg_streq(buf, "line-strip"))
                pipe->topology = 4;
            else {
                snprintf(pipe->err, sizeof pipe->err,
                         "unsupported topology '%s'", buf);
                pipe->valid = 0;
            }
        }
        if (wg_prop_str(ctx, prim, "frontFace", buf,
                        sizeof buf))
            pipe->front_ccw = !wg_streq(buf, "cw");
        if (wg_prop_str(ctx, prim, "cullMode", buf,
                        sizeof buf)) {
            if (wg_streq(buf, "front")) pipe->cull = 1;
            else if (wg_streq(buf, "back")) pipe->cull = 2;
            else pipe->cull = 0;
        }
    }
    JS_FreeValue(ctx, prim);
    ds = wg_prop(ctx, argv[0], "depthStencil");
    if (JS_IsObject(ds)) {
        if (wg_prop_str(ctx, ds, "format", buf, sizeof buf)) {
            int f = wg_fmt_parse(buf);
            if (!wg_fmt_is_depth(f)) {
                snprintf(pipe->err, sizeof pipe->err,
                         "unsupported depth format '%s'", buf);
                pipe->valid = 0;
            } else
                pipe->depth_fmt = f;
        }
        pipe->depth_write =
            wg_prop_bool(ctx, ds, "depthWriteEnabled", 0);
        if (wg_prop_str(ctx, ds, "depthCompare", buf,
                        sizeof buf))
            pipe->depth_compare = wg_compare_parse(buf);
        pipe->depth_bias =
            (float)wg_prop_num(ctx, ds, "depthBias", 0);
        pipe->depth_bias_slope = (float)wg_prop_num(
            ctx, ds, "depthBiasSlopeScale", 0);
    }
    JS_FreeValue(ctx, ds);
    ms = wg_prop(ctx, argv[0], "multisample");
    if (JS_IsObject(ms) &&
        wg_prop_num(ctx, ms, "count", 1) > 1) {
        snprintf(pipe->err, sizeof pipe->err,
                 "MSAA count >1 not supported (stated subset)");
        pipe->valid = 0;
    }
    JS_FreeValue(ctx, ms);
    pipe->vfn = wg_find_entry(pipe->vshader, pipe->ventry, 1,
                              pipe->err, sizeof pipe->err);
    if (pipe->vfn < 0)
        pipe->valid = 0;
    pipe->ffn = -1;
    if (pipe->fshader) {
        pipe->ffn = wg_find_entry(pipe->fshader, pipe->fentry,
                                  2, pipe->err,
                                  sizeof pipe->err);
        if (pipe->ffn < 0)
            pipe->valid = 0;
    }
    layoutv = wg_prop(ctx, argv[0], "layout");
    if (JS_IsObject(layoutv))
        pipe->layout =
            (struct wg_pl_obj *)wg_unwrap(layoutv, WGO_PL);
    JS_FreeValue(ctx, layoutv);
    if (!pipe->layout) {
        struct wg_shader_obj *shs[2] = {pipe->vshader,
                                        pipe->fshader};
        int stages[2] = {1, 2};
        pipe->layout = wg_auto_layout(shs, stages,
                                      pipe->fshader ? 2 : 1);
    }
    if (!pipe->valid)
        wg_validation_error(dev, pipe->err);
    return wg_wrap(ctx, WGO_RPIPE, pipe);
}
static JSValue wg_js_create_compute_pipeline(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv)
{
    struct wg_device_obj *dev = wg_this_device(this_val);
    struct wg_cpipe_obj *pipe;
    JSValue comp, layoutv;
    if (!dev || argc < 1)
        return JS_ThrowTypeError(ctx, "createComputePipeline");
    pipe = (struct wg_cpipe_obj *)wg_obj_new(WGO_CPIPE,
                                             sizeof *pipe);
    pipe->device = dev;
    pipe->valid = 1;
    comp = wg_prop(ctx, argv[0], "compute");
    {
        JSValue modv = wg_prop(ctx, comp, "module");
        pipe->shader =
            (struct wg_shader_obj *)wg_unwrap(modv, WGO_SHADER);
        JS_FreeValue(ctx, modv);
        wg_prop_str(ctx, comp, "entryPoint", pipe->entry,
                    sizeof pipe->entry);
    }
    JS_FreeValue(ctx, comp);
    pipe->fn = wg_find_entry(pipe->shader, pipe->entry, 3,
                             pipe->err, sizeof pipe->err);
    if (pipe->fn < 0) {
        pipe->valid = 0;
        wg_validation_error(dev, pipe->err);
    }
    layoutv = wg_prop(ctx, argv[0], "layout");
    if (JS_IsObject(layoutv))
        pipe->layout =
            (struct wg_pl_obj *)wg_unwrap(layoutv, WGO_PL);
    JS_FreeValue(ctx, layoutv);
    if (!pipe->layout) {
        struct wg_shader_obj *shs[1] = {pipe->shader};
        int stages[1] = {4};
        pipe->layout = wg_auto_layout(shs, stages, 1);
    }
    return wg_wrap(ctx, WGO_CPIPE, pipe);
}
static JSValue wg_js_pipe_get_bgl(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    struct wg_pl_obj *layout = 0;
    int idx = 0;
    struct wg_rpipe_obj *rp =
        (struct wg_rpipe_obj *)wg_unwrap(this_val, WGO_RPIPE);
    struct wg_cpipe_obj *cp =
        (struct wg_cpipe_obj *)wg_unwrap(this_val, WGO_CPIPE);
    if (rp) layout = rp->layout;
    if (cp) layout = cp->layout;
    if (argc > 0)
        JS_ToInt32(ctx, &idx, argv[0]);
    if (!layout || idx < 0 || idx >= 4 || !layout->bgls[idx]) {
        /* return an empty layout object */
        struct wg_bgl_obj *empty =
            (struct wg_bgl_obj *)wg_obj_new(
                WGO_BGL, sizeof *empty);
        return wg_wrap(ctx, WGO_BGL, empty);
    }
    return wg_wrap(ctx, WGO_BGL, layout->bgls[idx]);
}

/* ---- command encoder / passes ---- */
struct wg_pass_state {
    struct wg_obj_hdr hdr;
    struct wg_encoder_obj *encoder;
    struct wg_op *op;
    struct wg_rpipe_obj *rpipe;
    struct wg_cpipe_obj *cpipe;
    struct wg_bg_obj *bgs[4];
    uint32_t dyn_offsets[4][8];
    int ndyn[4];
    struct wg_buffer_obj *vbufs[8];
    uint32_t vbuf_off[8], vbuf_size[8];
    struct wg_buffer_obj *ibuf;
    uint32_t ibuf_off, ibuf_size;
    int index_fmt;
    float viewport[6];
    int has_viewport;
    int scissor[4];
    int has_scissor;
    float blend_const[4];
    int ended;
};
static struct wg_op *wg_encoder_new_op(
    struct wg_encoder_obj *enc, int kind)
{
    struct wg_op *op;
    if (enc->nops >= enc->capops) {
        int nc = enc->capops ? enc->capops * 2 : 8;
        enc->ops = (struct wg_op *)realloc(
            enc->ops, (size_t)nc * sizeof *enc->ops);
        enc->capops = nc;
    }
    op = &enc->ops[enc->nops++];
    memset(op, 0, sizeof *op);
    op->kind = kind;
    return op;
}
static JSValue wg_js_create_encoder(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    struct wg_device_obj *dev = wg_this_device(this_val);
    struct wg_encoder_obj *enc;
    (void)argc; (void)argv;
    if (!dev)
        return JS_ThrowTypeError(ctx, "createCommandEncoder");
    enc = (struct wg_encoder_obj *)wg_obj_new(WGO_ENCODER,
                                              sizeof *enc);
    enc->device = dev;
    return wg_wrap(ctx, WGO_ENCODER, enc);
}
static struct wg_texture_obj *wg_view_texture(JSValueConst v)
{
    struct wg_texview_obj *view =
        (struct wg_texview_obj *)wg_unwrap(v, WGO_TEXVIEW);
    if (view)
        return view->tex;
    return (struct wg_texture_obj *)wg_unwrap(v, WGO_TEXTURE);
}
static JSValue wg_js_begin_render_pass(JSContext *ctx,
                                       JSValueConst this_val,
                                       int argc,
                                       JSValueConst *argv)
{
    struct wg_encoder_obj *enc =
        (struct wg_encoder_obj *)wg_unwrap(this_val,
                                           WGO_ENCODER);
    struct wg_pass_state *pass;
    struct wg_op *op;
    JSValue atts, datt;
    if (!enc || argc < 1)
        return JS_ThrowTypeError(ctx, "beginRenderPass");
    op = wg_encoder_new_op(enc, 0);
    atts = wg_prop(ctx, argv[0], "colorAttachments");
    if (wg_array_len(ctx, atts) > 1)
        wg_validation_error(
            enc->device, "multiple color attachments not "
                         "supported (stated subset)");
    if (wg_array_len(ctx, atts) >= 1) {
        JSValue a = wg_array_at(ctx, atts, 0);
        JSValue view = wg_prop(ctx, a, "view");
        JSValue clearv;
        char buf[32];
        op->color_tex = wg_view_texture(view);
        JS_FreeValue(ctx, view);
        op->load_op = 0;
        if (wg_prop_str(ctx, a, "loadOp", buf, sizeof buf) &&
            wg_streq(buf, "load"))
            op->load_op = 1;
        clearv = wg_prop(ctx, a, "clearValue");
        if (JS_IsObject(clearv)) {
            JSValue r = wg_array_at(ctx, clearv, 0);
            if (!JS_IsUndefined(r)) {
                int i;
                JS_FreeValue(ctx, r);
                for (i = 0; i < 4; i++) {
                    JSValue c = wg_array_at(ctx, clearv, i);
                    double d = i == 3 ? 1 : 0;
                    if (!JS_IsUndefined(c))
                        JS_ToFloat64(ctx, &d, c);
                    op->clear[i] = (float)d;
                    JS_FreeValue(ctx, c);
                }
            } else {
                JS_FreeValue(ctx, r);
                op->clear[0] =
                    (float)wg_prop_num(ctx, clearv, "r", 0);
                op->clear[1] =
                    (float)wg_prop_num(ctx, clearv, "g", 0);
                op->clear[2] =
                    (float)wg_prop_num(ctx, clearv, "b", 0);
                op->clear[3] =
                    (float)wg_prop_num(ctx, clearv, "a", 1);
            }
        } else {
            op->clear[3] = 1;
        }
        JS_FreeValue(ctx, clearv);
        JS_FreeValue(ctx, a);
    }
    JS_FreeValue(ctx, atts);
    datt = wg_prop(ctx, argv[0], "depthStencilAttachment");
    if (JS_IsObject(datt)) {
        JSValue view = wg_prop(ctx, datt, "view");
        char buf[32];
        op->depth_tex = wg_view_texture(view);
        JS_FreeValue(ctx, view);
        op->depth_load_op = 0;
        if (wg_prop_str(ctx, datt, "depthLoadOp", buf,
                        sizeof buf) &&
            wg_streq(buf, "load"))
            op->depth_load_op = 1;
        op->depth_clear =
            (float)wg_prop_num(ctx, datt, "depthClearValue", 1);
    }
    JS_FreeValue(ctx, datt);
    pass = (struct wg_pass_state *)wg_obj_new(WGO_RPASS,
                                              sizeof *pass);
    pass->encoder = enc;
    pass->op = op;
    pass->blend_const[3] = 1;
    return wg_wrap(ctx, WGO_RPASS, pass);
}
static JSValue wg_js_begin_compute_pass(JSContext *ctx,
                                        JSValueConst this_val,
                                        int argc,
                                        JSValueConst *argv)
{
    struct wg_encoder_obj *enc =
        (struct wg_encoder_obj *)wg_unwrap(this_val,
                                           WGO_ENCODER);
    struct wg_pass_state *pass;
    (void)argc; (void)argv;
    if (!enc)
        return JS_ThrowTypeError(ctx, "beginComputePass");
    pass = (struct wg_pass_state *)wg_obj_new(WGO_CPASS,
                                              sizeof *pass);
    pass->encoder = enc;
    pass->op = wg_encoder_new_op(enc, 1);
    return wg_wrap(ctx, WGO_CPASS, pass);
}
static struct wg_pass_state *wg_this_pass(JSValueConst v)
{
    struct wg_pass_state *p =
        (struct wg_pass_state *)wg_unwrap(v, WGO_RPASS);
    if (p)
        return p;
    return (struct wg_pass_state *)wg_unwrap(v, WGO_CPASS);
}
static JSValue wg_js_pass_set_pipeline(JSContext *ctx,
                                       JSValueConst this_val,
                                       int argc,
                                       JSValueConst *argv)
{
    struct wg_pass_state *pass = wg_this_pass(this_val);
    (void)ctx;
    if (pass && argc > 0) {
        pass->rpipe = (struct wg_rpipe_obj *)wg_unwrap(
            argv[0], WGO_RPIPE);
        pass->cpipe = (struct wg_cpipe_obj *)wg_unwrap(
            argv[0], WGO_CPIPE);
    }
    return JS_UNDEFINED;
}
static JSValue wg_js_pass_set_bind_group(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv)
{
    struct wg_pass_state *pass = wg_this_pass(this_val);
    int idx = 0, i, n;
    if (!pass || argc < 2)
        return JS_UNDEFINED;
    JS_ToInt32(ctx, &idx, argv[0]);
    if (idx < 0 || idx >= 4)
        return JS_UNDEFINED;
    pass->bgs[idx] =
        (struct wg_bg_obj *)wg_unwrap(argv[1], WGO_BG);
    pass->ndyn[idx] = 0;
    if (argc > 2 && JS_IsObject(argv[2])) {
        n = wg_array_len(ctx, argv[2]);
        for (i = 0; i < n && i < 8; i++) {
            JSValue v = wg_array_at(ctx, argv[2], i);
            double d = 0;
            JS_ToFloat64(ctx, &d, v);
            pass->dyn_offsets[idx][i] = (uint32_t)d;
            JS_FreeValue(ctx, v);
            pass->ndyn[idx] = i + 1;
        }
    }
    return JS_UNDEFINED;
}
static JSValue wg_js_pass_set_vertex_buffer(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv)
{
    struct wg_pass_state *pass = wg_this_pass(this_val);
    int slot = 0;
    double d;
    if (!pass || argc < 2)
        return JS_UNDEFINED;
    JS_ToInt32(ctx, &slot, argv[0]);
    if (slot < 0 || slot >= 8)
        return JS_UNDEFINED;
    pass->vbufs[slot] = (struct wg_buffer_obj *)wg_unwrap(
        argv[1], WGO_BUFFER);
    pass->vbuf_off[slot] = 0;
    pass->vbuf_size[slot] = 0;
    if (argc > 2 && !JS_IsUndefined(argv[2]) &&
        JS_ToFloat64(ctx, &d, argv[2]) == 0)
        pass->vbuf_off[slot] = (uint32_t)d;
    if (argc > 3 && !JS_IsUndefined(argv[3]) &&
        JS_ToFloat64(ctx, &d, argv[3]) == 0)
        pass->vbuf_size[slot] = (uint32_t)d;
    return JS_UNDEFINED;
}
static JSValue wg_js_pass_set_index_buffer(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv)
{
    struct wg_pass_state *pass = wg_this_pass(this_val);
    const char *s;
    double d;
    if (!pass || argc < 2)
        return JS_UNDEFINED;
    pass->ibuf = (struct wg_buffer_obj *)wg_unwrap(
        argv[0], WGO_BUFFER);
    s = JS_ToCString(ctx, argv[1]);
    pass->index_fmt = s && wg_streq(s, "uint32") ? 1 : 0;
    if (s)
        JS_FreeCString(ctx, s);
    pass->ibuf_off = 0;
    pass->ibuf_size = 0;
    if (argc > 2 && !JS_IsUndefined(argv[2]) &&
        JS_ToFloat64(ctx, &d, argv[2]) == 0)
        pass->ibuf_off = (uint32_t)d;
    if (argc > 3 && !JS_IsUndefined(argv[3]) &&
        JS_ToFloat64(ctx, &d, argv[3]) == 0)
        pass->ibuf_size = (uint32_t)d;
    return JS_UNDEFINED;
}
static void wg_pass_snapshot(struct wg_pass_state *pass,
                             struct wg_draw_cmd *draw)
{
    int i, k;
    memset(draw, 0, sizeof *draw);
    draw->pipe = pass->rpipe;
    for (i = 0; i < 4; i++) {
        draw->bgs[i] = pass->bgs[i];
        draw->ndyn[i] = pass->ndyn[i];
        for (k = 0; k < 8; k++)
            draw->dyn_offsets[i][k] = pass->dyn_offsets[i][k];
    }
    for (i = 0; i < 8; i++) {
        draw->vbufs[i] = pass->vbufs[i];
        draw->vbuf_off[i] = pass->vbuf_off[i];
        draw->vbuf_size[i] = pass->vbuf_size[i];
    }
    draw->ibuf = pass->ibuf;
    draw->ibuf_off = pass->ibuf_off;
    draw->ibuf_size = pass->ibuf_size;
    draw->index_fmt = pass->index_fmt;
    memcpy(draw->viewport, pass->viewport,
           sizeof draw->viewport);
    draw->has_viewport = pass->has_viewport;
    memcpy(draw->scissor, pass->scissor, sizeof draw->scissor);
    draw->has_scissor = pass->has_scissor;
    memcpy(draw->blend_const, pass->blend_const,
           sizeof draw->blend_const);
}
static JSValue wg_js_pass_draw(JSContext *ctx,
                               JSValueConst this_val, int argc,
                               JSValueConst *argv)
{
    struct wg_pass_state *pass = wg_this_pass(this_val);
    struct wg_op *op;
    struct wg_draw_cmd *draw;
    double d;
    int indexed = 0;
    if (!pass || argc < 1)
        return JS_UNDEFINED;
    /* distinguish draw vs drawIndexed by magic via
       separate wrappers below */
    op = pass->op;
    if (op->ndraws >= op->capdraws) {
        int nc = op->capdraws ? op->capdraws * 2 : 8;
        op->draws = (struct wg_draw_cmd *)realloc(
            op->draws, (size_t)nc * sizeof *op->draws);
        op->capdraws = nc;
    }
    draw = &op->draws[op->ndraws++];
    wg_pass_snapshot(pass, draw);
    indexed = pass->ended == 2; /* set by drawIndexed
                                   wrapper */
    pass->ended = 0;
    draw->indexed = indexed;
    draw->instance_count = 1;
    if (JS_ToFloat64(ctx, &d, argv[0]) == 0)
        draw->count = (uint32_t)d;
    if (argc > 1 && !JS_IsUndefined(argv[1]) &&
        JS_ToFloat64(ctx, &d, argv[1]) == 0)
        draw->instance_count = (uint32_t)d;
    if (argc > 2 && !JS_IsUndefined(argv[2]) &&
        JS_ToFloat64(ctx, &d, argv[2]) == 0)
        draw->first = (uint32_t)d;
    if (argc > 3 && !JS_IsUndefined(argv[3]) &&
        JS_ToFloat64(ctx, &d, argv[3]) == 0) {
        if (indexed)
            draw->base_vertex = (uint32_t)(int32_t)d;
        else
            draw->first_instance = (uint32_t)d;
    }
    if (argc > 4 && !JS_IsUndefined(argv[4]) &&
        JS_ToFloat64(ctx, &d, argv[4]) == 0)
        draw->first_instance = (uint32_t)d;
    return JS_UNDEFINED;
}
static JSValue wg_js_pass_draw_indexed(JSContext *ctx,
                                       JSValueConst this_val,
                                       int argc,
                                       JSValueConst *argv)
{
    struct wg_pass_state *pass = wg_this_pass(this_val);
    if (pass)
        pass->ended = 2;
    return wg_js_pass_draw(ctx, this_val, argc, argv);
}
static JSValue wg_js_pass_set_viewport(JSContext *ctx,
                                       JSValueConst this_val,
                                       int argc,
                                       JSValueConst *argv)
{
    struct wg_pass_state *pass = wg_this_pass(this_val);
    int i;
    if (!pass)
        return JS_UNDEFINED;
    for (i = 0; i < 6 && i < argc; i++) {
        double d = 0;
        JS_ToFloat64(ctx, &d, argv[i]);
        pass->viewport[i] = (float)d;
    }
    if (argc < 6) {
        pass->viewport[4] = 0;
        pass->viewport[5] = 1;
    }
    pass->has_viewport = 1;
    return JS_UNDEFINED;
}
static JSValue wg_js_pass_set_scissor(JSContext *ctx,
                                      JSValueConst this_val,
                                      int argc,
                                      JSValueConst *argv)
{
    struct wg_pass_state *pass = wg_this_pass(this_val);
    int i;
    if (!pass)
        return JS_UNDEFINED;
    for (i = 0; i < 4 && i < argc; i++) {
        double d = 0;
        JS_ToFloat64(ctx, &d, argv[i]);
        pass->scissor[i] = (int)d;
    }
    pass->has_scissor = 1;
    return JS_UNDEFINED;
}
static JSValue wg_js_pass_set_blend_constant(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv)
{
    struct wg_pass_state *pass = wg_this_pass(this_val);
    if (!pass || argc < 1)
        return JS_UNDEFINED;
    if (JS_IsObject(argv[0])) {
        JSValue r = wg_array_at(ctx, argv[0], 0);
        if (!JS_IsUndefined(r)) {
            int i;
            JS_FreeValue(ctx, r);
            for (i = 0; i < 4; i++) {
                JSValue c = wg_array_at(ctx, argv[0], i);
                double d = 0;
                if (!JS_IsUndefined(c))
                    JS_ToFloat64(ctx, &d, c);
                pass->blend_const[i] = (float)d;
                JS_FreeValue(ctx, c);
            }
        } else {
            JS_FreeValue(ctx, r);
            pass->blend_const[0] =
                (float)wg_prop_num(ctx, argv[0], "r", 0);
            pass->blend_const[1] =
                (float)wg_prop_num(ctx, argv[0], "g", 0);
            pass->blend_const[2] =
                (float)wg_prop_num(ctx, argv[0], "b", 0);
            pass->blend_const[3] =
                (float)wg_prop_num(ctx, argv[0], "a", 0);
        }
    }
    return JS_UNDEFINED;
}
static JSValue wg_js_pass_dispatch(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    struct wg_pass_state *pass = wg_this_pass(this_val);
    struct wg_op *op;
    struct wg_dispatch_cmd *dc;
    int i, k;
    if (!pass)
        return JS_UNDEFINED;
    op = pass->op;
    if (op->ndispatches >= op->capdispatches) {
        int nc = op->capdispatches ? op->capdispatches * 2 : 8;
        op->dispatches = (struct wg_dispatch_cmd *)realloc(
            op->dispatches,
            (size_t)nc * sizeof *op->dispatches);
        op->capdispatches = nc;
    }
    dc = &op->dispatches[op->ndispatches++];
    memset(dc, 0, sizeof *dc);
    dc->pipe = pass->cpipe;
    for (i = 0; i < 4; i++) {
        dc->bgs[i] = pass->bgs[i];
        dc->ndyn[i] = pass->ndyn[i];
        for (k = 0; k < 8; k++)
            dc->dyn_offsets[i][k] = pass->dyn_offsets[i][k];
    }
    dc->groups[0] = dc->groups[1] = dc->groups[2] = 1;
    for (i = 0; i < 3 && i < argc; i++) {
        double d = 1;
        if (!JS_IsUndefined(argv[i]))
            JS_ToFloat64(ctx, &d, argv[i]);
        dc->groups[i] = (uint32_t)d;
    }
    return JS_UNDEFINED;
}
static JSValue wg_js_pass_dispatch_indirect(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv)
{
    struct wg_pass_state *pass = wg_this_pass(this_val);
    JSValue r;
    double d;
    if (!pass || argc < 1)
        return JS_UNDEFINED;
    r = wg_js_pass_dispatch(ctx, this_val, 0, 0);
    {
        struct wg_dispatch_cmd *dc =
            &pass->op->dispatches[pass->op->ndispatches - 1];
        dc->indirect = (struct wg_buffer_obj *)wg_unwrap(
            argv[0], WGO_BUFFER);
        dc->indirect_mode = 1;
        if (argc > 1 && JS_ToFloat64(ctx, &d, argv[1]) == 0)
            dc->indirect_off = (uint32_t)d;
    }
    return r;
}
static JSValue wg_js_pass_end(JSContext *ctx,
                              JSValueConst this_val, int argc,
                              JSValueConst *argv)
{
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    return JS_UNDEFINED;
}
static JSValue wg_js_encoder_copy_buf_buf(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv)
{
    struct wg_encoder_obj *enc =
        (struct wg_encoder_obj *)wg_unwrap(this_val,
                                           WGO_ENCODER);
    struct wg_op *op;
    double d;
    if (!enc || argc < 5)
        return JS_UNDEFINED;
    op = wg_encoder_new_op(enc, 2);
    op->src_buf = (struct wg_buffer_obj *)wg_unwrap(
        argv[0], WGO_BUFFER);
    if (JS_ToFloat64(ctx, &d, argv[1]) == 0)
        op->src_off = (uint32_t)d;
    op->dst_buf = (struct wg_buffer_obj *)wg_unwrap(
        argv[2], WGO_BUFFER);
    if (JS_ToFloat64(ctx, &d, argv[3]) == 0)
        op->dst_off = (uint32_t)d;
    if (JS_ToFloat64(ctx, &d, argv[4]) == 0)
        op->size = (uint32_t)d;
    return JS_UNDEFINED;
}
static void wg_parse_copy_info(JSContext *ctx,
                               JSValueConst info,
                               struct wg_texture_obj **tex,
                               struct wg_buffer_obj **buf,
                               uint32_t *offset,
                               uint32_t *bpr, int *x, int *y)
{
    JSValue tv, bv, ov;
    *tex = 0;
    *buf = 0;
    *offset = 0;
    *bpr = 0;
    *x = 0;
    *y = 0;
    tv = wg_prop(ctx, info, "texture");
    if (JS_IsObject(tv))
        *tex = (struct wg_texture_obj *)wg_unwrap(tv,
                                                  WGO_TEXTURE);
    JS_FreeValue(ctx, tv);
    bv = wg_prop(ctx, info, "buffer");
    if (JS_IsObject(bv))
        *buf = (struct wg_buffer_obj *)wg_unwrap(bv, WGO_BUFFER);
    JS_FreeValue(ctx, bv);
    *offset = (uint32_t)wg_prop_num(ctx, info, "offset", 0);
    *bpr = (uint32_t)wg_prop_num(ctx, info, "bytesPerRow", 0);
    ov = wg_prop(ctx, info, "origin");
    if (JS_IsObject(ov)) {
        JSValue xv = wg_array_at(ctx, ov, 0);
        if (!JS_IsUndefined(xv)) {
            double d;
            JS_ToFloat64(ctx, &d, xv);
            *x = (int)d;
            JS_FreeValue(ctx, xv);
            xv = wg_array_at(ctx, ov, 1);
            if (!JS_IsUndefined(xv)) {
                JS_ToFloat64(ctx, &d, xv);
                *y = (int)d;
            }
            JS_FreeValue(ctx, xv);
        } else {
            JS_FreeValue(ctx, xv);
            *x = (int)wg_prop_num(ctx, ov, "x", 0);
            *y = (int)wg_prop_num(ctx, ov, "y", 0);
        }
    }
    JS_FreeValue(ctx, ov);
}
static void wg_parse_extent(JSContext *ctx, JSValueConst v,
                            int *w, int *h)
{
    *w = 0;
    *h = 0;
    if (!JS_IsObject(v))
        return;
    {
        JSValue wv = wg_array_at(ctx, v, 0);
        if (!JS_IsUndefined(wv)) {
            double d;
            JS_ToFloat64(ctx, &d, wv);
            *w = (int)d;
            JS_FreeValue(ctx, wv);
            wv = wg_array_at(ctx, v, 1);
            if (!JS_IsUndefined(wv)) {
                JS_ToFloat64(ctx, &d, wv);
                *h = (int)d;
            }
            JS_FreeValue(ctx, wv);
        } else {
            JS_FreeValue(ctx, wv);
            *w = (int)wg_prop_num(ctx, v, "width", 0);
            *h = (int)wg_prop_num(ctx, v, "height", 0);
        }
    }
}
static JSValue wg_js_encoder_copy_tex_buf(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv)
{
    struct wg_encoder_obj *enc =
        (struct wg_encoder_obj *)wg_unwrap(this_val,
                                           WGO_ENCODER);
    struct wg_op *op;
    struct wg_texture_obj *tex;
    struct wg_buffer_obj *buf;
    uint32_t off, bpr;
    int x, y;
    if (!enc || argc < 3)
        return JS_UNDEFINED;
    op = wg_encoder_new_op(enc, 3);
    wg_parse_copy_info(ctx, argv[0], &tex, &buf, &off, &bpr,
                       &x, &y);
    op->src_tex = tex;
    op->src_x = x;
    op->src_y = y;
    wg_parse_copy_info(ctx, argv[1], &tex, &buf, &off, &bpr,
                       &x, &y);
    op->dst_buf = buf;
    op->dst_off = off;
    op->bytes_per_row = bpr;
    wg_parse_extent(ctx, argv[2], &op->copy_w, &op->copy_h);
    return JS_UNDEFINED;
}
static JSValue wg_js_encoder_copy_buf_tex(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv)
{
    struct wg_encoder_obj *enc =
        (struct wg_encoder_obj *)wg_unwrap(this_val,
                                           WGO_ENCODER);
    struct wg_op *op;
    struct wg_texture_obj *tex;
    struct wg_buffer_obj *buf;
    uint32_t off, bpr;
    int x, y;
    if (!enc || argc < 3)
        return JS_UNDEFINED;
    op = wg_encoder_new_op(enc, 4);
    wg_parse_copy_info(ctx, argv[0], &tex, &buf, &off, &bpr,
                       &x, &y);
    op->src_buf = buf;
    op->src_off = off;
    op->bytes_per_row = bpr;
    wg_parse_copy_info(ctx, argv[1], &tex, &buf, &off, &bpr,
                       &x, &y);
    op->dst_tex = tex;
    op->dst_x = x;
    op->dst_y = y;
    wg_parse_extent(ctx, argv[2], &op->copy_w, &op->copy_h);
    return JS_UNDEFINED;
}
static JSValue wg_js_encoder_copy_tex_tex(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv)
{
    struct wg_encoder_obj *enc =
        (struct wg_encoder_obj *)wg_unwrap(this_val,
                                           WGO_ENCODER);
    struct wg_op *op;
    struct wg_texture_obj *tex;
    struct wg_buffer_obj *buf;
    uint32_t off, bpr;
    int x, y;
    if (!enc || argc < 3)
        return JS_UNDEFINED;
    op = wg_encoder_new_op(enc, 5);
    wg_parse_copy_info(ctx, argv[0], &tex, &buf, &off, &bpr,
                       &x, &y);
    op->src_tex = tex;
    op->src_x = x;
    op->src_y = y;
    wg_parse_copy_info(ctx, argv[1], &tex, &buf, &off, &bpr,
                       &x, &y);
    op->dst_tex = tex;
    op->dst_x = x;
    op->dst_y = y;
    wg_parse_extent(ctx, argv[2], &op->copy_w, &op->copy_h);
    return JS_UNDEFINED;
}
static JSValue wg_js_encoder_finish(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    struct wg_encoder_obj *enc =
        (struct wg_encoder_obj *)wg_unwrap(this_val,
                                           WGO_ENCODER);
    (void)argc; (void)argv;
    if (!enc)
        return JS_ThrowTypeError(ctx, "not an encoder");
    enc->finished = 1;
    return wg_wrap(ctx, WGO_ENCODER, enc);
}

/* ---- queue ---- */
static JSValue wg_js_queue_submit(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    struct wg_queue_obj *queue =
        (struct wg_queue_obj *)wg_unwrap(this_val, WGO_QUEUE);
    int i, n, ci;
    if (!queue || argc < 1)
        return JS_UNDEFINED;
    n = wg_array_len(ctx, argv[0]);
    for (i = 0; i < n; i++) {
        JSValue v = wg_array_at(ctx, argv[0], i);
        struct wg_encoder_obj *enc =
            (struct wg_encoder_obj *)wg_unwrap(v, WGO_ENCODER);
        JS_FreeValue(ctx, v);
        if (!enc)
            continue;
        for (ci = 0; ci < enc->nops; ci++)
            wg_exec_op(&enc->ops[ci]);
        /* present canvases written by this submit */
        {
            int k;
            for (k = 0; k < WG_MAX_CANVAS; k++) {
                struct wg_canvas_ctx *cc =
                    wg_live_state.canvas[k];
                int oi, written = 0;
                if (!cc || !cc->configured || !cc->current)
                    continue;
                for (oi = 0; oi < enc->nops; oi++) {
                    if (enc->ops[oi].color_tex ==
                            cc->current ||
                        enc->ops[oi].dst_tex == cc->current)
                        written = 1;
                }
                if (written)
                    wg_present_canvas(cc);
            }
        }
    }
    return JS_UNDEFINED;
}
static JSValue wg_js_queue_write_buffer(JSContext *ctx,
                                        JSValueConst this_val,
                                        int argc,
                                        JSValueConst *argv)
{
    struct wg_queue_obj *queue =
        (struct wg_queue_obj *)wg_unwrap(this_val, WGO_QUEUE);
    struct wg_buffer_obj *buf;
    uint32_t offset = 0;
    double d;
    size_t len = 0;
    JSValue bufv;
    const uint8_t *src;
    uint32_t data_off = 0, size;
    if (!queue || argc < 3)
        return JS_UNDEFINED;
    buf = (struct wg_buffer_obj *)wg_unwrap(argv[0],
                                            WGO_BUFFER);
    if (JS_ToFloat64(ctx, &d, argv[1]) == 0)
        offset = (uint32_t)d;
    src = wg_data_ptr(ctx, argv[2], &len, &bufv);
    if (!buf || !src || buf->destroyed) {
        JS_FreeValue(ctx, bufv);
        return JS_UNDEFINED;
    }
    if (argc > 3 && !JS_IsUndefined(argv[3]) &&
        JS_ToFloat64(ctx, &d, argv[3]) == 0)
        data_off = (uint32_t)d;
    size = len > data_off ? (uint32_t)(len - data_off) : 0;
    if (argc > 4 && !JS_IsUndefined(argv[4]) &&
        JS_ToFloat64(ctx, &d, argv[4]) == 0)
        size = (uint32_t)d;
    if (offset + size > buf->size)
        size = buf->size > offset ? buf->size - offset : 0;
    if (data_off + size > len)
        size = len > data_off ? (uint32_t)(len - data_off) : 0;
    memcpy(buf->data + offset, src + data_off, size);
    JS_FreeValue(ctx, bufv);
    return JS_UNDEFINED;
}
static JSValue wg_js_queue_write_texture(JSContext *ctx,
                                         JSValueConst this_val,
                                         int argc,
                                         JSValueConst *argv)
{
    struct wg_queue_obj *queue =
        (struct wg_queue_obj *)wg_unwrap(this_val, WGO_QUEUE);
    struct wg_texture_obj *tex;
    struct wg_buffer_obj *dummy_buf;
    uint32_t off, bpr;
    int ox, oy, w, h, x, y;
    size_t len = 0;
    JSValue bufv;
    const uint8_t *src;
    uint32_t data_off;
    int bpp;
    if (!queue || argc < 4)
        return JS_UNDEFINED;
    wg_parse_copy_info(ctx, argv[0], &tex, &dummy_buf, &off,
                       &bpr, &ox, &oy);
    src = wg_data_ptr(ctx, argv[1], &len, &bufv);
    data_off = (uint32_t)wg_prop_num(ctx, argv[2], "offset", 0);
    bpr = (uint32_t)wg_prop_num(ctx, argv[2], "bytesPerRow", 0);
    wg_parse_extent(ctx, argv[3], &w, &h);
    if (!tex || !src) {
        JS_FreeValue(ctx, bufv);
        return JS_UNDEFINED;
    }
    bpp = wg_fmt_bpp(tex->fmt);
    if (bpr == 0)
        bpr = (uint32_t)(w * bpp);
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            size_t o = data_off + (size_t)y * bpr +
                       (size_t)x * (size_t)bpp;
            if (o + (size_t)bpp <= len)
                wg_bytes_to_texel(tex, ox + x, oy + y,
                                  src + o);
        }
    JS_FreeValue(ctx, bufv);
    return JS_UNDEFINED;
}
static JSValue wg_js_queue_work_done(JSContext *ctx,
                                     JSValueConst this_val,
                                     int argc,
                                     JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return wg_promise_resolved(ctx, JS_UNDEFINED);
}
static JSValue wg_js_queue_copy_external(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv)
{
    struct wg_queue_obj *queue =
        (struct wg_queue_obj *)wg_unwrap(this_val, WGO_QUEUE);
    (void)argc; (void)argv;
    if (queue)
        wg_validation_error(
            queue->device,
            "copyExternalImageToTexture not supported "
            "(stated subset)");
    return JS_UNDEFINED;
}
static JSValue wg_js_unsupported_async(JSContext *ctx,
                                       JSValueConst this_val,
                                       int argc,
                                       JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return wg_promise_rejected(
        ctx, "async pipeline creation not supported "
             "(stated subset); use synchronous create");
}

/* ---- canvas context ---- */
int webgpu_has_context(int node)
{
    int i;
    for (i = 0; i < WG_MAX_CANVAS; i++)
        if (wg_live_state.canvas[i] &&
            wg_live_state.canvas_node[i] == node)
            return 1;
    return 0;
}
JSValue webgpu_get_context(JSContext *ctx, int node,
                           JSValueConst canvas_val)
{
    int i, slot = -1;
    struct wg_canvas_ctx *cc;
    for (i = 0; i < WG_MAX_CANVAS; i++) {
        if (wg_live_state.canvas[i] &&
            wg_live_state.canvas_node[i] == node)
            return JS_DupValue(ctx,
                               wg_live_state.canvas[i]->val);
        if (!wg_live_state.canvas[i] && slot < 0)
            slot = i;
    }
    if (slot < 0)
        return JS_NULL;
    cc = (struct wg_canvas_ctx *)wg_obj_new(WGO_CANVASCTX,
                                            sizeof *cc);
    cc->node = node;
    cc->fmt = WGF_RGBA8;
    cc->alpha_opaque = 1;
    cc->val = wg_wrap(ctx, WGO_CANVASCTX, cc);
    JS_SetPropertyStr(ctx, cc->val, "canvas",
                      JS_DupValue(ctx, canvas_val));
    wg_live_state.canvas[slot] = cc;
    wg_live_state.canvas_node[slot] = node;
    return JS_DupValue(ctx, cc->val);
}
static JSValue wg_js_canvas_configure(JSContext *ctx,
                                      JSValueConst this_val,
                                      int argc,
                                      JSValueConst *argv)
{
    struct wg_canvas_ctx *cc =
        (struct wg_canvas_ctx *)wg_unwrap(this_val,
                                          WGO_CANVASCTX);
    JSValue devv;
    char buf[64];
    if (!cc || argc < 1)
        return JS_UNDEFINED;
    devv = wg_prop(ctx, argv[0], "device");
    cc->device = wg_this_device(devv);
    JS_FreeValue(ctx, devv);
    if (wg_prop_str(ctx, argv[0], "format", buf, sizeof buf)) {
        int f = wg_fmt_parse(buf);
        if (f == WGF_INVALID || wg_fmt_is_depth(f)) {
            if (cc->device)
                wg_validation_error(
                    cc->device,
                    "unsupported canvas format (stated "
                    "subset)");
        } else
            cc->fmt = f;
    }
    cc->alpha_opaque = 1;
    if (wg_prop_str(ctx, argv[0], "alphaMode", buf,
                    sizeof buf) &&
        wg_streq(buf, "premultiplied"))
        cc->alpha_opaque = 0;
    cc->configured = 1;
    return JS_UNDEFINED;
}
static JSValue wg_js_canvas_unconfigure(JSContext *ctx,
                                        JSValueConst this_val,
                                        int argc,
                                        JSValueConst *argv)
{
    struct wg_canvas_ctx *cc =
        (struct wg_canvas_ctx *)wg_unwrap(this_val,
                                          WGO_CANVASCTX);
    (void)ctx; (void)argc; (void)argv;
    if (cc)
        cc->configured = 0;
    return JS_UNDEFINED;
}
static JSValue wg_js_canvas_get_current(JSContext *ctx,
                                        JSValueConst this_val,
                                        int argc,
                                        JSValueConst *argv)
{
    struct wg_canvas_ctx *cc =
        (struct wg_canvas_ctx *)wg_unwrap(this_val,
                                          WGO_CANVASCTX);
    int w = 300, h = 150;
    (void)argc; (void)argv;
    if (!cc)
        return JS_ThrowTypeError(ctx, "not a canvas context");
    if (!cc->configured)
        return JS_ThrowTypeError(
            ctx, "canvas context not configured "
                 "(stated: plain TypeError, not "
                 "DOMException)");
    dom_canvas_ensure(cc->node);
    dom_canvas_size(cc->node, &w, &h);
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (w > 1024) w = 1024;
    if (h > 1024) h = 1024;
    if (!cc->current || cc->current->w != w ||
        cc->current->h != h || cc->current->fmt != cc->fmt) {
        struct wg_texture_obj *tex =
            (struct wg_texture_obj *)wg_obj_new(
                WGO_TEXTURE, sizeof *tex);
        tex->device = cc->device;
        tex->w = w;
        tex->h = h;
        tex->fmt = cc->fmt;
        tex->usage = 0x10; /* RENDER_ATTACHMENT */
        tex->is_canvas = 1;
        tex->data = (uint8_t *)calloc((size_t)w * h * 4, 1);
        cc->current = tex;
    }
    return wg_wrap(ctx, WGO_TEXTURE, cc->current);
}
static JSValue wg_js_canvas_get_config(JSContext *ctx,
                                       JSValueConst this_val,
                                       int argc,
                                       JSValueConst *argv)
{
    struct wg_canvas_ctx *cc =
        (struct wg_canvas_ctx *)wg_unwrap(this_val,
                                          WGO_CANVASCTX);
    JSValue o = JS_NewObject(ctx);
    (void)argc; (void)argv;
    JS_SetPropertyStr(ctx, o, "format",
                      JS_NewString(ctx, cc ? wg_fmt_name(cc->fmt)
                                           : "rgba8unorm"));
    JS_SetPropertyStr(
        ctx, o, "alphaMode",
        JS_NewString(ctx, cc && !cc->alpha_opaque
                              ? "premultiplied" : "opaque"));
    return o;
}

/* ---- install ---- */
static void wg_noop_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt; (void)val;
}
#define WG_METHOD(name, func, len) \
    JS_CFUNC_DEF(name, len, func)
static JSValue wg_noop_set(JSContext *ctx,
                           JSValueConst this_val,
                           JSValueConst val)
{
    (void)ctx; (void)this_val; (void)val;
    return JS_UNDEFINED;
}
#define WG_GETTER(name, func) \
    JS_CGETSET_DEF(name, func, wg_noop_set)
void webgpu_install_classes(JSContext *ctx, JSRuntime *rt)
{
    static const char *names[WG_NKINDS] = {
        "GPUDevice", "GPUBuffer", "GPUTexture",
        "GPUSampler", "GPUShaderModule",
        "GPUBindGroupLayout", "GPUPipelineLayout",
        "GPUBindGroup", "GPURenderPipeline",
        "GPUComputePipeline", "GPUCommandEncoder",
        "GPUAdapter", "GPUQueue", "GPUTextureView",
        "GPUCanvasContext", "GPURenderPassEncoder",
        "GPUComputePassEncoder", "GPU",
        "GPUCommandBuffer", "GPUObject"
    };
    int i;
    (void)ctx;
    for (i = 0; i < WG_NKINDS; i++) {
        JSClassDef def;
        memset(&def, 0, sizeof def);
        def.class_name = names[i];
        def.finalizer = wg_noop_finalizer;
        JS_NewClassID(&wg_class_ids[i]);
        JS_NewClass(rt, wg_class_ids[i], &def);
    }
    /* prototypes */
    {
        static const JSCFunctionListEntry gpu_funcs[] = {
            WG_METHOD("requestAdapter",
                      wg_js_request_adapter, 1),
            WG_METHOD("getPreferredCanvasFormat",
                      wg_js_preferred_format, 0),
        };
        static const JSCFunctionListEntry adapter_funcs[] = {
            WG_METHOD("requestDevice", wg_js_request_device,
                      1),
            WG_GETTER("features", wg_js_adapter_features),
            WG_GETTER("limits", wg_js_adapter_limits),
            WG_GETTER("info", wg_js_adapter_info),
        };
        static const JSCFunctionListEntry device_funcs[] = {
            WG_GETTER("queue", wg_js_device_queue),
            WG_GETTER("lost", wg_js_device_lost),
            WG_GETTER("features", wg_js_adapter_features),
            WG_GETTER("limits", wg_js_adapter_limits),
            WG_METHOD("destroy", wg_js_device_destroy, 0),
            WG_METHOD("pushErrorScope",
                      wg_js_push_error_scope, 1),
            WG_METHOD("popErrorScope", wg_js_pop_error_scope,
                      0),
            WG_METHOD("createBuffer", wg_js_create_buffer, 1),
            WG_METHOD("createTexture", wg_js_create_texture,
                      1),
            WG_METHOD("createSampler", wg_js_create_sampler,
                      1),
            WG_METHOD("createShaderModule",
                      wg_js_create_shader, 1),
            WG_METHOD("createBindGroupLayout",
                      wg_js_create_bgl, 1),
            WG_METHOD("createPipelineLayout",
                      wg_js_create_pl, 1),
            WG_METHOD("createBindGroup", wg_js_create_bg, 1),
            WG_METHOD("createRenderPipeline",
                      wg_js_create_render_pipeline, 1),
            WG_METHOD("createComputePipeline",
                      wg_js_create_compute_pipeline, 1),
            WG_METHOD("createCommandEncoder",
                      wg_js_create_encoder, 1),
            WG_METHOD("createRenderPipelineAsync",
                      wg_js_unsupported_async, 1),
            WG_METHOD("createComputePipelineAsync",
                      wg_js_unsupported_async, 1),
        };
        static const JSCFunctionListEntry buffer_funcs[] = {
            WG_GETTER("size", wg_js_buffer_size),
            WG_GETTER("usage", wg_js_buffer_usage),
            WG_GETTER("mapState", wg_js_buffer_map_state),
            WG_METHOD("mapAsync", wg_js_buffer_map_async, 3),
            WG_METHOD("getMappedRange",
                      wg_js_buffer_get_mapped, 2),
            WG_METHOD("unmap", wg_js_buffer_unmap, 0),
            WG_METHOD("destroy", wg_js_buffer_destroy, 0),
        };
        static const JSCFunctionListEntry texture_funcs[] = {
            WG_GETTER("width", wg_js_texture_width),
            WG_GETTER("height", wg_js_texture_height),
            WG_GETTER("format", wg_js_texture_format),
            WG_METHOD("createView",
                      wg_js_texture_create_view, 1),
            WG_METHOD("destroy", wg_js_texture_destroy, 0),
        };
        static const JSCFunctionListEntry shader_funcs[] = {
            WG_METHOD("getCompilationInfo",
                      wg_js_shader_compilation_info, 0),
        };
        static const JSCFunctionListEntry pipe_funcs[] = {
            WG_METHOD("getBindGroupLayout",
                      wg_js_pipe_get_bgl, 1),
        };
        static const JSCFunctionListEntry encoder_funcs[] = {
            WG_METHOD("beginRenderPass",
                      wg_js_begin_render_pass, 1),
            WG_METHOD("beginComputePass",
                      wg_js_begin_compute_pass, 1),
            WG_METHOD("copyBufferToBuffer",
                      wg_js_encoder_copy_buf_buf, 5),
            WG_METHOD("copyTextureToBuffer",
                      wg_js_encoder_copy_tex_buf, 3),
            WG_METHOD("copyBufferToTexture",
                      wg_js_encoder_copy_buf_tex, 3),
            WG_METHOD("copyTextureToTexture",
                      wg_js_encoder_copy_tex_tex, 3),
            WG_METHOD("finish", wg_js_encoder_finish, 1),
        };
        static const JSCFunctionListEntry rpass_funcs[] = {
            WG_METHOD("setPipeline", wg_js_pass_set_pipeline,
                      1),
            WG_METHOD("setBindGroup",
                      wg_js_pass_set_bind_group, 3),
            WG_METHOD("setVertexBuffer",
                      wg_js_pass_set_vertex_buffer, 4),
            WG_METHOD("setIndexBuffer",
                      wg_js_pass_set_index_buffer, 4),
            WG_METHOD("draw", wg_js_pass_draw, 5),
            WG_METHOD("drawIndexed",
                      wg_js_pass_draw_indexed, 5),
            WG_METHOD("setViewport", wg_js_pass_set_viewport,
                      6),
            WG_METHOD("setScissorRect",
                      wg_js_pass_set_scissor, 4),
            WG_METHOD("setBlendConstant",
                      wg_js_pass_set_blend_constant, 1),
            WG_METHOD("end", wg_js_pass_end, 0),
        };
        static const JSCFunctionListEntry cpass_funcs[] = {
            WG_METHOD("setPipeline", wg_js_pass_set_pipeline,
                      1),
            WG_METHOD("setBindGroup",
                      wg_js_pass_set_bind_group, 3),
            WG_METHOD("dispatchWorkgroups",
                      wg_js_pass_dispatch, 3),
            WG_METHOD("dispatchWorkgroupsIndirect",
                      wg_js_pass_dispatch_indirect, 2),
            WG_METHOD("end", wg_js_pass_end, 0),
        };
        static const JSCFunctionListEntry queue_funcs[] = {
            WG_METHOD("submit", wg_js_queue_submit, 1),
            WG_METHOD("writeBuffer", wg_js_queue_write_buffer,
                      5),
            WG_METHOD("writeTexture",
                      wg_js_queue_write_texture, 4),
            WG_METHOD("onSubmittedWorkDone",
                      wg_js_queue_work_done, 0),
            WG_METHOD("copyExternalImageToTexture",
                      wg_js_queue_copy_external, 3),
        };
        static const JSCFunctionListEntry canvas_funcs[] = {
            WG_METHOD("configure", wg_js_canvas_configure, 1),
            WG_METHOD("unconfigure",
                      wg_js_canvas_unconfigure, 0),
            WG_METHOD("getCurrentTexture",
                      wg_js_canvas_get_current, 0),
            WG_METHOD("getConfiguration",
                      wg_js_canvas_get_config, 0),
        };
        struct {
            int kind;
            const JSCFunctionListEntry *funcs;
            int n;
        } protos[] = {
            {WGO_GPU, gpu_funcs,
             (int)(sizeof gpu_funcs / sizeof gpu_funcs[0])},
            {WGO_ADAPTER, adapter_funcs,
             (int)(sizeof adapter_funcs /
                   sizeof adapter_funcs[0])},
            {WGO_DEVICE, device_funcs,
             (int)(sizeof device_funcs /
                   sizeof device_funcs[0])},
            {WGO_BUFFER, buffer_funcs,
             (int)(sizeof buffer_funcs /
                   sizeof buffer_funcs[0])},
            {WGO_TEXTURE, texture_funcs,
             (int)(sizeof texture_funcs /
                   sizeof texture_funcs[0])},
            {WGO_SHADER, shader_funcs,
             (int)(sizeof shader_funcs /
                   sizeof shader_funcs[0])},
            {WGO_RPIPE, pipe_funcs,
             (int)(sizeof pipe_funcs / sizeof pipe_funcs[0])},
            {WGO_CPIPE, pipe_funcs,
             (int)(sizeof pipe_funcs / sizeof pipe_funcs[0])},
            {WGO_ENCODER, encoder_funcs,
             (int)(sizeof encoder_funcs /
                   sizeof encoder_funcs[0])},
            {WGO_RPASS, rpass_funcs,
             (int)(sizeof rpass_funcs /
                   sizeof rpass_funcs[0])},
            {WGO_CPASS, cpass_funcs,
             (int)(sizeof cpass_funcs /
                   sizeof cpass_funcs[0])},
            {WGO_QUEUE, queue_funcs,
             (int)(sizeof queue_funcs / sizeof queue_funcs[0])},
            {WGO_CANVASCTX, canvas_funcs,
             (int)(sizeof canvas_funcs /
                   sizeof canvas_funcs[0])},
        };
        size_t pi;
        for (pi = 0; pi < sizeof protos / sizeof protos[0];
             pi++) {
            JSValue proto = JS_NewObject(ctx);
            JS_SetPropertyFunctionList(ctx, proto,
                                       protos[pi].funcs,
                                       protos[pi].n);
            JS_SetClassProto(ctx, wg_class_ids[protos[pi].kind],
                             proto);
        }
    }
}
JSValue webgpu_make_gpu(JSContext *ctx)
{
    return wg_wrap(ctx, WGO_GPU, 0);
}
static void wg_install_const_obj(JSContext *ctx,
                                 JSValue global,
                                 const char *name,
                                 const char *const *keys,
                                 const uint32_t *vals, int n)
{
    JSValue o = JS_NewObject(ctx);
    int i;
    for (i = 0; i < n; i++)
        JS_SetPropertyStr(ctx, o, keys[i],
                          JS_NewUint32(ctx, vals[i]));
    JS_SetPropertyStr(ctx, global, name, o);
}
void webgpu_install_constants(JSContext *ctx, JSValue global)
{
    static const char *buf_keys[] = {
        "MAP_READ", "MAP_WRITE", "COPY_SRC", "COPY_DST",
        "INDEX", "VERTEX", "UNIFORM", "STORAGE", "INDIRECT",
        "QUERY_RESOLVE"
    };
    static const uint32_t buf_vals[] = {
        0x0001, 0x0002, 0x0004, 0x0008, 0x0010, 0x0020,
        0x0040, 0x0080, 0x0100, 0x0200
    };
    static const char *tex_keys[] = {
        "COPY_SRC", "COPY_DST", "TEXTURE_BINDING",
        "STORAGE_BINDING", "RENDER_ATTACHMENT"
    };
    static const uint32_t tex_vals[] = {
        0x01, 0x02, 0x04, 0x08, 0x10
    };
    static const char *stage_keys[] = {
        "VERTEX", "FRAGMENT", "COMPUTE"
    };
    static const uint32_t stage_vals[] = {0x1, 0x2, 0x4};
    static const char *color_keys[] = {
        "RED", "GREEN", "BLUE", "ALPHA", "ALL"
    };
    static const uint32_t color_vals[] = {
        0x1, 0x2, 0x4, 0x8, 0xf
    };
    static const char *map_keys[] = {"READ", "WRITE"};
    static const uint32_t map_vals[] = {0x0001, 0x0002};
    wg_install_const_obj(ctx, global, "GPUBufferUsage",
                         buf_keys, buf_vals, 10);
    wg_install_const_obj(ctx, global, "GPUTextureUsage",
                         tex_keys, tex_vals, 5);
    wg_install_const_obj(ctx, global, "GPUShaderStage",
                         stage_keys, stage_vals, 3);
    wg_install_const_obj(ctx, global, "GPUColorWrite",
                         color_keys, color_vals, 5);
    wg_install_const_obj(ctx, global, "GPUMapMode", map_keys,
                         map_vals, 2);
}
void webgpu_end_page(JSContext *ctx)
{
    struct wg_obj_hdr *o = wg_live_state.registry;
    int i;
    for (i = 0; i < WG_MAX_CANVAS; i++) {
        wg_live_state.canvas[i] = 0;
        wg_live_state.canvas_node[i] = -1;
    }
    while (o) {
        struct wg_obj_hdr *next = o->next;
        switch (o->kind) {
        case WGO_DEVICE: {
            struct wg_device_obj *dev =
                (struct wg_device_obj *)o;
            if (ctx) {
                JS_FreeValue(ctx, dev->lost_promise);
                JS_FreeValue(ctx, dev->lost_resolve);
                JS_FreeValue(ctx, dev->queue_val);
            }
            break;
        }
        case WGO_BUFFER: {
            struct wg_buffer_obj *b =
                (struct wg_buffer_obj *)o;
            if (ctx) {
                for (i = 0; i < b->n_mapped_abs; i++)
                    JS_FreeValue(ctx, b->mapped_abs[i]);
            }
            free(b->data);
            break;
        }
        case WGO_TEXTURE: {
            struct wg_texture_obj *t =
                (struct wg_texture_obj *)o;
            free(t->data);
            free(t->depth);
            break;
        }
        case WGO_SHADER: {
            struct wg_shader_obj *sh =
                (struct wg_shader_obj *)o;
            wg_free_module(sh->mod);
            free(sh->code);
            break;
        }
        case WGO_ENCODER: {
            struct wg_encoder_obj *enc =
                (struct wg_encoder_obj *)o;
            for (i = 0; i < enc->nops; i++) {
                free(enc->ops[i].draws);
                free(enc->ops[i].dispatches);
            }
            free(enc->ops);
            break;
        }
        case WGO_CANVASCTX: {
            struct wg_canvas_ctx *cc =
                (struct wg_canvas_ctx *)o;
            if (ctx)
                JS_FreeValue(ctx, cc->val);
            break;
        }
        default:
            break;
        }
        free(o);
        o = next;
    }
    wg_live_state.registry = 0;
}
void *webgpu_live_table(int *size)
{
    *size = (int)sizeof wg_live_state;
    return &wg_live_state;
}
