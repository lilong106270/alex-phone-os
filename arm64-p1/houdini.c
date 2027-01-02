/* houdini.c - HOUDINI-S1: CSS Houdini subset.
 *
 * Compiled in the BUILD_UI float group (QuickJS cluster);
 * everything exposed to ui.c / anim.c is plain C
 * (houdini.h), the JS surface is installed by jsrun.c.
 *
 * Scope (stated):
 *   - CSS.registerProperty + @property: syntax grammar
 *     subset (<length>/<number>/<percentage>/<angle>/
 *     <time>/<color>/<length-percentage>/<integer>,
 *     keyword components, | alternatives, space
 *     sequences, + and # multipliers, * universal);
 *     inherits/initialValue validation per spec rules
 *     (duplicate registration and bad definitions throw;
 *     initialValue required unless syntax is "*").
 *     Computed values live in ui.c's cascade: custom
 *     properties inherit per registration, invalid
 *     cascaded values fall back to inherit/initial,
 *     var() substitution in rules and inline styles,
 *     registered properties animate (anim.c) and
 *     transition by syntax kind.
 *   - Typed OM subset: CSSStyleValue.parse/parseAll,
 *     CSSNumericValue (add/sub/mul/div/min/max/equals/
 *     to/toSum/type), CSSUnitValue, CSSMathSum/Product/
 *     Negate/Invert/Min/Max/Clamp, CSSKeywordValue,
 *     CSSUnparsedValue, CSS.px()/percent()/deg()/...
 *     factories, element.computedStyleMap() (read-only)
 *     and element.attributeStyleMap (read/write).
 *     Colors surface as CSSUnparsedValue (no CSSRGB
 *     class - stated); transform values likewise.
 *   - Paint Worklet: CSS.paintWorklet.addModule(url)
 *     (same-origin http(s) and data: modules; blob:
 *     not supported - stated), registerPaint with
 *     inputProperties/inputArguments, background:
 *     paint(name, args...) on block boxes.  The worklet
 *     realm is a separate JSRuntime like WORKER-S1's
 *     worker realms, sharing the UI thread: paint()
 *     runs synchronously during the draw, so a slow
 *     painter blocks the frame (stated, single agent).
 *     The 2d context subset: fill/stroke styles,
 *     globalAlpha, lineWidth, rects, paths (move/line/
 *     arc/ellipse/rect/close), fill (even-odd scanline),
 *     stroke (polyline), save/restore, affine
 *     transforms, rectangular clip.  clearRect is a
 *     no-op (the box background beneath is not tracked
 *     per pixel - stated).
 *   - Layout/Animation worklets: CSS.layoutWorklet and
 *     CSS.animationWorklet exist; addModule returns a
 *     rejected promise (NotSupportedError) - layout()
 *     display and animation worklet effects are NOT
 *     implemented (stated, not faked).
 *
 * Caps: 32 registered properties, 16 painters, module
 * <= 256 KiB, custom map 16/element (ui.c).
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "quickjs.h"
#include "houdini.h"
#include "fetchmeta.h" /* FETCHMETA-S1 */

extern void *malloc(size_t);
extern void *calloc(size_t, size_t);
extern void free(void *);

typedef uint64_t u64;
extern void js_host_marker(const char *text);
extern void js_host_console(int kind, const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);
extern int js_on_js_stack(void);
extern int sw_host_resolve(const char *base, const char *ref,
                           char *out, int cap);
extern int sw_host_net_fetch(const char *url,
                             const char *method,
                             const char *hdrtext,
                             const char *body, int blen,
                             const char *ctype, int *status,
                             char *hdrs, int hdrcap,
                             int *hlen, char **out_body,
                             int *out_len, char *final_url,
                             int final_cap);
/* ui.c DOM services */
extern int dom_computed(int n, const char *prop, char *buf,
                        int cap);
extern int dom_custom_names(int n, char names[][32],
                            int cap);
extern int dom_get_attr(int n, const char *name, char *buf,
                        int cap);
extern void dom_set_attr(int n, const char *name,
                         const char *val);
extern void dom_del_attr(int n, const char *name);

#define HOUD_MAX_REG 32
#define HOUD_MAX_PAINTERS 16
#define HOUD_MODULE_MAX (256 * 1024)

static void hd_scopy(char *dst, const char *src, int cap)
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
static int hd_eq(const char *a, const char *b)
{
    return a && b && !strcmp(a, b);
}
static const char *hd_ws(const char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\n' ||
           *s == '\r')
        s++;
    return s;
}
static void hd_trim(char *s)
{
    int n = (int)strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' ||
                     s[n - 1] == '\n' || s[n - 1] == '\r'))
        s[--n] = 0;
}
static void hd_lower(char *dst, const char *src, int cap)
{
    int i = 0;
    src = hd_ws(src);
    while (src[i] && i < cap - 1) {
        char c = src[i];
        if (c >= 'A' && c <= 'Z')
            c += 32;
        dst[i++] = c;
    }
    dst[i] = 0;
    hd_trim(dst);
}

/* ---------- registered property registry ---------- */
struct hd_reg {
    char name[HOUD_NAME_MAX];
    char syntax[96];
    char initial[HOUD_VAL_MAX];
    int inherits;
    int kind; /* houd_syntax_kind encoding */
};
struct hd_painter {
    char name[40];
    JSValue ctor;      /* in worklet realm */
    JSValue instance;  /* lazy, in worklet realm */
    int inst_filled;
    char input_props[8][HOUD_NAME_MAX];
    int n_input_props;
};
struct hd_state {
    JSContext *page_ctx;
    char page_url[512];
    struct hd_reg reg[HOUD_MAX_REG];
    int nreg;
    JSRuntime *wk_rt;
    JSContext *wk_ctx;
    struct hd_painter painters[HOUD_MAX_PAINTERS];
    int npainters;
    int paint_depth; /* reentrancy guard */
};
static struct hd_state g_hd;

void *houdini_live_table(int *size)
{
    *size = (int)sizeof g_hd;
    return &g_hd;
}

/* syntax kind of one component type name, 0 unknown */
static int hd_type_kind(const char *t)
{
    if (hd_eq(t, "length")) return 1;
    if (hd_eq(t, "number")) return 2;
    if (hd_eq(t, "percentage")) return 3;
    if (hd_eq(t, "angle")) return 4;
    if (hd_eq(t, "time")) return 6;
    if (hd_eq(t, "color")) return 5;
    if (hd_eq(t, "length-percentage")) return 7;
    if (hd_eq(t, "integer")) return 2;
    return 0;
}
/* parse+validate a syntax string; returns kind (0 =
   invalid syntax).  Grammar subset in the header. */
static int hd_syntax_parse(const char *syntax)
{
    char buf[128];
    const char *p;
    int single_kind = 0, ncomp = 0, nalt = 0;
    hd_lower(buf, syntax, (int)sizeof buf);
    p = hd_ws(buf);
    if (hd_eq(p, "*"))
        return 8;
    if (!*p)
        return 0;
    while (*p) {
        p = hd_ws(p);
        if (!*p)
            break;
        if (*p == '|') {
            nalt++;
            p++;
            continue;
        }
        if (*p == '<') {
            char t[32];
            int n = 0, k;
            p++;
            while (*p && *p != '>' && n < 31)
                t[n++] = *p++;
            t[n] = 0;
            if (*p != '>')
                return 0;
            p++;
            k = hd_type_kind(t);
            if (!k)
                return 0;
            if (ncomp == 0)
                single_kind = k;
            ncomp++;
        } else if ((*p >= 'a' && *p <= 'z') || *p == '-' ||
                   *p == '_') {
            while ((*p >= 'a' && *p <= 'z') ||
                   (*p >= '0' && *p <= '9') || *p == '-' ||
                   *p == '_')
                p++;
            ncomp++;
            single_kind = 8;
        } else {
            return 0;
        }
        p = hd_ws(p);
        if (*p == '+' || *p == '#') {
            p++;
            single_kind = 8;
        }
    }
    if (ncomp == 0)
        return 0;
    if (ncomp == 1 && nalt == 0)
        return single_kind;
    return 8;
}

static struct hd_reg *hd_find_reg(const char *name)
{
    int i;
    for (i = 0; i < g_hd.nreg; i++)
        if (hd_eq(g_hd.reg[i].name, name))
            return &g_hd.reg[i];
    return 0;
}
int houd_registered(const char *name, int *inherits,
                    char *initial, int icap)
{
    struct hd_reg *r = hd_find_reg(name);
    if (!r)
        return 0;
    if (inherits)
        *inherits = r->inherits;
    if (initial)
        hd_scopy(initial, r->initial, icap);
    return 1;
}
int houd_syntax_kind(const char *name)
{
    struct hd_reg *r = hd_find_reg(name);
    return r ? r->kind : 0;
}
int houd_fill_initials(struct houd_custom *map, int n,
                       int cap)
{
    int i, j;
    for (i = 0; i < g_hd.nreg && n < cap; i++) {
        for (j = 0; j < n; j++)
            if (hd_eq(map[j].name, g_hd.reg[i].name))
                break;
        if (j == n) {
            hd_scopy(map[n].name, g_hd.reg[i].name,
                     HOUD_NAME_MAX);
            hd_scopy(map[n].val, g_hd.reg[i].initial,
                     HOUD_VAL_MAX);
            map[n].spec = -2;
            n++;
        }
    }
    return n;
}

/* ---------- value validation ---------- */
/* split value into top-level tokens (paren-aware) */
static int hd_split_tokens(const char *s, char toks[][96],
                           int maxtok)
{
    int n = 0, depth = 0, i = 0, start = -1;
    for (;;) {
        char c = s[i];
        if (c == '(')
            depth++;
        else if (c == ')')
            depth--;
        if ((depth == 0 && (c == ' ' || c == '\t' ||
                            c == ',')) || c == 0) {
            if (start >= 0 && n < maxtok) {
                int len = i - start;
                if (len > 95)
                    len = 95;
                memcpy(toks[n], s + start, (size_t)len);
                toks[n][len] = 0;
                if (toks[n][0])
                    n++;
            }
            start = -1;
            if (!c)
                break;
        } else if (start < 0) {
            start = i;
        }
        i++;
    }
    return n;
}
static int hd_parse_num(const char *s, double *out,
                        const char **rest)
{
    char *end = 0;
    double v;
    s = hd_ws(s);
    if (!*s)
        return 0;
    v = strtod(s, &end);
    if (end == s)
        return 0;
    *out = v;
    if (rest)
        *rest = end;
    return 1;
}
static int hd_is_length(const char *t)
{
    static const char *units[] = {
        "px", "em", "rem", "pt", "vw", "vh", "vmin",
        "vmax", "cm", "mm", "in", "pc", "ch", "ex", 0
    };
    double v;
    const char *r;
    int i;
    if (!hd_parse_num(t, &v, &r))
        return 0;
    if (!*r)
        return v == 0; /* unitless zero is a length */
    for (i = 0; units[i]; i++)
        if (hd_eq(r, units[i]))
            return 1;
    return 0;
}
static int hd_token_matches(int kind, const char *tok)
{
    double v;
    const char *r;
    char low[96];
    hd_lower(low, tok, (int)sizeof low);
    switch (kind) {
    case 1:
        return hd_is_length(low);
    case 2:
        return hd_parse_num(low, &v, &r) && !*r;
    case 3:
        return hd_parse_num(low, &v, &r) && hd_eq(r, "%");
    case 4:
        return hd_parse_num(low, &v, &r) &&
               (hd_eq(r, "deg") || hd_eq(r, "rad") ||
                hd_eq(r, "turn") || hd_eq(r, "grad"));
    case 6:
        return hd_parse_num(low, &v, &r) &&
               (hd_eq(r, "s") || hd_eq(r, "ms"));
    case 5: {
        /* color: #hex, rgb()/rgba()/hsl()/hsla(), named */
        static const char *named[] = {
            "red", "green", "blue", "black", "white",
            "yellow", "cyan", "magenta", "gray", "grey",
            "orange", "purple", "pink", "brown", "lime",
            "navy", "teal", "olive", "maroon", "aqua",
            "fuchsia", "silver", "gold", "transparent",
            "currentcolor", 0
        };
        int i;
        if (low[0] == '#') {
            int n = (int)strlen(low) - 1;
            if (n != 3 && n != 4 && n != 6 && n != 8)
                return 0;
            for (i = 1; low[i]; i++) {
                char c = low[i];
                if (!((c >= '0' && c <= '9') ||
                      (c >= 'a' && c <= 'f')))
                    return 0;
            }
            return 1;
        }
        if (!strncmp(low, "rgb(", 4) ||
            !strncmp(low, "rgba(", 5) ||
            !strncmp(low, "hsl(", 4) ||
            !strncmp(low, "hsla(", 5))
            return low[strlen(low) - 1] == ')';
        for (i = 0; named[i]; i++)
            if (hd_eq(low, named[i]))
                return 1;
        return 0;
    }
    case 7:
        return hd_is_length(low) ||
               hd_token_matches(3, low);
    default:
        return 1;
    }
}
/* one syntax alternative vs the whole value */
static int hd_alt_matches(const char *alt, const char *val)
{
    /* components: sequence of <type>[+#]? | keyword */
    struct {
        int kind;       /* 0 keyword */
        char kw[32];
        int mult;       /* 0 one, 1 +, 2 # */
    } comp[8];
    int ncomp = 0;
    const char *p = alt;
    char toks[16][96];
    int ntok, ti = 0, ci;
    while (*p && ncomp < 8) {
        p = hd_ws(p);
        if (!*p)
            break;
        comp[ncomp].kind = 0;
        comp[ncomp].kw[0] = 0;
        comp[ncomp].mult = 0;
        if (*p == '<') {
            char t[32];
            int n = 0;
            p++;
            while (*p && *p != '>' && n < 31)
                t[n++] = *p++;
            t[n] = 0;
            if (*p == '>')
                p++;
            comp[ncomp].kind = hd_type_kind(t);
        } else {
            int n = 0;
            while (*p && *p != ' ' && *p != '+' &&
                   *p != '#' && n < 31)
                comp[ncomp].kw[n++] = *p++;
            comp[ncomp].kw[n] = 0;
        }
        p = hd_ws(p);
        if (*p == '+') {
            comp[ncomp].mult = 1;
            p++;
        } else if (*p == '#') {
            comp[ncomp].mult = 2;
            p++;
        }
        ncomp++;
    }
    ntok = hd_split_tokens(val, toks, 16);
    for (ci = 0; ci < ncomp; ci++) {
        int matched = 0;
        for (;;) {
            int ok;
            if (ti >= ntok)
                break;
            if (comp[ci].kind == 0) {
                char low[96];
                hd_lower(low, toks[ti], (int)sizeof low);
                ok = hd_eq(low, comp[ci].kw);
            } else {
                ok = hd_token_matches(comp[ci].kind,
                                      toks[ti]);
            }
            if (!ok)
                break;
            matched++;
            ti++;
            if (comp[ci].mult == 0)
                break;
        }
        if (!matched)
            return 0;
    }
    return ti == ntok;
}
int houd_value_valid(const char *name, const char *val)
{
    struct hd_reg *r = hd_find_reg(name);
    char syn[128], vbuf[160];
    char *p, *alt;
    if (!r)
        return 1;
    hd_lower(syn, r->syntax, (int)sizeof syn);
    if (hd_eq(hd_ws(syn), "*"))
        return 1;
    hd_scopy(vbuf, val, (int)sizeof vbuf);
    hd_trim(vbuf);
    if (!vbuf[0])
        return 0;
    /* calc()/var() are accepted as valid (computed-time
       resolution is the cascade's var() pass; calc is
       not evaluated - stated) */
    if (!strncmp(vbuf, "calc(", 5) ||
        !strncmp(vbuf, "var(", 4))
        return 1;
    alt = syn;
    for (p = syn;; p++) {
        if (*p == '|' || *p == 0) {
            char save = *p;
            *p = 0;
            if (hd_alt_matches(alt, vbuf))
                return 1;
            if (!save)
                break;
            alt = p + 1;
        }
    }
    return 0;
}

