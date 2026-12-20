/* webgl.c — WEBGL-S1 + WEBGL2-S1: WebGL 1.0 / 2.0
 * software subsets for the
 * phone browser. Compiled in the float group with
 * jsrun.c (no -mgeneral-regs-only); ui.c stays integer
 * and only receives finished RGBA rows through
 * dom_canvas_put_pixels.
 *
 * What this is: a GLSL ES 1.00 subset compiler (lexer,
 * parser, type checker) lowering to a vec4 register
 * VM, plus a software rasterizer (clip-space clipping,
 * perspective-correct interpolation, depth, blending,
 * scissor, culling, 2D textures) rendering into a
 * private RGBA8 + float-depth drawing buffer that is
 * flipped into the canvas surface on present.
 *
 * Stated subset (anything outside is a shader compile
 * error with an info log, never a silent mis-draw):
 *  - types void/bool/int/float/vec2-4/ivec2-4/bvec2-4/
 *    mat2-4/sampler2D; fixed-size arrays of numeric
 *    types (dynamic indexing supported); no structs,
 *    no samplerCube, no arrays of samplers;
 *  - attribute/varying/uniform/const globals, user
 *    functions with in/out/inout params (no recursion),
 *    if/else, for, while, do-while, break, continue,
 *    return, discard, ternary, swizzles (read + write),
 *    constructors, the usual builtin math functions and
 *    texture2D (bias argument accepted, ignored);
 *  - precision qualifiers accepted and ignored;
 *    preprocessor: object-like #define, other lines
 *    stripped (#version must be 100 if present);
 *  - ints ride in float slots (exact to 2^24, stated);
 *  - caps: 8 GL contexts per page, drawing buffer
 *    <= 1024x1024 (the canvas cap), 8 vertex attribs,
 *    8 varying vec4s, 64 uniform vec4 slots, 8 texture
 *    units, textures <= 1024x1024, buffers <= 4 MiB
 *    each; exceeding a cap is a GL error / compile
 *    error, stated at the call site.
 *  - preserveDrawingBuffer is honoured by simply
 *    never auto-clearing (the buffer persists until
 *    the page ends or the canvas resizes).
 *
 * WEBGL2-S1 adds, in the same file: getContext('webgl2')
 * with a GLSL ES 3.00 subset (in/out, layout(location),
 * flat interpolation, texture/textureLod/texelFetch/
 * textureSize/textureProj, uint + bitwise ops,
 * gl_VertexID/gl_InstanceID, uniform blocks with std140
 * layout feeding UBOs, integer + 3D + depth samplers),
 * VAOs, instancing, transform feedback, MRT (4 colour
 * attachments), 3D textures, integer textures, MSAA
 * renderbuffers (2x supersample storage, box resolve on
 * blit), sampler/query/sync objects, and the WEBGL-S1
 * residuals: stencil buffer + ops, mipmaps (generate +
 * trilinear, per-triangle LOD approximation stated),
 * antialias via 2x supersampling when requested
 * (default off in this software renderer - stated
 * deviation), bindAttribLocation honoured, and a real
 * extension subset (OES_vertex_array_object,
 * ANGLE_instanced_arrays, WEBGL_draw_buffers,
 * WEBGL_depth_texture, OES_element_index_uint,
 * WEBGL_debug_renderer_info,
 * EXT_texture_filter_anisotropic with max 1).
 * Stated non-goals: derivatives (dFdx/dFdy/fwidth are a
 * compile error), samplerCube/2DArray, structs,
 * non-square matrices, float/half-float texture storage
 * precision (uploaded converted to RGBA8; integer and
 * depth textures keep exact storage), anisotropic
 * filtering beyond 1, MSAA beyond 4 samples (2x2 grid).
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
/* the bundled libm is double-only: float wrappers */
static float sinf(float x) { return (float)sin(x); }
static float cosf(float x) { return (float)cos(x); }
static float tanf(float x) { return (float)tan(x); }
static float asinf(float x) { return (float)asin(x); }
static float acosf(float x) { return (float)acos(x); }
static float atanf(float x) { return (float)atan(x); }
static float atan2f(float y, float x)
{ return (float)atan2(y, x); }
static float powf(float x, float y)
{ return (float)pow(x, y); }
static float expf(float x) { return (float)exp(x); }
static float logf(float x) { return (float)log(x); }
static float exp2f(float x) { return (float)exp2(x); }
static float log2f(float x) { return (float)log2(x); }
static float sqrtf(float x) { return (float)sqrt(x); }
static float fabsf(float x) { return (float)fabs(x); }
static float floorf(float x) { return (float)floor(x); }
static float ceilf(float x) { return (float)ceil(x); }
extern double fmod(double, double);
typedef uint64_t u64;
extern void js_host_marker(const char *text);
extern u64 js_host_millis(void);
extern int dom_canvas_ensure(int node);
extern int dom_canvas_size(int node, int *w, int *h);
extern void dom_canvas_put_pixels(int node, int x, int y,
                                  int w, int h,
                                  const unsigned char *in,
                                  int dx, int dy, int dw,
                                  int dh);

/* ================= GLSL subset compiler ================= */

/* type encoding: base in low bits, shape above.
   base: 0 void 1 bool 2 int 3 float 4 sampler2D
         5 uint 6 sampler3D 7 isampler2D 8 usampler2D
         9 isampler3D 10 usampler3D
   shape: 0 scalar 1 vec2 2 vec3 3 vec4 4 mat2 5 mat3
          6 mat4 ; arrays carry a length separately */
#define GT_VOID 0
#define GT_BOOL 1
#define GT_INT 2
#define GT_FLOAT 3
#define GT_SAMP 4
#define GT_UINT 5
#define GT_SAMP3 6
#define GT_ISAMP 7
#define GT_USAMP 8
#define GT_ISAMP3 9
#define GT_USAMP3 10
static int gt_is_sampler(int t) { return (t & 15) >= 4 && (t & 15) != 5; }
static int gt_sampler_result_base(int t)
{
    int b = t & 15;
    if (b == GT_ISAMP || b == GT_ISAMP3) return GT_INT;
    if (b == GT_USAMP || b == GT_USAMP3) return GT_UINT;
    return GT_FLOAT;
}
static int gt_sampler_is_3d(int t)
{
    int b = t & 15;
    return b == GT_SAMP3 || b == GT_ISAMP3 || b == GT_USAMP3;
}
#define GT(base, shape) ((base) | ((shape) << 4))
#define GT_BASE(t) ((t) & 15)
#define GT_SHAPE(t) ((t) >> 4)
/* shim libc lacks these four */
int strncmp(const char *a, const char *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (a[i] != b[i])
            return (unsigned char)a[i] - (unsigned char)b[i];
        if (!a[i])
            return 0;
    }
    return 0;
}
char *strstr(const char *h, const char *n)
{
    size_t nl = strlen(n), i;
    if (!nl)
        return (char *)h;
    for (i = 0; h[i]; i++)
        if (strncmp(h + i, n, nl) == 0)
            return (char *)(h + i);
    return 0;
}
char *strncpy(char *d, const char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n && s[i]; i++)
        d[i] = s[i];
    for (; i < n; i++)
        d[i] = 0;
    return d;
}
char *strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p)
        memcpy(p, s, n);
    return p;
}
static int gt_ncomp(int t) /* scalar components */
{
    switch (GT_SHAPE(t)) {
    case 0: return 1;
    case 1: return 2;
    case 2: return 3;
    case 3: return 4;
    case 4: return 4;
    case 5: return 9;
    default: return 16;
    }
}
static int gt_nslots(int t) /* vec4 slots occupied */
{
    switch (GT_SHAPE(t)) {
    case 4: return 2;
    case 5: return 3;
    case 6: return 4;
    default: return 1;
    }
}
static int gt_is_mat(int t) { return GT_SHAPE(t) >= 4; }
static int gt_is_vec(int t)
{
    int s = GT_SHAPE(t);
    return s >= 1 && s <= 3;
}
static const char *gt_name(int t)
{
    static const char *scal[] = {
        "void", "bool", "int", "float", "sampler2D",
        "uint", "sampler3D", "isampler2D", "usampler2D",
        "isampler3D", "usampler3D"
    };
    static const char *vecs[4][4] = {
        { "?", "bvec2", "bvec3", "bvec4" },
        { "?", "ivec2", "ivec3", "ivec4" },
        { "?", "vec2", "vec3", "vec4" },
        { "?", "uvec2", "uvec3", "uvec4" }
    };
    int b = GT_BASE(t), sh = GT_SHAPE(t);
    if (sh == 0)
        return b <= 10 ? scal[b] : "?";
    if (sh >= 4)
        return sh == 4 ? "mat2" : sh == 5 ? "mat3" : "mat4";
    if (b == GT_BOOL) return vecs[0][sh];
    if (b == GT_INT) return vecs[1][sh];
    if (b == GT_FLOAT) return vecs[2][sh];
    if (b == GT_UINT) return vecs[3][sh];
    return "?";
}

/* ---- lexer ---- */
enum {
    TK_EOF = 0, TK_IDENT, TK_INTLIT, TK_FLOATLIT,
    TK_LPAREN, TK_RPAREN, TK_LBRACE, TK_RBRACE,
    TK_LBRACK, TK_RBRACK, TK_SEMI, TK_COMMA, TK_DOT,
    TK_PLUS, TK_MINUS, TK_STAR, TK_SLASH, TK_PERCENT,
    TK_ASSIGN, TK_PLUSEQ, TK_MINUSEQ, TK_STAREQ,
    TK_SLASHEQ, TK_PERCENTEQ, TK_EQ, TK_NE, TK_LT,
    TK_GT, TK_LE, TK_GE, TK_ANDAND, TK_OROR, TK_BANG,
    TK_QUESTION, TK_COLON, TK_INC, TK_DEC,
    TK_AMP, TK_PIPE, TK_CARET, TK_TILDE, TK_SHL, TK_SHR,
    TK_ANDEQ, TK_OREQ, TK_XOREQ, TK_SHLEQ, TK_SHREQ
};
struct gl_tok {
    int kind;
    char text[64];
    double fval;
    long ival;
    int is_uint;     /* integer literal had u suffix */
};
struct gl_lex {
    const char *src;
    int pos, line;
    struct gl_tok tok;
    char err[256];
    /* object-like macros */
    char mac_name[32][48];
    char mac_val[32][128];
    int nmac;
};

static void gl_err_set(char *err, int cap, const char *msg,
                       int line)
{
    if (err[0])
        return;
    snprintf(err, (size_t)cap, "ERROR: %d: %s", line, msg);
}
static int gl_is_alpha(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           c == '_';
}
static int gl_is_digit(int c) { return c >= '0' && c <= '9'; }

/* preprocessor: expand object-like #define, strip other
   #-lines. Returns malloc'd source or NULL on error.
   *is300 set from #version (300 es -> 1, 100/absent -> 0). */
static char *gl_preprocess(const char *src, char *err,
                           int errcap, int *is300)
{
    struct gl_lex L;
    size_t cap = strlen(src) * 2 + 1024, len = 0;
    char *out = (char *)malloc(cap);
    const char *p = src;
    int line = 1;
    if (!out)
        return 0;
    memset(&L, 0, sizeof L);
    *is300 = 0;
    while (*p) {
        if (*p == '#' && (p == src || p[-1] == '\n')) {
            const char *e = p;
            char buf[512];
            int n = 0;
            while (*e && *e != '\n' && n < 500)
                buf[n++] = *e++;
            buf[n] = 0;
            if (strncmp(buf, "#version", 8) == 0) {
                if (strstr(buf, "300"))
                    *is300 = 1;
                else if (strstr(buf, "100"))
                    *is300 = 0;
                else {
                    gl_err_set(err, errcap,
                               "only GLSL ES 1.00 "
                               "(#version 100) and ES 3.00 "
                               "(#version 300 es) supported",
                               line);
                    free(out);
                    return 0;
                }
            } else if (strncmp(buf, "#define", 7) == 0 &&
                       L.nmac < 32) {
                const char *q = buf + 7;
                int i = 0, j = 0;
                while (*q == ' ' || *q == '\t')
                    q++;
                while (gl_is_alpha((unsigned char)*q) ||
                       gl_is_digit((unsigned char)*q)) {
                    if (i < 47)
                        L.mac_name[L.nmac][i++] = *q;
                    q++;
                }
                L.mac_name[L.nmac][i] = 0;
                if (*q == '(') {
                    /* function-like: unsupported */
                    gl_err_set(err, errcap,
                               "function-like macros not "
                               "supported", line);
                    free(out);
                    return 0;
                }
                while (*q == ' ' || *q == '\t')
                    q++;
                while (*q && j < 127)
                    L.mac_val[L.nmac][j++] = *q++;
                L.mac_val[L.nmac][j] = 0;
                if (i > 0)
                    L.nmac++;
            }
            /* strip the line, keep the newline */
            p = e;
            continue;
        }
        if (gl_is_alpha((unsigned char)*p)) {
            const char *s = p;
            int i, n;
            while (gl_is_alpha((unsigned char)*p) ||
                   gl_is_digit((unsigned char)*p))
                p++;
            n = (int)(p - s);
            for (i = 0; i < L.nmac; i++) {
                if ((int)strlen(L.mac_name[i]) == n &&
                    strncmp(s, L.mac_name[i], (size_t)n) == 0)
                    break;
            }
            if (i < L.nmac) {
                const char *v = L.mac_val[i];
                size_t vl = strlen(v);
                if (len + vl + 2 >= cap) {
                    cap = (cap + vl) * 2;
                    out = (char *)realloc(out, cap);
                    if (!out)
                        return 0;
                }
                memcpy(out + len, v, vl);
                len += vl;
                out[len++] = ' ';
            } else {
                if (len + (size_t)n + 2 >= cap) {
                    cap = (cap + (size_t)n) * 2;
                    out = (char *)realloc(out, cap);
                    if (!out)
                        return 0;
                }
                memcpy(out + len, s, (size_t)n);
                len += (size_t)n;
            }
            continue;
        }
        if (len + 2 >= cap) {
            cap *= 2;
            out = (char *)realloc(out, cap);
            if (!out)
                return 0;
        }
        if (*p == '\n')
            line++;
        out[len++] = *p++;
    }
    out[len] = 0;
    return out;
}

static void gl_lex_next(struct gl_lex *L)
{
    const char *p = L->src + L->pos;
    struct gl_tok *t = &L->tok;
    t->text[0] = 0;
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\r' ||
               *p == '\n' || *p == '\f' || *p == '\v') {
            if (*p == '\n')
                L->line++;
            p++;
        }
        if (p[0] == '/' && p[1] == '/') {
            while (*p && *p != '\n')
                p++;
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) {
                if (*p == '\n')
                    L->line++;
                p++;
            }
            if (*p)
                p += 2;
            continue;
        }
        break;
    }
    L->pos = (int)(p - L->src);
    if (!*p) {
        t->kind = TK_EOF;
        return;
    }
    if (gl_is_alpha((unsigned char)*p)) {
        int n = 0;
        while (gl_is_alpha((unsigned char)*p) ||
               gl_is_digit((unsigned char)*p)) {
            if (n < 63)
                t->text[n++] = *p;
            p++;
        }
        t->text[n] = 0;
        t->kind = TK_IDENT;
        L->pos = (int)(p - L->src);
        return;
    }
    if (gl_is_digit((unsigned char)*p) ||
        (*p == '.' && gl_is_digit((unsigned char)p[1]))) {
        char buf[64];
        int n = 0, isfloat = 0;
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
            long v = 0;
            p += 2;
            while (gl_is_digit((unsigned char)*p) ||
                   (*p >= 'a' && *p <= 'f') ||
                   (*p >= 'A' && *p <= 'F')) {
                int d = *p <= '9' ? *p - '0'
                        : (*p | 32) - 'a' + 10;
                v = v * 16 + d;
                p++;
            }
            t->kind = TK_INTLIT;
            t->ival = v;
            t->fval = (double)v;
            t->is_uint = (*p == 'u' || *p == 'U');
            if (t->is_uint)
                p++;
            L->pos = (int)(p - L->src);
            return;
        }
        while (gl_is_digit((unsigned char)*p) || *p == '.' ||
               *p == 'e' || *p == 'E' ||
               ((*p == '+' || *p == '-') && n > 0 &&
                (buf[n - 1] == 'e' || buf[n - 1] == 'E'))) {
            if (*p == '.' || *p == 'e' || *p == 'E')
                isfloat = 1;
            if (n < 63)
                buf[n++] = *p;
            p++;
        }
        buf[n] = 0;
        t->is_uint = 0;
        if ((*p == 'u' || *p == 'U') && !isfloat) {
            t->is_uint = 1;
            p++;
        }
        if (*p == 'f' || *p == 'F') {
            isfloat = 1;
            p++;
        }
        {
            char *end = 0;
            extern double strtod(const char *, char **);
            t->fval = strtod(buf, &end);
        }
        t->ival = (long)t->fval;
        t->kind = isfloat ? TK_FLOATLIT : TK_INTLIT;
        L->pos = (int)(p - L->src);
        return;
    }
    {
        static const struct { const char *s; int k; } ops[] = {
            { "++", TK_INC }, { "--", TK_DEC },
            { "+=", TK_PLUSEQ }, { "-=", TK_MINUSEQ },
            { "*=", TK_STAREQ }, { "/=", TK_SLASHEQ },
            { "%=", TK_PERCENTEQ }, { "==", TK_EQ },
            { "!=", TK_NE }, { "<=", TK_LE },
            { ">=", TK_GE }, { "&&", TK_ANDAND },
            { "||", TK_OROR },
            { "<<=", TK_SHLEQ }, { ">>=", TK_SHREQ },
            { "<<", TK_SHL }, { ">>", TK_SHR },
            { "&=", TK_ANDEQ }, { "|=", TK_OREQ },
            { "^=", TK_XOREQ },
            { "(", TK_LPAREN }, { ")", TK_RPAREN },
            { "{", TK_LBRACE }, { "}", TK_RBRACE },
            { "[", TK_LBRACK }, { "]", TK_RBRACK },
            { ";", TK_SEMI }, { ",", TK_COMMA },
            { ".", TK_DOT }, { "+", TK_PLUS },
            { "-", TK_MINUS }, { "*", TK_STAR },
            { "/", TK_SLASH }, { "%", TK_PERCENT },
            { "=", TK_ASSIGN }, { "<", TK_LT },
            { ">", TK_GT }, { "!", TK_BANG },
            { "&", TK_AMP }, { "|", TK_PIPE },
            { "^", TK_CARET }, { "~", TK_TILDE },
            { "?", TK_QUESTION }, { ":", TK_COLON },
            { 0, 0 }
        };
        int i;
        for (i = 0; ops[i].s; i++) {
            size_t n = strlen(ops[i].s);
            if (strncmp(p, ops[i].s, n) == 0) {
                t->kind = ops[i].k;
                strcpy(t->text, ops[i].s);
                L->pos += (int)n;
                return;
            }
        }
    }
    {
        char m[80];
        snprintf(m, sizeof m, "unexpected character '%c'",
                 *p >= 32 && *p < 127 ? *p : '?');
        gl_err_set(L->err, (int)sizeof L->err, m, L->line);
    }
    t->kind = TK_EOF;
    L->pos++;
}

/* ---- AST ---- */
enum {
    ND_NUM, ND_IDENT, ND_BINOP, ND_UNOP, ND_TERNARY,
    ND_CALL, ND_INDEX, ND_SWIZZLE, ND_ASSIGN,
    ND_DECL, ND_BLOCK, ND_IF, ND_FOR, ND_WHILE,
    ND_DOWHILE, ND_RETURN, ND_BREAK, ND_CONTINUE,
    ND_DISCARD, ND_EXPRSTMT, ND_EMPTY, ND_POSTINC,
    ND_MEMBER        /* block-instance . member */
};
struct gl_node {
    int kind;
    int op;          /* token kind for binop/unop/assign */
    int type;        /* resolved type (exprs) */
    int arrlen;      /* >0 when array-typed */
    double fval;
    char name[64];
    int swz[4];      /* swizzle component indices */
    int nswz;
    struct gl_node *a, *b, *c, *d;
    struct gl_node *next; /* sibling list */
    int line;
    /* resolved during codegen */
    int sym;         /* symbol index for ident/decl */
};
#define GL_MAXNODES 8192
struct gl_ast {
    struct gl_node pool[GL_MAXNODES];
    int n;
    char err[256];
};
static struct gl_node *gl_node_new(struct gl_ast *A, int kind,
                                   int line)
{
    struct gl_node *nd;
    if (A->n >= GL_MAXNODES) {
        gl_err_set(A->err, (int)sizeof A->err,
                   "shader too large (node cap)", line);
        return &A->pool[GL_MAXNODES - 1];
    }
    nd = &A->pool[A->n++];
    memset(nd, 0, sizeof *nd);
    nd->kind = kind;
    nd->line = line;
    nd->sym = -1;
    nd->type = GT(GT_FLOAT, 0);
    return nd;
}

/* ---- symbols / functions / shader ---- */
enum { SYM_LOCAL, SYM_GLOBAL, SYM_ATTR, SYM_VARYING,
       SYM_UNIFORM, SYM_CONST, SYM_FRAGOUT, SYM_BLOCKINST };
struct gl_sym {
    char name[64];
    int type;
    int arrlen;      /* 0 = not array */
    int kind;        /* SYM_* */
    int slot;        /* base vec4 slot in frame/globals */
    int scope;       /* scope depth, -1 = global */
    int is_param;
    int param_dir;   /* 0 in 1 out 2 inout */
    int layout_loc;  /* layout(location=N), -1 = none */
    int flat;        /* flat interpolation qualifier */
    int block;       /* uniform block index or -1 */
    int block_off;   /* std140 byte offset in block */
};
#define GL_MAXBLOCKS 8
#define GL_MAXMEMBERS 16
struct gl_block {
    char name[64];
    char instance[64];   /* may be empty */
    int binding;         /* layout(binding=N) or 0 */
    int size;            /* std140 byte size */
    int nmembers;
    struct {
        char name[64];
        int type, arrlen, offset, slot; /* slot in globals */
    } members[GL_MAXMEMBERS];
};
#define GL_MAXSYMS 512
#define GL_MAXFUNCS 64
#define GL_MAXPARAMS 8
struct gl_func {
    char name[64];
    int rettype;
    int nparams;
    int ptype[GL_MAXPARAMS];
    int parr[GL_MAXPARAMS];
    int pdir[GL_MAXPARAMS];
    char pname[GL_MAXPARAMS][64];
    struct gl_node *body;   /* NULL = prototype only */
    int code_off;           /* instruction offset */
    int frame_slots;        /* locals incl params */
    int defined;
};
struct gl_shader {
    int is_vertex;
    int is300;       /* #version 300 es */
    int compiled;
    char *source;
    char log[512];
    struct gl_ast *ast;
    struct gl_sym syms[GL_MAXSYMS];
    int nsyms;
    struct gl_func funcs[GL_MAXFUNCS];
    int nfuncs;
    /* interface, filled at compile */
    int nattr, nvarying, nuniform;
    struct gl_block blocks[GL_MAXBLOCKS];
    int nblocks;
    /* fragment outputs (ES 3.00), by declaration */
    struct { char name[64]; int slot, location, type; }
        fragouts[4];
    int nfragouts;
    /* code */
    struct gl_insn *code;
    int ncode, capcode;
    int main_frame;
    int nglobal_slots;
    int init_off;     /* global initializer code */
    unsigned char *global_init_set;
};

/* VM instruction: vec4 register machine. Slots are
   vec4 cells; matrices occupy consecutive slots (one
   per column). */
enum {
    OP_NOP, OP_MOV, OP_CONST, OP_ADD, OP_SUB, OP_MUL,
    OP_DIV, OP_MOD, OP_NEG, OP_NOT,
    OP_CMPLT, OP_CMPLE, OP_CMPGT, OP_CMPGE, OP_CMPEQ,
    OP_CMPNE, OP_AND, OP_OR,
    OP_SELECT,       /* dst = c ? a : b per component */
    OP_SWIZZLE,      /* dst[i] = a[swz[i]] */
    OP_GATHER,       /* dst[i] = src_i[comp_i] (ctor) */
    OP_MATVEC,       /* dst = mat(a..) * b */
    OP_VECMAT,       /* dst = a * mat(b..) */
    OP_MATMAT,       /* dst.. = mat(a..) * mat(b..) */
    OP_DOT, OP_LENGTH, OP_NORMALIZE, OP_CROSS,
    OP_BUILTIN,      /* imm[0] = builtin id */
    OP_TEX,          /* dst = texture(sampler imm, a.xy) */
    OP_JMP, OP_JZ,   /* jump to imm if a.x == 0 */
    OP_CALL,         /* user func imm, args pre-staged */
    OP_RET,
    OP_LOADIDX,      /* dst = *(base + int(a.x)) slots */
    OP_STOREIDX,     /* *(base + int(a.x)) = b */
    OP_DISCARD,
    OP_CVT,          /* imm: 0 float 1 int 2 bool 3 uint */
    OP_BITAND, OP_BITOR, OP_BITXOR, OP_BITNOT,
    OP_SHL, OP_SHR, OP_IDIV, OP_IMOD,
    OP_EXTRACT,      /* dst.x = a[int(b.x)] */
    OP_INSERT        /* dst = a, comp int(b.x) = c.x */
};
struct gl_insn {
    int op, dst, a, b, c;
    int imm[4];
    float fimm[4];
};

/* builtin ids */
enum {
    BI_RADIANS, BI_DEGREES, BI_SIN, BI_COS, BI_TAN,
    BI_ASIN, BI_ACOS, BI_ATAN1, BI_ATAN2, BI_POW,
    BI_EXP, BI_LOG, BI_EXP2, BI_LOG2, BI_SQRT,
    BI_INVSQRT, BI_ABS, BI_SIGN, BI_FLOOR, BI_CEIL,
    BI_FRACT, BI_MOD, BI_MIN, BI_MAX, BI_CLAMP, BI_MIX,
    BI_STEP, BI_SMOOTHSTEP, BI_DISTANCE, BI_REFLECT,
    BI_MATRIXCOMP, BI_LESSTHAN, BI_LESSTHANEQ,
    BI_GREATERTHAN, BI_GREATERTHANEQ, BI_EQUAL,
    BI_NOTEQUAL, BI_ANY, BI_ALL, BI_NOTB,
    BI_LENGTH, BI_DOT, BI_CROSS, BI_NORMALIZE,
    BI_TRUNC, BI_ROUND, BI_ISNAN, BI_ISINF,
    BI_F2I, BI_F2U, BI_I2F, BI_U2F,
    BI_BITCOUNT, BI_FINDLSB, BI_FINDMSB
};

/* ---- parser ---- */
struct gl_parse {
    struct gl_lex lex;
    struct gl_ast *ast;
    struct gl_shader *sh;
};
static int gl_tok_is(struct gl_parse *P, const char *s)
{
    return P->lex.tok.kind == TK_IDENT &&
           strcmp(P->lex.tok.text, s) == 0;
}
static int gl_accept(struct gl_parse *P, int kind)
{
    if (P->lex.tok.kind == kind) {
        gl_lex_next(&P->lex);
        return 1;
    }
    return 0;
}
static void gl_perr(struct gl_parse *P, const char *msg)
{
    if (P->lex.err[0])
        gl_err_set(P->ast->err, (int)sizeof P->ast->err,
                   P->lex.err, P->lex.line);
    else
        gl_err_set(P->ast->err, (int)sizeof P->ast->err, msg,
                   P->lex.line);
}
static int gl_expect(struct gl_parse *P, int kind,
                     const char *what)
{
    if (P->lex.tok.kind != kind) {
        char m[128];
        snprintf(m, sizeof m, "expected %s", what);
        gl_perr(P, m);
        return 0;
    }
    gl_lex_next(&P->lex);
    return 1;
}
static int gl_type_of_name(const char *s, int *type)
{
    static const struct { const char *n; int t; } tab[] = {
        { "void", GT(GT_VOID, 0) },
        { "bool", GT(GT_BOOL, 0) },
        { "int", GT(GT_INT, 0) },
        { "float", GT(GT_FLOAT, 0) },
        { "vec2", GT(GT_FLOAT, 1) },
        { "vec3", GT(GT_FLOAT, 2) },
        { "vec4", GT(GT_FLOAT, 3) },
        { "ivec2", GT(GT_INT, 1) },
        { "ivec3", GT(GT_INT, 2) },
        { "ivec4", GT(GT_INT, 3) },
        { "bvec2", GT(GT_BOOL, 1) },
        { "bvec3", GT(GT_BOOL, 2) },
        { "bvec4", GT(GT_BOOL, 3) },
        { "mat2", GT(GT_FLOAT, 4) },
        { "mat3", GT(GT_FLOAT, 5) },
        { "mat4", GT(GT_FLOAT, 6) },
        { "sampler2D", GT(GT_SAMP, 0) },
        { "uint", GT(GT_UINT, 0) },
        { "uvec2", GT(GT_UINT, 1) },
        { "uvec3", GT(GT_UINT, 2) },
        { "uvec4", GT(GT_UINT, 3) },
        { "sampler3D", GT(GT_SAMP3, 0) },
        { "isampler2D", GT(GT_ISAMP, 0) },
        { "usampler2D", GT(GT_USAMP, 0) },
        { "isampler3D", GT(GT_ISAMP3, 0) },
        { "usampler3D", GT(GT_USAMP3, 0) },
        { 0, 0 }
    };
    int i;
    for (i = 0; tab[i].n; i++)
        if (strcmp(s, tab[i].n) == 0) {
            *type = tab[i].t;
            return 1;
        }
    return 0;
}
static int gl_is_qualifier(const char *s)
{
    static const char *q[] = {
        "const", "attribute", "varying", "uniform",
        "in", "out", "inout", "precision", "highp",
        "mediump", "lowp", "invariant", "flat", "smooth",
        "centroid", "layout", 0
    };
    int i;
    for (i = 0; q[i]; i++)
        if (strcmp(s, q[i]) == 0)
            return 1;
    return 0;
}

static struct gl_node *gl_parse_expr(struct gl_parse *P);
static struct gl_node *gl_parse_stmt(struct gl_parse *P);

static struct gl_node *gl_parse_primary(struct gl_parse *P)
{
    struct gl_node *nd;
    int line = P->lex.line;
    if (P->lex.tok.kind == TK_INTLIT ||
        P->lex.tok.kind == TK_FLOATLIT) {
        nd = gl_node_new(P->ast, ND_NUM, line);
        nd->fval = P->lex.tok.fval;
        nd->type = P->lex.tok.kind == TK_INTLIT
                       ? GT(P->lex.tok.is_uint ? GT_UINT
                                               : GT_INT, 0)
                       : GT(GT_FLOAT, 0);
        gl_lex_next(&P->lex);
        return nd;
    }
    if (P->lex.tok.kind == TK_LPAREN) {
        gl_lex_next(&P->lex);
        nd = gl_parse_expr(P);
        gl_expect(P, TK_RPAREN, "')'");
        return nd;
    }
    if (P->lex.tok.kind == TK_IDENT) {
        char name[64];
        int type;
        strcpy(name, P->lex.tok.text);
        if (strcmp(name, "true") == 0 ||
            strcmp(name, "false") == 0) {
            nd = gl_node_new(P->ast, ND_NUM, line);
            nd->fval = name[0] == 't' ? 1 : 0;
            nd->type = GT(GT_BOOL, 0);
            gl_lex_next(&P->lex);
            return nd;
        }
        gl_lex_next(&P->lex);
        if (P->lex.tok.kind == TK_LPAREN) {
            /* call or constructor */
            struct gl_node *args = 0, **tail = &args;
            gl_lex_next(&P->lex);
            if (P->lex.tok.kind != TK_RPAREN) {
                for (;;) {
                    struct gl_node *a = gl_parse_expr(P);
                    *tail = a;
                    tail = &a->next;
                    if (!gl_accept(P, TK_COMMA))
                        break;
                }
            }
            gl_expect(P, TK_RPAREN, "')'");
            nd = gl_node_new(P->ast, ND_CALL, line);
            strcpy(nd->name, name);
            nd->a = args;
            if (gl_type_of_name(name, &type))
                nd->type = type;
            return nd;
        }
        nd = gl_node_new(P->ast, ND_IDENT, line);
        strcpy(nd->name, name);
        return nd;
    }
    gl_perr(P, "expected expression");
    nd = gl_node_new(P->ast, ND_NUM, line);
    if (P->lex.tok.kind != TK_EOF)
        gl_lex_next(&P->lex);
    return nd;
}

static struct gl_node *gl_parse_postfix(struct gl_parse *P)
{
    struct gl_node *nd = gl_parse_primary(P);
    for (;;) {
        int line = P->lex.line;
        if (P->lex.tok.kind == TK_LBRACK) {
            struct gl_node *ix;
            gl_lex_next(&P->lex);
            ix = gl_parse_expr(P);
            gl_expect(P, TK_RBRACK, "']'");
            {
                struct gl_node *n2 =
                    gl_node_new(P->ast, ND_INDEX, line);
                n2->a = nd;
                n2->b = ix;
                nd = n2;
            }
            continue;
        }
        if (P->lex.tok.kind == TK_DOT) {
            struct gl_node *n2;
            const char *s;
            int i, set = -1;
            gl_lex_next(&P->lex);
            if (P->lex.tok.kind != TK_IDENT) {
                gl_perr(P, "expected swizzle after '.'");
                return nd;
            }
            s = P->lex.tok.text;
            /* not a swizzle -> uniform-block member */
            {
                int ok = strlen(s) >= 1 && strlen(s) <= 4;
                int i2, set2 = -1;
                for (i2 = 0; ok && s[i2]; i2++) {
                    const char *sets2 = "xyzwrgbastpq";
                    const char *hit2 = strchr(sets2, s[i2]);
                    if (!hit2)
                        ok = 0;
                    else {
                        int st = (int)(hit2 - sets2) / 4;
                        if (set2 < 0) set2 = st;
                        else if (set2 != st) ok = 0;
                    }
                }
                if (!ok) {
                    n2 = gl_node_new(P->ast, ND_MEMBER, line);
                    n2->a = nd;
                    strncpy(n2->name, s, 63);
                    gl_lex_next(&P->lex);
                    nd = n2;
                    continue;
                }
            }
            n2 = gl_node_new(P->ast, ND_SWIZZLE, line);
            n2->a = nd;
            n2->nswz = (int)strlen(s);
            if (n2->nswz < 1 || n2->nswz > 4) {
                gl_perr(P, "bad swizzle length");
                return nd;
            }
            for (i = 0; i < n2->nswz; i++) {
                const char *sets = "xyzwrgbastpq";
                const char *hit = strchr(sets, s[i]);
                int idx, this_set;
                if (!hit) {
                    gl_perr(P, "bad swizzle component");
                    return nd;
                }
                idx = (int)(hit - sets);
                this_set = idx / 4;
                if (set < 0)
                    set = this_set;
                else if (set != this_set) {
                    gl_perr(P, "mixed swizzle sets");
                    return nd;
                }
                n2->swz[i] = idx % 4;
            }
            gl_lex_next(&P->lex);
            nd = n2;
            continue;
        }
        if (P->lex.tok.kind == TK_INC ||
            P->lex.tok.kind == TK_DEC) {
            struct gl_node *n2 =
                gl_node_new(P->ast, ND_POSTINC, line);
            n2->op = P->lex.tok.kind;
            n2->a = nd;
            gl_lex_next(&P->lex);
            nd = n2;
            continue;
        }
        break;
    }
    return nd;
}

static struct gl_node *gl_parse_unary(struct gl_parse *P)
{
    int line = P->lex.line;
    if (P->lex.tok.kind == TK_MINUS ||
        P->lex.tok.kind == TK_PLUS ||
        P->lex.tok.kind == TK_BANG ||
        P->lex.tok.kind == TK_TILDE ||
        P->lex.tok.kind == TK_INC ||
        P->lex.tok.kind == TK_DEC) {
        struct gl_node *nd =
            gl_node_new(P->ast, ND_UNOP, line);
        nd->op = P->lex.tok.kind;
        gl_lex_next(&P->lex);
        nd->a = gl_parse_unary(P);
        return nd;
    }
    return gl_parse_postfix(P);
}

static struct gl_node *gl_parse_binlevel(struct gl_parse *P,
                                         int level)
{
    static const int levels[][8] = {
        { TK_OROR, 0 },
        { TK_ANDAND, 0 },
        { TK_PIPE, 0 },
        { TK_CARET, 0 },
        { TK_AMP, 0 },
        { TK_EQ, TK_NE, 0 },
        { TK_LT, TK_GT, TK_LE, TK_GE, 0 },
        { TK_SHL, TK_SHR, 0 },
        { TK_PLUS, TK_MINUS, 0 },
        { TK_STAR, TK_SLASH, TK_PERCENT, 0 }
    };
    struct gl_node *lhs;
    if (level >= 10)
        return gl_parse_unary(P);
    lhs = gl_parse_binlevel(P, level + 1);
    for (;;) {
        int i, match = 0;
        for (i = 0; levels[level][i]; i++)
            if (P->lex.tok.kind == levels[level][i])
                match = 1;
        if (!match)
            return lhs;
        {
            struct gl_node *nd =
                gl_node_new(P->ast, ND_BINOP, P->lex.line);
            nd->op = P->lex.tok.kind;
            gl_lex_next(&P->lex);
            nd->a = lhs;
            nd->b = gl_parse_binlevel(P, level + 1);
            lhs = nd;
        }
    }
}

static struct gl_node *gl_parse_expr(struct gl_parse *P)
{
    struct gl_node *lhs = gl_parse_binlevel(P, 0);
    int line = P->lex.line;
    if (P->lex.tok.kind == TK_QUESTION) {
        struct gl_node *nd =
            gl_node_new(P->ast, ND_TERNARY, line);
        gl_lex_next(&P->lex);
        nd->a = lhs;
        nd->b = gl_parse_expr(P);
        gl_expect(P, TK_COLON, "':' in ternary");
        nd->c = gl_parse_expr(P);
        return nd;
    }
    if (P->lex.tok.kind == TK_ASSIGN ||
        P->lex.tok.kind == TK_PLUSEQ ||
        P->lex.tok.kind == TK_MINUSEQ ||
        P->lex.tok.kind == TK_STAREQ ||
        P->lex.tok.kind == TK_SLASHEQ ||
        P->lex.tok.kind == TK_PERCENTEQ ||
        P->lex.tok.kind == TK_ANDEQ ||
        P->lex.tok.kind == TK_OREQ ||
        P->lex.tok.kind == TK_XOREQ ||
        P->lex.tok.kind == TK_SHLEQ ||
        P->lex.tok.kind == TK_SHREQ) {
        struct gl_node *nd =
            gl_node_new(P->ast, ND_ASSIGN, line);
        nd->op = P->lex.tok.kind;
        gl_lex_next(&P->lex);
        nd->a = lhs;
        nd->b = gl_parse_expr(P);
        return nd;
    }
    return lhs;
}

/* declaration inside a function or for-init:
   [const] type name [ [size] ] [= expr] (, ...)* ;
   returns ND_DECL chain (a = init expr) */
static struct gl_node *gl_parse_decl(struct gl_parse *P,
                                     int is_const)
{
    int type, line = P->lex.line;
    struct gl_node *head = 0, **tail = &head;
    if (!gl_type_of_name(P->lex.tok.text, &type)) {
        gl_perr(P, "expected type in declaration");
        return gl_node_new(P->ast, ND_EMPTY, line);
    }
    gl_lex_next(&P->lex);
    for (;;) {
        struct gl_node *nd = gl_node_new(P->ast, ND_DECL, line);
        nd->type = type;
        nd->op = is_const;
        if (P->lex.tok.kind != TK_IDENT) {
            gl_perr(P, "expected variable name");
            return head ? head : nd;
        }
        strcpy(nd->name, P->lex.tok.text);
        gl_lex_next(&P->lex);
        if (gl_accept(P, TK_LBRACK)) {
            if (P->lex.tok.kind == TK_INTLIT) {
                nd->arrlen = (int)P->lex.tok.ival;
                gl_lex_next(&P->lex);
            } else if (P->lex.tok.kind == TK_RBRACK) {
                nd->arrlen = -1; /* sized by initializer */
            } else {
                gl_perr(P, "array size must be a "
                           "constant integer");
            }
            gl_expect(P, TK_RBRACK, "']'");
        }
        if (gl_accept(P, TK_ASSIGN))
            nd->a = gl_parse_expr(P);
        *tail = nd;
        tail = &nd->next;
        if (!gl_accept(P, TK_COMMA))
            break;
    }
    return head;
}

static int gl_starts_decl(struct gl_parse *P)
{
    int type;
    if (gl_tok_is(P, "const"))
        return 1;
    if (P->lex.tok.kind != TK_IDENT)
        return 0;
    if (!gl_type_of_name(P->lex.tok.text, &type))
        return 0;
    /* type followed by ident = declaration; type '(' =
       constructor expression */
    {
        struct gl_lex save = P->lex;
        int r;
        gl_lex_next(&P->lex);
        r = P->lex.tok.kind == TK_IDENT;
        P->lex = save;
        return r;
    }
}

static struct gl_node *gl_parse_block(struct gl_parse *P)
{
    struct gl_node *nd =
        gl_node_new(P->ast, ND_BLOCK, P->lex.line);
    struct gl_node **tail = &nd->a;
    gl_expect(P, TK_LBRACE, "'{'");
    while (P->lex.tok.kind != TK_RBRACE &&
           P->lex.tok.kind != TK_EOF) {
        struct gl_node *s = gl_parse_stmt(P);
        *tail = s;
        while (*tail)
            tail = &(*tail)->next;
        if (P->ast->err[0])
            break;
    }
    gl_expect(P, TK_RBRACE, "'}'");
    return nd;
}

static struct gl_node *gl_parse_stmt(struct gl_parse *P)
{
    int line = P->lex.line;
    struct gl_node *nd;
    if (P->lex.tok.kind == TK_LBRACE)
        return gl_parse_block(P);
    if (gl_accept(P, TK_SEMI))
        return gl_node_new(P->ast, ND_EMPTY, line);
    if (gl_tok_is(P, "if")) {
        gl_lex_next(&P->lex);
        nd = gl_node_new(P->ast, ND_IF, line);
        gl_expect(P, TK_LPAREN, "'('");
        nd->a = gl_parse_expr(P);
        gl_expect(P, TK_RPAREN, "')'");
        nd->b = gl_parse_stmt(P);
        if (gl_tok_is(P, "else")) {
            gl_lex_next(&P->lex);
            nd->c = gl_parse_stmt(P);
        }
        return nd;
    }
    if (gl_tok_is(P, "for")) {
        gl_lex_next(&P->lex);
        nd = gl_node_new(P->ast, ND_FOR, line);
        gl_expect(P, TK_LPAREN, "'('");
        if (P->lex.tok.kind == TK_SEMI) {
            gl_lex_next(&P->lex);
            nd->a = gl_node_new(P->ast, ND_EMPTY, line);
        } else if (gl_starts_decl(P)) {
            int is_const = gl_tok_is(P, "const");
            if (is_const)
                gl_lex_next(&P->lex);
            nd->a = gl_parse_decl(P, is_const);
            gl_expect(P, TK_SEMI, "';'");
        } else {
            nd->a = gl_parse_expr(P);
            gl_expect(P, TK_SEMI, "';'");
        }
        if (P->lex.tok.kind != TK_SEMI)
            nd->b = gl_parse_expr(P);
        gl_expect(P, TK_SEMI, "';'");
        if (P->lex.tok.kind != TK_RPAREN)
            nd->c = gl_parse_expr(P);
        gl_expect(P, TK_RPAREN, "')'");
        nd->d = gl_parse_stmt(P);
        return nd;
    }
    if (gl_tok_is(P, "while")) {
        gl_lex_next(&P->lex);
        nd = gl_node_new(P->ast, ND_WHILE, line);
        gl_expect(P, TK_LPAREN, "'('");
        nd->a = gl_parse_expr(P);
        gl_expect(P, TK_RPAREN, "')'");
        nd->b = gl_parse_stmt(P);
        return nd;
    }
    if (gl_tok_is(P, "do")) {
        gl_lex_next(&P->lex);
        nd = gl_node_new(P->ast, ND_DOWHILE, line);
        nd->b = gl_parse_stmt(P);
        if (!gl_tok_is(P, "while"))
            gl_perr(P, "expected 'while' after do block");
        else
            gl_lex_next(&P->lex);
        gl_expect(P, TK_LPAREN, "'('");
        nd->a = gl_parse_expr(P);
        gl_expect(P, TK_RPAREN, "')'");
        gl_expect(P, TK_SEMI, "';'");
        return nd;
    }
    if (gl_tok_is(P, "return")) {
        gl_lex_next(&P->lex);
        nd = gl_node_new(P->ast, ND_RETURN, line);
        if (P->lex.tok.kind != TK_SEMI)
            nd->a = gl_parse_expr(P);
        gl_expect(P, TK_SEMI, "';'");
        return nd;
    }
    if (gl_tok_is(P, "break")) {
        gl_lex_next(&P->lex);
        gl_expect(P, TK_SEMI, "';'");
        return gl_node_new(P->ast, ND_BREAK, line);
    }
    if (gl_tok_is(P, "continue")) {
        gl_lex_next(&P->lex);
        gl_expect(P, TK_SEMI, "';'");
        return gl_node_new(P->ast, ND_CONTINUE, line);
    }
    if (gl_tok_is(P, "discard")) {
        gl_lex_next(&P->lex);
        gl_expect(P, TK_SEMI, "';'");
        return gl_node_new(P->ast, ND_DISCARD, line);
    }
    if (gl_starts_decl(P)) {
        int is_const = gl_tok_is(P, "const");
        if (is_const)
            gl_lex_next(&P->lex);
        nd = gl_parse_decl(P, is_const);
        gl_expect(P, TK_SEMI, "';'");
        return nd;
    }
    nd = gl_node_new(P->ast, ND_EXPRSTMT, line);
    nd->a = gl_parse_expr(P);
    gl_expect(P, TK_SEMI, "';'");
    return nd;
}

/* ---- top-level parse: globals + functions ---- */
static struct gl_sym *gl_add_sym(struct gl_shader *sh,
                                 const char *name, int type,
                                 int arrlen, int kind,
                                 int scope)
{
    struct gl_sym *s;
    if (sh->nsyms >= GL_MAXSYMS)
        return 0;
    s = &sh->syms[sh->nsyms++];
    memset(s, 0, sizeof *s);
    strncpy(s->name, name, 63);
    s->type = type;
    s->arrlen = arrlen;
    s->kind = kind;
    s->scope = scope;
    s->slot = -1;
    s->layout_loc = -1;
    s->block = -1;
    return s;
}
static struct gl_func *gl_find_func(struct gl_shader *sh,
                                    const char *name)
{
    int i;
    for (i = 0; i < sh->nfuncs; i++)
        if (strcmp(sh->funcs[i].name, name) == 0)
            return &sh->funcs[i];
    return 0;
}

/* parse one translation unit into sh (syms/funcs/AST).
   Global initializer expressions hang off sym via a
   parallel node list stored in funcs[0].body chain hack:
   instead keep a dedicated list in the shader. */
struct gl_ginit { int sym; struct gl_node *expr; };
static struct gl_ginit gl_ginits[64];
static int gl_nginits;

/* layout(...) qualifier: fills loc/binding (-1 = unset).
   std140/shared/packed accepted (std140 layout used). */
static int gl_parse_layout(struct gl_parse *P, int *loc,
                           int *binding)
{
    *loc = -1;
    *binding = -1;
    gl_lex_next(&P->lex); /* layout */
    if (!gl_expect(P, TK_LPAREN, "'(' after layout"))
        return 0;
    for (;;) {
        if (P->lex.tok.kind == TK_IDENT) {
            char key[64];
            strcpy(key, P->lex.tok.text);
            gl_lex_next(&P->lex);
            if (gl_accept(P, TK_ASSIGN)) {
                int v = 0;
                if (P->lex.tok.kind == TK_INTLIT)
                    v = (int)P->lex.tok.ival;
                gl_lex_next(&P->lex);
                if (strcmp(key, "location") == 0)
                    *loc = v;
                else if (strcmp(key, "binding") == 0)
                    *binding = v;
                /* other key=value layout items ignored */
            }
            /* bare items: std140/std430/shared/packed/
               row_major/column_major accepted, std140
               layout is what we compute (stated) */
        } else if (P->lex.tok.kind != TK_RPAREN) {
            gl_perr(P, "bad layout qualifier");
            return 0;
        }
        if (!gl_accept(P, TK_COMMA))
            break;
    }
    return gl_expect(P, TK_RPAREN, "')' after layout");
}

/* std140 member layout: returns byte offset, advances
   *cursor. Scalars/vectors/matrices/arrays of numerics. */
static int gl_std140_place(int type, int arrlen, int *cursor)
{
    int ncomp = gt_ncomp(type);
    int align, size, off;
    if (gt_is_mat(type)) {
        int dim = GT_SHAPE(type) == 4 ? 2
                  : GT_SHAPE(type) == 5 ? 3 : 4;
        align = 16;
        size = dim * 16;
    } else if (ncomp == 1) {
        align = 4;
        size = 4;
    } else if (ncomp == 2) {
        align = 8;
        size = 8;
    } else {
        align = 16;
        size = ncomp * 4;
    }
    if (arrlen > 0) {
        /* array elements stride 16 (matrices: own size) */
        int stride = gt_is_mat(type) ? size : 16;
        align = 16;
        off = (*cursor + align - 1) / align * align;
        *cursor = off + stride * arrlen;
        return off;
    }
    off = (*cursor + align - 1) / align * align;
    *cursor = off + size;
    return off;
}

static int gl_parse_toplevel(struct gl_parse *P)
{
    struct gl_shader *sh = P->sh;
    gl_nginits = 0;
    sh->nblocks = 0;
    while (P->lex.tok.kind != TK_EOF && !P->ast->err[0]) {
        int kind = SYM_GLOBAL, is_const = 0;
        int type, line = P->lex.line;
        int layout_loc = -1, layout_binding = -1, flat = 0;
        int saw_inout = 0; /* 1 = in, 2 = out */
        /* precision statement */
        if (gl_tok_is(P, "precision")) {
            while (P->lex.tok.kind != TK_SEMI &&
                   P->lex.tok.kind != TK_EOF)
                gl_lex_next(&P->lex);
            gl_accept(P, TK_SEMI);
            continue;
        }
        if (gl_tok_is(P, "struct")) {
            gl_perr(P, "structs not supported in this "
                       "GLSL subset");
            return 0;
        }
        /* qualifiers */
        for (;;) {
            if (gl_tok_is(P, "layout")) {
                int l, b;
                if (!sh->is300) {
                    gl_perr(P, "layout requires GLSL ES "
                               "3.00 (#version 300 es)");
                    return 0;
                }
                if (!gl_parse_layout(P, &l, &b))
                    return 0;
                if (l >= 0) layout_loc = l;
                if (b >= 0) layout_binding = b;
                continue;
            }
            if (gl_tok_is(P, "const")) {
                is_const = 1;
                kind = SYM_CONST;
            } else if (gl_tok_is(P, "attribute")) {
                if (sh->is300) {
                    gl_perr(P, "'attribute' not available "
                               "in GLSL ES 3.00; use 'in'");
                    return 0;
                }
                kind = SYM_ATTR;
            } else if (gl_tok_is(P, "varying")) {
                if (sh->is300) {
                    gl_perr(P, "'varying' not available "
                               "in GLSL ES 3.00; use "
                               "'in'/'out'");
                    return 0;
                }
                kind = SYM_VARYING;
            } else if (gl_tok_is(P, "uniform"))
                kind = SYM_UNIFORM;
            else if (gl_tok_is(P, "in") ||
                     gl_tok_is(P, "out")) {
                if (!sh->is300) {
                    gl_perr(P, "'in'/'out' globals require "
                               "GLSL ES 3.00 "
                               "(#version 300 es)");
                    return 0;
                }
                saw_inout = gl_tok_is(P, "in") ? 1 : 2;
            } else if (gl_tok_is(P, "flat")) {
                if (!sh->is300) {
                    gl_perr(P, "'flat' requires GLSL ES "
                               "3.00");
                    return 0;
                }
                flat = 1;
            } else if (gl_tok_is(P, "smooth") ||
                       gl_tok_is(P, "centroid") ||
                       gl_tok_is(P, "highp") ||
                       gl_tok_is(P, "mediump") ||
                       gl_tok_is(P, "lowp") ||
                       gl_tok_is(P, "invariant")) {
                /* accepted, ignored */
            } else
                break;
            gl_lex_next(&P->lex);
        }
        if (saw_inout) {
            if (sh->is_vertex)
                kind = saw_inout == 1 ? SYM_ATTR
                                      : SYM_VARYING;
            else
                kind = saw_inout == 1 ? SYM_VARYING
                                      : SYM_FRAGOUT;
        }
        /* uniform block: uniform Name { members } [inst]; */
        if (kind == SYM_UNIFORM &&
            P->lex.tok.kind == TK_IDENT) {
            int t2;
            if (!gl_type_of_name(P->lex.tok.text, &t2)) {
                struct gl_block *blk;
                int cursor = 0;
                if (!sh->is300) {
                    gl_perr(P, "uniform blocks require "
                               "GLSL ES 3.00");
                    return 0;
                }
                if (sh->nblocks >= GL_MAXBLOCKS) {
                    gl_perr(P, "too many uniform blocks "
                               "(cap 8)");
                    return 0;
                }
                blk = &sh->blocks[sh->nblocks];
                memset(blk, 0, sizeof *blk);
                strncpy(blk->name, P->lex.tok.text, 63);
                blk->binding = layout_binding >= 0
                                   ? layout_binding : 0;
                gl_lex_next(&P->lex);
                if (!gl_expect(P, TK_LBRACE,
                               "'{' in uniform block"))
                    return 0;
                while (P->lex.tok.kind != TK_RBRACE &&
                       P->lex.tok.kind != TK_EOF) {
                    int mt, marr = 0, ml, mb;
                    char mname[64];
                    struct gl_sym *ms;
                    if (gl_tok_is(P, "layout")) {
                        if (!gl_parse_layout(P, &ml, &mb))
                            return 0;
                    }
                    while (gl_tok_is(P, "highp") ||
                           gl_tok_is(P, "mediump") ||
                           gl_tok_is(P, "lowp"))
                        gl_lex_next(&P->lex);
                    if (P->lex.tok.kind != TK_IDENT ||
                        !gl_type_of_name(P->lex.tok.text,
                                         &mt)) {
                        gl_perr(P, "expected member type "
                                   "in uniform block");
                        return 0;
                    }
                    if (gt_is_sampler(mt)) {
                        gl_perr(P, "samplers not allowed "
                                   "in uniform blocks");
                        return 0;
                    }
                    gl_lex_next(&P->lex);
                    if (P->lex.tok.kind != TK_IDENT) {
                        gl_perr(P, "expected member name "
                                   "in uniform block");
                        return 0;
                    }
                    strcpy(mname, P->lex.tok.text);
                    gl_lex_next(&P->lex);
                    if (gl_accept(P, TK_LBRACK)) {
                        if (P->lex.tok.kind == TK_INTLIT) {
                            marr = (int)P->lex.tok.ival;
                            gl_lex_next(&P->lex);
                        }
                        gl_expect(P, TK_RBRACK, "']'");
                    }
                    gl_expect(P, TK_SEMI, "';'");
                    if (blk->nmembers >= GL_MAXMEMBERS) {
                        gl_perr(P, "too many block "
                                   "members (cap 16)");
                        return 0;
                    }
                    {
                        int mi = blk->nmembers++;
                        strcpy(blk->members[mi].name, mname);
                        blk->members[mi].type = mt;
                        blk->members[mi].arrlen = marr;
                        blk->members[mi].offset =
                            gl_std140_place(mt, marr,
                                            &cursor);
                        blk->members[mi].slot = -1;
                    }
                    ms = gl_add_sym(sh, mname, mt, marr,
                                    SYM_UNIFORM, -1);
                    if (!ms) {
                        gl_perr(P, "too many symbols");
                        return 0;
                    }
                    ms->block = sh->nblocks;
                    ms->block_off =
                        blk->members[blk->nmembers - 1]
                            .offset;
                }
                gl_expect(P, TK_RBRACE, "'}'");
                blk->size = (cursor + 15) / 16 * 16;
                if (P->lex.tok.kind == TK_IDENT) {
                    struct gl_sym *is;
                    strncpy(blk->instance,
                            P->lex.tok.text, 63);
                    is = gl_add_sym(sh, blk->instance,
                                    GT(GT_VOID, 0), 0,
                                    SYM_BLOCKINST, -1);
                    if (is) {
                        is->block = sh->nblocks;
                        is->slot = -2; /* no slot */
                    }
                    gl_lex_next(&P->lex);
                }
                gl_expect(P, TK_SEMI, "';'");
                sh->nblocks++;
                continue;
            }
        }
        if (P->lex.tok.kind != TK_IDENT ||
            !gl_type_of_name(P->lex.tok.text, &type)) {
            gl_perr(P, "expected type at top level");
            return 0;
        }
        gl_lex_next(&P->lex);
        if (P->lex.tok.kind != TK_IDENT) {
            gl_perr(P, "expected name at top level");
            return 0;
        }
        {
            char name[64];
            strcpy(name, P->lex.tok.text);
            gl_lex_next(&P->lex);
            if (P->lex.tok.kind == TK_LPAREN) {
                /* function */
                struct gl_func *fn = gl_find_func(sh, name);
                int np = 0;
                if (!fn) {
                    if (sh->nfuncs >= GL_MAXFUNCS) {
                        gl_perr(P, "too many functions");
                        return 0;
                    }
                    fn = &sh->funcs[sh->nfuncs++];
                    memset(fn, 0, sizeof *fn);
                    strcpy(fn->name, name);
                }
                fn->rettype = type;
                gl_lex_next(&P->lex);
                if (gl_tok_is(P, "void")) {
                    gl_lex_next(&P->lex);
                } else if (P->lex.tok.kind != TK_RPAREN) {
                    for (;;) {
                        int dir = 0, pt;
                        for (;;) {
                            if (gl_tok_is(P, "in"))
                                dir = 0;
                            else if (gl_tok_is(P, "out"))
                                dir = 1;
                            else if (gl_tok_is(P, "inout"))
                                dir = 2;
                            else if (gl_tok_is(P, "const") ||
                                     gl_tok_is(P, "highp") ||
                                     gl_tok_is(P, "mediump") ||
                                     gl_tok_is(P, "lowp")) {
                            } else
                                break;
                            gl_lex_next(&P->lex);
                        }
                        if (P->lex.tok.kind != TK_IDENT ||
                            !gl_type_of_name(P->lex.tok.text,
                                             &pt)) {
                            gl_perr(P, "expected parameter "
                                       "type");
                            return 0;
                        }
                        gl_lex_next(&P->lex);
                        if (np >= GL_MAXPARAMS) {
                            gl_perr(P, "too many parameters "
                                       "(cap 8)");
                            return 0;
                        }
                        fn->ptype[np] = pt;
                        fn->pdir[np] = dir;
                        fn->parr[np] = 0;
                        fn->pname[np][0] = 0;
                        if (P->lex.tok.kind == TK_IDENT) {
                            strcpy(fn->pname[np],
                                   P->lex.tok.text);
                            gl_lex_next(&P->lex);
                        }
                        if (gl_accept(P, TK_LBRACK)) {
                            if (P->lex.tok.kind == TK_INTLIT) {
                                fn->parr[np] =
                                    (int)P->lex.tok.ival;
                                gl_lex_next(&P->lex);
                            }
                            gl_expect(P, TK_RBRACK, "']'");
                        }
                        np++;
                        if (!gl_accept(P, TK_COMMA))
                            break;
                    }
                }
                gl_expect(P, TK_RPAREN, "')'");
                fn->nparams = np;
                if (gl_accept(P, TK_SEMI))
                    continue; /* prototype */
                if (fn->defined) {
                    gl_perr(P, "function redefined");
                    return 0;
                }
                fn->body = gl_parse_block(P);
                fn->defined = 1;
                continue;
            }
            /* global variable(s) */
            for (;;) {
                int arrlen = 0;
                struct gl_sym *s;
                struct gl_node *init = 0;
                if (gl_accept(P, TK_LBRACK)) {
                    if (P->lex.tok.kind == TK_INTLIT) {
                        arrlen = (int)P->lex.tok.ival;
                        gl_lex_next(&P->lex);
                    } else if (P->lex.tok.kind == TK_RBRACK) {
                        arrlen = -1;
                    } else {
                        gl_perr(P, "array size must be a "
                                   "constant integer");
                        return 0;
                    }
                    gl_expect(P, TK_RBRACK, "']'");
                }
                if (gl_accept(P, TK_ASSIGN))
                    init = gl_parse_expr(P);
                if (kind == SYM_ATTR && !sh->is_vertex) {
                    gl_perr(P, "attribute only in vertex "
                               "shader");
                    return 0;
                }
                if (gt_is_sampler(type) &&
                    kind != SYM_UNIFORM) {
                    gl_perr(P, "sampler must be uniform");
                    return 0;
                }
                if (kind == SYM_FRAGOUT &&
                    GT_BASE(type) == GT_VOID) {
                    gl_perr(P, "fragment output must have "
                               "a numeric type");
                    return 0;
                }
                s = gl_add_sym(sh, name, type, arrlen, kind, -1);
                if (!s) {
                    gl_perr(P, "too many symbols");
                    return 0;
                }
                s->layout_loc = layout_loc;
                s->flat = flat;
                s->block = -1;
                if (init && gl_nginits < 64) {
                    gl_ginits[gl_nginits].sym =
                        (int)(s - sh->syms);
                    gl_ginits[gl_nginits].expr = init;
                    gl_nginits++;
                }
                (void)is_const;
                (void)line;
                if (!gl_accept(P, TK_COMMA))
                    break;
                if (P->lex.tok.kind != TK_IDENT) {
                    gl_perr(P, "expected variable name");
                    return 0;
                }
                strcpy(name, P->lex.tok.text);
                gl_lex_next(&P->lex);
            }
            gl_expect(P, TK_SEMI, "';'");
        }
    }
    if (P->lex.err[0] && !P->ast->err[0])
        gl_err_set(P->ast->err, (int)sizeof P->ast->err,
                   P->lex.err, P->lex.line);
    return P->ast->err[0] == 0;
}

/* ---- codegen ---- */
#define GL_GBASE 10000 /* operand >= this: global slot */
#define GL_MAXSLOTS 1024
struct gl_cg {
    struct gl_shader *sh;
    struct gl_ast *ast;
    char err[256];
    int scope;              /* current scope depth */
    int scope_sym0[32];     /* syms count at scope entry */
    int next_local;         /* next free local slot */
    int local_hwm[32];      /* next_local at scope entry */
    int temp_base;          /* temps start here */
    int next_temp;
    int frame_hwm;
    struct gl_func *curfn;
    int break_patches[64][32];
    int nbreak[64];
    int cont_patches[64][32];
    int ncont[64];
    int loop_depth;
    int ret_slot;           /* where return value goes */
};
static int gl_emit(struct gl_cg *G, int op, int dst, int a,
                   int b, int c)
{
    struct gl_shader *sh = G->sh;
    struct gl_insn *in;
    if (sh->ncode >= sh->capcode) {
        int nc = sh->capcode ? sh->capcode * 2 : 1024;
        sh->code = (struct gl_insn *)realloc(
            sh->code, (size_t)nc * sizeof(struct gl_insn));
        if (!sh->code) {
            gl_err_set(G->err, (int)sizeof G->err,
                       "out of memory", 0);
            return 0;
        }
        sh->capcode = nc;
    }
    in = &sh->code[sh->ncode];
    memset(in, 0, sizeof *in);
    in->op = op;
    in->dst = dst;
    in->a = a;
    in->b = b;
    in->c = c;
    return sh->ncode++;
}
static int gl_temp(struct gl_cg *G, int nslots)
{
    int t = G->next_temp;
    G->next_temp += nslots;
    if (G->next_temp > G->frame_hwm)
        G->frame_hwm = G->next_temp;
    if (G->next_temp >= GL_MAXSLOTS)
        gl_err_set(G->err, (int)sizeof G->err,
                   "shader too complex (slot cap)", 0);
    return t;
}
static void gl_cg_err(struct gl_cg *G, struct gl_node *nd,
                      const char *msg)
{
    gl_err_set(G->err, (int)sizeof G->err, msg,
               nd ? nd->line : 0);
}
static struct gl_sym *gl_lookup(struct gl_cg *G,
                                const char *name)
{
    struct gl_shader *sh = G->sh;
    int i;
    /* innermost scope wins: syms appended in order */
    for (i = sh->nsyms - 1; i >= 0; i--) {
        if (strcmp(sh->syms[i].name, name) == 0)
            return &sh->syms[i];
    }
    return 0;
}
static int gl_sym_operand(struct gl_sym *s)
{
    if (s->scope < 0)
        return GL_GBASE + s->slot;
    return s->slot;
}
static int gl_type_slots(struct gl_sym *s)
{
    int n = gt_nslots(s->type);
    if (s->arrlen > 0)
        n *= s->arrlen;
    return n;
}

/* forward */
static int gl_gen_expr(struct gl_cg *G, struct gl_node *nd,
                       int *out_type, int *out_arr);
static void gl_gen_stmt(struct gl_cg *G, struct gl_node *nd);
static int gl_gen_convert(struct gl_cg *G, int slot, int from,
                          int to, struct gl_node *nd);

/* coerce numeric scalar/vec: int<->float<->bool per comp */
static int gl_gen_convert(struct gl_cg *G, int slot, int from,
                          int to, struct gl_node *nd)
{
    int fb = GT_BASE(from), tb = GT_BASE(to);
    int t, in;
    if (fb == tb || gt_is_mat(from) || gt_is_mat(to))
        return slot;
    if (gt_is_sampler(from) || gt_is_sampler(to)) {
        gl_cg_err(G, nd, "cannot convert sampler");
        return slot;
    }
    t = gl_temp(G, 1);
    in = gl_emit(G, OP_CVT, t, slot, 0, 0);
    G->sh->code[in].imm[0] = tb == GT_FLOAT ? 0
                             : tb == GT_INT ? 1
                             : tb == GT_UINT ? 3 : 2;
    return t;
}
/* broadcast scalar slot to vec4 (all components) */
static int gl_broadcast(struct gl_cg *G, int slot)
{
    int t = gl_temp(G, 1);
    int in = gl_emit(G, OP_SWIZZLE, t, slot, 0, 0);
    G->sh->code[in].imm[0] = 0;
    G->sh->code[in].imm[1] = 0;
    G->sh->code[in].imm[2] = 0;
    G->sh->code[in].imm[3] = 0;
    return t;
}

/* lvalue descriptor */
struct gl_lv {
    int base;        /* operand of base slot */
    int dyn;         /* slot with dynamic index, or -1 */
    int dyn_scale;   /* slots per index step */
    int swz[4];
    int nswz;        /* 0 = whole value */
    int type;
    int arrlen;
    int sym;         /* symbol index or -1 */
};
static int gl_gen_lvalue(struct gl_cg *G, struct gl_node *nd,
                         struct gl_lv *lv);
static int gl_lv_load(struct gl_cg *G, struct gl_lv *lv,
                      struct gl_node *nd)
{
    int base = lv->base, t, i;
    if (lv->dyn >= 0) {
        /* dynamic slot addressing */
        if (lv->arrlen > 0 && lv->nswz == 0) {
            /* whole array element(s): copy out */
            int n = gt_nslots(lv->type);
            t = gl_temp(G, n);
            for (i = 0; i < n; i++) {
                int idx = gl_temp(G, 1);
                int in = gl_emit(G, OP_CONST, idx, 0, 0, 0);
                G->sh->code[in].fimm[0] = (float)i;
                gl_emit(G, OP_ADD, idx, lv->dyn, idx, 0);
                /* scale: dyn already scaled by caller */
                gl_emit(G, OP_LOADIDX, t + i, base, idx, 0);
            }
            return t;
        }
        t = gl_temp(G, 1);
        gl_emit(G, OP_LOADIDX, t, base, lv->dyn, 0);
        base = t;
    }
    if (lv->nswz == 1 && lv->swz[0] < 0) {
        t = gl_temp(G, 1);
        gl_emit(G, OP_EXTRACT, t, base, lv->dyn_scale, 0);
        return t;
    }
    if (lv->nswz) {
        int in;
        t = gl_temp(G, 1);
        in = gl_emit(G, OP_SWIZZLE, t, base, 0, 0);
        for (i = 0; i < 4; i++)
            G->sh->code[in].imm[i] =
                lv->swz[i < lv->nswz ? i : lv->nswz - 1];
        return t;
    }
    (void)nd;
    return base;
}
static void gl_lv_store(struct gl_cg *G, struct gl_lv *lv,
                        int val, struct gl_node *nd)
{
    int i;
    if (lv->nswz == 1 && lv->swz[0] < 0) {
        int cur = gl_temp(G, 1);
        if (lv->dyn >= 0)
            gl_emit(G, OP_LOADIDX, cur, lv->base, lv->dyn, 0);
        else
            gl_emit(G, OP_MOV, cur, lv->base, 0, 0);
        gl_emit(G, OP_INSERT, cur, cur, lv->dyn_scale, val);
        if (lv->dyn >= 0)
            gl_emit(G, OP_STOREIDX, lv->base, lv->dyn, cur, 0);
        else
            gl_emit(G, OP_MOV, lv->base, cur, 0, 0);
        return;
    }
    if (lv->nswz) {
        /* read-modify-write through swizzle mask */
        int cur = gl_temp(G, 1);
        int mask = gl_temp(G, 1);
        int spread = gl_temp(G, 1);
        int in;
        if (lv->dyn >= 0)
            gl_emit(G, OP_LOADIDX, cur, lv->base, lv->dyn, 0);
        else
            gl_emit(G, OP_MOV, cur, lv->base, 0, 0);
        in = gl_emit(G, OP_CONST, mask, 0, 0, 0);
        for (i = 0; i < 4; i++)
            G->sh->code[in].fimm[i] = 0;
        for (i = 0; i < lv->nswz; i++)
            G->sh->code[in].fimm[lv->swz[i]] = 1;
        /* spread val components to target positions */
        in = gl_emit(G, OP_CONST, spread, 0, 0, 0);
        for (i = 0; i < 4; i++)
            G->sh->code[in].fimm[i] = 0;
        for (i = 0; i < lv->nswz; i++) {
            int one = gl_temp(G, 1);
            int in2 = gl_emit(G, OP_SWIZZLE, one, val, 0, 0);
            int j;
            for (j = 0; j < 4; j++)
                G->sh->code[in2].imm[j] = i;
            in2 = gl_emit(G, OP_SWIZZLE, one, one, 0, 0);
            for (j = 0; j < 4; j++)
                G->sh->code[in2].imm[j] =
                    j == lv->swz[i] ? 0 : 1;
            /* zero others via mask trick: multiply by
               unit vector */
            {
                int unit = gl_temp(G, 1);
                int in3 = gl_emit(G, OP_CONST, unit, 0, 0, 0);
                for (j = 0; j < 4; j++)
                    G->sh->code[in3].fimm[j] =
                        j == lv->swz[i] ? 1.0f : 0.0f;
                gl_emit(G, OP_MUL, one, one, unit, 0);
            }
            gl_emit(G, OP_ADD, spread, spread, one, 0);
        }
        gl_emit(G, OP_SELECT, cur, spread, cur, mask);
        if (lv->dyn >= 0)
            gl_emit(G, OP_STOREIDX, lv->base, lv->dyn, cur, 0);
        else
            gl_emit(G, OP_MOV, lv->base, cur, 0, 0);
        return;
    }
    if (lv->dyn >= 0) {
        int n = gt_nslots(lv->type);
        if (lv->arrlen > 0)
            n = gt_nslots(lv->type);
        for (i = 0; i < n; i++) {
            int idx = gl_temp(G, 1);
            int in = gl_emit(G, OP_CONST, idx, 0, 0, 0);
            G->sh->code[in].fimm[0] = (float)i;
            gl_emit(G, OP_ADD, idx, lv->dyn, idx, 0);
            gl_emit(G, OP_STOREIDX, lv->base, idx, val + i, 0);
        }
        return;
    }
    {
        int n = gt_nslots(lv->type);
        if (lv->arrlen > 0)
            n *= lv->arrlen;
        for (i = 0; i < n; i++)
            gl_emit(G, OP_MOV, lv->base + i, val + i, 0, 0);
    }
    (void)nd;
}

static int gl_gen_lvalue(struct gl_cg *G, struct gl_node *nd,
                         struct gl_lv *lv)
{
    memset(lv, 0, sizeof *lv);
    lv->dyn = -1;
    lv->dyn_scale = 1;
    lv->sym = -1;
    if (nd->kind == ND_IDENT) {
        struct gl_sym *s = gl_lookup(G, nd->name);
        if (!s) {
            char m[128];
            snprintf(m, sizeof m, "undeclared identifier "
                     "'%s'", nd->name);
            gl_cg_err(G, nd, m);
            lv->base = gl_temp(G, 1);
            lv->type = GT(GT_FLOAT, 0);
            return 0;
        }
        nd->sym = (int)(s - G->sh->syms);
        lv->sym = nd->sym;
        lv->base = gl_sym_operand(s);
        lv->type = s->type;
        lv->arrlen = s->arrlen;
        if (s->kind == SYM_CONST) {
            /* const assignment caught by caller checks */
        }
        return 1;
    }
    if (nd->kind == ND_SWIZZLE) {
        int i, j;
        if (!gl_gen_lvalue(G, nd->a, lv))
            return 0;
        if (lv->nswz) {
            /* compose swizzles */
            int old[4];
            memcpy(old, lv->swz, sizeof old);
            for (i = 0; i < nd->nswz; i++)
                lv->swz[i] = old[nd->swz[i]];
        } else {
            for (i = 0; i < nd->nswz; i++)
                lv->swz[i] = nd->swz[i];
        }
        lv->nswz = nd->nswz;
        /* duplicate components not writable */
        for (i = 0; i < lv->nswz; i++)
            for (j = i + 1; j < lv->nswz; j++)
                if (lv->swz[i] == lv->swz[j])
                    gl_cg_err(G, nd, "l-value swizzle has "
                              "duplicate components");
        lv->type = GT(GT_BASE(lv->type),
                      lv->nswz == 1 ? 0 : lv->nswz - 1);
        lv->arrlen = 0;
        return 1;
    }
    if (nd->kind == ND_INDEX) {
        int itype, iarr, islot;
        int mark = G->next_temp;
        if (!gl_gen_lvalue(G, nd->a, lv))
            return 0;
        islot = gl_gen_expr(G, nd->b, &itype, &iarr);
        if (GT_BASE(itype) != GT_INT)
            islot = gl_gen_convert(G, islot, itype,
                                   GT(GT_INT, 0), nd);
        if (lv->arrlen > 0) {
            /* array element */
            int eslots = gt_nslots(lv->type);
            int scaled = gl_temp(G, 1);
            int in = gl_emit(G, OP_CONST, scaled, 0, 0, 0);
            G->sh->code[in].fimm[0] = (float)eslots;
            gl_emit(G, OP_MUL, scaled, islot, scaled, 0);
            if (lv->dyn >= 0)
                gl_emit(G, OP_ADD, scaled, lv->dyn, scaled, 0);
            lv->dyn = scaled;
            lv->arrlen = 0;
            return 1;
        }
        if (gt_is_mat(lv->type)) {
            int dim = GT_SHAPE(lv->type) == 4 ? 2
                      : GT_SHAPE(lv->type) == 5 ? 3 : 4;
            if (lv->dyn >= 0)
                gl_emit(G, OP_ADD, islot, lv->dyn, islot, 0);
            lv->dyn = islot;
            lv->type = GT(GT_FLOAT, dim - 1);
            return 1;
        }
        if (gt_is_vec(lv->type) && lv->nswz == 0) {
            /* dynamic component: represent as swizzle
               with dyn component index via OP_EXTRACT /
               OP_INSERT path: encode nswz=1, swz[0]=-1
               and dyncomp in dyn_scale slot */
            lv->nswz = 1;
            lv->swz[0] = -1;
            lv->dyn_scale = islot; /* holds index slot */
            lv->type = GT(GT_BASE(lv->type), 0);
            return 1;
        }
        gl_cg_err(G, nd, "indexing non-array/non-matrix");
        (void)mark;
        return 0;
    }
    if (nd->kind == ND_MEMBER) {
        struct gl_sym *inst = 0, *mem = 0;
        int i;
        if (nd->a->kind == ND_IDENT)
            inst = gl_lookup(G, nd->a->name);
        if (!inst || inst->kind != SYM_BLOCKINST) {
            gl_cg_err(G, nd, "member access on non-block "
                      "value (structs not supported)");
            lv->base = gl_temp(G, 1);
            lv->type = GT(GT_FLOAT, 0);
            return 0;
        }
        for (i = 0; i < G->sh->nsyms; i++) {
            struct gl_sym *m = &G->sh->syms[i];
            if (m->scope < 0 && m->block == inst->block &&
                m->kind == SYM_UNIFORM &&
                strcmp(m->name, nd->name) == 0)
                mem = m;
        }
        if (!mem) {
            char m[128];
            snprintf(m, sizeof m, "no member '%s' in "
                     "uniform block", nd->name);
            gl_cg_err(G, nd, m);
            lv->base = gl_temp(G, 1);
            lv->type = GT(GT_FLOAT, 0);
            return 0;
        }
        lv->sym = (int)(mem - G->sh->syms);
        lv->base = gl_sym_operand(mem);
        lv->type = mem->type;
        lv->arrlen = mem->arrlen;
        return 1;
    }
    gl_cg_err(G, nd, "not an l-value");
    lv->base = gl_temp(G, 1);
    lv->type = GT(GT_FLOAT, 0);
    return 0;
}

/* unify two numeric operand types for a binary op;
   returns result type, converts slots in place */
static int gl_unify(struct gl_cg *G, int *sa, int ta,
                    int *sb, int tb, struct gl_node *nd)
{
    int ba = GT_BASE(ta), bb = GT_BASE(tb);
    int rb = ba == GT_FLOAT || bb == GT_FLOAT ? GT_FLOAT
             : ba == GT_UINT || bb == GT_UINT ? GT_UINT
             : ba == GT_INT || bb == GT_INT ? GT_INT
             : GT_BOOL;
    int shape;
    if (gt_is_mat(ta) || gt_is_mat(tb))
        return ta; /* caller handles matrices */
    shape = GT_SHAPE(ta) > GT_SHAPE(tb) ? GT_SHAPE(ta)
                                        : GT_SHAPE(tb);
    if (ba != rb)
        *sa = gl_gen_convert(G, *sa, ta, GT(rb, GT_SHAPE(ta)),
                             nd);
    if (bb != rb)
        *sb = gl_gen_convert(G, *sb, tb, GT(rb, GT_SHAPE(tb)),
                             nd);
    if (GT_SHAPE(ta) == 0 && shape > 0)
        *sa = gl_broadcast(G, *sa);
    if (GT_SHAPE(tb) == 0 && shape > 0)
        *sb = gl_broadcast(G, *sb);
    return GT(rb, shape);
}

static int gl_gen_binop(struct gl_cg *G, struct gl_node *nd,
                        int *out_type)
{
    int ta, tb, aa, ab, sa, sb, t, op;
    sa = gl_gen_expr(G, nd->a, &ta, &aa);
    sb = gl_gen_expr(G, nd->b, &tb, &ab);
    if (aa > 0 || ab > 0) {
        gl_cg_err(G, nd, "array in binary operation");
        *out_type = GT(GT_FLOAT, 0);
        return gl_temp(G, 1);
    }
    /* matrix arithmetic */
    if (gt_is_mat(ta) || gt_is_mat(tb)) {
        int dim, nslots;
        if (nd->op == TK_STAR) {
            if (gt_is_mat(ta) && gt_is_vec(tb)) {
                dim = GT_SHAPE(ta) == 4 ? 2
                      : GT_SHAPE(ta) == 5 ? 3 : 4;
                t = gl_temp(G, 1);
                {
                    int in = gl_emit(G, OP_MATVEC, t, sa, sb, 0);
                    G->sh->code[in].imm[0] = dim;
                }
                *out_type = GT(GT_FLOAT, dim - 1);
                return t;
            }
            if (gt_is_vec(ta) && gt_is_mat(tb)) {
                dim = GT_SHAPE(tb) == 4 ? 2
                      : GT_SHAPE(tb) == 5 ? 3 : 4;
                t = gl_temp(G, 1);
                {
                    int in = gl_emit(G, OP_VECMAT, t, sa, sb, 0);
                    G->sh->code[in].imm[0] = dim;
                }
                *out_type = GT(GT_FLOAT, dim - 1);
                return t;
            }
            if (gt_is_mat(ta) && gt_is_mat(tb)) {
                if (ta != tb)
                    gl_cg_err(G, nd, "matrix size mismatch");
                dim = GT_SHAPE(ta) == 4 ? 2
                      : GT_SHAPE(ta) == 5 ? 3 : 4;
                nslots = gt_nslots(ta);
                t = gl_temp(G, nslots);
                {
                    int in = gl_emit(G, OP_MATMAT, t, sa, sb, 0);
                    G->sh->code[in].imm[0] = dim;
                }
                *out_type = ta;
                return t;
            }
            if (gt_is_mat(ta) && GT_SHAPE(tb) == 0) {
                int i;
                sb = gl_broadcast(G, sb);
                nslots = gt_nslots(ta);
                t = gl_temp(G, nslots);
                for (i = 0; i < nslots; i++)
                    gl_emit(G, OP_MUL, t + i, sa + i, sb, 0);
                *out_type = ta;
                return t;
            }
            if (GT_SHAPE(ta) == 0 && gt_is_mat(tb)) {
                int i;
                sa = gl_broadcast(G, sa);
                nslots = gt_nslots(tb);
                t = gl_temp(G, nslots);
                for (i = 0; i < nslots; i++)
                    gl_emit(G, OP_MUL, t + i, sa, sb + i, 0);
                *out_type = tb;
                return t;
            }
        }
        if ((nd->op == TK_PLUS || nd->op == TK_MINUS) &&
            ta == tb && gt_is_mat(ta)) {
            int i;
            nslots = gt_nslots(ta);
            t = gl_temp(G, nslots);
            for (i = 0; i < nslots; i++)
                gl_emit(G, nd->op == TK_PLUS ? OP_ADD : OP_SUB,
                        t + i, sa + i, sb + i, 0);
            *out_type = ta;
            return t;
        }
        if (nd->op == TK_SLASH && gt_is_mat(ta) &&
            GT_SHAPE(tb) == 0) {
            int i;
            sb = gl_broadcast(G, sb);
            nslots = gt_nslots(ta);
            t = gl_temp(G, nslots);
            for (i = 0; i < nslots; i++)
                gl_emit(G, OP_DIV, t + i, sa + i, sb, 0);
            *out_type = ta;
            return t;
        }
        gl_cg_err(G, nd, "unsupported matrix operation");
        *out_type = GT(GT_FLOAT, 0);
        return gl_temp(G, 1);
    }
    /* bitwise + shifts (int/uint only) */
    if (nd->op == TK_AMP || nd->op == TK_PIPE ||
        nd->op == TK_CARET || nd->op == TK_SHL ||
        nd->op == TK_SHR) {
        int rt, bop;
        if (GT_BASE(ta) == GT_FLOAT ||
            GT_BASE(tb) == GT_FLOAT)
            gl_cg_err(G, nd, "bitwise operation on float");
        if (nd->op == TK_SHL || nd->op == TK_SHR) {
            /* result type = left type; shift count scalar */
            rt = ta;
            if (GT_SHAPE(tb) == 0 && GT_SHAPE(ta) > 0)
                sb = gl_broadcast(G, sb);
        } else
            rt = gl_unify(G, &sa, ta, &sb, tb, nd);
        bop = nd->op == TK_AMP ? OP_BITAND
              : nd->op == TK_PIPE ? OP_BITOR
              : nd->op == TK_CARET ? OP_BITXOR
              : nd->op == TK_SHL ? OP_SHL : OP_SHR;
        t = gl_temp(G, 1);
        gl_emit(G, bop, t, sa, sb, 0);
        *out_type = rt;
        return t;
    }
    /* logical */
    if (nd->op == TK_ANDAND || nd->op == TK_OROR) {
        t = gl_temp(G, 1);
        gl_emit(G, nd->op == TK_ANDAND ? OP_AND : OP_OR,
                t, sa, sb, 0);
        *out_type = GT(GT_BOOL, 0);
        return t;
    }
    {
        int rt = gl_unify(G, &sa, ta, &sb, tb, nd);
        switch (nd->op) {
        case TK_PLUS: op = OP_ADD; break;
        case TK_MINUS: op = OP_SUB; break;
        case TK_STAR: op = OP_MUL; break;
        case TK_SLASH:
            op = GT_BASE(rt) == GT_FLOAT ? OP_DIV : OP_IDIV;
            break;
        case TK_PERCENT:
            op = GT_BASE(rt) == GT_FLOAT ? OP_MOD : OP_IMOD;
            break;
        case TK_LT: op = OP_CMPLT; break;
        case TK_LE: op = OP_CMPLE; break;
        case TK_GT: op = OP_CMPGT; break;
        case TK_GE: op = OP_CMPGE; break;
        case TK_EQ: op = OP_CMPEQ; break;
        case TK_NE: op = OP_CMPNE; break;
        default: op = OP_ADD; break;
        }
        t = gl_temp(G, 1);
        gl_emit(G, op, t, sa, sb, 0);
        if (op >= OP_CMPLT && op <= OP_CMPNE) {
            /* scalar comparison of vectors is illegal in
               GLSL (use lessThan etc); allow vec compare
               producing bvec, scalar when both scalar */
            *out_type = GT(GT_BOOL, GT_SHAPE(rt));
        } else
            *out_type = rt;
        return t;
    }
}

/* constructor: gather components from args */
static int gl_gen_ctor(struct gl_cg *G, struct gl_node *nd,
                       int type, int *out_type)
{
    struct gl_node *a;
    int slots[16], comps[16], n = 0;
    int want = gt_ncomp(type);
    int t, i;
    *out_type = type;
    for (a = nd->a; a; a = a->next) {
        int at, aarr, s = gl_gen_expr(G, a, &at, &aarr);
        int nc = gt_ncomp(at), j;
        if (aarr > 0)
            gl_cg_err(G, nd, "array in constructor");
        if (gt_is_mat(at)) {
            /* matrix arg contributes column-major comps */
            int dim = GT_SHAPE(at) == 4 ? 2
                      : GT_SHAPE(at) == 5 ? 3 : 4;
            int col, row;
            for (col = 0; col < dim; col++)
                for (row = 0; row < dim; row++) {
                    if (n < 16) {
                        slots[n] = s + col;
                        comps[n] = row;
                        n++;
                    }
                }
            continue;
        }
        for (j = 0; j < nc && n < 16; j++) {
            slots[n] = s;
            comps[n] = j;
            n++;
        }
    }
    if (n == 1 && want > 1 && !gt_is_mat(type)) {
        /* scalar splat */
        t = gl_temp(G, 1);
        {
            int in = gl_emit(G, OP_SWIZZLE, t, slots[0], 0, 0);
            for (i = 0; i < 4; i++)
                G->sh->code[in].imm[i] = comps[0];
        }
        if (GT_BASE(type) != GT_FLOAT)
            t = gl_gen_convert(G, t, GT(GT_FLOAT, 3), type, nd);
        return t;
    }
    if (gt_is_mat(type)) {
        int dim = GT_SHAPE(type) == 4 ? 2
                  : GT_SHAPE(type) == 5 ? 3 : 4;
        t = gl_temp(G, dim);
        if (n == 1) {
            /* diagonal */
            for (i = 0; i < dim; i++) {
                int in = gl_emit(G, OP_CONST, t + i, 0, 0, 0);
                int j;
                for (j = 0; j < 4; j++)
                    G->sh->code[in].fimm[j] = 0;
            }
            for (i = 0; i < dim; i++) {
                int one = gl_temp(G, 1);
                int in = gl_emit(G, OP_SWIZZLE, one,
                                 slots[0], 0, 0);
                int j;
                for (j = 0; j < 4; j++)
                    G->sh->code[in].imm[j] = comps[0];
                in = gl_emit(G, OP_SWIZZLE, one, one, 0, 0);
                for (j = 0; j < 4; j++)
                    G->sh->code[in].imm[j] = j == i ? 0 : 1;
                {
                    int unit = gl_temp(G, 1);
                    int in3 = gl_emit(G, OP_CONST, unit, 0, 0, 0);
                    for (j = 0; j < 4; j++)
                        G->sh->code[in3].fimm[j] =
                            j == i ? 1.0f : 0.0f;
                    gl_emit(G, OP_MUL, one, one, unit, 0);
                }
                gl_emit(G, OP_ADD, t + i, t + i, one, 0);
            }
            return t;
        }
        /* column-major fill, identity beyond provided */
        {
            int col, row, k = 0;
            for (col = 0; col < dim; col++) {
                int in = gl_emit(G, OP_CONST, t + col, 0, 0, 0);
                int j;
                for (j = 0; j < 4; j++)
                    G->sh->code[in].fimm[j] =
                        (j == col && k >= n) ? 1.0f : 0.0f;
                for (row = 0; row < dim; row++, k++) {
                    if (k < n) {
                        int one = gl_temp(G, 1);
                        int in2 = gl_emit(G, OP_SWIZZLE, one,
                                          slots[k], 0, 0);
                        for (j = 0; j < 4; j++)
                            G->sh->code[in2].imm[j] = comps[k];
                        in2 = gl_emit(G, OP_SWIZZLE, one, one,
                                      0, 0);
                        for (j = 0; j < 4; j++)
                            G->sh->code[in2].imm[j] =
                                j == row ? 0 : 1;
                        {
                            int unit = gl_temp(G, 1);
                            int in3 = gl_emit(G, OP_CONST, unit,
                                              0, 0, 0);
                            for (j = 0; j < 4; j++)
                                G->sh->code[in3].fimm[j] =
                                    j == row ? 1.0f : 0.0f;
                            gl_emit(G, OP_MUL, one, one, unit, 0);
                        }
                        gl_emit(G, OP_ADD, t + col, t + col,
                                one, 0);
                    }
                }
            }
        }
        return t;
    }
    if (n < want) {
        gl_cg_err(G, nd, "not enough components in "
                  "constructor");
    }
    t = gl_temp(G, 1);
    {
        int in = gl_emit(G, OP_GATHER, t, 0, 0, 0);
        /* gather sources encoded in following NOPs:
           imm = slot, fimm[0] = component */
        G->sh->code[in].imm[0] = want;
        for (i = 0; i < want; i++) {
            int k = i < n ? i : n - 1;
            int in2 = gl_emit(G, OP_NOP, slots[k], 0, 0, 0);
            G->sh->code[in2].imm[0] = comps[k];
        }
    }
    if (GT_BASE(type) != GT_FLOAT)
        t = gl_gen_convert(G, t, GT(GT_FLOAT, GT_SHAPE(type)),
                           type, nd);
    return t;
}

struct gl_builtin {
    const char *name;
    int id;
    int nargs;      /* -1 = 1 or 2 */
    int kind;       /* 0 genType 1 float-only 2 compare
                       3 bool-vec query 4 matrixCompMult
                       5 length/distance/dot-ish scalar */
};
static const struct gl_builtin gl_builtins[] = {
    { "radians", BI_RADIANS, 1, 0 },
    { "degrees", BI_DEGREES, 1, 0 },
    { "sin", BI_SIN, 1, 0 }, { "cos", BI_COS, 1, 0 },
    { "tan", BI_TAN, 1, 0 }, { "asin", BI_ASIN, 1, 0 },
    { "acos", BI_ACOS, 1, 0 }, { "atan", BI_ATAN1, -1, 0 },
    { "pow", BI_POW, 2, 0 }, { "exp", BI_EXP, 1, 0 },
    { "log", BI_LOG, 1, 0 }, { "exp2", BI_EXP2, 1, 0 },
    { "log2", BI_LOG2, 1, 0 }, { "sqrt", BI_SQRT, 1, 0 },
    { "inversesqrt", BI_INVSQRT, 1, 0 },
    { "abs", BI_ABS, 1, 0 }, { "sign", BI_SIGN, 1, 0 },
    { "floor", BI_FLOOR, 1, 0 }, { "ceil", BI_CEIL, 1, 0 },
    { "fract", BI_FRACT, 1, 0 }, { "mod", BI_MOD, 2, 0 },
    { "min", BI_MIN, 2, 0 }, { "max", BI_MAX, 2, 0 },
    { "clamp", BI_CLAMP, 3, 0 }, { "mix", BI_MIX, 3, 0 },
    { "step", BI_STEP, 2, 0 },
    { "smoothstep", BI_SMOOTHSTEP, 3, 0 },
    { "length", BI_LENGTH, 1, 5 },
    { "distance", BI_DISTANCE, 2, 5 },
    { "dot", BI_DOT, 2, 5 },
    { "cross", BI_CROSS, 2, 0 },
    { "normalize", BI_NORMALIZE, 1, 0 },
    { "reflect", BI_REFLECT, 2, 0 },
    { "matrixCompMult", BI_MATRIXCOMP, 2, 4 },
    { "lessThan", BI_LESSTHAN, 2, 2 },
    { "lessThanEqual", BI_LESSTHANEQ, 2, 2 },
    { "greaterThan", BI_GREATERTHAN, 2, 2 },
    { "greaterThanEqual", BI_GREATERTHANEQ, 2, 2 },
    { "equal", BI_EQUAL, 2, 2 },
    { "notEqual", BI_NOTEQUAL, 2, 2 },
    { "any", BI_ANY, 1, 3 }, { "all", BI_ALL, 1, 3 },
    { "not", BI_NOTB, 1, 3 },
    /* ES 3.00 additions; kind 6 = keep arg base type */
    { "trunc", BI_TRUNC, 1, 0 },
    { "round", BI_ROUND, 1, 0 },
    { "roundEven", BI_ROUND, 1, 0 },
    { "isnan", BI_ISNAN, 1, 7 },
    { "isinf", BI_ISINF, 1, 7 },
    { "floatBitsToInt", BI_F2I, 1, 8 },
    { "floatBitsToUint", BI_F2U, 1, 9 },
    { "intBitsToFloat", BI_I2F, 1, 10 },
    { "uintBitsToFloat", BI_U2F, 1, 10 },
    { "bitCount", BI_BITCOUNT, 1, 11 },
    { "findLSB", BI_FINDLSB, 1, 11 },
    { "findMSB", BI_FINDMSB, 1, 11 },
    { 0, 0, 0, 0 }
};

static int gl_gen_call(struct gl_cg *G, struct gl_node *nd,
                       int *out_type, int *out_arr)
{
    int type, i;
    *out_arr = 0;
    if (gl_type_of_name(nd->name, &type))
        return gl_gen_ctor(G, nd, type, out_type);
    if (strcmp(nd->name, "dFdx") == 0 ||
        strcmp(nd->name, "dFdy") == 0 ||
        strcmp(nd->name, "fwidth") == 0 ||
        strcmp(nd->name, "dFdxCoarse") == 0 ||
        strcmp(nd->name, "dFdyCoarse") == 0 ||
        strcmp(nd->name, "fwidthCoarse") == 0 ||
        strcmp(nd->name, "dFdxFine") == 0 ||
        strcmp(nd->name, "dFdyFine") == 0 ||
        strcmp(nd->name, "fwidthFine") == 0) {
        gl_cg_err(G, nd, "derivatives (dFdx/dFdy/fwidth) "
                  "not supported in this GLSL subset");
        *out_type = GT(GT_FLOAT, 0);
        return gl_temp(G, 1);
    }
    if (strcmp(nd->name, "texture2D") == 0 ||
        strcmp(nd->name, "texture2DProj") == 0 ||
        strcmp(nd->name, "texture") == 0 ||
        strcmp(nd->name, "textureProj") == 0 ||
        strcmp(nd->name, "textureLod") == 0 ||
        strcmp(nd->name, "texelFetch") == 0 ||
        strcmp(nd->name, "textureSize") == 0) {
        struct gl_node *a0 = nd->a;
        struct gl_node *a1 = a0 ? a0->next : 0;
        struct gl_node *a2 = a1 ? a1->next : 0;
        int t0, t1, aa, s0, s1, s2 = 0, t, mode;
        int is300name = strcmp(nd->name, "texture2D") != 0 &&
                        strcmp(nd->name,
                               "texture2DProj") != 0;
        if (!a0 || !a1) {
            gl_cg_err(G, nd, "texture function needs at "
                      "least 2 arguments");
            *out_type = GT(GT_FLOAT, 3);
            return gl_temp(G, 1);
        }
        if (is300name && !G->sh->is300)
            gl_cg_err(G, nd, "texture()/texelFetch()/"
                      "textureSize() require GLSL ES 3.00");
        if (!is300name && G->sh->is300)
            gl_cg_err(G, nd, "texture2D not available in "
                      "GLSL ES 3.00; use texture()");
        s0 = gl_gen_expr(G, a0, &t0, &aa);
        s1 = gl_gen_expr(G, a1, &t1, &aa);
        if (!gt_is_sampler(t0))
            gl_cg_err(G, nd, "first argument must be a "
                      "sampler");
        mode = 0;
        if (strcmp(nd->name, "texture2DProj") == 0 ||
            strcmp(nd->name, "textureProj") == 0)
            mode = 1;
        else if (strcmp(nd->name, "textureLod") == 0)
            mode = 2;
        else if (strcmp(nd->name, "texelFetch") == 0)
            mode = 3;
        else if (strcmp(nd->name, "textureSize") == 0)
            mode = 4;
        if (a2) {
            int t2;
            s2 = gl_gen_expr(G, a2, &t2, &aa);
            if (mode == 0)
                mode = 5; /* texture() with bias */
        }
        t = gl_temp(G, 1);
        {
            int in = gl_emit(G, OP_TEX, t, s1, s2, 0);
            /* sampler slot recorded; unit resolved at
               draw time from the uniform value there.
               imm[1] = mode, imm[2] = sampler base. */
            G->sh->code[in].imm[0] = s0;
            G->sh->code[in].imm[1] = mode;
            G->sh->code[in].imm[2] = GT_BASE(t0);
        }
        if (mode == 4)
            *out_type = GT(GT_INT,
                           gt_sampler_is_3d(t0) ? 2 : 1);
        else
            *out_type = GT(gt_sampler_result_base(t0), 3);
        return t;
    }
    for (i = 0; gl_builtins[i].name; i++) {
        const struct gl_builtin *B = &gl_builtins[i];
        struct gl_node *a;
        int args[3], atypes[3], na = 0, t, in;
        if (strcmp(nd->name, B->name) != 0)
            continue;
        for (a = nd->a; a && na < 3; a = a->next) {
            int aa;
            args[na] = gl_gen_expr(G, a, &atypes[na], &aa);
            na++;
        }
        if (B->nargs > 0 && na != B->nargs)
            gl_cg_err(G, nd, "wrong argument count");
        if (B->kind == 4) { /* matrixCompMult */
            int n = gt_nslots(atypes[0]), j;
            t = gl_temp(G, n);
            for (j = 0; j < n; j++)
                gl_emit(G, OP_MUL, t + j, args[0] + j,
                        args[1] + j, 0);
            *out_type = atypes[0];
            return t;
        }
        /* unify numeric args to float, broadcast scalars
           to the widest shape */
        {
            int shape = 0, j;
            for (j = 0; j < na; j++)
                if (GT_SHAPE(atypes[j]) > shape)
                    shape = GT_SHAPE(atypes[j]);
            for (j = 0; j < na; j++) {
                if (GT_BASE(atypes[j]) != GT_FLOAT &&
                    B->kind != 2 && B->kind != 3 &&
                    B->kind < 6)
                    args[j] = gl_gen_convert(
                        G, args[j], atypes[j],
                        GT(GT_FLOAT, GT_SHAPE(atypes[j])), nd);
                if (GT_SHAPE(atypes[j]) == 0 && shape > 0 &&
                    B->kind != 3)
                    args[j] = gl_broadcast(G, args[j]);
            }
            t = gl_temp(G, 1);
            in = gl_emit(G, OP_BUILTIN, t, args[0],
                         na > 1 ? args[1] : 0,
                         na > 2 ? args[2] : 0);
            G->sh->code[in].imm[0] =
                (B->id == BI_ATAN1 && na == 2) ? BI_ATAN2
                                               : B->id;
            if (B->kind == 2)
                *out_type = GT(GT_BOOL, shape);
            else if (B->kind == 7)
                *out_type = GT(GT_BOOL, shape);
            else if (B->kind == 8)
                *out_type = GT(GT_INT, shape);
            else if (B->kind == 9)
                *out_type = GT(GT_UINT, shape);
            else if (B->kind == 10)
                *out_type = GT(GT_FLOAT, shape);
            else if (B->kind == 11)
                *out_type = GT(GT_INT, shape);
            else if (B->kind == 3)
                *out_type = strcmp(B->name, "not") == 0
                                ? atypes[0]
                                : GT(GT_BOOL, 0);
            else if (B->kind == 5)
                *out_type = GT(GT_FLOAT, 0);
            else
                *out_type = GT(GT_FLOAT, shape);
            return t;
        }
    }
    /* user function */
    {
        struct gl_func *fn = gl_find_func(G->sh, nd->name);
        struct gl_node *a;
        int arg_slots[GL_MAXPARAMS], arg_types[GL_MAXPARAMS];
        int na = 0, base, t, in, j;
        struct gl_lv lvs[GL_MAXPARAMS];
        int has_lv[GL_MAXPARAMS];
        if (!fn || !fn->defined) {
            char m[128];
            snprintf(m, sizeof m, "unknown function '%s'",
                     nd->name);
            gl_cg_err(G, nd, m);
            *out_type = GT(GT_FLOAT, 0);
            return gl_temp(G, 1);
        }
        if (fn == G->curfn)
            gl_cg_err(G, nd, "recursion not supported");
        for (a = nd->a; a && na < GL_MAXPARAMS;
             a = a->next) {
            int aa;
            has_lv[na] = 0;
            if (fn->pdir[na] != 0) {
                if (gl_gen_lvalue(G, a, &lvs[na]))
                    has_lv[na] = 1;
            }
            arg_slots[na] =
                gl_gen_expr(G, a, &arg_types[na], &aa);
            na++;
        }
        if (na != fn->nparams)
            gl_cg_err(G, nd, "wrong argument count");
        /* stage args into a fresh frame area above temps */
        base = gl_temp(G, 64);
        {
            int off = 0;
            for (j = 0; j < na; j++) {
                int n = gt_nslots(fn->ptype[j]);
                int s = arg_slots[j], k;
                if (GT_BASE(arg_types[j]) !=
                        GT_BASE(fn->ptype[j]) &&
                    !gt_is_mat(fn->ptype[j]))
                    s = gl_gen_convert(G, s, arg_types[j],
                                       fn->ptype[j], nd);
                for (k = 0; k < n; k++)
                    gl_emit(G, OP_MOV, base + off + k, s + k,
                            0, 0);
                off += n;
            }
            /* return slot right after params area (64) */
            in = gl_emit(G, OP_CALL, base, 0, 0, 0);
            G->sh->code[in].imm[0] =
                (int)(fn - G->sh->funcs);
            /* copy out/inout back */
            off = 0;
            for (j = 0; j < na; j++) {
                int n = gt_nslots(fn->ptype[j]);
                if (fn->pdir[j] != 0 && has_lv[j]) {
                    int tmp = gl_temp(G, n), k;
                    for (k = 0; k < n; k++)
                        gl_emit(G, OP_MOV, tmp + k,
                                base + off + k, 0, 0);
                    gl_lv_store(G, &lvs[j], tmp, nd);
                }
                off += n;
            }
        }
        t = gl_temp(G, gt_nslots(fn->rettype));
        if (fn->rettype != GT(GT_VOID, 0)) {
            int n = gt_nslots(fn->rettype), k;
            for (k = 0; k < n; k++)
                gl_emit(G, OP_MOV, t + k, base + 60 + k, 0, 0);
        }
        *out_type = fn->rettype;
        return t;
    }
}

static int gl_gen_expr(struct gl_cg *G, struct gl_node *nd,
                       int *out_type, int *out_arr)
{
    int mark = G->next_temp;
    int slot;
    *out_arr = 0;
    switch (nd->kind) {
    case ND_NUM: {
        int in;
        slot = gl_temp(G, 1);
        in = gl_emit(G, OP_CONST, slot, 0, 0, 0);
        G->sh->code[in].fimm[0] = (float)nd->fval;
        G->sh->code[in].fimm[1] = (float)nd->fval;
        G->sh->code[in].fimm[2] = (float)nd->fval;
        G->sh->code[in].fimm[3] = (float)nd->fval;
        *out_type = nd->type;
        return slot;
    }
    case ND_IDENT:
    case ND_SWIZZLE:
    case ND_MEMBER:
    case ND_INDEX: {
        struct gl_lv lv;
        gl_gen_lvalue(G, nd, &lv);
        *out_type = lv.type;
        *out_arr = lv.arrlen;
        if (lv.arrlen > 0 && lv.dyn < 0 && lv.nswz == 0)
            return lv.base; /* whole array: address only */
        slot = gl_lv_load(G, &lv, nd);
        /* copy to a temp so callers may overwrite */
        if (slot < G->temp_base && lv.nswz == 0 &&
            lv.dyn < 0) {
            int n = gt_nslots(lv.type), i;
            int t = gl_temp(G, n);
            for (i = 0; i < n; i++)
                gl_emit(G, OP_MOV, t + i, slot + i, 0, 0);
            slot = t;
        }
        return slot;
    }
    case ND_BINOP:
        return gl_gen_binop(G, nd, out_type);
    case ND_UNOP: {
        int at, aa, s = gl_gen_expr(G, nd->a, &at, &aa);
        if (nd->op == TK_INC || nd->op == TK_DEC) {
            struct gl_lv lv;
            int one, t;
            gl_gen_lvalue(G, nd->a, &lv);
            one = gl_temp(G, 1);
            {
                int in = gl_emit(G, OP_CONST, one, 0, 0, 0);
                G->sh->code[in].fimm[0] = 1;
                G->sh->code[in].fimm[1] = 1;
                G->sh->code[in].fimm[2] = 1;
                G->sh->code[in].fimm[3] = 1;
            }
            t = gl_temp(G, 1);
            gl_emit(G, nd->op == TK_INC ? OP_ADD : OP_SUB,
                    t, s, one, 0);
            gl_lv_store(G, &lv, t, nd);
            *out_type = at;
            return t;
        }
        if (nd->op == TK_PLUS) {
            *out_type = at;
            return s;
        }
        slot = gl_temp(G, gt_nslots(at));
        if (nd->op == TK_BANG)
            gl_emit(G, OP_NOT, slot, s, 0, 0);
        else if (nd->op == TK_TILDE)
            gl_emit(G, OP_BITNOT, slot, s, 0, 0);
        else {
            int i, n = gt_nslots(at);
            for (i = 0; i < n; i++)
                gl_emit(G, OP_NEG, slot + i, s + i, 0, 0);
        }
        *out_type = nd->op == TK_BANG ? GT(GT_BOOL,
                                           GT_SHAPE(at))
                                      : at;
        if (nd->op == TK_TILDE &&
            GT_BASE(at) == GT_FLOAT)
            gl_cg_err(G, nd, "'~' on float");
        return slot;
    }
    case ND_POSTINC: {
        int at, aa, s = gl_gen_expr(G, nd->a, &at, &aa);
        struct gl_lv lv;
        int one, t, old = gl_temp(G, 1);
        gl_gen_lvalue(G, nd->a, &lv);
        gl_emit(G, OP_MOV, old, s, 0, 0);
        one = gl_temp(G, 1);
        {
            int in = gl_emit(G, OP_CONST, one, 0, 0, 0);
            G->sh->code[in].fimm[0] = 1;
            G->sh->code[in].fimm[1] = 1;
            G->sh->code[in].fimm[2] = 1;
            G->sh->code[in].fimm[3] = 1;
        }
        t = gl_temp(G, 1);
        gl_emit(G, nd->op == TK_INC ? OP_ADD : OP_SUB,
                t, s, one, 0);
        gl_lv_store(G, &lv, t, nd);
        *out_type = at;
        return old;
    }
    case ND_TERNARY: {
        int ct, ca, cs = gl_gen_expr(G, nd->a, &ct, &ca);
        int jz, jmp, tt, ta, ts, et, ea, es, t, i, n;
        jz = gl_emit(G, OP_JZ, 0, cs, 0, 0);
        ts = gl_gen_expr(G, nd->b, &tt, &ta);
        n = gt_nslots(tt);
        t = gl_temp(G, n);
        for (i = 0; i < n; i++)
            gl_emit(G, OP_MOV, t + i, ts + i, 0, 0);
        jmp = gl_emit(G, OP_JMP, 0, 0, 0, 0);
        G->sh->code[jz].imm[0] = G->sh->ncode;
        es = gl_gen_expr(G, nd->c, &et, &ea);
        if (GT_BASE(et) != GT_BASE(tt) && !gt_is_mat(tt))
            es = gl_gen_convert(G, es, et, tt, nd);
        for (i = 0; i < n; i++)
            gl_emit(G, OP_MOV, t + i, es + i, 0, 0);
        G->sh->code[jmp].imm[0] = G->sh->ncode;
        *out_type = tt;
        return t;
    }
    case ND_ASSIGN: {
        struct gl_lv lv;
        int vt, va, vs;
        gl_gen_lvalue(G, nd->a, &lv);
        if (lv.sym >= 0) {
            struct gl_sym *s = &G->sh->syms[lv.sym];
            if (s->kind == SYM_CONST)
                gl_cg_err(G, nd, "assignment to const");
            if (s->kind == SYM_ATTR)
                gl_cg_err(G, nd, "assignment to attribute");
            if (s->kind == SYM_UNIFORM)
                gl_cg_err(G, nd, "assignment to uniform");
            if (s->kind == SYM_VARYING && !G->sh->is_vertex)
                gl_cg_err(G, nd, "assignment to varying in "
                          "fragment shader");
            if (s->kind == SYM_BLOCKINST)
                gl_cg_err(G, nd, "assignment to uniform "
                          "block instance");
        }
        if (nd->op == TK_ASSIGN) {
            vs = gl_gen_expr(G, nd->b, &vt, &va);
        } else {
            /* compound: load, binop, store */
            struct gl_node fake;
            int cur = gl_lv_load(G, &lv, nd);
            int bt, ba, bs = gl_gen_expr(G, nd->b, &bt, &ba);
            int rt = lv.type;
            int a2 = cur, b2 = bs;
            (void)fake;
            if (!gt_is_mat(rt))
                rt = gl_unify(G, &a2, lv.type, &b2, bt, nd);
            vs = gl_temp(G, gt_nslots(rt));
            {
                int isint = GT_BASE(rt) != GT_FLOAT;
                int op = nd->op == TK_PLUSEQ ? OP_ADD
                         : nd->op == TK_MINUSEQ ? OP_SUB
                         : nd->op == TK_STAREQ ? OP_MUL
                         : nd->op == TK_SLASHEQ
                               ? (isint ? OP_IDIV : OP_DIV)
                         : nd->op == TK_PERCENTEQ
                               ? (isint ? OP_IMOD : OP_MOD)
                         : nd->op == TK_ANDEQ ? OP_BITAND
                         : nd->op == TK_OREQ ? OP_BITOR
                         : nd->op == TK_XOREQ ? OP_BITXOR
                         : nd->op == TK_SHLEQ ? OP_SHL
                                              : OP_SHR;
                if (gt_is_mat(lv.type) && nd->op == TK_STAREQ &&
                    gt_is_mat(bt)) {
                    int dim = GT_SHAPE(rt) == 4 ? 2
                              : GT_SHAPE(rt) == 5 ? 3 : 4;
                    int in = gl_emit(G, OP_MATMAT, vs, a2, b2, 0);
                    G->sh->code[in].imm[0] = dim;
                } else if (gt_is_mat(lv.type) &&
                           nd->op == TK_STAREQ &&
                           gt_is_vec(bt)) {
                    gl_cg_err(G, nd, "matrix *= vector not "
                              "assignable");
                } else {
                    int i, n = gt_nslots(rt);
                    if (gt_is_mat(rt) && GT_SHAPE(bt) == 0)
                        b2 = gl_broadcast(G, b2);
                    for (i = 0; i < n; i++)
                        gl_emit(G, op, vs + i, a2 + i,
                                gt_is_mat(rt) ? b2 + (GT_SHAPE(bt)
                                        == 0 ? 0 : i) : b2, 0);
                }
            }
            vt = rt;
        }
        if (GT_BASE(vt) != GT_BASE(lv.type) &&
            !gt_is_mat(lv.type))
            vs = gl_gen_convert(G, vs, vt, lv.type, nd);
        if (GT_SHAPE(vt) == 0 && GT_SHAPE(lv.type) > 0 &&
            !gt_is_mat(lv.type))
            vs = gl_broadcast(G, vs);
        gl_lv_store(G, &lv, vs, nd);
        *out_type = lv.type;
        /* result value: reload into temp */
        {
            int t = gl_temp(G, gt_nslots(lv.type)), i,
                n = gt_nslots(lv.type);
            for (i = 0; i < n; i++)
                gl_emit(G, OP_MOV, t + i, vs + i, 0, 0);
            return t;
        }
    }
    case ND_CALL:
        return gl_gen_call(G, nd, out_type, out_arr);
    default:
        gl_cg_err(G, nd, "unsupported expression");
        *out_type = GT(GT_FLOAT, 0);
        return gl_temp(G, 1);
    }
    (void)mark;
}

static void gl_scope_push(struct gl_cg *G)
{
    if (G->scope < 31) {
        G->scope_sym0[G->scope] = G->sh->nsyms;
        G->local_hwm[G->scope] = G->next_local;
    }
    G->scope++;
}
static void gl_scope_pop(struct gl_cg *G)
{
    G->scope--;
    if (G->scope < 31) {
        G->sh->nsyms = G->scope_sym0[G->scope];
        G->next_local = G->local_hwm[G->scope];
    }
}

static void gl_gen_decl(struct gl_cg *G, struct gl_node *nd)
{
    for (; nd; nd = nd->next) {
        struct gl_sym *s;
        int arrlen = nd->arrlen;
        if (arrlen < 0)
            arrlen = 1;
        if (arrlen > 64)
            gl_cg_err(G, nd, "array too large (cap 64)");
        s = gl_add_sym(G->sh, nd->name, nd->type, arrlen,
                       nd->op ? SYM_CONST : SYM_LOCAL,
                       G->scope);
        if (!s) {
            gl_cg_err(G, nd, "too many symbols");
            return;
        }
        s->slot = G->next_local;
        G->next_local += gl_type_slots(s);
        if (G->next_local > G->temp_base)
            gl_cg_err(G, nd, "too many locals");
        if (G->next_local > G->frame_hwm)
            G->frame_hwm = G->next_local;
        nd->sym = (int)(s - G->sh->syms);
        if (nd->a) {
            int vt, va, vs = gl_gen_expr(G, nd->a, &vt, &va);
            int i, n = gl_type_slots(s);
            if (GT_BASE(vt) != GT_BASE(nd->type) &&
                !gt_is_mat(nd->type))
                vs = gl_gen_convert(G, vs, vt, nd->type, nd);
            if (GT_SHAPE(vt) == 0 && GT_SHAPE(nd->type) > 0 &&
                !gt_is_mat(nd->type))
                vs = gl_broadcast(G, vs);
            for (i = 0; i < n; i++)
                gl_emit(G, OP_MOV, s->slot + i, vs + i, 0, 0);
        } else {
            /* zero-init (GLSL leaves undefined; zero is
               the safe stated choice) */
            int i, n = gl_type_slots(s);
            for (i = 0; i < n; i++) {
                int in = gl_emit(G, OP_CONST, s->slot + i,
                                 0, 0, 0);
                int j;
                for (j = 0; j < 4; j++)
                    G->sh->code[in].fimm[j] = 0;
            }
        }
        G->next_temp = G->temp_base;
    }
}

static void gl_gen_stmt(struct gl_cg *G, struct gl_node *nd)
{
    int mark = G->next_temp;
    if (!nd)
        return;
    switch (nd->kind) {
    case ND_BLOCK: {
        struct gl_node *s;
        gl_scope_push(G);
        for (s = nd->a; s; s = s->next)
            gl_gen_stmt(G, s);
        gl_scope_pop(G);
        break;
    }
    case ND_DECL:
        gl_gen_decl(G, nd);
        break;
    case ND_EXPRSTMT: {
        int t, a;
        gl_gen_expr(G, nd->a, &t, &a);
        break;
    }
    case ND_EMPTY:
        break;
    case ND_IF: {
        int ct, ca, cs = gl_gen_expr(G, nd->a, &ct, &ca);
        int jz = gl_emit(G, OP_JZ, 0, cs, 0, 0);
        gl_gen_stmt(G, nd->b);
        if (nd->c) {
            int jmp = gl_emit(G, OP_JMP, 0, 0, 0, 0);
            G->sh->code[jz].imm[0] = G->sh->ncode;
            gl_gen_stmt(G, nd->c);
            G->sh->code[jmp].imm[0] = G->sh->ncode;
        } else {
            G->sh->code[jz].imm[0] = G->sh->ncode;
        }
        break;
    }
    case ND_FOR: {
        int loop_top, jz = -1, i, d = G->loop_depth;
        gl_scope_push(G);
        if (nd->a) {
            if (nd->a->kind == ND_DECL)
                gl_gen_decl(G, nd->a);
            else if (nd->a->kind != ND_EMPTY) {
                int t, a;
                gl_gen_expr(G, nd->a, &t, &a);
            }
        }
        loop_top = G->sh->ncode;
        if (nd->b) {
            int ct, ca, cs = gl_gen_expr(G, nd->b, &ct, &ca);
            jz = gl_emit(G, OP_JZ, 0, cs, 0, 0);
        }
        G->nbreak[d] = 0;
        G->ncont[d] = 0;
        G->loop_depth++;
        gl_gen_stmt(G, nd->d);
        G->loop_depth--;
        /* continue lands on the increment */
        for (i = 0; i < G->ncont[d]; i++)
            G->sh->code[G->cont_patches[d][i]].imm[0] =
                G->sh->ncode;
        if (nd->c) {
            int t, a;
            gl_gen_expr(G, nd->c, &t, &a);
        }
        {
            int in = gl_emit(G, OP_JMP, 0, 0, 0, 0);
            G->sh->code[in].imm[0] = loop_top;
        }
        if (jz >= 0)
            G->sh->code[jz].imm[0] = G->sh->ncode;
        for (i = 0; i < G->nbreak[d]; i++)
            G->sh->code[G->break_patches[d][i]].imm[0] =
                G->sh->ncode;
        gl_scope_pop(G);
        break;
    }
    case ND_WHILE: {
        int loop_top = G->sh->ncode, i, d = G->loop_depth;
        int ct, ca, cs = gl_gen_expr(G, nd->a, &ct, &ca);
        int jz = gl_emit(G, OP_JZ, 0, cs, 0, 0);
        G->nbreak[d] = 0;
        G->ncont[d] = 0;
        G->loop_depth++;
        gl_gen_stmt(G, nd->b);
        G->loop_depth--;
        for (i = 0; i < G->ncont[d]; i++)
            G->sh->code[G->cont_patches[d][i]].imm[0] =
                loop_top;
        {
            int in = gl_emit(G, OP_JMP, 0, 0, 0, 0);
            G->sh->code[in].imm[0] = loop_top;
        }
        G->sh->code[jz].imm[0] = G->sh->ncode;
        for (i = 0; i < G->nbreak[d]; i++)
            G->sh->code[G->break_patches[d][i]].imm[0] =
                G->sh->ncode;
        break;
    }
    case ND_DOWHILE: {
        int loop_top = G->sh->ncode, i, d = G->loop_depth;
        int ct, ca, cs, jz;
        G->nbreak[d] = 0;
        G->ncont[d] = 0;
        G->loop_depth++;
        gl_gen_stmt(G, nd->b);
        G->loop_depth--;
        for (i = 0; i < G->ncont[d]; i++)
            G->sh->code[G->cont_patches[d][i]].imm[0] =
                G->sh->ncode;
        cs = gl_gen_expr(G, nd->a, &ct, &ca);
        /* jump back while true: JZ to end, else JMP */
        jz = gl_emit(G, OP_JZ, 0, cs, 0, 0);
        {
            int in = gl_emit(G, OP_JMP, 0, 0, 0, 0);
            G->sh->code[in].imm[0] = loop_top;
        }
        G->sh->code[jz].imm[0] = G->sh->ncode;
        for (i = 0; i < G->nbreak[d]; i++)
            G->sh->code[G->break_patches[d][i]].imm[0] =
                G->sh->ncode;
        break;
    }
    case ND_RETURN: {
        if (nd->a) {
            int vt, va, vs = gl_gen_expr(G, nd->a, &vt, &va);
            int i, n = gt_nslots(G->curfn->rettype);
            if (GT_BASE(vt) != GT_BASE(G->curfn->rettype) &&
                !gt_is_mat(G->curfn->rettype))
                vs = gl_gen_convert(G, vs, vt,
                                    G->curfn->rettype, nd);
            for (i = 0; i < n; i++)
                gl_emit(G, OP_MOV, G->ret_slot + i, vs + i,
                        0, 0);
        }
        gl_emit(G, OP_RET, 0, 0, 0, 0);
        break;
    }
    case ND_BREAK: {
        int d = G->loop_depth - 1;
        int in;
        if (d < 0) {
            gl_cg_err(G, nd, "break outside loop");
            break;
        }
        in = gl_emit(G, OP_JMP, 0, 0, 0, 0);
        if (G->nbreak[d] < 32)
            G->break_patches[d][G->nbreak[d]++] = in;
        break;
    }
    case ND_CONTINUE: {
        int d = G->loop_depth - 1;
        int in;
        if (d < 0) {
            gl_cg_err(G, nd, "continue outside loop");
            break;
        }
        in = gl_emit(G, OP_JMP, 0, 0, 0, 0);
        if (G->ncont[d] < 32)
            G->cont_patches[d][G->ncont[d]++] = in;
        break;
    }
    case ND_DISCARD:
        if (G->sh->is_vertex)
            gl_cg_err(G, nd, "discard in vertex shader");
        gl_emit(G, OP_DISCARD, 0, 0, 0, 0);
        break;
    default:
        gl_cg_err(G, nd, "unsupported statement");
        break;
    }
    G->next_temp = mark > G->temp_base ? mark : G->temp_base;
    if (G->next_temp < G->temp_base)
        G->next_temp = G->temp_base;
}

/* compile one function body; params occupy slots
   0.. , return value at slot 60 (caller staging area
   is 64 slots: params then padding then return) */
static void gl_gen_func(struct gl_cg *G, struct gl_func *fn)
{
    int i, off = 0;
    int saved_nsyms = G->sh->nsyms;
    G->curfn = fn;
    G->scope = 0;
    G->next_local = 0;
    G->temp_base = 192;
    G->next_temp = G->temp_base;
    G->frame_hwm = 0;
    G->ret_slot = 60;
    G->loop_depth = 0;
    fn->code_off = G->sh->ncode;
    gl_scope_push(G);
    for (i = 0; i < fn->nparams; i++) {
        struct gl_sym *s = gl_add_sym(
            G->sh, fn->pname[i][0] ? fn->pname[i] : "_p",
            fn->ptype[i], fn->parr[i], SYM_LOCAL, G->scope);
        if (!s)
            break;
        s->slot = off;
        s->is_param = 1;
        s->param_dir = fn->pdir[i];
        off += gt_nslots(fn->ptype[i]) *
               (fn->parr[i] > 0 ? fn->parr[i] : 1);
    }
    G->next_local = off;
    if (fn->body)
        gl_gen_stmt(G, fn->body);
    gl_emit(G, OP_RET, 0, 0, 0, 0);
    gl_scope_pop(G);
    G->sh->nsyms = saved_nsyms;
    fn->frame_slots = G->frame_hwm;
    G->curfn = 0;
}

/* builtin variables occupy fixed global slots */
enum {
    GL_GPOS = 0,      /* gl_Position vec4 (VS) */
    GL_GPSIZE = 1,    /* gl_PointSize float (VS) */
    GL_GFCOLOR = 2,   /* gl_FragColor / frag out loc 0 */
    /* 3,4,5 = fragment outputs locations 1..3 (MRT) */
    GL_GFCOORD = 6,   /* gl_FragCoord vec4 (FS) */
    GL_GFRONT = 7,    /* gl_FrontFacing bool (FS) */
    GL_GPCOORD = 8,   /* gl_PointCoord vec2 (FS) */
    GL_GVID = 9,      /* gl_VertexID int (VS, ES 3.00) */
    GL_GIID = 10,     /* gl_InstanceID int (VS, ES 3.00) */
    GL_GUSER = 11
};

static int gl_compile_shader(struct gl_shader *sh)
{
    struct gl_parse P;
    struct gl_cg G;
    char *src;
    int i, slot, rc = 0;
    sh->compiled = 0;
    sh->log[0] = 0;
    if (!sh->source) {
        snprintf(sh->log, sizeof sh->log,
                 "ERROR: no source");
        return 0;
    }
    src = gl_preprocess(sh->source, sh->log,
                        (int)sizeof sh->log, &sh->is300);
    if (!src)
        return 0;
    sh->nfragouts = 0;
    free(sh->ast);
    sh->ast = (struct gl_ast *)calloc(1, sizeof(struct gl_ast));
    if (!sh->ast) {
        free(src);
        rc = 0; goto done;
    }
    memset(&P, 0, sizeof P);
    P.lex.src = src;
    P.lex.line = 1;
    P.ast = sh->ast;
    P.sh = sh;
    sh->nsyms = 0;
    sh->nfuncs = 0;
    sh->ncode = 0;
    /* builtin vars */
    {
        static const struct {
            const char *n; int t; int slot; int vs;
            int only300;    /* 1 = ES3 only, -1 = ES1 only */
        } bv[] = {
            { "gl_Position", GT(GT_FLOAT, 3), GL_GPOS, 1, 0 },
            { "gl_PointSize", GT(GT_FLOAT, 0), GL_GPSIZE, 1, 0 },
            { "gl_FragColor", GT(GT_FLOAT, 3), GL_GFCOLOR, 0, -1 },
            { "gl_FragCoord", GT(GT_FLOAT, 3), GL_GFCOORD, 0, 0 },
            { "gl_FrontFacing", GT(GT_BOOL, 0), GL_GFRONT, 0, 0 },
            { "gl_PointCoord", GT(GT_FLOAT, 1), GL_GPCOORD, 0, 0 },
            { "gl_VertexID", GT(GT_INT, 0), GL_GVID, 1, 1 },
            { "gl_InstanceID", GT(GT_INT, 0), GL_GIID, 1, 1 },
            { 0, 0, 0, 0, 0 }
        };
        for (i = 0; bv[i].n; i++) {
            struct gl_sym *s;
            if (bv[i].vs != sh->is_vertex)
                continue;
            if (bv[i].only300 == 1 && !sh->is300)
                continue;
            if (bv[i].only300 == -1 && sh->is300)
                continue;
            s = gl_add_sym(sh, bv[i].n, bv[i].t, 0,
                           SYM_GLOBAL, -1);
            if (s)
                s->slot = bv[i].slot;
        }
    }
    gl_lex_next(&P.lex);
    if (!gl_parse_toplevel(&P)) {
        snprintf(sh->log, sizeof sh->log, "%s", sh->ast->err);
        free(src);
        rc = 0; goto done;
    }
    free(src);
    /* layout user globals */
    slot = GL_GUSER;
    sh->nattr = sh->nvarying = sh->nuniform = 0;
    for (i = 0; i < sh->nsyms; i++) {
        struct gl_sym *s = &sh->syms[i];
        if (s->scope >= 0 || s->slot >= 0)
            continue;
        if (s->kind == SYM_BLOCKINST)
            continue; /* slot stays -2 */
        if (s->kind == SYM_FRAGOUT) {
            int loc = s->layout_loc >= 0 ? s->layout_loc
                                         : sh->nfragouts;
            if (loc < 0 || loc > 3 ||
                sh->nfragouts >= 4) {
                snprintf(sh->log, sizeof sh->log,
                         "ERROR: fragment output location "
                         "out of range (cap 4 MRT)");
                rc = 0; goto done;
            }
            s->slot = GL_GFCOLOR + loc;
            strcpy(sh->fragouts[sh->nfragouts].name,
                   s->name);
            sh->fragouts[sh->nfragouts].slot = s->slot;
            sh->fragouts[sh->nfragouts].location = loc;
            sh->fragouts[sh->nfragouts].type = s->type;
            sh->nfragouts++;
            continue;
        }
        s->slot = slot;
        slot += gl_type_slots(s);
        if (s->kind == SYM_ATTR)
            sh->nattr++;
        else if (s->kind == SYM_VARYING)
            sh->nvarying++;
        else if (s->kind == SYM_UNIFORM)
            sh->nuniform++;
    }
    /* record block member global slots */
    for (i = 0; i < sh->nsyms; i++) {
        struct gl_sym *s = &sh->syms[i];
        int j;
        if (s->scope >= 0 || s->block < 0 ||
            s->kind != SYM_UNIFORM)
            continue;
        for (j = 0; j < sh->blocks[s->block].nmembers; j++)
            if (strcmp(sh->blocks[s->block].members[j].name,
                       s->name) == 0)
                sh->blocks[s->block].members[j].slot =
                    s->slot;
    }
    sh->nglobal_slots = slot;
    if (sh->nattr > 8) {
        snprintf(sh->log, sizeof sh->log,
                 "ERROR: too many attributes (cap 8)");
        rc = 0; goto done;
    }
    if (sh->nvarying > 8) {
        snprintf(sh->log, sizeof sh->log,
                 "ERROR: too many varyings (cap 8)");
        rc = 0; goto done;
    }
    /* codegen all functions; main required */
    memset(&G, 0, sizeof G);
    G.sh = sh;
    G.ast = sh->ast;
    {
        struct gl_func *main_fn = gl_find_func(sh, "main");
        if (!main_fn || !main_fn->defined) {
            snprintf(sh->log, sizeof sh->log,
                     "ERROR: missing main()");
            rc = 0; goto done;
        }
        if (main_fn->nparams != 0 ||
            main_fn->rettype != GT(GT_VOID, 0)) {
            snprintf(sh->log, sizeof sh->log,
                     "ERROR: main must be void main()");
            rc = 0; goto done;
        }
    }
    for (i = 0; i < sh->nfuncs; i++)
        if (sh->funcs[i].defined)
            gl_gen_func(&G, &sh->funcs[i]);
    /* global initializers as a trailing code block */
    sh->init_off = sh->ncode;
    {
        int saved_nsyms = sh->nsyms;
        G.curfn = 0;
        G.scope = 0;
        G.temp_base = 192;
        G.next_temp = G.temp_base;
        G.frame_hwm = 0;
        for (i = 0; i < gl_nginits; i++) {
            struct gl_sym *s = &sh->syms[gl_ginits[i].sym];
            int vt, va, vs, j, n = gl_type_slots(s);
            G.next_temp = G.temp_base;
            vs = gl_gen_expr(&G, gl_ginits[i].expr, &vt, &va);
            if (GT_BASE(vt) != GT_BASE(s->type) &&
                !gt_is_mat(s->type))
                vs = gl_gen_convert(&G, vs, vt, s->type,
                                    gl_ginits[i].expr);
            if (GT_SHAPE(vt) == 0 && GT_SHAPE(s->type) > 0 &&
                !gt_is_mat(s->type))
                vs = gl_broadcast(&G, vs);
            for (j = 0; j < n; j++)
                gl_emit(&G, OP_MOV, GL_GBASE + s->slot + j,
                        vs + j, 0, 0);
        }
        gl_emit(&G, OP_RET, 0, 0, 0, 0);
        sh->nsyms = saved_nsyms;
    }
    if (G.err[0]) {
        snprintf(sh->log, sizeof sh->log, "%s", G.err);
        rc = 0; goto done;
    }
    sh->main_frame = gl_find_func(sh, "main")->frame_slots;
    sh->compiled = 1;
    rc = 1; goto done;
done:
    free(sh->ast);
    sh->ast = 0;
    return rc;
}

/* ---- VM ---- */
struct gl_vmctx {
    struct gl_shader *sh;
    float *globals;         /* nglobal_slots*4 */
    void *tex_user;
    /* sample: mode 0 texture 1 proj 2 lod 3 fetch 4 size
       5 bias; coord = xyzw, lod = explicit lod/bias.
       lod_hint: per-fragment LOD approximation from
       varying derivatives (texels per pixel, log2 taken
       at sample time). */
    void (*sample)(void *user, int unit, int mode,
                   int sampbase, const float coord[4],
                   float lod, float lod_hint, float out[4]);
    float lod_hint;
    int discarded;
};
#define GL_VM_MAXDEPTH 16
static float *gl_op_ptr(struct gl_vmctx *vm, float *regs,
                        int op)
{
    if (op >= GL_GBASE)
        return vm->globals + (op - GL_GBASE) * 4;
    return regs + op * 4;
}
static float gl_fract(float x) { return x - floorf(x); }
static void gl_builtin_exec(int id, float *d, float *a,
                            float *b, float *c)
{
    int i;
    float tmp[4];
    switch (id) {
    case BI_RADIANS:
        for (i = 0; i < 4; i++) tmp[i] = a[i] * 0.0174532925f;
        break;
    case BI_DEGREES:
        for (i = 0; i < 4; i++) tmp[i] = a[i] * 57.2957795f;
        break;
    case BI_SIN:
        for (i = 0; i < 4; i++) tmp[i] = sinf(a[i]);
        break;
    case BI_COS:
        for (i = 0; i < 4; i++) tmp[i] = cosf(a[i]);
        break;
    case BI_TAN:
        for (i = 0; i < 4; i++) tmp[i] = tanf(a[i]);
        break;
    case BI_ASIN:
        for (i = 0; i < 4; i++) tmp[i] = asinf(a[i]);
        break;
    case BI_ACOS:
        for (i = 0; i < 4; i++) tmp[i] = acosf(a[i]);
        break;
    case BI_ATAN1:
        for (i = 0; i < 4; i++) tmp[i] = atanf(a[i]);
        break;
    case BI_ATAN2:
        for (i = 0; i < 4; i++) tmp[i] = atan2f(a[i], b[i]);
        break;
    case BI_POW:
        for (i = 0; i < 4; i++) tmp[i] = powf(a[i], b[i]);
        break;
    case BI_EXP:
        for (i = 0; i < 4; i++) tmp[i] = expf(a[i]);
        break;
    case BI_LOG:
        for (i = 0; i < 4; i++) tmp[i] = logf(a[i]);
        break;
    case BI_EXP2:
        for (i = 0; i < 4; i++) tmp[i] = exp2f(a[i]);
        break;
    case BI_LOG2:
        for (i = 0; i < 4; i++) tmp[i] = log2f(a[i]);
        break;
    case BI_SQRT:
        for (i = 0; i < 4; i++)
            tmp[i] = a[i] > 0 ? sqrtf(a[i]) : 0;
        break;
    case BI_INVSQRT:
        for (i = 0; i < 4; i++)
            tmp[i] = a[i] > 0 ? 1.0f / sqrtf(a[i]) : 0;
        break;
    case BI_ABS:
        for (i = 0; i < 4; i++) tmp[i] = fabsf(a[i]);
        break;
    case BI_SIGN:
        for (i = 0; i < 4; i++)
            tmp[i] = a[i] > 0 ? 1 : a[i] < 0 ? -1 : 0;
        break;
    case BI_FLOOR:
        for (i = 0; i < 4; i++) tmp[i] = floorf(a[i]);
        break;
    case BI_CEIL:
        for (i = 0; i < 4; i++) tmp[i] = ceilf(a[i]);
        break;
    case BI_FRACT:
        for (i = 0; i < 4; i++) tmp[i] = gl_fract(a[i]);
        break;
    case BI_MOD:
        for (i = 0; i < 4; i++)
            tmp[i] = b[i] != 0 ? a[i] - b[i] *
                                  floorf(a[i] / b[i]) : 0;
        break;
    case BI_MIN:
        for (i = 0; i < 4; i++)
            tmp[i] = a[i] < b[i] ? a[i] : b[i];
        break;
    case BI_MAX:
        for (i = 0; i < 4; i++)
            tmp[i] = a[i] > b[i] ? a[i] : b[i];
        break;
    case BI_CLAMP:
        for (i = 0; i < 4; i++) {
            float v = a[i] < b[i] ? b[i] : a[i];
            tmp[i] = v > c[i] ? c[i] : v;
        }
        break;
    case BI_MIX:
        for (i = 0; i < 4; i++)
            tmp[i] = a[i] * (1 - c[i]) + b[i] * c[i];
        break;
    case BI_STEP:
        for (i = 0; i < 4; i++) tmp[i] = b[i] < a[i] ? 0 : 1;
        break;
    case BI_SMOOTHSTEP:
        for (i = 0; i < 4; i++) {
            float t = (c[i] - a[i]) / (b[i] - a[i]);
            if (t < 0) t = 0;
            if (t > 1) t = 1;
            tmp[i] = t * t * (3 - 2 * t);
        }
        break;
    case BI_LENGTH: {
        float s = a[0]*a[0] + a[1]*a[1] + a[2]*a[2] +
                  a[3]*a[3];
        /* note: vec4 slot always; length of vec2/vec3
           relies on zero padding in unused comps */
        tmp[0] = tmp[1] = tmp[2] = tmp[3] = sqrtf(s);
        break;
    }
    case BI_DISTANCE: {
        float s = 0;
        for (i = 0; i < 4; i++) {
            float d0 = a[i] - b[i];
            s += d0 * d0;
        }
        tmp[0] = tmp[1] = tmp[2] = tmp[3] = sqrtf(s);
        break;
    }
    case BI_DOT: {
        float s = a[0]*b[0] + a[1]*b[1] + a[2]*b[2] +
                  a[3]*b[3];
        tmp[0] = tmp[1] = tmp[2] = tmp[3] = s;
        break;
    }
    case BI_CROSS:
        tmp[0] = a[1]*b[2] - a[2]*b[1];
        tmp[1] = a[2]*b[0] - a[0]*b[2];
        tmp[2] = a[0]*b[1] - a[1]*b[0];
        tmp[3] = 0;
        break;
    case BI_NORMALIZE: {
        float s = a[0]*a[0] + a[1]*a[1] + a[2]*a[2] +
                  a[3]*a[3];
        float inv = s > 0 ? 1.0f / sqrtf(s) : 0;
        for (i = 0; i < 4; i++) tmp[i] = a[i] * inv;
        break;
    }
    case BI_REFLECT: {
        float dn = a[0]*b[0] + a[1]*b[1] + a[2]*b[2] +
                   a[3]*b[3];
        for (i = 0; i < 4; i++)
            tmp[i] = a[i] - 2 * dn * b[i];
        break;
    }
    case BI_LESSTHAN:
        for (i = 0; i < 4; i++) tmp[i] = a[i] < b[i] ? 1 : 0;
        break;
    case BI_LESSTHANEQ:
        for (i = 0; i < 4; i++) tmp[i] = a[i] <= b[i] ? 1 : 0;
        break;
    case BI_GREATERTHAN:
        for (i = 0; i < 4; i++) tmp[i] = a[i] > b[i] ? 1 : 0;
        break;
    case BI_GREATERTHANEQ:
        for (i = 0; i < 4; i++) tmp[i] = a[i] >= b[i] ? 1 : 0;
        break;
    case BI_EQUAL:
        for (i = 0; i < 4; i++) tmp[i] = a[i] == b[i] ? 1 : 0;
        break;
    case BI_NOTEQUAL:
        for (i = 0; i < 4; i++) tmp[i] = a[i] != b[i] ? 1 : 0;
        break;
    case BI_ANY:
        tmp[0] = tmp[1] = tmp[2] = tmp[3] =
            (a[0] != 0 || a[1] != 0 || a[2] != 0 ||
             a[3] != 0) ? 1 : 0;
        break;
    case BI_ALL:
        tmp[0] = tmp[1] = tmp[2] = tmp[3] =
            (a[0] != 0 && a[1] != 0 && a[2] != 0 &&
             a[3] != 0) ? 1 : 0;
        break;
    case BI_NOTB:
        for (i = 0; i < 4; i++) tmp[i] = a[i] == 0 ? 1 : 0;
        break;
    case BI_TRUNC:
        for (i = 0; i < 4; i++)
            tmp[i] = (float)(int64_t)a[i];
        break;
    case BI_ROUND:
        for (i = 0; i < 4; i++)
            tmp[i] = floorf(a[i] + 0.5f);
        break;
    case BI_ISNAN:
        for (i = 0; i < 4; i++)
            tmp[i] = a[i] != a[i] ? 1 : 0;
        break;
    case BI_ISINF:
        for (i = 0; i < 4; i++)
            tmp[i] = (a[i] > 3.4028235e38f ||
                      a[i] < -3.4028235e38f) ? 1 : 0;
        break;
    case BI_F2I:
    case BI_F2U:
        for (i = 0; i < 4; i++) {
            uint32_t u;
            memcpy(&u, &a[i], 4);
            tmp[i] = id == BI_F2I ? (float)(int32_t)u
                                  : (float)u;
        }
        break;
    case BI_I2F:
    case BI_U2F:
        for (i = 0; i < 4; i++) {
            uint32_t u = (uint32_t)(int64_t)a[i];
            float f;
            memcpy(&f, &u, 4);
            tmp[i] = f;
        }
        break;
    case BI_BITCOUNT:
        for (i = 0; i < 4; i++) {
            uint32_t u = (uint32_t)(int64_t)a[i];
            int n = 0;
            while (u) { n += u & 1; u >>= 1; }
            tmp[i] = (float)n;
        }
        break;
    case BI_FINDLSB:
        for (i = 0; i < 4; i++) {
            uint32_t u = (uint32_t)(int64_t)a[i];
            int n = -1, k;
            for (k = 0; k < 32; k++)
                if (u & (1u << k)) { n = k; break; }
            tmp[i] = (float)n;
        }
        break;
    case BI_FINDMSB:
        for (i = 0; i < 4; i++) {
            uint32_t u = (uint32_t)(int64_t)a[i];
            int n = -1, k;
            for (k = 31; k >= 0; k--)
                if (u & (1u << k)) { n = k; break; }
            tmp[i] = (float)n;
        }
        break;
    default:
        for (i = 0; i < 4; i++) tmp[i] = 0;
        break;
    }
    for (i = 0; i < 4; i++)
        d[i] = tmp[i];
}

/* run shader code at entry; regs must hold frame_slots
   vec4s (caller provides GL_MAXSLOTS vec4 scratch) */
static void gl_vm_run(struct gl_vmctx *vm, int entry,
                      float *regs)
{
    struct gl_shader *sh = vm->sh;
    int pc = entry;
    int call_stack[GL_VM_MAXDEPTH];
    float *frame_stack[GL_VM_MAXDEPTH];
    int depth = 0;
    long budget = 4000000;
    vm->discarded = 0;
    while (pc >= 0 && pc < sh->ncode && budget-- > 0) {
        struct gl_insn *in = &sh->code[pc++];
        float *d = gl_op_ptr(vm, regs, in->dst);
        float *a = gl_op_ptr(vm, regs, in->a);
        float *b = gl_op_ptr(vm, regs, in->b);
        float *c = gl_op_ptr(vm, regs, in->c);
        int i;
        switch (in->op) {
        case OP_NOP:
            break;
        case OP_MOV:
            for (i = 0; i < 4; i++) d[i] = a[i];
            break;
        case OP_CONST:
            for (i = 0; i < 4; i++) d[i] = in->fimm[i];
            break;
        case OP_ADD:
            for (i = 0; i < 4; i++) d[i] = a[i] + b[i];
            break;
        case OP_SUB:
            for (i = 0; i < 4; i++) d[i] = a[i] - b[i];
            break;
        case OP_MUL:
            for (i = 0; i < 4; i++) d[i] = a[i] * b[i];
            break;
        case OP_DIV:
            for (i = 0; i < 4; i++)
                d[i] = b[i] != 0 ? a[i] / b[i] : 0;
            break;
        case OP_MOD:
            for (i = 0; i < 4; i++)
                d[i] = b[i] != 0
                           ? a[i] - b[i] * floorf(a[i] / b[i])
                           : 0;
            break;
        case OP_NEG:
            for (i = 0; i < 4; i++) d[i] = -a[i];
            break;
        case OP_NOT:
            for (i = 0; i < 4; i++) d[i] = a[i] == 0 ? 1 : 0;
            break;
        case OP_CMPLT:
            for (i = 0; i < 4; i++) d[i] = a[i] < b[i] ? 1 : 0;
            break;
        case OP_CMPLE:
            for (i = 0; i < 4; i++) d[i] = a[i] <= b[i] ? 1 : 0;
            break;
        case OP_CMPGT:
            for (i = 0; i < 4; i++) d[i] = a[i] > b[i] ? 1 : 0;
            break;
        case OP_CMPGE:
            for (i = 0; i < 4; i++) d[i] = a[i] >= b[i] ? 1 : 0;
            break;
        case OP_CMPEQ:
            for (i = 0; i < 4; i++) d[i] = a[i] == b[i] ? 1 : 0;
            break;
        case OP_CMPNE:
            for (i = 0; i < 4; i++) d[i] = a[i] != b[i] ? 1 : 0;
            break;
        case OP_AND:
            for (i = 0; i < 4; i++)
                d[i] = (a[i] != 0 && b[i] != 0) ? 1 : 0;
            break;
        case OP_OR:
            for (i = 0; i < 4; i++)
                d[i] = (a[i] != 0 || b[i] != 0) ? 1 : 0;
            break;
        case OP_SELECT:
            for (i = 0; i < 4; i++)
                d[i] = c[i] != 0 ? a[i] : b[i];
            break;
        case OP_SWIZZLE: {
            float t[4];
            for (i = 0; i < 4; i++)
                t[i] = a[in->imm[i] & 3];
            for (i = 0; i < 4; i++) d[i] = t[i];
            break;
        }
        case OP_GATHER: {
            int want = in->imm[0];
            float t[4] = { 0, 0, 0, 0 };
            for (i = 0; i < want && i < 4; i++) {
                struct gl_insn *src = &sh->code[pc + i];
                float *sp = gl_op_ptr(vm, regs, src->dst);
                t[i] = sp[src->imm[0] & 3];
            }
            pc += want;
            for (i = 0; i < 4; i++) d[i] = t[i];
            break;
        }
        case OP_MATVEC: {
            int dim = in->imm[0], col, row;
            float t[4] = { 0, 0, 0, 0 };
            for (col = 0; col < dim; col++) {
                float *mcol = gl_op_ptr(vm, regs, in->a + col);
                for (row = 0; row < dim; row++)
                    t[row] += mcol[row] * b[col];
            }
            for (i = 0; i < 4; i++) d[i] = t[i];
            break;
        }
        case OP_VECMAT: {
            int dim = in->imm[0], col, row;
            float t[4] = { 0, 0, 0, 0 };
            for (col = 0; col < dim; col++) {
                float *mcol = gl_op_ptr(vm, regs, in->b + col);
                float s = 0;
                for (row = 0; row < dim; row++)
                    s += a[row] * mcol[row];
                t[col] = s;
            }
            for (i = 0; i < 4; i++) d[i] = t[i];
            break;
        }
        case OP_MATMAT: {
            int dim = in->imm[0], col, row, k;
            float t[16];
            for (i = 0; i < 16; i++) t[i] = 0;
            for (col = 0; col < dim; col++) {
                float *bcol = gl_op_ptr(vm, regs, in->b + col);
                for (k = 0; k < dim; k++) {
                    float *acol =
                        gl_op_ptr(vm, regs, in->a + k);
                    for (row = 0; row < dim; row++)
                        t[col * 4 + row] +=
                            acol[row] * bcol[k];
                }
            }
            for (col = 0; col < dim; col++) {
                float *dc = gl_op_ptr(vm, regs, in->dst + col);
                for (row = 0; row < 4; row++)
                    dc[row] = t[col * 4 + row];
            }
            break;
        }
        case OP_BUILTIN:
            gl_builtin_exec(in->imm[0], d, a, b, c);
            break;
        case OP_TEX: {
            float *samp = gl_op_ptr(vm, regs, in->imm[0]);
            int unit = (int)samp[0];
            float coord[4];
            for (i = 0; i < 4; i++)
                coord[i] = a[i];
            if (vm->sample)
                vm->sample(vm->tex_user, unit, in->imm[1],
                           in->imm[2], coord, b[0],
                           vm->lod_hint, d);
            else
                for (i = 0; i < 4; i++) d[i] = 0;
            break;
        }
        case OP_BITAND:
            for (i = 0; i < 4; i++)
                d[i] = (float)((int32_t)(int64_t)a[i] &
                               (int32_t)(int64_t)b[i]);
            break;
        case OP_BITOR:
            for (i = 0; i < 4; i++)
                d[i] = (float)((int32_t)(int64_t)a[i] |
                               (int32_t)(int64_t)b[i]);
            break;
        case OP_BITXOR:
            for (i = 0; i < 4; i++)
                d[i] = (float)((int32_t)(int64_t)a[i] ^
                               (int32_t)(int64_t)b[i]);
            break;
        case OP_BITNOT:
            for (i = 0; i < 4; i++)
                d[i] = (float)(~(int32_t)(int64_t)a[i]);
            break;
        case OP_SHL:
            for (i = 0; i < 4; i++)
                d[i] = (float)((uint32_t)(int64_t)a[i] <<
                               ((int)b[i] & 31));
            break;
        case OP_SHR:
            for (i = 0; i < 4; i++)
                d[i] = (float)((int32_t)(int64_t)a[i] >>
                               ((int)b[i] & 31));
            break;
        case OP_IDIV:
            for (i = 0; i < 4; i++) {
                int32_t x = (int32_t)(int64_t)a[i];
                int32_t y = (int32_t)(int64_t)b[i];
                d[i] = y != 0 ? (float)(x / y) : 0;
            }
            break;
        case OP_IMOD:
            for (i = 0; i < 4; i++) {
                int32_t x = (int32_t)(int64_t)a[i];
                int32_t y = (int32_t)(int64_t)b[i];
                d[i] = y != 0 ? (float)(x % y) : 0;
            }
            break;
        case OP_JMP:
            pc = in->imm[0];
            break;
        case OP_JZ:
            if (a[0] == 0)
                pc = in->imm[0];
            break;
        case OP_CALL: {
            struct gl_func *fn = &sh->funcs[in->imm[0]];
            if (depth >= GL_VM_MAXDEPTH)
                return;
            call_stack[depth] = pc;
            frame_stack[depth] = regs;
            depth++;
            regs = regs + in->dst * 4;
            pc = fn->code_off;
            break;
        }
        case OP_RET:
            if (depth == 0)
                return;
            depth--;
            pc = call_stack[depth];
            regs = frame_stack[depth];
            break;
        case OP_LOADIDX: {
            int idx = (int)b[0];
            float *src;
            if (in->a >= GL_GBASE)
                src = vm->globals + (in->a - GL_GBASE + idx) * 4;
            else
                src = regs + (in->a + idx) * 4;
            for (i = 0; i < 4; i++) d[i] = src[i];
            break;
        }
        case OP_STOREIDX: {
            int idx = (int)b[0];
            float *dstp;
            if (in->dst >= GL_GBASE)
                dstp = vm->globals +
                       (in->dst - GL_GBASE + idx) * 4;
            else
                dstp = regs + (in->dst + idx) * 4;
            for (i = 0; i < 4; i++) dstp[i] = c[i];
            break;
        }
        case OP_DISCARD:
            vm->discarded = 1;
            return;
        case OP_CVT:
            for (i = 0; i < 4; i++) {
                if (in->imm[0] == 1)
                    d[i] = (float)(int32_t)(int64_t)a[i];
                else if (in->imm[0] == 2)
                    d[i] = a[i] != 0 ? 1 : 0;
                else if (in->imm[0] == 3) {
                    double v = a[i];
                    if (v < 0)
                        v += 4294967296.0;
                    d[i] = (float)v;
                } else
                    d[i] = a[i];
            }
            break;
        case OP_EXTRACT: {
            int idx = (int)b[0];
            if (idx < 0) idx = 0;
            if (idx > 3) idx = 3;
            d[0] = d[1] = d[2] = d[3] = a[idx];
            break;
        }
        case OP_INSERT: {
            int idx = (int)b[0];
            float t[4];
            for (i = 0; i < 4; i++) t[i] = a[i];
            if (idx >= 0 && idx < 4)
                t[idx] = c[0];
            for (i = 0; i < 4; i++) d[i] = t[i];
            break;
        }
        default:
            break;
        }
    }
}

/* ---- GL objects & context ---- */
#define GL_MAXOBJ 128
struct gl_buffer {
    int used;
    unsigned char *data;
    int size;
    int usage;
};
/* texture storage kinds */
enum { GLTK_RGBA8, GLTK_INT, GLTK_DEPTH };
struct gl_texture {
    int used;
    int w, h, d;            /* level 0 dims (d=1 for 2D) */
    int target;             /* 0x0DE1 2D / 0x806F 3D */
    int internalformat;
    int kind;               /* GLTK_* */
    unsigned char *rgba;    /* GLTK_RGBA8, row0=bottom,
                               slices concatenated */
    int32_t *idata;         /* GLTK_INT: RGBA int32/texel */
    float *fdata;           /* GLTK_DEPTH: float/texel */
    unsigned char *mips[11];/* levels 1..11 (RGBA8) */
    int32_t *imips[11];
    int mipw[11], miph[11], mipd[11];
    int nmips;              /* generated levels beyond 0 */
    int min_filter, mag_filter;
    int wrap_s, wrap_t, wrap_r;
    int base_level, max_level;
    float min_lod, max_lod;
    int complete;
    int immutable;          /* texStorage */
};
struct gl_program {
    int used;
    int vs, fs;             /* shader object indices */
    int linked;
    char log[512];
    struct {
        char name[64];
        int vs_slot, type, arrlen;
        int loc;            /* attrib location 0..7 */
    } attribs[8];
    int nattribs;
    /* bindAttribLocation requests, applied at link */
    struct { char name[64]; int loc; } pending_loc[8];
    int npending_loc;
    struct {
        char name[64];
        int vs_slot, fs_slot, type, arrlen;
        int loc;            /* uniform location id */
    } uniforms[32];
    int nuniforms;
    float uvalues[64][4];  /* by location slot */
    struct {
        char name[64];
        int vs_slot, fs_slot, type;
        int flat;
    } varyings[8];
    int nvaryings;
    /* uniform blocks (merged across stages) */
    struct {
        char name[64];
        int binding;
        int size;
        int nmembers;
        struct {
            char name[64];
            int type, arrlen, offset;
            int vs_slot, fs_slot;
        } members[GL_MAXMEMBERS];
    } blocks[GL_MAXBLOCKS];
    int nblocks;
    /* transform feedback */
    char tf_names[8][64];
    int tf_nnames;
    int tf_mode;            /* 0x8C8C interleaved /
                               0x8C8D separate */
    struct { int vs_slot, type; } tf_resolved[8];
    int tf_nresolved;
    int fragout_mask;       /* locations written by FS */
};
struct gl_attach {
    int kind;               /* 0 none 1 texture 2 rb */
    int idx;
    int level;
    int layer;              /* 3D layer */
};
struct gl_fbo {
    int used;
    struct gl_attach color[4];
    struct gl_attach depth;
    struct gl_attach stencil;
    int draw_buffers[4];    /* attachment idx or -1 NONE */
    int read_buffer;        /* attachment idx or -1 */
};
struct gl_rb {
    int used;
    int w, h;               /* logical dims */
    int internalformat;
    int samples;            /* 0/1 = single, >1 MSAA */
    unsigned char *color;   /* RGBA8 storage (scaled) */
    int32_t *idata;         /* integer storage */
    float *depth;
    unsigned char *stencil;
};
struct gl_attrib_state {
    int enabled;
    int buffer;
    int size;               /* components */
    int type;               /* GL_FLOAT etc */
    int normalized;
    int stride;
    int offset;
    int divisor;            /* instancing */
    int integer;            /* vertexAttribIPointer */
    float current[4];
    int32_t currenti[4];
};
struct gl_vao {
    int used;
    struct gl_attrib_state attribs[8];
    int element_buffer;
};
struct gl_tfobj {
    int used;
    struct { int buffer, offset, size; } bindings[4];
};
struct gl_query {
    int used;
    int target;
    unsigned long long result;
    int active;
};
struct gl_sampler {
    int used;
    int min_filter, mag_filter;
    int wrap_s, wrap_t, wrap_r;
    float min_lod, max_lod;
};
struct gl_sync {
    int used;
};
struct gl_ctx {
    int node;               /* canvas node */
    int is2;                /* WebGL2 context */
    int w, h;               /* drawing buffer (logical) */
    /* context attributes (actual) */
    int attr_alpha, attr_depth, attr_stencil;
    int attr_antialias, attr_premult, attr_preserve;
    int ss;                 /* supersample factor 1 or 2 */
    unsigned char *color;   /* RGBA, row0=bottom, w*ss */
    float *depth;
    unsigned char *stencil;
    int viewport[4];
    int scissor[4];
    int scissor_test;
    float clear_color[4];
    float clear_depth;
    int clear_stencil;
    int depth_test, depth_func, depth_mask;
    int blend;
    /* per-draw-buffer blend/mask state */
    int blend_src[4], blend_dst[4];
    int blend_src_a[4], blend_dst_a[4];
    int blend_eq[4], blend_eq_a[4];
    float blend_color[4];
    int color_mask[4][4];
    int cull, cull_mode, front_face;
    float line_width;
    float polygon_offset_factor, polygon_offset_units;
    int polygon_offset_fill;
    int stencil_test;
    int stencil_func[2], stencil_ref[2];
    int stencil_value_mask[2], stencil_write_mask[2];
    int stencil_fail[2], stencil_zfail[2], stencil_zpass[2];
    int rasterizer_discard;
    int sample_alpha_to_coverage, sample_coverage;
    float sample_coverage_value;
    int sample_coverage_invert;
    int dither;
    struct gl_buffer buffers[GL_MAXOBJ];
    struct gl_texture textures[GL_MAXOBJ];
    struct gl_shader *shaders[GL_MAXOBJ];
    struct gl_program *programs[GL_MAXOBJ];
    struct gl_fbo fbos[GL_MAXOBJ];
    struct gl_rb rbs[GL_MAXOBJ];
    struct gl_vao vaos[GL_MAXOBJ];
    struct gl_tfobj tfobjs[GL_MAXOBJ];
    struct gl_query queries[GL_MAXOBJ];
    struct gl_sampler samplers[GL_MAXOBJ];
    struct gl_sync syncs[GL_MAXOBJ];
    int bound_array_buffer;
    int bound_element_buffer;   /* current VAO state */
    int default_element_buffer;
    int bound_uniform_buffer;
    int bound_tf_buffer;
    int bound_copy_read, bound_copy_write;
    int bound_pixel_pack, bound_pixel_unpack;
    struct { int buffer, offset, size; }
        uniform_bindings[8];
    struct { int buffer, offset, size; }
        tf_bindings[4];         /* default TF object */
    int bound_vao;              /* -1 = default */
    struct gl_attrib_state attribs[8]; /* default VAO */
    struct gl_attrib_state *cur_attribs;
    int bound_tf;               /* -1 = default */
    int tf_active, tf_paused, tf_prim_mode;
    int tf_cursor[4];           /* bytes written/binding */
    unsigned long long tf_prims_written;
    int active_query[4];        /* by target slot */
    unsigned long long query_samples;
    int active_unit;
    int bound_tex[8];           /* TEXTURE_2D per unit */
    int bound_tex3d[8];         /* TEXTURE_3D per unit */
    int bound_sampler[8];
    int bound_draw_fbo, bound_read_fbo;
    int default_draw_none;      /* drawBuffers([NONE]) */
    int bound_rb;
    int cur_program;
    int error;
    int unpack_flip_y;
    int unpack_premultiply;
    int pack_alignment;
    int unpack_alignment;
    int unpack_row_length, unpack_skip_rows;
    int unpack_skip_pixels, unpack_image_height;
    int unpack_skip_images;
    int pack_row_length;
    float *vs_globals, *fs_globals;
    int vs_globals_cap, fs_globals_cap;
    float *regs;            /* VM scratch */
    unsigned long long stat_tris, stat_frags, stat_draws;
    char vendor[64];
};
#define GL_MAXCTX 8
static struct gl_ctx *gl_ctxs[GL_MAXCTX];

static void gl_attrib_state_init(struct gl_attrib_state *a)
{
    int i;
    for (i = 0; i < 8; i++) {
        memset(&a[i], 0, sizeof a[i]);
        a[i].buffer = -1;
        a[i].size = 4;
        a[i].type = 0x1406;
        a[i].current[3] = 1;
        a[i].currenti[3] = 1;
    }
}
static void gl_ctx_alloc_default(struct gl_ctx *c)
{
    int sw = c->w * c->ss, sh = c->h * c->ss, i;
    free(c->color);
    free(c->depth);
    free(c->stencil);
    c->color = (unsigned char *)calloc((size_t)sw * sh, 4);
    c->depth = 0;
    c->stencil = 0;
    if (c->attr_depth) {
        c->depth = (float *)malloc((size_t)sw * sh *
                                   sizeof(float));
        if (c->depth)
            for (i = 0; i < sw * sh; i++)
                c->depth[i] = 1.0f;
    }
    if (c->attr_stencil)
        c->stencil = (unsigned char *)calloc(
            (size_t)sw * sh, 1);
}
static struct gl_ctx *gl_ctx_new(int node, int w, int h)
{
    int i;
    struct gl_ctx *c;
    for (i = 0; i < GL_MAXCTX; i++)
        if (!gl_ctxs[i])
            break;
    if (i >= GL_MAXCTX)
        return 0;
    c = (struct gl_ctx *)calloc(1, sizeof(struct gl_ctx));
    if (!c)
        return 0;
    gl_ctxs[i] = c;
    c->node = node;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (w > 1024) w = 1024;
    if (h > 1024) h = 1024;
    c->w = w;
    c->h = h;
    c->attr_alpha = 1;
    c->attr_depth = 1;
    c->attr_premult = 1;
    c->attr_preserve = 1;
    c->ss = 1;
    gl_ctx_alloc_default(c);
    c->viewport[2] = w;
    c->viewport[3] = h;
    c->scissor[2] = w;
    c->scissor[3] = h;
    c->clear_depth = 1.0f;
    c->depth_func = 0x0201; /* LESS */
    c->depth_mask = 1;
    for (i = 0; i < 4; i++) {
        c->blend_src[i] = 1;       /* ONE */
        c->blend_dst[i] = 0;       /* ZERO */
        c->blend_src_a[i] = 1;
        c->blend_dst_a[i] = 0;
        c->blend_eq[i] = 0x8006;   /* FUNC_ADD */
        c->blend_eq_a[i] = 0x8006;
        c->color_mask[i][0] = c->color_mask[i][1] =
            c->color_mask[i][2] = c->color_mask[i][3] = 1;
        c->uniform_bindings[i].buffer = -1;
        c->uniform_bindings[i + 4].buffer = -1;
        c->tf_bindings[i].buffer = -1;
        c->active_query[i] = -1;
    }
    c->cull_mode = 0x0405;  /* BACK */
    c->front_face = 0x0901; /* CCW */
    c->line_width = 1;
    c->dither = 1;
    for (i = 0; i < 2; i++) {
        c->stencil_func[i] = 0x0207; /* ALWAYS */
        c->stencil_value_mask[i] = 0xff;
        c->stencil_write_mask[i] = 0xff;
        c->stencil_fail[i] = 0x1E00;  /* KEEP */
        c->stencil_zfail[i] = 0x1E00;
        c->stencil_zpass[i] = 0x1E00;
    }
    c->bound_array_buffer = -1;
    c->bound_element_buffer = -1;
    c->default_element_buffer = -1;
    c->bound_uniform_buffer = -1;
    c->bound_tf_buffer = -1;
    c->bound_copy_read = -1;
    c->bound_copy_write = -1;
    c->bound_pixel_pack = -1;
    c->bound_pixel_unpack = -1;
    c->bound_vao = -1;
    c->bound_tf = -1;
    gl_attrib_state_init(c->attribs);
    c->cur_attribs = c->attribs;
    for (i = 0; i < 8; i++) {
        c->bound_tex[i] = -1;
        c->bound_tex3d[i] = -1;
        c->bound_sampler[i] = -1;
    }
    c->bound_draw_fbo = -1;
    c->bound_read_fbo = -1;
    c->bound_rb = -1;
    c->cur_program = -1;
    c->pack_alignment = 4;
    c->unpack_alignment = 4;
    c->regs = (float *)calloc(GL_MAXSLOTS * 2, 16);
    snprintf(c->vendor, sizeof c->vendor,
             "AlexPhoneOS SoftwareGL");
    return c;
}
static void gl_ctx_resize(struct gl_ctx *c, int w, int h)
{
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (w > 1024) w = 1024;
    if (h > 1024) h = 1024;
    if (w == c->w && h == c->h)
        return;
    c->w = w;
    c->h = h;
    gl_ctx_alloc_default(c);
    c->viewport[0] = 0;
    c->viewport[1] = 0;
    c->viewport[2] = w;
    c->viewport[3] = h;
}
static void gl_texture_free_data(struct gl_texture *tx)
{
    int i;
    free(tx->rgba);
    free(tx->idata);
    free(tx->fdata);
    tx->rgba = 0;
    tx->idata = 0;
    tx->fdata = 0;
    for (i = 0; i < 11; i++) {
        free(tx->mips[i]);
        free(tx->imips[i]);
        tx->mips[i] = 0;
        tx->imips[i] = 0;
    }
    tx->nmips = 0;
}
static void gl_ctx_free(struct gl_ctx *c)
{
    int i;
    if (!c)
        return;
    for (i = 0; i < GL_MAXCTX; i++)
        if (gl_ctxs[i] == c)
            gl_ctxs[i] = 0;
    for (i = 0; i < GL_MAXOBJ; i++) {
        free(c->buffers[i].data);
        gl_texture_free_data(&c->textures[i]);
        free(c->rbs[i].color);
        free(c->rbs[i].idata);
        free(c->rbs[i].depth);
        free(c->rbs[i].stencil);
        if (c->shaders[i]) {
            free(c->shaders[i]->source);
            free(c->shaders[i]->code);
            free(c->shaders[i]->ast);
            free(c->shaders[i]);
        }
        free(c->programs[i]);
    }
    free(c->color);
    free(c->depth);
    free(c->stencil);
    free(c->vs_globals);
    free(c->fs_globals);
    free(c->regs);
    free(c);
}
static int gl_alloc_obj(int *used_arr, int stride)
{
    int i;
    for (i = 0; i < GL_MAXOBJ; i++) {
        int u;
        memcpy(&u, (char *)used_arr + i * stride, sizeof u);
        if (!u)
            return i;
    }
    return -1;
}

/* current draw target. Storage dims = w*scale; scale 2
   for MSAA renderbuffers and antialiased default
   framebuffer (2x supersampling, box resolve). */
struct gl_target {
    int is_fbo;
    int w, h;               /* logical dims */
    int scale;
    int msaa;
    struct {
        unsigned char *color;   /* RGBA8 or NULL */
        int32_t *idata;         /* integer or NULL */
    } att[4];
    float *depth;
    unsigned char *stencil;
    int draw_buffers[4];    /* attachment idx or -1 */
    int read_buffer;
};
/* internalformat classification:
   0 colour RGBA8, 1 integer, 2 depth, 3 stencil,
   4 depth+stencil */
static int gl_format_kind(int fmt)
{
    switch (fmt) {
    case 0x8D48: /* STENCIL_INDEX8 */
        return 3;
    case 0x81A5: case 0x81A6: case 0x8CAC: /* DEPTH16/24/32F */
    case 0x1902: /* DEPTH_COMPONENT */
        return 2;
    case 0x88F0: case 0x8CAD: case 0x84F9:
        return 4; /* DEPTH24_STENCIL8 / 32F_STENCIL8 */
    /* integer formats: R/RG family + RGB(A) I/UI family */
    case 0x8231: case 0x8232: case 0x8233: case 0x8234:
    case 0x8235: case 0x8236: case 0x8237: case 0x8238:
    case 0x8239: case 0x823A: case 0x823B: case 0x823C:
    case 0x8D70: case 0x8D71: case 0x8D72: case 0x8D73:
    case 0x8D74: case 0x8D75: case 0x8D76: case 0x8D77:
    case 0x8D78: case 0x8D79: case 0x8D7A: case 0x8D7B:
    case 0x8D7C: case 0x8D7D: case 0x8D7E: case 0x8D7F:
    case 0x8D80: case 0x8D81: case 0x8D82: case 0x8D83:
    case 0x8D84: case 0x8D85: case 0x8D86: case 0x8D87:
    case 0x8D88: case 0x8D89: case 0x8D8A: case 0x8D8B:
    case 0x8D8C: case 0x8D8D: case 0x8D8E: case 0x8D8F:
    case 0x906F: /* RGB10_A2UI */
        return 1;
    default:
        return 0;
    }
}
/* resolve one attachment to storage pointers + dims */
static int gl_attach_resolve(struct gl_ctx *c,
                             struct gl_attach *at,
                             unsigned char **color,
                             int32_t **idata,
                             float **depth,
                             unsigned char **stencil,
                             int *w, int *h, int *scale)
{
    *color = 0;
    *idata = 0;
    *depth = 0;
    *stencil = 0;
    *scale = 1;
    if (at->kind == 1) { /* texture */
        struct gl_texture *tx;
        if (at->idx < 0 || at->idx >= GL_MAXOBJ)
            return 0;
        tx = &c->textures[at->idx];
        if (!tx->used || tx->w <= 0)
            return 0;
        if (at->level == 0) {
            *w = tx->w;
            *h = tx->h;
            if (tx->kind == GLTK_INT) {
                if (!tx->idata) return 0;
                *idata = tx->idata +
                         (size_t)at->layer * tx->w * tx->h * 4;
            } else if (tx->kind == GLTK_DEPTH) {
                if (!tx->fdata) return 0;
                *depth = tx->fdata +
                         (size_t)at->layer * tx->w * tx->h;
            } else {
                if (!tx->rgba) return 0;
                *color = tx->rgba +
                         (size_t)at->layer * tx->w * tx->h * 4;
            }
        } else {
            int li = at->level - 1;
            if (li < 0 || li >= 11 || li >= tx->nmips)
                return 0;
            *w = tx->mipw[li];
            *h = tx->miph[li];
            if (tx->kind == GLTK_INT) {
                if (!tx->imips[li]) return 0;
                *idata = tx->imips[li] +
                         (size_t)at->layer * *w * *h * 4;
            } else {
                if (!tx->mips[li]) return 0;
                *color = tx->mips[li] +
                         (size_t)at->layer * *w * *h * 4;
            }
        }
        return 1;
    }
    if (at->kind == 2) { /* renderbuffer */
        struct gl_rb *rb;
        if (at->idx < 0 || at->idx >= GL_MAXOBJ)
            return 0;
        rb = &c->rbs[at->idx];
        if (!rb->used || rb->w <= 0)
            return 0;
        *w = rb->w;
        *h = rb->h;
        *scale = rb->samples > 1 ? 2 : 1;
        *color = rb->color;
        *idata = rb->idata;
        *depth = rb->depth;
        *stencil = rb->stencil;
        return 1;
    }
    return 0;
}
static int gl_get_target_fbo(struct gl_ctx *c, int fbo_idx,
                             struct gl_target *t)
{
    int i, have = 0;
    memset(t, 0, sizeof *t);
    t->scale = 1;
    if (fbo_idx >= 0) {
        struct gl_fbo *f = &c->fbos[fbo_idx];
        t->is_fbo = 1;
        for (i = 0; i < 4; i++) {
            t->draw_buffers[i] = f->draw_buffers[i];
            if (f->color[i].kind) {
                int w, h, sc;
                unsigned char *col;
                int32_t *id;
                float *dep;
                unsigned char *st;
                if (!gl_attach_resolve(c, &f->color[i],
                                       &col, &id, &dep,
                                       &st, &w, &h, &sc))
                    return 0;
                t->att[i].color = col;
                t->att[i].idata = id;
                if (!have) {
                    t->w = w;
                    t->h = h;
                    t->scale = sc;
                    have = 1;
                }
            }
        }
        t->read_buffer = f->read_buffer;
        if (f->depth.kind) {
            int w, h, sc;
            unsigned char *col;
            int32_t *id;
            unsigned char *st;
            if (gl_attach_resolve(c, &f->depth, &col, &id,
                                  &t->depth, &st, &w, &h,
                                  &sc)) {
                if (!have) {
                    t->w = w;
                    t->h = h;
                    t->scale = sc;
                    have = 1;
                }
                if (st && !t->stencil)
                    t->stencil = st;
            }
        }
        if (f->stencil.kind) {
            int w, h, sc;
            unsigned char *col;
            int32_t *id;
            float *dep;
            if (gl_attach_resolve(c, &f->stencil, &col,
                                  &id, &dep, &t->stencil,
                                  &w, &h, &sc) && !have) {
                t->w = w;
                t->h = h;
                t->scale = sc;
                have = 1;
            }
        }
        t->msaa = t->scale > 1;
        return have;
    }
    t->is_fbo = 0;
    t->w = c->w;
    t->h = c->h;
    t->scale = c->ss;
    t->att[0].color = c->color;
    t->depth = c->depth;
    t->stencil = c->stencil;
    t->draw_buffers[0] = c->default_draw_none ? -1 : 0;
    t->draw_buffers[1] = t->draw_buffers[2] =
        t->draw_buffers[3] = -1;
    t->read_buffer = c->default_draw_none ? -1 : 0;
    return t->att[0].color != 0;
}
static int gl_get_target(struct gl_ctx *c,
                         struct gl_target *t)
{
    return gl_get_target_fbo(c, c->bound_draw_fbo, t);
}
static int gl_get_read_target(struct gl_ctx *c,
                              struct gl_target *t)
{
    return gl_get_target_fbo(c, c->bound_read_fbo, t);
}

/* texture sampling */
static float gl_wrap_coord(float u, int wrap)
{
    if (wrap == 0x2901) { /* REPEAT */
        u = u - floorf(u);
    } else if (wrap == 0x8370) { /* MIRRORED_REPEAT */
        float f = floorf(u);
        u = u - f;
        if (((int)f & 1) != 0)
            u = 1 - u;
    } else { /* CLAMP_TO_EDGE */
        if (u < 0) u = 0;
        if (u > 1) u = 1;
    }
    return u;
}
static int gl_wrap_index(int x, int n, int wrap)
{
    if (wrap == 0x2901) { /* REPEAT */
        x %= n;
        if (x < 0) x += n;
        return x;
    }
    if (wrap == 0x8370) { /* MIRRORED_REPEAT */
        int period = 2 * n;
        x %= period;
        if (x < 0) x += period;
        if (x >= n) x = period - 1 - x;
        return x;
    }
    if (x < 0) return 0;
    if (x >= n) return n - 1;
    return x;
}
/* level dims; level 0 = base */
static void gl_level_dims(struct gl_texture *tx, int level,
                          int *w, int *h, int *d)
{
    if (level <= 0) {
        *w = tx->w; *h = tx->h; *d = tx->d;
    } else if (level - 1 < tx->nmips) {
        *w = tx->mipw[level - 1];
        *h = tx->miph[level - 1];
        *d = tx->mipd[level - 1];
    } else {
        *w = tx->w >> level; if (*w < 1) *w = 1;
        *h = tx->h >> level; if (*h < 1) *h = 1;
        *d = tx->d >> level; if (*d < 1) *d = 1;
    }
}
/* raw texel fetch at integer coords (already wrapped) */
static void gl_texel(struct gl_texture *tx, int level,
                     int x, int y, int z, float out[4])
{
    int w, h, d, i;
    size_t idx;
    gl_level_dims(tx, level, &w, &h, &d);
    if (z < 0) z = 0;
    if (z >= d) z = d - 1;
    idx = ((size_t)z * h + y) * w + x;
    if (tx->kind == GLTK_INT) {
        const int32_t *p;
        if (level == 0) {
            if (!tx->idata) goto black;
            p = tx->idata + idx * 4;
        } else {
            if (level - 1 >= tx->nmips ||
                !tx->imips[level - 1])
                goto black;
            p = tx->imips[level - 1] + idx * 4;
        }
        for (i = 0; i < 4; i++)
            out[i] = (float)p[i];
        return;
    }
    if (tx->kind == GLTK_DEPTH) {
        float v;
        if (level != 0 || !tx->fdata)
            goto black;
        v = tx->fdata[idx];
        out[0] = out[1] = out[2] = v;
        out[3] = 1;
        return;
    }
    {
        const unsigned char *p;
        if (level == 0) {
            if (!tx->rgba) goto black;
            p = tx->rgba + idx * 4;
        } else {
            if (level - 1 >= tx->nmips ||
                !tx->mips[level - 1])
                goto black;
            p = tx->mips[level - 1] + idx * 4;
        }
        for (i = 0; i < 4; i++)
            out[i] = p[i] / 255.0f;
        return;
    }
black:
    out[0] = out[1] = out[2] = 0;
    out[3] = 1;
}
struct gl_samp_params {
    int min_filter, mag_filter;
    int wrap_s, wrap_t, wrap_r;
    float min_lod, max_lod;
};
/* sample one level with nearest/linear */
static void gl_sample_level(struct gl_texture *tx,
                            struct gl_samp_params *sp,
                            int level, int linear,
                            float u, float v, float wcoord,
                            float out[4])
{
    int w, h, d, i;
    gl_level_dims(tx, level, &w, &h, &d);
    u = gl_wrap_coord(u, sp->wrap_s);
    v = gl_wrap_coord(v, sp->wrap_t);
    if (tx->target == 0x806F)
        wcoord = gl_wrap_coord(wcoord, sp->wrap_r);
    if (!linear || tx->kind == GLTK_INT) {
        int xi = gl_wrap_index((int)(u * w), w, sp->wrap_s);
        int yi = gl_wrap_index((int)(v * h), h, sp->wrap_t);
        int zi = tx->target == 0x806F
                     ? gl_wrap_index((int)(wcoord * d), d,
                                     sp->wrap_r)
                     : 0;
        gl_texel(tx, level, xi, yi, zi, out);
        return;
    }
    {
        float fx = u * w - 0.5f;
        float fy = v * h - 0.5f;
        float fz = tx->target == 0x806F
                       ? wcoord * d - 0.5f : 0;
        int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
        int z0 = (int)floorf(fz);
        float ax = fx - x0, ay = fy - y0, az = fz - z0;
        float acc[4] = { 0, 0, 0, 0 };
        int dx, dy, dz, nz = tx->target == 0x806F ? 2 : 1;
        if (nz == 1)
            az = 0;
        for (dz = 0; dz < nz; dz++)
            for (dy = 0; dy < 2; dy++)
                for (dx = 0; dx < 2; dx++) {
                    float wgt = (dx ? ax : 1 - ax) *
                                (dy ? ay : 1 - ay) *
                                (nz == 2
                                     ? (dz ? az : 1 - az)
                                     : 1.0f);
                    float t4[4];
                    gl_texel(tx, level,
                             gl_wrap_index(x0 + dx, w,
                                           sp->wrap_s),
                             gl_wrap_index(y0 + dy, h,
                                           sp->wrap_t),
                             gl_wrap_index(z0 + dz, d,
                                           sp->wrap_r),
                             t4);
                    for (i = 0; i < 4; i++)
                        acc[i] += t4[i] * wgt;
                }
        for (i = 0; i < 4; i++)
            out[i] = acc[i];
    }
}
static int gl_is_pot(int n) { return n > 0 && (n & (n - 1)) == 0; }
static void gl_vm_sample(void *user, int unit, int mode,
                         int sampbase, const float coord[4],
                         float lod, float lod_hint,
                         float out[4])
{
    struct gl_ctx *c = (struct gl_ctx *)user;
    struct gl_texture *tx;
    struct gl_samp_params sp;
    int is3d = sampbase == GT_SAMP3 ||
               sampbase == GT_ISAMP3 ||
               sampbase == GT_USAMP3;
    int idx, i;
    float u = coord[0], v = coord[1], w = coord[2];
    out[0] = out[1] = out[2] = 0;
    out[3] = 1;
    if (unit < 0 || unit >= 8)
        return;
    idx = is3d ? c->bound_tex3d[unit] : c->bound_tex[unit];
    if (idx < 0)
        return;
    tx = &c->textures[idx];
    if (!tx->used || tx->w <= 0 || !tx->complete)
        return;
    sp.min_filter = tx->min_filter;
    sp.mag_filter = tx->mag_filter;
    sp.wrap_s = tx->wrap_s;
    sp.wrap_t = tx->wrap_t;
    sp.wrap_r = tx->wrap_r;
    sp.min_lod = tx->min_lod;
    sp.max_lod = tx->max_lod;
    if (c->bound_sampler[unit] >= 0) {
        struct gl_sampler *sm =
            &c->samplers[c->bound_sampler[unit]];
        if (sm->used) {
            sp.min_filter = sm->min_filter;
            sp.mag_filter = sm->mag_filter;
            sp.wrap_s = sm->wrap_s;
            sp.wrap_t = sm->wrap_t;
            sp.wrap_r = sm->wrap_r;
            sp.min_lod = sm->min_lod;
            sp.max_lod = sm->max_lod;
        }
    }
    if (mode == 4) { /* textureSize: lod in coord[0] */
        int lw, lh, ld, level = (int)coord[0];
        if (level < 0) level = 0;
        gl_level_dims(tx, level, &lw, &lh, &ld);
        out[0] = (float)lw;
        out[1] = (float)lh;
        out[2] = (float)ld;
        out[3] = 1;
        return;
    }
    if (mode == 3) { /* texelFetch: integer coords */
        int level = (int)lod;
        int lw, lh, ld;
        if (level < 0) level = 0;
        gl_level_dims(tx, level, &lw, &lh, &ld);
        gl_texel(tx, level,
                 gl_wrap_index((int)coord[0], lw, 0x812F),
                 gl_wrap_index((int)coord[1], lh, 0x812F),
                 gl_wrap_index((int)coord[2], ld, 0x812F),
                 out);
        return;
    }
    if (mode == 1 && coord[3] != 0) { /* proj */
        u /= coord[3];
        v /= coord[3];
        w /= coord[3];
    }
    /* WebGL1 NPOT completeness */
    if (!c->is2 &&
        (!gl_is_pot(tx->w) || !gl_is_pot(tx->h))) {
        int mip = sp.min_filter >= 0x2700 &&
                  sp.min_filter <= 0x2703;
        if (mip || sp.wrap_s != 0x812F ||
            sp.wrap_t != 0x812F)
            return; /* incomplete: (0,0,0,1) */
    }
    {
        int mip_filter = sp.min_filter >= 0x2700 &&
                         sp.min_filter <= 0x2703;
        float eff_lod;
        int maxlevel = tx->nmips;
        if (tx->max_level < maxlevel)
            maxlevel = tx->max_level;
        if (mode == 2)
            eff_lod = lod;
        else {
            float texels = lod_hint *
                           (tx->w > tx->h ? tx->w : tx->h);
            eff_lod = texels > 1 ? log2f(texels) : 0;
            if (mode == 5)
                eff_lod += lod; /* bias */
        }
        if (eff_lod < sp.min_lod) eff_lod = sp.min_lod;
        if (eff_lod > sp.max_lod) eff_lod = sp.max_lod;
        if (!mip_filter || eff_lod <= 0) {
            int linear = eff_lod <= 0
                             ? sp.mag_filter == 0x2601
                             : sp.min_filter == 0x2601;
            gl_sample_level(tx, &sp, tx->base_level,
                            linear, u, v, w, out);
            return;
        }
        /* minification with mipmaps */
        {
            float fl = eff_lod;
            int l0, l1;
            float frac;
            int trilinear =
                sp.min_filter == 0x2703 ||
                sp.min_filter == 0x2702;
            int linear_in_level =
                sp.min_filter == 0x2701 ||
                sp.min_filter == 0x2703;
            if (fl > maxlevel) fl = (float)maxlevel;
            if (trilinear) {
                l0 = (int)floorf(fl);
                frac = fl - l0;
                l1 = l0 + 1;
                if (l1 > maxlevel) {
                    l1 = maxlevel;
                    frac = 0;
                }
            } else {
                l0 = (int)(fl + 0.5f);
                if (l0 > maxlevel) l0 = maxlevel;
                l1 = l0;
                frac = 0;
            }
            gl_sample_level(tx, &sp, tx->base_level + l0,
                            linear_in_level, u, v, w, out);
            if (frac > 0 && l1 != l0) {
                float o2[4];
                gl_sample_level(tx, &sp,
                                tx->base_level + l1,
                                linear_in_level, u, v, w,
                                o2);
                for (i = 0; i < 4; i++)
                    out[i] = out[i] * (1 - frac) +
                             o2[i] * frac;
            }
        }
    }
}

/* ---- rasterizer ---- */
struct gl_vertex {
    float clip[4];
    float psize;
    float vary[8][4];
};
static float gl_half_to_float(unsigned short h);
static float gl_read_attrib_comp(const unsigned char *p,
                                 int type, int normalized)
{
    switch (type) {
    case 0x1406: { /* FLOAT */
        float f;
        memcpy(&f, p, 4);
        return f;
    }
    case 0x1403: { /* UNSIGNED_SHORT */
        unsigned short v;
        memcpy(&v, p, 2);
        return normalized ? v / 65535.0f : (float)v;
    }
    case 0x1402: { /* SHORT */
        short v;
        memcpy(&v, p, 2);
        if (normalized) {
            float f = v / 32767.0f;
            return f < -1 ? -1 : f;
        }
        return (float)v;
    }
    case 0x1401: /* UNSIGNED_BYTE */
        return normalized ? *p / 255.0f : (float)*p;
    case 0x1400: /* BYTE */
        if (normalized) {
            float f = (signed char)*p / 127.0f;
            return f < -1 ? -1 : f;
        }
        return (float)(signed char)*p;
    case 0x1404: { /* INT */
        int32_t v;
        memcpy(&v, p, 4);
        return normalized ? v / 2147483647.0f : (float)v;
    }
    case 0x1405: { /* UNSIGNED_INT */
        uint32_t v;
        memcpy(&v, p, 4);
        return normalized ? v / 4294967295.0f : (float)v;
    }
    case 0x140B: { /* HALF_FLOAT */
        unsigned short v;
        memcpy(&v, p, 2);
        return gl_half_to_float(v);
    }
    default:
        return 0;
    }
}
static int gl_type_size(int type)
{
    switch (type) {
    case 0x1406: case 0x1404: case 0x1405: return 4;
    case 0x1403: case 0x1402: case 0x140B: return 2;
    default: return 1;
    }
}

/* prepare globals for a draw: zero, init block, uniforms,
   uniform-block members from bound UBOs (std140) */
static void gl_prepare_globals(struct gl_ctx *c,
                               struct gl_program *prog,
                               struct gl_shader *sh,
                               float **store, int *cap,
                               int is_vs)
{
    int need = sh->nglobal_slots + 8;
    int i;
    struct gl_vmctx vm;
    if (*cap < need) {
        free(*store);
        *store = (float *)calloc((size_t)need, 16);
        *cap = need;
    }
    memset(*store, 0, (size_t)need * 16);
    memset(&vm, 0, sizeof vm);
    vm.sh = sh;
    vm.globals = *store;
    vm.tex_user = c;
    vm.sample = gl_vm_sample;
    gl_vm_run(&vm, sh->init_off, c->regs);
    for (i = 0; i < prog->nuniforms; i++) {
        int s = is_vs ? prog->uniforms[i].vs_slot
                      : prog->uniforms[i].fs_slot;
        int n = gt_nslots(prog->uniforms[i].type);
        int arr = prog->uniforms[i].arrlen;
        int j;
        if (s < 0)
            continue;
        if (arr > 0)
            n *= arr;
        for (j = 0; j < n && prog->uniforms[i].loc + j < 64;
             j++)
            memcpy(*store + (s + j) * 4,
                   prog->uvalues[prog->uniforms[i].loc + j],
                   16);
    }
    /* uniform blocks */
    for (i = 0; i < prog->nblocks; i++) {
        int binding = prog->blocks[i].binding;
        int bufidx, boff, j;
        const unsigned char *data;
        int dsize;
        if (binding < 0 || binding >= 8)
            continue;
        bufidx = c->uniform_bindings[binding].buffer;
        boff = c->uniform_bindings[binding].offset;
        if (bufidx < 0 || bufidx >= GL_MAXOBJ ||
            !c->buffers[bufidx].data)
            continue; /* unbound: members stay zero */
        data = c->buffers[bufidx].data;
        dsize = c->buffers[bufidx].size;
        for (j = 0; j < prog->blocks[i].nmembers; j++) {
            int slot = is_vs
                ? prog->blocks[i].members[j].vs_slot
                : prog->blocks[i].members[j].fs_slot;
            int type = prog->blocks[i].members[j].type;
            int arr = prog->blocks[i].members[j].arrlen;
            int off = boff +
                      prog->blocks[i].members[j].offset;
            int elems = arr > 0 ? arr : 1;
            int e, col, row;
            int dim = gt_is_mat(type)
                          ? (GT_SHAPE(type) == 4 ? 2
                             : GT_SHAPE(type) == 5 ? 3 : 4)
                          : 0;
            int ncomp = gt_ncomp(type);
            if (slot < 0)
                continue;
            for (e = 0; e < elems; e++) {
                int estr = gt_is_mat(type) ? dim * 16 : 16;
                int eoff = off + (arr > 0 ? e * estr : 0);
                int eslot = slot + e * gt_nslots(type);
                if (gt_is_mat(type)) {
                    for (col = 0; col < dim; col++)
                        for (row = 0; row < dim; row++) {
                            int o = eoff + col * 16 +
                                    row * 4;
                            float v = 0;
                            if (o + 4 <= dsize)
                                memcpy(&v, data + o, 4);
                            (*store)[(eslot + col) * 4 +
                                     row] = v;
                        }
                } else {
                    int k;
                    for (k = 0; k < ncomp && k < 4; k++) {
                        int o = eoff + k * 4;
                        float v = 0;
                        if (o + 4 <= dsize) {
                            if (GT_BASE(type) == GT_FLOAT)
                                memcpy(&v, data + o, 4);
                            else {
                                int32_t iv;
                                memcpy(&iv, data + o, 4);
                                v = GT_BASE(type) ==
                                            GT_BOOL
                                        ? (iv != 0 ? 1 : 0)
                                        : (float)iv;
                            }
                        }
                        (*store)[eslot * 4 + k] = v;
                    }
                    if (ncomp < 4)
                        (*store)[eslot * 4 + 3] =
                            ncomp == 3 ? 1 : 0;
                }
            }
        }
    }
}

static float gl_half_to_float(unsigned short h)
{
    int sign = (h >> 15) & 1;
    int exp = (h >> 10) & 31;
    int frac = h & 1023;
    float v;
    if (exp == 0)
        v = frac / 1024.0f * 0.00006103515625f;
    else if (exp == 31)
        v = frac ? 0 : 3.4028235e38f;
    else {
        int e = exp - 15;
        float m = 1.0f + frac / 1024.0f;
        v = m;
        while (e > 0) { v *= 2; e--; }
        while (e < 0) { v /= 2; e++; }
    }
    return sign ? -v : v;
}
static void gl_run_vertex(struct gl_ctx *c,
                          struct gl_program *prog,
                          struct gl_shader *vs, int index,
                          int instance,
                          struct gl_vertex *out)
{
    struct gl_vmctx vm;
    int i, j;
    /* attribs (by location, divisor-aware) */
    for (i = 0; i < prog->nattribs; i++) {
        float *dst = c->vs_globals +
                     prog->attribs[i].vs_slot * 4;
        struct gl_attrib_state *as =
            &c->cur_attribs[prog->attribs[i].loc];
        int fetch = as->divisor > 0
                        ? instance / as->divisor
                        : index;
        dst[0] = dst[1] = dst[2] = 0;
        dst[3] = 1;
        if (as->enabled && as->buffer >= 0) {
            struct gl_buffer *buf = &c->buffers[as->buffer];
            int stride = as->stride ? as->stride
                         : as->size * gl_type_size(as->type);
            int off = as->offset + fetch * stride;
            for (j = 0; j < as->size && j < 4; j++) {
                int o = off + j * gl_type_size(as->type);
                if (buf->data && o >= 0 &&
                    o + gl_type_size(as->type) <= buf->size)
                    dst[j] = gl_read_attrib_comp(
                        buf->data + o, as->type,
                        as->integer ? 0 : as->normalized);
            }
        } else if (as->integer) {
            for (j = 0; j < 4; j++)
                dst[j] = (float)as->currenti[j];
        } else {
            for (j = 0; j < 4; j++)
                dst[j] = as->current[j];
        }
    }
    /* defaults + built-in ids */
    c->vs_globals[GL_GPOS * 4 + 3] = 1;
    c->vs_globals[GL_GPSIZE * 4] = 1;
    c->vs_globals[GL_GVID * 4] = (float)index;
    c->vs_globals[GL_GIID * 4] = (float)instance;
    memset(&vm, 0, sizeof vm);
    vm.sh = vs;
    vm.globals = c->vs_globals;
    vm.tex_user = c;
    vm.sample = gl_vm_sample;
    gl_vm_run(&vm, gl_find_func(vs, "main")->code_off,
              c->regs);
    for (i = 0; i < 4; i++)
        out->clip[i] = c->vs_globals[GL_GPOS * 4 + i];
    out->psize = c->vs_globals[GL_GPSIZE * 4];
    for (i = 0; i < prog->nvaryings; i++)
        for (j = 0; j < 4; j++)
            out->vary[i][j] =
                c->vs_globals[prog->varyings[i].vs_slot * 4 + j];
}

/* transform feedback capture of one vertex (pre-clip) */
static void gl_tf_capture(struct gl_ctx *c,
                          struct gl_program *prog)
{
    int i, j;
    if (!c->tf_active || c->tf_paused)
        return;
    for (i = 0; i < prog->tf_nresolved; i++) {
        int bind = prog->tf_mode == 0x8C8D ? i : 0;
        int bufidx, boff, bsize;
        struct gl_buffer *buf;
        int ncomp = gt_ncomp(prog->tf_resolved[i].type);
        int nslots = gt_nslots(prog->tf_resolved[i].type);
        if (bind >= 4)
            continue;
        if (c->bound_tf >= 0) {
            bufidx = c->tfobjs[c->bound_tf]
                         .bindings[bind].buffer;
            boff = c->tfobjs[c->bound_tf]
                       .bindings[bind].offset;
            bsize = c->tfobjs[c->bound_tf]
                        .bindings[bind].size;
        } else {
            bufidx = c->tf_bindings[bind].buffer;
            boff = c->tf_bindings[bind].offset;
            bsize = c->tf_bindings[bind].size;
        }
        if (bufidx < 0 || bufidx >= GL_MAXOBJ)
            continue;
        buf = &c->buffers[bufidx];
        if (!buf->data)
            continue;
        if (bsize <= 0)
            bsize = buf->size - boff;
        for (j = 0; j < nslots; j++) {
            int k, n = ncomp - j * 4;
            if (n > 4) n = 4;
            if (n < 0) n = 0;
            for (k = 0; k < n; k++) {
                float v = c->vs_globals[
                    (prog->tf_resolved[i].vs_slot + j) * 4 +
                    k];
                int o = boff + c->tf_cursor[bind];
                if (o + 4 <= buf->size &&
                    c->tf_cursor[bind] + 4 <= bsize) {
                    if (GT_BASE(prog->tf_resolved[i]
                                    .type) == GT_FLOAT)
                        memcpy(buf->data + o, &v, 4);
                    else {
                        int32_t iv = (int32_t)(int64_t)v;
                        memcpy(buf->data + o, &iv, 4);
                    }
                }
                c->tf_cursor[bind] += 4;
            }
        }
    }
}

static int gl_cmp_pass(int func, float a, float b)
{
    switch (func) {
    case 0x0200: return 0;              /* NEVER */
    case 0x0201: return a < b;          /* LESS */
    case 0x0202: return a == b;         /* EQUAL */
    case 0x0203: return a <= b;         /* LEQUAL */
    case 0x0204: return a > b;          /* GREATER */
    case 0x0205: return a != b;         /* NOTEQUAL */
    case 0x0206: return a >= b;         /* GEQUAL */
    default: return 1;                  /* ALWAYS */
    }
}
static unsigned char gl_stencil_op_apply(int op,
                                         unsigned char cur,
                                         int ref)
{
    switch (op) {
    case 0x1E00: return cur;                    /* KEEP */
    case 0: return 0;                          /* ZERO */
    case 0x1E01: return (unsigned char)ref;     /* REPLACE */
    case 0x1E02: return cur == 255 ? 255 : cur + 1;
    case 0x1E03: return cur == 0 ? 0 : cur - 1;
    case 0x150A: return (unsigned char)~cur;    /* INVERT */
    case 0x8507: return (unsigned char)(cur + 1);
    case 0x8508: return (unsigned char)(cur - 1);
    default: return cur;
    }
}

/* fragment: returns 1 if written. px/py are storage
   coords (logical * target scale). */
static int gl_run_fragment(struct gl_ctx *c,
                           struct gl_program *prog,
                           struct gl_shader *fs,
                           struct gl_target *tgt,
                           int px, int py, float depth,
                           float vary[8][4], int front,
                           float pcoord[2], float lod_hint)
{
    struct gl_vmctx vm;
    float *fc;
    int i, j;
    int sw = tgt->w * tgt->scale;
    int sh = tgt->h * tgt->scale;
    int side = front ? 0 : 1;
    int stencil_pass = 1, depth_pass = 1;
    size_t pidx;
    if (c->scissor_test) {
        int sx = c->scissor[0] * tgt->scale;
        int sy = c->scissor[1] * tgt->scale;
        int swd = c->scissor[2] * tgt->scale;
        int sht = c->scissor[3] * tgt->scale;
        if (px < sx || px >= sx + swd ||
            py < sy || py >= sy + sht)
            return 0;
    }
    if (px < 0 || py < 0 || px >= sw || py >= sh)
        return 0;
    pidx = (size_t)py * sw + px;
    if (tgt->stencil && c->stencil_test) {
        int cur = tgt->stencil[pidx] &
                  c->stencil_value_mask[side];
        int ref = c->stencil_ref[side] &
                  c->stencil_value_mask[side];
        stencil_pass = gl_cmp_pass(c->stencil_func[side],
                                   (float)ref, (float)cur);
    }
    if (tgt->depth && c->depth_test) {
        float cur = tgt->depth[pidx];
        depth_pass = gl_cmp_pass(c->depth_func, depth, cur);
    }
    if (!stencil_pass || !depth_pass) {
        /* stencil op for fail paths still applies */
        if (tgt->stencil && c->stencil_test) {
            int op = !stencil_pass
                         ? c->stencil_fail[side]
                         : c->stencil_zfail[side];
            unsigned char nv = gl_stencil_op_apply(
                op, tgt->stencil[pidx],
                c->stencil_ref[side]);
            int wm = c->stencil_write_mask[side];
            tgt->stencil[pidx] =
                (unsigned char)((nv & wm) |
                                (tgt->stencil[pidx] & ~wm));
        }
        return 0;
    }
    for (i = 0; i < prog->nvaryings; i++) {
        float *dstv = c->fs_globals +
                      prog->varyings[i].fs_slot * 4;
        for (j = 0; j < 4; j++)
            dstv[j] = vary[i][j];
    }
    fc = c->fs_globals + GL_GFCOORD * 4;
    fc[0] = (px + 0.5f) / tgt->scale;
    fc[1] = (py + 0.5f) / tgt->scale;
    fc[2] = depth;
    fc[3] = 1;
    c->fs_globals[GL_GFRONT * 4] = front ? 1 : 0;
    c->fs_globals[GL_GPCOORD * 4] = pcoord ? pcoord[0] : 0;
    c->fs_globals[GL_GPCOORD * 4 + 1] = pcoord ? pcoord[1] : 0;
    for (i = 0; i < 16; i++)
        c->fs_globals[GL_GFCOLOR * 4 + i] = 0;
    memset(&vm, 0, sizeof vm);
    vm.sh = fs;
    vm.globals = c->fs_globals;
    vm.tex_user = c;
    vm.sample = gl_vm_sample;
    vm.lod_hint = lod_hint;
    gl_vm_run(&vm, gl_find_func(fs, "main")->code_off,
              c->regs);
    if (vm.discarded)
        return 0;
    c->stat_frags++;
    c->query_samples++;
    /* stencil zpass + depth write */
    if (tgt->stencil && c->stencil_test) {
        unsigned char nv = gl_stencil_op_apply(
            c->stencil_zpass[side], tgt->stencil[pidx],
            c->stencil_ref[side]);
        int wm = c->stencil_write_mask[side];
        tgt->stencil[pidx] =
            (unsigned char)((nv & wm) |
                            (tgt->stencil[pidx] & ~wm));
    }
    if (tgt->depth && c->depth_mask)
        tgt->depth[pidx] = depth;
    /* colour writes per draw buffer */
    for (i = 0; i < 4; i++) {
        int att = tgt->draw_buffers[i];
        float src[4];
        if (att < 0 || att > 3)
            continue;
        if (!tgt->att[att].color && !tgt->att[att].idata)
            continue;
        for (j = 0; j < 4; j++)
            src[j] = c->fs_globals[(GL_GFCOLOR + att) * 4 +
                                   j];
        if (tgt->att[att].idata) {
            int32_t *dp = tgt->att[att].idata + pidx * 4;
            for (j = 0; j < 4; j++)
                if (c->color_mask[i][j])
                    dp[j] = (int32_t)(int64_t)src[j];
            continue;
        }
        {
            unsigned char *dst =
                tgt->att[att].color + pidx * 4;
            float dstf[4];
            for (j = 0; j < 4; j++) {
                if (src[j] < 0) src[j] = 0;
                if (src[j] > 1) src[j] = 1;
                dstf[j] = dst[j] / 255.0f;
            }
            if (c->blend) {
                float outv[4];
                int ch;
                for (ch = 0; ch < 4; ch++) {
                    int ssel = ch < 3 ? c->blend_src[i]
                                      : c->blend_src_a[i];
                    int dsel = ch < 3 ? c->blend_dst[i]
                                      : c->blend_dst_a[i];
                    int eq = ch < 3 ? c->blend_eq[i]
                                    : c->blend_eq_a[i];
                    float s, dd, v;
#define GL_BF(sel) \
    ((sel) == 0 ? 0.0f : (sel) == 1 ? 1.0f : \
     (sel) == 0x0300 ? src[ch] : \
     (sel) == 0x0301 ? 1 - src[ch] : \
     (sel) == 0x0302 ? src[3] : \
     (sel) == 0x0303 ? 1 - src[3] : \
     (sel) == 0x0304 ? dstf[3] : \
     (sel) == 0x0305 ? 1 - dstf[3] : \
     (sel) == 0x0306 ? dstf[ch] : \
     (sel) == 0x0307 ? 1 - dstf[ch] : \
     (sel) == 0x0308 ? (src[3] < 1 - dstf[3] \
                        ? src[3] : 1 - dstf[3]) : \
     (sel) == 0x8001 ? c->blend_color[ch] : \
     (sel) == 0x8002 ? 1 - c->blend_color[ch] : \
     (sel) == 0x8003 ? c->blend_color[3] : \
     (sel) == 0x8004 ? 1 - c->blend_color[3] : 1.0f)
                    s = GL_BF(ssel);
                    dd = GL_BF(dsel);
#undef GL_BF
                    if (eq == 0x8007)
                        v = src[ch] * s - dstf[ch] * dd;
                    else if (eq == 0x800B)
                        v = dstf[ch] * dd - src[ch] * s;
                    else if (eq == 0x8008) /* MIN */
                        v = src[ch] < dstf[ch] ? src[ch]
                                               : dstf[ch];
                    else if (eq == 0x800A) /* MAX */
                        v = src[ch] > dstf[ch] ? src[ch]
                                               : dstf[ch];
                    else
                        v = src[ch] * s + dstf[ch] * dd;
                    outv[ch] = v;
                }
                for (j = 0; j < 4; j++)
                    src[j] = outv[j];
            }
            for (j = 0; j < 4; j++) {
                float v;
                if (!c->color_mask[i][j])
                    continue;
                v = src[j];
                if (v < 0) v = 0;
                if (v > 1) v = 1;
                dst[j] = (unsigned char)(v * 255.0f + 0.5f);
            }
            if (!tgt->is_fbo && !c->attr_alpha)
                dst[3] = 255;
        }
    }
    return 1;
}

/* clip polygon against one plane: dist = a*x+b*y+c*z+d*w */
static int gl_clip_plane(struct gl_vertex *in, int n,
                         struct gl_vertex *out,
                         float pa, float pb, float pc,
                         float pd)
{
    int i, m = 0;
    for (i = 0; i < n; i++) {
        struct gl_vertex *cur = &in[i];
        struct gl_vertex *prv = &in[(i + n - 1) % n];
        float dc = pa * cur->clip[0] + pb * cur->clip[1] +
                   pc * cur->clip[2] + pd * cur->clip[3];
        float dp = pa * prv->clip[0] + pb * prv->clip[1] +
                   pc * prv->clip[2] + pd * prv->clip[3];
        if ((dc >= 0) != (dp >= 0)) {
            float t = dp / (dp - dc);
            struct gl_vertex *o = &out[m++];
            int j, k;
            for (j = 0; j < 4; j++)
                o->clip[j] = prv->clip[j] +
                             (cur->clip[j] - prv->clip[j]) * t;
            o->psize = prv->psize +
                       (cur->psize - prv->psize) * t;
            for (j = 0; j < 8; j++)
                for (k = 0; k < 4; k++)
                    o->vary[j][k] =
                        prv->vary[j][k] +
                        (cur->vary[j][k] - prv->vary[j][k]) * t;
        }
        if (dc >= 0)
            out[m++] = *cur;
    }
    return m;
}

static void gl_raster_tri(struct gl_ctx *c,
                          struct gl_program *prog,
                          struct gl_shader *fs,
                          struct gl_target *tgt,
                          struct gl_vertex *v0,
                          struct gl_vertex *v1,
                          struct gl_vertex *v2)
{
    struct gl_vertex poly[16], tmp[16];
    int n = 3, i;
    static const float planes[6][4] = {
        { 1, 0, 0, 1 }, { -1, 0, 0, 1 },
        { 0, 1, 0, 1 }, { 0, -1, 0, 1 },
        { 0, 0, 1, 1 }, { 0, 0, -1, 1 }
    };
    poly[0] = *v0;
    poly[1] = *v1;
    poly[2] = *v2;
    for (i = 0; i < 6 && n > 0; i++) {
        n = gl_clip_plane(poly, n, tmp, planes[i][0],
                          planes[i][1], planes[i][2],
                          planes[i][3]);
        memcpy(poly, tmp, sizeof(struct gl_vertex) * n);
    }
    if (n < 3)
        return;
    /* fan triangulate */
    for (i = 1; i + 1 < n; i++) {
        struct gl_vertex *a = &poly[0];
        struct gl_vertex *b = &poly[i];
        struct gl_vertex *d = &poly[i + 1];
        float sx[3], sy[3], sz[3], iw[3];
        float area, deriv;
        int front, k;
        int minx, maxx, miny, maxy, px, py;
        struct gl_vertex *vs[3] = { a, b, d };
        for (k = 0; k < 3; k++) {
            float w = vs[k]->clip[3];
            float nx, ny, nz;
            if (w == 0)
                w = 1e-9f;
            nx = vs[k]->clip[0] / w;
            ny = vs[k]->clip[1] / w;
            nz = vs[k]->clip[2] / w;
            sx[k] = c->viewport[0] +
                    (nx * 0.5f + 0.5f) * c->viewport[2];
            sy[k] = c->viewport[1] +
                    (ny * 0.5f + 0.5f) * c->viewport[3];
            sz[k] = nz * 0.5f + 0.5f;
            iw[k] = 1.0f / w;
        }
        area = (sx[1] - sx[0]) * (sy[2] - sy[0]) -
               (sy[1] - sy[0]) * (sx[2] - sx[0]);
        if (area == 0)
            continue;
        front = (c->front_face == 0x0901) == (area > 0);
        if (c->cull) {
            if (c->cull_mode == 0x0405 && !front)
                continue;
            if (c->cull_mode == 0x0404 && front)
                continue;
            if (c->cull_mode == 0x0408)
                continue;
        }
        minx = (int)floorf(sx[0] < sx[1]
                               ? (sx[0] < sx[2] ? sx[0] : sx[2])
                               : (sx[1] < sx[2] ? sx[1] : sx[2]));
        maxx = (int)ceilf(sx[0] > sx[1]
                              ? (sx[0] > sx[2] ? sx[0] : sx[2])
                              : (sx[1] > sx[2] ? sx[1] : sx[2]));
        miny = (int)floorf(sy[0] < sy[1]
                               ? (sy[0] < sy[2] ? sy[0] : sy[2])
                               : (sy[1] < sy[2] ? sy[1] : sy[2]));
        maxy = (int)ceilf(sy[0] > sy[1]
                              ? (sy[0] > sy[2] ? sy[0] : sy[2])
                              : (sy[1] > sy[2] ? sy[1] : sy[2]));
        if (minx < 0) minx = 0;
        if (miny < 0) miny = 0;
        if (maxx > tgt->w * tgt->scale)
            maxx = tgt->w * tgt->scale;
        if (maxy > tgt->h * tgt->scale)
            maxy = tgt->h * tgt->scale;
        {
            /* LOD approximation: max screen-space
               derivative of any varying component
               (uv units per logical pixel) */
            int vi, ci;
            deriv = 0;
            for (vi = 0; vi < prog->nvaryings; vi++) {
                if (prog->varyings[vi].flat)
                    continue;
                for (ci = 0; ci < 4; ci++) {
                    float d1 = vs[1]->vary[vi][ci] -
                               vs[0]->vary[vi][ci];
                    float d2 = vs[2]->vary[vi][ci] -
                               vs[0]->vary[vi][ci];
                    float gx = (d1 * (sy[2] - sy[0]) -
                                d2 * (sy[1] - sy[0])) / area;
                    float gy = (d2 * (sx[1] - sx[0]) -
                                d1 * (sx[2] - sx[0])) / area;
                    if (gx < 0) gx = -gx;
                    if (gy < 0) gy = -gy;
                    if (gx > deriv) deriv = gx;
                    if (gy > deriv) deriv = gy;
                }
            }
            deriv *= tgt->scale;
        }
        for (py = miny; py < maxy; py++) {
            for (px = minx; px < maxx; px++) {
                float fx = px + 0.5f, fy = py + 0.5f;
                float w0 = ((sx[1] - fx) * (sy[2] - fy) -
                            (sy[1] - fy) * (sx[2] - fx)) / area;
                float w1 = ((sx[2] - fx) * (sy[0] - fy) -
                            (sy[2] - fy) * (sx[0] - fx)) / area;
                float w2 = 1 - w0 - w1;
                float vary[8][4];
                float depth, denom;
                int vi, ci;
                /* top-left fill rule: shared edges are
                   drawn exactly once (blend correctness) */
                {
                    float sgn = area > 0 ? 1.0f : -1.0f;
                    float ws[3] = { w0, w1, w2 };
                    int ei, inside = 1;
                    for (ei = 0; ei < 3; ei++) {
                        int p = (ei + 1) % 3, q = (ei + 2) % 3;
                        float dy = (sy[q] - sy[p]) * sgn;
                        float dx = (sx[q] - sx[p]) * sgn;
                        if (ws[ei] < 0 ||
                            (ws[ei] == 0 &&
                             !(dy < 0 || (dy == 0 && dx < 0))))
                            inside = 0;
                    }
                    if (!inside)
                        continue;
                }
                depth = w0 * sz[0] + w1 * sz[1] + w2 * sz[2];
                if (c->polygon_offset_fill)
                    depth += c->polygon_offset_units *
                             0.00001f;
                denom = w0 * iw[0] + w1 * iw[1] + w2 * iw[2];
                for (vi = 0; vi < prog->nvaryings; vi++)
                    for (ci = 0; ci < 4; ci++) {
                        float num;
                        if (prog->varyings[vi].flat) {
                            vary[vi][ci] =
                                vs[0]->vary[vi][ci];
                            continue;
                        }
                        num =
                            w0 * iw[0] * vs[0]->vary[vi][ci] +
                            w1 * iw[1] * vs[1]->vary[vi][ci] +
                            w2 * iw[2] * vs[2]->vary[vi][ci];
                        vary[vi][ci] =
                            denom != 0 ? num / denom : 0;
                    }
                gl_run_fragment(c, prog, fs, tgt, px, py,
                                depth, vary, front, 0,
                                deriv);
            }
        }
        c->stat_tris++;
    }
}

static void gl_raster_point(struct gl_ctx *c,
                            struct gl_program *prog,
                            struct gl_shader *fs,
                            struct gl_target *tgt,
                            struct gl_vertex *v)
{
    float w = v->clip[3];
    float nx, ny, nz, cx, cy, size;
    int x0, x1, y0, y1, px, py;
    if (w <= 0)
        return;
    nx = v->clip[0] / w;
    ny = v->clip[1] / w;
    nz = v->clip[2] / w;
    if (nx < -1 || nx > 1 || ny < -1 || ny > 1 ||
        nz < -1 || nz > 1)
        return;
    cx = c->viewport[0] + (nx * 0.5f + 0.5f) *
                              c->viewport[2];
    cy = c->viewport[1] + (ny * 0.5f + 0.5f) *
                              c->viewport[3];
    size = v->psize * tgt->scale;
    if (size < 1) size = 1;
    if (size > 256 * tgt->scale) size = 256 * tgt->scale;
    x0 = (int)floorf(cx - size / 2);
    x1 = (int)ceilf(cx + size / 2);
    y0 = (int)floorf(cy - size / 2);
    y1 = (int)ceilf(cy + size / 2);
    for (py = y0; py < y1; py++)
        for (px = x0; px < x1; px++) {
            float pc[2];
            pc[0] = (px + 0.5f - (cx - size / 2)) / size;
            pc[1] = 1 - (py + 0.5f - (cy - size / 2)) / size;
            gl_run_fragment(c, prog, fs, tgt, px, py,
                            nz * 0.5f + 0.5f, v->vary, 1, pc,
                            0);
        }
}

static void gl_raster_line(struct gl_ctx *c,
                           struct gl_program *prog,
                           struct gl_shader *fs,
                           struct gl_target *tgt,
                           struct gl_vertex *a,
                           struct gl_vertex *b)
{
    /* clip segment against the 6 planes parametrically */
    float t0 = 0, t1 = 1;
    int i;
    static const float planes[6][4] = {
        { 1, 0, 0, 1 }, { -1, 0, 0, 1 },
        { 0, 1, 0, 1 }, { 0, -1, 0, 1 },
        { 0, 0, 1, 1 }, { 0, 0, -1, 1 }
    };
    struct gl_vertex va = *a, vb = *b;
    for (i = 0; i < 6; i++) {
        float da = planes[i][0] * a->clip[0] +
                   planes[i][1] * a->clip[1] +
                   planes[i][2] * a->clip[2] +
                   planes[i][3] * a->clip[3];
        float db = planes[i][0] * b->clip[0] +
                   planes[i][1] * b->clip[1] +
                   planes[i][2] * b->clip[2] +
                   planes[i][3] * b->clip[3];
        if (da < 0 && db < 0)
            return;
        if (da < 0) {
            float t = da / (da - db);
            if (t > t0) t0 = t;
        }
        if (db < 0) {
            float t = da / (da - db);
            if (t < t1) t1 = t;
        }
    }
    if (t0 > t1)
        return;
    {
        int j, k;
        for (j = 0; j < 4; j++) {
            va.clip[j] = a->clip[j] +
                         (b->clip[j] - a->clip[j]) * t0;
            vb.clip[j] = a->clip[j] +
                         (b->clip[j] - a->clip[j]) * t1;
        }
        for (j = 0; j < 8; j++)
            for (k = 0; k < 4; k++) {
                va.vary[j][k] = a->vary[j][k] +
                    (b->vary[j][k] - a->vary[j][k]) * t0;
                vb.vary[j][k] = a->vary[j][k] +
                    (b->vary[j][k] - a->vary[j][k]) * t1;
            }
    }
    {
        float sx[2], sy[2], sz[2], iw[2];
        struct gl_vertex *vs[2] = { &va, &vb };
        float dx, dy, len;
        int steps, s;
        for (i = 0; i < 2; i++) {
            float w = vs[i]->clip[3];
            if (w == 0) w = 1e-9f;
            sx[i] = c->viewport[0] +
                    (vs[i]->clip[0] / w * 0.5f + 0.5f) *
                        c->viewport[2];
            sy[i] = c->viewport[1] +
                    (vs[i]->clip[1] / w * 0.5f + 0.5f) *
                        c->viewport[3];
            sz[i] = vs[i]->clip[2] / w * 0.5f + 0.5f;
            iw[i] = 1.0f / w;
        }
        dx = sx[1] - sx[0];
        dy = sy[1] - sy[0];
        len = sqrtf(dx * dx + dy * dy);
        steps = (int)(len + 0.5f);
        if (steps < 1) steps = 1;
        for (s = 0; s <= steps; s++) {
            float t = (float)s / steps;
            float fx = sx[0] + dx * t;
            float fy = sy[0] + dy * t;
            float vary[8][4];
            float denom = (1 - t) * iw[0] + t * iw[1];
            int vi, ci;
            for (vi = 0; vi < prog->nvaryings; vi++)
                for (ci = 0; ci < 4; ci++) {
                    float num;
                    if (prog->varyings[vi].flat) {
                        vary[vi][ci] = va.vary[vi][ci];
                        continue;
                    }
                    num = (1 - t) * iw[0] *
                              va.vary[vi][ci] +
                          t * iw[1] * vb.vary[vi][ci];
                    vary[vi][ci] = denom != 0 ? num / denom : 0;
                }
            gl_run_fragment(c, prog, fs, tgt,
                            (int)floorf(fx), (int)floorf(fy),
                            (1 - t) * sz[0] + t * sz[1],
                            vary, 1, 0, 0);
        }
    }
}

static void gl_draw_instanced(struct gl_ctx *c, int mode,
                              int first, int count,
                              const int *indices,
                              int instances)
{
    struct gl_program *prog;
    struct gl_shader *vs, *fs;
    struct gl_target tgt;
    struct gl_vertex *verts;
    int i, inst;
    int saved_vp[4];
    unsigned long long prims = 0;
    if (c->cur_program < 0 || count <= 0 || instances <= 0)
        return;
    prog = c->programs[c->cur_program];
    if (!prog->linked)
        return;
    vs = c->shaders[prog->vs];
    fs = c->shaders[prog->fs];
    if (!vs || !fs || !gl_get_target(c, &tgt))
        return;
    if (count > 100000)
        count = 100000;
    if (instances > 100000)
        instances = 100000;
    verts = (struct gl_vertex *)malloc(
        sizeof(struct gl_vertex) * count);
    if (!verts)
        return;
    gl_prepare_globals(c, prog, vs, &c->vs_globals,
                       &c->vs_globals_cap, 1);
    gl_prepare_globals(c, prog, fs, &c->fs_globals,
                       &c->fs_globals_cap, 0);
    /* scale viewport into storage coords */
    memcpy(saved_vp, c->viewport, sizeof saved_vp);
    for (i = 0; i < 4; i++)
        c->viewport[i] *= tgt.scale;
    c->stat_draws++;
    for (inst = 0; inst < instances; inst++) {
        for (i = 0; i < count; i++) {
            int idx = indices ? indices[i] : first + i;
            gl_run_vertex(c, prog, vs, idx, inst,
                          &verts[i]);
            gl_tf_capture(c, prog);
        }
        if (c->tf_active && !c->tf_paused) {
            switch (mode) {
            case 0x0004: prims += count / 3; break;
            case 0x0005: case 0x0006:
                prims += count >= 3 ? count - 2 : 0;
                break;
            case 0x0000: prims += count; break;
            case 0x0001: prims += count / 2; break;
            case 0x0002: prims += count; break;
            case 0x0003:
                prims += count >= 2 ? count - 1 : 0;
                break;
            default: break;
            }
        }
        if (c->rasterizer_discard)
            continue;
        switch (mode) {
        case 0x0004: /* TRIANGLES */
            for (i = 0; i + 2 < count; i += 3)
                gl_raster_tri(c, prog, fs, &tgt, &verts[i],
                              &verts[i + 1], &verts[i + 2]);
            break;
        case 0x0005: /* TRIANGLE_STRIP */
            for (i = 0; i + 2 < count; i++) {
                if (i & 1)
                    gl_raster_tri(c, prog, fs, &tgt,
                                  &verts[i + 1], &verts[i],
                                  &verts[i + 2]);
                else
                    gl_raster_tri(c, prog, fs, &tgt,
                                  &verts[i], &verts[i + 1],
                                  &verts[i + 2]);
            }
            break;
        case 0x0006: /* TRIANGLE_FAN */
            for (i = 1; i + 1 < count; i++)
                gl_raster_tri(c, prog, fs, &tgt, &verts[0],
                              &verts[i], &verts[i + 1]);
            break;
        case 0x0000: /* POINTS */
            for (i = 0; i < count; i++)
                gl_raster_point(c, prog, fs, &tgt,
                                &verts[i]);
            break;
        case 0x0001: /* LINES */
            for (i = 0; i + 1 < count; i += 2)
                gl_raster_line(c, prog, fs, &tgt,
                               &verts[i], &verts[i + 1]);
            break;
        case 0x0002: /* LINE_LOOP */
            for (i = 0; i < count; i++)
                gl_raster_line(c, prog, fs, &tgt, &verts[i],
                               &verts[(i + 1) % count]);
            break;
        case 0x0003: /* LINE_STRIP */
            for (i = 0; i + 1 < count; i++)
                gl_raster_line(c, prog, fs, &tgt, &verts[i],
                               &verts[i + 1]);
            break;
        default:
            c->error = 0x0500; /* INVALID_ENUM */
            break;
        }
    }
    c->tf_prims_written += prims;
    memcpy(c->viewport, saved_vp, sizeof saved_vp);
    free(verts);
}
static void gl_draw(struct gl_ctx *c, int mode, int first,
                    int count, const int *indices)
{
    gl_draw_instanced(c, mode, first, count, indices, 1);
}

/* present: flip rows (downsampling when supersampled),
   hand to canvas surface */
static void gl_present(struct gl_ctx *c)
{
    unsigned char *flip;
    int x, y, ch;
    if (!c->color)
        return;
    flip = (unsigned char *)malloc((size_t)c->w * c->h * 4);
    if (!flip)
        return;
    for (y = 0; y < c->h; y++)
        for (x = 0; x < c->w; x++) {
            unsigned char *dp =
                flip + ((size_t)y * c->w + x) * 4;
            int sy = c->h - 1 - y;
            if (c->ss == 1) {
                memcpy(dp,
                       c->color +
                           ((size_t)sy * c->w + x) * 4,
                       4);
            } else {
                int dx, dy;
                for (ch = 0; ch < 4; ch++) {
                    int sum = 0;
                    for (dy = 0; dy < 2; dy++)
                        for (dx = 0; dx < 2; dx++)
                            sum += c->color[
                                ((size_t)(sy * 2 + dy) *
                                     (c->w * 2) +
                                 x * 2 + dx) * 4 + ch];
                    dp[ch] = (unsigned char)((sum + 2) / 4);
                }
            }
            if (!c->attr_alpha)
                dp[3] = 255;
        }
    dom_canvas_put_pixels(c->node, 0, 0, c->w, c->h, flip,
                          0, 0, c->w, c->h);
    free(flip);
}

/* ---- JS API ---- */
extern void js_host_marker(const char *text);
extern int dom_canvas_size(int node, int *w, int *h);
extern int dom_canvas_ensure(int node);
extern int dom_canvas_get_pixels(int node, int x, int y,
                                 int w, int h,
                                 unsigned char *out);

static JSClassID gl_js_ctx_class;
static JSClassID gl_js_ctx2_class;
static JSClassID gl_js_ext_class;
static JSClassID gl_js_obj_class[12];
enum {
    GLO_BUFFER, GLO_SHADER, GLO_PROGRAM, GLO_TEXTURE,
    GLO_FBO, GLO_RB, GLO_UNILOC, GLO_VAO, GLO_TF,
    GLO_QUERY, GLO_SAMPLER, GLO_SYNC
};
static struct {
    int node;
    JSValue val;
    struct gl_ctx *ctx;
} gl_js_table[GL_MAXCTX];

static JSValue gl_js_wrap(JSContext *ctx, int kind, int idx)
{
    JSValue o = JS_NewObjectClass(ctx, gl_js_obj_class[kind]);
    if (JS_IsException(o))
        return o;
    JS_SetOpaque(o, (void *)(intptr_t)(idx + 1));
    return o;
}
static int gl_js_unwrap(JSContext *ctx, JSValueConst v,
                        int kind)
{
    void *p;
    (void)ctx;
    if (JS_IsNull(v) || JS_IsUndefined(v))
        return -1;
    p = JS_GetOpaque(v, gl_js_obj_class[kind]);
    if (!p)
        return -2;
    return (int)(intptr_t)p - 1;
}
static struct gl_ctx *gl_js_self(JSContext *ctx,
                                 JSValueConst t)
{
    struct gl_ctx *c =
        (struct gl_ctx *)JS_GetOpaque(t, gl_js_ctx_class);
    if (!c)
        c = (struct gl_ctx *)JS_GetOpaque(t,
                                          gl_js_ctx2_class);
    if (!c)
        c = (struct gl_ctx *)JS_GetOpaque(t,
                                          gl_js_ext_class);
    (void)ctx;
    return c;
}
static int gl_arg_int(JSContext *ctx, int argc,
                      JSValueConst *argv, int i, int dflt)
{
    int32_t v;
    if (i >= argc || JS_ToInt32(ctx, &v, argv[i]) < 0)
        return dflt;
    return v;
}
static double gl_arg_num(JSContext *ctx, int argc,
                         JSValueConst *argv, int i, double d)
{
    double v;
    if (i >= argc || JS_ToFloat64(ctx, &v, argv[i]) < 0)
        return d;
    return v;
}
static int gl_arg_bool(JSContext *ctx, int argc,
                       JSValueConst *argv, int i)
{
    if (i >= argc)
        return 0;
    return JS_ToBool(ctx, argv[i]) > 0;
}
/* bytes of a typed array / ArrayBuffer; returns length
   or -1. Caller frees *out_free (JSValue to free). */
static int gl_arg_bytes(JSContext *ctx, JSValueConst v,
                        const unsigned char **out,
                        JSValue *out_free)
{
    size_t off = 0, len = 0, bpe = 1, blen = 0;
    JSValue buf;
    unsigned char *p;
    *out = 0;
    *out_free = JS_UNDEFINED;
    if (JS_IsNull(v) || JS_IsUndefined(v))
        return -1;
    buf = JS_GetTypedArrayBuffer(ctx, v, &off, &len, &bpe);
    if (!JS_IsException(buf)) {
        p = JS_GetArrayBuffer(ctx, &blen, buf);
        if (!p) {
            JS_FreeValue(ctx, buf);
            return -1;
        }
        *out = p + off;
        *out_free = buf;
        return (int)len;
    }
    JS_FreeValue(ctx, JS_GetException(ctx));
    p = JS_GetArrayBuffer(ctx, &blen, v);
    if (p) {
        *out = p;
        return (int)blen;
    }
    JS_FreeValue(ctx, JS_GetException(ctx));
    return -1;
}
/* float list from typed array or plain JS array */
static int gl_arg_floats(JSContext *ctx, JSValueConst v,
                         float *out, int cap)
{
    const unsigned char *bytes;
    JSValue freeme;
    int len = gl_arg_bytes(ctx, v, &bytes, &freeme);
    int i, n;
    if (len >= 0) {
        /* guess element type by constructor name is
           overkill: Float32Array is the norm; check
           BYTES_PER_ELEMENT */
        JSValue bpe_v = JS_GetPropertyStr(ctx, v,
                                          "BYTES_PER_ELEMENT");
        int bpe = 4;
        if (!JS_IsException(bpe_v))
            JS_ToInt32(ctx, &bpe, bpe_v);
        JS_FreeValue(ctx, bpe_v);
        n = len / bpe;
        if (n > cap)
            n = cap;
        for (i = 0; i < n; i++) {
            if (bpe == 4) {
                float f;
                memcpy(&f, bytes + i * 4, 4);
                out[i] = f;
            } else if (bpe == 8) {
                double dd;
                memcpy(&dd, bytes + i * 8, 8);
                out[i] = (float)dd;
            } else if (bpe == 2) {
                short s;
                memcpy(&s, bytes + i * 2, 2);
                out[i] = (float)s;
            } else {
                out[i] = (float)bytes[i];
            }
        }
        if (!JS_IsUndefined(freeme))
            JS_FreeValue(ctx, freeme);
        return n;
    }
    /* plain array */
    {
        JSValue lv = JS_GetPropertyStr(ctx, v, "length");
        int32_t alen = 0;
        if (JS_IsException(lv))
            return -1;
        JS_ToInt32(ctx, &alen, lv);
        JS_FreeValue(ctx, lv);
        n = alen > cap ? cap : alen;
        for (i = 0; i < n; i++) {
            JSValue e = JS_GetPropertyUint32(ctx, v, i);
            double dd = 0;
            if (!JS_IsException(e))
                JS_ToFloat64(ctx, &dd, e);
            JS_FreeValue(ctx, e);
            out[i] = (float)dd;
        }
        return n;
    }
}
static int gl_arg_ints(JSContext *ctx, JSValueConst v,
                       int *out, int cap)
{
    float tmp[64];
    int n, i;
    if (cap > 64)
        cap = 64;
    n = gl_arg_floats(ctx, v, tmp, cap);
    for (i = 0; i < n; i++)
        out[i] = (int)tmp[i];
    return n;
}

static int gl_link_program(struct gl_ctx *c,
                           struct gl_program *prog)
{
    struct gl_shader *vs = c->shaders[prog->vs];
    struct gl_shader *fs = c->shaders[prog->fs];
    int i, j, loc;
    int used_loc[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    prog->linked = 0;
    prog->log[0] = 0;
    prog->nattribs = 0;
    prog->nuniforms = 0;
    prog->nvaryings = 0;
    prog->nblocks = 0;
    prog->tf_nresolved = 0;
    prog->fragout_mask = 0;
    memset(prog->uvalues, 0, sizeof prog->uvalues);
    if (!vs || !fs || !vs->compiled || !fs->compiled) {
        snprintf(prog->log, sizeof prog->log,
                 "ERROR: shader not compiled");
        return 0;
    }
    if (vs->is300 != fs->is300) {
        snprintf(prog->log, sizeof prog->log,
                 "ERROR: vertex/fragment shader GLSL "
                 "versions differ");
        return 0;
    }
    /* attribs + locations (layout > bindAttribLocation >
       first free) */
    for (i = 0; i < vs->nsyms; i++) {
        struct gl_sym *sy = &vs->syms[i];
        int want = -1, k;
        if (sy->scope >= 0 || sy->kind != SYM_ATTR)
            continue;
        if (prog->nattribs >= 8) {
            snprintf(prog->log, sizeof prog->log,
                     "ERROR: too many attributes");
            return 0;
        }
        if (sy->layout_loc >= 0)
            want = sy->layout_loc;
        else
            for (k = 0; k < prog->npending_loc; k++)
                if (strcmp(prog->pending_loc[k].name,
                           sy->name) == 0)
                    want = prog->pending_loc[k].loc;
        if (want >= 8) {
            snprintf(prog->log, sizeof prog->log,
                     "ERROR: attribute location out of "
                     "range (cap 8)");
            return 0;
        }
        if (want >= 0 && used_loc[want]) {
            snprintf(prog->log, sizeof prog->log,
                     "ERROR: attribute location %d "
                     "already used", want);
            return 0;
        }
        if (want < 0) {
            for (k = 0; k < 8; k++)
                if (!used_loc[k]) {
                    want = k;
                    break;
                }
        }
        used_loc[want] = 1;
        strcpy(prog->attribs[prog->nattribs].name, sy->name);
        prog->attribs[prog->nattribs].vs_slot = sy->slot;
        prog->attribs[prog->nattribs].type = sy->type;
        prog->attribs[prog->nattribs].arrlen = sy->arrlen;
        prog->attribs[prog->nattribs].loc = want;
        prog->nattribs++;
    }
    /* varyings: every FS varying must exist in VS */
    for (i = 0; i < fs->nsyms; i++) {
        struct gl_sym *sy = &fs->syms[i];
        struct gl_sym *m = 0;
        if (sy->scope >= 0 || sy->kind != SYM_VARYING)
            continue;
        for (j = 0; j < vs->nsyms; j++)
            if (vs->syms[j].scope < 0 &&
                vs->syms[j].kind == SYM_VARYING &&
                strcmp(vs->syms[j].name, sy->name) == 0)
                m = &vs->syms[j];
        if (!m) {
            snprintf(prog->log, sizeof prog->log,
                     "ERROR: varying '%s' not declared in "
                     "vertex shader", sy->name);
            return 0;
        }
        if (m->type != sy->type) {
            snprintf(prog->log, sizeof prog->log,
                     "ERROR: varying '%s' type mismatch",
                     sy->name);
            return 0;
        }
        if (prog->nvaryings >= 8) {
            snprintf(prog->log, sizeof prog->log,
                     "ERROR: too many varyings");
            return 0;
        }
        strcpy(prog->varyings[prog->nvaryings].name,
               sy->name);
        prog->varyings[prog->nvaryings].vs_slot = m->slot;
        prog->varyings[prog->nvaryings].fs_slot = sy->slot;
        prog->varyings[prog->nvaryings].type = sy->type;
        prog->varyings[prog->nvaryings].flat =
            sy->flat || m->flat;
        if ((GT_BASE(sy->type) == GT_INT ||
             GT_BASE(sy->type) == GT_UINT ||
             GT_BASE(sy->type) == GT_BOOL) &&
            !prog->varyings[prog->nvaryings].flat &&
            vs->is300) {
            snprintf(prog->log, sizeof prog->log,
                     "ERROR: integer varying '%s' must "
                     "be flat", sy->name);
            return 0;
        }
        prog->nvaryings++;
    }
    /* uniforms from both stages (block members excluded;
       they are reached through the block) */
    loc = 0;
    for (i = 0; i < 2; i++) {
        struct gl_shader *sh = i == 0 ? vs : fs;
        for (j = 0; j < sh->nsyms; j++) {
            struct gl_sym *sy = &sh->syms[j];
            int k, found = -1;
            if (sy->scope >= 0 || sy->kind != SYM_UNIFORM ||
                sy->block >= 0)
                continue;
            for (k = 0; k < prog->nuniforms; k++)
                if (strcmp(prog->uniforms[k].name,
                           sy->name) == 0)
                    found = k;
            if (found >= 0) {
                if (prog->uniforms[found].type != sy->type) {
                    snprintf(prog->log, sizeof prog->log,
                             "ERROR: uniform '%s' type "
                             "mismatch", sy->name);
                    return 0;
                }
                if (i == 0)
                    prog->uniforms[found].vs_slot = sy->slot;
                else
                    prog->uniforms[found].fs_slot = sy->slot;
                continue;
            }
            if (prog->nuniforms >= 32) {
                snprintf(prog->log, sizeof prog->log,
                         "ERROR: too many uniforms");
                return 0;
            }
            k = prog->nuniforms++;
            strcpy(prog->uniforms[k].name, sy->name);
            prog->uniforms[k].vs_slot = i == 0 ? sy->slot : -1;
            prog->uniforms[k].fs_slot = i == 1 ? sy->slot : -1;
            prog->uniforms[k].type = sy->type;
            prog->uniforms[k].arrlen = sy->arrlen;
            prog->uniforms[k].loc = loc;
            loc += gt_nslots(sy->type) *
                   (sy->arrlen > 0 ? sy->arrlen : 1);
            if (loc > 64) {
                snprintf(prog->log, sizeof prog->log,
                         "ERROR: uniform slots exceed cap 64");
                return 0;
            }
        }
    }
    /* uniform blocks merged across stages */
    for (i = 0; i < 2; i++) {
        struct gl_shader *sh = i == 0 ? vs : fs;
        int bi;
        for (bi = 0; bi < sh->nblocks; bi++) {
            struct gl_block *sb = &sh->blocks[bi];
            int k, found = -1, mi;
            for (k = 0; k < prog->nblocks; k++)
                if (strcmp(prog->blocks[k].name,
                           sb->name) == 0)
                    found = k;
            if (found < 0) {
                if (prog->nblocks >= GL_MAXBLOCKS) {
                    snprintf(prog->log, sizeof prog->log,
                             "ERROR: too many uniform "
                             "blocks");
                    return 0;
                }
                found = prog->nblocks++;
                memset(&prog->blocks[found], 0,
                       sizeof prog->blocks[found]);
                strcpy(prog->blocks[found].name, sb->name);
                prog->blocks[found].binding = sb->binding;
                prog->blocks[found].size = sb->size;
                prog->blocks[found].nmembers = sb->nmembers;
                for (mi = 0; mi < sb->nmembers; mi++) {
                    strcpy(prog->blocks[found]
                               .members[mi].name,
                           sb->members[mi].name);
                    prog->blocks[found].members[mi].type =
                        sb->members[mi].type;
                    prog->blocks[found].members[mi].arrlen =
                        sb->members[mi].arrlen;
                    prog->blocks[found].members[mi].offset =
                        sb->members[mi].offset;
                    prog->blocks[found].members[mi].vs_slot =
                        -1;
                    prog->blocks[found].members[mi].fs_slot =
                        -1;
                }
            } else if (prog->blocks[found].size != sb->size ||
                       prog->blocks[found].nmembers !=
                           sb->nmembers) {
                snprintf(prog->log, sizeof prog->log,
                         "ERROR: uniform block '%s' layout "
                         "differs between stages",
                         sb->name);
                return 0;
            }
            for (mi = 0; mi < sb->nmembers; mi++) {
                if (i == 0)
                    prog->blocks[found].members[mi].vs_slot =
                        sb->members[mi].slot;
                else
                    prog->blocks[found].members[mi].fs_slot =
                        sb->members[mi].slot;
            }
        }
    }
    /* transform feedback varyings resolve against VS outs */
    for (i = 0; i < prog->tf_nnames; i++) {
        struct gl_sym *m = 0;
        for (j = 0; j < vs->nsyms; j++)
            if (vs->syms[j].scope < 0 &&
                vs->syms[j].kind == SYM_VARYING &&
                strcmp(vs->syms[j].name,
                       prog->tf_names[i]) == 0)
                m = &vs->syms[j];
        if (!m) {
            snprintf(prog->log, sizeof prog->log,
                     "ERROR: transform feedback varying "
                     "'%s' not a vertex output",
                     prog->tf_names[i]);
            return 0;
        }
        prog->tf_resolved[prog->tf_nresolved].vs_slot =
            m->slot;
        prog->tf_resolved[prog->tf_nresolved].type =
            m->type;
        prog->tf_nresolved++;
    }
    for (i = 0; i < fs->nfragouts; i++)
        prog->fragout_mask |= 1 << fs->fragouts[i].location;
    prog->linked = 1;
    return 1;
}

static int gl_gltype_of(int type)
{
    switch (type) {
    case GT(GT_FLOAT, 0): return 0x1406;
    case GT(GT_FLOAT, 1): return 0x8B50;
    case GT(GT_FLOAT, 2): return 0x8B51;
    case GT(GT_FLOAT, 3): return 0x8B52;
    case GT(GT_INT, 0): return 0x1404;
    case GT(GT_INT, 1): return 0x8B53;
    case GT(GT_INT, 2): return 0x8B54;
    case GT(GT_INT, 3): return 0x8B55;
    case GT(GT_BOOL, 0): return 0x8B56;
    case GT(GT_BOOL, 1): return 0x8B57;
    case GT(GT_BOOL, 2): return 0x8B58;
    case GT(GT_BOOL, 3): return 0x8B59;
    case GT(GT_FLOAT, 4): return 0x8B5A;
    case GT(GT_FLOAT, 5): return 0x8B5B;
    case GT(GT_FLOAT, 6): return 0x8B5C;
    case GT(GT_SAMP, 0): return 0x8B5E;
    case GT(GT_UINT, 0): return 0x1405;
    case GT(GT_UINT, 1): return 0x8DC6;
    case GT(GT_UINT, 2): return 0x8DC7;
    case GT(GT_UINT, 3): return 0x8DC8;
    case GT(GT_SAMP3, 0): return 0x8B5F;
    case GT(GT_ISAMP, 0): return 0x8DCA;
    case GT(GT_USAMP, 0): return 0x8DD2;
    case GT(GT_ISAMP3, 0): return 0x8DCB;
    case GT(GT_USAMP3, 0): return 0x8DD3;
    default: return 0x1406;
    }
}

enum {
    GLM_viewport, GLM_scissor, GLM_clearColor, GLM_clearDepth,
    GLM_clear, GLM_enable, GLM_disable, GLM_depthFunc,
    GLM_depthMask, GLM_colorMask, GLM_blendFunc,
    GLM_blendFuncSeparate, GLM_blendEquation,
    GLM_blendEquationSeparate, GLM_cullFace, GLM_frontFace,
    GLM_lineWidth, GLM_polygonOffset, GLM_pixelStorei,
    GLM_createBuffer, GLM_bindBuffer, GLM_bufferData,
    GLM_bufferSubData, GLM_deleteBuffer, GLM_isBuffer,
    GLM_createShader, GLM_shaderSource, GLM_compileShader,
    GLM_getShaderParameter, GLM_getShaderInfoLog,
    GLM_deleteShader, GLM_isShader,
    GLM_createProgram, GLM_attachShader, GLM_detachShader,
    GLM_linkProgram, GLM_useProgram,
    GLM_getProgramParameter, GLM_getProgramInfoLog,
    GLM_deleteProgram, GLM_isProgram,
    GLM_getAttribLocation, GLM_getUniformLocation,
    GLM_bindAttribLocation,
    GLM_enableVertexAttribArray,
    GLM_disableVertexAttribArray, GLM_vertexAttribPointer,
    GLM_vertexAttrib1f, GLM_vertexAttrib2f,
    GLM_vertexAttrib3f, GLM_vertexAttrib4f,
    GLM_vertexAttrib1fv, GLM_vertexAttrib2fv,
    GLM_vertexAttrib3fv, GLM_vertexAttrib4fv,
    GLM_getVertexAttrib, GLM_getVertexAttribOffset,
    GLM_uniform1f, GLM_uniform2f, GLM_uniform3f,
    GLM_uniform4f, GLM_uniform1i, GLM_uniform2i,
    GLM_uniform3i, GLM_uniform4i,
    GLM_uniform1fv, GLM_uniform2fv, GLM_uniform3fv,
    GLM_uniform4fv, GLM_uniform1iv, GLM_uniform2iv,
    GLM_uniform3iv, GLM_uniform4iv,
    GLM_uniformMatrix2fv, GLM_uniformMatrix3fv,
    GLM_uniformMatrix4fv, GLM_getUniform,
    GLM_createTexture, GLM_bindTexture, GLM_activeTexture,
    GLM_texImage2D, GLM_texSubImage2D, GLM_texParameteri,
    GLM_texParameterf, GLM_deleteTexture, GLM_isTexture,
    GLM_generateMipmap,
    GLM_createFramebuffer, GLM_bindFramebuffer,
    GLM_framebufferTexture2D, GLM_framebufferRenderbuffer,
    GLM_checkFramebufferStatus, GLM_deleteFramebuffer,
    GLM_isFramebuffer,
    GLM_createRenderbuffer, GLM_bindRenderbuffer,
    GLM_renderbufferStorage, GLM_deleteRenderbuffer,
    GLM_isRenderbuffer,
    GLM_drawArrays, GLM_drawElements, GLM_readPixels,
    GLM_getParameter, GLM_getError, GLM_isEnabled,
    GLM_getExtension, GLM_getSupportedExtensions,
    GLM_getContextAttributes, GLM_isContextLost,
    GLM_getActiveAttrib, GLM_getActiveUniform,
    GLM_getAttachedShaders, GLM_stencilFunc, GLM_stencilOp,
    GLM_stencilMask, GLM_clearStencil, GLM_sampleCoverage,
    GLM_hint, GLM_finish, GLM_flush,
    /* WEBGL2-S1 additions */
    GLM_stencilFuncSeparate, GLM_stencilOpSeparate,
    GLM_stencilMaskSeparate, GLM_blendColor,
    GLM_getBufferParameter, GLM_getTexParameter,
    GLM_copyTexImage2D, GLM_copyTexSubImage2D,
    GLM_compressedTexImage2D, GLM_compressedTexSubImage2D,
    GLM_createVertexArray, GLM_bindVertexArray,
    GLM_deleteVertexArray, GLM_isVertexArray,
    GLM_drawArraysInstanced, GLM_drawElementsInstanced,
    GLM_drawRangeElements, GLM_vertexAttribDivisor,
    GLM_vertexAttribIPointer,
    GLM_vertexAttribI4i, GLM_vertexAttribI4ui,
    GLM_vertexAttribI4iv, GLM_vertexAttribI4uiv,
    GLM_uniform1ui, GLM_uniform2ui, GLM_uniform3ui,
    GLM_uniform4ui, GLM_uniform1uiv, GLM_uniform2uiv,
    GLM_uniform3uiv, GLM_uniform4uiv,
    GLM_uniformMatrix2x3fv, GLM_uniformMatrix3x2fv,
    GLM_uniformMatrix2x4fv, GLM_uniformMatrix4x2fv,
    GLM_uniformMatrix3x4fv, GLM_uniformMatrix4x3fv,
    GLM_bindBufferBase, GLM_bindBufferRange,
    GLM_getBufferSubData, GLM_copyBufferSubData,
    GLM_getUniformBlockIndex, GLM_uniformBlockBinding,
    GLM_getActiveUniformBlockParameter,
    GLM_getActiveUniformBlockName, GLM_getUniformIndices,
    GLM_getActiveUniforms,
    GLM_transformFeedbackVaryings,
    GLM_getTransformFeedbackVarying,
    GLM_beginTransformFeedback, GLM_endTransformFeedback,
    GLM_pauseTransformFeedback,
    GLM_resumeTransformFeedback,
    GLM_createTransformFeedback,
    GLM_bindTransformFeedback,
    GLM_deleteTransformFeedback,
    GLM_isTransformFeedback,
    GLM_drawBuffers, GLM_readBuffer,
    GLM_clearBufferfv, GLM_clearBufferiv,
    GLM_clearBufferuiv, GLM_clearBufferfi,
    GLM_blitFramebuffer, GLM_invalidateFramebuffer,
    GLM_invalidateSubFramebuffer,
    GLM_renderbufferStorageMultisample,
    GLM_getRenderbufferParameter,
    GLM_getInternalformatParameter,
    GLM_texImage3D, GLM_texSubImage3D,
    GLM_texStorage2D, GLM_texStorage3D,
    GLM_copyTexSubImage3D, GLM_framebufferTextureLayer,
    GLM_getFramebufferAttachmentParameter,
    GLM_createSampler, GLM_bindSampler,
    GLM_deleteSampler, GLM_isSampler,
    GLM_samplerParameteri, GLM_samplerParameterf,
    GLM_getSamplerParameter,
    GLM_createQuery, GLM_beginQuery, GLM_endQuery,
    GLM_deleteQuery, GLM_isQuery, GLM_getQuery,
    GLM_getQueryParameter,
    GLM_fenceSync, GLM_isSync, GLM_deleteSync,
    GLM_clientWaitSync, GLM_waitSync,
    GLM_getSyncParameter,
    GLM_getIndexedParameter, GLM_getFragDataLocation,
    GLM_blendFunci, GLM_blendEquationi,
    GLM_blendFuncSeparatei, GLM_blendEquationSeparatei,
    GLM_colorMaski, GLM_enablei, GLM_disablei,
    GLM_isEnabledi, GLM_depthRange, GLM_clearDepthf
};

static JSValue gl_js_method3(JSContext *ctx,
                             struct gl_ctx *c, int argc,
                             JSValueConst *argv, int magic);
static JSValue gl_js_method2(JSContext *ctx,
                             struct gl_ctx *c, int argc,
                             JSValueConst *argv, int magic);
static void gl_sync_size(struct gl_ctx *c)
{
    int w = 0, h = 0;
    dom_canvas_size(c->node, &w, &h);
    if (w > 0 && h > 0 && (w != c->w || h != c->h))
        gl_ctx_resize(c, w, h);
}
static JSValue gl_js_method(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv,
                            int magic);
static JSValue gl_js_method4(JSContext *ctx,
                             struct gl_ctx *c, int argc,
                             JSValueConst *argv, int magic);
static JSValue gl_get_parameter(JSContext *ctx,
                                struct gl_ctx *c,
                                int pname);
static int gl_name_eq_ci(const char *a, const char *b)
{
    while (*a && *b) {
        int ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb)
            return 0;
        a++;
        b++;
    }
    return *a == *b;
}
/* real extension subset; anything else returns null */
static JSValue gl_get_extension(JSContext *ctx,
                                struct gl_ctx *c,
                                const char *name)
{
    JSValue o;
    int i;
    static const struct {
        const char *ext;
        const char *fname;
        int magic, len;
    } ext_funcs[] = {
        { "OES_vertex_array_object",
          "createVertexArrayOES", GLM_createVertexArray, 0 },
        { "OES_vertex_array_object",
          "bindVertexArrayOES", GLM_bindVertexArray, 1 },
        { "OES_vertex_array_object",
          "deleteVertexArrayOES", GLM_deleteVertexArray, 1 },
        { "OES_vertex_array_object",
          "isVertexArrayOES", GLM_isVertexArray, 1 },
        { "ANGLE_instanced_arrays",
          "drawArraysInstancedANGLE",
          GLM_drawArraysInstanced, 4 },
        { "ANGLE_instanced_arrays",
          "drawElementsInstancedANGLE",
          GLM_drawElementsInstanced, 5 },
        { "ANGLE_instanced_arrays",
          "vertexAttribDivisorANGLE",
          GLM_vertexAttribDivisor, 2 },
        { "WEBGL_draw_buffers",
          "drawBuffersWEBGL", GLM_drawBuffers, 1 },
        { 0, 0, 0, 0 }
    };
    static const char *exts1[] = {
        "OES_vertex_array_object",
        "ANGLE_instanced_arrays",
        "WEBGL_draw_buffers",
        "WEBGL_depth_texture",
        "OES_element_index_uint",
        "WEBGL_debug_renderer_info",
        "EXT_texture_filter_anisotropic",
        0
    };
    static const char *exts2[] = {
        "WEBGL_debug_renderer_info",
        "EXT_texture_filter_anisotropic",
        0
    };
    const char **list = c->is2 ? exts2 : exts1;
    const char *matched = 0;
    for (i = 0; list[i]; i++)
        if (gl_name_eq_ci(name, list[i]))
            matched = list[i];
    if (!matched)
        return JS_NULL;
    o = JS_NewObjectClass(ctx, gl_js_ext_class);
    if (JS_IsException(o))
        return o;
    JS_SetOpaque(o, c);
    for (i = 0; ext_funcs[i].ext; i++) {
        if (strcmp(ext_funcs[i].ext, matched) != 0)
            continue;
        JS_SetPropertyStr(
            ctx, o, ext_funcs[i].fname,
            JS_NewCFunctionMagic(ctx, gl_js_method,
                                 ext_funcs[i].fname,
                                 ext_funcs[i].len,
                                 JS_CFUNC_generic_magic,
                                 ext_funcs[i].magic));
    }
    if (strcmp(matched, "WEBGL_draw_buffers") == 0) {
        JS_SetPropertyStr(ctx, o,
                          "COLOR_ATTACHMENT0_WEBGL",
                          JS_NewInt32(ctx, 0x8CE0));
        JS_SetPropertyStr(ctx, o,
                          "COLOR_ATTACHMENT1_WEBGL",
                          JS_NewInt32(ctx, 0x8CE1));
        JS_SetPropertyStr(ctx, o,
                          "COLOR_ATTACHMENT2_WEBGL",
                          JS_NewInt32(ctx, 0x8CE2));
        JS_SetPropertyStr(ctx, o,
                          "COLOR_ATTACHMENT3_WEBGL",
                          JS_NewInt32(ctx, 0x8CE3));
        JS_SetPropertyStr(ctx, o, "MAX_DRAW_BUFFERS_WEBGL",
                          JS_NewInt32(ctx, 0x8824));
        JS_SetPropertyStr(ctx, o,
                          "MAX_COLOR_ATTACHMENTS_WEBGL",
                          JS_NewInt32(ctx, 0x8CDF));
    }
    if (strcmp(matched, "WEBGL_debug_renderer_info") == 0) {
        JS_SetPropertyStr(ctx, o, "UNMASKED_VENDOR_WEBGL",
                          JS_NewInt32(ctx, 0x9245));
        JS_SetPropertyStr(ctx, o, "UNMASKED_RENDERER_WEBGL",
                          JS_NewInt32(ctx, 0x9246));
    }
    if (strcmp(matched,
               "EXT_texture_filter_anisotropic") == 0) {
        JS_SetPropertyStr(ctx, o,
                          "TEXTURE_MAX_ANISOTROPY_EXT",
                          JS_NewInt32(ctx, 0x84FE));
        JS_SetPropertyStr(ctx, o,
                          "MAX_TEXTURE_MAX_ANISOTROPY_EXT",
                          JS_NewInt32(ctx, 0x84FF));
    }
    if (strcmp(matched, "ANGLE_instanced_arrays") == 0)
        JS_SetPropertyStr(
            ctx, o, "VERTEX_ATTRIB_ARRAY_DIVISOR_ANGLE",
            JS_NewInt32(ctx, 0x88FE));
    if (strcmp(matched, "OES_vertex_array_object") == 0)
        JS_SetPropertyStr(ctx, o,
                          "VERTEX_ARRAY_BINDING_OES",
                          JS_NewInt32(ctx, 0x85B5));
    return o;
}
static JSValue gl_supported_extensions(JSContext *ctx,
                                       struct gl_ctx *c)
{
    static const char *exts1[] = {
        "OES_vertex_array_object",
        "ANGLE_instanced_arrays",
        "WEBGL_draw_buffers",
        "WEBGL_depth_texture",
        "OES_element_index_uint",
        "WEBGL_debug_renderer_info",
        "EXT_texture_filter_anisotropic",
        0
    };
    static const char *exts2[] = {
        "WEBGL_debug_renderer_info",
        "EXT_texture_filter_anisotropic",
        0
    };
    const char **list = c->is2 ? exts2 : exts1;
    JSValue arr = JS_NewArray(ctx);
    int i;
    for (i = 0; list[i]; i++)
        JS_SetPropertyUint32(ctx, arr, i,
                             JS_NewString(ctx, list[i]));
    return arr;
}

/* buffer target -> bound index, -2 = invalid target */
static int gl_bound_buffer(struct gl_ctx *c, int target)
{
    switch (target) {
    case 0x8892: return c->bound_array_buffer;
    case 0x8893: return c->bound_element_buffer;
    case 0x8A11: return c->bound_uniform_buffer;
    case 0x8C8E: return c->bound_tf_buffer;
    case 0x8F36: return c->bound_copy_read;
    case 0x8F37: return c->bound_copy_write;
    case 0x88EB: return c->bound_pixel_pack;
    case 0x88EC: return c->bound_pixel_unpack;
    default: return -2;
    }
}
static void gl_set_bound_buffer(struct gl_ctx *c, int target,
                                int idx)
{
    switch (target) {
    case 0x8892: c->bound_array_buffer = idx; break;
    case 0x8893:
        c->bound_element_buffer = idx;
        if (c->bound_vao >= 0)
            c->vaos[c->bound_vao].element_buffer = idx;
        else
            c->default_element_buffer = idx;
        break;
    case 0x8A11: c->bound_uniform_buffer = idx; break;
    case 0x8C8E: c->bound_tf_buffer = idx; break;
    case 0x8F36: c->bound_copy_read = idx; break;
    case 0x8F37: c->bound_copy_write = idx; break;
    case 0x88EB: c->bound_pixel_pack = idx; break;
    case 0x88EC: c->bound_pixel_unpack = idx; break;
    default: break;
    }
}
/* clear implementation shared by clear/clearBuffer* */
static void gl_clear_impl(struct gl_ctx *c,
                          struct gl_target *tgt, int mask)
{
    int sw = tgt->w * tgt->scale;
    int sh = tgt->h * tgt->scale;
    int x, y, i;
    int sx0 = 0, sy0 = 0, sx1 = sw, sy1 = sh;
    if (c->scissor_test) {
        sx0 = c->scissor[0] * tgt->scale;
        sy0 = c->scissor[1] * tgt->scale;
        sx1 = sx0 + c->scissor[2] * tgt->scale;
        sy1 = sy0 + c->scissor[3] * tgt->scale;
        if (sx0 < 0) sx0 = 0;
        if (sy0 < 0) sy0 = 0;
        if (sx1 > sw) sx1 = sw;
        if (sy1 > sh) sy1 = sh;
    }
    if (mask & 0x4000) {
        unsigned char rgba[4];
        for (i = 0; i < 4; i++) {
            float v = c->clear_color[i];
            if (v < 0) v = 0;
            if (v > 1) v = 1;
            rgba[i] = (unsigned char)(v * 255 + 0.5f);
        }
        for (i = 0; i < 4; i++) {
            int att = tgt->draw_buffers[i];
            if (att < 0 || att > 3)
                continue;
            for (y = sy0; y < sy1; y++)
                for (x = sx0; x < sx1; x++) {
                    size_t pidx = (size_t)y * sw + x;
                    int ch;
                    if (tgt->att[att].idata) {
                        int32_t *dp =
                            tgt->att[att].idata + pidx * 4;
                        for (ch = 0; ch < 4; ch++)
                            if (c->color_mask[i][ch])
                                dp[ch] = (int32_t)
                                    c->clear_color[ch];
                    } else if (tgt->att[att].color) {
                        unsigned char *p =
                            tgt->att[att].color + pidx * 4;
                        for (ch = 0; ch < 4; ch++)
                            if (c->color_mask[i][ch])
                                p[ch] = rgba[ch];
                        if (!tgt->is_fbo && !c->attr_alpha)
                            p[3] = 255;
                    }
                }
        }
    }
    if ((mask & 0x0100) && tgt->depth && c->depth_mask) {
        for (y = sy0; y < sy1; y++)
            for (x = sx0; x < sx1; x++)
                tgt->depth[(size_t)y * sw + x] =
                    c->clear_depth;
    }
    if ((mask & 0x0400) && tgt->stencil) {
        int wm = c->stencil_write_mask[0];
        for (y = sy0; y < sy1; y++)
            for (x = sx0; x < sx1; x++) {
                size_t pidx = (size_t)y * sw + x;
                tgt->stencil[pidx] = (unsigned char)(
                    (c->clear_stencil & wm) |
                    (tgt->stencil[pidx] & ~wm));
            }
    }
}
static JSValue gl_js_method(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv,
                            int magic)
{
    struct gl_ctx *c = gl_js_self(ctx, t);
    int i;
    if (!c)
        return JS_UNDEFINED;
    switch (magic) {
    case GLM_viewport:
        for (i = 0; i < 4; i++)
            c->viewport[i] = gl_arg_int(ctx, argc, argv, i, 0);
        return JS_UNDEFINED;
    case GLM_scissor:
        for (i = 0; i < 4; i++)
            c->scissor[i] = gl_arg_int(ctx, argc, argv, i, 0);
        return JS_UNDEFINED;
    case GLM_clearColor:
        for (i = 0; i < 4; i++)
            c->clear_color[i] =
                (float)gl_arg_num(ctx, argc, argv, i, 0);
        return JS_UNDEFINED;
    case GLM_clearDepth:
        c->clear_depth =
            (float)gl_arg_num(ctx, argc, argv, 0, 1);
        return JS_UNDEFINED;
    case GLM_clear: {
        int mask = gl_arg_int(ctx, argc, argv, 0, 0);
        struct gl_target tgt;
        gl_sync_size(c);
        if (!gl_get_target(c, &tgt))
            return JS_UNDEFINED;
        gl_clear_impl(c, &tgt, mask);
        if (!tgt.is_fbo)
            gl_present(c);
        return JS_UNDEFINED;
    }
    case GLM_clearDepthf:
        c->clear_depth =
            (float)gl_arg_num(ctx, argc, argv, 0, 1);
        return JS_UNDEFINED;
    case GLM_depthRange:
        return JS_UNDEFINED; /* depth range fixed [0,1],
                                stated */
    case GLM_enable:
    case GLM_disable: {
        int cap = gl_arg_int(ctx, argc, argv, 0, 0);
        int on = magic == GLM_enable;
        switch (cap) {
        case 0x0B71: c->depth_test = on; break;
        case 0x0BE2: c->blend = on; break;
        case 0x0C11: c->scissor_test = on; break;
        case 0x0B44: c->cull = on; break;
        case 0x0B90: c->stencil_test = on; break;
        case 0x8037: c->polygon_offset_fill = on; break;
        case 0x8C89: c->rasterizer_discard = on; break;
        case 0x809E: c->sample_alpha_to_coverage = on; break;
        case 0x80A0: c->sample_coverage = on; break;
        case 0x0BD0: c->dither = on; break;
        default: break; /* accepted no-op */
        }
        return JS_UNDEFINED;
    }
    case GLM_isEnabled: {
        int cap = gl_arg_int(ctx, argc, argv, 0, 0);
        int on = 0;
        switch (cap) {
        case 0x0B71: on = c->depth_test; break;
        case 0x0BE2: on = c->blend; break;
        case 0x0C11: on = c->scissor_test; break;
        case 0x0B44: on = c->cull; break;
        case 0x0B90: on = c->stencil_test; break;
        case 0x8037: on = c->polygon_offset_fill; break;
        case 0x8C89: on = c->rasterizer_discard; break;
        case 0x809E: on = c->sample_alpha_to_coverage; break;
        case 0x80A0: on = c->sample_coverage; break;
        case 0x0BD0: on = c->dither; break;
        default: on = 0; break;
        }
        return JS_NewBool(ctx, on);
    }
    case GLM_depthFunc:
        c->depth_func = gl_arg_int(ctx, argc, argv, 0, 0x0201);
        return JS_UNDEFINED;
    case GLM_depthMask:
        c->depth_mask = gl_arg_bool(ctx, argc, argv, 0);
        return JS_UNDEFINED;
    case GLM_colorMask: {
        int j;
        for (j = 0; j < 4; j++)
            for (i = 0; i < 4; i++)
                c->color_mask[j][i] =
                    gl_arg_bool(ctx, argc, argv, i);
        return JS_UNDEFINED;
    }
    case GLM_blendFunc:
        for (i = 0; i < 4; i++) {
            c->blend_src[i] = c->blend_src_a[i] =
                gl_arg_int(ctx, argc, argv, 0, 1);
            c->blend_dst[i] = c->blend_dst_a[i] =
                gl_arg_int(ctx, argc, argv, 1, 0);
        }
        return JS_UNDEFINED;
    case GLM_blendFuncSeparate:
        for (i = 0; i < 4; i++) {
            c->blend_src[i] =
                gl_arg_int(ctx, argc, argv, 0, 1);
            c->blend_dst[i] =
                gl_arg_int(ctx, argc, argv, 1, 0);
            c->blend_src_a[i] =
                gl_arg_int(ctx, argc, argv, 2, 1);
            c->blend_dst_a[i] =
                gl_arg_int(ctx, argc, argv, 3, 0);
        }
        return JS_UNDEFINED;
    case GLM_blendEquation:
        for (i = 0; i < 4; i++)
            c->blend_eq[i] = c->blend_eq_a[i] =
                gl_arg_int(ctx, argc, argv, 0, 0x8006);
        return JS_UNDEFINED;
    case GLM_blendEquationSeparate:
        for (i = 0; i < 4; i++) {
            c->blend_eq[i] =
                gl_arg_int(ctx, argc, argv, 0, 0x8006);
            c->blend_eq_a[i] =
                gl_arg_int(ctx, argc, argv, 1, 0x8006);
        }
        return JS_UNDEFINED;
    case GLM_blendColor:
        for (i = 0; i < 4; i++)
            c->blend_color[i] =
                (float)gl_arg_num(ctx, argc, argv, i, 0);
        return JS_UNDEFINED;
    case GLM_cullFace:
        c->cull_mode = gl_arg_int(ctx, argc, argv, 0, 0x0405);
        return JS_UNDEFINED;
    case GLM_frontFace:
        c->front_face = gl_arg_int(ctx, argc, argv, 0, 0x0901);
        return JS_UNDEFINED;
    case GLM_lineWidth:
        c->line_width = (float)gl_arg_num(ctx, argc, argv, 0, 1);
        return JS_UNDEFINED;
    case GLM_polygonOffset:
        c->polygon_offset_factor =
            (float)gl_arg_num(ctx, argc, argv, 0, 0);
        c->polygon_offset_units =
            (float)gl_arg_num(ctx, argc, argv, 1, 0);
        return JS_UNDEFINED;
    case GLM_pixelStorei: {
        int pname = gl_arg_int(ctx, argc, argv, 0, 0);
        int v = gl_arg_int(ctx, argc, argv, 1, 0);
        if (pname == 0x9240)
            c->unpack_flip_y = v;
        else if (pname == 0x9241)
            c->unpack_premultiply = v;
        else if (pname == 0x0D05)
            c->pack_alignment = v;
        else if (pname == 0x0CF5)
            c->unpack_alignment = v;
        else if (pname == 0x0CF2)
            c->unpack_row_length = v;
        else if (pname == 0x0CF3)
            c->unpack_skip_rows = v;
        else if (pname == 0x0CF4)
            c->unpack_skip_pixels = v;
        else if (pname == 0x806E)
            c->unpack_image_height = v;
        else if (pname == 0x806D)
            c->unpack_skip_images = v;
        else if (pname == 0x0D02)
            c->pack_row_length = v;
        return JS_UNDEFINED;
    }
    case GLM_stencilFunc:
        for (i = 0; i < 2; i++) {
            c->stencil_func[i] =
                gl_arg_int(ctx, argc, argv, 0, 0x0207);
            c->stencil_ref[i] =
                gl_arg_int(ctx, argc, argv, 1, 0);
            c->stencil_value_mask[i] =
                gl_arg_int(ctx, argc, argv, 2, 0xff);
        }
        return JS_UNDEFINED;
    case GLM_stencilFuncSeparate: {
        int face = gl_arg_int(ctx, argc, argv, 0, 0x0408);
        for (i = 0; i < 2; i++) {
            if (face == 0x0408 ||
                (face == 0x0404 && i == 0) ||
                (face == 0x0405 && i == 1)) {
                c->stencil_func[i] =
                    gl_arg_int(ctx, argc, argv, 1, 0x0207);
                c->stencil_ref[i] =
                    gl_arg_int(ctx, argc, argv, 2, 0);
                c->stencil_value_mask[i] =
                    gl_arg_int(ctx, argc, argv, 3, 0xff);
            }
        }
        return JS_UNDEFINED;
    }
    case GLM_stencilOp:
        for (i = 0; i < 2; i++) {
            c->stencil_fail[i] =
                gl_arg_int(ctx, argc, argv, 0, 0x1E00);
            c->stencil_zfail[i] =
                gl_arg_int(ctx, argc, argv, 1, 0x1E00);
            c->stencil_zpass[i] =
                gl_arg_int(ctx, argc, argv, 2, 0x1E00);
        }
        return JS_UNDEFINED;
    case GLM_stencilOpSeparate: {
        int face = gl_arg_int(ctx, argc, argv, 0, 0x0408);
        for (i = 0; i < 2; i++) {
            if (face == 0x0408 ||
                (face == 0x0404 && i == 0) ||
                (face == 0x0405 && i == 1)) {
                c->stencil_fail[i] =
                    gl_arg_int(ctx, argc, argv, 1, 0x1E00);
                c->stencil_zfail[i] =
                    gl_arg_int(ctx, argc, argv, 2, 0x1E00);
                c->stencil_zpass[i] =
                    gl_arg_int(ctx, argc, argv, 3, 0x1E00);
            }
        }
        return JS_UNDEFINED;
    }
    case GLM_stencilMask:
        c->stencil_write_mask[0] =
            c->stencil_write_mask[1] =
                gl_arg_int(ctx, argc, argv, 0, 0xff);
        return JS_UNDEFINED;
    case GLM_stencilMaskSeparate: {
        int face = gl_arg_int(ctx, argc, argv, 0, 0x0408);
        int m = gl_arg_int(ctx, argc, argv, 1, 0xff);
        if (face == 0x0408 || face == 0x0404)
            c->stencil_write_mask[0] = m;
        if (face == 0x0408 || face == 0x0405)
            c->stencil_write_mask[1] = m;
        return JS_UNDEFINED;
    }
    case GLM_clearStencil:
        c->clear_stencil = gl_arg_int(ctx, argc, argv, 0, 0);
        return JS_UNDEFINED;
    case GLM_sampleCoverage:
        c->sample_coverage_value =
            (float)gl_arg_num(ctx, argc, argv, 0, 1);
        c->sample_coverage_invert =
            gl_arg_bool(ctx, argc, argv, 1);
        return JS_UNDEFINED; /* coverage masking stated
                                no-op in software raster */
    case GLM_hint:
    case GLM_finish:
    case GLM_flush:
        return JS_UNDEFINED;
    case GLM_getError: {
        int e = c->error;
        c->error = 0;
        return JS_NewInt32(ctx, e);
    }
    case GLM_getExtension: {
        const char *name = argc > 0
                               ? JS_ToCString(ctx, argv[0])
                               : 0;
        JSValue r = name ? gl_get_extension(ctx, c, name)
                         : JS_NULL;
        if (name)
            JS_FreeCString(ctx, name);
        return r;
    }
    case GLM_getSupportedExtensions:
        return gl_supported_extensions(ctx, c);
    case GLM_isContextLost:
        return JS_NewBool(ctx, 0);
    case GLM_getContextAttributes: {
        JSValue o = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, o, "alpha",
                          JS_NewBool(ctx, c->attr_alpha));
        JS_SetPropertyStr(ctx, o, "depth",
                          JS_NewBool(ctx, c->attr_depth));
        JS_SetPropertyStr(ctx, o, "stencil",
                          JS_NewBool(ctx, c->attr_stencil));
        JS_SetPropertyStr(ctx, o, "antialias",
                          JS_NewBool(ctx,
                                     c->attr_antialias));
        JS_SetPropertyStr(ctx, o, "premultipliedAlpha",
                          JS_NewBool(ctx, c->attr_premult));
        JS_SetPropertyStr(ctx, o, "preserveDrawingBuffer",
                          JS_NewBool(ctx, c->attr_preserve));
        JS_SetPropertyStr(ctx, o, "powerPreference",
                          JS_NewString(ctx, "default"));
        JS_SetPropertyStr(ctx, o,
                          "failIfMajorPerformanceCaveat",
                          JS_NewBool(ctx, 0));
        JS_SetPropertyStr(ctx, o, "desynchronized",
                          JS_NewBool(ctx, 0));
        JS_SetPropertyStr(ctx, o, "xrCompatible",
                          JS_NewBool(ctx, 0));
        return o;
    }
    default:
        break;
    }
    return gl_js_method2(ctx, c, argc, argv, magic);
}

static JSValue gl_js_method2(JSContext *ctx,
                             struct gl_ctx *c, int argc,
                             JSValueConst *argv, int magic)
{
    int i, idx;
    switch (magic) {
    /* ---- buffers ---- */
    case GLM_createBuffer:
        idx = gl_alloc_obj((int *)c->buffers,
                           (int)sizeof(struct gl_buffer));
        if (idx < 0) {
            c->error = 0x0505;
            return JS_NULL;
        }
        memset(&c->buffers[idx], 0, sizeof(struct gl_buffer));
        c->buffers[idx].used = 1;
        return gl_js_wrap(ctx, GLO_BUFFER, idx);
    case GLM_bindBuffer: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        idx = argc > 1 ? gl_js_unwrap(ctx, argv[1],
                                      GLO_BUFFER) : -1;
        if (gl_bound_buffer(c, target) == -2)
            c->error = 0x0500;
        else
            gl_set_bound_buffer(c, target, idx);
        return JS_UNDEFINED;
    }
    case GLM_bufferData:
    case GLM_bufferSubData: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        int bound = gl_bound_buffer(c, target);
        struct gl_buffer *buf;
        const unsigned char *bytes;
        JSValue freeme;
        int len;
        if (bound < 0) {
            c->error = 0x0502;
            return JS_UNDEFINED;
        }
        buf = &c->buffers[bound];
        if (magic == GLM_bufferData) {
            if (argc > 1 && JS_IsNumber(argv[1])) {
                int size = gl_arg_int(ctx, argc, argv, 1, 0);
                if (size < 0 || size > 4 * 1024 * 1024) {
                    c->error = 0x0501;
                    return JS_UNDEFINED;
                }
                free(buf->data);
                buf->data = (unsigned char *)calloc(
                    size ? size : 1, 1);
                buf->size = size;
                buf->usage =
                    gl_arg_int(ctx, argc, argv, 2, 0x88E4);
                return JS_UNDEFINED;
            }
            len = argc > 1 ? gl_arg_bytes(ctx, argv[1],
                                          &bytes, &freeme)
                           : -1;
            if (len < 0) {
                c->error = 0x0501;
                return JS_UNDEFINED;
            }
            if (argc > 3) {
                /* WebGL2 srcOffset/length form: offsets
                   are in elements; bytes approximation
                   via BYTES_PER_ELEMENT */
                JSValue bpev = JS_GetPropertyStr(
                    ctx, argv[1], "BYTES_PER_ELEMENT");
                int bpe = 1;
                int soff, slen;
                if (!JS_IsException(bpev))
                    JS_ToInt32(ctx, &bpe, bpev);
                JS_FreeValue(ctx, bpev);
                soff = gl_arg_int(ctx, argc, argv, 3, 0) * bpe;
                slen = argc > 4
                           ? gl_arg_int(ctx, argc, argv, 4,
                                        0) * bpe
                           : 0;
                if (soff < 0 || soff > len) {
                    c->error = 0x0501;
                    if (!JS_IsUndefined(freeme))
                        JS_FreeValue(ctx, freeme);
                    return JS_UNDEFINED;
                }
                bytes += soff;
                len = slen > 0 && soff + slen <= len + soff
                          ? slen
                          : len - soff;
            }
            if (len > 4 * 1024 * 1024) {
                c->error = 0x0505;
                if (!JS_IsUndefined(freeme))
                    JS_FreeValue(ctx, freeme);
                return JS_UNDEFINED;
            }
            free(buf->data);
            buf->data = (unsigned char *)malloc(len ? len : 1);
            memcpy(buf->data, bytes, len);
            buf->size = len;
            buf->usage = gl_arg_int(ctx, argc, argv, 2,
                                    0x88E4);
            if (!JS_IsUndefined(freeme))
                JS_FreeValue(ctx, freeme);
            return JS_UNDEFINED;
        }
        /* subdata */
        {
            int off = gl_arg_int(ctx, argc, argv, 1, 0);
            len = argc > 2 ? gl_arg_bytes(ctx, argv[2],
                                          &bytes, &freeme)
                           : -1;
            if (len >= 0 && argc > 3) {
                JSValue bpev = JS_GetPropertyStr(
                    ctx, argv[2], "BYTES_PER_ELEMENT");
                int bpe = 1, soff, slen;
                if (!JS_IsException(bpev))
                    JS_ToInt32(ctx, &bpe, bpev);
                JS_FreeValue(ctx, bpev);
                soff = gl_arg_int(ctx, argc, argv, 3, 0) * bpe;
                slen = argc > 4
                           ? gl_arg_int(ctx, argc, argv, 4,
                                        0) * bpe
                           : 0;
                if (soff < 0 || soff > len) {
                    c->error = 0x0501;
                    if (!JS_IsUndefined(freeme))
                        JS_FreeValue(ctx, freeme);
                    return JS_UNDEFINED;
                }
                bytes += soff;
                len = slen > 0 ? slen : len - soff;
            }
            if (len < 0 || off < 0 || off + len > buf->size) {
                c->error = 0x0501;
                if (len >= 0 && !JS_IsUndefined(freeme))
                    JS_FreeValue(ctx, freeme);
                return JS_UNDEFINED;
            }
            memcpy(buf->data + off, bytes, len);
            if (!JS_IsUndefined(freeme))
                JS_FreeValue(ctx, freeme);
            return JS_UNDEFINED;
        }
    }
    case GLM_deleteBuffer:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_BUFFER) : -1;
        if (idx >= 0 && idx < GL_MAXOBJ) {
            free(c->buffers[idx].data);
            memset(&c->buffers[idx], 0,
                   sizeof(struct gl_buffer));
            if (c->bound_array_buffer == idx)
                c->bound_array_buffer = -1;
            if (c->bound_element_buffer == idx)
                gl_set_bound_buffer(c, 0x8893, -1);
            if (c->bound_uniform_buffer == idx)
                c->bound_uniform_buffer = -1;
            if (c->bound_tf_buffer == idx)
                c->bound_tf_buffer = -1;
            if (c->bound_copy_read == idx)
                c->bound_copy_read = -1;
            if (c->bound_copy_write == idx)
                c->bound_copy_write = -1;
            if (c->bound_pixel_pack == idx)
                c->bound_pixel_pack = -1;
            if (c->bound_pixel_unpack == idx)
                c->bound_pixel_unpack = -1;
            for (i = 0; i < 8; i++)
                if (c->uniform_bindings[i].buffer == idx)
                    c->uniform_bindings[i].buffer = -1;
            for (i = 0; i < 4; i++)
                if (c->tf_bindings[i].buffer == idx)
                    c->tf_bindings[i].buffer = -1;
        }
        return JS_UNDEFINED;
    case GLM_isBuffer:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_BUFFER) : -1;
        return JS_NewBool(ctx, idx >= 0 && idx < GL_MAXOBJ &&
                                   c->buffers[idx].used);
    /* ---- shaders ---- */
    case GLM_createShader: {
        int type = gl_arg_int(ctx, argc, argv, 0, 0);
        struct gl_shader *sh;
        idx = -1;
        for (i = 0; i < GL_MAXOBJ; i++)
            if (!c->shaders[i]) {
                idx = i;
                break;
            }
        if (idx < 0) {
            c->error = 0x0505;
            return JS_NULL;
        }
        sh = (struct gl_shader *)calloc(
            1, sizeof(struct gl_shader));
        if (!sh)
            return JS_NULL;
        sh->is_vertex = type == 0x8B31;
        c->shaders[idx] = sh;
        return gl_js_wrap(ctx, GLO_SHADER, idx);
    }
    case GLM_shaderSource: {
        const char *src;
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_SHADER) : -1;
        if (idx < 0 || !c->shaders[idx] || argc < 2)
            return JS_UNDEFINED;
        src = JS_ToCString(ctx, argv[1]);
        if (src) {
            free(c->shaders[idx]->source);
            c->shaders[idx]->source = strdup(src);
            c->shaders[idx]->compiled = 0;
            JS_FreeCString(ctx, src);
        }
        return JS_UNDEFINED;
    }
    case GLM_compileShader:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_SHADER) : -1;
        if (idx >= 0 && c->shaders[idx])
            gl_compile_shader(c->shaders[idx]);
        return JS_UNDEFINED;
    case GLM_getShaderParameter: {
        int pname = gl_arg_int(ctx, argc, argv, 1, 0);
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_SHADER) : -1;
        if (idx < 0 || !c->shaders[idx])
            return JS_NewBool(ctx, 0);
        if (pname == 0x8B81) /* COMPILE_STATUS */
            return JS_NewBool(ctx, c->shaders[idx]->compiled);
        if (pname == 0x8B4F) /* SHADER_TYPE */
            return JS_NewInt32(ctx, c->shaders[idx]->is_vertex
                                        ? 0x8B31 : 0x8B30);
        if (pname == 0x8B80) /* DELETE_STATUS */
            return JS_NewBool(ctx, 0);
        return JS_NewBool(ctx, 0);
    }
    case GLM_getShaderInfoLog:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_SHADER) : -1;
        if (idx < 0 || !c->shaders[idx])
            return JS_NewString(ctx, "");
        return JS_NewString(ctx, c->shaders[idx]->log);
    case GLM_deleteShader:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_SHADER) : -1;
        if (idx >= 0 && c->shaders[idx]) {
            /* keep alive if attached (simplified: free
               only when no program references it) */
            int used = 0;
            for (i = 0; i < GL_MAXOBJ; i++)
                if (c->programs[i]->used &&
                    (c->programs[i]->vs == idx ||
                     c->programs[i]->fs == idx))
                    used = 1;
            if (!used) {
                free(c->shaders[idx]->source);
                free(c->shaders[idx]->code);
                free(c->shaders[idx]->ast);
                free(c->shaders[idx]);
                c->shaders[idx] = 0;
            }
        }
        return JS_UNDEFINED;
    case GLM_isShader:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_SHADER) : -1;
        return JS_NewBool(ctx, idx >= 0 && idx < GL_MAXOBJ &&
                                   c->shaders[idx] != 0);
    /* ---- programs ---- */
    case GLM_createProgram: {
        int pi;
        idx = -1;
        for (pi = 0; pi < GL_MAXOBJ; pi++)
            if (!c->programs[pi] || !c->programs[pi]->used) {
                idx = pi;
                break;
            }
        if (idx < 0) {
            c->error = 0x0505;
            return JS_NULL;
        }
        if (!c->programs[idx])
            c->programs[idx] = (struct gl_program *)calloc(
                1, sizeof(struct gl_program));
        if (!c->programs[idx]) {
            c->error = 0x0505;
            return JS_NULL;
        }
        memset(c->programs[idx], 0,
               sizeof(struct gl_program));
        c->programs[idx]->used = 1;
        c->programs[idx]->vs = -1;
        c->programs[idx]->fs = -1;
        return gl_js_wrap(ctx, GLO_PROGRAM, idx);
    }
    case GLM_attachShader: {
        int p = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                        GLO_PROGRAM) : -1;
        int s = argc > 1 ? gl_js_unwrap(ctx, argv[1],
                                        GLO_SHADER) : -1;
        if (p >= 0 && s >= 0 && c->shaders[s]) {
            if (c->shaders[s]->is_vertex)
                c->programs[p]->vs = s;
            else
                c->programs[p]->fs = s;
        }
        return JS_UNDEFINED;
    }
    case GLM_detachShader: {
        int p = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                        GLO_PROGRAM) : -1;
        int s = argc > 1 ? gl_js_unwrap(ctx, argv[1],
                                        GLO_SHADER) : -1;
        if (p >= 0) {
            if (c->programs[p]->vs == s)
                c->programs[p]->vs = -1;
            if (c->programs[p]->fs == s)
                c->programs[p]->fs = -1;
        }
        return JS_UNDEFINED;
    }
    case GLM_linkProgram:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        if (idx >= 0)
            gl_link_program(c, c->programs[idx]);
        return JS_UNDEFINED;
    case GLM_useProgram:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        c->cur_program = idx;
        return JS_UNDEFINED;
    case GLM_getProgramParameter: {
        int pname = gl_arg_int(ctx, argc, argv, 1, 0);
        struct gl_program *p;
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        if (idx < 0)
            return JS_NewBool(ctx, 0);
        p = c->programs[idx];
        switch (pname) {
        case 0x8B82: return JS_NewBool(ctx, p->linked);
        case 0x8B89: return JS_NewInt32(ctx, p->nattribs);
        case 0x8B86: { /* ACTIVE_UNIFORMS incl. members */
            int total = p->nuniforms, bi;
            for (bi = 0; bi < p->nblocks; bi++)
                total += p->blocks[bi].nmembers;
            return JS_NewInt32(ctx, total);
        }
        case 0x8B85: /* ATTACHED_SHADERS */
            return JS_NewInt32(ctx,
                               (p->vs >= 0) + (p->fs >= 0));
        case 0x8B80: return JS_NewBool(ctx, 0);
        case 0x8B83: return JS_NewBool(ctx, p->linked);
        case 0x8A36: /* ACTIVE_UNIFORM_BLOCKS */
            return JS_NewInt32(ctx, p->nblocks);
        case 0x8C7F: /* TRANSFORM_FEEDBACK_VARYINGS */
            return JS_NewInt32(ctx, p->tf_nnames);
        case 0x8C7E: /* TRANSFORM_FEEDBACK_BUFFER_MODE */
            return JS_NewInt32(ctx, p->tf_mode ? p->tf_mode
                                               : 0x8C8C);
        default: return JS_NewBool(ctx, 0);
        }
    }
    case GLM_getProgramInfoLog:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        if (idx < 0)
            return JS_NewString(ctx, "");
        return JS_NewString(ctx, c->programs[idx]->log);
    case GLM_deleteProgram:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        if (idx >= 0 && c->programs[idx]) {
            memset(c->programs[idx], 0,
                   sizeof(struct gl_program));
            if (c->cur_program == idx)
                c->cur_program = -1;
        }
        return JS_UNDEFINED;
    case GLM_isProgram:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        return JS_NewBool(ctx, idx >= 0 && idx < GL_MAXOBJ &&
                                   c->programs[idx] &&
                                   c->programs[idx]->used);
    case GLM_getAttachedShaders: {
        JSValue arr = JS_NewArray(ctx);
        int n = 0;
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        if (idx >= 0) {
            if (c->programs[idx]->vs >= 0)
                JS_SetPropertyUint32(
                    ctx, arr, n++,
                    gl_js_wrap(ctx, GLO_SHADER,
                               c->programs[idx]->vs));
            if (c->programs[idx]->fs >= 0)
                JS_SetPropertyUint32(
                    ctx, arr, n++,
                    gl_js_wrap(ctx, GLO_SHADER,
                               c->programs[idx]->fs));
        }
        return arr;
    }
    case GLM_getAttribLocation: {
        const char *name;
        struct gl_program *p;
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        if (idx < 0 || argc < 2)
            return JS_NewInt32(ctx, -1);
        p = c->programs[idx];
        name = JS_ToCString(ctx, argv[1]);
        if (!name)
            return JS_NewInt32(ctx, -1);
        for (i = 0; i < p->nattribs; i++)
            if (strcmp(p->attribs[i].name, name) == 0) {
                int loc = p->attribs[i].loc;
                JS_FreeCString(ctx, name);
                return JS_NewInt32(ctx, loc);
            }
        JS_FreeCString(ctx, name);
        return JS_NewInt32(ctx, -1);
    }
    case GLM_bindAttribLocation: {
        struct gl_program *p;
        const char *name;
        int loc = gl_arg_int(ctx, argc, argv, 1, -1);
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        if (idx < 0 || argc < 3 || loc < 0 || loc >= 8) {
            if (loc < 0 || loc >= 8)
                c->error = 0x0501;
            return JS_UNDEFINED;
        }
        p = c->programs[idx];
        name = JS_ToCString(ctx, argv[2]);
        if (!name)
            return JS_UNDEFINED;
        for (i = 0; i < p->npending_loc; i++)
            if (strcmp(p->pending_loc[i].name, name) == 0) {
                p->pending_loc[i].loc = loc;
                JS_FreeCString(ctx, name);
                return JS_UNDEFINED;
            }
        if (p->npending_loc < 8) {
            strncpy(p->pending_loc[p->npending_loc].name,
                    name, 63);
            p->pending_loc[p->npending_loc].loc = loc;
            p->npending_loc++;
        }
        JS_FreeCString(ctx, name);
        return JS_UNDEFINED;
    }
    case GLM_getUniformLocation: {
        const char *name;
        struct gl_program *p;
        char base[64];
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        if (idx < 0 || argc < 2)
            return JS_NULL;
        p = c->programs[idx];
        name = JS_ToCString(ctx, argv[1]);
        if (!name)
            return JS_NULL;
        strncpy(base, name, 63);
        base[63] = 0;
        {
            char *br = strchr(base, '[');
            if (br)
                *br = 0;
        }
        for (i = 0; i < p->nuniforms; i++)
            if (strcmp(p->uniforms[i].name, base) == 0) {
                int code = (idx << 8) | (p->uniforms[i].loc
                                         + 1);
                JS_FreeCString(ctx, name);
                return gl_js_wrap(ctx, GLO_UNILOC, code);
            }
        JS_FreeCString(ctx, name);
        return JS_NULL;
    }
    case GLM_getActiveAttrib:
    case GLM_getActiveUniform: {
        struct gl_program *p;
        int which = gl_arg_int(ctx, argc, argv, 1, 0);
        JSValue o;
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        if (idx < 0)
            return JS_NULL;
        p = c->programs[idx];
        o = JS_NewObject(ctx);
        if (magic == GLM_getActiveAttrib) {
            if (which < 0 || which >= p->nattribs) {
                JS_FreeValue(ctx, o);
                return JS_NULL;
            }
            JS_SetPropertyStr(ctx, o, "name",
                JS_NewString(ctx, p->attribs[which].name));
            JS_SetPropertyStr(ctx, o, "size",
                JS_NewInt32(ctx, 1));
            JS_SetPropertyStr(ctx, o, "type",
                JS_NewInt32(ctx,
                    gl_gltype_of(p->attribs[which].type)));
        } else {
            int total = p->nuniforms, bi;
            for (bi = 0; bi < p->nblocks; bi++)
                total += p->blocks[bi].nmembers;
            if (which < 0 || which >= total) {
                JS_FreeValue(ctx, o);
                return JS_NULL;
            }
            if (which < p->nuniforms) {
                JS_SetPropertyStr(ctx, o, "name",
                    JS_NewString(ctx,
                                 p->uniforms[which].name));
                JS_SetPropertyStr(ctx, o, "size",
                    JS_NewInt32(ctx,
                        p->uniforms[which].arrlen > 0
                            ? p->uniforms[which].arrlen
                            : 1));
                JS_SetPropertyStr(ctx, o, "type",
                    JS_NewInt32(ctx, gl_gltype_of(
                        p->uniforms[which].type)));
            } else {
                int rest = which - p->nuniforms;
                for (bi = 0; bi < p->nblocks; bi++) {
                    if (rest < p->blocks[bi].nmembers) {
                        JS_SetPropertyStr(ctx, o, "name",
                            JS_NewString(ctx, p->blocks[bi]
                                .members[rest].name));
                        JS_SetPropertyStr(ctx, o, "size",
                            JS_NewInt32(ctx, p->blocks[bi]
                                .members[rest].arrlen > 0
                                ? p->blocks[bi]
                                      .members[rest].arrlen
                                : 1));
                        JS_SetPropertyStr(ctx, o, "type",
                            JS_NewInt32(ctx, gl_gltype_of(
                                p->blocks[bi]
                                    .members[rest].type)));
                        break;
                    }
                    rest -= p->blocks[bi].nmembers;
                }
            }
        }
        return o;
    }
    default:
        break;
    }
    return gl_js_method3(ctx, c, argc, argv, magic);
}

static int gl_uniloc_decode(JSContext *ctx, JSValueConst v,
                            int *prog, int *loc)
{
    int code = gl_js_unwrap(ctx, v, GLO_UNILOC);
    if (code < 0)
        return 0;
    *prog = code >> 8;
    *loc = (code & 0xff) - 1;
    return *loc >= 0;
}

/* ---- texture upload helpers ---- */
static int gl_tex_bound_idx(struct gl_ctx *c, int target)
{
    if (target == 0x0DE1)
        return c->bound_tex[c->active_unit];
    if (target == 0x806F)
        return c->bound_tex3d[c->active_unit];
    return -2;
}
static int gl_format_ncomp(int format)
{
    switch (format) {
    case 0x1908: case 0x8D99: return 4;      /* RGBA(_INT) */
    case 0x1907: case 0x8D98: return 3;      /* RGB(_INT) */
    case 0x8227: case 0x8228: return 2;      /* RG(_INT) */
    case 0x190A: return 2;                   /* LUMINANCE_ALPHA */
    default: return 1;
    }
}
static int gl_tex_type_size(int type)
{
    switch (type) {
    case 0x1406: case 0x1404: case 0x1405: return 4;
    case 0x1403: case 0x1402: case 0x140B: return 2;
    case 0x8033: case 0x8034: case 0x8363: return 2;
    case 0x84FA: return 4; /* UNSIGNED_INT_24_8 */
    case 0x8368: return 4; /* 2_10_10_10_REV */
    default: return 1;
    }
}
/* read one source component as float (normalized path)
   or int32 (integer path) */
static float gl_src_comp_f(const unsigned char *p, int type)
{
    switch (type) {
    case 0x1401: return *p / 255.0f;
    case 0x1400: {
        float v = (signed char)*p / 127.0f;
        return v < -1 ? -1 : v;
    }
    case 0x1403: {
        unsigned short v;
        memcpy(&v, p, 2);
        return v / 65535.0f;
    }
    case 0x1402: {
        short v;
        memcpy(&v, p, 2);
        float f = v / 32767.0f;
        return f < -1 ? -1 : f;
    }
    case 0x1405: {
        uint32_t v;
        memcpy(&v, p, 4);
        return v / 4294967295.0f;
    }
    case 0x1404: {
        int32_t v;
        memcpy(&v, p, 4);
        float f = v / 2147483647.0f;
        return f < -1 ? -1 : f;
    }
    case 0x1406: {
        float v;
        memcpy(&v, p, 4);
        return v;
    }
    case 0x140B: {
        unsigned short v;
        memcpy(&v, p, 2);
        return gl_half_to_float(v);
    }
    default: return 0;
    }
}
static int32_t gl_src_comp_i(const unsigned char *p, int type)
{
    switch (type) {
    case 0x1401: return *p;
    case 0x1400: return (signed char)*p;
    case 0x1403: {
        unsigned short v;
        memcpy(&v, p, 2);
        return v;
    }
    case 0x1402: {
        short v;
        memcpy(&v, p, 2);
        return v;
    }
    case 0x1405: case 0x1404: {
        int32_t v;
        memcpy(&v, p, 4);
        return v;
    }
    case 0x1406: {
        float v;
        memcpy(&v, p, 4);
        return (int32_t)v;
    }
    default: return 0;
    }
}
/* allocate level storage; returns 0 on bad dims */
static int gl_tex_alloc_level(struct gl_ctx *c,
                              struct gl_texture *tx,
                              int level, int w, int h, int d,
                              int internalformat)
{
    int kind = gl_format_kind(internalformat);
    size_t n = (size_t)w * h * d;
    (void)c;
    if (w < 0 || h < 0 || d < 0 || w > 1024 || h > 1024 ||
        d > 256 || n > 1024 * 1024)
        return 0;
    if (level == 0) {
        gl_texture_free_data(tx);
        tx->w = w;
        tx->h = h;
        tx->d = d;
        tx->internalformat = internalformat;
        tx->kind = kind == 1 ? GLTK_INT
                   : kind == 2 || kind == 4 ? GLTK_DEPTH
                                            : GLTK_RGBA8;
        tx->complete = w > 0 && h > 0;
        if (n == 0)
            return 1;
        if (tx->kind == GLTK_INT)
            tx->idata = (int32_t *)calloc(n * 4, 4);
        else if (tx->kind == GLTK_DEPTH)
            tx->fdata = (float *)calloc(n, 4);
        else
            tx->rgba = (unsigned char *)calloc(n, 4);
        return tx->idata || tx->fdata || tx->rgba;
    }
    if (level > 11)
        return 0;
    {
        int li = level - 1;
        free(tx->mips[li]);
        free(tx->imips[li]);
        tx->mips[li] = 0;
        tx->imips[li] = 0;
        tx->mipw[li] = w;
        tx->miph[li] = h;
        tx->mipd[li] = d;
        if (li >= tx->nmips)
            tx->nmips = li + 1;
        if (n == 0)
            return 1;
        if (tx->kind == GLTK_INT) {
            tx->imips[li] = (int32_t *)calloc(n * 4, 4);
            return tx->imips[li] != 0;
        }
        tx->mips[li] = (unsigned char *)calloc(n, 4);
        return tx->mips[li] != 0;
    }
}
/* upload pixels into a level region. bytes may be NULL
   (zero fill already done by alloc for texImage). */
static void gl_tex_upload(struct gl_ctx *c,
                          struct gl_texture *tx, int level,
                          int xoff, int yoff, int zoff,
                          int w, int h, int d,
                          int format, int type,
                          const unsigned char *bytes,
                          int len)
{
    int ncomp = gl_format_ncomp(format);
    int tsize = gl_tex_type_size(type);
    int rowlen = c->unpack_row_length > 0
                     ? c->unpack_row_length : w;
    int imgh = c->unpack_image_height > 0
                   ? c->unpack_image_height : h;
    int x, y, z, ch;
    if (!bytes)
        return;
    for (z = 0; z < d; z++)
        for (y = 0; y < h; y++) {
            int sy = c->unpack_flip_y && d == 1
                         ? h - 1 - y : y;
            for (x = 0; x < w; x++) {
                size_t sidx = ((size_t)(c->unpack_skip_images +
                                        z) * imgh +
                               c->unpack_skip_rows + sy) *
                                  rowlen +
                              c->unpack_skip_pixels + x;
                const unsigned char *sp =
                    bytes + sidx * ncomp * tsize;
                int dx = xoff + x, dy = yoff + y,
                    dz = zoff + z;
                int lw, lh, ld;
                size_t didx;
                if (sidx * ncomp * tsize +
                        (size_t)ncomp * tsize >
                    (size_t)len)
                    continue;
                gl_level_dims(tx, level, &lw, &lh, &ld);
                if (dx < 0 || dy < 0 || dz < 0 ||
                    dx >= lw || dy >= lh || dz >= ld)
                    continue;
                didx = ((size_t)dz * lh + dy) * lw + dx;
                if (tx->kind == GLTK_INT) {
                    int32_t *dp;
                    if (level == 0) {
                        if (!tx->idata) continue;
                        dp = tx->idata + didx * 4;
                    } else {
                        if (level - 1 >= tx->nmips ||
                            !tx->imips[level - 1])
                            continue;
                        dp = tx->imips[level - 1] + didx * 4;
                    }
                    dp[0] = dp[1] = dp[2] = 0;
                    dp[3] = 1;
                    for (ch = 0; ch < ncomp && ch < 4; ch++)
                        dp[ch] = gl_src_comp_i(
                            sp + ch * tsize, type);
                } else if (tx->kind == GLTK_DEPTH) {
                    float v;
                    if (level != 0 || !tx->fdata)
                        continue;
                    if (type == 0x1406)
                        memcpy(&v, sp, 4);
                    else if (type == 0x84FA) {
                        uint32_t u;
                        memcpy(&u, sp, 4);
                        v = (u >> 8) / 16777215.0f;
                    } else if (type == 0x1405) {
                        uint32_t u;
                        memcpy(&u, sp, 4);
                        v = u / 4294967295.0f;
                    } else
                        v = gl_src_comp_f(sp, type);
                    tx->fdata[didx] = v;
                } else {
                    unsigned char *dp;
                    float fv[4] = { 0, 0, 0, 1 };
                    if (level == 0) {
                        if (!tx->rgba) continue;
                        dp = tx->rgba + didx * 4;
                    } else {
                        if (level - 1 >= tx->nmips ||
                            !tx->mips[level - 1])
                            continue;
                        dp = tx->mips[level - 1] + didx * 4;
                    }
                    if (type == 0x8363) { /* 5_6_5 */
                        unsigned short u;
                        memcpy(&u, sp, 2);
                        fv[0] = ((u >> 11) & 31) / 31.0f;
                        fv[1] = ((u >> 5) & 63) / 63.0f;
                        fv[2] = (u & 31) / 31.0f;
                    } else if (type == 0x8033) { /* 4_4_4_4 */
                        unsigned short u;
                        memcpy(&u, sp, 2);
                        fv[0] = ((u >> 12) & 15) / 15.0f;
                        fv[1] = ((u >> 8) & 15) / 15.0f;
                        fv[2] = ((u >> 4) & 15) / 15.0f;
                        fv[3] = (u & 15) / 15.0f;
                    } else if (type == 0x8034) { /* 5_5_5_1 */
                        unsigned short u;
                        memcpy(&u, sp, 2);
                        fv[0] = ((u >> 11) & 31) / 31.0f;
                        fv[1] = ((u >> 6) & 31) / 31.0f;
                        fv[2] = ((u >> 1) & 31) / 31.0f;
                        fv[3] = u & 1 ? 1 : 0;
                    } else if (format == 0x1909) {
                        fv[0] = fv[1] = fv[2] =
                            gl_src_comp_f(sp, type);
                    } else if (format == 0x190A) {
                        fv[0] = fv[1] = fv[2] =
                            gl_src_comp_f(sp, type);
                        fv[3] = gl_src_comp_f(sp + tsize,
                                              type);
                    } else if (format == 0x1906) {
                        fv[0] = fv[1] = fv[2] = 0;
                        fv[3] = gl_src_comp_f(sp, type);
                    } else {
                        for (ch = 0; ch < ncomp && ch < 4;
                             ch++)
                            fv[ch] = gl_src_comp_f(
                                sp + ch * tsize, type);
                    }
                    for (ch = 0; ch < 4; ch++) {
                        float v = fv[ch];
                        if (v < 0) v = 0;
                        if (v > 1) v = 1;
                        dp[ch] =
                            (unsigned char)(v * 255 + 0.5f);
                    }
                }
            }
        }
}
static void gl_generate_mipmap(struct gl_ctx *c,
                               struct gl_texture *tx)
{
    int level, w = tx->w, h = tx->h, d = tx->d;
    if (tx->w <= 0)
        return;
    if (!c->is2 && (!gl_is_pot(tx->w) || !gl_is_pot(tx->h))) {
        c->error = 0x0502; /* NPOT in WebGL1 */
        return;
    }
    for (level = 1; level <= 11; level++) {
        int nw = w / 2, nh = h / 2, nd = d / 2;
        int x, y, z, ch;
        if (nw < 1) nw = 1;
        if (nh < 1) nh = 1;
        if (nd < 1) nd = 1;
        if (!gl_tex_alloc_level(c, tx, level, nw, nh, nd,
                                tx->internalformat))
            return;
        for (z = 0; z < nd; z++)
            for (y = 0; y < nh; y++)
                for (x = 0; x < nw; x++) {
                    int dx, dy, dz;
                    float acc[4] = { 0, 0, 0, 0 };
                    int cnt = 0;
                    for (dz = 0; dz < 2; dz++)
                        for (dy = 0; dy < 2; dy++)
                            for (dx = 0; dx < 2; dx++) {
                                int sx = x * 2 + dx;
                                int sy = y * 2 + dy;
                                int sz = z * 2 + dz;
                                float t4[4];
                                if (sx >= w) sx = w - 1;
                                if (sy >= h) sy = h - 1;
                                if (sz >= d) sz = d - 1;
                                gl_texel(tx, level - 1, sx,
                                         sy, sz, t4);
                                for (ch = 0; ch < 4; ch++)
                                    acc[ch] += t4[ch];
                                cnt++;
                            }
                    if (tx->kind == GLTK_INT) {
                        int32_t *dp = tx->imips[level - 1] +
                            (((size_t)z * nh + y) * nw + x) *
                                4;
                        for (ch = 0; ch < 4; ch++)
                            dp[ch] = (int32_t)(acc[ch] / cnt);
                    } else if (tx->kind == GLTK_RGBA8) {
                        unsigned char *dp =
                            tx->mips[level - 1] +
                            (((size_t)z * nh + y) * nw + x) *
                                4;
                        for (ch = 0; ch < 4; ch++) {
                            float v = acc[ch] / cnt;
                            if (v < 0) v = 0;
                            if (v > 1) v = 1;
                            dp[ch] = (unsigned char)(
                                v * 255 + 0.5f);
                        }
                    }
                }
        w = nw;
        h = nh;
        d = nd;
        if (w == 1 && h == 1 && d == 1)
            break;
    }
}
/* renderbuffer storage alloc */
static void gl_rb_storage(struct gl_ctx *c, struct gl_rb *rb,
                          int samples, int fmt, int w,
                          int h)
{
    int kind = gl_format_kind(fmt);
    int scale = samples > 1 ? 2 : 1;
    size_t n;
    (void)c;
    free(rb->color);
    free(rb->idata);
    free(rb->depth);
    free(rb->stencil);
    rb->color = 0;
    rb->idata = 0;
    rb->depth = 0;
    rb->stencil = 0;
    rb->w = w;
    rb->h = h;
    rb->internalformat = fmt;
    rb->samples = samples;
    n = (size_t)w * scale * h * scale;
    if (kind == 1)
        rb->idata = (int32_t *)calloc(n * 4, 4);
    else if (kind == 2 || kind == 4) {
        size_t i;
        rb->depth = (float *)malloc(n * sizeof(float));
        if (rb->depth)
            for (i = 0; i < n; i++)
                rb->depth[i] = 1.0f;
        if (kind == 4)
            rb->stencil =
                (unsigned char *)calloc(n, 1);
    } else if (kind == 3)
        rb->stencil = (unsigned char *)calloc(n, 1);
    else
        rb->color = (unsigned char *)calloc(n, 4);
}

static JSValue gl_js_method3(JSContext *ctx,
                             struct gl_ctx *c, int argc,
                             JSValueConst *argv, int magic)
{
    int i, idx;
    /* attrib state (current VAO) */
    if (magic == GLM_enableVertexAttribArray ||
        magic == GLM_disableVertexAttribArray) {
        idx = gl_arg_int(ctx, argc, argv, 0, -1);
        if (idx >= 0 && idx < 8)
            c->cur_attribs[idx].enabled =
                magic == GLM_enableVertexAttribArray;
        return JS_UNDEFINED;
    }
    if (magic == GLM_vertexAttribPointer ||
        magic == GLM_vertexAttribIPointer) {
        idx = gl_arg_int(ctx, argc, argv, 0, -1);
        if (idx < 0 || idx >= 8) {
            c->error = 0x0501;
            return JS_UNDEFINED;
        }
        c->cur_attribs[idx].buffer = c->bound_array_buffer;
        c->cur_attribs[idx].size =
            gl_arg_int(ctx, argc, argv, 1, 4);
        c->cur_attribs[idx].type =
            gl_arg_int(ctx, argc, argv, 2, 0x1406);
        if (magic == GLM_vertexAttribIPointer) {
            c->cur_attribs[idx].integer = 1;
            c->cur_attribs[idx].normalized = 0;
            c->cur_attribs[idx].stride =
                gl_arg_int(ctx, argc, argv, 3, 0);
            c->cur_attribs[idx].offset =
                gl_arg_int(ctx, argc, argv, 4, 0);
        } else {
            c->cur_attribs[idx].integer = 0;
            c->cur_attribs[idx].normalized =
                gl_arg_bool(ctx, argc, argv, 3);
            c->cur_attribs[idx].stride =
                gl_arg_int(ctx, argc, argv, 4, 0);
            c->cur_attribs[idx].offset =
                gl_arg_int(ctx, argc, argv, 5, 0);
        }
        return JS_UNDEFINED;
    }
    if (magic == GLM_vertexAttribDivisor) {
        idx = gl_arg_int(ctx, argc, argv, 0, -1);
        if (idx >= 0 && idx < 8)
            c->cur_attribs[idx].divisor =
                gl_arg_int(ctx, argc, argv, 1, 0);
        return JS_UNDEFINED;
    }
    if (magic >= GLM_vertexAttrib1f &&
        magic <= GLM_vertexAttrib4fv) {
        int n = (magic - GLM_vertexAttrib1f) % 4 + 1;
        int isv = magic >= GLM_vertexAttrib1fv;
        idx = gl_arg_int(ctx, argc, argv, 0, -1);
        if (idx >= 0 && idx < 8) {
            float vals[4] = { 0, 0, 0, 1 };
            if (isv) {
                if (argc > 1)
                    gl_arg_floats(ctx, argv[1], vals, n);
            } else {
                for (i = 0; i < n; i++)
                    vals[i] = (float)gl_arg_num(
                        ctx, argc, argv, 1 + i, 0);
            }
            for (i = 0; i < 4; i++)
                c->cur_attribs[idx].current[i] = vals[i];
        }
        return JS_UNDEFINED;
    }
    if (magic >= GLM_vertexAttribI4i &&
        magic <= GLM_vertexAttribI4uiv) {
        int isv = magic >= GLM_vertexAttribI4iv;
        idx = gl_arg_int(ctx, argc, argv, 0, -1);
        if (idx >= 0 && idx < 8) {
            if (isv) {
                float vals[4] = { 0, 0, 0, 1 };
                if (argc > 1)
                    gl_arg_floats(ctx, argv[1], vals, 4);
                for (i = 0; i < 4; i++)
                    c->cur_attribs[idx].currenti[i] =
                        (int32_t)vals[i];
            } else {
                for (i = 0; i < 4; i++)
                    c->cur_attribs[idx].currenti[i] =
                        gl_arg_int(ctx, argc, argv, 1 + i,
                                   i == 3 ? 1 : 0);
            }
            for (i = 0; i < 4; i++)
                c->cur_attribs[idx].current[i] =
                    (float)c->cur_attribs[idx].currenti[i];
        }
        return JS_UNDEFINED;
    }
    if (magic == GLM_getVertexAttrib) {
        int pname = gl_arg_int(ctx, argc, argv, 1, 0);
        idx = gl_arg_int(ctx, argc, argv, 0, -1);
        if (idx < 0 || idx >= 8)
            return JS_NULL;
        switch (pname) {
        case 0x8622:
            return JS_NewBool(ctx,
                              c->cur_attribs[idx].enabled);
        case 0x8623:
            return JS_NewInt32(ctx, c->cur_attribs[idx].size);
        case 0x8625:
            return JS_NewInt32(ctx, c->cur_attribs[idx].type);
        case 0x886A:
            return JS_NewBool(
                ctx, c->cur_attribs[idx].normalized);
        case 0x8624:
            return JS_NewInt32(ctx,
                               c->cur_attribs[idx].stride);
        case 0x889F:
            if (c->cur_attribs[idx].buffer < 0)
                return JS_NULL;
            return gl_js_wrap(ctx, GLO_BUFFER,
                              c->cur_attribs[idx].buffer);
        case 0x88FE: /* DIVISOR */
            return JS_NewInt32(ctx,
                               c->cur_attribs[idx].divisor);
        case 0x88FD: /* INTEGER */
            return JS_NewBool(ctx,
                              c->cur_attribs[idx].integer);
        case 0x8626: {
            JSValue arr = JS_NewArray(ctx);
            for (i = 0; i < 4; i++)
                JS_SetPropertyUint32(
                    ctx, arr, i,
                    JS_NewFloat64(
                        ctx, c->cur_attribs[idx].current[i]));
            return arr;
        }
        default:
            return JS_NULL;
        }
    }
    if (magic == GLM_getVertexAttribOffset) {
        idx = gl_arg_int(ctx, argc, argv, 0, -1);
        if (idx < 0 || idx >= 8)
            return JS_NewInt32(ctx, 0);
        return JS_NewInt32(ctx, c->cur_attribs[idx].offset);
    }
    /* uniforms (f/i/ui scalar+vector share storage) */
    if ((magic >= GLM_uniform1f && magic <= GLM_uniform4iv) ||
        (magic >= GLM_uniform1ui &&
         magic <= GLM_uniform4uiv)) {
        int prog, loc, group, ncomp, isvec;
        float vals[256];
        int n = 0, slots, j;
        if (magic >= GLM_uniform1ui) {
            group = magic - GLM_uniform1ui;
            ncomp = group % 4 + 1;
            isvec = group >= 4;
        } else {
            group = magic - GLM_uniform1f;
            ncomp = group % 4 + 1;
            isvec = group >= 8;
        }
        if (argc < 1 ||
            !gl_uniloc_decode(ctx, argv[0], &prog, &loc))
            return JS_UNDEFINED;
        if (prog != c->cur_program || prog < 0 ||
            prog >= GL_MAXOBJ)
            return JS_UNDEFINED;
        if (isvec) {
            int src_off = 0;
            if (argc > 2)
                src_off = gl_arg_int(ctx, argc, argv, 2, 0);
            if (argc > 1)
                n = gl_arg_floats(ctx, argv[1], vals, 256);
            if (src_off > 0 && src_off < n) {
                memmove(vals, vals + src_off,
                        (n - src_off) * sizeof(float));
                n -= src_off;
            }
            if (argc > 3) {
                int want = gl_arg_int(ctx, argc, argv, 3, 0);
                if (want > 0 && want < n)
                    n = want;
            }
        } else {
            for (i = 0; i < ncomp; i++)
                vals[i] = (float)gl_arg_num(
                    ctx, argc, argv, 1 + i, 0);
            n = ncomp;
        }
        slots = n / ncomp;
        if (slots < 1)
            slots = 1;
        for (j = 0; j < slots && loc + j < 64; j++) {
            for (i = 0; i < 4; i++)
                c->programs[prog]->uvalues[loc + j][i] =
                    i < ncomp && j * ncomp + i < n
                        ? vals[j * ncomp + i]
                        : (i == 3 ? 1 : 0);
        }
        return JS_UNDEFINED;
    }
    if ((magic >= GLM_uniformMatrix2fv &&
         magic <= GLM_uniformMatrix4fv) ||
        (magic >= GLM_uniformMatrix2x3fv &&
         magic <= GLM_uniformMatrix4x3fv)) {
        static const int dims[10][2] = {
            { 2, 2 }, { 3, 3 }, { 4, 4 },   /* square */
            { 2, 3 }, { 3, 2 }, { 2, 4 },
            { 4, 2 }, { 3, 4 }, { 4, 3 }, { 0, 0 }
        };
        int prog, loc;
        int which = magic <= GLM_uniformMatrix4fv
                        ? magic - GLM_uniformMatrix2fv
                        : 3 + (magic - GLM_uniformMatrix2x3fv);
        int cols = dims[which][0], rows = dims[which][1];
        float vals[256];
        int n = 0, mats, j, col, row;
        if (argc < 1 ||
            !gl_uniloc_decode(ctx, argv[0], &prog, &loc))
            return JS_UNDEFINED;
        if (prog != c->cur_program || prog < 0 ||
            prog >= GL_MAXOBJ)
            return JS_UNDEFINED;
        if (argc > 2)
            n = gl_arg_floats(ctx, argv[2], vals, 256);
        if (argc > 3) {
            int src_off = gl_arg_int(ctx, argc, argv, 3, 0);
            if (src_off > 0 && src_off < n) {
                memmove(vals, vals + src_off,
                        (n - src_off) * sizeof(float));
                n -= src_off;
            }
            if (argc > 4) {
                int want = gl_arg_int(ctx, argc, argv, 4, 0);
                if (want > 0 && want < n)
                    n = want;
            }
        }
        mats = cols * rows > 0 ? n / (cols * rows) : 0;
        if (mats < 1)
            mats = 1;
        for (j = 0; j < mats; j++)
            for (col = 0; col < cols; col++) {
                if (loc + j * cols + col >= 64)
                    continue;
                for (row = 0; row < 4; row++)
                    c->programs[prog]
                        ->uvalues[loc + j * cols + col][row] =
                        row < rows
                            ? vals[j * cols * rows +
                                   col * rows + row]
                            : 0;
            }
        return JS_UNDEFINED;
    }
    if (magic == GLM_getUniform) {
        int prog, loc;
        JSValue arr;
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        if (argc < 2 ||
            !gl_uniloc_decode(ctx, argv[1], &prog, &loc))
            return JS_NULL;
        (void)idx;
        arr = JS_NewArray(ctx);
        for (i = 0; i < 4; i++)
            JS_SetPropertyUint32(
                ctx, arr, i,
                JS_NewFloat64(
                    ctx, c->programs[prog]->uvalues[loc][i]));
        return arr;
    }
    switch (magic) {
    /* ---- textures ---- */
    case GLM_createTexture:
        idx = gl_alloc_obj((int *)c->textures,
                           (int)sizeof(struct gl_texture));
        if (idx < 0) {
            c->error = 0x0505;
            return JS_NULL;
        }
        memset(&c->textures[idx], 0,
               sizeof(struct gl_texture));
        c->textures[idx].used = 1;
        c->textures[idx].d = 1;
        c->textures[idx].target = 0x0DE1;
        c->textures[idx].min_filter = 0x2702;
        c->textures[idx].mag_filter = 0x2601;
        c->textures[idx].wrap_s = 0x2901;
        c->textures[idx].wrap_t = 0x2901;
        c->textures[idx].wrap_r = 0x2901;
        c->textures[idx].max_level = 1000;
        c->textures[idx].max_lod = 1000;
        c->textures[idx].min_lod = -1000;
        return gl_js_wrap(ctx, GLO_TEXTURE, idx);
    case GLM_bindTexture: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        idx = argc > 1 ? gl_js_unwrap(ctx, argv[1],
                                      GLO_TEXTURE) : -1;
        if (target == 0x0DE1)
            c->bound_tex[c->active_unit] = idx;
        else if (target == 0x806F)
            c->bound_tex3d[c->active_unit] = idx;
        else {
            c->error = 0x0500; /* cube/array unsupported */
            return JS_UNDEFINED;
        }
        if (idx >= 0 && idx < GL_MAXOBJ &&
            c->textures[idx].used &&
            c->textures[idx].w == 0)
            c->textures[idx].target = target;
        return JS_UNDEFINED;
    }
    case GLM_activeTexture: {
        int u = gl_arg_int(ctx, argc, argv, 0, 0x84C0) -
                0x84C0;
        if (u >= 0 && u < 8)
            c->active_unit = u;
        else
            c->error = 0x0501;
        return JS_UNDEFINED;
    }
    case GLM_texParameteri:
    case GLM_texParameterf: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        int pname = gl_arg_int(ctx, argc, argv, 1, 0);
        int v = gl_arg_int(ctx, argc, argv, 2, 0);
        double fv = gl_arg_num(ctx, argc, argv, 2, 0);
        struct gl_texture *tx;
        idx = gl_tex_bound_idx(c, target);
        if (idx < 0)
            return JS_UNDEFINED;
        tx = &c->textures[idx];
        switch (pname) {
        case 0x2801: tx->min_filter = v; break;
        case 0x2800: tx->mag_filter = v; break;
        case 0x2802: tx->wrap_s = v; break;
        case 0x2803: tx->wrap_t = v; break;
        case 0x8072: tx->wrap_r = v; break;
        case 0x813C: tx->base_level = v; break;
        case 0x813D: tx->max_level = v; break;
        case 0x813A: tx->min_lod = (float)fv; break;
        case 0x813B: tx->max_lod = (float)fv; break;
        case 0x884C: /* COMPARE_MODE: accepted, compare
                        sampling not implemented (stated) */
        case 0x884D:
        case 0x84FE: /* anisotropy: max 1 (stated) */
            break;
        default: break;
        }
        return JS_UNDEFINED;
    }
    case GLM_getTexParameter: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        int pname = gl_arg_int(ctx, argc, argv, 1, 0);
        struct gl_texture *tx;
        idx = gl_tex_bound_idx(c, target);
        if (idx < 0)
            return JS_NULL;
        tx = &c->textures[idx];
        switch (pname) {
        case 0x2801: return JS_NewInt32(ctx, tx->min_filter);
        case 0x2800: return JS_NewInt32(ctx, tx->mag_filter);
        case 0x2802: return JS_NewInt32(ctx, tx->wrap_s);
        case 0x2803: return JS_NewInt32(ctx, tx->wrap_t);
        case 0x8072: return JS_NewInt32(ctx, tx->wrap_r);
        case 0x813C: return JS_NewInt32(ctx, tx->base_level);
        case 0x813D: return JS_NewInt32(ctx, tx->max_level);
        case 0x813A:
            return JS_NewFloat64(ctx, tx->min_lod);
        case 0x813B:
            return JS_NewFloat64(ctx, tx->max_lod);
        case 0x84FE: return JS_NewFloat64(ctx, 1);
        default: return JS_NULL;
        }
    }
    case GLM_texImage2D:
    case GLM_texSubImage2D:
    case GLM_texImage3D:
    case GLM_texSubImage3D: {
        struct gl_texture *tx;
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        int level = gl_arg_int(ctx, argc, argv, 1, 0);
        int is3d = magic == GLM_texImage3D ||
                   magic == GLM_texSubImage3D;
        int issub = magic == GLM_texSubImage2D ||
                    magic == GLM_texSubImage3D;
        int internal = 0x1908, w = 0, h = 0, d = 1;
        int xoff = 0, yoff = 0, zoff = 0;
        int format = 0x1908, type = 0x1401;
        const unsigned char *bytes = 0;
        JSValue freeme = JS_UNDEFINED;
        int len = -1;
        idx = gl_tex_bound_idx(c, target);
        if (idx < 0) {
            c->error = 0x0502;
            return JS_UNDEFINED;
        }
        tx = &c->textures[idx];
        tx->target = target;
        if (!issub && !is3d && argc == 6) {
            /* source form: ImageData */
            JSValue wv = JS_GetPropertyStr(ctx, argv[5],
                                           "width");
            JSValue hv = JS_GetPropertyStr(ctx, argv[5],
                                           "height");
            int32_t sw = 0, sh2 = 0;
            internal = gl_arg_int(ctx, argc, argv, 2, 0x1908);
            format = gl_arg_int(ctx, argc, argv, 3, 0x1908);
            type = gl_arg_int(ctx, argc, argv, 4, 0x1401);
            if (!JS_IsException(wv))
                JS_ToInt32(ctx, &sw, wv);
            if (!JS_IsException(hv))
                JS_ToInt32(ctx, &sh2, hv);
            JS_FreeValue(ctx, wv);
            JS_FreeValue(ctx, hv);
            w = sw;
            h = sh2;
            if (!gl_tex_alloc_level(c, tx, level, w, h, 1,
                                    internal)) {
                c->error = 0x0501;
                return JS_UNDEFINED;
            }
            {
                JSValue dv = JS_GetPropertyStr(ctx, argv[5],
                                               "data");
                if (!JS_IsException(dv) &&
                    !JS_IsUndefined(dv))
                    len = gl_arg_bytes(ctx, dv, &bytes,
                                       &freeme);
                if (len >= 0)
                    gl_tex_upload(c, tx, level, 0, 0, 0,
                                  w, h, 1, format, type,
                                  bytes, len);
                else
                    c->error = 0x0501; /* canvas/img source
                                          stated: ImageData
                                          or typed array */
                if (!JS_IsUndefined(freeme))
                    JS_FreeValue(ctx, freeme);
                JS_FreeValue(ctx, dv);
            }
            return JS_UNDEFINED;
        }
        if (issub && !is3d && argc == 7) {
            /* texSubImage2D source form */
            JSValue wv = JS_GetPropertyStr(ctx, argv[6],
                                           "width");
            JSValue hv = JS_GetPropertyStr(ctx, argv[6],
                                           "height");
            int32_t sw = 0, sh2 = 0;
            xoff = gl_arg_int(ctx, argc, argv, 2, 0);
            yoff = gl_arg_int(ctx, argc, argv, 3, 0);
            format = gl_arg_int(ctx, argc, argv, 4, 0x1908);
            type = gl_arg_int(ctx, argc, argv, 5, 0x1401);
            if (!JS_IsException(wv))
                JS_ToInt32(ctx, &sw, wv);
            if (!JS_IsException(hv))
                JS_ToInt32(ctx, &sh2, hv);
            JS_FreeValue(ctx, wv);
            JS_FreeValue(ctx, hv);
            w = sw;
            h = sh2;
            {
                JSValue dv = JS_GetPropertyStr(ctx, argv[6],
                                               "data");
                if (!JS_IsException(dv) &&
                    !JS_IsUndefined(dv))
                    len = gl_arg_bytes(ctx, dv, &bytes,
                                       &freeme);
                if (len >= 0)
                    gl_tex_upload(c, tx, level, xoff, yoff,
                                  0, w, h, 1, format, type,
                                  bytes, len);
                else
                    c->error = 0x0501;
                if (!JS_IsUndefined(freeme))
                    JS_FreeValue(ctx, freeme);
                JS_FreeValue(ctx, dv);
            }
            return JS_UNDEFINED;
        }
        /* sized forms */
        if (!issub && !is3d) {
            internal = gl_arg_int(ctx, argc, argv, 2, 0x1908);
            w = gl_arg_int(ctx, argc, argv, 3, 0);
            h = gl_arg_int(ctx, argc, argv, 4, 0);
            format = gl_arg_int(ctx, argc, argv, 6, 0x1908);
            type = gl_arg_int(ctx, argc, argv, 7, 0x1401);
        } else if (issub && !is3d) {
            xoff = gl_arg_int(ctx, argc, argv, 2, 0);
            yoff = gl_arg_int(ctx, argc, argv, 3, 0);
            w = gl_arg_int(ctx, argc, argv, 4, 0);
            h = gl_arg_int(ctx, argc, argv, 5, 0);
            format = gl_arg_int(ctx, argc, argv, 6, 0x1908);
            type = gl_arg_int(ctx, argc, argv, 7, 0x1401);
        } else if (!issub && is3d) {
            internal = gl_arg_int(ctx, argc, argv, 2, 0x1908);
            w = gl_arg_int(ctx, argc, argv, 3, 0);
            h = gl_arg_int(ctx, argc, argv, 4, 0);
            d = gl_arg_int(ctx, argc, argv, 5, 0);
            format = gl_arg_int(ctx, argc, argv, 7, 0x1908);
            type = gl_arg_int(ctx, argc, argv, 8, 0x1401);
        } else {
            xoff = gl_arg_int(ctx, argc, argv, 2, 0);
            yoff = gl_arg_int(ctx, argc, argv, 3, 0);
            zoff = gl_arg_int(ctx, argc, argv, 4, 0);
            w = gl_arg_int(ctx, argc, argv, 5, 0);
            h = gl_arg_int(ctx, argc, argv, 6, 0);
            d = gl_arg_int(ctx, argc, argv, 7, 0);
            format = gl_arg_int(ctx, argc, argv, 8, 0x1908);
            type = gl_arg_int(ctx, argc, argv, 9, 0x1401);
        }
        if (!issub) {
            if (tx->immutable && level == 0) {
                c->error = 0x0502;
                return JS_UNDEFINED;
            }
            if (!gl_tex_alloc_level(c, tx, level, w, h, d,
                                    internal)) {
                c->error = 0x0501;
                return JS_UNDEFINED;
            }
        }
        {
            int pixarg = is3d ? (issub ? 10 : 9) : 8;
            if (argc > pixarg &&
                !JS_IsNull(argv[pixarg]) &&
                !JS_IsUndefined(argv[pixarg])) {
                if (JS_IsNumber(argv[pixarg])) {
                    /* PIXEL_UNPACK_BUFFER offset */
                    int off = gl_arg_int(ctx, argc, argv,
                                         pixarg, 0);
                    int bidx = c->bound_pixel_unpack;
                    if (bidx >= 0 &&
                        c->buffers[bidx].data &&
                        off >= 0 &&
                        off < c->buffers[bidx].size) {
                        bytes = c->buffers[bidx].data + off;
                        len = c->buffers[bidx].size - off;
                    } else {
                        c->error = 0x0502;
                        return JS_UNDEFINED;
                    }
                } else {
                    len = gl_arg_bytes(ctx, argv[pixarg],
                                       &bytes, &freeme);
                    if (len >= 0 && argc > pixarg + 1) {
                        int soff = gl_arg_int(
                            ctx, argc, argv, pixarg + 1, 0);
                        if (soff > 0 && soff < len) {
                            bytes += soff;
                            len -= soff;
                        }
                    }
                }
                if (len >= 0)
                    gl_tex_upload(c, tx, level, xoff, yoff,
                                  zoff, w, h, d, format,
                                  type, bytes, len);
                if (!JS_IsUndefined(freeme))
                    JS_FreeValue(ctx, freeme);
            }
        }
        return JS_UNDEFINED;
    }
    case GLM_texStorage2D:
    case GLM_texStorage3D: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        int levels = gl_arg_int(ctx, argc, argv, 1, 1);
        int internal = gl_arg_int(ctx, argc, argv, 2, 0x8058);
        int w = gl_arg_int(ctx, argc, argv, 3, 0);
        int h = gl_arg_int(ctx, argc, argv, 4, 0);
        int d = magic == GLM_texStorage3D
                    ? gl_arg_int(ctx, argc, argv, 5, 0) : 1;
        struct gl_texture *tx;
        int lv, lw = w, lh = h, ld = d;
        idx = gl_tex_bound_idx(c, target);
        if (idx < 0) {
            c->error = 0x0502;
            return JS_UNDEFINED;
        }
        tx = &c->textures[idx];
        tx->target = target;
        if (!gl_tex_alloc_level(c, tx, 0, w, h, d,
                                internal)) {
            c->error = 0x0501;
            return JS_UNDEFINED;
        }
        for (lv = 1; lv < levels && lv <= 11; lv++) {
            lw = lw / 2; if (lw < 1) lw = 1;
            lh = lh / 2; if (lh < 1) lh = 1;
            ld = ld / 2; if (ld < 1) ld = 1;
            gl_tex_alloc_level(c, tx, lv, lw, lh, ld,
                               internal);
        }
        tx->immutable = 1;
        return JS_UNDEFINED;
    }
    case GLM_deleteTexture:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_TEXTURE) : -1;
        if (idx >= 0 && idx < GL_MAXOBJ) {
            gl_texture_free_data(&c->textures[idx]);
            memset(&c->textures[idx], 0,
                   sizeof(struct gl_texture));
            for (i = 0; i < 8; i++) {
                if (c->bound_tex[i] == idx)
                    c->bound_tex[i] = -1;
                if (c->bound_tex3d[i] == idx)
                    c->bound_tex3d[i] = -1;
            }
        }
        return JS_UNDEFINED;
    case GLM_isTexture:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_TEXTURE) : -1;
        return JS_NewBool(ctx, idx >= 0 && idx < GL_MAXOBJ &&
                                   c->textures[idx].used);
    case GLM_generateMipmap: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        idx = gl_tex_bound_idx(c, target);
        if (idx >= 0)
            gl_generate_mipmap(c, &c->textures[idx]);
        return JS_UNDEFINED;
    }
    case GLM_compressedTexImage2D:
    case GLM_compressedTexSubImage2D:
        c->error = 0x0500; /* no compressed formats (stated) */
        return JS_UNDEFINED;
    case GLM_copyTexImage2D:
    case GLM_copyTexSubImage2D:
    case GLM_copyTexSubImage3D: {
        /* copy from read framebuffer into bound texture */
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        int level = gl_arg_int(ctx, argc, argv, 1, 0);
        struct gl_target rt;
        struct gl_texture *tx;
        int x, y, w, h, xoff = 0, yoff = 0, zoff = 0;
        int internal = 0x1908;
        idx = gl_tex_bound_idx(c, target);
        if (idx < 0 || !gl_get_read_target(c, &rt))
            return JS_UNDEFINED;
        tx = &c->textures[idx];
        if (magic == GLM_copyTexImage2D) {
            internal = gl_arg_int(ctx, argc, argv, 2, 0x1908);
            x = gl_arg_int(ctx, argc, argv, 3, 0);
            y = gl_arg_int(ctx, argc, argv, 4, 0);
            w = gl_arg_int(ctx, argc, argv, 5, 0);
            h = gl_arg_int(ctx, argc, argv, 6, 0);
            if (!gl_tex_alloc_level(c, tx, level, w, h, 1,
                                    internal))
                return JS_UNDEFINED;
        } else if (magic == GLM_copyTexSubImage2D) {
            xoff = gl_arg_int(ctx, argc, argv, 2, 0);
            yoff = gl_arg_int(ctx, argc, argv, 3, 0);
            x = gl_arg_int(ctx, argc, argv, 4, 0);
            y = gl_arg_int(ctx, argc, argv, 5, 0);
            w = gl_arg_int(ctx, argc, argv, 6, 0);
            h = gl_arg_int(ctx, argc, argv, 7, 0);
        } else {
            xoff = gl_arg_int(ctx, argc, argv, 2, 0);
            yoff = gl_arg_int(ctx, argc, argv, 3, 0);
            zoff = gl_arg_int(ctx, argc, argv, 4, 0);
            x = gl_arg_int(ctx, argc, argv, 5, 0);
            y = gl_arg_int(ctx, argc, argv, 6, 0);
            w = gl_arg_int(ctx, argc, argv, 7, 0);
            h = gl_arg_int(ctx, argc, argv, 8, 0);
        }
        {
            int att = rt.read_buffer;
            int px, py;
            if (att < 0 || att > 3 ||
                !rt.att[att].color)
                return JS_UNDEFINED;
            for (py = 0; py < h; py++)
                for (px = 0; px < w; px++) {
                    int sx = (x + px) * rt.scale;
                    int sy = (y + py) * rt.scale;
                    int lw, lh, ld;
                    unsigned char *dp;
                    if (sx < 0 || sy < 0 ||
                        sx >= rt.w * rt.scale ||
                        sy >= rt.h * rt.scale)
                        continue;
                    gl_level_dims(tx, level, &lw, &lh, &ld);
                    if (xoff + px >= lw || yoff + py >= lh)
                        continue;
                    if (level == 0) {
                        if (!tx->rgba) continue;
                        dp = tx->rgba +
                            (((size_t)zoff * lh + yoff + py) *
                                 lw + xoff + px) * 4;
                    } else {
                        if (level - 1 >= tx->nmips ||
                            !tx->mips[level - 1])
                            continue;
                        dp = tx->mips[level - 1] +
                            (((size_t)zoff * lh + yoff + py) *
                                 lw + xoff + px) * 4;
                    }
                    memcpy(dp,
                           rt.att[att].color +
                               ((size_t)sy * rt.w * rt.scale +
                                sx) * 4,
                           4);
                }
        }
        return JS_UNDEFINED;
    }
    /* ---- framebuffers / renderbuffers ---- */
    case GLM_createFramebuffer:
        idx = gl_alloc_obj((int *)c->fbos,
                           (int)sizeof(struct gl_fbo));
        if (idx < 0)
            return JS_NULL;
        memset(&c->fbos[idx], 0, sizeof(struct gl_fbo));
        c->fbos[idx].used = 1;
        c->fbos[idx].draw_buffers[0] = 0;
        c->fbos[idx].draw_buffers[1] =
            c->fbos[idx].draw_buffers[2] =
                c->fbos[idx].draw_buffers[3] = -1;
        c->fbos[idx].read_buffer = 0;
        return gl_js_wrap(ctx, GLO_FBO, idx);
    case GLM_bindFramebuffer: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        idx = argc > 1 ? gl_js_unwrap(ctx, argv[1],
                                      GLO_FBO) : -1;
        if (target == 0x8D40) { /* FRAMEBUFFER */
            c->bound_draw_fbo = idx;
            c->bound_read_fbo = idx;
        } else if (target == 0x8CA9) /* DRAW_FRAMEBUFFER */
            c->bound_draw_fbo = idx;
        else if (target == 0x8CA8) /* READ_FRAMEBUFFER */
            c->bound_read_fbo = idx;
        else
            c->error = 0x0500;
        return JS_UNDEFINED;
    }
    case GLM_framebufferTexture2D:
    case GLM_framebufferTextureLayer: {
        int attach = gl_arg_int(ctx, argc, argv, 1, 0);
        int tex, level, layer = 0;
        struct gl_fbo *f;
        if (magic == GLM_framebufferTexture2D) {
            tex = argc > 3 ? gl_js_unwrap(ctx, argv[3],
                                          GLO_TEXTURE) : -1;
            level = gl_arg_int(ctx, argc, argv, 4, 0);
        } else {
            tex = argc > 2 ? gl_js_unwrap(ctx, argv[2],
                                          GLO_TEXTURE) : -1;
            level = gl_arg_int(ctx, argc, argv, 3, 0);
            layer = gl_arg_int(ctx, argc, argv, 4, 0);
        }
        if (c->bound_draw_fbo < 0)
            return JS_UNDEFINED;
        f = &c->fbos[c->bound_draw_fbo];
        if (attach >= 0x8CE0 && attach <= 0x8CE3) {
            f->color[attach - 0x8CE0].kind = tex >= 0 ? 1 : 0;
            f->color[attach - 0x8CE0].idx = tex;
            f->color[attach - 0x8CE0].level = level;
            f->color[attach - 0x8CE0].layer = layer;
        } else if (attach == 0x8D00) {
            f->depth.kind = tex >= 0 ? 1 : 0;
            f->depth.idx = tex;
            f->depth.level = level;
            f->depth.layer = layer;
        } else if (attach == 0x8D20) {
            f->stencil.kind = tex >= 0 ? 1 : 0;
            f->stencil.idx = tex;
            f->stencil.level = level;
            f->stencil.layer = layer;
        } else if (attach == 0x821A) {
            f->depth.kind = f->stencil.kind =
                tex >= 0 ? 1 : 0;
            f->depth.idx = f->stencil.idx = tex;
            f->depth.level = f->stencil.level = level;
            f->depth.layer = f->stencil.layer = layer;
        }
        return JS_UNDEFINED;
    }
    case GLM_framebufferRenderbuffer: {
        int attach = gl_arg_int(ctx, argc, argv, 1, 0);
        int rb = argc > 3 ? gl_js_unwrap(ctx, argv[3],
                                         GLO_RB) : -1;
        struct gl_fbo *f;
        if (c->bound_draw_fbo < 0)
            return JS_UNDEFINED;
        f = &c->fbos[c->bound_draw_fbo];
        if (attach >= 0x8CE0 && attach <= 0x8CE3) {
            f->color[attach - 0x8CE0].kind = rb >= 0 ? 2 : 0;
            f->color[attach - 0x8CE0].idx = rb;
            f->color[attach - 0x8CE0].level = 0;
            f->color[attach - 0x8CE0].layer = 0;
        } else if (attach == 0x8D00) {
            f->depth.kind = rb >= 0 ? 2 : 0;
            f->depth.idx = rb;
        } else if (attach == 0x8D20) {
            f->stencil.kind = rb >= 0 ? 2 : 0;
            f->stencil.idx = rb;
        } else if (attach == 0x821A) {
            f->depth.kind = f->stencil.kind = rb >= 0 ? 2 : 0;
            f->depth.idx = f->stencil.idx = rb;
        }
        return JS_UNDEFINED;
    }
    case GLM_checkFramebufferStatus: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0x8D40);
        int fidx = target == 0x8CA8 ? c->bound_read_fbo
                                    : c->bound_draw_fbo;
        struct gl_target tgt;
        struct gl_fbo *f;
        int any = 0, i2;
        if (fidx < 0)
            return JS_NewInt32(ctx, 0x8CD5);
        f = &c->fbos[fidx];
        for (i2 = 0; i2 < 4; i2++)
            if (f->color[i2].kind)
                any = 1;
        if (f->depth.kind || f->stencil.kind)
            any = 1;
        if (!any)
            return JS_NewInt32(ctx, 0x8CD7);
        if (!gl_get_target_fbo(c, fidx, &tgt))
            return JS_NewInt32(ctx, 0x8CD6);
        return JS_NewInt32(ctx, 0x8CD5);
    }
    case GLM_deleteFramebuffer:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_FBO) : -1;
        if (idx >= 0 && idx < GL_MAXOBJ) {
            memset(&c->fbos[idx], 0, sizeof(struct gl_fbo));
            if (c->bound_draw_fbo == idx)
                c->bound_draw_fbo = -1;
            if (c->bound_read_fbo == idx)
                c->bound_read_fbo = -1;
        }
        return JS_UNDEFINED;
    case GLM_isFramebuffer:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_FBO) : -1;
        return JS_NewBool(ctx, idx >= 0 && idx < GL_MAXOBJ &&
                                   c->fbos[idx].used);
    case GLM_getFramebufferAttachmentParameter: {
        int attach = gl_arg_int(ctx, argc, argv, 1, 0);
        int pname = gl_arg_int(ctx, argc, argv, 2, 0);
        struct gl_fbo *f;
        struct gl_attach *at = 0;
        if (c->bound_draw_fbo < 0)
            return JS_NULL;
        f = &c->fbos[c->bound_draw_fbo];
        if (attach >= 0x8CE0 && attach <= 0x8CE3)
            at = &f->color[attach - 0x8CE0];
        else if (attach == 0x8D00)
            at = &f->depth;
        else if (attach == 0x8D20)
            at = &f->stencil;
        if (!at)
            return JS_NULL;
        switch (pname) {
        case 0x8CD0: /* OBJECT_TYPE */
            return JS_NewInt32(ctx, at->kind == 1 ? 0x1702
                                    : at->kind == 2 ? 0x8D41
                                                    : 0);
        case 0x8CD1: /* OBJECT_NAME */
            if (at->kind == 1)
                return gl_js_wrap(ctx, GLO_TEXTURE, at->idx);
            if (at->kind == 2)
                return gl_js_wrap(ctx, GLO_RB, at->idx);
            return JS_NULL;
        case 0x8CD2: /* TEXTURE_LEVEL */
            return JS_NewInt32(ctx, at->level);
        case 0x8CD4: /* TEXTURE_LAYER */
            return JS_NewInt32(ctx, at->layer);
        case 0x8211: /* COLOR_ENCODING */
            return JS_NewInt32(ctx, 0x2601);
        case 0x8212: /* COMPONENT_TYPE */
            return JS_NewInt32(ctx, 0x1401);
        default:
            return JS_NULL;
        }
    }
    case GLM_createRenderbuffer:
        idx = gl_alloc_obj((int *)c->rbs,
                           (int)sizeof(struct gl_rb));
        if (idx < 0)
            return JS_NULL;
        memset(&c->rbs[idx], 0, sizeof(struct gl_rb));
        c->rbs[idx].used = 1;
        return gl_js_wrap(ctx, GLO_RB, idx);
    case GLM_bindRenderbuffer:
        idx = argc > 1 ? gl_js_unwrap(ctx, argv[1],
                                      GLO_RB) : -1;
        c->bound_rb = idx;
        return JS_UNDEFINED;
    case GLM_renderbufferStorage:
    case GLM_renderbufferStorageMultisample: {
        int samples = 0, fmt, w, h;
        if (magic == GLM_renderbufferStorageMultisample) {
            samples = gl_arg_int(ctx, argc, argv, 1, 0);
            fmt = gl_arg_int(ctx, argc, argv, 2, 0x8058);
            w = gl_arg_int(ctx, argc, argv, 3, 0);
            h = gl_arg_int(ctx, argc, argv, 4, 0);
            if (samples > 4)
                samples = 4;
            if (samples < 0)
                samples = 0;
        } else {
            fmt = gl_arg_int(ctx, argc, argv, 1, 0x8058);
            w = gl_arg_int(ctx, argc, argv, 2, 0);
            h = gl_arg_int(ctx, argc, argv, 3, 0);
        }
        if (c->bound_rb >= 0 && w > 0 && h > 0 &&
            w <= 1024 && h <= 1024)
            gl_rb_storage(c, &c->rbs[c->bound_rb], samples,
                          fmt, w, h);
        else
            c->error = 0x0501;
        return JS_UNDEFINED;
    }
    case GLM_getRenderbufferParameter: {
        int pname = gl_arg_int(ctx, argc, argv, 1, 0);
        struct gl_rb *rb;
        if (c->bound_rb < 0)
            return JS_NULL;
        rb = &c->rbs[c->bound_rb];
        switch (pname) {
        case 0x8D42: return JS_NewInt32(ctx, rb->w);
        case 0x8D43: return JS_NewInt32(ctx, rb->h);
        case 0x8D44:
            return JS_NewInt32(ctx, rb->internalformat);
        case 0x8CAB: return JS_NewInt32(ctx, rb->samples);
        case 0x8D50: case 0x8D51: case 0x8D52:
            return JS_NewInt32(ctx, 8);
        case 0x8D53:
            return JS_NewInt32(ctx,
                               rb->color || rb->idata ? 8 : 0);
        case 0x8D54:
            return JS_NewInt32(ctx, rb->depth ? 24 : 0);
        case 0x8D55:
            return JS_NewInt32(ctx, rb->stencil ? 8 : 0);
        default: return JS_NULL;
        }
    }
    case GLM_deleteRenderbuffer:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_RB) : -1;
        if (idx >= 0 && idx < GL_MAXOBJ) {
            free(c->rbs[idx].color);
            free(c->rbs[idx].idata);
            free(c->rbs[idx].depth);
            free(c->rbs[idx].stencil);
            memset(&c->rbs[idx], 0, sizeof(struct gl_rb));
            if (c->bound_rb == idx)
                c->bound_rb = -1;
        }
        return JS_UNDEFINED;
    case GLM_isRenderbuffer:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_RB) : -1;
        return JS_NewBool(ctx, idx >= 0 && idx < GL_MAXOBJ &&
                                   c->rbs[idx].used);
    /* ---- draw ---- */
    case GLM_drawArrays:
    case GLM_drawArraysInstanced: {
        int mode = gl_arg_int(ctx, argc, argv, 0, 0);
        int first = gl_arg_int(ctx, argc, argv, 1, 0);
        int count = gl_arg_int(ctx, argc, argv, 2, 0);
        int inst = magic == GLM_drawArraysInstanced
                       ? gl_arg_int(ctx, argc, argv, 3, 1)
                       : 1;
        struct gl_target tgt;
        gl_sync_size(c);
        gl_draw_instanced(c, mode, first, count, 0, inst);
        if (gl_get_target(c, &tgt) && !tgt.is_fbo)
            gl_present(c);
        return JS_UNDEFINED;
    }
    case GLM_drawElements:
    case GLM_drawElementsInstanced:
    case GLM_drawRangeElements: {
        int mode = gl_arg_int(ctx, argc, argv, 0, 0);
        int count, type, off, inst = 1;
        int *indices;
        struct gl_buffer *buf;
        struct gl_target tgt;
        if (magic == GLM_drawRangeElements) {
            count = gl_arg_int(ctx, argc, argv, 3, 0);
            type = gl_arg_int(ctx, argc, argv, 4, 0x1403);
            off = gl_arg_int(ctx, argc, argv, 5, 0);
        } else {
            count = gl_arg_int(ctx, argc, argv, 1, 0);
            type = gl_arg_int(ctx, argc, argv, 2, 0x1403);
            off = gl_arg_int(ctx, argc, argv, 3, 0);
            if (magic == GLM_drawElementsInstanced)
                inst = gl_arg_int(ctx, argc, argv, 4, 1);
        }
        if (c->bound_element_buffer < 0 || count <= 0) {
            c->error = 0x0502;
            return JS_UNDEFINED;
        }
        if (count > 100000)
            count = 100000;
        buf = &c->buffers[c->bound_element_buffer];
        indices = (int *)malloc(sizeof(int) * count);
        if (!indices)
            return JS_UNDEFINED;
        for (i = 0; i < count; i++) {
            int o = off + i * (type == 0x1405 ? 4
                               : type == 0x1403 ? 2 : 1);
            int v = 0;
            if (buf->data && o >= 0 && o < buf->size) {
                if (type == 0x1405 && o + 4 <= buf->size)
                    memcpy(&v, buf->data + o, 4);
                else if (type == 0x1403 && o + 2 <= buf->size) {
                    unsigned short s;
                    memcpy(&s, buf->data + o, 2);
                    v = s;
                } else
                    v = buf->data[o];
            }
            indices[i] = v;
        }
        gl_draw_instanced(c, mode, 0, count, indices, inst);
        free(indices);
        if (gl_get_target(c, &tgt) && !tgt.is_fbo)
            gl_present(c);
        return JS_UNDEFINED;
    }
    case GLM_readPixels: {
        int x = gl_arg_int(ctx, argc, argv, 0, 0);
        int y = gl_arg_int(ctx, argc, argv, 1, 0);
        int w = gl_arg_int(ctx, argc, argv, 2, 0);
        int h = gl_arg_int(ctx, argc, argv, 3, 0);
        int format = gl_arg_int(ctx, argc, argv, 4, 0x1908);
        int type = gl_arg_int(ctx, argc, argv, 5, 0x1401);
        struct gl_target tgt;
        unsigned char *dst = 0;
        const unsigned char *bytes;
        JSValue freeme = JS_UNDEFINED;
        int len = -1, row, col, att;
        int bpp = format == 0x1908 || format == 0x8D99
                      ? 4 * gl_tex_type_size(type)
                      : gl_tex_type_size(type);
        if (argc < 7 || !gl_get_read_target(c, &tgt))
            return JS_UNDEFINED;
        if (tgt.is_fbo && tgt.msaa) {
            c->error = 0x0502; /* must blit-resolve first */
            return JS_UNDEFINED;
        }
        att = tgt.read_buffer;
        if (JS_IsNumber(argv[6])) {
            int off = gl_arg_int(ctx, argc, argv, 6, 0);
            int bidx = c->bound_pixel_pack;
            if (bidx < 0 || !c->buffers[bidx].data ||
                off < 0 ||
                off + w * h * bpp > c->buffers[bidx].size) {
                c->error = 0x0502;
                return JS_UNDEFINED;
            }
            dst = c->buffers[bidx].data + off;
            len = w * h * bpp;
        } else {
            int dstoff = argc > 7
                             ? gl_arg_int(ctx, argc, argv, 7, 0)
                             : 0;
            len = gl_arg_bytes(ctx, argv[6], &bytes, &freeme);
            if (len < 0)
                return JS_UNDEFINED;
            /* element offset -> byte offset via bpe */
            if (dstoff > 0) {
                JSValue bpev = JS_GetPropertyStr(
                    ctx, argv[6], "BYTES_PER_ELEMENT");
                int bpe = 1;
                if (!JS_IsException(bpev))
                    JS_ToInt32(ctx, &bpe, bpev);
                JS_FreeValue(ctx, bpev);
                dstoff *= bpe;
            }
            if (dstoff + w * h * bpp > len) {
                c->error = 0x0501;
                if (!JS_IsUndefined(freeme))
                    JS_FreeValue(ctx, freeme);
                return JS_UNDEFINED;
            }
            dst = (unsigned char *)bytes + dstoff;
        }
        for (row = 0; row < h; row++)
            for (col = 0; col < w; col++) {
                int sx = x + col, sy = y + row;
                unsigned char *dp =
                    dst + ((size_t)row * w + col) * bpp;
                int ch;
                if (format == 0x1902) { /* DEPTH_COMPONENT */
                    float v = 0;
                    if (tgt.depth && sx >= 0 && sy >= 0 &&
                        sx < tgt.w && sy < tgt.h)
                        v = tgt.depth[(size_t)sy * tgt.scale *
                                          tgt.w * tgt.scale +
                                      sx * tgt.scale];
                    if (type == 0x1406)
                        memcpy(dp, &v, 4);
                    else if (type == 0x1403) {
                        unsigned short u =
                            (unsigned short)(v * 65535);
                        memcpy(dp, &u, 2);
                    } else
                        dp[0] = (unsigned char)(v * 255);
                    continue;
                }
                if (att < 0 || att > 3 || sx < 0 || sy < 0 ||
                    sx >= tgt.w || sy >= tgt.h) {
                    memset(dp, 0, bpp);
                    continue;
                }
                if (format == 0x8D99) { /* RGBA_INTEGER */
                    int32_t vals[4] = { 0, 0, 0, 1 };
                    if (tgt.att[att].idata) {
                        const int32_t *sp =
                            tgt.att[att].idata +
                            ((size_t)sy * tgt.scale *
                                 tgt.w * tgt.scale +
                             sx * tgt.scale) * 4;
                        for (ch = 0; ch < 4; ch++)
                            vals[ch] = sp[ch];
                    } else if (tgt.att[att].color) {
                        const unsigned char *sp =
                            tgt.att[att].color +
                            ((size_t)sy * tgt.scale *
                                 tgt.w * tgt.scale +
                             sx * tgt.scale) * 4;
                        for (ch = 0; ch < 4; ch++)
                            vals[ch] = sp[ch];
                    }
                    for (ch = 0; ch < 4; ch++) {
                        if (type == 0x1401)
                            dp[ch] = (unsigned char)vals[ch];
                        else
                            memcpy(dp + ch * 4, &vals[ch], 4);
                    }
                    continue;
                }
                /* RGBA / UNSIGNED_BYTE (+FLOAT) */
                {
                    float fv[4] = { 0, 0, 0, 1 };
                    if (tgt.att[att].idata) {
                        const int32_t *sp =
                            tgt.att[att].idata +
                            ((size_t)sy * tgt.scale *
                                 tgt.w * tgt.scale +
                             sx * tgt.scale) * 4;
                        for (ch = 0; ch < 4; ch++)
                            fv[ch] = sp[ch] / 255.0f;
                    } else if (tgt.att[att].color) {
                        int dx, dy, n = tgt.scale;
                        for (dy = 0; dy < n; dy++)
                            for (dx = 0; dx < n; dx++) {
                                const unsigned char *sp =
                                    tgt.att[att].color +
                                    ((size_t)(sy * n + dy) *
                                         tgt.w * n +
                                     sx * n + dx) * 4;
                                for (ch = 0; ch < 4; ch++)
                                    fv[ch] +=
                                        sp[ch] / 255.0f /
                                        (n * n);
                            }
                    }
                    if (!tgt.is_fbo && !c->attr_alpha)
                        fv[3] = 1;
                    for (ch = 0; ch < 4; ch++) {
                        if (type == 0x1406)
                            memcpy(dp + ch * 4, &fv[ch], 4);
                        else {
                            float v = fv[ch];
                            if (v < 0) v = 0;
                            if (v > 1) v = 1;
                            dp[ch] = (unsigned char)(
                                v * 255 + 0.5f);
                        }
                    }
                }
            }
        if (!JS_IsUndefined(freeme))
            JS_FreeValue(ctx, freeme);
        return JS_UNDEFINED;
    }
    case GLM_getParameter:
        return gl_get_parameter(ctx, c,
                                gl_arg_int(ctx, argc, argv,
                                           0, 0));
    default:
        break;
    }
    return gl_js_method4(ctx, c, argc, argv, magic);
}

/* ---- getParameter + WebGL2-specific methods ---- */
static JSValue gl_typed(JSContext *ctx, const char *ctor_name,
                        const void *data, int bytes)
{
    JSValue buf, ctor, arr, glob;
    buf = JS_NewArrayBufferCopy(ctx, (const uint8_t *)data,
                                (size_t)bytes);
    if (JS_IsException(buf))
        return buf;
    glob = JS_GetGlobalObject(ctx);
    ctor = JS_GetPropertyStr(ctx, glob, ctor_name);
    arr = JS_CallConstructor(ctx, ctor, 1, &buf);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, glob);
    JS_FreeValue(ctx, buf);
    return arr;
}
static JSValue gl_i32arr(JSContext *ctx, const int *v, int n)
{
    return gl_typed(ctx, "Int32Array", v, n * 4);
}
static JSValue gl_f32arr(JSContext *ctx, const float *v, int n)
{
    return gl_typed(ctx, "Float32Array", v, n * 4);
}
static JSValue gl_wrap_or_null(JSContext *ctx, int kind,
                               int idx)
{
    if (idx < 0)
        return JS_NULL;
    return gl_js_wrap(ctx, kind, idx);
}
static JSValue gl_get_parameter(JSContext *ctx,
                                struct gl_ctx *c, int pname)
{
    struct gl_target tgt;
    int i;
    switch (pname) {
    case 0x1F02: /* VERSION */
        return JS_NewString(
            ctx, c->is2 ? "WebGL 2.0 (OpenGL ES 3.0 "
                          "AlexPhoneOS SoftwareGL)"
                        : "WebGL 1.0 (OpenGL ES 2.0 "
                          "AlexPhoneOS SoftwareGL)");
    case 0x8B8C: /* SHADING_LANGUAGE_VERSION */
        return JS_NewString(
            ctx, c->is2 ? "WebGL GLSL ES 3.00 (OpenGL ES "
                          "GLSL ES 3.0 AlexPhoneOS)"
                        : "WebGL GLSL ES 1.00 (OpenGL ES "
                          "GLSL ES 1.0 AlexPhoneOS)");
    case 0x1F00: case 0x9245: /* VENDOR / UNMASKED */
        return JS_NewString(ctx, c->vendor);
    case 0x1F01: case 0x9246: /* RENDERER / UNMASKED */
        return JS_NewString(ctx,
                            "AlexPhoneOS SoftwareGL");
    case 0x0D33: return JS_NewInt32(ctx, 1024);
    case 0x851C: return JS_NewInt32(ctx, 1024);
    case 0x8073: return JS_NewInt32(ctx, 256);
    case 0x84E8: return JS_NewInt32(ctx, 1024);
    case 0x8869: return JS_NewInt32(ctx, 8);
    case 0x8DFB: case 0x8DFD: return JS_NewInt32(ctx, 64);
    case 0x8DFC: return JS_NewInt32(ctx, 8);
    case 0x8B4C: case 0x8872: case 0x8B4D:
        return JS_NewInt32(ctx, 8);
    case 0x8824: case 0x8CDF: return JS_NewInt32(ctx, 4);
    case 0x8D57: return JS_NewInt32(ctx, 4);
    case 0x8A2F: return JS_NewInt32(ctx, 8);
    case 0x8A30: return JS_NewInt32(ctx, 65536);
    case 0x8A34: return JS_NewInt32(ctx, 16);
    case 0x8A2B: case 0x8A2D: case 0x8A2E:
        return JS_NewInt32(ctx, 8);
    case 0x8C8B: return JS_NewInt32(ctx, 4);
    case 0x8C8A: return JS_NewInt32(ctx, 64);
    case 0x8D6B:
        return JS_NewFloat64(ctx, 4294967295.0);
    case 0x80E8: case 0x80E9: return JS_NewInt32(ctx, 100000);
    case 0x84FD: return JS_NewFloat64(ctx, 15);
    case 0x9122: case 0x9125: return JS_NewInt32(ctx, 32);
    case 0x8B49: case 0x8B4A: return JS_NewInt32(ctx, 256);
    case 0x8904: return JS_NewInt32(ctx, -8);
    case 0x8905: return JS_NewInt32(ctx, 7);
    case 0x88FF: return JS_NewInt32(ctx, 0);
    case 0x0D3A: {
        int v[2] = { 1024, 1024 };
        return gl_i32arr(ctx, v, 2);
    }
    case 0x846D: {
        float v[2] = { 1, 256 };
        return gl_f32arr(ctx, v, 2);
    }
    case 0x846E: {
        float v[2] = { 1, 1 };
        return gl_f32arr(ctx, v, 2);
    }
    case 0x0BA2: return gl_i32arr(ctx, c->viewport, 4);
    case 0x0C10: return gl_i32arr(ctx, c->scissor, 4);
    case 0x0C22: return gl_f32arr(ctx, c->clear_color, 4);
    case 0x8005: return gl_f32arr(ctx, c->blend_color, 4);
    case 0x0B73:
        return JS_NewFloat64(ctx, c->clear_depth);
    case 0x0B91: return JS_NewInt32(ctx, c->clear_stencil);
    case 0x0B70: {
        float v[2] = { 0, 1 };
        return gl_f32arr(ctx, v, 2);
    }
    case 0x0C23: {
        JSValue arr = JS_NewArray(ctx);
        for (i = 0; i < 4; i++)
            JS_SetPropertyUint32(
                ctx, arr, i,
                JS_NewBool(ctx, c->color_mask[0][i]));
        return arr;
    }
    case 0x0B72: return JS_NewBool(ctx, c->depth_mask);
    case 0x0B74: return JS_NewInt32(ctx, c->depth_func);
    case 0x0B71: return JS_NewBool(ctx, c->depth_test);
    case 0x0BE2: return JS_NewBool(ctx, c->blend);
    case 0x0B44: return JS_NewBool(ctx, c->cull);
    case 0x0C11: return JS_NewBool(ctx, c->scissor_test);
    case 0x0B90: return JS_NewBool(ctx, c->stencil_test);
    case 0x0BD0: return JS_NewBool(ctx, c->dither);
    case 0x8037:
        return JS_NewBool(ctx, c->polygon_offset_fill);
    case 0x809E:
        return JS_NewBool(ctx,
                          c->sample_alpha_to_coverage);
    case 0x80A0: return JS_NewBool(ctx, c->sample_coverage);
    case 0x8C89:
        return JS_NewBool(ctx, c->rasterizer_discard);
    case 0x80C9: return JS_NewInt32(ctx, c->blend_src[0]);
    case 0x80C8: return JS_NewInt32(ctx, c->blend_dst[0]);
    case 0x80CB: return JS_NewInt32(ctx, c->blend_src_a[0]);
    case 0x80CA: return JS_NewInt32(ctx, c->blend_dst_a[0]);
    case 0x8009: return JS_NewInt32(ctx, c->blend_eq[0]);
    case 0x883D: return JS_NewInt32(ctx, c->blend_eq_a[0]);
    case 0x0B45: return JS_NewInt32(ctx, c->cull_mode);
    case 0x0B46: return JS_NewInt32(ctx, c->front_face);
    case 0x0B21: return JS_NewFloat64(ctx, c->line_width);
    case 0x8038:
        return JS_NewFloat64(ctx,
                             c->polygon_offset_factor);
    case 0x2A00:
        return JS_NewFloat64(ctx,
                             c->polygon_offset_units);
    case 0x0B92:
        return JS_NewInt32(ctx, c->stencil_func[0]);
    case 0x0B97: return JS_NewInt32(ctx, c->stencil_ref[0]);
    case 0x0B93:
        return JS_NewInt32(ctx, c->stencil_value_mask[0]);
    case 0x0B98:
        return JS_NewInt32(ctx, c->stencil_write_mask[0]);
    case 0x0B94:
        return JS_NewInt32(ctx, c->stencil_fail[0]);
    case 0x0B95:
        return JS_NewInt32(ctx, c->stencil_zfail[0]);
    case 0x0B96:
        return JS_NewInt32(ctx, c->stencil_zpass[0]);
    case 0x8800:
        return JS_NewInt32(ctx, c->stencil_func[1]);
    case 0x8801:
        return JS_NewInt32(ctx, c->stencil_fail[1]);
    case 0x8802:
        return JS_NewInt32(ctx, c->stencil_zfail[1]);
    case 0x8803:
        return JS_NewInt32(ctx, c->stencil_zpass[1]);
    case 0x8CA3: return JS_NewInt32(ctx, c->stencil_ref[1]);
    case 0x8CA4:
        return JS_NewInt32(ctx, c->stencil_value_mask[1]);
    case 0x8CA5:
        return JS_NewInt32(ctx, c->stencil_write_mask[1]);
    case 0x84E0:
        return JS_NewInt32(ctx, 0x84C0 + c->active_unit);
    case 0x8069:
        return gl_wrap_or_null(
            ctx, GLO_TEXTURE, c->bound_tex[c->active_unit]);
    case 0x806A:
        return gl_wrap_or_null(
            ctx, GLO_TEXTURE,
            c->bound_tex3d[c->active_unit]);
    case 0x8919:
        return gl_wrap_or_null(
            ctx, GLO_SAMPLER,
            c->bound_sampler[c->active_unit]);
    case 0x8894:
        return gl_wrap_or_null(ctx, GLO_BUFFER,
                               c->bound_array_buffer);
    case 0x8895:
        return gl_wrap_or_null(ctx, GLO_BUFFER,
                               c->bound_element_buffer);
    case 0x8A28:
        return gl_wrap_or_null(ctx, GLO_BUFFER,
                               c->bound_uniform_buffer);
    case 0x8C8F:
        return gl_wrap_or_null(ctx, GLO_BUFFER,
                               c->bound_tf_buffer);
    case 0x8F36:
        return gl_wrap_or_null(ctx, GLO_BUFFER,
                               c->bound_copy_read);
    case 0x8F37:
        return gl_wrap_or_null(ctx, GLO_BUFFER,
                               c->bound_copy_write);
    case 0x88ED:
        return gl_wrap_or_null(ctx, GLO_BUFFER,
                               c->bound_pixel_pack);
    case 0x88EF:
        return gl_wrap_or_null(ctx, GLO_BUFFER,
                               c->bound_pixel_unpack);
    case 0x8CA6:
        return gl_wrap_or_null(ctx, GLO_FBO,
                               c->bound_draw_fbo);
    case 0x8CAA:
        return gl_wrap_or_null(ctx, GLO_FBO,
                               c->bound_read_fbo);
    case 0x8CA7:
        return gl_wrap_or_null(ctx, GLO_RB, c->bound_rb);
    case 0x8B8D:
        return gl_wrap_or_null(ctx, GLO_PROGRAM,
                               c->cur_program);
    case 0x85B5:
        return gl_wrap_or_null(ctx, GLO_VAO, c->bound_vao);
    case 0x8E25:
        return gl_wrap_or_null(ctx, GLO_TF, c->bound_tf);
    case 0x8E24: return JS_NewBool(ctx, c->tf_active);
    case 0x8E23: return JS_NewBool(ctx, c->tf_paused);
    case 0x9240: return JS_NewBool(ctx, c->unpack_flip_y);
    case 0x9241:
        return JS_NewBool(ctx, c->unpack_premultiply);
    case 0x9243: return JS_NewInt32(ctx, 0x9244);
    case 0x0D05: return JS_NewInt32(ctx, c->pack_alignment);
    case 0x0CF5:
        return JS_NewInt32(ctx, c->unpack_alignment);
    case 0x0CF2:
        return JS_NewInt32(ctx, c->unpack_row_length);
    case 0x0CF3:
        return JS_NewInt32(ctx, c->unpack_skip_rows);
    case 0x0CF4:
        return JS_NewInt32(ctx, c->unpack_skip_pixels);
    case 0x806E:
        return JS_NewInt32(ctx, c->unpack_image_height);
    case 0x806D:
        return JS_NewInt32(ctx, c->unpack_skip_images);
    case 0x0D02:
        return JS_NewInt32(ctx, c->pack_row_length);
    case 0x0D03: case 0x0D04: return JS_NewInt32(ctx, 0);
    case 0x0D52: case 0x0D53: case 0x0D54:
        return JS_NewInt32(ctx, 8);
    case 0x0D55:
        return JS_NewInt32(ctx, c->attr_alpha ? 8 : 0);
    case 0x0D56:
        return JS_NewInt32(ctx, c->attr_depth ? 24 : 0);
    case 0x0D57:
        return JS_NewInt32(ctx, c->attr_stencil ? 8 : 0);
    case 0x0D50: return JS_NewInt32(ctx, 4);
    case 0x86A3: {
        uint32_t none = 0;
        return gl_typed(ctx, "Uint32Array", &none, 0);
    }
    case 0x8192: case 0x8B8B:
        return JS_NewInt32(ctx, 0x1100);
    case 0x80A8: /* SAMPLE_BUFFERS */
        if (gl_get_target(c, &tgt) && tgt.msaa)
            return JS_NewInt32(ctx, 1);
        return JS_NewInt32(ctx, 0);
    case 0x80A9: /* SAMPLES */
        if (gl_get_target(c, &tgt) && tgt.msaa)
            return JS_NewInt32(ctx, 4);
        return JS_NewInt32(ctx, 0);
    case 0x8B9B: /* IMPLEMENTATION_COLOR_READ_FORMAT */
        if (gl_get_read_target(c, &tgt) &&
            tgt.read_buffer >= 0 && tgt.read_buffer <= 3 &&
            tgt.att[tgt.read_buffer].idata)
            return JS_NewInt32(ctx, 0x8D99);
        return JS_NewInt32(ctx, 0x1908);
    case 0x8B9A: /* IMPLEMENTATION_COLOR_READ_TYPE */
        if (gl_get_read_target(c, &tgt) &&
            tgt.read_buffer >= 0 && tgt.read_buffer <= 3 &&
            tgt.att[tgt.read_buffer].idata)
            return JS_NewInt32(ctx, 0x1404);
        return JS_NewInt32(ctx, 0x1401);
    case 0x8825: case 0x8826: case 0x8827: case 0x8828: {
        int slot = pname - 0x8825;
        if (gl_get_target(c, &tgt) &&
            tgt.draw_buffers[slot] >= 0)
            return JS_NewInt32(
                ctx, 0x8CE0 + tgt.draw_buffers[slot]);
        return JS_NewInt32(ctx, 0);
    }
    case 0x0C02: /* READ_BUFFER */
        if (gl_get_read_target(c, &tgt) &&
            tgt.read_buffer >= 0)
            return JS_NewInt32(ctx,
                               0x8CE0 + tgt.read_buffer);
        return JS_NewInt32(ctx, 0);
    default:
        c->error = 0x0500;
        return JS_NULL;
    }
}

static JSValue gl_js_method4(JSContext *ctx,
                             struct gl_ctx *c, int argc,
                             JSValueConst *argv, int magic)
{
    int i, idx;
    switch (magic) {
    /* ---- VAO ---- */
    case GLM_createVertexArray:
        idx = gl_alloc_obj((int *)c->vaos,
                           (int)sizeof(struct gl_vao));
        if (idx < 0)
            return JS_NULL;
        memset(&c->vaos[idx], 0, sizeof(struct gl_vao));
        c->vaos[idx].used = 1;
        gl_attrib_state_init(c->vaos[idx].attribs);
        c->vaos[idx].element_buffer = -1;
        return gl_js_wrap(ctx, GLO_VAO, idx);
    case GLM_bindVertexArray:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_VAO) : -1;
        c->bound_vao = idx;
        if (idx >= 0 && idx < GL_MAXOBJ &&
            c->vaos[idx].used) {
            c->cur_attribs = c->vaos[idx].attribs;
            c->bound_element_buffer =
                c->vaos[idx].element_buffer;
        } else {
            c->bound_vao = -1;
            c->cur_attribs = c->attribs;
            c->bound_element_buffer =
                c->default_element_buffer;
        }
        return JS_UNDEFINED;
    case GLM_deleteVertexArray:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_VAO) : -1;
        if (idx >= 0 && idx < GL_MAXOBJ) {
            memset(&c->vaos[idx], 0, sizeof(struct gl_vao));
            if (c->bound_vao == idx) {
                c->bound_vao = -1;
                c->cur_attribs = c->attribs;
                c->bound_element_buffer =
                    c->default_element_buffer;
            }
        }
        return JS_UNDEFINED;
    case GLM_isVertexArray:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_VAO) : -1;
        return JS_NewBool(ctx, idx >= 0 && idx < GL_MAXOBJ &&
                                   c->vaos[idx].used);
    /* ---- indexed buffer bindings ---- */
    case GLM_bindBufferBase:
    case GLM_bindBufferRange: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        int index = gl_arg_int(ctx, argc, argv, 1, 0);
        int buf = argc > 2 ? gl_js_unwrap(ctx, argv[2],
                                          GLO_BUFFER) : -1;
        int off = magic == GLM_bindBufferRange
                      ? gl_arg_int(ctx, argc, argv, 3, 0) : 0;
        int size = magic == GLM_bindBufferRange
                       ? gl_arg_int(ctx, argc, argv, 4, 0)
                       : 0;
        if (target == 0x8A11) { /* UNIFORM_BUFFER */
            if (index < 0 || index >= 8) {
                c->error = 0x0501;
                return JS_UNDEFINED;
            }
            c->uniform_bindings[index].buffer = buf;
            c->uniform_bindings[index].offset = off;
            c->uniform_bindings[index].size = size;
            c->bound_uniform_buffer = buf;
        } else if (target == 0x8C8E) { /* TF buffer */
            if (index < 0 || index >= 4) {
                c->error = 0x0501;
                return JS_UNDEFINED;
            }
            if (c->bound_tf >= 0) {
                c->tfobjs[c->bound_tf]
                    .bindings[index].buffer = buf;
                c->tfobjs[c->bound_tf]
                    .bindings[index].offset = off;
                c->tfobjs[c->bound_tf]
                    .bindings[index].size = size;
            } else {
                c->tf_bindings[index].buffer = buf;
                c->tf_bindings[index].offset = off;
                c->tf_bindings[index].size = size;
            }
            c->bound_tf_buffer = buf;
        } else
            c->error = 0x0500;
        return JS_UNDEFINED;
    }
    case GLM_getBufferSubData: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        int off = gl_arg_int(ctx, argc, argv, 1, 0);
        const unsigned char *bytes;
        JSValue freeme = JS_UNDEFINED;
        int len, bidx = gl_bound_buffer(c, target);
        int dstoff = 0, length = 0;
        if (argc < 3 || bidx < 0)
            return JS_UNDEFINED;
        len = gl_arg_bytes(ctx, argv[2], &bytes, &freeme);
        if (len < 0)
            return JS_UNDEFINED;
        if (argc > 3) {
            JSValue bpev = JS_GetPropertyStr(
                ctx, argv[2], "BYTES_PER_ELEMENT");
            int bpe = 1;
            if (!JS_IsException(bpev))
                JS_ToInt32(ctx, &bpe, bpev);
            JS_FreeValue(ctx, bpev);
            dstoff = gl_arg_int(ctx, argc, argv, 3, 0) * bpe;
            if (argc > 4)
                length = gl_arg_int(ctx, argc, argv, 4, 0) *
                         bpe;
        }
        if (length <= 0)
            length = len - dstoff;
        if (c->buffers[bidx].data && off >= 0 &&
            dstoff >= 0 && dstoff + length <= len &&
            off + length <= c->buffers[bidx].size)
            memcpy((unsigned char *)bytes + dstoff,
                   c->buffers[bidx].data + off, length);
        else
            c->error = 0x0501;
        if (!JS_IsUndefined(freeme))
            JS_FreeValue(ctx, freeme);
        return JS_UNDEFINED;
    }
    case GLM_copyBufferSubData: {
        int rt = gl_arg_int(ctx, argc, argv, 0, 0);
        int wt = gl_arg_int(ctx, argc, argv, 1, 0);
        int roff = gl_arg_int(ctx, argc, argv, 2, 0);
        int woff = gl_arg_int(ctx, argc, argv, 3, 0);
        int size = gl_arg_int(ctx, argc, argv, 4, 0);
        int rb = gl_bound_buffer(c, rt);
        int wb = gl_bound_buffer(c, wt);
        if (rb < 0 || wb < 0 || !c->buffers[rb].data ||
            !c->buffers[wb].data || roff < 0 || woff < 0 ||
            size < 0 || roff + size > c->buffers[rb].size ||
            woff + size > c->buffers[wb].size) {
            c->error = 0x0501;
            return JS_UNDEFINED;
        }
        memmove(c->buffers[wb].data + woff,
                c->buffers[rb].data + roff, size);
        return JS_UNDEFINED;
    }
    case GLM_getBufferParameter: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        int pname = gl_arg_int(ctx, argc, argv, 1, 0);
        int bidx = gl_bound_buffer(c, target);
        if (bidx < 0)
            return JS_NULL;
        if (pname == 0x8764) /* BUFFER_SIZE */
            return JS_NewInt32(ctx, c->buffers[bidx].size);
        if (pname == 0x8765) /* BUFFER_USAGE */
            return JS_NewInt32(ctx, c->buffers[bidx].usage
                                        ? c->buffers[bidx]
                                              .usage
                                        : 0x88E4);
        c->error = 0x0500;
        return JS_NULL;
    }
    /* ---- uniform blocks ---- */
    case GLM_getUniformBlockIndex: {
        int prog = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                           GLO_PROGRAM)
                            : -1;
        const char *name = argc > 1
                               ? JS_ToCString(ctx, argv[1])
                               : 0;
        int found = -1;
        if (prog >= 0 && prog < GL_MAXOBJ && name)
            for (i = 0; i < c->programs[prog]->nblocks; i++)
                if (strcmp(c->programs[prog]->blocks[i].name,
                           name) == 0)
                    found = i;
        if (name)
            JS_FreeCString(ctx, name);
        return JS_NewFloat64(ctx,
                             found < 0 ? 4294967295.0
                                       : found);
    }
    case GLM_uniformBlockBinding: {
        int prog = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                           GLO_PROGRAM)
                            : -1;
        int block = gl_arg_int(ctx, argc, argv, 1, -1);
        int binding = gl_arg_int(ctx, argc, argv, 2, 0);
        if (prog >= 0 && prog < GL_MAXOBJ && block >= 0 &&
            block < c->programs[prog]->nblocks &&
            binding >= 0 && binding < 8)
            c->programs[prog]->blocks[block].binding =
                binding;
        else
            c->error = 0x0501;
        return JS_UNDEFINED;
    }
    case GLM_getActiveUniformBlockName: {
        int prog = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                           GLO_PROGRAM)
                            : -1;
        int block = gl_arg_int(ctx, argc, argv, 1, -1);
        if (prog < 0 || prog >= GL_MAXOBJ || block < 0 ||
            block >= c->programs[prog]->nblocks)
            return JS_NULL;
        return JS_NewString(
            ctx, c->programs[prog]->blocks[block].name);
    }
    case GLM_getActiveUniformBlockParameter: {
        int prog = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                           GLO_PROGRAM)
                            : -1;
        int block = gl_arg_int(ctx, argc, argv, 1, -1);
        int pname = gl_arg_int(ctx, argc, argv, 2, 0);
        struct gl_program *p;
        if (prog < 0 || prog >= GL_MAXOBJ || block < 0 ||
            block >= c->programs[prog]->nblocks)
            return JS_NULL;
        p = c->programs[prog];
        switch (pname) {
        case 0x8A3F: /* BINDING */
            return JS_NewInt32(ctx,
                               p->blocks[block].binding);
        case 0x8A40: /* DATA_SIZE */
            return JS_NewInt32(ctx, p->blocks[block].size);
        case 0x8A41: /* NAME_LENGTH */
            return JS_NewInt32(
                ctx,
                (int)strlen(p->blocks[block].name) + 1);
        case 0x8A42: /* ACTIVE_UNIFORMS */
            return JS_NewInt32(
                ctx, p->blocks[block].nmembers);
        case 0x8A43: { /* ACTIVE_UNIFORM_INDICES */
            int vals[GL_MAXMEMBERS];
            int base = p->nuniforms, j, k;
            for (j = 0; j < block; j++)
                base += p->blocks[j].nmembers;
            for (k = 0; k < p->blocks[block].nmembers; k++)
                vals[k] = base + k;
            return gl_i32arr(ctx, vals,
                             p->blocks[block].nmembers);
        }
        case 0x8A44: /* REFERENCED_BY_VERTEX */
            return JS_NewBool(ctx, 1);
        case 0x8A45: /* REFERENCED_BY_FRAGMENT */
            return JS_NewBool(ctx, 1);
        default:
            c->error = 0x0500;
            return JS_NULL;
        }
    }
    case GLM_getUniformIndices: {
        int prog = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                           GLO_PROGRAM)
                            : -1;
        JSValue arr, lv;
        int32_t n = 0, j;
        uint32_t *vals;
        if (prog < 0 || prog >= GL_MAXOBJ || argc < 2)
            return JS_NULL;
        lv = JS_GetPropertyStr(ctx, argv[1], "length");
        if (!JS_IsException(lv))
            JS_ToInt32(ctx, &n, lv);
        JS_FreeValue(ctx, lv);
        if (n < 0)
            n = 0;
        if (n > 256)
            n = 256;
        vals = (uint32_t *)malloc(sizeof(uint32_t) *
                                  (n ? n : 1));
        for (j = 0; j < n; j++) {
            JSValue e = JS_GetPropertyUint32(ctx, argv[1], j);
            const char *name = JS_ToCString(ctx, e);
            int found = -1, k, base;
            struct gl_program *p = c->programs[prog];
            if (name) {
                for (k = 0; k < p->nuniforms; k++)
                    if (strcmp(p->uniforms[k].name, name) ==
                        0)
                        found = k;
                base = p->nuniforms;
                for (i = 0; i < p->nblocks && found < 0;
                     i++) {
                    for (k = 0;
                         k < p->blocks[i].nmembers; k++)
                        if (strcmp(p->blocks[i]
                                       .members[k].name,
                                   name) == 0)
                            found = base + k;
                    base += p->blocks[i].nmembers;
                }
            }
            vals[j] = found < 0 ? 4294967295u
                                : (uint32_t)found;
            if (name)
                JS_FreeCString(ctx, name);
            JS_FreeValue(ctx, e);
        }
        arr = gl_typed(ctx, "Uint32Array", vals, n * 4);
        free(vals);
        return arr;
    }
    case GLM_getActiveUniforms: {
        int prog = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                           GLO_PROGRAM)
                            : -1;
        int pname = gl_arg_int(ctx, argc, argv, 2, 0);
        float idxf[256];
        int n = 0, j;
        int *vals;
        JSValue arr;
        struct gl_program *p;
        if (prog < 0 || prog >= GL_MAXOBJ || argc < 2)
            return JS_NULL;
        p = c->programs[prog];
        n = gl_arg_floats(ctx, argv[1], idxf, 256);
        if (n < 0)
            n = 0;
        vals = (int *)malloc(sizeof(int) * (n ? n : 1));
        for (j = 0; j < n; j++) {
            int uidx = (int)idxf[j];
            int type = 0, arrlen = 1, blockidx = -1;
            int offset = -1, arrstride = -1, matstride = -1;
            if (uidx >= 0 && uidx < p->nuniforms) {
                type = p->uniforms[uidx].type;
                arrlen = p->uniforms[uidx].arrlen;
            } else {
                int base = p->nuniforms;
                for (i = 0; i < p->nblocks; i++) {
                    if (uidx >= base &&
                        uidx < base +
                                   p->blocks[i].nmembers) {
                        int k = uidx - base;
                        type = p->blocks[i].members[k].type;
                        arrlen =
                            p->blocks[i].members[k].arrlen;
                        blockidx = i;
                        offset =
                            p->blocks[i].members[k].offset;
                        arrstride = arrlen > 1 ? 16 : -1;
                        matstride =
                            GT_SHAPE(type) >= 4 ? 16 : -1;
                    }
                    base += p->blocks[i].nmembers;
                }
            }
            switch (pname) {
            case 0x8A37: vals[j] = gl_gltype_of(type); break;
            case 0x8A38: vals[j] = arrlen; break;
            case 0x8A3A: vals[j] = blockidx; break;
            case 0x8A3B: vals[j] = offset; break;
            case 0x8A3C: vals[j] = arrstride; break;
            case 0x8A3D: vals[j] = matstride; break;
            case 0x8A3E: vals[j] = 0; break;
            default: vals[j] = 0; break;
            }
        }
        arr = gl_i32arr(ctx, vals, n);
        free(vals);
        return arr;
    }
    /* ---- transform feedback ---- */
    case GLM_transformFeedbackVaryings: {
        int prog = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                           GLO_PROGRAM)
                            : -1;
        int mode = gl_arg_int(ctx, argc, argv, 2, 0x8C8C);
        JSValue lv;
        int32_t n = 0, j;
        struct gl_program *p;
        if (prog < 0 || prog >= GL_MAXOBJ || argc < 2)
            return JS_UNDEFINED;
        p = c->programs[prog];
        lv = JS_GetPropertyStr(ctx, argv[1], "length");
        if (!JS_IsException(lv))
            JS_ToInt32(ctx, &n, lv);
        JS_FreeValue(ctx, lv);
        if (n > 8)
            n = 8;
        p->tf_nnames = 0;
        for (j = 0; j < n; j++) {
            JSValue e = JS_GetPropertyUint32(ctx, argv[1], j);
            const char *name = JS_ToCString(ctx, e);
            if (name) {
                snprintf(p->tf_names[p->tf_nnames],
                         sizeof p->tf_names[0], "%s", name);
                p->tf_nnames++;
                JS_FreeCString(ctx, name);
            }
            JS_FreeValue(ctx, e);
        }
        p->tf_mode = mode;
        return JS_UNDEFINED;
    }
    case GLM_getTransformFeedbackVarying: {
        int prog = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                           GLO_PROGRAM)
                            : -1;
        int index = gl_arg_int(ctx, argc, argv, 1, -1);
        JSValue o;
        struct gl_program *p;
        if (prog < 0 || prog >= GL_MAXOBJ || index < 0 ||
            index >= c->programs[prog]->tf_nresolved)
            return JS_NULL;
        p = c->programs[prog];
        o = JS_NewObject(ctx);
        JS_SetPropertyStr(
            ctx, o, "name",
            JS_NewString(ctx, p->tf_names[index]));
        JS_SetPropertyStr(
            ctx, o, "type",
            JS_NewInt32(
                ctx, gl_gltype_of(p->tf_resolved[index]
                                      .type)));
        JS_SetPropertyStr(ctx, o, "size",
                          JS_NewInt32(ctx, 1));
        return o;
    }
    case GLM_createTransformFeedback:
        idx = gl_alloc_obj((int *)c->tfobjs,
                           (int)sizeof(struct gl_tfobj));
        if (idx < 0)
            return JS_NULL;
        memset(&c->tfobjs[idx], 0, sizeof(struct gl_tfobj));
        c->tfobjs[idx].used = 1;
        for (i = 0; i < 4; i++)
            c->tfobjs[idx].bindings[i].buffer = -1;
        return gl_js_wrap(ctx, GLO_TF, idx);
    case GLM_bindTransformFeedback:
        idx = argc > 1 ? gl_js_unwrap(ctx, argv[1],
                                      GLO_TF) : -1;
        c->bound_tf = idx >= 0 && idx < GL_MAXOBJ &&
                              c->tfobjs[idx].used
                          ? idx : -1;
        return JS_UNDEFINED;
    case GLM_deleteTransformFeedback:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_TF) : -1;
        if (idx >= 0 && idx < GL_MAXOBJ) {
            memset(&c->tfobjs[idx], 0,
                   sizeof(struct gl_tfobj));
            if (c->bound_tf == idx)
                c->bound_tf = -1;
        }
        return JS_UNDEFINED;
    case GLM_isTransformFeedback:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_TF) : -1;
        return JS_NewBool(ctx, idx >= 0 && idx < GL_MAXOBJ &&
                                   c->tfobjs[idx].used);
    case GLM_beginTransformFeedback:
        c->tf_active = 1;
        c->tf_paused = 0;
        c->tf_prim_mode = gl_arg_int(ctx, argc, argv, 0, 0);
        for (i = 0; i < 4; i++)
            c->tf_cursor[i] = 0;
        c->tf_prims_written = 0;
        return JS_UNDEFINED;
    case GLM_endTransformFeedback:
        c->tf_active = 0;
        c->tf_paused = 0;
        return JS_UNDEFINED;
    case GLM_pauseTransformFeedback:
        if (c->tf_active)
            c->tf_paused = 1;
        return JS_UNDEFINED;
    case GLM_resumeTransformFeedback:
        if (c->tf_active)
            c->tf_paused = 0;
        return JS_UNDEFINED;
    /* ---- draw/read buffer selection + clearBuffer ---- */
    case GLM_drawBuffers: {
        float vals[8];
        int n = argc > 0 ? gl_arg_floats(ctx, argv[0], vals,
                                         8)
                         : 0;
        int mapped[4];
        for (i = 0; i < 4; i++)
            mapped[i] = -1;
        for (i = 0; i < n && i < 4; i++) {
            int v = (int)vals[i];
            if (v >= 0x8CE0 && v <= 0x8CE3)
                mapped[i] = v - 0x8CE0;
            else if (v == 0x0405) /* BACK */
                mapped[i] = 0;
            else
                mapped[i] = -1; /* NONE */
        }
        if (c->bound_draw_fbo >= 0) {
            for (i = 0; i < 4; i++)
                c->fbos[c->bound_draw_fbo].draw_buffers[i] =
                    mapped[i];
        } else {
            c->default_draw_none = mapped[0] < 0;
        }
        return JS_UNDEFINED;
    }
    case GLM_readBuffer: {
        int v = gl_arg_int(ctx, argc, argv, 0, 0);
        int att = v >= 0x8CE0 && v <= 0x8CE3 ? v - 0x8CE0
                  : v == 0x0405              ? 0
                                             : -1;
        if (c->bound_read_fbo >= 0)
            c->fbos[c->bound_read_fbo].read_buffer = att;
        return JS_UNDEFINED;
    }
    case GLM_clearBufferfv:
    case GLM_clearBufferiv:
    case GLM_clearBufferuiv:
    case GLM_clearBufferfi: {
        int buffer = gl_arg_int(ctx, argc, argv, 0, 0);
        int drawbuffer = gl_arg_int(ctx, argc, argv, 1, 0);
        float vals[4] = { 0, 0, 0, 0 };
        struct gl_target tgt;
        int x, y, att;
        if (magic == GLM_clearBufferfi) {
            float depth = (float)gl_arg_num(ctx, argc, argv,
                                            2, 1);
            int stencil = gl_arg_int(ctx, argc, argv, 3, 0);
            float saved_d = c->clear_depth;
            int saved_s = c->clear_stencil;
            c->clear_depth = depth;
            c->clear_stencil = stencil;
            if (gl_get_target(c, &tgt))
                gl_clear_impl(c, &tgt, 0x0100 | 0x0400);
            c->clear_depth = saved_d;
            c->clear_stencil = saved_s;
            return JS_UNDEFINED;
        }
        if (argc > 2) {
            if (magic == GLM_clearBufferiv ||
                magic == GLM_clearBufferuiv) {
                const unsigned char *bytes;
                JSValue freeme = JS_UNDEFINED;
                int len = gl_arg_bytes(ctx, argv[2], &bytes,
                                       &freeme);
                int ch;
                if (len >= 4)
                    for (ch = 0; ch < 4 && ch * 4 < len;
                         ch++) {
                        int32_t v;
                        memcpy(&v, bytes + ch * 4, 4);
                        vals[ch] = (float)v;
                    }
                if (!JS_IsUndefined(freeme))
                    JS_FreeValue(ctx, freeme);
            } else
                gl_arg_floats(ctx, argv[2], vals, 4);
        }
        if (!gl_get_target(c, &tgt))
            return JS_UNDEFINED;
        if (buffer == 0x1801) { /* DEPTH */
            float saved = c->clear_depth;
            c->clear_depth = vals[0];
            gl_clear_impl(c, &tgt, 0x0100);
            c->clear_depth = saved;
            return JS_UNDEFINED;
        }
        if (buffer == 0x1802) { /* STENCIL */
            int saved = c->clear_stencil;
            c->clear_stencil = (int)vals[0];
            gl_clear_impl(c, &tgt, 0x0400);
            c->clear_stencil = saved;
            return JS_UNDEFINED;
        }
        /* COLOR */
        if (drawbuffer < 0 || drawbuffer > 3)
            return JS_UNDEFINED;
        att = tgt.draw_buffers[drawbuffer];
        if (att < 0 || att > 3)
            return JS_UNDEFINED;
        {
            int sw = tgt.w * tgt.scale;
            int sh = tgt.h * tgt.scale;
            int sx0 = 0, sy0 = 0, sx1 = sw, sy1 = sh;
            if (c->scissor_test) {
                sx0 = c->scissor[0] * tgt.scale;
                sy0 = c->scissor[1] * tgt.scale;
                sx1 = sx0 + c->scissor[2] * tgt.scale;
                sy1 = sy0 + c->scissor[3] * tgt.scale;
                if (sx0 < 0) sx0 = 0;
                if (sy0 < 0) sy0 = 0;
                if (sx1 > sw) sx1 = sw;
                if (sy1 > sh) sy1 = sh;
            }
            for (y = sy0; y < sy1; y++)
                for (x = sx0; x < sx1; x++) {
                    size_t p = (size_t)y * sw + x;
                    if (tgt.att[att].idata) {
                        int ch;
                        for (ch = 0; ch < 4; ch++)
                            if (c->color_mask[drawbuffer]
                                             [ch])
                                tgt.att[att].idata[p * 4 +
                                                   ch] =
                                    (int32_t)vals[ch];
                    } else if (tgt.att[att].color) {
                        int ch;
                        for (ch = 0; ch < 4; ch++) {
                            float v = vals[ch];
                            if (!c->color_mask[drawbuffer]
                                              [ch])
                                continue;
                            if (v < 0) v = 0;
                            if (v > 1) v = 1;
                            tgt.att[att].color[p * 4 + ch] =
                                (unsigned char)(v * 255 +
                                                0.5f);
                        }
                    }
                }
        }
        if (!tgt.is_fbo)
            gl_present(c);
        return JS_UNDEFINED;
    }
    case GLM_blitFramebuffer: {
        int sx0 = gl_arg_int(ctx, argc, argv, 0, 0);
        int sy0 = gl_arg_int(ctx, argc, argv, 1, 0);
        int sx1 = gl_arg_int(ctx, argc, argv, 2, 0);
        int sy1 = gl_arg_int(ctx, argc, argv, 3, 0);
        int dx0 = gl_arg_int(ctx, argc, argv, 4, 0);
        int dy0 = gl_arg_int(ctx, argc, argv, 5, 0);
        int dx1 = gl_arg_int(ctx, argc, argv, 6, 0);
        int dy1 = gl_arg_int(ctx, argc, argv, 7, 0);
        int mask = gl_arg_int(ctx, argc, argv, 8, 0x4000);
        int filter = gl_arg_int(ctx, argc, argv, 9, 0x2600);
        struct gl_target rt, dt;
        int x, y, dw = dx1 - dx0, dh = dy1 - dy0;
        if (!gl_get_read_target(c, &rt) ||
            !gl_get_target(c, &dt) || dw == 0 || dh == 0)
            return JS_UNDEFINED;
        for (y = 0; y < (dh < 0 ? -dh : dh); y++)
            for (x = 0; x < (dw < 0 ? -dw : dw); x++) {
                int ddx = dx0 + (dw < 0 ? -x : x);
                int ddy = dy0 + (dh < 0 ? -y : y);
                float fu = dw != 0
                               ? (float)x / (dw < 0 ? -dw
                                                    : dw)
                               : 0;
                float fv = dh != 0
                               ? (float)y / (dh < 0 ? -dh
                                                    : dh)
                               : 0;
                float fsx = sx0 + fu * (sx1 - sx0);
                float fsy = sy0 + fv * (sy1 - sy0);
                int ch;
                if (ddx < 0 || ddy < 0 || ddx >= dt.w ||
                    ddy >= dt.h)
                    continue;
                if (mask & 0x4000) {
                    int ratt = rt.read_buffer;
                    int datt = dt.draw_buffers[0];
                    if (ratt >= 0 && ratt <= 3 &&
                        datt >= 0 && datt <= 3) {
                        float fv4[4] = { 0, 0, 0, 1 };
                        int32_t iv4[4] = { 0, 0, 0, 1 };
                        int have_i = 0;
                        if (rt.att[ratt].idata) {
                            int isx = (int)fsx, isy = (int)fsy;
                            if (isx < 0) isx = 0;
                            if (isy < 0) isy = 0;
                            if (isx >= rt.w) isx = rt.w - 1;
                            if (isy >= rt.h) isy = rt.h - 1;
                            for (ch = 0; ch < 4; ch++)
                                iv4[ch] =
                                    rt.att[ratt].idata[
                                        ((size_t)isy *
                                             rt.scale *
                                             rt.w * rt.scale +
                                         isx * rt.scale) *
                                            4 + ch];
                            have_i = 1;
                        } else if (rt.att[ratt].color) {
                            if (filter == 0x2601 &&
                                !rt.msaa) {
                                /* bilinear on stored px */
                                float gx = fsx * rt.scale -
                                           0.5f;
                                float gy = fsy * rt.scale -
                                           0.5f;
                                int ix = (int)floorf(gx);
                                int iy = (int)floorf(gy);
                                float tx = gx - ix, ty = gy - iy;
                                int ox, oy;
                                for (oy = 0; oy < 2; oy++)
                                    for (ox = 0; ox < 2;
                                         ox++) {
                                        int px = ix + ox;
                                        int py = iy + oy;
                                        float wgt =
                                            (ox ? tx : 1 - tx) *
                                            (oy ? ty : 1 - ty);
                                        const unsigned char
                                            *sp;
                                        if (px < 0) px = 0;
                                        if (py < 0) py = 0;
                                        if (px >=
                                            rt.w * rt.scale)
                                            px = rt.w *
                                                     rt.scale -
                                                 1;
                                        if (py >=
                                            rt.h * rt.scale)
                                            py = rt.h *
                                                     rt.scale -
                                                 1;
                                        sp = rt.att[ratt]
                                                 .color +
                                             ((size_t)py *
                                                  rt.w *
                                                  rt.scale +
                                              px) * 4;
                                        for (ch = 0; ch < 4;
                                             ch++)
                                            fv4[ch] +=
                                                sp[ch] / 255.0f *
                                                wgt;
                                    }
                                fv4[3] = 0;
                                /* alpha recomputed below */
                                {
                                    float a = 0;
                                    int ix2 = (int)fsx *
                                              rt.scale;
                                    int iy2 = (int)fsy *
                                              rt.scale;
                                    if (ix2 < 0) ix2 = 0;
                                    if (iy2 < 0) iy2 = 0;
                                    if (ix2 >= rt.w * rt.scale)
                                        ix2 = rt.w * rt.scale -
                                              1;
                                    if (iy2 >= rt.h * rt.scale)
                                        iy2 = rt.h * rt.scale -
                                              1;
                                    a = rt.att[ratt].color[
                                            ((size_t)iy2 *
                                                 rt.w *
                                                 rt.scale +
                                             ix2) * 4 + 3] /
                                        255.0f;
                                    fv4[3] = a;
                                }
                            } else {
                                /* nearest / MSAA resolve:
                                   box average stored px */
                                int cx = (int)(fsx *
                                               rt.scale);
                                int cy = (int)(fsy *
                                               rt.scale);
                                int n = rt.msaa ? rt.scale : 1;
                                int ox, oy, cnt = 0;
                                fv4[0] = fv4[1] = fv4[2] =
                                    fv4[3] = 0;
                                for (oy = 0; oy < n; oy++)
                                    for (ox = 0; ox < n;
                                         ox++) {
                                        int px = cx + ox;
                                        int py = cy + oy;
                                        const unsigned char
                                            *sp;
                                        if (px < 0 || py < 0 ||
                                            px >= rt.w *
                                                      rt.scale ||
                                            py >= rt.h *
                                                      rt.scale)
                                            continue;
                                        sp = rt.att[ratt]
                                                 .color +
                                             ((size_t)py *
                                                  rt.w *
                                                  rt.scale +
                                              px) * 4;
                                        for (ch = 0; ch < 4;
                                             ch++)
                                            fv4[ch] +=
                                                sp[ch] / 255.0f;
                                        cnt++;
                                    }
                                if (cnt)
                                    for (ch = 0; ch < 4; ch++)
                                        fv4[ch] /= cnt;
                            }
                        }
                        if (dt.att[datt].idata) {
                            int32_t *dp =
                                dt.att[datt].idata +
                                ((size_t)ddy * dt.scale *
                                     dt.w * dt.scale +
                                 ddx * dt.scale) * 4;
                            for (ch = 0; ch < 4; ch++)
                                dp[ch] = have_i
                                             ? iv4[ch]
                                             : (int32_t)(
                                                   fv4[ch] *
                                                   255);
                        } else if (dt.att[datt].color) {
                            int ox, oy;
                            for (oy = 0; oy < dt.scale; oy++)
                                for (ox = 0; ox < dt.scale;
                                     ox++) {
                                    unsigned char *dp =
                                        dt.att[datt].color +
                                        ((size_t)(ddy *
                                                      dt.scale +
                                                  oy) *
                                             dt.w * dt.scale +
                                         ddx * dt.scale + ox) *
                                            4;
                                    for (ch = 0; ch < 4; ch++) {
                                        float v = have_i
                                                      ? iv4[ch] /
                                                            255.0f
                                                      : fv4[ch];
                                        if (v < 0) v = 0;
                                        if (v > 1) v = 1;
                                        dp[ch] =
                                            (unsigned char)(
                                                v * 255 + 0.5f);
                                    }
                                }
                        }
                    }
                }
                if ((mask & 0x0100) && rt.depth && dt.depth) {
                    int isx = (int)fsx, isy = (int)fsy;
                    if (isx < 0) isx = 0;
                    if (isy < 0) isy = 0;
                    if (isx >= rt.w) isx = rt.w - 1;
                    if (isy >= rt.h) isy = rt.h - 1;
                    dt.depth[(size_t)ddy * dt.scale * dt.w *
                                 dt.scale +
                             ddx * dt.scale] =
                        rt.depth[(size_t)isy * rt.scale *
                                     rt.w * rt.scale +
                                 isx * rt.scale];
                }
                if ((mask & 0x0400) && rt.stencil &&
                    dt.stencil) {
                    int isx = (int)fsx, isy = (int)fsy;
                    if (isx < 0) isx = 0;
                    if (isy < 0) isy = 0;
                    if (isx >= rt.w) isx = rt.w - 1;
                    if (isy >= rt.h) isy = rt.h - 1;
                    dt.stencil[(size_t)ddy * dt.scale *
                                   dt.w * dt.scale +
                               ddx * dt.scale] =
                        rt.stencil[(size_t)isy * rt.scale *
                                       rt.w * rt.scale +
                                   isx * rt.scale];
                }
            }
        if (!dt.is_fbo)
            gl_present(c);
        return JS_UNDEFINED;
    }
    case GLM_invalidateFramebuffer:
    case GLM_invalidateSubFramebuffer:
        return JS_UNDEFINED; /* no-op (stated) */
    case GLM_getInternalformatParameter: {
        int pname = gl_arg_int(ctx, argc, argv, 2, 0);
        if (pname == 0x80A9) { /* SAMPLES */
            int v[2] = { 4, 2 };
            return gl_i32arr(ctx, v, 2);
        }
        c->error = 0x0500;
        return JS_NULL;
    }
    /* ---- samplers ---- */
    case GLM_createSampler:
        idx = gl_alloc_obj((int *)c->samplers,
                           (int)sizeof(struct gl_sampler));
        if (idx < 0)
            return JS_NULL;
        memset(&c->samplers[idx], 0,
               sizeof(struct gl_sampler));
        c->samplers[idx].used = 1;
        c->samplers[idx].min_filter = 0x2702;
        c->samplers[idx].mag_filter = 0x2601;
        c->samplers[idx].wrap_s = 0x2901;
        c->samplers[idx].wrap_t = 0x2901;
        c->samplers[idx].wrap_r = 0x2901;
        c->samplers[idx].min_lod = -1000;
        c->samplers[idx].max_lod = 1000;
        return gl_js_wrap(ctx, GLO_SAMPLER, idx);
    case GLM_bindSampler: {
        int unit = gl_arg_int(ctx, argc, argv, 0, -1);
        idx = argc > 1 ? gl_js_unwrap(ctx, argv[1],
                                      GLO_SAMPLER) : -1;
        if (unit >= 0 && unit < 8)
            c->bound_sampler[unit] = idx;
        else
            c->error = 0x0501;
        return JS_UNDEFINED;
    }
    case GLM_deleteSampler:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_SAMPLER) : -1;
        if (idx >= 0 && idx < GL_MAXOBJ) {
            memset(&c->samplers[idx], 0,
                   sizeof(struct gl_sampler));
            for (i = 0; i < 8; i++)
                if (c->bound_sampler[i] == idx)
                    c->bound_sampler[i] = -1;
        }
        return JS_UNDEFINED;
    case GLM_isSampler:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_SAMPLER) : -1;
        return JS_NewBool(ctx, idx >= 0 && idx < GL_MAXOBJ &&
                                   c->samplers[idx].used);
    case GLM_samplerParameteri:
    case GLM_samplerParameterf: {
        int pname = gl_arg_int(ctx, argc, argv, 1, 0);
        int v = gl_arg_int(ctx, argc, argv, 2, 0);
        double fv = gl_arg_num(ctx, argc, argv, 2, 0);
        struct gl_sampler *sm;
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_SAMPLER) : -1;
        if (idx < 0 || idx >= GL_MAXOBJ)
            return JS_UNDEFINED;
        sm = &c->samplers[idx];
        switch (pname) {
        case 0x2801: sm->min_filter = v; break;
        case 0x2800: sm->mag_filter = v; break;
        case 0x2802: sm->wrap_s = v; break;
        case 0x2803: sm->wrap_t = v; break;
        case 0x8072: sm->wrap_r = v; break;
        case 0x813A: sm->min_lod = (float)fv; break;
        case 0x813B: sm->max_lod = (float)fv; break;
        default: break;
        }
        return JS_UNDEFINED;
    }
    case GLM_getSamplerParameter: {
        int pname = gl_arg_int(ctx, argc, argv, 1, 0);
        struct gl_sampler *sm;
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_SAMPLER) : -1;
        if (idx < 0 || idx >= GL_MAXOBJ)
            return JS_NULL;
        sm = &c->samplers[idx];
        switch (pname) {
        case 0x2801: return JS_NewInt32(ctx, sm->min_filter);
        case 0x2800: return JS_NewInt32(ctx, sm->mag_filter);
        case 0x2802: return JS_NewInt32(ctx, sm->wrap_s);
        case 0x2803: return JS_NewInt32(ctx, sm->wrap_t);
        case 0x8072: return JS_NewInt32(ctx, sm->wrap_r);
        case 0x813A:
            return JS_NewFloat64(ctx, sm->min_lod);
        case 0x813B:
            return JS_NewFloat64(ctx, sm->max_lod);
        default: return JS_NULL;
        }
    }
    /* ---- queries ---- */
    case GLM_createQuery:
        idx = gl_alloc_obj((int *)c->queries,
                           (int)sizeof(struct gl_query));
        if (idx < 0)
            return JS_NULL;
        memset(&c->queries[idx], 0,
               sizeof(struct gl_query));
        c->queries[idx].used = 1;
        return gl_js_wrap(ctx, GLO_QUERY, idx);
    case GLM_beginQuery: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        int slot = target == 0x8C88 ? 2 : 0;
        idx = argc > 1 ? gl_js_unwrap(ctx, argv[1],
                                      GLO_QUERY) : -1;
        if (idx < 0 || idx >= GL_MAXOBJ)
            return JS_UNDEFINED;
        c->queries[idx].target = target;
        c->queries[idx].active = 1;
        c->queries[idx].result = 0;
        c->active_query[slot] = idx;
        if (slot == 0 || slot == 1)
            c->query_samples = 0;
        return JS_UNDEFINED;
    }
    case GLM_endQuery: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        int slot = target == 0x8C88 ? 2 : 0;
        idx = c->active_query[slot];
        if (idx >= 0 && idx < GL_MAXOBJ) {
            c->queries[idx].active = 0;
            c->queries[idx].result =
                slot == 2 ? c->tf_prims_written
                          : c->query_samples;
            c->active_query[slot] = -1;
        }
        return JS_UNDEFINED;
    }
    case GLM_deleteQuery:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_QUERY) : -1;
        if (idx >= 0 && idx < GL_MAXOBJ)
            memset(&c->queries[idx], 0,
                   sizeof(struct gl_query));
        return JS_UNDEFINED;
    case GLM_isQuery:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_QUERY) : -1;
        return JS_NewBool(ctx, idx >= 0 && idx < GL_MAXOBJ &&
                                   c->queries[idx].used);
    case GLM_getQuery: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        int pname = gl_arg_int(ctx, argc, argv, 1, 0);
        int slot = target == 0x8C88 ? 2 : 0;
        if (pname == 0x8865) /* CURRENT_QUERY */
            return gl_wrap_or_null(ctx, GLO_QUERY,
                                   c->active_query[slot]);
        return JS_NULL;
    }
    case GLM_getQueryParameter: {
        int pname = gl_arg_int(ctx, argc, argv, 1, 0);
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_QUERY) : -1;
        if (idx < 0 || idx >= GL_MAXOBJ)
            return JS_NULL;
        if (pname == 0x8867) /* QUERY_RESULT_AVAILABLE */
            return JS_NewBool(ctx, 1);
        if (pname == 0x8866) /* QUERY_RESULT */
            return JS_NewFloat64(
                ctx, (double)c->queries[idx].result);
        return JS_NULL;
    }
    /* ---- sync ---- */
    case GLM_fenceSync:
        idx = gl_alloc_obj((int *)c->syncs,
                           (int)sizeof(struct gl_sync));
        if (idx < 0)
            return JS_NULL;
        c->syncs[idx].used = 1;
        return gl_js_wrap(ctx, GLO_SYNC, idx);
    case GLM_isSync:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_SYNC) : -1;
        return JS_NewBool(ctx, idx >= 0 && idx < GL_MAXOBJ &&
                                   c->syncs[idx].used);
    case GLM_deleteSync:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_SYNC) : -1;
        if (idx >= 0 && idx < GL_MAXOBJ)
            c->syncs[idx].used = 0;
        return JS_UNDEFINED;
    case GLM_clientWaitSync:
        /* software pipeline is synchronous: always
           already signaled (stated) */
        return JS_NewInt32(ctx, 0x911A);
    case GLM_waitSync:
        return JS_UNDEFINED;
    case GLM_getSyncParameter: {
        int pname = gl_arg_int(ctx, argc, argv, 1, 0);
        switch (pname) {
        case 0x9112: return JS_NewInt32(ctx, 0x9113);
        case 0x9114: return JS_NewInt32(ctx, 0x9115);
        case 0x9113: return JS_NewInt32(ctx, 0x911A);
        case 0x9115: return JS_NewInt32(ctx, 0);
        default: return JS_NULL;
        }
    }
    /* ---- indexed queries / frag data / per-buffer ---- */
    case GLM_getIndexedParameter: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        int index = gl_arg_int(ctx, argc, argv, 1, 0);
        if (target == 0x8A28 && index >= 0 && index < 8)
            return gl_wrap_or_null(
                ctx, GLO_BUFFER,
                c->uniform_bindings[index].buffer);
        if (target == 0x8A29 && index >= 0 && index < 8)
            return JS_NewInt32(
                ctx, c->uniform_bindings[index].offset);
        if (target == 0x8A2A && index >= 0 && index < 8)
            return JS_NewInt32(
                ctx, c->uniform_bindings[index].size);
        if (target == 0x8C8F && index >= 0 && index < 4) {
            int b = c->bound_tf >= 0
                        ? c->tfobjs[c->bound_tf]
                              .bindings[index].buffer
                        : c->tf_bindings[index].buffer;
            return gl_wrap_or_null(ctx, GLO_BUFFER, b);
        }
        if (target == 0x8C90 && index >= 0 && index < 4) {
            int v = c->bound_tf >= 0
                        ? c->tfobjs[c->bound_tf]
                              .bindings[index].offset
                        : c->tf_bindings[index].offset;
            return JS_NewInt32(ctx, v);
        }
        if (target == 0x8C91 && index >= 0 && index < 4) {
            int v = c->bound_tf >= 0
                        ? c->tfobjs[c->bound_tf]
                              .bindings[index].size
                        : c->tf_bindings[index].size;
            return JS_NewInt32(ctx, v);
        }
        c->error = 0x0500;
        return JS_NULL;
    }
    case GLM_getFragDataLocation: {
        int prog = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                           GLO_PROGRAM)
                            : -1;
        const char *name = argc > 1
                               ? JS_ToCString(ctx, argv[1])
                               : 0;
        int found = -1;
        if (prog >= 0 && prog < GL_MAXOBJ && name) {
            struct gl_shader *fs =
                c->programs[prog]->fs >= 0
                    ? c->shaders[c->programs[prog]->fs]
                    : 0;
            if (fs)
                for (i = 0; i < fs->nfragouts; i++)
                    if (strcmp(fs->fragouts[i].name,
                               name) == 0)
                        found = fs->fragouts[i].location;
        }
        if (name)
            JS_FreeCString(ctx, name);
        return JS_NewInt32(ctx, found);
    }
    case GLM_blendFunci:
    case GLM_blendEquationi:
    case GLM_blendFuncSeparatei:
    case GLM_blendEquationSeparatei:
    case GLM_colorMaski:
    case GLM_enablei:
    case GLM_disablei:
    case GLM_isEnabledi: {
        int buf = gl_arg_int(ctx, argc, argv, 0, -1);
        if (magic == GLM_enablei || magic == GLM_disablei ||
            magic == GLM_isEnabledi) {
            int cap = gl_arg_int(ctx, argc, argv, 1, 0);
            if (cap == 0x0BE2) {
                if (magic == GLM_isEnabledi)
                    return JS_NewBool(ctx, c->blend);
                c->blend = magic == GLM_enablei;
                return JS_UNDEFINED;
            }
            if (magic == GLM_isEnabledi)
                return JS_NewBool(ctx, 0);
            return JS_UNDEFINED;
        }
        if (buf < 0 || buf > 3) {
            c->error = 0x0501;
            return JS_UNDEFINED;
        }
        if (magic == GLM_blendFunci) {
            c->blend_src[buf] =
                gl_arg_int(ctx, argc, argv, 1, 1);
            c->blend_dst[buf] =
                gl_arg_int(ctx, argc, argv, 2, 0);
            c->blend_src_a[buf] = c->blend_src[buf];
            c->blend_dst_a[buf] = c->blend_dst[buf];
        } else if (magic == GLM_blendFuncSeparatei) {
            c->blend_src[buf] =
                gl_arg_int(ctx, argc, argv, 1, 1);
            c->blend_dst[buf] =
                gl_arg_int(ctx, argc, argv, 2, 0);
            c->blend_src_a[buf] =
                gl_arg_int(ctx, argc, argv, 3, 1);
            c->blend_dst_a[buf] =
                gl_arg_int(ctx, argc, argv, 4, 0);
        } else if (magic == GLM_blendEquationi) {
            c->blend_eq[buf] =
                gl_arg_int(ctx, argc, argv, 1, 0x8006);
            c->blend_eq_a[buf] = c->blend_eq[buf];
        } else if (magic == GLM_blendEquationSeparatei) {
            c->blend_eq[buf] =
                gl_arg_int(ctx, argc, argv, 1, 0x8006);
            c->blend_eq_a[buf] =
                gl_arg_int(ctx, argc, argv, 2, 0x8006);
        } else if (magic == GLM_colorMaski) {
            for (i = 0; i < 4; i++)
                c->color_mask[buf][i] =
                    gl_arg_bool(ctx, argc, argv, 1 + i);
        }
        return JS_UNDEFINED;
    }
    default:
        c->error = 0x0500;
        return JS_UNDEFINED;
    }
}

static const struct { const char *name; int value; }
gl_constants[] = {
    { "DEPTH_BUFFER_BIT", 0x0100 },
    { "STENCIL_BUFFER_BIT", 0x0400 },
    { "COLOR_BUFFER_BIT", 0x4000 },
    { "POINTS", 0 }, { "LINES", 1 }, { "LINE_LOOP", 2 },
    { "LINE_STRIP", 3 }, { "TRIANGLES", 4 },
    { "TRIANGLE_STRIP", 5 }, { "TRIANGLE_FAN", 6 },
    { "ZERO", 0 }, { "ONE", 1 },
    { "SRC_COLOR", 0x0300 }, { "ONE_MINUS_SRC_COLOR", 0x0301 },
    { "SRC_ALPHA", 0x0302 },
    { "ONE_MINUS_SRC_ALPHA", 0x0303 },
    { "DST_ALPHA", 0x0304 },
    { "ONE_MINUS_DST_ALPHA", 0x0305 },
    { "DST_COLOR", 0x0306 },
    { "ONE_MINUS_DST_COLOR", 0x0307 },
    { "SRC_ALPHA_SATURATE", 0x0308 },
    { "FUNC_ADD", 0x8006 }, { "FUNC_SUBTRACT", 0x8007 },
    { "FUNC_REVERSE_SUBTRACT", 0x800B },
    { "BLEND_EQUATION", 0x8009 },
    { "BLEND_EQUATION_RGB", 0x8009 },
    { "BLEND_EQUATION_ALPHA", 0x883D },
    { "BLEND_DST_RGB", 0x80C8 }, { "BLEND_SRC_RGB", 0x80C9 },
    { "BLEND_DST_ALPHA", 0x80CA },
    { "BLEND_SRC_ALPHA", 0x80CB },
    { "CONSTANT_COLOR", 0x8001 },
    { "ONE_MINUS_CONSTANT_COLOR", 0x8002 },
    { "CONSTANT_ALPHA", 0x8003 },
    { "ONE_MINUS_CONSTANT_ALPHA", 0x8004 },
    { "BLEND_COLOR", 0x8005 },
    { "ARRAY_BUFFER", 0x8892 },
    { "ELEMENT_ARRAY_BUFFER", 0x8893 },
    { "ARRAY_BUFFER_BINDING", 0x8894 },
    { "ELEMENT_ARRAY_BUFFER_BINDING", 0x8895 },
    { "STREAM_DRAW", 0x88E0 }, { "STATIC_DRAW", 0x88E4 },
    { "DYNAMIC_DRAW", 0x88E8 },
    { "BUFFER_SIZE", 0x8764 }, { "BUFFER_USAGE", 0x8765 },
    { "CURRENT_VERTEX_ATTRIB", 0x8626 },
    { "FRONT", 0x0404 }, { "BACK", 0x0405 },
    { "FRONT_AND_BACK", 0x0408 },
    { "CULL_FACE", 0x0B44 }, { "BLEND", 0x0BE2 },
    { "DITHER", 0x0BD0 }, { "STENCIL_TEST", 0x0B90 },
    { "DEPTH_TEST", 0x0B71 }, { "SCISSOR_TEST", 0x0C11 },
    { "POLYGON_OFFSET_FILL", 0x8037 },
    { "SAMPLE_ALPHA_TO_COVERAGE", 0x809E },
    { "SAMPLE_COVERAGE", 0x80A0 },
    { "NO_ERROR", 0 }, { "INVALID_ENUM", 0x0500 },
    { "INVALID_VALUE", 0x0501 },
    { "INVALID_OPERATION", 0x0502 },
    { "OUT_OF_MEMORY", 0x0505 },
    { "INVALID_FRAMEBUFFER_OPERATION", 0x0506 },
    { "CW", 0x0900 }, { "CCW", 0x0901 },
    { "LINE_WIDTH", 0x0B21 },
    { "ALIASED_POINT_SIZE_RANGE", 0x846D },
    { "ALIASED_LINE_WIDTH_RANGE", 0x846E },
    { "CULL_FACE_MODE", 0x0B45 },
    { "FRONT_FACE", 0x0B46 },
    { "DEPTH_RANGE", 0x0B70 }, { "DEPTH_WRITEMASK", 0x0B72 },
    { "DEPTH_CLEAR_VALUE", 0x0B73 },
    { "DEPTH_FUNC", 0x0B74 },
    { "STENCIL_CLEAR_VALUE", 0x0B91 },
    { "STENCIL_FUNC", 0x0B92 }, { "STENCIL_FAIL", 0x0B94 },
    { "STENCIL_PASS_DEPTH_FAIL", 0x0B95 },
    { "STENCIL_PASS_DEPTH_PASS", 0x0B96 },
    { "STENCIL_REF", 0x0B97 },
    { "STENCIL_VALUE_MASK", 0x0B93 },
    { "STENCIL_WRITEMASK", 0x0B98 },
    { "STENCIL_BACK_FUNC", 0x8800 },
    { "STENCIL_BACK_FAIL", 0x8801 },
    { "STENCIL_BACK_PASS_DEPTH_FAIL", 0x8802 },
    { "STENCIL_BACK_PASS_DEPTH_PASS", 0x8803 },
    { "STENCIL_BACK_REF", 0x8CA3 },
    { "STENCIL_BACK_VALUE_MASK", 0x8CA4 },
    { "STENCIL_BACK_WRITEMASK", 0x8CA5 },
    { "VIEWPORT", 0x0BA2 }, { "SCISSOR_BOX", 0x0C10 },
    { "COLOR_CLEAR_VALUE", 0x0C22 },
    { "COLOR_WRITEMASK", 0x0C23 },
    { "UNPACK_ALIGNMENT", 0x0CF5 },
    { "PACK_ALIGNMENT", 0x0D05 },
    { "MAX_TEXTURE_SIZE", 0x0D33 },
    { "MAX_VIEWPORT_DIMS", 0x0D3A },
    { "SUBPIXEL_BITS", 0x0D50 },
    { "RED_BITS", 0x0D52 }, { "GREEN_BITS", 0x0D53 },
    { "BLUE_BITS", 0x0D54 }, { "ALPHA_BITS", 0x0D55 },
    { "DEPTH_BITS", 0x0D56 }, { "STENCIL_BITS", 0x0D57 },
    { "POLYGON_OFFSET_UNITS", 0x2A00 },
    { "POLYGON_OFFSET_FACTOR", 0x8038 },
    { "TEXTURE_BINDING_2D", 0x8069 },
    { "SAMPLE_BUFFERS", 0x80A8 }, { "SAMPLES", 0x80A9 },
    { "SAMPLE_COVERAGE_VALUE", 0x80AA },
    { "SAMPLE_COVERAGE_INVERT", 0x80AB },
    { "NUM_COMPRESSED_TEXTURE_FORMATS", 0x86A2 },
    { "COMPRESSED_TEXTURE_FORMATS", 0x86A3 },
    { "DONT_CARE", 0x1100 }, { "FASTEST", 0x1101 },
    { "NICEST", 0x1102 },
    { "GENERATE_MIPMAP_HINT", 0x8192 },
    { "BYTE", 0x1400 }, { "UNSIGNED_BYTE", 0x1401 },
    { "SHORT", 0x1402 }, { "UNSIGNED_SHORT", 0x1403 },
    { "INT", 0x1404 }, { "UNSIGNED_INT", 0x1405 },
    { "FLOAT", 0x1406 },
    { "DEPTH_COMPONENT", 0x1902 }, { "ALPHA", 0x1906 },
    { "RGB", 0x1907 }, { "RGBA", 0x1908 },
    { "LUMINANCE", 0x1909 }, { "LUMINANCE_ALPHA", 0x190A },
    { "UNSIGNED_SHORT_4_4_4_4", 0x8033 },
    { "UNSIGNED_SHORT_5_5_5_1", 0x8034 },
    { "UNSIGNED_SHORT_5_6_5", 0x8363 },
    { "FRAGMENT_SHADER", 0x8B30 },
    { "VERTEX_SHADER", 0x8B31 },
    { "MAX_VERTEX_ATTRIBS", 0x8869 },
    { "MAX_VERTEX_UNIFORM_VECTORS", 0x8DFB },
    { "MAX_VARYING_VECTORS", 0x8DFC },
    { "MAX_COMBINED_TEXTURE_IMAGE_UNITS", 0x8B4D },
    { "MAX_VERTEX_TEXTURE_IMAGE_UNITS", 0x8B4C },
    { "MAX_TEXTURE_IMAGE_UNITS", 0x8872 },
    { "MAX_FRAGMENT_UNIFORM_VECTORS", 0x8DFD },
    { "SHADER_TYPE", 0x8B4F }, { "DELETE_STATUS", 0x8B80 },
    { "LINK_STATUS", 0x8B82 },
    { "VALIDATE_STATUS", 0x8B83 },
    { "ATTACHED_SHADERS", 0x8B85 },
    { "ACTIVE_UNIFORMS", 0x8B86 },
    { "ACTIVE_ATTRIBUTES", 0x8B89 },
    { "SHADING_LANGUAGE_VERSION", 0x8B8C },
    { "CURRENT_PROGRAM", 0x8B8D },
    { "NEVER", 0x0200 }, { "LESS", 0x0201 },
    { "EQUAL", 0x0202 }, { "LEQUAL", 0x0203 },
    { "GREATER", 0x0204 }, { "NOTEQUAL", 0x0205 },
    { "GEQUAL", 0x0206 }, { "ALWAYS", 0x0207 },
    { "KEEP", 0x1E00 }, { "REPLACE", 0x1E01 },
    { "INCR", 0x1E02 }, { "DECR", 0x1E03 },
    { "INVERT", 0x150A }, { "INCR_WRAP", 0x8507 },
    { "DECR_WRAP", 0x8508 },
    { "VENDOR", 0x1F00 }, { "RENDERER", 0x1F01 },
    { "VERSION", 0x1F02 },
    { "NEAREST", 0x2600 }, { "LINEAR", 0x2601 },
    { "NEAREST_MIPMAP_NEAREST", 0x2700 },
    { "LINEAR_MIPMAP_NEAREST", 0x2701 },
    { "NEAREST_MIPMAP_LINEAR", 0x2702 },
    { "LINEAR_MIPMAP_LINEAR", 0x2703 },
    { "TEXTURE_MAG_FILTER", 0x2800 },
    { "TEXTURE_MIN_FILTER", 0x2801 },
    { "TEXTURE_WRAP_S", 0x2802 },
    { "TEXTURE_WRAP_T", 0x2803 },
    { "TEXTURE_2D", 0x0DE1 }, { "TEXTURE", 0x1702 },
    { "TEXTURE_CUBE_MAP", 0x8513 },
    { "TEXTURE_BINDING_CUBE_MAP", 0x8514 },
    { "TEXTURE_CUBE_MAP_POSITIVE_X", 0x8515 },
    { "TEXTURE_CUBE_MAP_NEGATIVE_X", 0x8516 },
    { "TEXTURE_CUBE_MAP_POSITIVE_Y", 0x8517 },
    { "TEXTURE_CUBE_MAP_NEGATIVE_Y", 0x8518 },
    { "TEXTURE_CUBE_MAP_POSITIVE_Z", 0x8519 },
    { "TEXTURE_CUBE_MAP_NEGATIVE_Z", 0x851A },
    { "MAX_CUBE_MAP_TEXTURE_SIZE", 0x851C },
    { "TEXTURE0", 0x84C0 }, { "TEXTURE1", 0x84C1 },
    { "TEXTURE2", 0x84C2 }, { "TEXTURE3", 0x84C3 },
    { "TEXTURE4", 0x84C4 }, { "TEXTURE5", 0x84C5 },
    { "TEXTURE6", 0x84C6 }, { "TEXTURE7", 0x84C7 },
    { "TEXTURE8", 0x84C8 }, { "TEXTURE9", 0x84C9 },
    { "TEXTURE10", 0x84CA }, { "TEXTURE11", 0x84CB },
    { "TEXTURE12", 0x84CC }, { "TEXTURE13", 0x84CD },
    { "TEXTURE14", 0x84CE }, { "TEXTURE15", 0x84CF },
    { "TEXTURE16", 0x84D0 }, { "TEXTURE17", 0x84D1 },
    { "TEXTURE18", 0x84D2 }, { "TEXTURE19", 0x84D3 },
    { "TEXTURE20", 0x84D4 }, { "TEXTURE21", 0x84D5 },
    { "TEXTURE22", 0x84D6 }, { "TEXTURE23", 0x84D7 },
    { "TEXTURE24", 0x84D8 }, { "TEXTURE25", 0x84D9 },
    { "TEXTURE26", 0x84DA }, { "TEXTURE27", 0x84DB },
    { "TEXTURE28", 0x84DC }, { "TEXTURE29", 0x84DD },
    { "TEXTURE30", 0x84DE }, { "TEXTURE31", 0x84DF },
    { "ACTIVE_TEXTURE", 0x84E0 },
    { "REPEAT", 0x2901 }, { "CLAMP_TO_EDGE", 0x812F },
    { "MIRRORED_REPEAT", 0x8370 },
    { "FLOAT_VEC2", 0x8B50 }, { "FLOAT_VEC3", 0x8B51 },
    { "FLOAT_VEC4", 0x8B52 }, { "INT_VEC2", 0x8B53 },
    { "INT_VEC3", 0x8B54 }, { "INT_VEC4", 0x8B55 },
    { "BOOL", 0x8B56 }, { "BOOL_VEC2", 0x8B57 },
    { "BOOL_VEC3", 0x8B58 }, { "BOOL_VEC4", 0x8B59 },
    { "FLOAT_MAT2", 0x8B5A }, { "FLOAT_MAT3", 0x8B5B },
    { "FLOAT_MAT4", 0x8B5C },
    { "SAMPLER_2D", 0x8B5E }, { "SAMPLER_CUBE", 0x8B60 },
    { "VERTEX_ATTRIB_ARRAY_ENABLED", 0x8622 },
    { "VERTEX_ATTRIB_ARRAY_SIZE", 0x8623 },
    { "VERTEX_ATTRIB_ARRAY_STRIDE", 0x8624 },
    { "VERTEX_ATTRIB_ARRAY_TYPE", 0x8625 },
    { "VERTEX_ATTRIB_ARRAY_NORMALIZED", 0x886A },
    { "VERTEX_ATTRIB_ARRAY_POINTER", 0x8645 },
    { "VERTEX_ATTRIB_ARRAY_BUFFER_BINDING", 0x889F },
    { "IMPLEMENTATION_COLOR_READ_TYPE", 0x8B9A },
    { "IMPLEMENTATION_COLOR_READ_FORMAT", 0x8B9B },
    { "COMPILE_STATUS", 0x8B81 },
    { "LOW_FLOAT", 0x8DF0 }, { "MEDIUM_FLOAT", 0x8DF1 },
    { "HIGH_FLOAT", 0x8DF2 }, { "LOW_INT", 0x8DF3 },
    { "MEDIUM_INT", 0x8DF4 }, { "HIGH_INT", 0x8DF5 },
    { "FRAMEBUFFER", 0x8D40 }, { "RENDERBUFFER", 0x8D41 },
    { "RGBA4", 0x8056 }, { "RGB5_A1", 0x8057 },
    { "RGB565", 0x8D62 }, { "DEPTH_COMPONENT16", 0x81A5 },
    { "STENCIL_INDEX8", 0x8D48 },
    { "DEPTH_STENCIL", 0x84F9 },
    { "RENDERBUFFER_WIDTH", 0x8D42 },
    { "RENDERBUFFER_HEIGHT", 0x8D43 },
    { "RENDERBUFFER_INTERNAL_FORMAT", 0x8D44 },
    { "RENDERBUFFER_RED_SIZE", 0x8D50 },
    { "RENDERBUFFER_GREEN_SIZE", 0x8D51 },
    { "RENDERBUFFER_BLUE_SIZE", 0x8D52 },
    { "RENDERBUFFER_ALPHA_SIZE", 0x8D53 },
    { "RENDERBUFFER_DEPTH_SIZE", 0x8D54 },
    { "RENDERBUFFER_STENCIL_SIZE", 0x8D55 },
    { "FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE", 0x8CD0 },
    { "FRAMEBUFFER_ATTACHMENT_OBJECT_NAME", 0x8CD1 },
    { "FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL", 0x8CD2 },
    { "FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE",
      0x8CD3 },
    { "COLOR_ATTACHMENT0", 0x8CE0 },
    { "DEPTH_ATTACHMENT", 0x8D00 },
    { "STENCIL_ATTACHMENT", 0x8D20 },
    { "DEPTH_STENCIL_ATTACHMENT", 0x821A },
    { "NONE", 0 },
    { "FRAMEBUFFER_COMPLETE", 0x8CD5 },
    { "FRAMEBUFFER_INCOMPLETE_ATTACHMENT", 0x8CD6 },
    { "FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT", 0x8CD7 },
    { "FRAMEBUFFER_INCOMPLETE_DIMENSIONS", 0x8CD9 },
    { "FRAMEBUFFER_UNSUPPORTED", 0x8CDD },
    { "FRAMEBUFFER_BINDING", 0x8CA6 },
    { "RENDERBUFFER_BINDING", 0x8CA7 },
    { "MAX_RENDERBUFFER_SIZE", 0x84E8 },
    { "INVALID_FRAMEBUFFER_OPERATION", 0x0506 },
    { "UNPACK_FLIP_Y_WEBGL", 0x9240 },
    { "UNPACK_PREMULTIPLY_ALPHA_WEBGL", 0x9241 },
    { "CONTEXT_LOST_WEBGL", 0x9242 },
    { "UNPACK_COLORSPACE_CONVERSION_WEBGL", 0x9243 },
    { "BROWSER_DEFAULT_WEBGL", 0x9244 },
    { 0, 0 }
};

/* WebGL2-only constants (installed on the webgl2
   prototype only) */
static const struct { const char *name; int value; }
gl_constants2[] = {
    { "READ_BUFFER", 0x0C02 },
    { "UNPACK_ROW_LENGTH", 0x0CF2 },
    { "UNPACK_SKIP_ROWS", 0x0CF3 },
    { "UNPACK_SKIP_PIXELS", 0x0CF4 },
    { "PACK_ROW_LENGTH", 0x0D02 },
    { "PACK_SKIP_ROWS", 0x0D03 },
    { "PACK_SKIP_PIXELS", 0x0D04 },
    { "COLOR", 0x1800 }, { "DEPTH", 0x1801 },
    { "STENCIL", 0x1802 },
    { "RED", 0x1903 }, { "RGB8", 0x8051 },
    { "RGBA8", 0x8058 }, { "RGB10_A2", 0x8059 },
    { "TEXTURE_BINDING_3D", 0x806A },
    { "UNPACK_SKIP_IMAGES", 0x806D },
    { "UNPACK_IMAGE_HEIGHT", 0x806E },
    { "TEXTURE_3D", 0x806F },
    { "TEXTURE_WRAP_R", 0x8072 },
    { "MAX_3D_TEXTURE_SIZE", 0x8073 },
    { "UNSIGNED_INT_2_10_10_10_REV", 0x8368 },
    { "MAX_ELEMENTS_VERTICES", 0x80E8 },
    { "MAX_ELEMENTS_INDICES", 0x80E9 },
    { "TEXTURE_MIN_LOD", 0x813A },
    { "TEXTURE_MAX_LOD", 0x813B },
    { "TEXTURE_BASE_LEVEL", 0x813C },
    { "TEXTURE_MAX_LEVEL", 0x813D },
    { "MIN", 0x8007 }, { "MAX", 0x8008 },
    { "DEPTH_COMPONENT24", 0x81A6 },
    { "MAX_TEXTURE_LOD_BIAS", 0x84FD },
    { "TEXTURE_COMPARE_MODE", 0x884C },
    { "TEXTURE_COMPARE_FUNC", 0x884D },
    { "CURRENT_QUERY", 0x8865 },
    { "QUERY_RESULT", 0x8866 },
    { "QUERY_RESULT_AVAILABLE", 0x8867 },
    { "STREAM_READ", 0x88E1 }, { "STREAM_COPY", 0x88E2 },
    { "STATIC_READ", 0x88E5 }, { "STATIC_COPY", 0x88E6 },
    { "DYNAMIC_READ", 0x88E9 }, { "DYNAMIC_COPY", 0x88EA },
    { "MAX_DRAW_BUFFERS", 0x8824 },
    { "DRAW_BUFFER0", 0x8825 }, { "DRAW_BUFFER1", 0x8826 },
    { "DRAW_BUFFER2", 0x8827 }, { "DRAW_BUFFER3", 0x8828 },
    { "DRAW_BUFFER4", 0x8829 }, { "DRAW_BUFFER5", 0x882A },
    { "DRAW_BUFFER6", 0x882B }, { "DRAW_BUFFER7", 0x882C },
    { "DRAW_BUFFER8", 0x882D }, { "DRAW_BUFFER9", 0x882E },
    { "DRAW_BUFFER10", 0x882F }, { "DRAW_BUFFER11", 0x8830 },
    { "DRAW_BUFFER12", 0x8831 }, { "DRAW_BUFFER13", 0x8832 },
    { "DRAW_BUFFER14", 0x8833 }, { "DRAW_BUFFER15", 0x8834 },
    { "MAX_FRAGMENT_UNIFORM_COMPONENTS", 0x8B49 },
    { "MAX_VERTEX_UNIFORM_COMPONENTS", 0x8B4A },
    { "SAMPLER_3D", 0x8B5F },
    { "SAMPLER_2D_SHADOW", 0x8B62 },
    { "FRAGMENT_SHADER_DERIVATIVE_HINT", 0x8B8B },
    { "PIXEL_PACK_BUFFER", 0x88EB },
    { "PIXEL_UNPACK_BUFFER", 0x88EC },
    { "PIXEL_PACK_BUFFER_BINDING", 0x88ED },
    { "PIXEL_UNPACK_BUFFER_BINDING", 0x88EF },
    { "FLOAT_MAT2x3", 0x8B65 }, { "FLOAT_MAT2x4", 0x8B66 },
    { "FLOAT_MAT3x2", 0x8B67 }, { "FLOAT_MAT3x4", 0x8B68 },
    { "FLOAT_MAT4x2", 0x8B69 }, { "FLOAT_MAT4x3", 0x8B6A },
    { "SRGB", 0x8C40 }, { "SRGB8", 0x8C41 },
    { "SRGB8_ALPHA8", 0x8C43 },
    { "COMPARE_REF_TO_TEXTURE", 0x884E },
    { "RGBA32F", 0x8814 }, { "RGB32F", 0x8815 },
    { "RGBA16F", 0x881A }, { "RGB16F", 0x881B },
    { "VERTEX_ATTRIB_ARRAY_INTEGER", 0x88FD },
    { "MAX_ARRAY_TEXTURE_LAYERS", 0x88FF },
    { "MIN_PROGRAM_TEXEL_OFFSET", 0x8904 },
    { "MAX_PROGRAM_TEXEL_OFFSET", 0x8905 },
    { "MAX_VARYING_COMPONENTS", 0x8B4B },
    { "TEXTURE_2D_ARRAY", 0x8C1A },
    { "TEXTURE_BINDING_2D_ARRAY", 0x8C1D },
    { "R11F_G11F_B10F", 0x8C3A },
    { "UNSIGNED_INT_10F_11F_11F_REV", 0x8C3B },
    { "RGB9_E5", 0x8C3D },
    { "UNSIGNED_INT_5_9_9_9_REV", 0x8C3E },
    { "TRANSFORM_FEEDBACK_BUFFER_MODE", 0x8C7F },
    { "MAX_TRANSFORM_FEEDBACK_SEPARATE_COMPONENTS",
      0x8C80 },
    { "TRANSFORM_FEEDBACK_VARYINGS", 0x8C83 },
    { "TRANSFORM_FEEDBACK_BUFFER_START", 0x8C84 },
    { "TRANSFORM_FEEDBACK_BUFFER_SIZE", 0x8C85 },
    { "TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN", 0x8C88 },
    { "RASTERIZER_DISCARD", 0x8C89 },
    { "MAX_TRANSFORM_FEEDBACK_INTERLEAVED_COMPONENTS",
      0x8C8A },
    { "MAX_TRANSFORM_FEEDBACK_SEPARATE_ATTRIBS", 0x8C8B },
    { "INTERLEAVED_ATTRIBS", 0x8C8C },
    { "SEPARATE_ATTRIBS", 0x8C8D },
    { "TRANSFORM_FEEDBACK_BUFFER", 0x8C8E },
    { "TRANSFORM_FEEDBACK_BUFFER_BINDING", 0x8C8F },
    { "RGBA32UI", 0x8D70 }, { "RGB32UI", 0x8D71 },
    { "RGBA16UI", 0x8D76 }, { "RGB16UI", 0x8D77 },
    { "RGBA8UI", 0x8D7C }, { "RGB8UI", 0x8D7D },
    { "RGBA32I", 0x8D82 }, { "RGB32I", 0x8D83 },
    { "RGBA16I", 0x8D88 }, { "RGB16I", 0x8D89 },
    { "RGBA8I", 0x8D8E }, { "RGB8I", 0x8D8F },
    { "RED_INTEGER", 0x8D94 }, { "RGB_INTEGER", 0x8D98 },
    { "RGBA_INTEGER", 0x8D99 },
    { "SAMPLER_2D_ARRAY", 0x8DC1 },
    { "SAMPLER_2D_ARRAY_SHADOW", 0x8DC4 },
    { "SAMPLER_CUBE_SHADOW", 0x8DC5 },
    { "UNSIGNED_INT_VEC2", 0x8DC6 },
    { "UNSIGNED_INT_VEC3", 0x8DC7 },
    { "UNSIGNED_INT_VEC4", 0x8DC8 },
    { "INT_SAMPLER_2D", 0x8DCA },
    { "INT_SAMPLER_3D", 0x8DCB },
    { "INT_SAMPLER_CUBE", 0x8DCC },
    { "INT_SAMPLER_2D_ARRAY", 0x8DCF },
    { "UNSIGNED_INT_SAMPLER_2D", 0x8DD2 },
    { "UNSIGNED_INT_SAMPLER_3D", 0x8DD3 },
    { "UNSIGNED_INT_SAMPLER_CUBE", 0x8DD4 },
    { "UNSIGNED_INT_SAMPLER_2D_ARRAY", 0x8DD7 },
    { "DEPTH_COMPONENT32F", 0x8CAC },
    { "DEPTH32F_STENCIL8", 0x8CAD },
    { "FLOAT_32_UNSIGNED_INT_24_8_REV", 0x8DAD },
    { "FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING", 0x8210 },
    { "FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE", 0x8211 },
    { "FRAMEBUFFER_ATTACHMENT_RED_SIZE", 0x8212 },
    { "FRAMEBUFFER_ATTACHMENT_GREEN_SIZE", 0x8213 },
    { "FRAMEBUFFER_ATTACHMENT_BLUE_SIZE", 0x8214 },
    { "FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE", 0x8215 },
    { "FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE", 0x8216 },
    { "FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE", 0x8217 },
    { "FRAMEBUFFER_DEFAULT", 0x8218 },
    { "DEPTH24_STENCIL8", 0x88F0 },
    { "UNSIGNED_INT_24_8", 0x84FA },
    { "DRAW_FRAMEBUFFER_BINDING", 0x8CA6 },
    { "READ_FRAMEBUFFER", 0x8CA8 },
    { "DRAW_FRAMEBUFFER", 0x8CA9 },
    { "READ_FRAMEBUFFER_BINDING", 0x8CAA },
    { "RENDERBUFFER_SAMPLES", 0x8CAB },
    { "FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER", 0x8CD4 },
    { "MAX_COLOR_ATTACHMENTS", 0x8CDF },
    { "COLOR_ATTACHMENT1", 0x8CE1 },
    { "COLOR_ATTACHMENT2", 0x8CE2 },
    { "COLOR_ATTACHMENT3", 0x8CE3 },
    { "COLOR_ATTACHMENT4", 0x8CE4 },
    { "COLOR_ATTACHMENT5", 0x8CE5 },
    { "COLOR_ATTACHMENT6", 0x8CE6 },
    { "COLOR_ATTACHMENT7", 0x8CE7 },
    { "COLOR_ATTACHMENT8", 0x8CE8 },
    { "COLOR_ATTACHMENT9", 0x8CE9 },
    { "COLOR_ATTACHMENT10", 0x8CEA },
    { "COLOR_ATTACHMENT11", 0x8CEB },
    { "COLOR_ATTACHMENT12", 0x8CEC },
    { "COLOR_ATTACHMENT13", 0x8CED },
    { "COLOR_ATTACHMENT14", 0x8CEE },
    { "COLOR_ATTACHMENT15", 0x8CEF },
    { "FRAMEBUFFER_INCOMPLETE_MULTISAMPLE", 0x8D56 },
    { "MAX_SAMPLES", 0x8D57 },
    { "HALF_FLOAT", 0x140B },
    { "RG", 0x8227 }, { "RG_INTEGER", 0x8228 },
    { "R8", 0x8229 }, { "RG8", 0x822B },
    { "R16F", 0x822D }, { "R32F", 0x822E },
    { "RG16F", 0x822F }, { "RG32F", 0x8230 },
    { "R8I", 0x8231 }, { "R8UI", 0x8232 },
    { "R16I", 0x8233 }, { "R16UI", 0x8234 },
    { "R32I", 0x8235 }, { "R32UI", 0x8236 },
    { "RG8I", 0x8237 }, { "RG8UI", 0x8238 },
    { "RG16I", 0x8239 }, { "RG16UI", 0x823A },
    { "RG32I", 0x823B }, { "RG32UI", 0x823C },
    { "VERTEX_ARRAY_BINDING", 0x85B5 },
    { "R8_SNORM", 0x8F94 }, { "RG8_SNORM", 0x8F95 },
    { "RGB8_SNORM", 0x8F96 }, { "RGBA8_SNORM", 0x8F97 },
    { "RGB10_A2UI", 0x906F },
    { "TEXTURE_IMMUTABLE_FORMAT", 0x912F },
    { "MAX_ELEMENT_INDEX", 0x8D6B },
    { "TEXTURE_IMMUTABLE_LEVELS", 0x82DF },
    { "TIMEOUT_IGNORED", -1 },
    { "MAX_CLIENT_WAIT_TIMEOUT_WEBGL", 0x9247 },
    { "COPY_READ_BUFFER", 0x8F36 },
    { "COPY_WRITE_BUFFER", 0x8F37 },
    { "COPY_READ_BUFFER_BINDING", 0x8F36 },
    { "COPY_WRITE_BUFFER_BINDING", 0x8F37 },
    { "UNIFORM_BUFFER", 0x8A11 },
    { "UNIFORM_BUFFER_BINDING", 0x8A28 },
    { "UNIFORM_BUFFER_START", 0x8A29 },
    { "UNIFORM_BUFFER_SIZE", 0x8A2A },
    { "MAX_VERTEX_UNIFORM_BLOCKS", 0x8A2B },
    { "MAX_FRAGMENT_UNIFORM_BLOCKS", 0x8A2D },
    { "MAX_COMBINED_UNIFORM_BLOCKS", 0x8A2E },
    { "MAX_UNIFORM_BUFFER_BINDINGS", 0x8A2F },
    { "MAX_UNIFORM_BLOCK_SIZE", 0x8A30 },
    { "MAX_COMBINED_VERTEX_UNIFORM_COMPONENTS", 0x8A31 },
    { "MAX_COMBINED_FRAGMENT_UNIFORM_COMPONENTS",
      0x8A33 },
    { "UNIFORM_BUFFER_OFFSET_ALIGNMENT", 0x8A34 },
    { "ACTIVE_UNIFORM_BLOCKS", 0x8A36 },
    { "UNIFORM_TYPE", 0x8A37 }, { "UNIFORM_SIZE", 0x8A38 },
    { "UNIFORM_NAME_LENGTH", 0x8A39 },
    { "UNIFORM_BLOCK_INDEX", 0x8A3A },
    { "UNIFORM_OFFSET", 0x8A3B },
    { "UNIFORM_ARRAY_STRIDE", 0x8A3C },
    { "UNIFORM_MATRIX_STRIDE", 0x8A3D },
    { "UNIFORM_IS_ROW_MAJOR", 0x8A3E },
    { "UNIFORM_BLOCK_BINDING", 0x8A3F },
    { "UNIFORM_BLOCK_DATA_SIZE", 0x8A40 },
    { "UNIFORM_BLOCK_NAME_LENGTH", 0x8A41 },
    { "UNIFORM_BLOCK_ACTIVE_UNIFORMS", 0x8A42 },
    { "UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES", 0x8A43 },
    { "UNIFORM_BLOCK_REFERENCED_BY_VERTEX_SHADER",
      0x8A44 },
    { "UNIFORM_BLOCK_REFERENCED_BY_FRAGMENT_SHADER",
      0x8A45 },
    { "INVALID_INDEX", -1 },
    { "MAX_VERTEX_OUTPUT_COMPONENTS", 0x9122 },
    { "MAX_FRAGMENT_INPUT_COMPONENTS", 0x9125 },
    { "MAX_SERVER_WAIT_TIMEOUT", 0x9111 },
    { "OBJECT_TYPE", 0x9112 },
    { "SYNC_CONDITION", 0x9113 },
    { "SYNC_STATUS", 0x9114 },
    { "SYNC_FLAGS", 0x9115 },
    { "SYNC_FENCE", 0x9116 },
    { "SYNC_GPU_COMMANDS_COMPLETE", 0x9117 },
    { "UNSIGNALED", 0x9118 }, { "SIGNALED", 0x9119 },
    { "ALREADY_SIGNALED", 0x911A },
    { "TIMEOUT_EXPIRED", 0x911B },
    { "CONDITION_SATISFIED", 0x911C },
    { "WAIT_FAILED", 0x911D },
    { "SYNC_FLUSH_COMMANDS_BIT", 0x00000001 },
    { "VERTEX_ATTRIB_ARRAY_DIVISOR", 0x88FE },
    { "ANY_SAMPLES_PASSED", 0x8C2F },
    { "ANY_SAMPLES_PASSED_CONSERVATIVE", 0x8D6A },
    { "SAMPLER_BINDING", 0x8919 },
    { "INT_2_10_10_10_REV", 0x8D9F },
    { "TRANSFORM_FEEDBACK", 0x8E22 },
    { "TRANSFORM_FEEDBACK_PAUSED", 0x8E23 },
    { "TRANSFORM_FEEDBACK_ACTIVE", 0x8E24 },
    { "TRANSFORM_FEEDBACK_BINDING", 0x8E25 },
    { 0, 0 }
};

#define GL_M(name, len) \
    JS_CFUNC_MAGIC_DEF(#name, len, gl_js_method, GLM_##name)
static const JSCFunctionListEntry gl_js_proto_funcs[] = {
    GL_M(viewport, 4), GL_M(scissor, 4),
    GL_M(clearColor, 4), GL_M(clearDepth, 1),
    GL_M(clear, 1), GL_M(enable, 1), GL_M(disable, 1),
    GL_M(depthFunc, 1), GL_M(depthMask, 1),
    GL_M(colorMask, 4), GL_M(blendFunc, 2),
    GL_M(blendFuncSeparate, 4), GL_M(blendEquation, 1),
    GL_M(blendEquationSeparate, 2), GL_M(cullFace, 1),
    GL_M(frontFace, 1), GL_M(lineWidth, 1),
    GL_M(polygonOffset, 2), GL_M(pixelStorei, 2),
    GL_M(createBuffer, 0), GL_M(bindBuffer, 2),
    GL_M(bufferData, 3), GL_M(bufferSubData, 3),
    GL_M(deleteBuffer, 1), GL_M(isBuffer, 1),
    GL_M(createShader, 1), GL_M(shaderSource, 2),
    GL_M(compileShader, 1), GL_M(getShaderParameter, 2),
    GL_M(getShaderInfoLog, 1), GL_M(deleteShader, 1),
    GL_M(isShader, 1),
    GL_M(createProgram, 0), GL_M(attachShader, 2),
    GL_M(detachShader, 2), GL_M(linkProgram, 1),
    GL_M(useProgram, 1), GL_M(getProgramParameter, 2),
    GL_M(getProgramInfoLog, 1), GL_M(deleteProgram, 1),
    GL_M(isProgram, 1), GL_M(getAttribLocation, 2),
    GL_M(getUniformLocation, 2), GL_M(bindAttribLocation, 3),
    GL_M(enableVertexAttribArray, 1),
    GL_M(disableVertexAttribArray, 1),
    GL_M(vertexAttribPointer, 6),
    GL_M(vertexAttrib1f, 2), GL_M(vertexAttrib2f, 3),
    GL_M(vertexAttrib3f, 4), GL_M(vertexAttrib4f, 5),
    GL_M(vertexAttrib1fv, 2), GL_M(vertexAttrib2fv, 2),
    GL_M(vertexAttrib3fv, 2), GL_M(vertexAttrib4fv, 2),
    GL_M(getVertexAttrib, 2), GL_M(getVertexAttribOffset, 2),
    GL_M(uniform1f, 2), GL_M(uniform2f, 3),
    GL_M(uniform3f, 4), GL_M(uniform4f, 5),
    GL_M(uniform1i, 2), GL_M(uniform2i, 3),
    GL_M(uniform3i, 4), GL_M(uniform4i, 5),
    GL_M(uniform1fv, 2), GL_M(uniform2fv, 2),
    GL_M(uniform3fv, 2), GL_M(uniform4fv, 2),
    GL_M(uniform1iv, 2), GL_M(uniform2iv, 2),
    GL_M(uniform3iv, 2), GL_M(uniform4iv, 2),
    GL_M(uniformMatrix2fv, 3), GL_M(uniformMatrix3fv, 3),
    GL_M(uniformMatrix4fv, 3), GL_M(getUniform, 2),
    GL_M(createTexture, 0), GL_M(bindTexture, 2),
    GL_M(activeTexture, 1), GL_M(texImage2D, 9),
    GL_M(texSubImage2D, 9), GL_M(texParameteri, 3),
    GL_M(texParameterf, 3), GL_M(deleteTexture, 1),
    GL_M(isTexture, 1), GL_M(generateMipmap, 1),
    GL_M(createFramebuffer, 0), GL_M(bindFramebuffer, 2),
    GL_M(framebufferTexture2D, 5),
    GL_M(framebufferRenderbuffer, 4),
    GL_M(checkFramebufferStatus, 1),
    GL_M(deleteFramebuffer, 1), GL_M(isFramebuffer, 1),
    GL_M(createRenderbuffer, 0), GL_M(bindRenderbuffer, 2),
    GL_M(renderbufferStorage, 4), GL_M(deleteRenderbuffer, 1),
    GL_M(isRenderbuffer, 1),
    GL_M(drawArrays, 3), GL_M(drawElements, 4),
    GL_M(readPixels, 7), GL_M(getParameter, 1),
    GL_M(getError, 0), GL_M(isEnabled, 1),
    GL_M(getExtension, 1), GL_M(getSupportedExtensions, 0),
    GL_M(getContextAttributes, 0), GL_M(isContextLost, 0),
    GL_M(getActiveAttrib, 2), GL_M(getActiveUniform, 2),
    GL_M(getAttachedShaders, 1), GL_M(stencilFunc, 3),
    GL_M(stencilOp, 3), GL_M(stencilMask, 1),
    GL_M(clearStencil, 1), GL_M(sampleCoverage, 2),
    GL_M(hint, 2), GL_M(finish, 0), GL_M(flush, 0),
    GL_M(stencilFuncSeparate, 4),
    GL_M(stencilOpSeparate, 4),
    GL_M(stencilMaskSeparate, 2), GL_M(blendColor, 4),
    GL_M(getBufferParameter, 2), GL_M(getTexParameter, 2),
    GL_M(copyTexImage2D, 8), GL_M(copyTexSubImage2D, 8),
    GL_M(compressedTexImage2D, 7),
    GL_M(compressedTexSubImage2D, 9),
    GL_M(getFramebufferAttachmentParameter, 3),
    GL_M(getRenderbufferParameter, 2),
};
static const JSCFunctionListEntry gl_js_proto_funcs2[] = {
    GL_M(createVertexArray, 0), GL_M(bindVertexArray, 1),
    GL_M(deleteVertexArray, 1), GL_M(isVertexArray, 1),
    GL_M(drawArraysInstanced, 4),
    GL_M(drawElementsInstanced, 5),
    GL_M(drawRangeElements, 6),
    GL_M(vertexAttribDivisor, 2),
    GL_M(vertexAttribIPointer, 5),
    GL_M(vertexAttribI4i, 5), GL_M(vertexAttribI4ui, 5),
    GL_M(vertexAttribI4iv, 2), GL_M(vertexAttribI4uiv, 2),
    GL_M(uniform1ui, 2), GL_M(uniform2ui, 3),
    GL_M(uniform3ui, 4), GL_M(uniform4ui, 5),
    GL_M(uniform1uiv, 2), GL_M(uniform2uiv, 2),
    GL_M(uniform3uiv, 2), GL_M(uniform4uiv, 2),
    GL_M(uniformMatrix2x3fv, 3),
    GL_M(uniformMatrix3x2fv, 3),
    GL_M(uniformMatrix2x4fv, 3),
    GL_M(uniformMatrix4x2fv, 3),
    GL_M(uniformMatrix3x4fv, 3),
    GL_M(uniformMatrix4x3fv, 3),
    GL_M(bindBufferBase, 3), GL_M(bindBufferRange, 5),
    GL_M(getBufferSubData, 3), GL_M(copyBufferSubData, 5),
    GL_M(getUniformBlockIndex, 2),
    GL_M(uniformBlockBinding, 3),
    GL_M(getActiveUniformBlockParameter, 3),
    GL_M(getActiveUniformBlockName, 2),
    GL_M(getUniformIndices, 2), GL_M(getActiveUniforms, 3),
    GL_M(transformFeedbackVaryings, 3),
    GL_M(getTransformFeedbackVarying, 2),
    GL_M(beginTransformFeedback, 1),
    GL_M(endTransformFeedback, 0),
    GL_M(pauseTransformFeedback, 0),
    GL_M(resumeTransformFeedback, 0),
    GL_M(createTransformFeedback, 0),
    GL_M(bindTransformFeedback, 2),
    GL_M(deleteTransformFeedback, 1),
    GL_M(isTransformFeedback, 1),
    GL_M(drawBuffers, 1), GL_M(readBuffer, 1),
    GL_M(clearBufferfv, 3), GL_M(clearBufferiv, 3),
    GL_M(clearBufferuiv, 3), GL_M(clearBufferfi, 4),
    GL_M(blitFramebuffer, 10),
    GL_M(invalidateFramebuffer, 2),
    GL_M(invalidateSubFramebuffer, 6),
    GL_M(renderbufferStorageMultisample, 5),
    GL_M(getInternalformatParameter, 3),
    GL_M(texImage3D, 10), GL_M(texSubImage3D, 11),
    GL_M(texStorage2D, 5), GL_M(texStorage3D, 6),
    GL_M(copyTexSubImage3D, 9),
    GL_M(framebufferTextureLayer, 5),
    GL_M(createSampler, 0), GL_M(bindSampler, 2),
    GL_M(deleteSampler, 1), GL_M(isSampler, 1),
    GL_M(samplerParameteri, 3), GL_M(samplerParameterf, 3),
    GL_M(getSamplerParameter, 2),
    GL_M(createQuery, 0), GL_M(beginQuery, 2),
    GL_M(endQuery, 1), GL_M(deleteQuery, 1),
    GL_M(isQuery, 1), GL_M(getQuery, 2),
    GL_M(getQueryParameter, 2),
    GL_M(fenceSync, 2), GL_M(isSync, 1),
    GL_M(deleteSync, 1), GL_M(clientWaitSync, 4),
    GL_M(waitSync, 3), GL_M(getSyncParameter, 2),
    GL_M(getIndexedParameter, 2),
    GL_M(getFragDataLocation, 2),
    GL_M(blendFunci, 3), GL_M(blendEquationi, 2),
    GL_M(blendFuncSeparatei, 5),
    GL_M(blendEquationSeparatei, 3),
    GL_M(colorMaski, 5), GL_M(enablei, 2),
    GL_M(disablei, 2), GL_M(isEnabledi, 2),
    GL_M(depthRange, 2), GL_M(clearDepthf, 1),
};
#undef GL_M

static JSValue gl_js_canvas_get(JSContext *ctx,
                               JSValueConst t)
{
    (void)ctx;
    (void)t;
    return JS_UNDEFINED; /* replaced per-instance */
}
static JSValue gl_js_dim_get(JSContext *ctx, JSValueConst t,
                             int is_w)
{
    struct gl_ctx *c = gl_js_self(ctx, t);
    int w = 0, h = 0;
    if (!c)
        return JS_NewInt32(ctx, 0);
    dom_canvas_size(c->node, &w, &h);
    if (w != c->w || h != c->h)
        gl_ctx_resize(c, w, h);
    return JS_NewInt32(ctx, is_w ? c->w : c->h);
}
static JSValue gl_js_dbw_get(JSContext *ctx, JSValueConst t)
{
    return gl_js_dim_get(ctx, t, 1);
}
static JSValue gl_js_dbh_get(JSContext *ctx, JSValueConst t)
{
    return gl_js_dim_get(ctx, t, 0);
}

static JSValue gl_js_illegal_ctor(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
/* called from jsrun.c class installation */
static void gl_install_proto(JSContext *ctx, JSValue proto,
                             int is2)
{
    int i;
    static const JSCFunctionListEntry getters[] = {
        JS_CGETSET_DEF("drawingBufferWidth",
                       gl_js_dbw_get, 0),
        JS_CGETSET_DEF("drawingBufferHeight",
                       gl_js_dbh_get, 0),
    };
    JS_SetPropertyFunctionList(
        ctx, proto, gl_js_proto_funcs,
        (int)(sizeof gl_js_proto_funcs /
              sizeof gl_js_proto_funcs[0]));
    if (is2)
        JS_SetPropertyFunctionList(
            ctx, proto, gl_js_proto_funcs2,
            (int)(sizeof gl_js_proto_funcs2 /
                  sizeof gl_js_proto_funcs2[0]));
    for (i = 0; gl_constants[i].name; i++)
        JS_SetPropertyStr(
            ctx, proto, gl_constants[i].name,
            JS_NewInt32(ctx, gl_constants[i].value));
    if (is2)
        for (i = 0; gl_constants2[i].name; i++)
            JS_SetPropertyStr(
                ctx, proto, gl_constants2[i].name,
                JS_NewInt32(ctx, gl_constants2[i].value));
    JS_SetPropertyFunctionList(ctx, proto, getters, 2);
}
void webgl_install_classes(JSContext *ctx, JSRuntime *rt)
{
    JSClassDef def;
    JSValue proto, proto2, glob, ctor, ctor2;
    int i;
    static const char *obj_names[12] = {
        "WebGLBuffer", "WebGLShader", "WebGLProgram",
        "WebGLTexture", "WebGLFramebuffer",
        "WebGLRenderbuffer", "WebGLUniformLocation",
        "WebGLVertexArrayObject",
        "WebGLTransformFeedback", "WebGLQuery",
        "WebGLSampler", "WebGLSync"
    };
    glob = JS_GetGlobalObject(ctx);
    for (i = 0; i < 12; i++) {
        JS_NewClassID(&gl_js_obj_class[i]);
        memset(&def, 0, sizeof def);
        def.class_name = obj_names[i];
        JS_NewClass(rt, gl_js_obj_class[i], &def);
        JS_SetClassProto(ctx, gl_js_obj_class[i],
                         JS_NewObject(ctx));
    }
    JS_NewClassID(&gl_js_ctx_class);
    memset(&def, 0, sizeof def);
    def.class_name = "WebGLRenderingContext";
    JS_NewClass(rt, gl_js_ctx_class, &def);
    JS_NewClassID(&gl_js_ctx2_class);
    memset(&def, 0, sizeof def);
    def.class_name = "WebGL2RenderingContext";
    JS_NewClass(rt, gl_js_ctx2_class, &def);
    JS_NewClassID(&gl_js_ext_class);
    memset(&def, 0, sizeof def);
    def.class_name = "WebGLExtension";
    JS_NewClass(rt, gl_js_ext_class, &def);
    JS_SetClassProto(ctx, gl_js_ext_class,
                     JS_NewObject(ctx));
    proto = JS_NewObject(ctx);
    gl_install_proto(ctx, proto, 0);
    JS_SetClassProto(ctx, gl_js_ctx_class, proto);
    ctor = JS_NewCFunction2(ctx, gl_js_illegal_ctor,
                            "WebGLRenderingContext", 0,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, proto));
    JS_SetPropertyStr(ctx, glob, "WebGLRenderingContext",
                      ctor);
    proto2 = JS_NewObject(ctx);
    gl_install_proto(ctx, proto2, 1);
    JS_SetClassProto(ctx, gl_js_ctx2_class, proto2);
    ctor2 = JS_NewCFunction2(ctx, gl_js_illegal_ctor,
                             "WebGL2RenderingContext", 0,
                             JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor2, "prototype",
                      JS_DupValue(ctx, proto2));
    JS_SetPropertyStr(ctx, glob, "WebGL2RenderingContext",
                      ctor2);
    JS_FreeValue(ctx, glob);
}

static int gl_attr_bool(JSContext *ctx, JSValueConst attrs,
                        const char *name, int dflt)
{
    JSValue v;
    int r;
    if (JS_IsUndefined(attrs) || JS_IsNull(attrs))
        return dflt;
    v = JS_GetPropertyStr(ctx, attrs, name);
    if (JS_IsException(v) || JS_IsUndefined(v)) {
        JS_FreeValue(ctx, v);
        return dflt;
    }
    r = JS_ToBool(ctx, v) > 0;
    JS_FreeValue(ctx, v);
    return r;
}
/* getContext('webgl'|'webgl2'): canvas element value
   passed so ctx.canvas can point back. attrs may be
   undefined. antialias defaults OFF (stated deviation:
   2x supersampling is opt-in, software raster cost);
   preserveDrawingBuffer is always true (never auto-
   cleared, stated). */
JSValue webgl_get_context(JSContext *ctx, int node,
                          JSValueConst canvas_el,
                          JSValueConst attrs, int is2)
{
    int i, w = 0, h = 0;
    struct gl_ctx *c;
    JSValue o;
    char msg[96];
    for (i = 0; i < GL_MAXCTX; i++)
        if (gl_js_table[i].ctx && gl_js_table[i].node == node)
            return JS_DupValue(ctx, gl_js_table[i].val);
    dom_canvas_ensure(node);
    dom_canvas_size(node, &w, &h);
    c = gl_ctx_new(node, w, h);
    if (!c)
        return JS_NULL;
    c->is2 = is2;
    c->attr_alpha = gl_attr_bool(ctx, attrs, "alpha", 1);
    c->attr_depth = gl_attr_bool(ctx, attrs, "depth", 1);
    c->attr_stencil =
        gl_attr_bool(ctx, attrs, "stencil", 0);
    c->attr_antialias =
        gl_attr_bool(ctx, attrs, "antialias", 0);
    c->attr_premult = gl_attr_bool(
        ctx, attrs, "premultipliedAlpha", 1);
    c->attr_preserve = 1;
    c->ss = c->attr_antialias ? 2 : 1;
    gl_ctx_alloc_default(c);
    o = JS_NewObjectClass(
        ctx, is2 ? gl_js_ctx2_class : gl_js_ctx_class);
    if (JS_IsException(o)) {
        gl_ctx_free(c);
        return o;
    }
    JS_SetOpaque(o, c);
    JS_SetPropertyStr(ctx, o, "canvas",
                      JS_DupValue(ctx, canvas_el));
    for (i = 0; i < GL_MAXCTX; i++)
        if (!gl_js_table[i].ctx) {
            gl_js_table[i].node = node;
            gl_js_table[i].val = JS_DupValue(ctx, o);
            gl_js_table[i].ctx = c;
            break;
        }
    snprintf(msg, sizeof msg,
             "UI WEBGL%s node=%d w=%d h=%d aa=%d st=%d",
             is2 ? "2" : "", node, c->w, c->h,
             c->attr_antialias, c->attr_stencil);
    js_host_marker(msg);
    return o;
}
/* 0 = no GL context on node, 1 = webgl, 2 = webgl2 */
int webgl_context_kind(int node)
{
    int i;
    for (i = 0; i < GL_MAXCTX; i++)
        if (gl_js_table[i].ctx && gl_js_table[i].node == node)
            return gl_js_table[i].ctx->is2 ? 2 : 1;
    return 0;
}

int webgl_has_context(int node)
{
    int i;
    for (i = 0; i < GL_MAXCTX; i++)
        if (gl_js_table[i].ctx && gl_js_table[i].node == node)
            return 1;
    return 0;
}
/* page teardown: free all GL contexts of the page */
void webgl_end_page(JSContext *ctx)
{
    int i;
    for (i = 0; i < GL_MAXCTX; i++) {
        if (gl_js_table[i].ctx) {
            if (ctx)
                JS_FreeValue(ctx, gl_js_table[i].val);
            gl_ctx_free(gl_js_table[i].ctx);
            gl_js_table[i].ctx = 0;
            gl_js_table[i].node = -1;
        }
    }
}
/* XR-S1: XRWebGLLayer backing store.  Allocate a real
   framebuffer with RGBA8 colour + DEPTH24 renderbuffers
   at w x h; the page binds it through the ordinary
   WebGL API (layer.framebuffer).  Returns the
   WebGLFramebuffer JS object, or JS_NULL. */
JSValue webgl_xr_create_layer_fbo(JSContext *ctx,
                                  JSValueConst gl,
                                  int w, int h)
{
    struct gl_ctx *c = gl_js_self(ctx, gl);
    int fbo, crb, drb;
    if (!c || w < 1 || h < 1 || w > 1024 || h > 1024)
        return JS_NULL;
    fbo = gl_alloc_obj((int *)c->fbos,
                       (int)sizeof(struct gl_fbo));
    crb = gl_alloc_obj((int *)c->rbs,
                       (int)sizeof(struct gl_rb));
    if (fbo < 0 || crb < 0)
        return JS_NULL;
    c->rbs[crb].used = 1;
    gl_rb_storage(c, &c->rbs[crb], 0, 0x8058, w, h);
    if (!c->rbs[crb].color) {
        c->rbs[crb].used = 0;
        return JS_NULL;
    }
    drb = gl_alloc_obj((int *)c->rbs,
                       (int)sizeof(struct gl_rb));
    if (drb >= 0) {
        c->rbs[drb].used = 1;
        gl_rb_storage(c, &c->rbs[drb], 0, 0x81A6, w, h);
        if (!c->rbs[drb].depth) {
            c->rbs[drb].used = 0;
            drb = -1;
        }
    }
    memset(&c->fbos[fbo], 0, sizeof(struct gl_fbo));
    c->fbos[fbo].used = 1;
    c->fbos[fbo].draw_buffers[0] = 0;
    c->fbos[fbo].draw_buffers[1] =
        c->fbos[fbo].draw_buffers[2] =
            c->fbos[fbo].draw_buffers[3] = -1;
    c->fbos[fbo].read_buffer = 0;
    c->fbos[fbo].color[0].kind = 2;
    c->fbos[fbo].color[0].idx = crb;
    if (drb >= 0) {
        c->fbos[fbo].depth.kind = 2;
        c->fbos[fbo].depth.idx = drb;
    }
    return gl_js_wrap(ctx, GLO_FBO, fbo);
}
/* XR-S1: composite the layer framebuffer onto the
   canvas default framebuffer (nearest-neighbour when
   sizes differ) and present.  Row 0 is bottom in both
   stores, so no flip is needed here; gl_present flips
   into the canvas surface as usual. */
int webgl_xr_composite(JSContext *ctx, JSValueConst gl,
                       JSValueConst fbo_val)
{
    struct gl_ctx *c = gl_js_self(ctx, gl);
    int fbo = gl_js_unwrap(ctx, fbo_val, GLO_FBO);
    struct gl_rb *rb;
    int dw, dh, x, y;
    if (!c || fbo < 0 || fbo >= GL_MAXOBJ ||
        !c->fbos[fbo].used || !c->color)
        return 0;
    if (c->fbos[fbo].color[0].kind != 2)
        return 0;
    rb = &c->rbs[c->fbos[fbo].color[0].idx];
    if (!rb->used || !rb->color || rb->w < 1 || rb->h < 1)
        return 0;
    dw = c->w * c->ss;
    dh = c->h * c->ss;
    for (y = 0; y < dh; y++) {
        int sy = y * rb->h / dh;
        for (x = 0; x < dw; x++) {
            int sx = x * rb->w / dw;
            memcpy(c->color + ((size_t)y * dw + x) * 4,
                   rb->color + ((size_t)sy * rb->w + sx) * 4,
                   4);
        }
    }
    gl_present(c);
    return 1;
}
/* TAB-S2 live blob: the small table above (8 entries) */
void *webgl_live_table(int *size)
{
    *size = (int)sizeof gl_js_table;
    return gl_js_table;
}
