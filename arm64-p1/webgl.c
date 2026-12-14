/* webgl.c — WEBGL-S1: WebGL 1.0 software subset for the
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
 *  - no antialiasing (single sample), no stencil
 *    (stencil buffer requests are accepted, stencil
 *    ops are no-ops returning pass - stated), no
 *    extensions (getExtension returns null),
 *    preserveDrawingBuffer is honoured by simply
 *    never auto-clearing (the buffer persists until
 *    the page ends or the canvas resizes).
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
   shape: 0 scalar 1 vec2 2 vec3 3 vec4 4 mat2 5 mat3
          6 mat4 ; arrays carry a length separately */
#define GT_VOID 0
#define GT_BOOL 1
#define GT_INT 2
#define GT_FLOAT 3
#define GT_SAMP 4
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
    static const char *names[] = {
        "void", "bool", "int", "float", "sampler2D",
        "?", "bvec2", "ivec2", "vec2", "?",
        "?", "bvec3", "ivec3", "vec3", "?",
        "?", "bvec4", "ivec4", "vec4", "?",
        "?", "?", "?", "mat2", "?",
        "?", "?", "?", "mat3", "?",
        "?", "?", "?", "mat4", "?"
    };
    if (t < 0 || t > 34)
        return "?";
    return names[t];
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
    TK_QUESTION, TK_COLON, TK_INC, TK_DEC
};
struct gl_tok {
    int kind;
    char text[64];
    double fval;
    long ival;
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
   #-lines. Returns malloc'd source or NULL on error. */
static char *gl_preprocess(const char *src, char *err,
                           int errcap)
{
    struct gl_lex L;
    size_t cap = strlen(src) * 2 + 1024, len = 0;
    char *out = (char *)malloc(cap);
    const char *p = src;
    int line = 1;
    if (!out)
        return 0;
    memset(&L, 0, sizeof L);
    while (*p) {
        if (*p == '#' && (p == src || p[-1] == '\n')) {
            const char *e = p;
            char buf[512];
            int n = 0;
            while (*e && *e != '\n' && n < 500)
                buf[n++] = *e++;
            buf[n] = 0;
            if (strncmp(buf, "#version", 8) == 0) {
                if (!strstr(buf, "100")) {
                    gl_err_set(err, errcap,
                               "only GLSL ES 1.00 "
                               "(#version 100) supported",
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
            { "(", TK_LPAREN }, { ")", TK_RPAREN },
            { "{", TK_LBRACE }, { "}", TK_RBRACE },
            { "[", TK_LBRACK }, { "]", TK_RBRACK },
            { ";", TK_SEMI }, { ",", TK_COMMA },
            { ".", TK_DOT }, { "+", TK_PLUS },
            { "-", TK_MINUS }, { "*", TK_STAR },
            { "/", TK_SLASH }, { "%", TK_PERCENT },
            { "=", TK_ASSIGN }, { "<", TK_LT },
            { ">", TK_GT }, { "!", TK_BANG },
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
    ND_DISCARD, ND_EXPRSTMT, ND_EMPTY, ND_POSTINC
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
       SYM_UNIFORM, SYM_CONST };
struct gl_sym {
    char name[64];
    int type;
    int arrlen;      /* 0 = not array */
    int kind;        /* SYM_* */
    int slot;        /* base vec4 slot in frame/globals */
    int scope;       /* scope depth, -1 = global */
    int is_param;
    int param_dir;   /* 0 in 1 out 2 inout */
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
    OP_CVT,          /* imm: 0 to float 1 to int 2 to bool */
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
    BI_LENGTH, BI_DOT, BI_CROSS, BI_NORMALIZE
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
        "mediump", "lowp", "invariant", 0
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
                       ? GT(GT_INT, 0) : GT(GT_FLOAT, 0);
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
        { TK_EQ, TK_NE, 0 },
        { TK_LT, TK_GT, TK_LE, TK_GE, 0 },
        { TK_PLUS, TK_MINUS, 0 },
        { TK_STAR, TK_SLASH, TK_PERCENT, 0 }
    };
    struct gl_node *lhs;
    if (level >= 6)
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
        P->lex.tok.kind == TK_PERCENTEQ) {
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

static int gl_parse_toplevel(struct gl_parse *P)
{
    struct gl_shader *sh = P->sh;
    gl_nginits = 0;
    while (P->lex.tok.kind != TK_EOF && !P->ast->err[0]) {
        int kind = SYM_GLOBAL, is_const = 0;
        int type, line = P->lex.line;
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
            if (gl_tok_is(P, "const")) {
                is_const = 1;
                kind = SYM_CONST;
            } else if (gl_tok_is(P, "attribute"))
                kind = SYM_ATTR;
            else if (gl_tok_is(P, "varying"))
                kind = SYM_VARYING;
            else if (gl_tok_is(P, "uniform"))
                kind = SYM_UNIFORM;
            else if (gl_tok_is(P, "highp") ||
                     gl_tok_is(P, "mediump") ||
                     gl_tok_is(P, "lowp") ||
                     gl_tok_is(P, "invariant")) {
                /* accepted, ignored */
            } else
                break;
            gl_lex_next(&P->lex);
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
                if (type == GT(GT_SAMP, 0) && kind != SYM_UNIFORM) {
                    gl_perr(P, "sampler must be uniform");
                    return 0;
                }
                s = gl_add_sym(sh, name, type, arrlen, kind, -1);
                if (!s) {
                    gl_perr(P, "too many symbols");
                    return 0;
                }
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
    if (fb == GT_SAMP || tb == GT_SAMP) {
        gl_cg_err(G, nd, "cannot convert sampler");
        return slot;
    }
    t = gl_temp(G, 1);
    in = gl_emit(G, OP_CVT, t, slot, 0, 0);
    G->sh->code[in].imm[0] = tb == GT_FLOAT ? 0
                             : tb == GT_INT ? 1 : 2;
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
        case TK_SLASH: op = OP_DIV; break;
        case TK_PERCENT: op = OP_MOD; break;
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
    { 0, 0, 0, 0 }
};

static int gl_gen_call(struct gl_cg *G, struct gl_node *nd,
                       int *out_type, int *out_arr)
{
    int type, i;
    *out_arr = 0;
    if (gl_type_of_name(nd->name, &type))
        return gl_gen_ctor(G, nd, type, out_type);
    if (strcmp(nd->name, "texture2D") == 0 ||
        strcmp(nd->name, "texture2DProj") == 0) {
        struct gl_node *a0 = nd->a;
        struct gl_node *a1 = a0 ? a0->next : 0;
        int t0, t1, aa, s0, s1, t;
        if (!a0 || !a1) {
            gl_cg_err(G, nd, "texture2D needs 2 arguments");
            *out_type = GT(GT_FLOAT, 3);
            return gl_temp(G, 1);
        }
        s0 = gl_gen_expr(G, a0, &t0, &aa);
        s1 = gl_gen_expr(G, a1, &t1, &aa);
        if (t0 != GT(GT_SAMP, 0))
            gl_cg_err(G, nd, "texture2D first argument "
                      "must be sampler2D");
        t = gl_temp(G, 1);
        {
            int in = gl_emit(G, OP_TEX, t, s1, 0, 0);
            /* sampler slot recorded; resolved at draw
               time from the uniform value in that slot */
            G->sh->code[in].imm[0] = s0;
            G->sh->code[in].imm[1] =
                strcmp(nd->name, "texture2DProj") == 0;
        }
        *out_type = GT(GT_FLOAT, 3);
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
                    B->kind != 2 && B->kind != 3)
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
        else {
            int i, n = gt_nslots(at);
            for (i = 0; i < n; i++)
                gl_emit(G, OP_NEG, slot + i, s + i, 0, 0);
        }
        *out_type = nd->op == TK_BANG ? GT(GT_BOOL,
                                           GT_SHAPE(at))
                                      : at;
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
                int op = nd->op == TK_PLUSEQ ? OP_ADD
                         : nd->op == TK_MINUSEQ ? OP_SUB
                         : nd->op == TK_STAREQ ? OP_MUL
                         : nd->op == TK_SLASHEQ ? OP_DIV
                                                : OP_MOD;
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
    GL_GFCOLOR = 2,   /* gl_FragColor vec4 (FS) */
    GL_GFCOORD = 3,   /* gl_FragCoord vec4 (FS) */
    GL_GFRONT = 4,    /* gl_FrontFacing bool (FS) */
    GL_GPCOORD = 5,   /* gl_PointCoord vec2 (FS) */
    GL_GUSER = 6
};

static int gl_compile_shader(struct gl_shader *sh)
{
    struct gl_parse P;
    struct gl_cg G;
    char *src;
    int i, slot;
    sh->compiled = 0;
    sh->log[0] = 0;
    if (!sh->source) {
        snprintf(sh->log, sizeof sh->log,
                 "ERROR: no source");
        return 0;
    }
    src = gl_preprocess(sh->source, sh->log,
                        (int)sizeof sh->log);
    if (!src)
        return 0;
    sh->ast = (struct gl_ast *)calloc(1, sizeof(struct gl_ast));
    if (!sh->ast) {
        free(src);
        return 0;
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
        } bv[] = {
            { "gl_Position", GT(GT_FLOAT, 3), GL_GPOS, 1 },
            { "gl_PointSize", GT(GT_FLOAT, 0), GL_GPSIZE, 1 },
            { "gl_FragColor", GT(GT_FLOAT, 3), GL_GFCOLOR, 0 },
            { "gl_FragCoord", GT(GT_FLOAT, 3), GL_GFCOORD, 0 },
            { "gl_FrontFacing", GT(GT_BOOL, 0), GL_GFRONT, 0 },
            { "gl_PointCoord", GT(GT_FLOAT, 1), GL_GPCOORD, 0 },
            { 0, 0, 0, 0 }
        };
        for (i = 0; bv[i].n; i++) {
            struct gl_sym *s;
            if (bv[i].vs != sh->is_vertex)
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
        return 0;
    }
    free(src);
    /* layout user globals */
    slot = GL_GUSER;
    sh->nattr = sh->nvarying = sh->nuniform = 0;
    for (i = 0; i < sh->nsyms; i++) {
        struct gl_sym *s = &sh->syms[i];
        if (s->scope >= 0 || s->slot >= 0)
            continue;
        s->slot = slot;
        slot += gl_type_slots(s);
        if (s->kind == SYM_ATTR)
            sh->nattr++;
        else if (s->kind == SYM_VARYING)
            sh->nvarying++;
        else if (s->kind == SYM_UNIFORM)
            sh->nuniform++;
    }
    sh->nglobal_slots = slot;
    if (sh->nattr > 8) {
        snprintf(sh->log, sizeof sh->log,
                 "ERROR: too many attributes (cap 8)");
        return 0;
    }
    if (sh->nvarying > 8) {
        snprintf(sh->log, sizeof sh->log,
                 "ERROR: too many varyings (cap 8)");
        return 0;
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
            return 0;
        }
        if (main_fn->nparams != 0 ||
            main_fn->rettype != GT(GT_VOID, 0)) {
            snprintf(sh->log, sizeof sh->log,
                     "ERROR: main must be void main()");
            return 0;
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
        return 0;
    }
    sh->main_frame = gl_find_func(sh, "main")->frame_slots;
    sh->compiled = 1;
    return 1;
}

/* ---- VM ---- */
struct gl_vmctx {
    struct gl_shader *sh;
    float *globals;         /* nglobal_slots*4 */
    void *tex_user;
    /* sample texture unit at uv -> rgba */
    void (*sample)(void *user, int unit, float u, float v,
                   float out[4]);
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
            float u = a[0], v = a[1];
            if (in->imm[1] && a[3] != 0) {
                u /= a[3];
                v /= a[3];
            }
            if (vm->sample)
                vm->sample(vm->tex_user, unit, u, v, d);
            else
                for (i = 0; i < 4; i++) d[i] = 0;
            break;
        }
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
                    d[i] = (float)(int)a[i];
                else if (in->imm[0] == 2)
                    d[i] = a[i] != 0 ? 1 : 0;
                else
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
};
struct gl_texture {
    int used;
    int w, h;
    unsigned char *rgba;    /* row 0 = bottom (GL order) */
    int min_filter, mag_filter;
    int wrap_s, wrap_t;
    int complete;
};
struct gl_program {
    int used;
    int vs, fs;             /* shader object indices */
    int linked;
    char log[512];
    /* attrib locations: index into vs syms order */
    struct {
        char name[64];
        int vs_slot, type, arrlen;
    } attribs[8];
    int nattribs;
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
    } varyings[8];
    int nvaryings;
};
struct gl_fbo {
    int used;
    int color_tex;          /* texture index or -1 */
    int depth_rb;           /* renderbuffer index or -1 */
};
struct gl_rb {
    int used;
    int w, h;
    float *depth;
};
struct gl_attrib_state {
    int enabled;
    int buffer;
    int size;               /* components */
    int type;               /* GL_FLOAT etc */
    int normalized;
    int stride;
    int offset;
    float current[4];
};
struct gl_ctx {
    int node;               /* canvas node */
    int w, h;               /* drawing buffer */
    unsigned char *color;   /* RGBA, row0=bottom */
    float *depth;
    int viewport[4];
    int scissor[4];
    int scissor_test;
    float clear_color[4];
    float clear_depth;
    int depth_test, depth_func, depth_mask;
    int blend, blend_src, blend_dst;
    int blend_src_a, blend_dst_a;
    int blend_eq, blend_eq_a;
    int cull, cull_mode, front_face;
    float line_width;
    float polygon_offset_factor, polygon_offset_units;
    int polygon_offset_fill;
    int color_mask[4];
    int stencil_test;
    struct gl_buffer buffers[GL_MAXOBJ];
    struct gl_texture textures[GL_MAXOBJ];
    struct gl_shader *shaders[GL_MAXOBJ];
    struct gl_program programs[GL_MAXOBJ];
    struct gl_fbo fbos[GL_MAXOBJ];
    struct gl_rb rbs[GL_MAXOBJ];
    int bound_array_buffer;
    int bound_element_buffer;
    int active_unit;
    int bound_tex[8];
    int bound_fbo, bound_rb;
    int cur_program;
    struct gl_attrib_state attribs[8];
    int error;
    int unpack_flip_y;
    int unpack_premultiply;
    int pack_alignment;
    int unpack_alignment;
    float *vs_globals, *fs_globals;
    int vs_globals_cap, fs_globals_cap;
    float *regs;            /* VM scratch */
    unsigned long long stat_tris, stat_frags, stat_draws;
    char vendor[64];
};
#define GL_MAXCTX 8
static struct gl_ctx *gl_ctxs[GL_MAXCTX];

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
    c->color = (unsigned char *)calloc((size_t)w * h, 4);
    c->depth = (float *)malloc((size_t)w * h * sizeof(float));
    if (c->depth)
        for (i = 0; i < w * h; i++)
            c->depth[i] = 1.0f;
    c->viewport[2] = w;
    c->viewport[3] = h;
    c->scissor[2] = w;
    c->scissor[3] = h;
    c->clear_depth = 1.0f;
    c->depth_func = 0x0201; /* LESS */
    c->depth_mask = 1;
    c->blend_src = 1;       /* ONE */
    c->blend_dst = 0;       /* ZERO */
    c->blend_src_a = 1;
    c->blend_dst_a = 0;
    c->blend_eq = 0x8006;   /* FUNC_ADD */
    c->blend_eq_a = 0x8006;
    c->cull_mode = 0x0405;  /* BACK */
    c->front_face = 0x0901; /* CCW */
    c->line_width = 1;
    c->color_mask[0] = c->color_mask[1] =
        c->color_mask[2] = c->color_mask[3] = 1;
    c->bound_array_buffer = -1;
    c->bound_element_buffer = -1;
    for (i = 0; i < 8; i++) {
        c->bound_tex[i] = -1;
        c->attribs[i].buffer = -1;
        c->attribs[i].size = 4;
        c->attribs[i].type = 0x1406;
        c->attribs[i].current[3] = 1;
    }
    c->bound_fbo = -1;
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
    free(c->color);
    free(c->depth);
    c->w = w;
    c->h = h;
    c->color = (unsigned char *)calloc((size_t)w * h, 4);
    c->depth = (float *)malloc((size_t)w * h * sizeof(float));
    if (c->depth) {
        int i;
        for (i = 0; i < w * h; i++)
            c->depth[i] = 1.0f;
    }
    c->viewport[0] = 0;
    c->viewport[1] = 0;
    c->viewport[2] = w;
    c->viewport[3] = h;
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
        free(c->textures[i].rgba);
        free(c->rbs[i].depth);
        if (c->shaders[i]) {
            free(c->shaders[i]->source);
            free(c->shaders[i]->code);
            free(c->shaders[i]->ast);
            free(c->shaders[i]);
        }
    }
    free(c->color);
    free(c->depth);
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

/* current draw target */
struct gl_target {
    unsigned char *color;
    float *depth;
    int w, h;
    int is_fbo;
};
static int gl_get_target(struct gl_ctx *c,
                         struct gl_target *t)
{
    if (c->bound_fbo >= 0) {
        struct gl_fbo *f = &c->fbos[c->bound_fbo];
        if (f->color_tex < 0)
            return 0;
        {
            struct gl_texture *tx = &c->textures[f->color_tex];
            if (!tx->rgba)
                return 0;
            t->color = tx->rgba;
            t->w = tx->w;
            t->h = tx->h;
            t->is_fbo = 1;
            t->depth = 0;
            if (f->depth_rb >= 0)
                t->depth = c->rbs[f->depth_rb].depth;
            return 1;
        }
    }
    t->color = c->color;
    t->depth = c->depth;
    t->w = c->w;
    t->h = c->h;
    t->is_fbo = 0;
    return t->color != 0;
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
static void gl_sample_tex(struct gl_texture *tx, float u,
                          float v, float out[4])
{
    float x, y;
    int i;
    if (!tx || !tx->rgba || tx->w <= 0) {
        out[0] = out[1] = out[2] = 0;
        out[3] = 1;
        return;
    }
    u = gl_wrap_coord(u, tx->wrap_s);
    v = gl_wrap_coord(v, tx->wrap_t);
    if (tx->mag_filter == 0x2601 ||
        tx->min_filter == 0x2601) { /* LINEAR */
        float fx = u * tx->w - 0.5f;
        float fy = v * tx->h - 0.5f;
        int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
        float ax = fx - x0, ay = fy - y0;
        float acc[4] = { 0, 0, 0, 0 };
        int dx, dy;
        for (dy = 0; dy < 2; dy++)
            for (dx = 0; dx < 2; dx++) {
                int xx = x0 + dx, yy = y0 + dy;
                float wgt = (dx ? ax : 1 - ax) *
                            (dy ? ay : 1 - ay);
                const unsigned char *p;
                if (tx->wrap_s == 0x2901)
                    xx = ((xx % tx->w) + tx->w) % tx->w;
                else {
                    if (xx < 0) xx = 0;
                    if (xx >= tx->w) xx = tx->w - 1;
                }
                if (tx->wrap_t == 0x2901)
                    yy = ((yy % tx->h) + tx->h) % tx->h;
                else {
                    if (yy < 0) yy = 0;
                    if (yy >= tx->h) yy = tx->h - 1;
                }
                p = tx->rgba + ((size_t)yy * tx->w + xx) * 4;
                for (i = 0; i < 4; i++)
                    acc[i] += p[i] / 255.0f * wgt;
            }
        for (i = 0; i < 4; i++)
            out[i] = acc[i];
        return;
    }
    x = u * tx->w;
    y = v * tx->h;
    {
        int xi = (int)x, yi = (int)y;
        const unsigned char *p;
        if (xi >= tx->w) xi = tx->w - 1;
        if (yi >= tx->h) yi = tx->h - 1;
        if (xi < 0) xi = 0;
        if (yi < 0) yi = 0;
        p = tx->rgba + ((size_t)yi * tx->w + xi) * 4;
        for (i = 0; i < 4; i++)
            out[i] = p[i] / 255.0f;
    }
}
static void gl_vm_sample(void *user, int unit, float u,
                         float v, float out[4])
{
    struct gl_ctx *c = (struct gl_ctx *)user;
    if (unit < 0 || unit >= 8 || c->bound_tex[unit] < 0) {
        out[0] = out[1] = out[2] = 0;
        out[3] = 1;
        return;
    }
    gl_sample_tex(&c->textures[c->bound_tex[unit]], u, v, out);
}

/* ---- rasterizer ---- */
struct gl_vertex {
    float clip[4];
    float psize;
    float vary[8][4];
};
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
    default:
        return 0;
    }
}
static int gl_type_size(int type)
{
    switch (type) {
    case 0x1406: return 4;
    case 0x1403: case 0x1402: return 2;
    default: return 1;
    }
}

/* prepare globals for a draw: zero, init block, uniforms */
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
}

static void gl_run_vertex(struct gl_ctx *c,
                          struct gl_program *prog,
                          struct gl_shader *vs, int index,
                          struct gl_vertex *out)
{
    struct gl_vmctx vm;
    int i, j;
    /* attribs */
    for (i = 0; i < prog->nattribs; i++) {
        float *dst = c->vs_globals +
                     prog->attribs[i].vs_slot * 4;
        struct gl_attrib_state *as = &c->attribs[i];
        dst[0] = dst[1] = dst[2] = 0;
        dst[3] = 1;
        if (as->enabled && as->buffer >= 0) {
            struct gl_buffer *buf = &c->buffers[as->buffer];
            int stride = as->stride ? as->stride
                         : as->size * gl_type_size(as->type);
            int off = as->offset + index * stride;
            for (j = 0; j < as->size && j < 4; j++) {
                int o = off + j * gl_type_size(as->type);
                if (buf->data && o + gl_type_size(as->type) <=
                                     buf->size)
                    dst[j] = gl_read_attrib_comp(
                        buf->data + o, as->type,
                        as->normalized);
            }
        } else {
            for (j = 0; j < 4; j++)
                dst[j] = as->current[j];
        }
    }
    /* defaults */
    c->vs_globals[GL_GPOS * 4 + 3] = 1;
    c->vs_globals[GL_GPSIZE * 4] = 1;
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

/* fragment: returns 1 if written */
static int gl_run_fragment(struct gl_ctx *c,
                           struct gl_program *prog,
                           struct gl_shader *fs,
                           struct gl_target *tgt,
                           int px, int py, float depth,
                           float vary[8][4], int front,
                           float pcoord[2])
{
    struct gl_vmctx vm;
    float *fc;
    int i, j;
    unsigned char *dst;
    float src[4], dstf[4];
    /* scissor */
    if (c->scissor_test) {
        if (px < c->scissor[0] ||
            px >= c->scissor[0] + c->scissor[2] ||
            py < c->scissor[1] ||
            py >= c->scissor[1] + c->scissor[3])
            return 0;
    }
    if (px < 0 || py < 0 || px >= tgt->w || py >= tgt->h)
        return 0;
    /* depth test */
    if (tgt->depth && c->depth_test) {
        float cur = tgt->depth[(size_t)py * tgt->w + px];
        int pass;
        switch (c->depth_func) {
        case 0x0200: pass = 0; break;          /* NEVER */
        case 0x0201: pass = depth < cur; break;/* LESS */
        case 0x0202: pass = depth == cur; break;
        case 0x0203: pass = depth <= cur; break;
        case 0x0204: pass = depth > cur; break;
        case 0x0205: pass = depth != cur; break;
        case 0x0206: pass = depth >= cur; break;
        default: pass = 1; break;              /* ALWAYS */
        }
        if (!pass)
            return 0;
    }
    for (i = 0; i < prog->nvaryings; i++) {
        float *dstv = c->fs_globals +
                      prog->varyings[i].fs_slot * 4;
        for (j = 0; j < 4; j++)
            dstv[j] = vary[i][j];
    }
    fc = c->fs_globals + GL_GFCOORD * 4;
    fc[0] = px + 0.5f;
    fc[1] = py + 0.5f;
    fc[2] = depth;
    fc[3] = 1;
    c->fs_globals[GL_GFRONT * 4] = front ? 1 : 0;
    c->fs_globals[GL_GPCOORD * 4] = pcoord ? pcoord[0] : 0;
    c->fs_globals[GL_GPCOORD * 4 + 1] = pcoord ? pcoord[1] : 0;
    for (i = 0; i < 4; i++)
        c->fs_globals[GL_GFCOLOR * 4 + i] = 0;
    memset(&vm, 0, sizeof vm);
    vm.sh = fs;
    vm.globals = c->fs_globals;
    vm.tex_user = c;
    vm.sample = gl_vm_sample;
    gl_vm_run(&vm, gl_find_func(fs, "main")->code_off,
              c->regs);
    if (vm.discarded)
        return 0;
    c->stat_frags++;
    for (i = 0; i < 4; i++) {
        src[i] = c->fs_globals[GL_GFCOLOR * 4 + i];
        if (src[i] < 0) src[i] = 0;
        if (src[i] > 1) src[i] = 1;
    }
    dst = tgt->color + ((size_t)py * tgt->w + px) * 4;
    for (i = 0; i < 4; i++)
        dstf[i] = dst[i] / 255.0f;
    if (c->blend) {
        float sf[4], df[4];
        int eqs[2] = { c->blend_eq, c->blend_eq_a };
        int sels[4] = { c->blend_src, c->blend_dst,
                        c->blend_src_a, c->blend_dst_a };
        float *outs[4] = { sf, df, sf, df };
        /* compute rgb factors then alpha factors */
        for (i = 0; i < 4; i++) {
            int sel = sels[i];
            float *o = outs[i];
            int ch;
            for (ch = 0; ch < 4; ch++) {
                switch (sel) {
                case 0: o[ch] = 0; break;
                case 1: o[ch] = 1; break;
                case 0x0300: o[ch] = src[ch]; break;
                case 0x0301: o[ch] = 1 - src[ch]; break;
                case 0x0302: o[ch] = src[3]; break;
                case 0x0303: o[ch] = 1 - src[3]; break;
                case 0x0304: o[ch] = dstf[3]; break;
                case 0x0305: o[ch] = 1 - dstf[3]; break;
                case 0x0306: o[ch] = dstf[ch]; break;
                case 0x0307: o[ch] = 1 - dstf[ch]; break;
                case 0x0308: {
                    float f = src[3] < 1 - dstf[3]
                                  ? src[3] : 1 - dstf[3];
                    o[ch] = f;
                    break;
                }
                default: o[ch] = 1; break;
                }
            }
            if (i == 1) {
                /* rgb done; save, then alpha pass below */
                float rsf[3], rdf[3];
                int ch;
                for (ch = 0; ch < 3; ch++) {
                    rsf[ch] = sf[ch];
                    rdf[ch] = df[ch];
                }
                /* will recompute after alpha factors */
                (void)rsf; (void)rdf;
            }
        }
        /* simpler: recompute per channel group */
        {
            float outv[4];
            int ch;
            for (ch = 0; ch < 4; ch++) {
                int ssel = ch < 3 ? c->blend_src
                                  : c->blend_src_a;
                int dsel = ch < 3 ? c->blend_dst
                                  : c->blend_dst_a;
                int eq = ch < 3 ? eqs[0] : eqs[1];
                float s, dd, v;
                /* factor lambda inlined */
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
                                        ? src[3] \
                                        : 1 - dstf[3]) \
                                     : 1.0f)
                s = GL_BF(ssel);
                dd = GL_BF(dsel);
                #undef GL_BF
                if (eq == 0x8007)      /* FUNC_SUBTRACT */
                    v = src[ch] * s - dstf[ch] * dd;
                else if (eq == 0x800B) /* FUNC_REVERSE_SUB */
                    v = dstf[ch] * dd - src[ch] * s;
                else
                    v = src[ch] * s + dstf[ch] * dd;
                outv[ch] = v;
            }
            for (i = 0; i < 4; i++)
                src[i] = outv[i];
        }
    }
    for (i = 0; i < 4; i++) {
        if (!c->color_mask[i])
            continue;
        float v = src[i];
        if (v < 0) v = 0;
        if (v > 1) v = 1;
        dst[i] = (unsigned char)(v * 255.0f + 0.5f);
    }
    if (tgt->depth && c->depth_mask)
        tgt->depth[(size_t)py * tgt->w + px] = depth;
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
        float area;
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
        if (maxx > tgt->w) maxx = tgt->w;
        if (maxy > tgt->h) maxy = tgt->h;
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
                        float num =
                            w0 * iw[0] * vs[0]->vary[vi][ci] +
                            w1 * iw[1] * vs[1]->vary[vi][ci] +
                            w2 * iw[2] * vs[2]->vary[vi][ci];
                        vary[vi][ci] =
                            denom != 0 ? num / denom : 0;
                    }
                gl_run_fragment(c, prog, fs, tgt, px, py,
                                depth, vary, front, 0);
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
    size = v->psize;
    if (size < 1) size = 1;
    if (size > 256) size = 256;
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
                            nz * 0.5f + 0.5f, v->vary, 1, pc);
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
                    float num = (1 - t) * iw[0] *
                                    va.vary[vi][ci] +
                                t * iw[1] * vb.vary[vi][ci];
                    vary[vi][ci] = denom != 0 ? num / denom : 0;
                }
            gl_run_fragment(c, prog, fs, tgt,
                            (int)floorf(fx), (int)floorf(fy),
                            (1 - t) * sz[0] + t * sz[1],
                            vary, 1, 0);
        }
    }
}