/* register (shared by JS API and @property).
   Returns 0 ok, negative error code:
   -1 bad name, -2 duplicate, -3 bad syntax,
   -4 missing/invalid initial, -5 registry full */
static int hd_register(const char *name, const char *syntax,
                       int inherits, const char *initial,
                       int has_initial)
{
    char nm[HOUD_NAME_MAX], syn[96], ini[HOUD_VAL_MAX];
    int kind, i;
    hd_lower(nm, name, (int)sizeof nm);
    if (nm[0] != '-' || nm[1] != '-' || !nm[2])
        return -1;
    for (i = 2; nm[i]; i++) {
        char c = nm[i];
        if (!((c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '-' ||
              c == '_'))
            return -1;
    }
    if (hd_find_reg(nm))
        return -2;
    hd_scopy(syn, syntax ? syntax : "*", (int)sizeof syn);
    kind = hd_syntax_parse(syn);
    if (!kind)
        return -3;
    ini[0] = 0;
    if (has_initial && initial)
        hd_scopy(ini, initial, (int)sizeof ini);
    hd_trim(ini);
    if (kind != 8 || !hd_eq(hd_ws(syn), "*")) {
        if (!ini[0])
            return -4;
    }
    if (g_hd.nreg >= HOUD_MAX_REG)
        return -5;
    {
        struct hd_reg *r = &g_hd.reg[g_hd.nreg];
        hd_scopy(r->name, nm, HOUD_NAME_MAX);
        hd_scopy(r->syntax, syn, (int)sizeof r->syntax);
        hd_scopy(r->initial, ini, HOUD_VAL_MAX);
        r->inherits = inherits ? 1 : 0;
        r->kind = kind;
        g_hd.nreg++;
        /* validate initial against its own syntax */
        if (ini[0] && !houd_value_valid(nm, ini)) {
            g_hd.nreg--;
            return -4;
        }
    }
    return 0;
}
void houd_register_css(const char *name, const char *syntax,
                       int inherits, const char *initial)
{
    /* @property: invalid definitions are dropped */
    {
        int rc = hd_register(name, syntax, inherits,
                             initial,
                             initial && initial[0]);
        char m[160];
        snprintf(m, sizeof m,
                 "houdini @property %s rc=%d syn=%s ini=%s",
                 name, rc, syntax ? syntax : "",
                 initial ? initial : "");
        js_host_marker(m);
    }
}

/* ---------- Typed OM ---------- */
static JSClassID g_hd_unit_id, g_hd_math_id, g_hd_kw_id,
    g_hd_unparsed_id, g_hd_map_id, g_hd_iter_id,
    g_hd_ctx_id;

#define HDV_UNIT 0
#define HDV_MATH 1  /* op: 0 sum 1 product 2 negate
                       3 invert 4 min 5 max 6 clamp */
#define HDV_KW 2
#define HDV_UNPARSED 3
struct hd_val {
    int kind;
    int op;
    double num;          /* unit value */
    char unit[16];       /* "px","percent","number",... */
    char text[128];      /* keyword / unparsed */
    JSValue kids[8];     /* math operands (page ctx) */
    int nkids;
};
static void hd_val_finalizer(JSRuntime *rt, JSValue v)
{
    struct hd_val *hv = JS_GetOpaque(v, g_hd_unit_id);
    int i;
    if (!hv)
        hv = JS_GetOpaque(v, g_hd_math_id);
    if (!hv)
        hv = JS_GetOpaque(v, g_hd_kw_id);
    if (!hv)
        hv = JS_GetOpaque(v, g_hd_unparsed_id);
    if (!hv)
        return;
    for (i = 0; i < hv->nkids; i++)
        JS_FreeValueRT(rt, hv->kids[i]);
    free(hv);
}
static JSValue hd_val_wrap(JSContext *ctx, struct hd_val *hv)
{
    JSClassID id = hv->kind == HDV_UNIT ? g_hd_unit_id :
                   hv->kind == HDV_MATH ? g_hd_math_id :
                   hv->kind == HDV_KW ? g_hd_kw_id :
                                        g_hd_unparsed_id;
    JSValue o = JS_NewObjectClass(ctx, id);
    if (JS_IsException(o)) {
        int i;
        for (i = 0; i < hv->nkids; i++)
            JS_FreeValue(ctx, hv->kids[i]);
        free(hv);
        return o;
    }
    JS_SetOpaque(o, hv);
    return o;
}
static struct hd_val *hd_val_of(JSValueConst v)
{
    struct hd_val *hv = JS_GetOpaque(v, g_hd_unit_id);
    if (!hv)
        hv = JS_GetOpaque(v, g_hd_math_id);
    if (!hv)
        hv = JS_GetOpaque(v, g_hd_kw_id);
    if (!hv)
        hv = JS_GetOpaque(v, g_hd_unparsed_id);
    return hv;
}
static JSValue hd_make_unit(JSContext *ctx, double num,
                            const char *unit)
{
    struct hd_val *hv = calloc(1, sizeof *hv);
    if (!hv)
        return JS_ThrowOutOfMemory(ctx);
    hv->kind = HDV_UNIT;
    hv->num = num;
    hd_scopy(hv->unit, unit, (int)sizeof hv->unit);
    return hd_val_wrap(ctx, hv);
}
static JSValue hd_make_kw(JSContext *ctx, const char *text)
{
    struct hd_val *hv = calloc(1, sizeof *hv);
    if (!hv)
        return JS_ThrowOutOfMemory(ctx);
    hv->kind = HDV_KW;
    hd_scopy(hv->text, text, (int)sizeof hv->text);
    return hd_val_wrap(ctx, hv);
}
static JSValue hd_make_unparsed(JSContext *ctx,
                                const char *text)
{
    struct hd_val *hv = calloc(1, sizeof *hv);
    if (!hv)
        return JS_ThrowOutOfMemory(ctx);
    hv->kind = HDV_UNPARSED;
    hd_scopy(hv->text, text, (int)sizeof hv->text);
    return hd_val_wrap(ctx, hv);
}
/* unit categories + factor to canonical (px/deg/ms/%) */
static int hd_unit_cat(const char *u, double *factor)
{
    struct { const char *u; int cat; double f; } tab[] = {
        {"px", 1, 1}, {"em", 1, 36}, {"rem", 1, 36},
        {"pt", 1, 4.0 / 3.0}, {"vw", 1, 10.08},
        {"vh", 1, 20.32}, {"cm", 1, 37.8}, {"mm", 1, 3.78},
        {"in", 1, 96}, {"pc", 1, 16},
        {"percent", 2, 1},
        {"deg", 3, 1}, {"rad", 3, 57.29577951308232},
        {"turn", 3, 360}, {"grad", 3, 0.9},
        {"ms", 4, 1}, {"s", 4, 1000},
        {"number", 5, 1},
        {0, 0, 0}
    };
    int i;
    for (i = 0; tab[i].u; i++)
        if (hd_eq(u, tab[i].u)) {
            if (factor)
                *factor = tab[i].f;
            return tab[i].cat;
        }
    return 0;
}
static const char *hd_cat_unit(int cat)
{
    switch (cat) {
    case 1: return "px";
    case 2: return "percent";
    case 3: return "deg";
    case 4: return "ms";
    default: return "number";
    }
}
/* evaluate a numeric value to (value, category);
   returns 0 if not numeric / mixed categories */
static int hd_eval_num(JSContext *ctx, JSValueConst v,
                       double *out, int *cat)
{
    struct hd_val *hv = hd_val_of(v);
    if (!hv)
        return 0;
    if (hv->kind == HDV_UNIT) {
        double f;
        int c = hd_unit_cat(hv->unit, &f);
        if (!c)
            return 0;
        *out = hv->num * f;
        *cat = c;
        return 1;
    }
    if (hv->kind != HDV_MATH)
        return 0;
    {
        double vals[8];
        int cats[8], i;
        for (i = 0; i < hv->nkids; i++)
            if (!hd_eval_num(ctx, hv->kids[i], &vals[i],
                             &cats[i]))
                return 0;
        switch (hv->op) {
        case 0: case 4: case 5: { /* sum/min/max */
            double r = vals[0];
            for (i = 1; i < hv->nkids; i++) {
                if (cats[i] != cats[0] &&
                    cats[i] != 5 && cats[0] != 5)
                    return 0;
                if (hv->op == 0)
                    r += vals[i];
                else if (hv->op == 4)
                    r = vals[i] < r ? vals[i] : r;
                else
                    r = vals[i] > r ? vals[i] : r;
            }
            *out = r;
            *cat = cats[0] != 5 ? cats[0] :
                   (hv->nkids > 1 ? cats[1] : 5);
            return 1;
        }
        case 1: { /* product: at most one dimensioned */
            double r = 1;
            int c = 5;
            for (i = 0; i < hv->nkids; i++) {
                if (cats[i] != 5) {
                    if (c != 5)
                        return 0;
                    c = cats[i];
                }
                r *= vals[i];
            }
            *out = r;
            *cat = c;
            return 1;
        }
        case 2:
            *out = -vals[0];
            *cat = cats[0];
            return 1;
        case 3:
            if (cats[0] != 5 || vals[0] == 0)
                return 0;
            *out = 1.0 / vals[0];
            *cat = 5;
            return 1;
        case 6: /* clamp(min, val, max) */
            if (hv->nkids != 3)
                return 0;
            *out = vals[1] < vals[0] ? vals[0] :
                   vals[1] > vals[2] ? vals[2] : vals[1];
            *cat = cats[1];
            return 1;
        }
    }
    return 0;
}
/* parse CSS text into a Typed OM value */
static JSValue hd_parse_typed(JSContext *ctx,
                              const char *text)
{
    char buf[160];
    double v;
    const char *r;
    hd_scopy(buf, hd_ws(text), (int)sizeof buf);
    hd_trim(buf);
    if (!buf[0])
        return hd_make_unparsed(ctx, "");
    if (!strncmp(buf, "calc(", 5)) {
        /* calc subset: a single term or a +/- b */
        char inner[128];
        int n = (int)strlen(buf);
        hd_scopy(inner, buf + 5, (int)sizeof inner);
        if (n > 5 && inner[strlen(inner) - 1] == ')')
            inner[strlen(inner) - 1] = 0;
        return hd_parse_typed(ctx, inner);
    }
    if (hd_parse_num(buf, &v, &r)) {
        char unit[16];
        hd_lower(unit, r, (int)sizeof unit);
        if (!unit[0])
            return hd_make_unit(ctx, v, "number");
        if (hd_eq(unit, "%"))
            return hd_make_unit(ctx, v, "percent");
        if (hd_unit_cat(unit, 0))
            return hd_make_unit(ctx, v, unit);
        return hd_make_unparsed(ctx, buf);
    }
    {
        /* bare keyword? */
        int i, kw = 1;
        for (i = 0; buf[i]; i++) {
            char c = buf[i];
            if (!((c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' ||
                  c == '_'))
                kw = 0;
        }
        if (kw)
            return hd_make_kw(ctx, buf);
    }
    return hd_make_unparsed(ctx, buf);
}
/* %g in this libc keeps trailing zeros (10.000000);
   CSS serialization wants the trimmed form */
static void hd_fmt_num(char *buf, int cap, double v)
{
    int n;
    snprintf(buf, (size_t)cap, "%f", v);
    n = (int)strlen(buf);
    if (strchr(buf, '.')) {
        while (n > 0 && buf[n - 1] == '0')
            buf[--n] = 0;
        if (n > 0 && buf[n - 1] == '.')
            buf[--n] = 0;
    }
    if (!strcmp(buf, "-0"))
        hd_scopy(buf, "0", cap);
}
static void hd_val_to_string(struct hd_val *hv, char *buf,
                             int cap)
{
    switch (hv->kind) {
    case HDV_UNIT: {
        char nb[48];
        hd_fmt_num(nb, (int)sizeof nb, hv->num);
        if (hd_eq(hv->unit, "number"))
            hd_scopy(buf, nb, cap);
        else if (hd_eq(hv->unit, "percent"))
            snprintf(buf, (size_t)cap, "%s%%", nb);
        else
            snprintf(buf, (size_t)cap, "%s%s", nb,
                     hv->unit);
        break;
    }
    case HDV_MATH: {
        /* serialize as calc() over the operands */
        if (hv->op == 0 || hv->op == 1) {
            int i, o = 0;
            o += snprintf(buf + o, (size_t)(cap - o),
                          "calc(");
            for (i = 0; i < hv->nkids; i++) {
                struct hd_val *k = hd_val_of(hv->kids[i]);
                char kb[96];
                if (i)
                    o += snprintf(buf + o,
                                  (size_t)(cap - o), " %s ",
                                  hv->op == 0 ? "+" : "*");
                if (k) {
                    hd_val_to_string(k, kb, (int)sizeof kb);
                    o += snprintf(buf + o,
                                  (size_t)(cap - o), "%s", kb);
                }
            }
            snprintf(buf + o, (size_t)(cap - o), ")");
        } else if (hv->nkids == 1) {
            struct hd_val *k = hd_val_of(hv->kids[0]);
            char kb[96];
            if (k)
                hd_val_to_string(k, kb, (int)sizeof kb);
            else
                kb[0] = 0;
            snprintf(buf, (size_t)cap, "calc(%s%s)",
                     hv->op == 2 ? "-" : "1 / ", kb);
        } else {
            snprintf(buf, (size_t)cap, "calc(0)");
        }
        break;
    }
    default:
        hd_scopy(buf, hv->text, cap);
        break;
    }
}

static JSValue hd_throw_dom(JSContext *ctx, const char *name,
                            const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return JS_Throw(ctx, e);
}
static JSValue hd_illegal_ctor(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
/* coerce an argument to a numeric Typed OM value:
   number -> CSSUnitValue(number), string -> parse */
static JSValue hd_coerce_num(JSContext *ctx, JSValueConst v)
{
    if (hd_val_of(v))
        return JS_DupValue(ctx, v);
    if (JS_IsNumber(v)) {
        double d;
        JS_ToFloat64(ctx, &d, v);
        return hd_make_unit(ctx, d, "number");
    }
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        JSValue r = s ? hd_parse_typed(ctx, s)
                      : JS_EXCEPTION;
        if (s)
            JS_FreeCString(ctx, s);
        return r;
    }
    return JS_ThrowTypeError(ctx, "not a CSSNumericValue");
}
static JSValue hd_make_math(JSContext *ctx, int op,
                            int argc, JSValueConst *argv)
{
    struct hd_val *hv = calloc(1, sizeof *hv);
    int i;
    if (!hv)
        return JS_ThrowOutOfMemory(ctx);
    hv->kind = HDV_MATH;
    hv->op = op;
    for (i = 0; i < argc && i < 8; i++) {
        JSValue k = hd_coerce_num(ctx, argv[i]);
        if (JS_IsException(k)) {
            int j;
            for (j = 0; j < hv->nkids; j++)
                JS_FreeValue(ctx, hv->kids[j]);
            free(hv);
            return k;
        }
        hv->kids[hv->nkids++] = k;
    }
    return hd_val_wrap(ctx, hv);
}
/* CSSNumericValue methods; magic: 0 add 1 sub 2 mul
   3 div 4 min 5 max */
static JSValue hd_num_op(JSContext *ctx, JSValueConst t,
                         int argc, JSValueConst *argv,
                         int magic)
{
    JSValue all[9];
    int i, n = 0;
    all[n++] = JS_DupValue(ctx, t);
    for (i = 0; i < argc && n < 9; i++)
        all[n++] = argv[i];
    if (magic == 1) {
        /* sub: negate the rest, then sum */
        JSValue neg[8];
        int nn = 0;
        neg[nn++] = all[0];
        for (i = 1; i < n; i++) {
            JSValue one[1];
            one[0] = all[i];
            neg[nn++] = hd_make_math(ctx, 2, 1, one);
        }
        {
            JSValue r = hd_make_math(ctx, 0, nn, neg);
            for (i = 1; i < nn; i++)
                JS_FreeValue(ctx, neg[i]);
            JS_FreeValue(ctx, all[0]);
            return r;
        }
    }
    if (magic == 3) {
        JSValue parts[9];
        int nn = 0;
        parts[nn++] = all[0];
        for (i = 1; i < n; i++) {
            JSValue one[1];
            one[0] = all[i];
            parts[nn++] = hd_make_math(ctx, 3, 1, one);
        }
        {
            JSValue r = hd_make_math(ctx, 1, nn, parts);
            for (i = 1; i < nn; i++)
                JS_FreeValue(ctx, parts[i]);
            JS_FreeValue(ctx, all[0]);
            return r;
        }
    }
    {
        int op = magic == 0 ? 0 : magic == 2 ? 1 :
                 magic == 4 ? 4 : 5;
        JSValue r = hd_make_math(ctx, op, n, all);
        JS_FreeValue(ctx, all[0]);
        return r;
    }
}
static JSValue hd_num_neg(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    JSValue one[1];
    (void)argc; (void)argv;
    one[0] = t;
    return hd_make_math(ctx, 2, 1, one);
}
static JSValue hd_num_inv(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    JSValue one[1];
    (void)argc; (void)argv;
    one[0] = t;
    return hd_make_math(ctx, 3, 1, one);
}
static JSValue hd_num_to(JSContext *ctx, JSValueConst t,
                         int argc, JSValueConst *argv)
{
    const char *us;
    char unit[16];
    double v, f;
    int cat, tcat;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "unit required");
    us = JS_ToCString(ctx, argv[0]);
    if (!us)
        return JS_EXCEPTION;
    hd_lower(unit, us, (int)sizeof unit);
    JS_FreeCString(ctx, us);
    if (hd_eq(unit, "%"))
        hd_scopy(unit, "percent", (int)sizeof unit);
    tcat = hd_unit_cat(unit, &f);
    if (!tcat)
        return hd_throw_dom(ctx, "SyntaxError",
                            "unknown unit");
    if (!hd_eval_num(ctx, t, &v, &cat) || cat != tcat)
        return hd_throw_dom(ctx, "TypeError",
                            "cannot convert");
    return hd_make_unit(ctx, v / f, unit);
}
static JSValue hd_num_tosum(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    /* subset: single-unit sums only */
    double v;
    int cat;
    (void)argc; (void)argv;
    if (!hd_eval_num(ctx, t, &v, &cat))
        return hd_throw_dom(ctx, "TypeError",
                            "cannot convert to sum");
    {
        JSValue one[1];
        one[0] = hd_make_unit(ctx, v, hd_cat_unit(cat));
        {
            JSValue r = hd_make_math(ctx, 0, 1, one);
            JS_FreeValue(ctx, one[0]);
            return r;
        }
    }
}
static JSValue hd_num_equals(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    double a, b;
    int ca, cb, i;
    if (!hd_eval_num(ctx, t, &a, &ca))
        return JS_NewBool(ctx, 0);
    for (i = 0; i < argc; i++) {
        JSValue k = hd_coerce_num(ctx, argv[i]);
        int ok;
        if (JS_IsException(k))
            return k;
        ok = hd_eval_num(ctx, k, &b, &cb);
        JS_FreeValue(ctx, k);
        if (!ok || ca != cb || fabs(a - b) > 1e-9)
            return JS_NewBool(ctx, 0);
    }
    return JS_NewBool(ctx, 1);
}
static JSValue hd_num_type(JSContext *ctx, JSValueConst t)
{
    double v;
    int cat;
    JSValue o = JS_NewObject(ctx);
    const char *key = "percent";
    if (hd_eval_num(ctx, t, &v, &cat)) {
        key = cat == 1 ? "length" : cat == 2 ? "percent" :
              cat == 3 ? "angle" : cat == 4 ? "time" :
                                               "number";
    }
    JS_SetPropertyStr(ctx, o, key, JS_NewInt32(ctx, 1));
    JS_SetPropertyStr(ctx, o, "percentHint", JS_NULL);
    return o;
}
static JSValue hd_val_tostring(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    struct hd_val *hv = hd_val_of(t);
    char buf[256];
    (void)argc; (void)argv;
    if (!hv)
        return JS_NewString(ctx, "");
    hd_val_to_string(hv, buf, (int)sizeof buf);
    return JS_NewString(ctx, buf);
}
static JSValue hd_unit_value_get(JSContext *ctx,
                                 JSValueConst t)
{
    struct hd_val *hv = hd_val_of(t);
    return JS_NewFloat64(ctx, hv ? hv->num : 0);
}
static JSValue hd_unit_value_set(JSContext *ctx,
                                 JSValueConst t,
                                 JSValueConst v)
{
    struct hd_val *hv = hd_val_of(t);
    double d;
    if (hv && !JS_ToFloat64(ctx, &d, v))
        hv->num = d;
    return JS_UNDEFINED;
}
static JSValue hd_unit_unit_get(JSContext *ctx,
                                JSValueConst t)
{
    struct hd_val *hv = hd_val_of(t);
    return JS_NewString(ctx, hv ? hv->unit : "number");
}
static JSValue hd_kw_value_get(JSContext *ctx,
                               JSValueConst t)
{
    struct hd_val *hv = hd_val_of(t);
    return JS_NewString(ctx, hv ? hv->text : "");
}
static JSValue hd_kw_value_set(JSContext *ctx,
                               JSValueConst t, JSValueConst v)
{
    struct hd_val *hv = hd_val_of(t);
    const char *s = JS_ToCString(ctx, v);
    if (hv && s)
        hd_scopy(hv->text, s, (int)sizeof hv->text);
    if (s)
        JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
static JSValue hd_math_values_get(JSContext *ctx,
                                  JSValueConst t)
{
    struct hd_val *hv = hd_val_of(t);
    JSValue arr = JS_NewArray(ctx);
    int i;
    if (hv)
        for (i = 0; i < hv->nkids; i++)
            JS_SetPropertyUint32(ctx, arr, (uint32_t)i,
                                 JS_DupValue(ctx,
                                             hv->kids[i]));
    return arr;
}
static JSValue hd_math_op_get(JSContext *ctx,
                              JSValueConst t)
{
    struct hd_val *hv = hd_val_of(t);
    static const char *ops[] = {"sum", "product", "negate",
                                "invert", "min", "max",
                                "clamp"};
    return JS_NewString(ctx,
                        hv && hv->op >= 0 && hv->op < 7
                            ? ops[hv->op] : "sum");
}
/* constructors */
static JSValue hd_unit_ctor(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    double d = 0;
    const char *us;
    char unit[16];
    (void)t;
    if (argc < 2)
        return JS_ThrowTypeError(ctx,
                                 "value and unit required");
    JS_ToFloat64(ctx, &d, argv[0]);
    us = JS_ToCString(ctx, argv[1]);
    if (!us)
        return JS_EXCEPTION;
    hd_lower(unit, us, (int)sizeof unit);
    JS_FreeCString(ctx, us);
    if (hd_eq(unit, "%"))
        hd_scopy(unit, "percent", (int)sizeof unit);
    if (!hd_unit_cat(unit, 0))
        return hd_throw_dom(ctx, "SyntaxError",
                            "unknown unit");
    return hd_make_unit(ctx, d, unit);
}
static JSValue hd_kw_ctor(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    const char *s;
    JSValue r;
    (void)t;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "value required");
    s = JS_ToCString(ctx, argv[0]);
    if (!s)
        return JS_EXCEPTION;
    r = hd_make_kw(ctx, s);
    JS_FreeCString(ctx, s);
    return r;
}
static JSValue hd_unparsed_ctor(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    char buf[128];
    int i, o = 0;
    (void)t;
    buf[0] = 0;
    for (i = 0; i < argc; i++) {
        const char *s = JS_ToCString(ctx, argv[i]);
        if (s) {
            o += snprintf(buf + o, sizeof buf - (size_t)o,
                          "%s", s);
            JS_FreeCString(ctx, s);
        }
    }
    return hd_make_unparsed(ctx, buf);
}
/* math ctors; magic = op */
static JSValue hd_math_ctor(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv,
                            int magic)
{
    (void)t;
    if (magic == 6 && argc != 3)
        return JS_ThrowTypeError(ctx,
                                 "clamp takes 3 values");
    if ((magic == 2 || magic == 3) && argc != 1)
        return JS_ThrowTypeError(ctx, "one value required");
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "values required");
    return hd_make_math(ctx, magic, argc, argv);
}
/* CSSStyleValue.parse / parseAll */
static JSValue hd_stylevalue_parse(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv,
                                   int magic)
{
    const char *prop, *text;
    char pbuf[48], tbuf[160];
    (void)t;
    if (argc < 2)
        return JS_ThrowTypeError(ctx,
                                 "property and value");
    prop = JS_ToCString(ctx, argv[0]);
    text = JS_ToCString(ctx, argv[1]);
    if (!prop || !text) {
        if (prop) JS_FreeCString(ctx, prop);
        if (text) JS_FreeCString(ctx, text);
        return JS_EXCEPTION;
    }
    hd_scopy(pbuf, prop, (int)sizeof pbuf);
    hd_scopy(tbuf, text, (int)sizeof tbuf);
    JS_FreeCString(ctx, prop);
    JS_FreeCString(ctx, text);
    if (pbuf[0] == '-' && pbuf[1] == '-' &&
        !houd_value_valid(pbuf, tbuf))
        return hd_throw_dom(ctx, "SyntaxError",
                            "invalid value for property");
    if (magic == 1) {
        JSValue arr = JS_NewArray(ctx);
        JS_SetPropertyUint32(ctx, arr, 0,
                             hd_parse_typed(ctx, tbuf));
        return arr;
    }
    return hd_parse_typed(ctx, tbuf);
}

/* ---------- style property maps ---------- */
struct hd_map {
    int node;
    int computed; /* 1 computedStyleMap, 0 attribute */
};
static void hd_map_finalizer(JSRuntime *rt, JSValue v)
{
    struct hd_map *m = JS_GetOpaque(v, g_hd_map_id);
    (void)rt;
    free(m);
}
static JSValue hd_map_wrap(JSContext *ctx, int node,
                           int computed)
{
    struct hd_map *m = calloc(1, sizeof *m);
    JSValue o;
    if (!m)
        return JS_ThrowOutOfMemory(ctx);
    m->node = node;
    m->computed = computed;
    o = JS_NewObjectClass(ctx, g_hd_map_id);
    if (JS_IsException(o)) {
        free(m);
        return o;
    }
    JS_SetOpaque(o, m);
    return o;
}
JSValue houdini_computed_map(JSContext *ctx, int node)
{
    return hd_map_wrap(ctx, node, 1);
}
JSValue houdini_attribute_map(JSContext *ctx, int node)
{
    return hd_map_wrap(ctx, node, 0);
}
/* inline style declaration lookup */
static int hd_inline_get(int node, const char *prop,
                         char *buf, int cap)
{
    char st[1024];
    int i = 0, pl = (int)strlen(prop);
    buf[0] = 0;
    if (dom_get_attr(node, "style", st, (int)sizeof st) < 0)
        return 0;
    while (st[i]) {
        while (st[i] == ' ' || st[i] == ';')
            i++;
        if (!st[i])
            break;
        if (!strncmp(st + i, prop, (size_t)pl) &&
            st[i + pl] == ':') {
            int j = i + pl + 1, n = 0;
            while (st[j] == ' ')
                j++;
            while (st[j] && st[j] != ';' && n < cap - 1)
                buf[n++] = st[j++];
            while (n > 0 && buf[n - 1] == ' ')
                n--;
            buf[n] = 0;
            return 1;
        }
        while (st[i] && st[i] != ';')
            i++;
    }
    return 0;
}
static void hd_inline_set(int node, const char *prop,
                          const char *val)
{
    char st[1024], out[1280];
    int i = 0, o = 0, pl = (int)strlen(prop), done = 0;
    st[0] = 0;
    dom_get_attr(node, "style", st, (int)sizeof st);
    while (st[i]) {
        int ds, n;
        while (st[i] == ' ' || st[i] == ';')
            i++;
        if (!st[i])
            break;
        ds = i;
        while (st[i] && st[i] != ';')
            i++;
        n = i - ds;
        if (!strncmp(st + ds, prop, (size_t)pl) &&
            st[ds + pl] == ':') {
            if (val && val[0] && !done) {
                o += snprintf(out + o, sizeof out - (size_t)o,
                              "%s:%s;", prop, val);
                done = 1;
            }
        } else if (o + n + 2 < (int)sizeof out) {
            memcpy(out + o, st + ds, (size_t)n);
            o += n;
            out[o++] = ';';
        }
    }
    if (val && val[0] && !done)
        o += snprintf(out + o, sizeof out - (size_t)o,
                      "%s:%s;", prop, val);
    out[o] = 0;
    if (o == 0)
        dom_del_attr(node, "style");
    else
        dom_set_attr(node, "style", out);
}
/* properties the computed map enumerates (subset the
   cascade genuinely computes) */