static void gl_draw(struct gl_ctx *c, int mode, int first,
                    int count, const int *indices)
{
    struct gl_program *prog;
    struct gl_shader *vs, *fs;
    struct gl_target tgt;
    struct gl_vertex *verts;
    int i;
    if (c->cur_program < 0 || count <= 0)
        return;
    prog = &c->programs[c->cur_program];
    if (!prog->linked)
        return;
    vs = c->shaders[prog->vs];
    fs = c->shaders[prog->fs];
    if (!vs || !fs || !gl_get_target(c, &tgt))
        return;
    if (count > 100000)
        count = 100000;
    verts = (struct gl_vertex *)malloc(
        sizeof(struct gl_vertex) * count);
    if (!verts)
        return;
    gl_prepare_globals(c, prog, vs, &c->vs_globals,
                       &c->vs_globals_cap, 1);
    gl_prepare_globals(c, prog, fs, &c->fs_globals,
                       &c->fs_globals_cap, 0);
    for (i = 0; i < count; i++) {
        int idx = indices ? indices[i] : first + i;
        gl_run_vertex(c, prog, vs, idx, &verts[i]);
    }
    c->stat_draws++;
    switch (mode) {
    case 0x0004: /* TRIANGLES */
        for (i = 0; i + 2 < count; i += 3)
            gl_raster_tri(c, prog, fs, &tgt, &verts[i],
                          &verts[i + 1], &verts[i + 2]);
        break;
    case 0x0005: /* TRIANGLE_STRIP */
        for (i = 0; i + 2 < count; i++) {
            if (i & 1)
                gl_raster_tri(c, prog, fs, &tgt, &verts[i + 1],
                              &verts[i], &verts[i + 2]);
            else
                gl_raster_tri(c, prog, fs, &tgt, &verts[i],
                              &verts[i + 1], &verts[i + 2]);
        }
        break;
    case 0x0006: /* TRIANGLE_FAN */
        for (i = 1; i + 1 < count; i++)
            gl_raster_tri(c, prog, fs, &tgt, &verts[0],
                          &verts[i], &verts[i + 1]);
        break;
    case 0x0000: /* POINTS */
        for (i = 0; i < count; i++)
            gl_raster_point(c, prog, fs, &tgt, &verts[i]);
        break;
    case 0x0001: /* LINES */
        for (i = 0; i + 1 < count; i += 2)
            gl_raster_line(c, prog, fs, &tgt, &verts[i],
                           &verts[i + 1]);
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
    free(verts);
}

/* present: flip rows, hand to canvas surface */
static void gl_present(struct gl_ctx *c)
{
    unsigned char *flip;
    int y;
    if (!c->color)
        return;
    flip = (unsigned char *)malloc((size_t)c->w * c->h * 4);
    if (!flip)
        return;
    for (y = 0; y < c->h; y++)
        memcpy(flip + (size_t)y * c->w * 4,
               c->color + (size_t)(c->h - 1 - y) * c->w * 4,
               (size_t)c->w * 4);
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
static JSClassID gl_js_obj_class[8]; /* buf/shader/prog/tex/
                                        fbo/rb/uniloc */
enum {
    GLO_BUFFER, GLO_SHADER, GLO_PROGRAM, GLO_TEXTURE,
    GLO_FBO, GLO_RB, GLO_UNILOC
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
    return (struct gl_ctx *)JS_GetOpaque(t, gl_js_ctx_class);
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
    prog->linked = 0;
    prog->log[0] = 0;
    prog->nattribs = 0;
    prog->nuniforms = 0;
    prog->nvaryings = 0;
    memset(prog->uvalues, 0, sizeof prog->uvalues);
    if (!vs || !fs || !vs->compiled || !fs->compiled) {
        snprintf(prog->log, sizeof prog->log,
                 "ERROR: shader not compiled");
        return 0;
    }
    for (i = 0; i < vs->nsyms; i++) {
        struct gl_sym *s = &vs->syms[i];
        if (s->scope >= 0 || s->kind != SYM_ATTR)
            continue;
        if (prog->nattribs >= 8) {
            snprintf(prog->log, sizeof prog->log,
                     "ERROR: too many attributes");
            return 0;
        }
        strcpy(prog->attribs[prog->nattribs].name, s->name);
        prog->attribs[prog->nattribs].vs_slot = s->slot;
        prog->attribs[prog->nattribs].type = s->type;
        prog->attribs[prog->nattribs].arrlen = s->arrlen;
        prog->nattribs++;
    }
    /* varyings: every FS varying must exist in VS */
    for (i = 0; i < fs->nsyms; i++) {
        struct gl_sym *s = &fs->syms[i];
        struct gl_sym *m = 0;
        if (s->scope >= 0 || s->kind != SYM_VARYING)
            continue;
        for (j = 0; j < vs->nsyms; j++)
            if (vs->syms[j].scope < 0 &&
                vs->syms[j].kind == SYM_VARYING &&
                strcmp(vs->syms[j].name, s->name) == 0)
                m = &vs->syms[j];
        if (!m) {
            snprintf(prog->log, sizeof prog->log,
                     "ERROR: varying '%s' not declared in "
                     "vertex shader", s->name);
            return 0;
        }
        if (m->type != s->type) {
            snprintf(prog->log, sizeof prog->log,
                     "ERROR: varying '%s' type mismatch",
                     s->name);
            return 0;
        }
        if (prog->nvaryings >= 8) {
            snprintf(prog->log, sizeof prog->log,
                     "ERROR: too many varyings");
            return 0;
        }
        strcpy(prog->varyings[prog->nvaryings].name, s->name);
        prog->varyings[prog->nvaryings].vs_slot = m->slot;
        prog->varyings[prog->nvaryings].fs_slot = s->slot;
        prog->varyings[prog->nvaryings].type = s->type;
        prog->nvaryings++;
    }
    /* uniforms from both stages */
    loc = 0;
    for (i = 0; i < 2; i++) {
        struct gl_shader *sh = i == 0 ? vs : fs;
        for (j = 0; j < sh->nsyms; j++) {
            struct gl_sym *s = &sh->syms[j];
            int k, found = -1;
            if (s->scope >= 0 || s->kind != SYM_UNIFORM)
                continue;
            for (k = 0; k < prog->nuniforms; k++)
                if (strcmp(prog->uniforms[k].name,
                           s->name) == 0)
                    found = k;
            if (found >= 0) {
                if (prog->uniforms[found].type != s->type) {
                    snprintf(prog->log, sizeof prog->log,
                             "ERROR: uniform '%s' type "
                             "mismatch", s->name);
                    return 0;
                }
                if (i == 0)
                    prog->uniforms[found].vs_slot = s->slot;
                else
                    prog->uniforms[found].fs_slot = s->slot;
                continue;
            }
            if (prog->nuniforms >= 32) {
                snprintf(prog->log, sizeof prog->log,
                         "ERROR: too many uniforms");
                return 0;
            }
            k = prog->nuniforms++;
            strcpy(prog->uniforms[k].name, s->name);
            prog->uniforms[k].vs_slot = i == 0 ? s->slot : -1;
            prog->uniforms[k].fs_slot = i == 1 ? s->slot : -1;
            prog->uniforms[k].type = s->type;
            prog->uniforms[k].arrlen = s->arrlen;
            prog->uniforms[k].loc = loc;
            loc += gt_nslots(s->type) *
                   (s->arrlen > 0 ? s->arrlen : 1);
            if (loc > 64) {
                snprintf(prog->log, sizeof prog->log,
                         "ERROR: uniform slots exceed cap 64");
                return 0;
            }
        }
    }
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
    GLM_hint, GLM_finish, GLM_flush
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
        if (mask & 0x4000) {
            unsigned char rgba[4];
            int x, y;
            for (i = 0; i < 4; i++) {
                float v = c->clear_color[i];
                if (v < 0) v = 0;
                if (v > 1) v = 1;
                rgba[i] = (unsigned char)(v * 255 + 0.5f);
            }
            for (y = 0; y < tgt.h; y++) {
                if (c->scissor_test &&
                    (y < c->scissor[1] ||
                     y >= c->scissor[1] + c->scissor[3]))
                    continue;
                for (x = 0; x < tgt.w; x++) {
                    unsigned char *p;
                    if (c->scissor_test &&
                        (x < c->scissor[0] ||
                         x >= c->scissor[0] + c->scissor[2]))
                        continue;
                    p = tgt.color + ((size_t)y * tgt.w + x) * 4;
                    for (i = 0; i < 4; i++)
                        if (c->color_mask[i])
                            p[i] = rgba[i];
                }
            }
        }
        if ((mask & 0x0100) && tgt.depth && c->depth_mask) {
            int x, y;
            for (y = 0; y < tgt.h; y++) {
                if (c->scissor_test &&
                    (y < c->scissor[1] ||
                     y >= c->scissor[1] + c->scissor[3]))
                    continue;
                for (x = 0; x < tgt.w; x++) {
                    if (c->scissor_test &&
                        (x < c->scissor[0] ||
                         x >= c->scissor[0] + c->scissor[2]))
                        continue;
                    tgt.depth[(size_t)y * tgt.w + x] =
                        c->clear_depth;
                }
            }
        }
        if (!tgt.is_fbo)
            gl_present(c);
        return JS_UNDEFINED;
    }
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
        default: break; /* dither etc: accepted no-op */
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
    case GLM_colorMask:
        for (i = 0; i < 4; i++)
            c->color_mask[i] = gl_arg_bool(ctx, argc, argv, i);
        return JS_UNDEFINED;
    case GLM_blendFunc:
        c->blend_src = c->blend_src_a =
            gl_arg_int(ctx, argc, argv, 0, 1);
        c->blend_dst = c->blend_dst_a =
            gl_arg_int(ctx, argc, argv, 1, 0);
        return JS_UNDEFINED;
    case GLM_blendFuncSeparate:
        c->blend_src = gl_arg_int(ctx, argc, argv, 0, 1);
        c->blend_dst = gl_arg_int(ctx, argc, argv, 1, 0);
        c->blend_src_a = gl_arg_int(ctx, argc, argv, 2, 1);
        c->blend_dst_a = gl_arg_int(ctx, argc, argv, 3, 0);
        return JS_UNDEFINED;
    case GLM_blendEquation:
        c->blend_eq = c->blend_eq_a =
            gl_arg_int(ctx, argc, argv, 0, 0x8006);
        return JS_UNDEFINED;
    case GLM_blendEquationSeparate:
        c->blend_eq = gl_arg_int(ctx, argc, argv, 0, 0x8006);
        c->blend_eq_a = gl_arg_int(ctx, argc, argv, 1, 0x8006);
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
        return JS_UNDEFINED;
    }
    case GLM_stencilFunc:
    case GLM_stencilOp:
    case GLM_stencilMask:
    case GLM_clearStencil:
    case GLM_sampleCoverage:
    case GLM_hint:
    case GLM_finish:
    case GLM_flush:
        return JS_UNDEFINED; /* stated no-ops */
    case GLM_getError: {
        int e = c->error;
        c->error = 0;
        return JS_NewInt32(ctx, e);
    }
    case GLM_getExtension:
        return JS_NULL;
    case GLM_getSupportedExtensions:
        return JS_NewArray(ctx);
    case GLM_isContextLost:
        return JS_NewBool(ctx, 0);
    case GLM_getContextAttributes: {
        JSValue o = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, o, "alpha",
                          JS_NewBool(ctx, 1));
        JS_SetPropertyStr(ctx, o, "depth",
                          JS_NewBool(ctx, 1));
        JS_SetPropertyStr(ctx, o, "stencil",
                          JS_NewBool(ctx, 0));
        JS_SetPropertyStr(ctx, o, "antialias",
                          JS_NewBool(ctx, 0));
        JS_SetPropertyStr(ctx, o, "premultipliedAlpha",
                          JS_NewBool(ctx, 1));
        JS_SetPropertyStr(ctx, o, "preserveDrawingBuffer",
                          JS_NewBool(ctx, 1));
        JS_SetPropertyStr(ctx, o, "powerPreference",
                          JS_NewString(ctx, "default"));
        JS_SetPropertyStr(ctx, o,
                          "failIfMajorPerformanceCaveat",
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
        if (target == 0x8892)
            c->bound_array_buffer = idx;
        else if (target == 0x8893)
            c->bound_element_buffer = idx;
        else
            c->error = 0x0500;
        return JS_UNDEFINED;
    }
    case GLM_bufferData:
    case GLM_bufferSubData: {
        int target = gl_arg_int(ctx, argc, argv, 0, 0);
        int bound = target == 0x8893
                        ? c->bound_element_buffer
                        : c->bound_array_buffer;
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
                return JS_UNDEFINED;
            }
            len = argc > 1 ? gl_arg_bytes(ctx, argv[1],
                                          &bytes, &freeme)
                           : -1;
            if (len < 0) {
                c->error = 0x0501;
                return JS_UNDEFINED;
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
                c->bound_element_buffer = -1;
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
                if (c->programs[i].used &&
                    (c->programs[i].vs == idx ||
                     c->programs[i].fs == idx))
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
    case GLM_createProgram:
        idx = gl_alloc_obj((int *)c->programs,
                           (int)sizeof(struct gl_program));
        if (idx < 0) {
            c->error = 0x0505;
            return JS_NULL;
        }
        memset(&c->programs[idx], 0,
               sizeof(struct gl_program));
        c->programs[idx].used = 1;
        c->programs[idx].vs = -1;
        c->programs[idx].fs = -1;
        return gl_js_wrap(ctx, GLO_PROGRAM, idx);
    case GLM_attachShader: {
        int p = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                        GLO_PROGRAM) : -1;
        int s = argc > 1 ? gl_js_unwrap(ctx, argv[1],
                                        GLO_SHADER) : -1;
        if (p >= 0 && s >= 0 && c->shaders[s]) {
            if (c->shaders[s]->is_vertex)
                c->programs[p].vs = s;
            else
                c->programs[p].fs = s;
        }
        return JS_UNDEFINED;
    }
    case GLM_detachShader: {
        int p = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                        GLO_PROGRAM) : -1;
        int s = argc > 1 ? gl_js_unwrap(ctx, argv[1],
                                        GLO_SHADER) : -1;
        if (p >= 0) {
            if (c->programs[p].vs == s)
                c->programs[p].vs = -1;
            if (c->programs[p].fs == s)
                c->programs[p].fs = -1;
        }
        return JS_UNDEFINED;
    }
    case GLM_linkProgram:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        if (idx >= 0)
            gl_link_program(c, &c->programs[idx]);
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
        p = &c->programs[idx];
        switch (pname) {
        case 0x8B82: return JS_NewBool(ctx, p->linked);
        case 0x8B89: return JS_NewInt32(ctx, p->nattribs);
        case 0x8B86: return JS_NewInt32(ctx, p->nuniforms);
        case 0x8B84: return JS_NewInt32(ctx, 2);
        case 0x8B80: return JS_NewBool(ctx, 0);
        default: return JS_NewBool(ctx, 0);
        }
    }
    case GLM_getProgramInfoLog:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        if (idx < 0)
            return JS_NewString(ctx, "");
        return JS_NewString(ctx, c->programs[idx].log);
    case GLM_deleteProgram:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        if (idx >= 0) {
            memset(&c->programs[idx], 0,
                   sizeof(struct gl_program));
            if (c->cur_program == idx)
                c->cur_program = -1;
        }
        return JS_UNDEFINED;
    case GLM_isProgram:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        return JS_NewBool(ctx, idx >= 0 && idx < GL_MAXOBJ &&
                                   c->programs[idx].used);
    case GLM_getAttachedShaders: {
        JSValue arr = JS_NewArray(ctx);
        int n = 0;
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        if (idx >= 0) {
            if (c->programs[idx].vs >= 0)
                JS_SetPropertyUint32(
                    ctx, arr, n++,
                    gl_js_wrap(ctx, GLO_SHADER,
                               c->programs[idx].vs));
            if (c->programs[idx].fs >= 0)
                JS_SetPropertyUint32(
                    ctx, arr, n++,
                    gl_js_wrap(ctx, GLO_SHADER,
                               c->programs[idx].fs));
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
        p = &c->programs[idx];
        name = JS_ToCString(ctx, argv[1]);
        if (!name)
            return JS_NewInt32(ctx, -1);
        for (i = 0; i < p->nattribs; i++)
            if (strcmp(p->attribs[i].name, name) == 0) {
                JS_FreeCString(ctx, name);
                return JS_NewInt32(ctx, i);
            }
        JS_FreeCString(ctx, name);
        return JS_NewInt32(ctx, -1);
    }
    case GLM_bindAttribLocation:
        return JS_UNDEFINED; /* locations are by
                                declaration order; stated */
    case GLM_getUniformLocation: {
        const char *name;
        struct gl_program *p;
        char base[64];
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_PROGRAM) : -1;
        if (idx < 0 || argc < 2)
            return JS_NULL;
        p = &c->programs[idx];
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
        p = &c->programs[idx];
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
            if (which < 0 || which >= p->nuniforms) {
                JS_FreeValue(ctx, o);
                return JS_NULL;
            }
            JS_SetPropertyStr(ctx, o, "name",
                JS_NewString(ctx, p->uniforms[which].name));
            JS_SetPropertyStr(ctx, o, "size",
                JS_NewInt32(ctx,
                    p->uniforms[which].arrlen > 0
                        ? p->uniforms[which].arrlen : 1));
            JS_SetPropertyStr(ctx, o, "type",
                JS_NewInt32(ctx,
                    gl_gltype_of(p->uniforms[which].type)));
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

static JSValue gl_js_method3(JSContext *ctx,
                             struct gl_ctx *c, int argc,
                             JSValueConst *argv, int magic)
{
    int i, idx;
    /* attrib state */
    if (magic == GLM_enableVertexAttribArray ||
        magic == GLM_disableVertexAttribArray) {
        idx = gl_arg_int(ctx, argc, argv, 0, -1);
        if (idx >= 0 && idx < 8)
            c->attribs[idx].enabled =
                magic == GLM_enableVertexAttribArray;
        return JS_UNDEFINED;
    }
    if (magic == GLM_vertexAttribPointer) {
        idx = gl_arg_int(ctx, argc, argv, 0, -1);
        if (idx < 0 || idx >= 8) {
            c->error = 0x0501;
            return JS_UNDEFINED;
        }
        c->attribs[idx].buffer = c->bound_array_buffer;
        c->attribs[idx].size = gl_arg_int(ctx, argc, argv, 1, 4);
        c->attribs[idx].type =
            gl_arg_int(ctx, argc, argv, 2, 0x1406);
        c->attribs[idx].normalized =
            gl_arg_bool(ctx, argc, argv, 3);
        c->attribs[idx].stride =
            gl_arg_int(ctx, argc, argv, 4, 0);
        c->attribs[idx].offset =
            gl_arg_int(ctx, argc, argv, 5, 0);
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
                c->attribs[idx].current[i] = vals[i];
        }
        return JS_UNDEFINED;
    }
    if (magic == GLM_getVertexAttrib) {
        int pname = gl_arg_int(ctx, argc, argv, 1, 0);
        idx = gl_arg_int(ctx, argc, argv, 0, -1);
        if (idx < 0 || idx >= 8)
            return JS_NULL;
        switch (pname) {
        case 0x8622: /* ENABLED */
            return JS_NewBool(ctx, c->attribs[idx].enabled);
        case 0x8623: /* SIZE */
            return JS_NewInt32(ctx, c->attribs[idx].size);
        case 0x8625: /* TYPE */
            return JS_NewInt32(ctx, c->attribs[idx].type);
        case 0x886A: /* NORMALIZED */
            return JS_NewBool(ctx,
                              c->attribs[idx].normalized);
        case 0x8624: /* STRIDE */
            return JS_NewInt32(ctx, c->attribs[idx].stride);
        case 0x889F: /* BUFFER_BINDING */
            if (c->attribs[idx].buffer < 0)
                return JS_NULL;
            return gl_js_wrap(ctx, GLO_BUFFER,
                              c->attribs[idx].buffer);
        case 0x8626: { /* CURRENT */
            JSValue arr = JS_NewArray(ctx);
            for (i = 0; i < 4; i++)
                JS_SetPropertyUint32(
                    ctx, arr, i,
                    JS_NewFloat64(ctx,
                                  c->attribs[idx].current[i]));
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
        return JS_NewInt32(ctx, c->attribs[idx].offset);
    }
    /* uniforms */
    if (magic >= GLM_uniform1f && magic <= GLM_uniform4iv) {
        int prog, loc;
        int group = magic - GLM_uniform1f;
        int ncomp = group % 4 + 1;
        int isvec = group >= 8;
        float vals[256];
        int n = 0, slots, j;
        if (argc < 1 ||
            !gl_uniloc_decode(ctx, argv[0], &prog, &loc))
            return JS_UNDEFINED;
        if (prog != c->cur_program || prog < 0 ||
            prog >= GL_MAXOBJ)
            return JS_UNDEFINED;
        if (isvec) {
            if (argc > 1)
                n = gl_arg_floats(ctx, argv[1], vals, 256);
        } else {
            for (i = 0; i < ncomp; i++)
                vals[i] = (float)gl_arg_num(ctx, argc, argv,
                                            1 + i, 0);
            n = ncomp;
        }
        slots = n / ncomp;
        if (slots < 1)
            slots = 1;
        for (j = 0; j < slots && loc + j < 64; j++) {
            for (i = 0; i < 4; i++)
                c->programs[prog].uvalues[loc + j][i] =
                    i < ncomp && j * ncomp + i < n
                        ? vals[j * ncomp + i]
                        : (i == 3 ? 1 : 0);
        }
        return JS_UNDEFINED;
    }
    if (magic >= GLM_uniformMatrix2fv &&
        magic <= GLM_uniformMatrix4fv) {
        int prog, loc;
        int dim = magic - GLM_uniformMatrix2fv + 2;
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
        mats = n / (dim * dim);
        if (mats < 1)
            mats = 1;
        for (j = 0; j < mats; j++)
            for (col = 0; col < dim; col++) {
                if (loc + j * dim + col >= 64)
                    continue;
                for (row = 0; row < 4; row++)
                    c->programs[prog]
                        .uvalues[loc + j * dim + col][row] =
                        row < dim
                            ? vals[j * dim * dim +
                                   col * dim + row]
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
                    ctx, c->programs[prog].uvalues[loc][i]));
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
        c->textures[idx].min_filter = 0x2702;
        c->textures[idx].mag_filter = 0x2601;
        c->textures[idx].wrap_s = 0x2901;
        c->textures[idx].wrap_t = 0x2901;
        return gl_js_wrap(ctx, GLO_TEXTURE, idx);
    case GLM_bindTexture:
        idx = argc > 1 ? gl_js_unwrap(ctx, argv[1],
                                      GLO_TEXTURE) : -1;
        c->bound_tex[c->active_unit] = idx;
        return JS_UNDEFINED;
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
        int pname = gl_arg_int(ctx, argc, argv, 1, 0);
        int v = gl_arg_int(ctx, argc, argv, 2, 0);
        struct gl_texture *tx;
        idx = c->bound_tex[c->active_unit];
        if (idx < 0)
            return JS_UNDEFINED;
        tx = &c->textures[idx];
        switch (pname) {
        case 0x2801: tx->min_filter = v; break;
        case 0x2800: tx->mag_filter = v; break;
        case 0x2802: tx->wrap_s = v; break;
        case 0x2803: tx->wrap_t = v; break;
        default: break;
        }
        return JS_UNDEFINED;
    }
    case GLM_texImage2D:
    case GLM_texSubImage2D: {
        struct gl_texture *tx;
        int level, w, h, format, type;
        idx = c->bound_tex[c->active_unit];
        if (idx < 0) {
            c->error = 0x0502;
            return JS_UNDEFINED;
        }
        tx = &c->textures[idx];
        if (magic == GLM_texImage2D && argc == 6) {
            /* (target, level, internalformat, format,
               type, source) - canvas/img/ImageData */
            level = gl_arg_int(ctx, argc, argv, 1, 0);
            format = gl_arg_int(ctx, argc, argv, 3, 0x1908);
            type = gl_arg_int(ctx, argc, argv, 4, 0x1401);
            if (level != 0) {
                /* mips accepted, not stored (stated:
                   sampling uses level 0) */
                return JS_UNDEFINED;
            }
            /* source: element with width/height, or
               ImageData; read pixels via canvas surface
               when it is a canvas node */
            {
                JSValue wv = JS_GetPropertyStr(ctx, argv[5],
                                               "width");
                JSValue hv = JS_GetPropertyStr(ctx, argv[5],
                                               "height");
                int32_t sw = 0, sh2 = 0;
                if (!JS_IsException(wv))
                    JS_ToInt32(ctx, &sw, wv);
                if (!JS_IsException(hv))
                    JS_ToInt32(ctx, &sh2, hv);
                JS_FreeValue(ctx, wv);
                JS_FreeValue(ctx, hv);
                w = sw;
                h = sh2;
                if (w <= 0 || h <= 0 || w > 1024 ||
                    h > 1024) {
                    c->error = 0x0501;
                    return JS_UNDEFINED;
                }
                free(tx->rgba);
                tx->rgba = (unsigned char *)calloc(
                    (size_t)w * h, 4);
                tx->w = w;
                tx->h = h;
                tx->complete = 1;
                /* ImageData path: .data typed array */
                {
                    JSValue dv = JS_GetPropertyStr(
                        ctx, argv[5], "data");
                    const unsigned char *bytes;
                    JSValue freeme;
                    int len = -1;
                    if (!JS_IsException(dv) &&
                        !JS_IsUndefined(dv))
                        len = gl_arg_bytes(ctx, dv, &bytes,
                                           &freeme);
                    if (len >= w * h * 4) {
                        int y;
                        for (y = 0; y < h; y++) {
                            int sy = c->unpack_flip_y
                                         ? h - 1 - y : y;
                            memcpy(tx->rgba +
                                       (size_t)y * w * 4,
                                   bytes +
                                       (size_t)sy * w * 4,
                                   (size_t)w * 4);
                        }
                        if (!JS_IsUndefined(freeme))
                            JS_FreeValue(ctx, freeme);
                    } else {
                        /* canvas element: node id is in
                           the wrapper opaque - not
                           reachable here; stated: use
                           ImageData or typed array */
                        c->error = 0x0501;
                    }
                    JS_FreeValue(ctx, dv);
                }
                (void)format;
                (void)type;
                return JS_UNDEFINED;
            }
        }
        /* 9-arg form */
        level = gl_arg_int(ctx, argc, argv, 1, 0);
        if (level != 0)
            return JS_UNDEFINED;
        if (magic == GLM_texImage2D) {
            w = gl_arg_int(ctx, argc, argv, 3, 0);
            h = gl_arg_int(ctx, argc, argv, 4, 0);
            format = gl_arg_int(ctx, argc, argv, 6, 0x1908);
            type = gl_arg_int(ctx, argc, argv, 7, 0x1401);
        } else {
            w = gl_arg_int(ctx, argc, argv, 4, 0);
            h = gl_arg_int(ctx, argc, argv, 5, 0);
            format = gl_arg_int(ctx, argc, argv, 6, 0x1908);
            type = gl_arg_int(ctx, argc, argv, 7, 0x1401);
        }
        if (type != 0x1401) {
            c->error = 0x0500;
            return JS_UNDEFINED;
        }
        if (magic == GLM_texImage2D) {
            if (w < 0 || h < 0 || w > 1024 || h > 1024) {
                c->error = 0x0501;
                return JS_UNDEFINED;
            }
            free(tx->rgba);
            tx->rgba = (unsigned char *)calloc(
                (size_t)(w ? w : 1) * (h ? h : 1), 4);
            tx->w = w;
            tx->h = h;
            tx->complete = w > 0 && h > 0;
        }
        if (argc > 8 && !JS_IsNull(argv[8]) &&
            !JS_IsUndefined(argv[8])) {
            const unsigned char *bytes;
            JSValue freeme;
            int len = gl_arg_bytes(ctx, argv[8], &bytes,
                                   &freeme);
            int bpp = format == 0x1908 ? 4
                      : format == 0x1907 ? 3
                      : format == 0x190A ? 2 : 1;
            int xoff = magic == GLM_texSubImage2D
                           ? gl_arg_int(ctx, argc, argv, 2, 0)
                           : 0;
            int yoff = magic == GLM_texSubImage2D
                           ? gl_arg_int(ctx, argc, argv, 3, 0)
                           : 0;
            int x, y;
            if (len >= 0) {
                for (y = 0; y < h; y++) {
                    int sy = c->unpack_flip_y ? h - 1 - y : y;
                    for (x = 0; x < w; x++) {
                        const unsigned char *sp =
                            bytes + ((size_t)sy * w + x) * bpp;
                        unsigned char *dp;
                        if (xoff + x >= tx->w ||
                            yoff + y >= tx->h)
                            continue;
                        if ((size_t)(sy * w + x) * bpp + bpp >
                            (size_t)len)
                            continue;
                        dp = tx->rgba +
                             ((size_t)(yoff + y) * tx->w +
                              xoff + x) * 4;
                        if (bpp == 4) {
                            dp[0] = sp[0]; dp[1] = sp[1];
                            dp[2] = sp[2]; dp[3] = sp[3];
                        } else if (bpp == 3) {
                            dp[0] = sp[0]; dp[1] = sp[1];
                            dp[2] = sp[2]; dp[3] = 255;
                        } else if (bpp == 2) {
                            dp[0] = dp[1] = dp[2] = sp[0];
                            dp[3] = sp[1];
                        } else if (format == 0x1906) {
                            dp[0] = dp[1] = dp[2] = 0;
                            dp[3] = sp[0];
                        } else {
                            dp[0] = dp[1] = dp[2] = sp[0];
                            dp[3] = 255;
                        }
                    }
                }
                if (!JS_IsUndefined(freeme))
                    JS_FreeValue(ctx, freeme);
            }
        }
        return JS_UNDEFINED;
    }
    case GLM_deleteTexture:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_TEXTURE) : -1;
        if (idx >= 0 && idx < GL_MAXOBJ) {
            free(c->textures[idx].rgba);
            memset(&c->textures[idx], 0,
                   sizeof(struct gl_texture));
            for (i = 0; i < 8; i++)
                if (c->bound_tex[i] == idx)
                    c->bound_tex[i] = -1;
        }
        return JS_UNDEFINED;
    case GLM_isTexture:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_TEXTURE) : -1;
        return JS_NewBool(ctx, idx >= 0 && idx < GL_MAXOBJ &&
                                   c->textures[idx].used);
    case GLM_generateMipmap:
        return JS_UNDEFINED; /* stated: level 0 sampling */
    /* ---- framebuffers / renderbuffers ---- */
    case GLM_createFramebuffer:
        idx = gl_alloc_obj((int *)c->fbos,
                           (int)sizeof(struct gl_fbo));
        if (idx < 0)
            return JS_NULL;
        memset(&c->fbos[idx], 0, sizeof(struct gl_fbo));
        c->fbos[idx].used = 1;
        c->fbos[idx].color_tex = -1;
        c->fbos[idx].depth_rb = -1;
        return gl_js_wrap(ctx, GLO_FBO, idx);
    case GLM_bindFramebuffer:
        idx = argc > 1 ? gl_js_unwrap(ctx, argv[1],
                                      GLO_FBO) : -1;
        c->bound_fbo = idx;
        return JS_UNDEFINED;
    case GLM_framebufferTexture2D: {
        int attach = gl_arg_int(ctx, argc, argv, 1, 0);
        int tex = argc > 3 ? gl_js_unwrap(ctx, argv[3],
                                          GLO_TEXTURE) : -1;
        if (c->bound_fbo >= 0 && attach == 0x8CE0)
            c->fbos[c->bound_fbo].color_tex = tex;
        return JS_UNDEFINED;
    }
    case GLM_framebufferRenderbuffer: {
        int attach = gl_arg_int(ctx, argc, argv, 1, 0);
        int rb = argc > 3 ? gl_js_unwrap(ctx, argv[3],
                                         GLO_RB) : -1;
        if (c->bound_fbo >= 0 &&
            (attach == 0x8D00 || attach == 0x8D20))
            c->fbos[c->bound_fbo].depth_rb = rb;
        return JS_UNDEFINED;
    }
    case GLM_checkFramebufferStatus: {
        struct gl_target tgt;
        if (c->bound_fbo < 0)
            return JS_NewInt32(ctx, 0x8CD5);
        return JS_NewInt32(ctx, gl_get_target(c, &tgt)
                                    ? 0x8CD5 : 0x8CD6);
    }
    case GLM_deleteFramebuffer:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_FBO) : -1;
        if (idx >= 0 && idx < GL_MAXOBJ) {
            memset(&c->fbos[idx], 0, sizeof(struct gl_fbo));
            if (c->bound_fbo == idx)
                c->bound_fbo = -1;
        }
        return JS_UNDEFINED;
    case GLM_isFramebuffer:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_FBO) : -1;
        return JS_NewBool(ctx, idx >= 0 && idx < GL_MAXOBJ &&
                                   c->fbos[idx].used);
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
    case GLM_renderbufferStorage: {
        int w = gl_arg_int(ctx, argc, argv, 2, 0);
        int h = gl_arg_int(ctx, argc, argv, 3, 0);
        if (c->bound_rb >= 0 && w > 0 && h > 0 &&
            w <= 1024 && h <= 1024) {
            struct gl_rb *rb = &c->rbs[c->bound_rb];
            free(rb->depth);
            rb->w = w;
            rb->h = h;
            rb->depth = (float *)malloc(
                (size_t)w * h * sizeof(float));
            if (rb->depth)
                for (i = 0; i < w * h; i++)
                    rb->depth[i] = 1.0f;
        }
        return JS_UNDEFINED;
    }
    case GLM_deleteRenderbuffer:
        idx = argc > 0 ? gl_js_unwrap(ctx, argv[0],
                                      GLO_RB) : -1;
        if (idx >= 0 && idx < GL_MAXOBJ) {
            free(c->rbs[idx].depth);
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
    case GLM_drawArrays: {
        int mode = gl_arg_int(ctx, argc, argv, 0, 0);
        int first = gl_arg_int(ctx, argc, argv, 1, 0);
        int count = gl_arg_int(ctx, argc, argv, 2, 0);
        struct gl_target tgt;
        gl_sync_size(c);
        gl_draw(c, mode, first, count, 0);
        if (gl_get_target(c, &tgt) && !tgt.is_fbo)
            gl_present(c);
        return JS_UNDEFINED;
    }
    case GLM_drawElements: {
        int mode = gl_arg_int(ctx, argc, argv, 0, 0);
        int count = gl_arg_int(ctx, argc, argv, 1, 0);
        int type = gl_arg_int(ctx, argc, argv, 2, 0x1403);
        int off = gl_arg_int(ctx, argc, argv, 3, 0);
        int *indices;
        struct gl_buffer *buf;
        struct gl_target tgt;
        if (c->bound_element_buffer < 0 || count <= 0) {
            c->error = 0x0502;
            return JS_UNDEFINED;
        }
        buf = &c->buffers[c->bound_element_buffer];
        indices = (int *)malloc(sizeof(int) * count);
        if (!indices)
            return JS_UNDEFINED;
        for (i = 0; i < count; i++) {
            int o = off + i * (type == 0x1405 ? 4
                               : type == 0x1403 ? 2 : 1);
            int v = 0;
            if (buf->data && o + 1 <= buf->size) {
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
        gl_draw(c, mode, 0, count, indices);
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
        struct gl_target tgt;
        const unsigned char *bytes;
        JSValue freeme;
        int len, row, col;
        if (argc < 7 || !gl_get_target(c, &tgt))
            return JS_UNDEFINED;
        len = gl_arg_bytes(ctx, argv[6], &bytes, &freeme);
        if (len < w * h * 4) {
            c->error = 0x0501;
            if (len >= 0 && !JS_IsUndefined(freeme))
                JS_FreeValue(ctx, freeme);
            return JS_UNDEFINED;
        }
        for (row = 0; row < h; row++)
            for (col = 0; col < w; col++) {
                int sx = x + col, sy = y + row;
                unsigned char *dp = (unsigned char *)bytes +
                                    ((size_t)row * w + col) * 4;
                if (sx < 0 || sy < 0 || sx >= tgt.w ||
                    sy >= tgt.h) {
                    dp[0] = dp[1] = dp[2] = dp[3] = 0;
                } else {
                    memcpy(dp,
                           tgt.color +
                               ((size_t)sy * tgt.w + sx) * 4,
                           4);
                }
            }
        if (!JS_IsUndefined(freeme))
            JS_FreeValue(ctx, freeme);
        return JS_UNDEFINED;
    }
    case GLM_getParameter: {
        int pname = gl_arg_int(ctx, argc, argv, 0, 0);
        switch (pname) {
        case 0x1F00: return JS_NewString(ctx, c->vendor);
        case 0x1F01:
            return JS_NewString(ctx, "AlexPhoneOS SoftwareGL");
        case 0x1F02:
            return JS_NewString(ctx, "WebGL 1.0 (OpenGL ES "
                                     "2.0 AlexPhoneOS)");
        case 0x8B8C:
            return JS_NewString(ctx, "WebGL GLSL ES 1.00 "
                                     "(OpenGL ES GLSL ES "
                                     "1.00 AlexPhoneOS)");
        case 0x0D33: return JS_NewInt32(ctx, 1024);
        case 0x851C: return JS_NewInt32(ctx, 1024);
        case 0x84E8: return JS_NewInt32(ctx, 8);
        case 0x8869: return JS_NewInt32(ctx, 8);
        case 0x8DFB: return JS_NewInt32(ctx, 8);
        case 0x8DFC: return JS_NewInt32(ctx, 64);
        case 0x8DFD: return JS_NewInt32(ctx, 64);
        case 0x8DF9: return JS_NewInt32(ctx, 0);
        case 0x8D57: return JS_NewInt32(ctx, 1);
        case 0x0B71: return JS_NewBool(ctx, c->depth_test);
        case 0x0BE2: return JS_NewBool(ctx, c->blend);
        case 0x0C11: return JS_NewBool(ctx, c->scissor_test);
        case 0x0B44: return JS_NewBool(ctx, c->cull);
        case 0x0B72: return JS_NewInt32(ctx, c->depth_func);
        case 0x0B73: return JS_NewBool(ctx, c->depth_mask);
        case 0x0BE0: return JS_NewInt32(ctx, c->blend_src);
        case 0x0BE1: return JS_NewInt32(ctx, c->blend_dst);
        case 0x0B45: return JS_NewInt32(ctx, c->cull_mode);
        case 0x0B46: return JS_NewInt32(ctx, c->front_face);
        case 0x8894:
            if (c->bound_array_buffer < 0)
                return JS_NULL;
            return gl_js_wrap(ctx, GLO_BUFFER,
                              c->bound_array_buffer);
        case 0x8895:
            if (c->bound_element_buffer < 0)
                return JS_NULL;
            return gl_js_wrap(ctx, GLO_BUFFER,
                              c->bound_element_buffer);
        case 0x8B8D:
            if (c->cur_program < 0)
                return JS_NULL;
            return gl_js_wrap(ctx, GLO_PROGRAM,
                              c->cur_program);
        case 0x8CA6:
            if (c->bound_fbo < 0)
                return JS_NULL;
            return gl_js_wrap(ctx, GLO_FBO, c->bound_fbo);
        case 0x8CA7:
            if (c->bound_rb < 0)
                return JS_NULL;
            return gl_js_wrap(ctx, GLO_RB, c->bound_rb);
        case 0x84E0:
            return JS_NewInt32(ctx, 0x84C0 + c->active_unit);
        case 0x8069: {
            int b = c->bound_tex[c->active_unit];
            if (b < 0)
                return JS_NULL;
            return gl_js_wrap(ctx, GLO_TEXTURE, b);
        }
        case 0x0BA2: { /* VIEWPORT */
            JSValue arr = JS_NewArray(ctx);
            for (i = 0; i < 4; i++)
                JS_SetPropertyUint32(
                    ctx, arr, i,
                    JS_NewInt32(ctx, c->viewport[i]));
            return arr;
        }
        case 0x0C10: { /* SCISSOR_BOX */
            JSValue arr = JS_NewArray(ctx);
            for (i = 0; i < 4; i++)
                JS_SetPropertyUint32(
                    ctx, arr, i,
                    JS_NewInt32(ctx, c->scissor[i]));
            return arr;
        }
        case 0x0C22: { /* COLOR_CLEAR_VALUE */
            JSValue arr = JS_NewArray(ctx);
            for (i = 0; i < 4; i++)
                JS_SetPropertyUint32(
                    ctx, arr, i,
                    JS_NewFloat64(ctx, c->clear_color[i]));
            return arr;
        }
        case 0x0B70:
            return JS_NewFloat64(ctx, c->clear_depth);
        case 0x0B11:
            return JS_NewFloat64(ctx, c->line_width);
        case 0x0D05:
            return JS_NewInt32(ctx, c->pack_alignment);
        case 0x0CF5:
            return JS_NewInt32(ctx, c->unpack_alignment);
        case 0x9240:
            return JS_NewBool(ctx, c->unpack_flip_y);
        case 0x9241:
            return JS_NewBool(ctx, c->unpack_premultiply);
        case 0x0C23: { /* COLOR_WRITEMASK */
            JSValue arr = JS_NewArray(ctx);
            for (i = 0; i < 4; i++)
                JS_SetPropertyUint32(
                    ctx, arr, i,
                    JS_NewBool(ctx, c->color_mask[i]));
            return arr;
        }
        default:
            return JS_NULL;
        }
    }
    default:
        break;
    }
    return JS_UNDEFINED;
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
void webgl_install_classes(JSContext *ctx, JSRuntime *rt)
{
    JSClassDef def;
    JSValue proto, glob, ctor;
    int i;
    static const char *obj_names[7] = {
        "WebGLBuffer", "WebGLShader", "WebGLProgram",
        "WebGLTexture", "WebGLFramebuffer",
        "WebGLRenderbuffer", "WebGLUniformLocation"
    };
    glob = JS_GetGlobalObject(ctx);
    for (i = 0; i < 7; i++) {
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
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, gl_js_proto_funcs,
        (int)(sizeof gl_js_proto_funcs /
              sizeof gl_js_proto_funcs[0]));
    for (i = 0; gl_constants[i].name; i++)
        JS_SetPropertyStr(
            ctx, proto, gl_constants[i].name,
            JS_NewInt32(ctx, gl_constants[i].value));
    {
        static const JSCFunctionListEntry getters[] = {
            JS_CGETSET_DEF("drawingBufferWidth",
                           gl_js_dbw_get, 0),
            JS_CGETSET_DEF("drawingBufferHeight",
                           gl_js_dbh_get, 0),
        };
        JS_SetPropertyFunctionList(ctx, proto, getters, 2);
    }
    JS_SetClassProto(ctx, gl_js_ctx_class, proto);
    ctor = JS_NewCFunction2(ctx, gl_js_illegal_ctor,
                            "WebGLRenderingContext", 0,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, proto));
    JS_SetPropertyStr(ctx, glob, "WebGLRenderingContext",
                      ctor);
    JS_FreeValue(ctx, glob);
}

/* getContext('webgl'): canvas element value passed so
   ctx.canvas can point back */
JSValue webgl_get_context(JSContext *ctx, int node,
                          JSValueConst canvas_el)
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
    o = JS_NewObjectClass(ctx, gl_js_ctx_class);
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
    snprintf(msg, sizeof msg, "UI WEBGL node=%d w=%d h=%d",
             node, c->w, c->h);
    js_host_marker(msg);
    return o;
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
/* TAB-S2 live blob: the small table above (8 entries) */
void *webgl_live_table(int *size)
{
    *size = (int)sizeof gl_js_table;
    return gl_js_table;
}