static const char *hd_computed_props[] = {
    "color", "background-color", "background-image",
    "font-size", "font-weight", "display", "visibility",
    "opacity", "width", "height", "margin-top",
    "margin-right", "margin-bottom", "margin-left",
    "padding-top", "padding-right", "padding-bottom",
    "padding-left", "position", "text-align",
    "line-height", "z-index", "letter-spacing",
    "border-width", "border-color", "top", "right",
    "bottom", "left", "transform", 0
};
static int hd_map_names(struct hd_map *m, char names[][32],
                        int cap)
{
    int n = 0, i;
    if (m->computed) {
        for (i = 0; hd_computed_props[i] && n < cap; i++) {
            char buf[288];
            if (dom_computed(m->node, hd_computed_props[i],
                             buf, (int)sizeof buf) == 0)
                hd_scopy(names[n++], hd_computed_props[i],
                         32);
        }
        n += dom_custom_names(m->node, names + n, cap - n);
        return n;
    }
    {
        char st[1024];
        int j = 0;
        if (dom_get_attr(m->node, "style", st,
                         (int)sizeof st) < 0)
            return 0;
        while (st[j] && n < cap) {
            int ds, k;
            while (st[j] == ' ' || st[j] == ';')
                j++;
            if (!st[j])
                break;
            ds = j;
            while (st[j] && st[j] != ':' && st[j] != ';')
                j++;
            if (st[j] == ':') {
                int len = j - ds;
                if (len > 31)
                    len = 31;
                memcpy(names[n], st + ds, (size_t)len);
                names[n][len] = 0;
                hd_trim(names[n]);
                if (names[n][0])
                    n++;
            }
            while (st[j] && st[j] != ';')
                j++;
            (void)k;
        }
        return n;
    }
}
static JSValue hd_map_get(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv,
                          int magic)
{
    struct hd_map *m = JS_GetOpaque(t, g_hd_map_id);
    const char *ps;
    char prop[48], buf[288];
    int have;
    if (!m || argc < 1)
        return JS_UNDEFINED;
    ps = JS_ToCString(ctx, argv[0]);
    if (!ps)
        return JS_EXCEPTION;
    if (ps[0] == '-' && ps[1] == '-')
        hd_scopy(prop, ps, (int)sizeof prop);
    else
        hd_lower(prop, ps, (int)sizeof prop);
    JS_FreeCString(ctx, ps);
    if (m->computed)
        have = dom_computed(m->node, prop, buf,
                            (int)sizeof buf) == 0;
    else
        have = hd_inline_get(m->node, prop, buf,
                             (int)sizeof buf);
    if (magic == 2) /* has */
        return JS_NewBool(ctx, have);
    if (!have)
        return magic == 1 ? JS_NewArray(ctx) : JS_NULL;
    if (magic == 1) {
        JSValue arr = JS_NewArray(ctx);
        JS_SetPropertyUint32(ctx, arr, 0,
                             hd_parse_typed(ctx, buf));
        return arr;
    }
    return hd_parse_typed(ctx, buf);
}
static JSValue hd_map_set(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    struct hd_map *m = JS_GetOpaque(t, g_hd_map_id);
    const char *ps;
    char prop[48], val[256];
    if (!m || argc < 2)
        return JS_UNDEFINED;
    if (m->computed)
        return JS_ThrowTypeError(ctx,
                                 "computed map is read-only");
    ps = JS_ToCString(ctx, argv[0]);
    if (!ps)
        return JS_EXCEPTION;
    if (ps[0] == '-' && ps[1] == '-')
        hd_scopy(prop, ps, (int)sizeof prop);
    else
        hd_lower(prop, ps, (int)sizeof prop);
    JS_FreeCString(ctx, ps);
    {
        struct hd_val *hv = hd_val_of(argv[1]);
        if (hv) {
            hd_val_to_string(hv, val, (int)sizeof val);
        } else {
            const char *vs = JS_ToCString(ctx, argv[1]);
            if (!vs)
                return JS_EXCEPTION;
            hd_scopy(val, vs, (int)sizeof val);
            JS_FreeCString(ctx, vs);
        }
    }
    if (prop[0] == '-' && prop[1] == '-' &&
        !houd_value_valid(prop, val))
        return JS_ThrowTypeError(
            ctx, "invalid value for registered property");
    hd_inline_set(m->node, prop, val);
    return JS_UNDEFINED;
}
static JSValue hd_map_delete(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct hd_map *m = JS_GetOpaque(t, g_hd_map_id);
    const char *ps;
    char prop[48];
    if (!m || argc < 1)
        return JS_UNDEFINED;
    if (m->computed)
        return JS_ThrowTypeError(ctx,
                                 "computed map is read-only");
    ps = JS_ToCString(ctx, argv[0]);
    if (!ps)
        return JS_EXCEPTION;
    hd_scopy(prop, ps, (int)sizeof prop);
    JS_FreeCString(ctx, ps);
    hd_inline_set(m->node, prop, 0);
    return JS_UNDEFINED;
}
static JSValue hd_map_clear(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    struct hd_map *m = JS_GetOpaque(t, g_hd_map_id);
    (void)argc; (void)argv;
    if (!m)
        return JS_UNDEFINED;
    if (m->computed)
        return JS_ThrowTypeError(ctx,
                                 "computed map is read-only");
    dom_del_attr(m->node, "style");
    return JS_UNDEFINED;
}
static JSValue hd_map_size_get(JSContext *ctx,
                               JSValueConst t)
{
    struct hd_map *m = JS_GetOpaque(t, g_hd_map_id);
    char names[64][32];
    if (!m)
        return JS_NewInt32(ctx, 0);
    return JS_NewInt32(ctx, hd_map_names(m, names, 64));
}
/* iterator over entries/keys/values */
struct hd_iter {
    JSValue items; /* array snapshot */
    int idx;
};
static void hd_iter_finalizer(JSRuntime *rt, JSValue v)
{
    struct hd_iter *it = JS_GetOpaque(v, g_hd_iter_id);
    if (it) {
        JS_FreeValueRT(rt, it->items);
        free(it);
    }
}
static JSValue hd_iter_next(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    struct hd_iter *it = JS_GetOpaque(t, g_hd_iter_id);
    JSValue o = JS_NewObject(ctx);
    JSValue lenv;
    int len = 0;
    (void)argc; (void)argv;
    if (it) {
        lenv = JS_GetPropertyStr(ctx, it->items, "length");
        JS_ToInt32(ctx, &len, lenv);
        JS_FreeValue(ctx, lenv);
    }
    if (!it || it->idx >= len) {
        JS_SetPropertyStr(ctx, o, "done",
                          JS_NewBool(ctx, 1));
        JS_SetPropertyStr(ctx, o, "value", JS_UNDEFINED);
        return o;
    }
    JS_SetPropertyStr(ctx, o, "done", JS_NewBool(ctx, 0));
    JS_SetPropertyStr(
        ctx, o, "value",
        JS_GetPropertyUint32(ctx, it->items,
                             (uint32_t)it->idx++));
    return o;
}
/* magic: 0 entries 1 keys 2 values */
static JSValue hd_map_iter(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv,
                           int magic)
{
    struct hd_map *m = JS_GetOpaque(t, g_hd_map_id);
    char names[64][32];
    int n, i;
    JSValue arr = JS_NewArray(ctx);
    struct hd_iter *it;
    JSValue o;
    (void)argc; (void)argv;
    if (!m)
        return arr;
    n = hd_map_names(m, names, 64);
    for (i = 0; i < n; i++) {
        char buf[288];
        int have;
        if (m->computed)
            have = dom_computed(m->node, names[i], buf,
                                (int)sizeof buf) == 0;
        else
            have = hd_inline_get(m->node, names[i], buf,
                                 (int)sizeof buf);
        if (!have)
            continue;
        if (magic == 1) {
            JS_SetPropertyUint32(
                ctx, arr, (uint32_t)i,
                JS_NewString(ctx, names[i]));
        } else if (magic == 2) {
            JS_SetPropertyUint32(ctx, arr, (uint32_t)i,
                                 hd_parse_typed(ctx, buf));
        } else {
            JSValue pair = JS_NewArray(ctx);
            JS_SetPropertyUint32(ctx, pair, 0,
                                 JS_NewString(ctx, names[i]));
            JS_SetPropertyUint32(ctx, pair, 1,
                                 hd_parse_typed(ctx, buf));
            JS_SetPropertyUint32(ctx, arr, (uint32_t)i, pair);
        }
    }
    it = calloc(1, sizeof *it);
    if (!it) {
        JS_FreeValue(ctx, arr);
        return JS_ThrowOutOfMemory(ctx);
    }
    it->items = arr;
    it->idx = 0;
    o = JS_NewObjectClass(ctx, g_hd_iter_id);
    if (JS_IsException(o)) {
        JS_FreeValue(ctx, arr);
        free(it);
        return o;
    }
    JS_SetOpaque(o, it);
    return o;
}
static JSValue hd_map_foreach(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    struct hd_map *m = JS_GetOpaque(t, g_hd_map_id);
    char names[64][32];
    int n, i;
    if (!m || argc < 1)
        return JS_UNDEFINED;
    n = hd_map_names(m, names, 64);
    for (i = 0; i < n; i++) {
        char buf[288];
        int have;
        JSValue args[3], r;
        if (m->computed)
            have = dom_computed(m->node, names[i], buf,
                                (int)sizeof buf) == 0;
        else
            have = hd_inline_get(m->node, names[i], buf,
                                 (int)sizeof buf);
        if (!have)
            continue;
        args[0] = hd_parse_typed(ctx, buf);
        args[1] = JS_NewString(ctx, names[i]);
        args[2] = JS_DupValue(ctx, t);
        r = JS_Call(ctx, argv[0],
                    argc > 1 ? argv[1] : JS_UNDEFINED, 3,
                    args);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, args[1]);
        JS_FreeValue(ctx, args[2]);
        if (JS_IsException(r))
            return r;
        JS_FreeValue(ctx, r);
    }
    return JS_UNDEFINED;
}

/* ---------- Paint Worklet ---------- */
/* drawing state for one paint() call */
struct hd_paint_state {
    int bx, by, bw, bh; /* box rect (screen coords) */
    int op;             /* element opacity percent */
    double a, b, c, d, e, f; /* affine */
    int clip_x, clip_y, clip_w, clip_h;
    unsigned int fill, stroke;
    double fill_alpha, stroke_alpha, global_alpha;
    double line_width;
    /* path */
    double pts[512][2];
    int npts;
    int sub_start[32];
    int nsub;
    /* save stack */
    struct {
        double a, b, c, d, e, f;
        int clip_x, clip_y, clip_w, clip_h;
        unsigned int fill, stroke;
        double fill_alpha, stroke_alpha, global_alpha;
        double line_width;
    } stack[8];
    int nstack;
};
static struct hd_paint_state *g_hd_ps;

static int hd_parse_color(const char *s, unsigned int *rgb,
                          double *alpha)
{
    char buf[96];
    hd_lower(buf, s, (int)sizeof buf);
    *alpha = 1;
    if (buf[0] == '#') {
        unsigned int v = 0;
        int i, n = (int)strlen(buf) - 1;
        for (i = 1; buf[i]; i++) {
            char c = buf[i];
            int d = c >= '0' && c <= '9' ? c - '0' :
                    c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (d < 0)
                return 0;
            v = v * 16 + (unsigned int)d;
        }
        if (n == 3)
            *rgb = ((v >> 8 & 15) * 17 << 16) |
                   ((v >> 4 & 15) * 17 << 8) |
                   ((v & 15) * 17);
        else if (n == 6)
            *rgb = v;
        else if (n == 8) {
            *rgb = v >> 8;
            *alpha = (v & 255) / 255.0;
        } else
            return 0;
        return 1;
    }
    if (!strncmp(buf, "rgb", 3)) {
        double r, g, b, a = 1;
        char *p = strchr(buf, '(');
        if (!p)
            return 0;
        {
            const char *q = p + 1;
            double *dst[4] = {&r, &g, &b, &a};
            int i2;
            for (i2 = 0; i2 < 4; i2++) {
                const char *rest;
                while (*q == ' ' || *q == ',' || *q == '/')
                    q++;
                if (!hd_parse_num(q, dst[i2], &rest)) {
                    if (i2 < 3)
                        return 0;
                    break;
                }
                q = rest;
                if (*q == '%') {
                    if (i2 < 3)
                        *dst[i2] = *dst[i2] * 255 / 100;
                    q++;
                }
            }
        }
        *rgb = ((unsigned int)(r < 0 ? 0 : r > 255 ? 255 : r)
                << 16) |
               ((unsigned int)(g < 0 ? 0 : g > 255 ? 255 : g)
                << 8) |
               (unsigned int)(b < 0 ? 0 : b > 255 ? 255 : b);
        *alpha = a;
        return 1;
    }
    {
        static const struct { const char *n; unsigned int c; }
        named[] = {
            {"red", 0xff0000}, {"green", 0x008000},
            {"blue", 0x0000ff}, {"black", 0x000000},
            {"white", 0xffffff}, {"yellow", 0xffff00},
            {"cyan", 0x00ffff}, {"magenta", 0xff00ff},
            {"gray", 0x808080}, {"grey", 0x808080},
            {"orange", 0xffa500}, {"purple", 0x800080},
            {"pink", 0xffc0cb}, {"brown", 0xa52a2a},
            {"lime", 0x00ff00}, {"navy", 0x000080},
            {"teal", 0x008080}, {"olive", 0x808000},
            {"maroon", 0x800000}, {"aqua", 0x00ffff},
            {"fuchsia", 0xff00ff}, {"silver", 0xc0c0c0},
            {"gold", 0xffd700}, {"transparent", 0},
            {0, 0}
        };
        int i;
        for (i = 0; named[i].n; i++)
            if (hd_eq(buf, named[i].n)) {
                *rgb = named[i].c;
                if (hd_eq(buf, "transparent"))
                    *alpha = 0;
                return 1;
            }
    }
    return 0;
}
static void hd_fill_rect_clip(int x, int y, int w, int h,
                              unsigned int color, int op)
{
    struct hd_paint_state *ps = g_hd_ps;
    int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (!ps || op <= 0)
        return;
    if (x0 < ps->clip_x) x0 = ps->clip_x;
    if (y0 < ps->clip_y) y0 = ps->clip_y;
    if (x1 > ps->clip_x + ps->clip_w)
        x1 = ps->clip_x + ps->clip_w;
    if (y1 > ps->clip_y + ps->clip_h)
        y1 = ps->clip_y + ps->clip_h;
    if (y0 < houd_host_clip_top())
        y0 = houd_host_clip_top();
    if (y1 > houd_host_clip_bot())
        y1 = houd_host_clip_bot();
    if (x1 <= x0 || y1 <= y0)
        return;
    houd_host_fill(x0, y0, x1 - x0, y1 - y0, color, op);
}
static void hd_xform(double x, double y, double *ox,
                     double *oy)
{
    struct hd_paint_state *ps = g_hd_ps;
    *ox = ps->a * x + ps->c * y + ps->e + ps->bx;
    *oy = ps->b * x + ps->d * y + ps->f + ps->by;
}
static int hd_op_pct(double alpha)
{
    struct hd_paint_state *ps = g_hd_ps;
    double o = ps->op * ps->global_alpha * alpha;
    if (o < 0) o = 0;
    if (o > 100) o = 100;
    return (int)(o + 0.5);
}
/* axis-aligned rect through the affine (exact for
   translate/scale, bbox for rotate - stated) */
static void hd_paint_rect(double x, double y, double w,
                          double h, unsigned int color,
                          double alpha)
{
    double xs[4], ys[4], x0, x1, y0, y1;
    int i;
    hd_xform(x, y, &xs[0], &ys[0]);
    hd_xform(x + w, y, &xs[1], &ys[1]);
    hd_xform(x, y + h, &xs[2], &ys[2]);
    hd_xform(x + w, y + h, &xs[3], &ys[3]);
    x0 = x1 = xs[0];
    y0 = y1 = ys[0];
    for (i = 1; i < 4; i++) {
        if (xs[i] < x0) x0 = xs[i];
        if (xs[i] > x1) x1 = xs[i];
        if (ys[i] < y0) y0 = ys[i];
        if (ys[i] > y1) y1 = ys[i];
    }
    hd_fill_rect_clip((int)floor(x0), (int)floor(y0),
                      (int)ceil(x1) - (int)floor(x0),
                      (int)ceil(y1) - (int)floor(y0),
                      color, hd_op_pct(alpha));
}
static void hd_path_add(double x, double y)
{
    struct hd_paint_state *ps = g_hd_ps;
    double ox, oy;
    if (ps->npts >= 512)
        return;
    hd_xform(x, y, &ox, &oy);
    ps->pts[ps->npts][0] = ox;
    ps->pts[ps->npts][1] = oy;
    ps->npts++;
}
static void hd_path_fill(unsigned int color, double alpha)
{
    struct hd_paint_state *ps = g_hd_ps;
    double miny = 1e9, maxy = -1e9;
    int i, y;
    if (ps->npts < 3)
        return;
    for (i = 0; i < ps->npts; i++) {
        if (ps->pts[i][1] < miny) miny = ps->pts[i][1];
        if (ps->pts[i][1] > maxy) maxy = ps->pts[i][1];
    }
    for (y = (int)floor(miny); y < (int)ceil(maxy); y++) {
        double xs[64];
        int nx = 0, s;
        double yc = y + 0.5;
        for (s = 0; s < ps->nsub; s++) {
            int a = ps->sub_start[s];
            int b = s + 1 < ps->nsub
                        ? ps->sub_start[s + 1]
                        : ps->npts;
            int j;
            for (j = a; j < b; j++) {
                int k = j + 1 < b ? j + 1 : a;
                double y0 = ps->pts[j][1], y1 = ps->pts[k][1];
                if ((y0 <= yc && y1 > yc) ||
                    (y1 <= yc && y0 > yc)) {
                    double t = (yc - y0) / (y1 - y0);
                    if (nx < 64)
                        xs[nx++] = ps->pts[j][0] +
                            t * (ps->pts[k][0] -
                                 ps->pts[j][0]);
                }
            }
        }
        /* sort + even-odd spans */
        {
            int a2, b2;
            for (a2 = 1; a2 < nx; a2++) {
                double v = xs[a2];
                for (b2 = a2 - 1; b2 >= 0 && xs[b2] > v;
                     b2--)
                    xs[b2 + 1] = xs[b2];
                xs[b2 + 1] = v;
            }
            for (a2 = 0; a2 + 1 < nx; a2 += 2)
                hd_fill_rect_clip((int)floor(xs[a2]), y,
                                  (int)ceil(xs[a2 + 1]) -
                                      (int)floor(xs[a2]),
                                  1, color, hd_op_pct(alpha));
        }
    }
}
static void hd_path_stroke(unsigned int color, double alpha)
{
    struct hd_paint_state *ps = g_hd_ps;
    int s, lw = (int)(ps->line_width + 0.5);
    if (lw < 1)
        lw = 1;
    for (s = 0; s < ps->nsub; s++) {
        int a = ps->sub_start[s];
        int b = s + 1 < ps->nsub ? ps->sub_start[s + 1]
                                 : ps->npts;
        int j;
        for (j = a; j + 1 < b; j++) {
            double x0 = ps->pts[j][0], y0 = ps->pts[j][1];
            double x1 = ps->pts[j + 1][0],
                   y1 = ps->pts[j + 1][1];
            double dx = x1 - x0, dy = y1 - y0;
            double len = sqrt(dx * dx + dy * dy);
            int steps = (int)(len + 1), i;
            if (steps < 1)
                steps = 1;
            if (steps > 4096)
                steps = 4096;
            for (i = 0; i <= steps; i++) {
                int cx = (int)(x0 + dx * i / steps);
                int cy = (int)(y0 + dy * i / steps);
                hd_fill_rect_clip(cx - lw / 2, cy - lw / 2,
                                  lw, lw, color,
                                  hd_op_pct(alpha));
            }
        }
    }
}

/* paint ctx JS bindings (worklet realm) */
static double hd_arg_num(JSContext *ctx, JSValueConst v)
{
    double d = 0;
    JS_ToFloat64(ctx, &d, v);
    return d;
}
static JSValue hd_ctx_fill_rect(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv,
                                int magic)
{
    struct hd_paint_state *ps = g_hd_ps;
    double x, y, w, h;
    (void)t;
    if (!ps || argc < 4)
        return JS_UNDEFINED;
    x = hd_arg_num(ctx, argv[0]);
    y = hd_arg_num(ctx, argv[1]);
    w = hd_arg_num(ctx, argv[2]);
    h = hd_arg_num(ctx, argv[3]);
    if (magic == 0) {
        hd_paint_rect(x, y, w, h, ps->fill, ps->fill_alpha);
    } else if (magic == 1) {
        double lw = ps->line_width;
        hd_paint_rect(x, y, w, lw, ps->stroke,
                      ps->stroke_alpha);
        hd_paint_rect(x, y + h - lw, w, lw, ps->stroke,
                      ps->stroke_alpha);
        hd_paint_rect(x, y, lw, h, ps->stroke,
                      ps->stroke_alpha);
        hd_paint_rect(x + w - lw, y, lw, h, ps->stroke,
                      ps->stroke_alpha);
    }
    /* magic 2 clearRect: stated no-op */
    return JS_UNDEFINED;
}
static JSValue hd_ctx_path(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv,
                           int magic)
{
    struct hd_paint_state *ps = g_hd_ps;
    (void)t;
    if (!ps)
        return JS_UNDEFINED;
    switch (magic) {
    case 0: /* beginPath */
        ps->npts = 0;
        ps->nsub = 0;
        break;
    case 1: /* moveTo */
        if (argc >= 2 && ps->nsub < 32) {
            ps->sub_start[ps->nsub++] = ps->npts;
            hd_path_add(hd_arg_num(ctx, argv[0]),
                        hd_arg_num(ctx, argv[1]));
        }
        break;
    case 2: /* lineTo */
        if (argc >= 2) {
            if (ps->nsub == 0 && ps->nsub < 32)
                ps->sub_start[ps->nsub++] = 0;
            hd_path_add(hd_arg_num(ctx, argv[0]),
                        hd_arg_num(ctx, argv[1]));
        }
        break;
    case 3: /* closePath */
        if (ps->nsub > 0) {
            int a = ps->sub_start[ps->nsub - 1];
            if (ps->npts > a && ps->npts < 512) {
                ps->pts[ps->npts][0] = ps->pts[a][0];
                ps->pts[ps->npts][1] = ps->pts[a][1];
                ps->npts++;
            }
        }
        break;
    case 4: case 5: { /* arc / ellipse */
        double cx, cy, rx, ry, a0, a1;
        int ccw = 0, i, steps;
        if (magic == 4) {
            if (argc < 5)
                break;
            cx = hd_arg_num(ctx, argv[0]);
            cy = hd_arg_num(ctx, argv[1]);
            rx = ry = hd_arg_num(ctx, argv[2]);
            a0 = hd_arg_num(ctx, argv[3]);
            a1 = hd_arg_num(ctx, argv[4]);
            if (argc > 5)
                ccw = JS_ToBool(ctx, argv[5]);
        } else {
            if (argc < 7)
                break;
            cx = hd_arg_num(ctx, argv[0]);
            cy = hd_arg_num(ctx, argv[1]);
            rx = hd_arg_num(ctx, argv[2]);
            ry = hd_arg_num(ctx, argv[3]);
            /* rotation ignored (stated) */
            a0 = hd_arg_num(ctx, argv[4]);
            a1 = hd_arg_num(ctx, argv[5]);
            if (argc > 6)
                ccw = JS_ToBool(ctx, argv[6]);
        }
        {
            double sweep = a1 - a0;
            const double PI = 3.141592653589793;
            if (!ccw) {
                while (sweep < 0)
                    sweep += 2 * PI;
                if (sweep > 2 * PI)
                    sweep = 2 * PI;
            } else {
                while (sweep > 0)
                    sweep -= 2 * PI;
                if (sweep < -2 * PI)
                    sweep = -2 * PI;
            }
            steps = 48;
            if (ps->nsub == 0)
                ps->sub_start[ps->nsub++] = ps->npts;
            for (i = 0; i <= steps; i++) {
                double a = a0 + sweep * i / steps;
                hd_path_add(cx + rx * cos(a),
                            cy + ry * sin(a));
            }
        }
        break;
    }
    case 6: /* rect */
        if (argc >= 4) {
            double x = hd_arg_num(ctx, argv[0]);
            double y = hd_arg_num(ctx, argv[1]);
            double w = hd_arg_num(ctx, argv[2]);
            double h = hd_arg_num(ctx, argv[3]);
            if (ps->nsub < 32)
                ps->sub_start[ps->nsub++] = ps->npts;
            hd_path_add(x, y);
            hd_path_add(x + w, y);
            hd_path_add(x + w, y + h);
            hd_path_add(x, y + h);
            hd_path_add(x, y);
        }
        break;
    case 7: /* fill */
        hd_path_fill(ps->fill, ps->fill_alpha);
        break;
    case 8: /* stroke */
        hd_path_stroke(ps->stroke, ps->stroke_alpha);
        break;
    case 9: /* clip: rectangular bbox of path (stated) */
        if (ps->npts > 0) {
            double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
            int i;
            for (i = 0; i < ps->npts; i++) {
                if (ps->pts[i][0] < x0) x0 = ps->pts[i][0];
                if (ps->pts[i][1] < y0) y0 = ps->pts[i][1];
                if (ps->pts[i][0] > x1) x1 = ps->pts[i][0];
                if (ps->pts[i][1] > y1) y1 = ps->pts[i][1];
            }
            if ((int)x0 > ps->clip_x) {
                ps->clip_w -= (int)x0 - ps->clip_x;
                ps->clip_x = (int)x0;
            }
            if ((int)y0 > ps->clip_y) {
                ps->clip_h -= (int)y0 - ps->clip_y;
                ps->clip_y = (int)y0;
            }
            if ((int)x1 < ps->clip_x + ps->clip_w)
                ps->clip_w = (int)x1 - ps->clip_x;
            if ((int)y1 < ps->clip_y + ps->clip_h)
                ps->clip_h = (int)y1 - ps->clip_y;
            if (ps->clip_w < 0) ps->clip_w = 0;
            if (ps->clip_h < 0) ps->clip_h = 0;
        }
        break;
    }
    return JS_UNDEFINED;
}
static JSValue hd_ctx_state(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv,
                            int magic)
{
    struct hd_paint_state *ps = g_hd_ps;
    (void)t;
    if (!ps)
        return JS_UNDEFINED;
    switch (magic) {
    case 0: /* save */
        if (ps->nstack < 8) {
            int i = ps->nstack++;
            ps->stack[i].a = ps->a; ps->stack[i].b = ps->b;
            ps->stack[i].c = ps->c; ps->stack[i].d = ps->d;
            ps->stack[i].e = ps->e; ps->stack[i].f = ps->f;
            ps->stack[i].clip_x = ps->clip_x;
            ps->stack[i].clip_y = ps->clip_y;
            ps->stack[i].clip_w = ps->clip_w;
            ps->stack[i].clip_h = ps->clip_h;
            ps->stack[i].fill = ps->fill;
            ps->stack[i].stroke = ps->stroke;
            ps->stack[i].fill_alpha = ps->fill_alpha;
            ps->stack[i].stroke_alpha = ps->stroke_alpha;
            ps->stack[i].global_alpha = ps->global_alpha;
            ps->stack[i].line_width = ps->line_width;
        }
        break;
    case 1: /* restore */
        if (ps->nstack > 0) {
            int i = --ps->nstack;
            ps->a = ps->stack[i].a; ps->b = ps->stack[i].b;
            ps->c = ps->stack[i].c; ps->d = ps->stack[i].d;
            ps->e = ps->stack[i].e; ps->f = ps->stack[i].f;
            ps->clip_x = ps->stack[i].clip_x;
            ps->clip_y = ps->stack[i].clip_y;
            ps->clip_w = ps->stack[i].clip_w;
            ps->clip_h = ps->stack[i].clip_h;
            ps->fill = ps->stack[i].fill;
            ps->stroke = ps->stack[i].stroke;
            ps->fill_alpha = ps->stack[i].fill_alpha;
            ps->stroke_alpha = ps->stack[i].stroke_alpha;
            ps->global_alpha = ps->stack[i].global_alpha;
            ps->line_width = ps->stack[i].line_width;
        }
        break;
    case 2: /* translate */
        if (argc >= 2) {
            double x = hd_arg_num(ctx, argv[0]);
            double y = hd_arg_num(ctx, argv[1]);
            ps->e += ps->a * x + ps->c * y;
            ps->f += ps->b * x + ps->d * y;
        }
        break;
    case 3: /* scale */
        if (argc >= 1) {
            double x = hd_arg_num(ctx, argv[0]);
            double y = argc > 1 ? hd_arg_num(ctx, argv[1])
                                : x;
            ps->a *= x; ps->b *= x;
            ps->c *= y; ps->d *= y;
        }
        break;
    case 4: /* rotate */
        if (argc >= 1) {
            double a = hd_arg_num(ctx, argv[0]);
            double cs = cos(a), sn = sin(a);
            double na = ps->a * cs + ps->c * sn;
            double nb = ps->b * cs + ps->d * sn;
            double nc = -ps->a * sn + ps->c * cs;
            double nd = -ps->b * sn + ps->d * cs;
            ps->a = na; ps->b = nb; ps->c = nc; ps->d = nd;
        }
        break;
    case 5: /* setTransform */
        if (argc >= 6) {
            ps->a = hd_arg_num(ctx, argv[0]);
            ps->b = hd_arg_num(ctx, argv[1]);
            ps->c = hd_arg_num(ctx, argv[2]);
            ps->d = hd_arg_num(ctx, argv[3]);
            ps->e = hd_arg_num(ctx, argv[4]);
            ps->f = hd_arg_num(ctx, argv[5]);
        }
        break;
    case 6: /* resetTransform */
        ps->a = ps->d = 1;
        ps->b = ps->c = ps->e = ps->f = 0;
        break;
    }
    return JS_UNDEFINED;
}
static JSValue hd_ctx_style_set(JSContext *ctx,
                                JSValueConst t,
                                JSValueConst v, int magic)
{
    struct hd_paint_state *ps = g_hd_ps;
    const char *s;
    unsigned int rgb;
    double alpha;
    (void)t;
    if (!ps)
        return JS_UNDEFINED;
    s = JS_ToCString(ctx, v);
    if (s && hd_parse_color(s, &rgb, &alpha)) {
        if (magic == 0) {
            ps->fill = rgb;
            ps->fill_alpha = alpha;
        } else {
            ps->stroke = rgb;
            ps->stroke_alpha = alpha;
        }
    }
    if (s)
        JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
static JSValue hd_ctx_style_get(JSContext *ctx,
                                JSValueConst t, int magic)
{
    struct hd_paint_state *ps = g_hd_ps;
    char buf[32];
    unsigned int c = !ps ? 0 :
                     magic == 0 ? ps->fill : ps->stroke;
    (void)t;
    snprintf(buf, sizeof buf, "#%06x", c);
    return JS_NewString(ctx, buf);
}
static JSValue hd_ctx_num_set(JSContext *ctx, JSValueConst t,
                              JSValueConst v, int magic)
{
    struct hd_paint_state *ps = g_hd_ps;
    double d = hd_arg_num(ctx, v);
    (void)t;
    if (!ps)
        return JS_UNDEFINED;
    if (magic == 0)
        ps->global_alpha = d < 0 ? 0 : d > 1 ? 1 : d;
    else
        ps->line_width = d;
    return JS_UNDEFINED;
}
static JSValue hd_ctx_num_get(JSContext *ctx, JSValueConst t,
                              int magic)
{
    struct hd_paint_state *ps = g_hd_ps;
    (void)t;
    if (!ps)
        return JS_NewFloat64(ctx, 1);
    return JS_NewFloat64(ctx, magic == 0
                                  ? ps->global_alpha
                                  : ps->line_width);
}
static const JSCFunctionListEntry hd_ctx_proto[] = {
    JS_CFUNC_MAGIC_DEF("fillRect", 4, hd_ctx_fill_rect, 0),
    JS_CFUNC_MAGIC_DEF("strokeRect", 4, hd_ctx_fill_rect, 1),
    JS_CFUNC_MAGIC_DEF("clearRect", 4, hd_ctx_fill_rect, 2),
    JS_CFUNC_MAGIC_DEF("beginPath", 0, hd_ctx_path, 0),
    JS_CFUNC_MAGIC_DEF("moveTo", 2, hd_ctx_path, 1),
    JS_CFUNC_MAGIC_DEF("lineTo", 2, hd_ctx_path, 2),
    JS_CFUNC_MAGIC_DEF("closePath", 0, hd_ctx_path, 3),
    JS_CFUNC_MAGIC_DEF("arc", 5, hd_ctx_path, 4),
    JS_CFUNC_MAGIC_DEF("ellipse", 7, hd_ctx_path, 5),
    JS_CFUNC_MAGIC_DEF("rect", 4, hd_ctx_path, 6),
    JS_CFUNC_MAGIC_DEF("fill", 0, hd_ctx_path, 7),
    JS_CFUNC_MAGIC_DEF("stroke", 0, hd_ctx_path, 8),
    JS_CFUNC_MAGIC_DEF("clip", 0, hd_ctx_path, 9),
    JS_CFUNC_MAGIC_DEF("save", 0, hd_ctx_state, 0),
    JS_CFUNC_MAGIC_DEF("restore", 0, hd_ctx_state, 1),
    JS_CFUNC_MAGIC_DEF("translate", 2, hd_ctx_state, 2),
    JS_CFUNC_MAGIC_DEF("scale", 2, hd_ctx_state, 3),
    JS_CFUNC_MAGIC_DEF("rotate", 1, hd_ctx_state, 4),
    JS_CFUNC_MAGIC_DEF("setTransform", 6, hd_ctx_state, 5),
    JS_CFUNC_MAGIC_DEF("resetTransform", 0, hd_ctx_state, 6),
    JS_CGETSET_MAGIC_DEF("fillStyle", hd_ctx_style_get,
                         hd_ctx_style_set, 0),
    JS_CGETSET_MAGIC_DEF("strokeStyle", hd_ctx_style_get,
                         hd_ctx_style_set, 1),
    JS_CGETSET_MAGIC_DEF("globalAlpha", hd_ctx_num_get,
                         hd_ctx_num_set, 0),
    JS_CGETSET_MAGIC_DEF("lineWidth", hd_ctx_num_get,
                         hd_ctx_num_set, 1),
};

static JSValue hd_register_paint(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    const char *ns;
    char name[40];
    struct hd_painter *p;
    JSValue ips;
    (void)t;
    if (argc < 2)
        return JS_ThrowTypeError(ctx,
                                 "name and class required");
    ns = JS_ToCString(ctx, argv[0]);
    if (!ns)
        return JS_EXCEPTION;
    hd_scopy(name, ns, (int)sizeof name);
    JS_FreeCString(ctx, ns);
    if (!JS_IsFunction(ctx, argv[1]))
        return JS_ThrowTypeError(ctx, "class required");
    if (g_hd.npainters >= HOUD_MAX_PAINTERS)
        return JS_ThrowRangeError(ctx, "too many painters");
    p = &g_hd.painters[g_hd.npainters];
    memset(p, 0, sizeof *p);
    hd_scopy(p->name, name, (int)sizeof p->name);
    p->ctor = JS_DupValue(ctx, argv[1]);
    ips = JS_GetPropertyStr(ctx, argv[1], "inputProperties");
    if (JS_IsArray(ctx, ips)) {
        JSValue lv = JS_GetPropertyStr(ctx, ips, "length");
        int n = 0, i;
        JS_ToInt32(ctx, &n, lv);
        JS_FreeValue(ctx, lv);
        for (i = 0; i < n && p->n_input_props < 8; i++) {
            JSValue v = JS_GetPropertyUint32(ctx, ips,
                                             (uint32_t)i);
            const char *s = JS_ToCString(ctx, v);
            if (s) {
                hd_scopy(p->input_props[p->n_input_props++],
                         s, HOUD_NAME_MAX);
                JS_FreeCString(ctx, s);
            }
            JS_FreeValue(ctx, v);
        }
    }
    JS_FreeValue(ctx, ips);
    g_hd.npainters++;
    {
        char m[80];
        snprintf(m, sizeof m, "houdini registerPaint %s",
                 name);
        js_host_marker(m);
    }
    return JS_UNDEFINED;
}
static JSValue hd_wk_console(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    char buf[256];
    int i, o = 0;
    (void)t;
    buf[0] = 0;
    for (i = 0; i < argc; i++) {
        const char *s = JS_ToCString(ctx, argv[i]);
        if (s) {
            o += snprintf(buf + o, sizeof buf - (size_t)o,
                          "%s%s", i ? " " : "", s);
            JS_FreeCString(ctx, s);
        }
    }
    js_host_console(0, buf);
    return JS_UNDEFINED;
}
/* worklet realm bootstrap: Typed OM value classes the
   painter sees in properties/arguments */
/* globalThis assignment, not class declarations:
   lexical class bindings are not global-object
   properties, and hd_wk_typed looks the ctors up on
   the global object */
static const char hd_wk_bootstrap[] =
    "globalThis.CSSUnitValue=class{constructor(v,u){"
    "this.value=v;this.unit=u;}toString(){return "
    "this.value+(this.unit=='percent'?'%':"
    "this.unit=='number'?'':this.unit);}};"
    "globalThis.CSSKeywordValue=class{constructor(v){"
    "this.value=v;}toString(){return this.value;}};"
    "globalThis.CSSUnparsedValue=class{constructor(v){"
    "this._v=v;}toString(){return this._v;}};"
    "globalThis.CSSNumericValue=class{};"
    "globalThis.CSSStyleValue=class{};";
static int hd_wk_ensure(void)
{
    JSValue glob, r;
    JSClassDef def;
    JSValue proto;
    if (g_hd.wk_ctx)
        return 1;
    g_hd.wk_rt = JS_NewRuntime();
    if (!g_hd.wk_rt)
        return 0;
    g_hd.wk_ctx = JS_NewContext(g_hd.wk_rt);
    if (!g_hd.wk_ctx)
        return 0;
    glob = JS_GetGlobalObject(g_hd.wk_ctx);
    JS_SetPropertyStr(g_hd.wk_ctx, glob, "registerPaint",
                      JS_NewCFunction(g_hd.wk_ctx,
                                      hd_register_paint,
                                      "registerPaint", 2));
    JS_SetPropertyStr(g_hd.wk_ctx, glob,
                      "devicePixelRatio",
                      JS_NewInt32(g_hd.wk_ctx, 1));
    {
        JSValue cons = JS_NewObject(g_hd.wk_ctx);
        JS_SetPropertyStr(g_hd.wk_ctx, cons, "log",
                          JS_NewCFunction(g_hd.wk_ctx,
                                          hd_wk_console,
                                          "log", 1));
        JS_SetPropertyStr(g_hd.wk_ctx, cons, "error",
                          JS_NewCFunction(g_hd.wk_ctx,
                                          hd_wk_console,
                                          "error", 1));
        JS_SetPropertyStr(g_hd.wk_ctx, glob, "console",
                          cons);
    }
    /* paint ctx class in this runtime */
    JS_NewClassID(&g_hd_ctx_id);
    memset(&def, 0, sizeof def);
    def.class_name = "PaintRenderingContext2D";
    JS_NewClass(g_hd.wk_rt, g_hd_ctx_id, &def);
    proto = JS_NewObject(g_hd.wk_ctx);
    JS_SetPropertyFunctionList(
        g_hd.wk_ctx, proto, hd_ctx_proto,
        (int)(sizeof hd_ctx_proto / sizeof hd_ctx_proto[0]));
    JS_SetClassProto(g_hd.wk_ctx, g_hd_ctx_id, proto);
    r = JS_Eval(g_hd.wk_ctx, hd_wk_bootstrap,
                strlen(hd_wk_bootstrap), "<houdini-wk>",
                JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(r))
        JS_FreeValue(g_hd.wk_ctx, r);
    JS_FreeValue(g_hd.wk_ctx, glob);
    return 1;
}
/* fetch a worklet module: http(s) same-origin or data: */
static int hd_fetch_module(const char *ref, char **out,
                           int *out_len)
{
    char url[512], final_url[512];
    char hdrs[1024];
    int status = 0, hlen = 0;
    *out = 0;
    *out_len = 0;
    if (!strncmp(ref, "data:", 5)) {
        const char *comma = strchr(ref, ',');
        const char *data;
        int len;
        if (!comma)
            return -1;
        data = comma + 1;
        if (strstr(ref, ";base64") &&
            strstr(ref, ";base64") < comma) {
            /* base64 decode */
            static const char *b64 =
                "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                "abcdefghijklmnopqrstuvwxyz0123456789+/";
            int cap = (int)strlen(data) * 3 / 4 + 4;
            char *buf = malloc((size_t)cap);
            int o = 0, acc = 0, nacc = 0;
            const char *p;
            if (!buf)
                return -1;
            for (p = data; *p; p++) {
                const char *q = strchr(b64, *p);
                if (!q)
                    continue;
                acc = (acc << 6) | (int)(q - b64);
                nacc += 6;
                if (nacc >= 8) {
                    nacc -= 8;
                    buf[o++] = (char)(acc >> nacc);
                }
            }
            buf[o] = 0;
            *out = buf;
            *out_len = o;
            return 0;
        }
        len = (int)strlen(data);
        *out = malloc((size_t)len + 1);
        if (!*out)
            return -1;
        memcpy(*out, data, (size_t)len + 1);
        *out_len = len;
        return 0;
    }
    if (sw_host_resolve(g_hd.page_url, ref, url,
                        (int)sizeof url) != 0)
        return -1;
    /* same-origin check against page url */
    {
        char po[320], uo[320];
        const char *p;
        int n;
        p = strstr(g_hd.page_url, "://");
        n = p ? (int)(strchr(p + 3, '/') ?
                           strchr(p + 3, '/') -
                               g_hd.page_url
                           : (int)strlen(g_hd.page_url))
              : 0;
        if (n > 319) n = 319;
        memcpy(po, g_hd.page_url, (size_t)n);
        po[n] = 0;
        p = strstr(url, "://");
        n = p ? (int)(strchr(p + 3, '/') ?
                           strchr(p + 3, '/') - url
                           : (int)strlen(url))
              : 0;
        if (n > 319) n = 319;
        memcpy(uo, url, (size_t)n);
        uo[n] = 0;
        if (strcmp(po, uo))
            return -2;
    }
    {
        struct fm_ctx fctx;
        fm_ctx_init(&fctx, g_hd.page_url,
                    fm_current_policy(), "same-origin",
                    "script", 0);
        fm_arm(&fctx);
    }
    if (sw_host_net_fetch(url, "GET", "", 0, 0, 0, &status,
                          hdrs, (int)sizeof hdrs, &hlen,
                          out, out_len, final_url,
                          (int)sizeof final_url) != 0) {
        fm_disarm();
        return -1;
    }
    fm_disarm();
    if (status < 200 || status >= 300) {
        free(*out);
        *out = 0;
        return -1;
    }
    if (*out_len > HOUD_MODULE_MAX) {
        free(*out);
        *out = 0;
        return -1;
    }
    return 0;
}
struct hd_module_job {
    char *script;
    int len;
    char url[512];
    int ok;
};
static void hd_module_eval(void *arg)
{
    struct hd_module_job *job = arg;
    JSValue r;
    if (!hd_wk_ensure()) {
        job->ok = 0;
        return;
    }
    r = JS_Eval(g_hd.wk_ctx, job->script, (size_t)job->len,
                job->url, JS_EVAL_TYPE_GLOBAL);
    job->ok = !JS_IsException(r);
    if (!job->ok) {
        JSValue e = JS_GetException(g_hd.wk_ctx);
        const char *s = JS_ToCString(g_hd.wk_ctx, e);
        char m[200];
        snprintf(m, sizeof m, "houdini module error %s",
                 s ? s : "?");
        js_host_marker(m);
        if (s)
            JS_FreeCString(g_hd.wk_ctx, s);
        JS_FreeValue(g_hd.wk_ctx, e);
    }
    if (!JS_IsException(r))
        JS_FreeValue(g_hd.wk_ctx, r);
}

/* build a realm Typed OM value from CSS text */
static JSValue hd_wk_typed(const char *text)
{
    JSContext *ctx = g_hd.wk_ctx;
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue ctor, args[2], r;
    char buf[128];
    double v;
    const char *rest;
    hd_scopy(buf, hd_ws(text), (int)sizeof buf);
    hd_trim(buf);
    if (hd_parse_num(buf, &v, &rest)) {
        char unit[16];
        hd_lower(unit, rest, (int)sizeof unit);
        if (!unit[0])
            hd_scopy(unit, "number", (int)sizeof unit);
        else if (hd_eq(unit, "%"))
            hd_scopy(unit, "percent", (int)sizeof unit);
        if (hd_unit_cat(unit, 0)) {
            ctor = JS_GetPropertyStr(ctx, glob,
                                     "CSSUnitValue");
            args[0] = JS_NewFloat64(ctx, v);
            args[1] = JS_NewString(ctx, unit);
            r = JS_CallConstructor(ctx, ctor, 2, args);
            JS_FreeValue(ctx, args[0]);
            JS_FreeValue(ctx, args[1]);
            JS_FreeValue(ctx, ctor);
            JS_FreeValue(ctx, glob);
            return r;
        }
    }
    {
        int i, kw = buf[0] != 0;
        for (i = 0; buf[i]; i++) {
            char c = buf[i];
            if (!((c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' ||
                  c == '_'))
                kw = 0;
        }
        ctor = JS_GetPropertyStr(
            ctx, glob,
            kw ? "CSSKeywordValue" : "CSSUnparsedValue");
        args[0] = JS_NewString(ctx, buf);
        r = JS_CallConstructor(ctx, ctor, 1, args);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, ctor);
        JS_FreeValue(ctx, glob);
        return r;
    }
}
struct hd_paint_job {
    struct hd_painter *p;
    const char *args;
    const struct houd_custom *props;
    int nprops;
    int w, h;
    int ok;
};
static void hd_paint_run(void *arg)
{
    struct hd_paint_job *job = arg;
    JSContext *ctx = g_hd.wk_ctx;
    JSValue ctxobj, size, props, argsarr, fn, r;
    int i;
    job->ok = 0;
    if (!JS_IsFunction(ctx, job->p->ctor))
        return;
    if (!job->p->inst_filled) {
        job->p->instance =
            JS_CallConstructor(ctx, job->p->ctor, 0, 0);
        if (JS_IsException(job->p->instance)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            return;
        }
        job->p->inst_filled = 1;
    }
    fn = JS_GetPropertyStr(ctx, job->p->instance, "paint");
    if (!JS_IsFunction(ctx, fn)) {
        JS_FreeValue(ctx, fn);
        return;
    }
    ctxobj = JS_NewObjectClass(ctx, g_hd_ctx_id);
    size = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, size, "width",
                      JS_NewInt32(ctx, job->w));
    JS_SetPropertyStr(ctx, size, "height",
                      JS_NewInt32(ctx, job->h));
    /* properties map: get(name)/has(name) over a plain
       object of Typed OM values */
    props = JS_NewObject(ctx);
    {
        JSValue store = JS_NewObject(ctx);
        for (i = 0; i < job->p->n_input_props; i++) {
            const char *nm = job->p->input_props[i];
            const char *val = 0;
            int j;
            for (j = 0; j < job->nprops; j++)
                if (hd_eq(job->props[j].name, nm))
                    val = job->props[j].val;
            if (!val) {
                char initial[HOUD_VAL_MAX];
                if (houd_registered(nm, 0, initial,
                                    (int)sizeof initial))
                    JS_SetPropertyStr(
                        ctx, store, nm,
                        hd_wk_typed(initial));
                else
                    JS_SetPropertyStr(ctx, store, nm,
                                      JS_NULL);
            } else {
                JS_SetPropertyStr(ctx, store, nm,
                                  hd_wk_typed(val));
            }
        }
        JS_SetPropertyStr(ctx, props, "_store", store);
        {
            static const char getjs[] =
                "(function(s){return function(n){"
                "return n in s?s[n]:null;};})";
            JSValue gf = JS_Eval(ctx, getjs, strlen(getjs),
                                 "<houdini>", 0);
            JSValue g = JS_Call(ctx, gf, JS_UNDEFINED, 1,
                                &store);
            JS_SetPropertyStr(ctx, props, "get", g);
            JS_FreeValue(ctx, gf);
        }
    }
    /* arguments: split paint() args at top commas */
    argsarr = JS_NewArray(ctx);
    if (job->args && job->args[0]) {
        char toks[8][96];
        int nt = 0, depth = 0, start = 0, i2;
        const char *a = job->args;
        for (i2 = 0;; i2++) {
            char c = a[i2];
            if (c == '(')
                depth++;
            else if (c == ')')
                depth--;
            if ((c == ',' && depth == 0) || c == 0) {
                int len = i2 - start;
                if (len > 95)
                    len = 95;
                if (nt < 8) {
                    memcpy(toks[nt], a + start, (size_t)len);
                    toks[nt][len] = 0;
                    nt++;
                }
                start = i2 + 1;
                if (!c)
                    break;
            }
        }
        for (i = 0; i < nt; i++)
            JS_SetPropertyUint32(ctx, argsarr, (uint32_t)i,
                                 hd_wk_typed(toks[i]));
    }
    {
        JSValue callargs[4];
        callargs[0] = ctxobj;
        callargs[1] = size;
        callargs[2] = props;
        callargs[3] = argsarr;
        r = JS_Call(ctx, fn, job->p->instance, 4, callargs);
    }
    if (JS_IsException(r)) {
        JSValue e = JS_GetException(ctx);
        const char *s = JS_ToCString(ctx, e);
        char m[200];
        snprintf(m, sizeof m, "houdini paint error %s",
                 s ? s : "?");
        js_host_marker(m);
        if (s)
            JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, e);
    } else {
        job->ok = 1;
    }
    if (!JS_IsException(r))
        JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, ctxobj);
    JS_FreeValue(ctx, size);
    JS_FreeValue(ctx, props);
    JS_FreeValue(ctx, argsarr);
}
int houd_paint(const char *name, const char *args,
               int x, int y, int w, int h, int op,
               const struct houd_custom *props, int nprops,
               int cx, int cy, int cw, int ch)
{
    struct hd_painter *p = 0;
    struct hd_paint_state ps;
    struct hd_paint_job job;
    int i;
    if (!g_hd.wk_ctx || g_hd.paint_depth > 0)
        return 0;
    for (i = 0; i < g_hd.npainters; i++)
        if (hd_eq(g_hd.painters[i].name, name))
            p = &g_hd.painters[i];
    if (!p)
        return 0;
    memset(&ps, 0, sizeof ps);
    ps.bx = x; ps.by = y; ps.bw = w; ps.bh = h;
    ps.op = op;
    ps.a = ps.d = 1;
    /* CSSBG-S3: clip to the layer's clip box,
       which may be smaller than the tile */
    ps.clip_x = cx; ps.clip_y = cy;
    ps.clip_w = cw; ps.clip_h = ch;
    ps.fill = 0;
    ps.stroke = 0;
    ps.fill_alpha = ps.stroke_alpha = 1;
    ps.global_alpha = 1;
    ps.line_width = 1;
    g_hd_ps = &ps;
    g_hd.paint_depth++;
    job.p = p;
    job.args = args;
    job.props = props;
    job.nprops = nprops;
    job.w = w;
    job.h = h;
    job.ok = 0;
    if (js_on_js_stack())
        hd_paint_run(&job);
    else
        js_burst_call(hd_paint_run, &job);
    g_hd.paint_depth--;
    g_hd_ps = 0;
    return job.ok;
}

/* ---------- CSS namespace object ---------- */
static JSValue hd_css_register(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    JSValue v;
    char name[48], syntax[96], initial[HOUD_VAL_MAX];
    int inherits = 0, has_initial = 0, rc;
    (void)t;
    if (argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(ctx, "definition required");
    name[0] = syntax[0] = initial[0] = 0;
    v = JS_GetPropertyStr(ctx, argv[0], "name");
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) {
            hd_scopy(name, s, (int)sizeof name);
            JS_FreeCString(ctx, s);
        }
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, argv[0], "syntax");
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) {
            hd_scopy(syntax, s, (int)sizeof syntax);
            JS_FreeCString(ctx, s);
        }
    }
    JS_FreeValue(ctx, v);
    if (!syntax[0])
        hd_scopy(syntax, "*", (int)sizeof syntax);
    v = JS_GetPropertyStr(ctx, argv[0], "inherits");
    inherits = JS_ToBool(ctx, v);
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, argv[0], "initialValue");
    if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
        struct hd_val *hv = hd_val_of(v);
        if (hv) {
            hd_val_to_string(hv, initial,
                             (int)sizeof initial);
            has_initial = 1;
        } else {
            const char *s = JS_ToCString(ctx, v);
            if (s) {
                hd_scopy(initial, s, (int)sizeof initial);
                has_initial = 1;
                JS_FreeCString(ctx, s);
            }
        }
    }
    JS_FreeValue(ctx, v);
    rc = hd_register(name, syntax, inherits, initial,
                     has_initial);
    switch (rc) {
    case 0: {
        char m[96];
        snprintf(m, sizeof m, "houdini registerProperty %s",
                 name);
        js_host_marker(m);
        return JS_UNDEFINED;
    }
    case -1:
        return hd_throw_dom(ctx, "SyntaxError",
                            "invalid property name");
    case -2:
        return hd_throw_dom(ctx, "InvalidModificationError",
                            "property already registered");
    case -3:
        return hd_throw_dom(ctx, "SyntaxError",
                            "invalid syntax");
    case -4:
        return hd_throw_dom(ctx, "SyntaxError",
                            "initialValue required and "
                            "must match syntax");
    default:
        return JS_ThrowRangeError(ctx,
                                  "too many registered "
                                  "properties");
    }
}
static JSValue hd_promise_resolved(JSContext *ctx)
{
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue prom = JS_GetPropertyStr(ctx, glob, "Promise");
    JSValue res = JS_GetPropertyStr(ctx, prom, "resolve");
    JSValue r = JS_Call(ctx, res, prom, 0, 0);
    JS_FreeValue(ctx, res);
    JS_FreeValue(ctx, prom);
    JS_FreeValue(ctx, glob);
    return r;
}
static JSValue hd_promise_rejected(JSContext *ctx,
                                   const char *name,
                                   const char *msg)
{
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue prom = JS_GetPropertyStr(ctx, glob, "Promise");
    JSValue rej = JS_GetPropertyStr(ctx, prom, "reject");
    JSValue e = JS_NewError(ctx);
    JSValue r;
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    r = JS_Call(ctx, rej, prom, 1, &e);
    JS_FreeValue(ctx, e);
    JS_FreeValue(ctx, rej);
    JS_FreeValue(ctx, prom);
    JS_FreeValue(ctx, glob);
    return r;
}
/* magic: 0 paint 1 layout 2 animation */
static JSValue hd_worklet_add(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv, int magic)
{
    const char *rs;
    char ref[512];
    char *script = 0;
    int slen = 0, rc;
    (void)t;
    if (magic != 0)
        return hd_promise_rejected(
            ctx, "NotSupportedError",
            magic == 1 ? "layout worklet not implemented"
                       : "animation worklet not "
                         "implemented");
    if (argc < 1)
        return hd_promise_rejected(ctx, "TypeError",
                                   "module URL required");
    rs = JS_ToCString(ctx, argv[0]);
    if (!rs)
        return JS_EXCEPTION;
    hd_scopy(ref, rs, (int)sizeof ref);
    JS_FreeCString(ctx, rs);
    rc = hd_fetch_module(ref, &script, &slen);
    if (rc != 0)
        return hd_promise_rejected(
            ctx, rc == -2 ? "SecurityError" : "TypeError",
            rc == -2 ? "worklet module must be same-origin"
                     : "failed to load worklet module");
    {
        struct hd_module_job job;
        job.script = script;
        job.len = slen;
        hd_scopy(job.url, ref, (int)sizeof job.url);
        job.ok = 0;
        /* already on the JS stack (C fn called from JS):
           a nested js_burst_call would reset the stack
           top and clobber this frame's job */
        hd_module_eval(&job);
        free(script);
        if (!job.ok)
            return hd_promise_rejected(
                ctx, "TypeError",
                "worklet module evaluation failed");
    }
    return hd_promise_resolved(ctx);
}
static JSValue hd_css_supports(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    (void)t;
    if (argc >= 2) {
        const char *p = JS_ToCString(ctx, argv[0]);
        const char *v = JS_ToCString(ctx, argv[1]);
        int ok = 0;
        if (p && v) {
            char prop[48];
            hd_lower(prop, p, (int)sizeof prop);
            if (prop[0] == '-' && prop[1] == '-')
                ok = houd_value_valid(prop, v);
            else if (strstr(v, "paint("))
                ok = hd_eq(prop, "background") ||
                     hd_eq(prop, "background-image");
            else
                ok = 1; /* stated: known-property check
                           is shallow */
        }
        if (p) JS_FreeCString(ctx, p);
        if (v) JS_FreeCString(ctx, v);
        return JS_NewBool(ctx, ok);
    }
    if (argc == 1) {
        const char *s = JS_ToCString(ctx, argv[0]);
        int ok = 0;
        if (s) {
            ok = strstr(s, "--") || strchr(s, ':');
            JS_FreeCString(ctx, s);
        }
        return JS_NewBool(ctx, ok);
    }
    return JS_NewBool(ctx, 0);
}
static JSValue hd_css_escape(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    const char *s;
    char out[256];
    int i, o = 0;
    (void)t;
    if (argc < 1)
        return JS_NewString(ctx, "");
    s = JS_ToCString(ctx, argv[0]);
    if (!s)
        return JS_EXCEPTION;
    for (i = 0; s[i] && o < 250; i++) {
        char c = s[i];
        int ident = (c >= 'a' && c <= 'z') ||
                    (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '-' ||
                    c == '_' || (unsigned char)c >= 128;
        if (!ident || (i == 0 && c >= '0' && c <= '9') ||
            (i == 0 && c == '-' && !s[1]))
            out[o++] = '\\';
        out[o++] = c;
    }
    out[o] = 0;
    JS_FreeCString(ctx, s);
    return JS_NewString(ctx, out);
}
/* CSS.px() etc; magic indexes unit table */
static JSValue hd_css_factory(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv,
                              int magic)
{
    static const char *units[] = {
        "px", "percent", "number", "deg", "rad", "turn",
        "grad", "s", "ms", "em", "rem", "vw", "vh", "pt",
        "cm", "mm", "in", "pc"
    };
    double d = 0;
    (void)t;
    if (argc >= 1)
        JS_ToFloat64(ctx, &d, argv[0]);
    return hd_make_unit(ctx, d, units[magic]);
}

/* ---------- install / teardown ---------- */
static const JSCFunctionListEntry hd_num_proto[] = {
    JS_CFUNC_MAGIC_DEF("add", 1, hd_num_op, 0),
    JS_CFUNC_MAGIC_DEF("sub", 1, hd_num_op, 1),
    JS_CFUNC_MAGIC_DEF("mul", 1, hd_num_op, 2),
    JS_CFUNC_MAGIC_DEF("div", 1, hd_num_op, 3),
    JS_CFUNC_MAGIC_DEF("min", 1, hd_num_op, 4),
    JS_CFUNC_MAGIC_DEF("max", 1, hd_num_op, 5),
    JS_CFUNC_DEF("negate", 0, hd_num_neg),
    JS_CFUNC_DEF("invert", 0, hd_num_inv),
    JS_CFUNC_DEF("to", 1, hd_num_to),
    JS_CFUNC_DEF("toSum", 0, hd_num_tosum),
    JS_CFUNC_DEF("equals", 1, hd_num_equals),
    JS_CGETSET_DEF("type", hd_num_type, 0),
    JS_CFUNC_DEF("toString", 0, hd_val_tostring),
};
static const JSCFunctionListEntry hd_unit_proto[] = {
    JS_CGETSET_DEF("value", hd_unit_value_get,
                   hd_unit_value_set),
    JS_CGETSET_DEF("unit", hd_unit_unit_get, 0),
};
static const JSCFunctionListEntry hd_math_proto[] = {
    JS_CGETSET_DEF("values", hd_math_values_get, 0),
    JS_CGETSET_DEF("operator", hd_math_op_get, 0),
};
static const JSCFunctionListEntry hd_kw_proto[] = {
    JS_CGETSET_DEF("value", hd_kw_value_get,
                   hd_kw_value_set),
    JS_CFUNC_DEF("toString", 0, hd_val_tostring),
};
static const JSCFunctionListEntry hd_unparsed_proto[] = {
    JS_CFUNC_DEF("toString", 0, hd_val_tostring),
};
static const JSCFunctionListEntry hd_map_proto[] = {
    JS_CFUNC_MAGIC_DEF("get", 1, hd_map_get, 0),
    JS_CFUNC_MAGIC_DEF("getAll", 1, hd_map_get, 1),
    JS_CFUNC_MAGIC_DEF("has", 1, hd_map_get, 2),
    JS_CFUNC_DEF("set", 2, hd_map_set),
    JS_CFUNC_DEF("delete", 1, hd_map_delete),
    JS_CFUNC_DEF("clear", 0, hd_map_clear),
    JS_CGETSET_DEF("size", hd_map_size_get, 0),
    JS_CFUNC_MAGIC_DEF("entries", 0, hd_map_iter, 0),
    JS_CFUNC_MAGIC_DEF("keys", 0, hd_map_iter, 1),
    JS_CFUNC_MAGIC_DEF("values", 0, hd_map_iter, 2),
    JS_CFUNC_DEF("forEach", 1, hd_map_foreach),
};
static const JSCFunctionListEntry hd_iter_proto[] = {
    JS_CFUNC_DEF("next", 0, hd_iter_next),
};

static JSValue hd_make_ctor(JSContext *ctx, const char *name,
                            JSCFunction *fn, int magic,
                            JSValue proto)
{
    JSValue ctor;
    if (magic >= 0)
        ctor = JS_NewCFunctionMagic(ctx,
                                    (JSCFunctionMagic *)fn,
                                    name, 1,
                                    JS_CFUNC_constructor_magic,
                                    magic);
    else
        ctor = JS_NewCFunction2(ctx, fn, name, 1,
                                JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, proto));
    return ctor;
}
static void hd_install_class(JSContext *ctx, JSRuntime *rt,
                             JSClassID *id, const char *name,
                             const JSCFunctionListEntry *funcs,
                             int nfuncs, JSValue parent_proto,
                             JSValue *proto_out)
{
    JSClassDef def;
    JSValue proto;
    JS_NewClassID(id);
    memset(&def, 0, sizeof def);
    def.class_name = name;
    def.finalizer = hd_val_finalizer;
    JS_NewClass(rt, *id, &def);
    proto = JS_NewObject(ctx);
    if (!JS_IsUndefined(parent_proto))
        JS_SetPrototype(ctx, proto, parent_proto);
    if (funcs)
        JS_SetPropertyFunctionList(ctx, proto, funcs, nfuncs);
    JS_SetClassProto(ctx, *id, JS_DupValue(ctx, proto));
    *proto_out = proto;
}

void houdini_install(JSContext *ctx, JSValue glob,
                     const char *url)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSValue num_proto, unit_proto, math_proto, kw_proto,
        unparsed_proto, map_proto, iter_proto, css;
    JSValue sv_proto;
    int i;
    g_hd.page_ctx = ctx;
    hd_scopy(g_hd.page_url, url ? url : "",
             (int)sizeof g_hd.page_url);
    /* CSSStyleValue / CSSNumericValue base protos */
    sv_proto = JS_NewObject(ctx);
    {
        JSValue ctor = hd_make_ctor(ctx, "CSSStyleValue",
                                    hd_illegal_ctor, -1,
                                    sv_proto);
        JS_SetPropertyStr(
            ctx, ctor, "parse",
            JS_NewCFunctionMagic(ctx, hd_stylevalue_parse,
                                 "parse", 2,
                                 JS_CFUNC_generic_magic, 0));
        JS_SetPropertyStr(
            ctx, ctor, "parseAll",
            JS_NewCFunctionMagic(ctx, hd_stylevalue_parse,
                                 "parseAll", 2,
                                 JS_CFUNC_generic_magic, 1));
        JS_SetPropertyStr(ctx, glob, "CSSStyleValue", ctor);
    }
    num_proto = JS_NewObject(ctx);
    JS_SetPrototype(ctx, num_proto, sv_proto);
    JS_SetPropertyFunctionList(
        ctx, num_proto, hd_num_proto,
        (int)(sizeof hd_num_proto / sizeof hd_num_proto[0]));
    JS_SetPropertyStr(ctx, glob, "CSSNumericValue",
                      hd_make_ctor(ctx, "CSSNumericValue",
                                   hd_illegal_ctor, -1,
                                   num_proto));
    hd_install_class(ctx, rt, &g_hd_unit_id, "CSSUnitValue",
                     hd_unit_proto,
                     (int)(sizeof hd_unit_proto /
                           sizeof hd_unit_proto[0]),
                     num_proto, &unit_proto);
    JS_SetPropertyStr(ctx, glob, "CSSUnitValue",
                      hd_make_ctor(ctx, "CSSUnitValue",
                                   hd_unit_ctor, -1,
                                   unit_proto));
    hd_install_class(ctx, rt, &g_hd_math_id, "CSSMathValue",
                     hd_math_proto,
                     (int)(sizeof hd_math_proto /
                           sizeof hd_math_proto[0]),
                     num_proto, &math_proto);
    JS_SetPropertyStr(ctx, glob, "CSSMathValue",
                      hd_make_ctor(ctx, "CSSMathValue",
                                   hd_illegal_ctor, -1,
                                   math_proto));
    {
        static const char *math_names[7] = {
            "CSSMathSum", "CSSMathProduct", "CSSMathNegate",
            "CSSMathInvert", "CSSMathMin", "CSSMathMax",
            "CSSMathClamp"
        };
        for (i = 0; i < 7; i++)
            JS_SetPropertyStr(
                ctx, glob, math_names[i],
                hd_make_ctor(ctx, math_names[i],
                             (JSCFunction *)hd_math_ctor, i,
                             math_proto));
    }
    hd_install_class(ctx, rt, &g_hd_kw_id,
                     "CSSKeywordValue", hd_kw_proto,
                     (int)(sizeof hd_kw_proto /
                           sizeof hd_kw_proto[0]),
                     sv_proto, &kw_proto);
    JS_SetPropertyStr(ctx, glob, "CSSKeywordValue",
                      hd_make_ctor(ctx, "CSSKeywordValue",
                                   hd_kw_ctor, -1, kw_proto));
    hd_install_class(ctx, rt, &g_hd_unparsed_id,
                     "CSSUnparsedValue", hd_unparsed_proto,
                     (int)(sizeof hd_unparsed_proto /
                           sizeof hd_unparsed_proto[0]),
                     sv_proto, &unparsed_proto);
    JS_SetPropertyStr(ctx, glob, "CSSUnparsedValue",
                      hd_make_ctor(ctx, "CSSUnparsedValue",
                                   hd_unparsed_ctor, -1,
                                   unparsed_proto));
    /* style maps */
    {
        JSClassDef def;
        JS_NewClassID(&g_hd_map_id);
        memset(&def, 0, sizeof def);
        def.class_name = "StylePropertyMap";
        def.finalizer = hd_map_finalizer;
        JS_NewClass(rt, g_hd_map_id, &def);
        map_proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(
            ctx, map_proto, hd_map_proto,
            (int)(sizeof hd_map_proto /
                  sizeof hd_map_proto[0]));
        JS_SetClassProto(ctx, g_hd_map_id,
                         JS_DupValue(ctx, map_proto));
        JS_SetPropertyStr(ctx, glob, "StylePropertyMap",
                          hd_make_ctor(ctx,
                                       "StylePropertyMap",
                                       hd_illegal_ctor, -1,
                                       map_proto));
        JS_SetPropertyStr(
            ctx, glob, "StylePropertyMapReadOnly",
            hd_make_ctor(ctx, "StylePropertyMapReadOnly",
                         hd_illegal_ctor, -1, map_proto));
        JS_NewClassID(&g_hd_iter_id);
        memset(&def, 0, sizeof def);
        def.class_name = "StylePropertyMapIterator";
        def.finalizer = hd_iter_finalizer;
        JS_NewClass(rt, g_hd_iter_id, &def);
        iter_proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(
            ctx, iter_proto, hd_iter_proto,
            (int)(sizeof hd_iter_proto /
                  sizeof hd_iter_proto[0]));
        JS_SetClassProto(ctx, g_hd_iter_id,
                         JS_DupValue(ctx, iter_proto));
        JS_FreeValue(ctx, iter_proto);
    }
    /* CSS namespace */
    css = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, css, "registerProperty",
                      JS_NewCFunction(ctx, hd_css_register,
                                      "registerProperty", 1));
    JS_SetPropertyStr(ctx, css, "supports",
                      JS_NewCFunction(ctx, hd_css_supports,
                                      "supports", 2));
    JS_SetPropertyStr(ctx, css, "escape",
                      JS_NewCFunction(ctx, hd_css_escape,
                                      "escape", 1));
    {
        static const char *factories[18] = {
            "px", "percent", "number", "deg", "rad",
            "turn", "grad", "s", "ms", "em", "rem", "vw",
            "vh", "pt", "cm", "mm", "in", "pc"
        };
        for (i = 0; i < 18; i++)
            JS_SetPropertyStr(
                ctx, css, factories[i],
                JS_NewCFunctionMagic(ctx, hd_css_factory,
                                     factories[i], 1,
                                     JS_CFUNC_generic_magic,
                                     i));
    }
    {
        static const char *wk_names[3] = {
            "paintWorklet", "layoutWorklet",
            "animationWorklet"
        };
        for (i = 0; i < 3; i++) {
            JSValue wk = JS_NewObject(ctx);
            JS_SetPropertyStr(
                ctx, wk, "addModule",
                JS_NewCFunctionMagic(ctx, hd_worklet_add,
                                     "addModule", 1,
                                     JS_CFUNC_generic_magic,
                                     i));
            JS_SetPropertyStr(ctx, css, wk_names[i], wk);
        }
    }
    JS_SetPropertyStr(ctx, glob, "CSS", css);
    JS_FreeValue(ctx, sv_proto);
    JS_FreeValue(ctx, num_proto);
    JS_FreeValue(ctx, unit_proto);
    JS_FreeValue(ctx, math_proto);
    JS_FreeValue(ctx, kw_proto);
    JS_FreeValue(ctx, unparsed_proto);
    JS_FreeValue(ctx, map_proto);
    js_host_marker("houdini install");
}

void houdini_end_page(void)
{
    int i;
    if (g_hd.wk_ctx) {
        for (i = 0; i < g_hd.npainters; i++) {
            JS_FreeValue(g_hd.wk_ctx,
                         g_hd.painters[i].ctor);
            if (g_hd.painters[i].inst_filled)
                JS_FreeValue(g_hd.wk_ctx,
                             g_hd.painters[i].instance);
        }
        JS_FreeContext(g_hd.wk_ctx);
        g_hd.wk_ctx = 0;
    }
    if (g_hd.wk_rt) {
        JS_FreeRuntime(g_hd.wk_rt);
        g_hd.wk_rt = 0;
    }
    memset(&g_hd, 0, sizeof g_hd);
}
