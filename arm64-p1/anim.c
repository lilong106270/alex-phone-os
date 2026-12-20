/* anim.c - ANIMAPI-S1: Web Animations API + CSS
 * Animations / Transitions subset.
 *
 * Engine: animcore.h timing/easing core; this file owns
 * Animation/KeyframeEffect records, keyframe parsing
 * (WAAPI objects and CSS @keyframes), interpolation,
 * compositing, the CSS animation/transition declaration
 * reconciliation ui.c feeds from its cascade, and the
 * JS bindings.  BUILD_UI float group only.
 *
 * Stated scope / deviations:
 *   - Timeline: one document timeline; its currentTime
 *     is ms since page begin (js_host_millis based).
 *     Background tabs pause (live save/restore shifts
 *     start times, like timers).  Animation currentTime
 *     / startTime / playbackRate follow the spec model;
 *     play/pause are immediate (no pending state -
 *     ready promise is already resolved, stated).
 *   - Animatable properties: opacity, color,
 *     background-color, width, height, top/right/
 *     bottom/left, font-size, margin-*, padding-*,
 *     letter-spacing, border-color, border-width,
 *     visibility (discrete, visible wins mid-segment),
 *     z-index (integer), transform (translate/scale/
 *     rotate/matrix decomposed; skew dropped).  Other
 *     properties in keyframes are kept for getKeyframes
 *     echo but do not affect layout (stated).
 *   - Lengths interpolate in px; % lengths interpolate
 *     with % (mixed px/% switch discretely at 50%,
 *     stated).  em/rem in keyframes resolve against the
 *     element's underlying font-size / 36px root nominal.
 *   - composite add/accumulate apply to numeric, color
 *     and transform values; iterationComposite
 *     accumulate adds the per-iteration delta times the
 *     iteration index (numeric/transform), stated.
 *   - CSS: @keyframes (from/to/% lists), animation
 *     shorthand + longhands (comma lists, cap 4 per
 *     element), transition shorthand + longhands.
 *     animation/transition specs cascade as one unit
 *     (the highest-specificity declaration block wins
 *     whole; shorthand/longhand mixing across rules is
 *     not merged - stated).  Transition triggers on
 *     computed-value change across relayouts; the
 *     first sight of an element never transitions.
 *   - Transform paint: translate shifts the subtree's
 *     paint records; scale scales box/float/table/grid
 *     geometry and line offsets around transform-origin
 *     (glyphs themselves do not rescale - stated);
 *     rotate paints the axis-aligned bounding box of
 *     the rotated records (stated approximation);
 *     computed transform values are exact.
 *   - Caps: 48 animations, 48 effects, 8 keyframes per
 *     effect, 8 animated properties per keyframe,
 *     16 @keyframes rules (ui.c), 4 CSS animations and
 *     8 transitions per element.
 *   - Absent: ScrollTimeline/ViewTimeline, group/
 *     sequence effects, Animation.commitStyles is
 *     present; getAnimations({subtree}) present;
 *     document.timeline present.  replaceState reports
 *     active/persisted/removed on the stated rule
 *     (finished + fill none + not persisted = removed
 *     from getAnimations).
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include "quickjs.h"
#include "animcore.h"
#include "anim.h"
#include "houdini.h" /* HOUDINI-S1 */

typedef unsigned long long u64;
extern u64 js_host_millis(void);
extern void js_host_marker(const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);
extern int dom_parent(int n);
extern int dom_elem_child0(int n);
extern int dom_elem_next(int n);
extern int dom_get_attr(int n, const char *name, char *buf,
                        int cap);
extern void dom_set_attr(int n, const char *name,
                         const char *val);
extern int dom_computed(int n, const char *prop, char *buf,
                        int cap);
extern JSValue js_el_wrap_anim(int node);
extern void js_dom_anim_event(int node, const char *type,
                              const char *name,
                              double elapsed_s,
                              const char *prop);

/* Event queue: declare runs inside parse/relayout, which
   may itself run inside a JS burst on the JS stack;
   dispatching a listener there would re-enter js_invoke
   and clobber the outer burst frame.  Queue here,
   dispatch from anim_tick (host context). */
struct an_evt {
    int node;
    char type[24];
    char name[48];
    char prop[32];
    double elapsed;
};
static struct an_evt g_an_evq[32];
static int g_an_evq_n;
static void an_qcopy(char *dst, const char *src, int cap)
{
    int i = 0;
    if (!src)
        src = "";
    while (src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}
static void an_queue_event(int node, const char *type,
                           const char *name,
                           double elapsed,
                           const char *prop)
{
    struct an_evt *e;
    if (node <= 0 || g_an_evq_n >= 32)
        return;
    e = &g_an_evq[g_an_evq_n++];
    e->node = node;
    an_qcopy(e->type, type, sizeof e->type);
    an_qcopy(e->name, name, sizeof e->name);
    an_qcopy(e->prop, prop, sizeof e->prop);
    e->elapsed = elapsed;
}
static void an_drain_events(void)
{
    while (g_an_evq_n > 0) {
        struct an_evt e = g_an_evq[0];
        int i;
        for (i = 1; i < g_an_evq_n; i++)
            g_an_evq[i - 1] = g_an_evq[i];
        g_an_evq_n--;
        js_dom_anim_event(e.node, e.type, e.name,
                          e.elapsed, e.prop);
    }
}

/* ---------- properties & values ---------- */
enum {
    ANP_OPACITY, ANP_COLOR, ANP_BG, ANP_WIDTH, ANP_HEIGHT,
    ANP_TOP, ANP_RIGHT, ANP_BOTTOM, ANP_LEFT, ANP_FONTSIZE,
    ANP_MT, ANP_MR, ANP_MB, ANP_ML,
    ANP_PT, ANP_PR, ANP_PB, ANP_PL, ANP_LS, ANP_VIS,
    ANP_BCOLOR, ANP_BWIDTH, ANP_ZINDEX, ANP_TRANSFORM,
    ANP_CUSTOM, /* HOUDINI-S1: registered --* property */
    ANP_N
};
static const char *an_prop_names[ANP_N] = {
    "opacity", "color", "background-color", "width",
    "height", "top", "right", "bottom", "left",
    "font-size", "margin-top", "margin-right",
    "margin-bottom", "margin-left", "padding-top",
    "padding-right", "padding-bottom", "padding-left",
    "letter-spacing", "visibility", "border-color",
    "border-width", "z-index", "transform",
    "--custom" /* HOUDINI-S1 placeholder; real name in
                  an_kfprop.cname */
};
static const int an_prop_bit[ANP_N] = {
    ANV_OP, ANV_COLOR, ANV_BG, ANV_W, ANV_H, ANV_OT,
    ANV_OR, ANV_OB, ANV_OL, ANV_FS, ANV_MT, ANV_MR,
    ANV_MB, ANV_ML, ANV_PT, ANV_PR, ANV_PB, ANV_PL,
    ANV_LS, ANV_VIS, ANV_BC, ANV_BW, ANV_Z, ANV_TF,
    ANV_CUST /* HOUDINI-S1 */
};
/* camelCase (WAAPI) -> prop id, -1 unknown */
static int an_prop_id(const char *name)
{
    static const char *camel[ANP_N] = {
        "opacity", "color", "backgroundColor", "width",
        "height", "top", "right", "bottom", "left",
        "fontSize", "marginTop", "marginRight",
        "marginBottom", "marginLeft", "paddingTop",
        "paddingRight", "paddingBottom", "paddingLeft",
        "letterSpacing", "visibility", "borderColor",
        "borderWidth", "zIndex", "transform", "--custom"
    };
    int i;
    for (i = 0; i < ANP_N; i++)
        if (!strcmp(name, camel[i]) ||
            !strcmp(name, an_prop_names[i]))
            return i;
    if (!strcmp(name, "background"))
        return ANP_BG;
    if (name[0] == '-' && name[1] == '-' && name[2])
        return ANP_CUSTOM; /* HOUDINI-S1 */
    return -1;
}

#define ANV_KIND_NUM 0    /* v0 (px / unitless / pct flag) */
#define ANV_KIND_COLOR 1  /* v0..v3 r,g,b,a 0..255 */
#define ANV_KIND_TF 2     /* tx,ty,txpct,typct,sx,sy,rotdeg */
#define ANV_KIND_KW 3     /* v0 keyword code */
struct an_val {
    int kind;
    int pct;              /* NUM: value is percent */
    double v[7];
    /* HOUDINI-S1: custom-property serialization -
       unit suffix for NUM, raw text for discrete */
    char unit[8];
    char raw[48];
};

static const char *an_ws(const char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\n' ||
           *s == '\r')
        s++;
    return s;
}
static int an_ci_eq(const char *a, const char *b)
{
    while (*a && *b) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y)
            return 0;
        a++; b++;
    }
    return *a == *b;
}
static void an_lower(char *dst, const char *src, int cap)
{
    int i = 0;
    src = an_ws(src);
    while (src[i] && i < cap - 1) {
        char c = src[i];
        if (c >= 'A' && c <= 'Z')
            c += 32;
        dst[i++] = c;
    }
    while (i > 0 && (dst[i - 1] == ' ' || dst[i - 1] == '\t'))
        i--;
    dst[i] = 0;
}

/* a length token: number + px/%/em/rem/pt/vw/vh or bare.
   fs_px = em basis.  Returns 1 ok. */
static int an_parse_len(const char *s, double fs_px,
                        struct an_val *out)
{
    double v;
    int n;
    s = an_ws(s);
    n = an_parse_num(s, &v);
    if (!n)
        return 0;
    s += n;
    out->kind = ANV_KIND_NUM;
    out->pct = 0;
    if (!*s || an_ci_eq(s, "px")) {
        out->v[0] = v;
    } else if (!strcmp(s, "%")) {
        out->v[0] = v;
        out->pct = 1;
    } else if (an_ci_eq(s, "em")) {
        out->v[0] = v * fs_px;
    } else if (an_ci_eq(s, "rem")) {
        out->v[0] = v * 36.0; /* root nominal, stated */
    } else if (an_ci_eq(s, "pt")) {
        out->v[0] = v * 4.0 / 3.0;
    } else if (an_ci_eq(s, "vw")) {
        out->v[0] = v * 1008.0 / 100.0;
    } else if (an_ci_eq(s, "vh")) {
        out->v[0] = v * 2032.0 / 100.0;
    } else {
        return 0;
    }
    return 1;
}

static int an_named_color(const char *s, double *r, double *g,
                          double *b)
{
    static const struct { const char *n; int r, g, b; }
    tab[] = {
        {"black",0,0,0},{"white",255,255,255},
        {"red",255,0,0},{"green",0,128,0},{"blue",0,0,255},
        {"yellow",255,255,0},{"gray",128,128,128},
        {"grey",128,128,128},{"silver",192,192,192},
        {"maroon",128,0,0},{"purple",128,0,128},
        {"fuchsia",255,0,255},{"lime",0,255,0},
        {"olive",128,128,0},{"navy",0,0,128},
        {"teal",0,128,128},{"aqua",0,255,255},
        {"cyan",0,255,255},{"magenta",255,0,255},
        {"orange",255,165,0},{"pink",255,192,203},
        {"brown",165,42,42},{"gold",255,215,0},
        {"violet",238,130,238},{"indigo",75,0,130},
        {"coral",255,127,80},{"salmon",250,128,114},
        {"khaki",240,230,140},{"beige",245,245,220},
        {"ivory",255,255,240},{"turquoise",64,224,208},
        {"skyblue",135,206,235},{"steelblue",70,130,180},
        {"seagreen",46,139,87},{"crimson",220,20,60},
        {"tomato",255,99,71},{"orchid",218,112,214},
        {"plum",221,160,221},{"slateblue",106,90,205},
        {"darkblue",0,0,139},{"darkgreen",0,100,0},
        {"darkred",139,0,0},{"lightblue",173,216,230},
        {"lightgreen",144,238,144},{"hotpink",255,105,180},
        {"deeppink",255,20,147},{"royalblue",65,105,225},
        {"forestgreen",34,139,34},{"firebrick",178,34,34},
        {"chocolate",210,105,30},{"peru",205,133,63},
        {"tan",210,180,140},{"wheat",245,222,179},
        {"snow",255,250,250},{"azure",240,255,255},
        {"lavender",230,230,250},{"mintcream",245,255,250},
        {0,0,0,0}
    };
    int i;
    for (i = 0; tab[i].n; i++)
        if (an_ci_eq(s, tab[i].n)) {
            *r = tab[i].r; *g = tab[i].g; *b = tab[i].b;
            return 1;
        }
    return 0;
}

static int an_hexv(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
/* hsl -> rgb (h degrees, s/l 0..1) */
static void an_hsl(double h, double s, double l,
                   double *r, double *g, double *b)
{
    double c = (1 - fabs(2 * l - 1)) * s;
    double hp = fmod(h, 360.0);
    double x, m, rr, gg, bb;
    if (hp < 0)
        hp += 360;
    hp /= 60;
    x = c * (1 - fabs(fmod(hp, 2.0) - 1));
    if (hp < 1) { rr = c; gg = x; bb = 0; }
    else if (hp < 2) { rr = x; gg = c; bb = 0; }
    else if (hp < 3) { rr = 0; gg = c; bb = x; }
    else if (hp < 4) { rr = 0; gg = x; bb = c; }
    else if (hp < 5) { rr = x; gg = 0; bb = c; }
    else { rr = c; gg = 0; bb = x; }
    m = l - c / 2;
    *r = (rr + m) * 255;
    *g = (gg + m) * 255;
    *b = (bb + m) * 255;
}
static int an_parse_color(const char *s, struct an_val *out)
{
    char buf[96];
    an_lower(buf, s, sizeof buf);
    out->kind = ANV_KIND_COLOR;
    out->pct = 0;
    out->v[3] = 255;
    if (!strcmp(buf, "transparent")) {
        out->v[0] = out->v[1] = out->v[2] = out->v[3] = 0;
        return 1;
    }
    if (buf[0] == '#') {
        int n = (int)strlen(buf) - 1, i, h[8];
        if (n != 3 && n != 4 && n != 6 && n != 8)
            return 0;
        for (i = 0; i < n; i++) {
            h[i] = an_hexv(buf[1 + i]);
            if (h[i] < 0)
                return 0;
        }
        if (n <= 4) {
            out->v[0] = h[0] * 17;
            out->v[1] = h[1] * 17;
            out->v[2] = h[2] * 17;
            if (n == 4)
                out->v[3] = h[3] * 17;
        } else {
            out->v[0] = h[0] * 16 + h[1];
            out->v[1] = h[2] * 16 + h[3];
            out->v[2] = h[4] * 16 + h[5];
            if (n == 8)
                out->v[3] = h[6] * 16 + h[7];
        }
        return 1;
    }
    if (!strncmp(buf, "rgb", 3) || !strncmp(buf, "hsl", 3)) {
        int hsl = buf[0] == 'h';
        const char *p = strchr(buf, '(');
        double comp[4];
        int nc = 0;
        if (!p)
            return 0;
        p++;
        while (*p && *p != ')' && nc < 4) {
            double v;
            int m;
            p = an_ws(p);
            if (*p == ',' || *p == '/') {
                p++;
                continue;
            }
            m = an_parse_num(p, &v);
            if (!m)
                return 0;
            p += m;
            if (*p == '%') {
                p++;
                if (hsl && nc > 0)
                    v /= 100;
                else if (!hsl && nc < 3)
                    v = v * 255 / 100;
                else if (nc == 3)
                    v /= 100;
            }
            if (nc == 0 && hsl) {
                if (!strncmp(p, "deg", 3)) p += 3;
                else if (!strncmp(p, "rad", 3)) {
                    v = v * 180 / 3.14159265358979;
                    p += 3;
                } else if (!strncmp(p, "turn", 4)) {
                    v *= 360;
                    p += 4;
                }
            }
            comp[nc++] = v;
        }
        if (nc < 3)
            return 0;
        if (hsl)
            an_hsl(comp[0], comp[1], comp[2],
                   &out->v[0], &out->v[1], &out->v[2]);
        else {
            out->v[0] = comp[0];
            out->v[1] = comp[1];
            out->v[2] = comp[2];
        }
        if (nc == 4)
            out->v[3] = comp[3] <= 1 ? comp[3] * 255
                                     : comp[3];
        return 1;
    }
    return an_named_color(buf, &out->v[0], &out->v[1],
                          &out->v[2]);
}

/* transform list -> decomposed value.  Multiple
   functions compose in order for translate/scale;
   rotate accumulates; matrix decomposes (stated). */
static int an_parse_transform(const char *s, double fs_px,
                              struct an_val *out)
{
    char buf[256];
    const char *p;
    an_lower(buf, s, sizeof buf);
    out->kind = ANV_KIND_TF;
    out->pct = 0;
    out->v[0] = out->v[1] = out->v[2] = out->v[3] = 0;
    out->v[4] = out->v[5] = 1;
    out->v[6] = 0;
    if (!strcmp(buf, "none") || !buf[0])
        return 1;
    p = buf;
    while (*p) {
        char fn[24];
        int fi = 0, na = 0;
        double args[6];
        int argpct[6];
        p = an_ws(p);
        if (!*p)
            break;
        while (*p && *p != '(' && *p != ' ' &&
               fi < (int)sizeof fn - 1)
            fn[fi++] = *p++;
        fn[fi] = 0;
        p = an_ws(p);
        if (*p != '(')
            return 0;
        p++;
        while (*p && *p != ')' && na < 6) {
            struct an_val lv;
            char tok[48];
            int ti = 0;
            p = an_ws(p);
            if (*p == ',') {
                p++;
                continue;
            }
            while (*p && *p != ',' && *p != ')' &&
                   *p != ' ' && ti < (int)sizeof tok - 1)
                tok[ti++] = *p++;
            tok[ti] = 0;
            if (!ti)
                continue;
            if (!strcmp(fn, "rotate") ||
                !strcmp(fn, "rotatez")) {
                double v;
                int m = an_parse_num(tok, &v);
                if (!m)
                    return 0;
                if (an_ci_eq(tok + m, "rad"))
                    v = v * 180 / 3.14159265358979;
                else if (an_ci_eq(tok + m, "turn"))
                    v *= 360;
                else if (an_ci_eq(tok + m, "grad"))
                    v *= 0.9;
                args[na] = v;
                argpct[na] = 0;
                na++;
            } else if (an_parse_len(tok, fs_px, &lv)) {
                args[na] = lv.v[0];
                argpct[na] = lv.pct;
                na++;
            } else {
                return 0;
            }
        }
        if (*p != ')')
            return 0;
        p++;
        if (!strcmp(fn, "translate") && na >= 1) {
            if (argpct[0]) out->v[2] += args[0];
            else out->v[0] += args[0] * out->v[4];
            if (na >= 2) {
                if (argpct[1]) out->v[3] += args[1];
                else out->v[1] += args[1] * out->v[5];
            }
        } else if (!strcmp(fn, "translatex") && na >= 1) {
            if (argpct[0]) out->v[2] += args[0];
            else out->v[0] += args[0] * out->v[4];
        } else if (!strcmp(fn, "translatey") && na >= 1) {
            if (argpct[0]) out->v[3] += args[0];
            else out->v[1] += args[0] * out->v[5];
        } else if (!strcmp(fn, "translate3d") && na >= 2) {
            if (argpct[0]) out->v[2] += args[0];
            else out->v[0] += args[0] * out->v[4];
            if (argpct[1]) out->v[3] += args[1];
            else out->v[1] += args[1] * out->v[5];
        } else if (!strcmp(fn, "scale") && na >= 1) {
            out->v[4] *= args[0];
            out->v[5] *= na >= 2 ? args[1] : args[0];
        } else if (!strcmp(fn, "scalex") && na >= 1) {
            out->v[4] *= args[0];
        } else if (!strcmp(fn, "scaley") && na >= 1) {
            out->v[5] *= args[0];
        } else if (!strcmp(fn, "scale3d") && na >= 2) {
            out->v[4] *= args[0];
            out->v[5] *= args[1];
        } else if ((!strcmp(fn, "rotate") ||
                    !strcmp(fn, "rotatez")) && na >= 1) {
            out->v[6] += args[0];
        } else if (!strcmp(fn, "matrix") && na >= 6) {
            double a = args[0], b = args[1], c = args[2],
                   d = args[3];
            out->v[4] *= sqrt(a * a + b * b);
            out->v[5] *= sqrt(c * c + d * d);
            out->v[6] += atan2(b, a) * 180 /
                         3.14159265358979;
            out->v[0] += args[4];
            out->v[1] += args[5];
        } else if (!strcmp(fn, "skewx") ||
                   !strcmp(fn, "skewy") ||
                   !strcmp(fn, "skew")) {
            /* stated: skew is dropped */
        } else {
            return 0;
        }
    }
    return 1;
}

/* parse a property value string.  fs_px = em basis. */
static int an_parse_value(int prop, const char *s,
                          double fs_px, struct an_val *out)
{
    char buf[256];
    int i;
    for (i = 0; i < 7; i++)
        out->v[i] = 0;
    out->pct = 0;
    switch (prop) {
    case ANP_OPACITY: {
        double v;
        int n;
        s = an_ws(s);
        n = an_parse_num(s, &v);
        if (!n)
            return 0;
        if (s[n] == '%')
            v /= 100;
        out->kind = ANV_KIND_NUM;
        out->v[0] = v;
        return 1;
    }
    case ANP_COLOR:
    case ANP_BG:
    case ANP_BCOLOR:
        return an_parse_color(s, out);
    case ANP_TRANSFORM:
        return an_parse_transform(s, fs_px, out);
    case ANP_VIS:
        an_lower(buf, s, sizeof buf);
        out->kind = ANV_KIND_KW;
        out->v[0] = !strcmp(buf, "visible") ? 0 : 1;
        return 1;
    case ANP_ZINDEX: {
        double v;
        an_lower(buf, s, sizeof buf);
        out->kind = ANV_KIND_KW;
        if (!strcmp(buf, "auto")) {
            out->v[0] = 0;
            out->v[1] = 0; /* zhas */
            return 1;
        }
        if (!an_parse_num(buf, &v))
            return 0;
        out->v[0] = v;
        out->v[1] = 1;
        return 1;
    }
    case ANP_LS:
        an_lower(buf, s, sizeof buf);
        if (!strcmp(buf, "normal")) {
            out->kind = ANV_KIND_NUM;
            out->v[0] = 0;
            return 1;
        }
        return an_parse_len(s, fs_px, out);
    case ANP_FONTSIZE: {
        static const struct { const char *n; double px; }
        kw[] = {{"xx-small",21.6},{"x-small",27},
                {"small",31.5},{"medium",36},{"large",43.2},
                {"x-large",54},{"xx-large",72},{0,0}};
        an_lower(buf, s, sizeof buf);
        for (i = 0; kw[i].n; i++)
            if (!strcmp(buf, kw[i].n)) {
                out->kind = ANV_KIND_NUM;
                out->v[0] = kw[i].px;
                return 1;
            }
        if (an_parse_len(s, fs_px, out)) {
            if (out->pct) { /* % of parent size */
                out->v[0] = out->v[0] / 100 * fs_px;
                out->pct = 0;
            }
            return 1;
        }
        return 0;
    }
    default: {
        an_lower(buf, s, sizeof buf);
        if (!strcmp(buf, "auto") || !strcmp(buf, "none")) {
            out->kind = ANV_KIND_KW;
            out->v[0] = -1;
            return 1;
        }
        return an_parse_len(s, fs_px, out);
    }
    }
}

/* HOUDINI-S1: parse a registered custom property value
   by its syntax kind.  Unregistered/universal values
   are discrete (raw text, 50% switch). */
static const char *g_an_cname; /* current --* in flight */
/* trimmed number for custom-property serialization
   (%g here keeps trailing zeros: 25.000000px) */
static void an_fmt_num(char *buf, int cap, double v)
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
    if (!strcmp(buf, "-0")) {
        buf[0] = '0';
        buf[1] = 0;
    }
}
static int an_parse_custom_value(const char *name,
                                 const char *s,
                                 double fs_px,
                                 struct an_val *out)
{
    int kind = houd_syntax_kind(name);
    int i;
    for (i = 0; i < 7; i++)
        out->v[i] = 0;
    out->pct = 0;
    out->unit[0] = 0;
    strncpy(out->raw, an_ws(s), sizeof out->raw - 1);
    out->raw[sizeof out->raw - 1] = 0;
    switch (kind) {
    case 1: /* <length> */
    case 7: /* <length-percentage> */
        if (!an_parse_len(s, fs_px, out))
            return 0;
        if (!out->pct)
            strncpy(out->unit, "px", sizeof out->unit - 1);
        return 1;
    case 2: { /* <number> */
        double v;
        const char *t = an_ws(s);
        if (!an_parse_num(t, &v))
            return 0;
        out->kind = ANV_KIND_NUM;
        out->v[0] = v;
        return 1;
    }
    case 3: { /* <percentage> */
        double v;
        const char *t = an_ws(s);
        int n = an_parse_num(t, &v);
        if (!n || t[n] != '%')
            return 0;
        out->kind = ANV_KIND_NUM;
        out->pct = 1;
        out->v[0] = v;
        return 1;
    }
    case 4: { /* <angle>: stored in deg */
        double v;
        const char *t = an_ws(s);
        int n = an_parse_num(t, &v);
        if (!n)
            return 0;
        t += n;
        if (an_ci_eq(t, "rad"))
            v = v * 180.0 / 3.141592653589793;
        else if (an_ci_eq(t, "turn"))
            v = v * 360.0;
        else if (an_ci_eq(t, "grad"))
            v = v * 0.9;
        else if (!an_ci_eq(t, "deg") && *t)
            return 0;
        out->kind = ANV_KIND_NUM;
        out->v[0] = v;
        strncpy(out->unit, "deg", sizeof out->unit - 1);
        return 1;
    }
    case 5: /* <color> */
        return an_parse_color(s, out);
    case 6: { /* <time>: stored in ms */
        double v;
        const char *t = an_ws(s);
        int n = an_parse_num(t, &v);
        if (!n)
            return 0;
        t += n;
        if (an_ci_eq(t, "s"))
            v *= 1000.0;
        else if (!an_ci_eq(t, "ms") && *t)
            return 0;
        out->kind = ANV_KIND_NUM;
        out->v[0] = v;
        strncpy(out->unit, "ms", sizeof out->unit - 1);
        return 1;
    }
    default:
        out->kind = ANV_KIND_KW;
        out->v[0] = 0;
        return 1;
    }
}
/* ---------- records ---------- */
#define AN_MAX_ANIM 48
#define AN_MAX_FX 48
#define AN_MAX_KF 8
#define AN_MAX_KFPROP 8
#define AN_COMP_REPLACE 0
#define AN_COMP_ADD 1
#define AN_COMP_ACCUM 2

struct an_kfprop {
    int prop;
    struct an_val val;
    char raw[48]; /* original text for getKeyframes */
    char cname[32]; /* HOUDINI-S1: --* name */
};
struct an_keyframe {
    double offset;
    int has_offset;
    struct an_easing easing;
    int has_easing;
    int composite; /* -1 = effect default */
    int nprop;
    struct an_kfprop p[AN_MAX_KFPROP];
};
struct an_effect {
    int used, gen;
    int node; /* target, -1 none */
    struct an_timing timing;
    struct an_easing easing;
    int composite, iter_composite;
    int nkf;
    struct an_keyframe kf[AN_MAX_KF];
    JSValue self;
    int self_filled;
};
struct an_anim {
    int used, gen;
    int kind; /* 0 WAAPI 1 CSS animation 2 transition */
    int fx;   /* effect index */
    int seq;
    char id[48];
    char css_name[48];
    char sig[224]; /* CSS reconciliation signature */
    char trans_prop[40];
    double rate;
    double start_time; int has_start;
    double hold_time;  int has_hold;
    int persist;
    int seen;          /* CSS sweep mark */
    int started_fired, finished_fired;
    double last_iter;
    JSValue self, onfinish, oncancel;
    JSValue fin_promise, fin_resolve, fin_reject;
    JSValue listeners[4];
    int listener_type[4]; /* 0 finish 1 cancel */
    int nlisteners;
    int self_filled;
};
static int an_kf_match(const struct an_kfprop *kp, int prop)
{
    if (kp->prop != prop)
        return 0;
    if (prop == ANP_CUSTOM)
        return g_an_cname &&
               !strcmp(kp->cname, g_an_cname);
    return 1;
}

static struct an_effect g_fx[AN_MAX_FX];
static struct an_anim g_an[AN_MAX_ANIM];
static int g_an_seq;
static u64 g_anim_t0;
static JSContext *g_an_ctx;
static JSClassID g_anim_class_id, g_fx_class_id;
static double g_an_last_relayout;
static u64 g_an_pending_t0; /* CSS declared before
                              anim_install (page load
                              order) */

static double an_timeline_now(void)
{
    return (double)(js_host_millis() - g_anim_t0);
}
static int an_fx_alloc(void)
{
    int i;
    for (i = 0; i < AN_MAX_FX; i++)
        if (!g_fx[i].used) {
            memset(&g_fx[i], 0, sizeof g_fx[i]);
            g_fx[i].used = 1;
            g_fx[i].gen++;
            g_fx[i].node = -1;
            g_fx[i].timing.duration = 0;
            g_fx[i].timing.iterations = 1;
            g_fx[i].timing.fill = AN_FILL_NONE;
            g_fx[i].timing.direction = AN_DIR_NORMAL;
            an_ease_linear(&g_fx[i].easing);
            return i;
        }
    return -1;
}
static int an_anim_alloc(void)
{
    int i;
    for (i = 0; i < AN_MAX_ANIM; i++)
        if (!g_an[i].used) {
            int gen = g_an[i].gen;
            memset(&g_an[i], 0, sizeof g_an[i]);
            g_an[i].used = 1;
            g_an[i].gen = gen + 1;
            g_an[i].fx = -1;
            g_an[i].rate = 1;
            g_an[i].seq = ++g_an_seq;
            g_an[i].last_iter = -1;
            return i;
        }
    return -1;
}
static void an_anim_free(int i)
{
    struct an_anim *a = &g_an[i];
    if (!a->used)
        return;
    if (g_an_ctx) {
        if (a->self_filled)
            JS_FreeValue(g_an_ctx, a->self);
        if (!JS_IsUndefined(a->onfinish) &&
            !JS_IsNull(a->onfinish))
            JS_FreeValue(g_an_ctx, a->onfinish);
        if (!JS_IsUndefined(a->oncancel) &&
            !JS_IsNull(a->oncancel))
            JS_FreeValue(g_an_ctx, a->oncancel);
        if (!JS_IsUndefined(a->fin_promise))
            JS_FreeValue(g_an_ctx, a->fin_promise);
        if (!JS_IsUndefined(a->fin_resolve))
            JS_FreeValue(g_an_ctx, a->fin_resolve);
        if (!JS_IsUndefined(a->fin_reject))
            JS_FreeValue(g_an_ctx, a->fin_reject);
        {
            int k;
            for (k = 0; k < a->nlisteners; k++)
                JS_FreeValue(g_an_ctx, a->listeners[k]);
        }
    }
    a->used = 0;
    a->gen++;
    a->self_filled = 0;
    a->nlisteners = 0;
}
static void an_fx_free(int i)
{
    if (!g_fx[i].used)
        return;
    if (g_an_ctx && g_fx[i].self_filled)
        JS_FreeValue(g_an_ctx, g_fx[i].self);
    g_fx[i].used = 0;
    g_fx[i].gen++;
    g_fx[i].self_filled = 0;
}

/* current time or -1e18 when idle */
#define AN_NO_TIME (-1e18)
static double an_current_time(struct an_anim *a)
{
    if (a->has_hold)
        return a->hold_time;
    if (a->has_start)
        return (an_timeline_now() - a->start_time) * a->rate;
    return AN_NO_TIME;
}
static int an_play_state(struct an_anim *a)
{
    /* 0 idle 1 running 2 paused 3 finished */
    double ct, end;
    if (!a->has_hold && !a->has_start)
        return 0;
    if (a->has_hold && !a->has_start) {
        /* held at a boundary by finish() counts finished */
        ct = a->hold_time;
        end = a->fx >= 0 ? an_end_time(&g_fx[a->fx].timing)
                         : -1;
        if (a->finished_fired)
            return 3;
        if (end >= 0 && a->rate >= 0 && ct >= end)
            return 3;
        if (a->rate < 0 && ct <= 0 && a->finished_fired)
            return 3;
        return 2;
    }
    ct = an_current_time(a);
    end = a->fx >= 0 ? an_end_time(&g_fx[a->fx].timing) : -1;
    if (a->rate > 0 && end >= 0 && ct >= end)
        return 3;
    if (a->rate < 0 && ct <= 0)
        return 3;
    if (a->rate == 0)
        return 2;
    return 1;
}

/* ---------- interpolation ---------- */
static double an_lerp(double a, double b, double t)
{
    return a + (b - a) * t;
}
static void an_val_interp(int prop, const struct an_val *a,
                          const struct an_val *b, double t,
                          struct an_val *out)
{
    int i;
    *out = *a;
    if (a->kind != b->kind) {
        if (t >= 0.5)
            *out = *b;
        return;
    }
    switch (a->kind) {
    case ANV_KIND_NUM:
        if (a->pct != b->pct) {
            if (t >= 0.5)
                *out = *b;
            return;
        }
        out->v[0] = an_lerp(a->v[0], b->v[0], t);
        break;
    case ANV_KIND_COLOR:
        for (i = 0; i < 4; i++)
            out->v[i] = an_lerp(a->v[i], b->v[i], t);
        break;
    case ANV_KIND_TF:
        for (i = 0; i < 7; i++)
            out->v[i] = an_lerp(a->v[i], b->v[i], t);
        break;
    default: /* keyword */
        if (prop == ANP_VIS) {
            /* visible wins through the segment */
            if (t <= 0)
                out->v[0] = a->v[0];
            else if (t >= 1)
                out->v[0] = b->v[0];
            else
                out->v[0] =
                    (a->v[0] == 0 || b->v[0] == 0) ? 0 : 1;
        } else if (prop == ANP_ZINDEX) {
            if (a->v[1] && b->v[1]) {
                out->v[0] = an_lerp(a->v[0], b->v[0], t);
                out->v[1] = 1;
            } else if (t >= 0.5) {
                *out = *b;
            }
        } else if (t >= 0.5) {
            *out = *b;
        }
        break;
    }
}
/* composite add/accumulate of val onto base */
static void an_val_add(const struct an_val *base,
                       const struct an_val *val,
                       struct an_val *out)
{
    int i;
    *out = *base;
    if (base->kind != val->kind)
        return;
    switch (base->kind) {
    case ANV_KIND_NUM:
        if (base->pct == val->pct)
            out->v[0] = base->v[0] + val->v[0];
        break;
    case ANV_KIND_COLOR:
        for (i = 0; i < 4; i++)
            out->v[i] = base->v[i] + val->v[i];
        break;
    case ANV_KIND_TF:
        out->v[0] = base->v[0] + val->v[0];
        out->v[1] = base->v[1] + val->v[1];
        out->v[2] = base->v[2] + val->v[2];
        out->v[3] = base->v[3] + val->v[3];
        out->v[4] = base->v[4] * val->v[4];
        out->v[5] = base->v[5] * val->v[5];
        out->v[6] = base->v[6] + val->v[6];
        break;
    default:
        break;
    }
}

/* underlying value of a property from anim_vals */
static void an_under_val(int prop, const struct anim_vals *u,
                         struct an_val *out)
{
    int i;
    for (i = 0; i < 7; i++)
        out->v[i] = 0;
    out->pct = 0;
    switch (prop) {
    case ANP_OPACITY:
        out->kind = ANV_KIND_NUM;
        out->v[0] = u->op / 100.0;
        break;
    case ANP_COLOR:
        out->kind = ANV_KIND_COLOR;
        if (u->color < 0) {
            out->v[0] = 226; out->v[1] = 232;
            out->v[2] = 240; out->v[3] = 255;
        } else {
            out->v[0] = (u->color >> 16) & 255;
            out->v[1] = (u->color >> 8) & 255;
            out->v[2] = u->color & 255;
            out->v[3] = 255;
        }
        break;
    case ANP_BG:
    case ANP_BCOLOR: {
        int c = prop == ANP_BG ? u->bg : u->bc;
        out->kind = ANV_KIND_COLOR;
        if (c < 0) {
            out->v[3] = 0;
        } else {
            out->v[0] = (c >> 16) & 255;
            out->v[1] = (c >> 8) & 255;
            out->v[2] = c & 255;
            out->v[3] = 255;
        }
        break;
    }
    case ANP_WIDTH:
        if (u->wpct >= 0) {
            out->kind = ANV_KIND_NUM;
            out->pct = 1;
            out->v[0] = u->wpct;
        } else if (u->wpx >= 0) {
            out->kind = ANV_KIND_NUM;
            out->v[0] = u->wpx;
        } else {
            out->kind = ANV_KIND_KW;
            out->v[0] = -1;
        }
        break;
    case ANP_HEIGHT:
        if (u->hpct >= 0) {
            out->kind = ANV_KIND_NUM;
            out->pct = 1;
            out->v[0] = u->hpct;
        } else if (u->hpx >= 0) {
            out->kind = ANV_KIND_NUM;
            out->v[0] = u->hpx;
        } else {
            out->kind = ANV_KIND_KW;
            out->v[0] = -1;
        }
        break;
    case ANP_TOP: case ANP_RIGHT:
    case ANP_BOTTOM: case ANP_LEFT: {
        int has, px, pct;
        if (prop == ANP_TOP) {
            has = u->ohas & 1; px = u->otpx; pct = u->otpct;
        } else if (prop == ANP_BOTTOM) {
            has = u->ohas & 2; px = u->obpx; pct = u->obpct;
        } else if (prop == ANP_LEFT) {
            has = u->ohas & 4; px = u->olpx; pct = u->olpct;
        } else {
            has = u->ohas & 8; px = u->orpx; pct = u->orpct;
        }
        if (!has) {
            out->kind = ANV_KIND_KW;
            out->v[0] = -1;
        } else if (pct >= 0 || (pct < 0 && px == 0 &&
                                pct != -1)) {
            out->kind = ANV_KIND_NUM;
            out->pct = 1;
            out->v[0] = pct;
        } else {
            out->kind = ANV_KIND_NUM;
            out->v[0] = px;
        }
        break;
    }
    case ANP_FONTSIZE:
        out->kind = ANV_KIND_NUM;
        out->v[0] = u->fs1000 / 1000.0;
        break;
    case ANP_MT: case ANP_MR: case ANP_MB: case ANP_ML:
    case ANP_PT: case ANP_PR: case ANP_PB: case ANP_PL:
        out->kind = ANV_KIND_NUM;
        out->v[0] = prop == ANP_MT ? u->mt :
                    prop == ANP_MR ? u->mr :
                    prop == ANP_MB ? u->mb :
                    prop == ANP_ML ? u->ml :
                    prop == ANP_PT ? u->pt :
                    prop == ANP_PR ? u->pr :
                    prop == ANP_PB ? u->pb : u->pl;
        break;
    case ANP_LS:
        out->kind = ANV_KIND_NUM;
        out->v[0] = u->ls100 / 100.0;
        break;
    case ANP_VIS:
        out->kind = ANV_KIND_KW;
        out->v[0] = u->vis;
        break;
    case ANP_BWIDTH:
        out->kind = ANV_KIND_NUM;
        out->v[0] = u->bw;
        break;
    case ANP_ZINDEX:
        out->kind = ANV_KIND_KW;
        out->v[0] = u->z;
        out->v[1] = u->zhas;
        break;
    case ANP_TRANSFORM:
        out->kind = ANV_KIND_TF;
        out->v[0] = u->tdx;
        out->v[1] = u->tdy;
        out->v[2] = u->tdxpct;
        out->v[3] = u->tdypct;
        out->v[4] = u->tsx / 1000.0;
        out->v[5] = u->tsy / 1000.0;
        out->v[6] = u->trot / 1000.0;
        break;
    case ANP_CUSTOM: { /* HOUDINI-S1 */
        int i;
        const char *txt = 0;
        char initial[96];
        out->kind = ANV_KIND_KW;
        out->raw[0] = 0;
        out->unit[0] = 0;
        if (g_an_cname) {
            for (i = 0; i < u->ncust; i++)
                if (!strcmp(u->cust[i].name, g_an_cname))
                    txt = u->cust[i].val;
            if (!txt &&
                houd_registered(g_an_cname, 0, initial,
                                (int)sizeof initial))
                txt = initial;
            if (txt)
                an_parse_custom_value(g_an_cname, txt,
                                      u->fs1000 / 1000.0,
                                      out);
        }
        break;
    }
    default:
        out->kind = ANV_KIND_NUM;
        break;
    }
}

/* write an animated value into overlay vals */
static int an_clamp255(double v)
{
    int i = (int)(v + (v >= 0 ? 0.5 : -0.5));
    return i < 0 ? 0 : i > 255 ? 255 : i;
}
static void an_val_store(int prop, const struct an_val *val,
                         struct anim_vals *o)
{
    o->has |= an_prop_bit[prop];
    switch (prop) {
    case ANP_OPACITY: {
        double v = val->v[0];
        if (v < 0) v = 0;
        if (v > 1) v = 1;
        o->op = (int)(v * 100 + 0.5);
        break;
    }
    case ANP_COLOR:
    case ANP_BG:
    case ANP_BCOLOR: {
        int c = val->v[3] < 1 ? -1
            : (an_clamp255(val->v[0]) << 16) |
              (an_clamp255(val->v[1]) << 8) |
              an_clamp255(val->v[2]);
        if (prop == ANP_COLOR)
            o->color = c < 0 ? 0 : c;
        else if (prop == ANP_BG)
            o->bg = c;
        else
            o->bc = c;
        break;
    }
    case ANP_WIDTH:
        if (val->kind == ANV_KIND_KW) {
            o->wpx = -1; o->wpct = -1;
        } else if (val->pct) {
            o->wpct = (int)(val->v[0] + 0.5);
            o->wpx = 0;
        } else {
            o->wpx = (int)(val->v[0] + 0.5);
            o->wpct = -1;
            if (o->wpx < 0) o->wpx = 0;
        }
        break;
    case ANP_HEIGHT:
        if (val->kind == ANV_KIND_KW) {
            o->hpx = -1; o->hpct = -1;
        } else if (val->pct) {
            o->hpct = (int)(val->v[0] + 0.5);
            o->hpx = 0;
        } else {
            o->hpx = (int)(val->v[0] + 0.5);
            o->hpct = -1;
            if (o->hpx < 0) o->hpx = 0;
        }
        break;
    case ANP_TOP: case ANP_RIGHT:
    case ANP_BOTTOM: case ANP_LEFT: {
        int bit = prop == ANP_TOP ? 1 :
                  prop == ANP_BOTTOM ? 2 :
                  prop == ANP_LEFT ? 4 : 8;
        int *px = prop == ANP_TOP ? &o->otpx :
                  prop == ANP_BOTTOM ? &o->obpx :
                  prop == ANP_LEFT ? &o->olpx : &o->orpx;
        int *pct = prop == ANP_TOP ? &o->otpct :
                   prop == ANP_BOTTOM ? &o->obpct :
                   prop == ANP_LEFT ? &o->olpct : &o->orpct;
        if (val->kind == ANV_KIND_KW) {
            o->ohas &= ~bit;
            *px = 0;
            *pct = -1;
        } else {
            o->ohas |= bit;
            if (val->pct) {
                *pct = (int)(val->v[0] +
                             (val->v[0] >= 0 ? 0.5 : -0.5));
                *px = 0;
            } else {
                *px = (int)(val->v[0] +
                            (val->v[0] >= 0 ? 0.5 : -0.5));
                *pct = -1;
            }
        }
        break;
    }
    case ANP_FONTSIZE:
        o->fs1000 = (int)(val->v[0] * 1000 + 0.5);
        if (o->fs1000 < 1000) o->fs1000 = 1000;
        if (o->fs1000 > 288000) o->fs1000 = 288000;
        break;
    case ANP_MT: case ANP_MR: case ANP_MB: case ANP_ML:
    case ANP_PT: case ANP_PR: case ANP_PB: case ANP_PL: {
        int v = (int)(val->v[0] +
                      (val->v[0] >= 0 ? 0.5 : -0.5));
        if (prop == ANP_MT) o->mt = v;
        else if (prop == ANP_MR) o->mr = v;
        else if (prop == ANP_MB) o->mb = v;
        else if (prop == ANP_ML) o->ml = v;
        else if (prop == ANP_PT) o->pt = v < 0 ? 0 : v;
        else if (prop == ANP_PR) o->pr = v < 0 ? 0 : v;
        else if (prop == ANP_PB) o->pb = v < 0 ? 0 : v;
        else o->pl = v < 0 ? 0 : v;
        break;
    }
    case ANP_LS:
        o->ls100 = (int)(val->v[0] * 100 +
                         (val->v[0] >= 0 ? 0.5 : -0.5));
        break;
    case ANP_VIS:
        o->vis = val->v[0] ? 1 : 0;
        break;
    case ANP_BWIDTH:
        o->bw = (int)(val->v[0] + 0.5);
        if (o->bw < 0) o->bw = 0;
        break;
    case ANP_ZINDEX:
        o->z = (int)(val->v[0] +
                     (val->v[0] >= 0 ? 0.5 : -0.5));
        o->zhas = val->v[1] ? 1 : 0;
        break;
    case ANP_TRANSFORM:
        o->thas = 1;
        o->tdx = (int)(val->v[0] +
                       (val->v[0] >= 0 ? 0.5 : -0.5));
        o->tdy = (int)(val->v[1] +
                       (val->v[1] >= 0 ? 0.5 : -0.5));
        o->tdxpct = (int)(val->v[2] +
                          (val->v[2] >= 0 ? 0.5 : -0.5));
        o->tdypct = (int)(val->v[3] +
                          (val->v[3] >= 0 ? 0.5 : -0.5));
        o->tsx = (int)(val->v[4] * 1000 +
                       (val->v[4] >= 0 ? 0.5 : -0.5));
        o->tsy = (int)(val->v[5] * 1000 +
                       (val->v[5] >= 0 ? 0.5 : -0.5));
        o->trot = (int)(val->v[6] * 1000 +
                        (val->v[6] >= 0 ? 0.5 : -0.5));
        break;
    case ANP_CUSTOM: { /* HOUDINI-S1 */
        int i;
        if (!g_an_cname)
            break;
        for (i = 0; i < o->ncust; i++)
            if (!strcmp(o->cust[i].name, g_an_cname))
                break;
        if (i == o->ncust) {
            if (o->ncust >= 4)
                break;
            strncpy(o->cust[i].name, g_an_cname, 31);
            o->cust[i].name[31] = 0;
            o->ncust++;
        }
        if (val->kind == ANV_KIND_COLOR) {
            snprintf(o->cust[i].val, 96,
                     "rgb(%d, %d, %d)",
                     an_clamp255(val->v[0]),
                     an_clamp255(val->v[1]),
                     an_clamp255(val->v[2]));
        } else if (val->kind == ANV_KIND_NUM) {
            char nb[48];
            an_fmt_num(nb, (int)sizeof nb, val->v[0]);
            snprintf(o->cust[i].val, 96, "%s%s", nb,
                     val->pct ? "%" : val->unit);
        } else {
            strncpy(o->cust[i].val, val->raw, 95);
            o->cust[i].val[95] = 0;
        }
        break;
    }
    default:
        break;
    }
}

/* distribute missing keyframe offsets (spec rule) */
static void an_kf_distribute(struct an_effect *fx)
{
    int i, n = fx->nkf;
    if (n == 0)
        return;
    if (n == 1) {
        if (!fx->kf[0].has_offset) {
            fx->kf[0].offset = 1;
            fx->kf[0].has_offset = 1;
        }
        return;
    }
    if (!fx->kf[0].has_offset) {
        fx->kf[0].offset = 0;
        fx->kf[0].has_offset = 1;
    }
    if (!fx->kf[n - 1].has_offset) {
        fx->kf[n - 1].offset = 1;
        fx->kf[n - 1].has_offset = 1;
    }
    i = 0;
    while (i < n) {
        int j;
        if (fx->kf[i].has_offset) {
            i++;
            continue;
        }
        j = i;
        while (j < n && !fx->kf[j].has_offset)
            j++;
        {
            double a = fx->kf[i - 1].offset;
            double b = fx->kf[j].offset;
            int k, cnt = j - i;
            for (k = 0; k < cnt; k++) {
                fx->kf[i + k].offset =
                    a + (b - a) * (k + 1) / (cnt + 1);
                fx->kf[i + k].has_offset = 1;
            }
        }
        i = j;
    }
    /* stable sort by offset */
    for (i = 1; i < n; i++) {
        struct an_keyframe tmp = fx->kf[i];
        int j = i - 1;
        while (j >= 0 && fx->kf[j].offset > tmp.offset) {
            fx->kf[j + 1] = fx->kf[j];
            j--;
        }
        fx->kf[j + 1] = tmp;
    }
}

/* Evaluate one animation at its current time; write
   driven properties into acc (starting from under).
   Returns 1 when in effect. */
static int an_anim_apply(struct an_anim *a,
                         const struct anim_vals *under,
                         struct anim_vals *acc)
{
    struct an_effect *fx;
    double ct, prog, iter, simple;
    int phase, in_effect, prop;
    if (a->fx < 0 || !g_fx[a->fx].used)
        return 0;
    fx = &g_fx[a->fx];
    ct = an_current_time(a);
    if (ct == AN_NO_TIME)
        return 0;
    in_effect = an_timing_eval(&fx->timing, ct, &phase,
                               &prog, &iter, &simple);
    if (!in_effect)
        return 0;
    /* effect easing transforms directed progress */
    prog = an_ease_eval(&fx->easing, prog);
    {
        int i2, k2;
        for (i2 = 0; i2 < fx->nkf; i2++)
            for (k2 = 0; k2 < fx->kf[i2].nprop; k2++) {
                struct an_kfprop *kp =
                    &fx->kf[i2].p[k2];
                if (kp->prop == ANP_CUSTOM &&
                    kp->val.kind == ANV_KIND_KW &&
                    houd_syntax_kind(kp->cname) >= 1 &&
                    houd_syntax_kind(kp->cname) <= 7) {
                    struct an_val nv;
                    if (an_parse_custom_value(
                            kp->cname, kp->val.raw,
                            36.0, &nv))
                        kp->val = nv;
                }
            }
    }
    for (prop = 0; prop < ANP_N; prop++) {
      /* HOUDINI-S1: ANP_CUSTOM expands per --* name */
      char cnames[4][32];
      int ncn = 1, cni;
      cnames[0][0] = 0;
      if (prop == ANP_CUSTOM) {
          int i2, k2;
          ncn = 0;
          for (i2 = 0; i2 < fx->nkf; i2++)
              for (k2 = 0; k2 < fx->kf[i2].nprop; k2++) {
                  int j2;
                  if (fx->kf[i2].p[k2].prop != ANP_CUSTOM)
                      continue;
                  for (j2 = 0; j2 < ncn; j2++)
                      if (!strcmp(cnames[j2],
                                  fx->kf[i2].p[k2].cname))
                          break;
                  if (j2 == ncn && ncn < 4) {
                      strncpy(cnames[ncn],
                              fx->kf[i2].p[k2].cname, 31);
                      cnames[ncn][31] = 0;
                      ncn++;
                  }
              }
          if (!ncn)
              continue;
      }
      for (cni = 0; cni < ncn; cni++) {
        g_an_cname = prop == ANP_CUSTOM ? cnames[cni] : 0;
        /* collect frames specifying prop */
        int idx[AN_MAX_KF], ni = 0, i, seg;
        const struct an_val *va, *vb;
        struct an_val under_v, va_buf, vb_buf, result;
        double oa, ob, local_t;
        int comp;
        for (i = 0; i < fx->nkf; i++) {
            int k;
            for (k = 0; k < fx->kf[i].nprop; k++)
                if (an_kf_match(&fx->kf[i].p[k], prop)) {
                    idx[ni++] = i;
                    break;
                }
        }
        if (!ni)
            continue;
        an_under_val(prop, under, &under_v);
        /* segment: last frame with offset <= prog */
        seg = -1;
        for (i = 0; i < ni; i++)
            if (fx->kf[idx[i]].offset <= prog)
                seg = i;
        /* easing overshoot (prog outside [0,1]) extrapolates
           the end segment instead of clamping */
        if (prog > 1 && ni >= 2)
            seg = ni - 2;
        if (prog < 0 && ni >= 2 &&
            fx->kf[idx[0]].offset <= 0)
            seg = 0;
        if (seg < 0) {
            /* before first specifying frame: interpolate
               from underlying at offset 0 (synthesized)
               when first offset > 0 */
            int k;
            vb = 0;
            for (k = 0; k < fx->kf[idx[0]].nprop; k++)
                if (an_kf_match(&fx->kf[idx[0]].p[k], prop))
                    vb = &fx->kf[idx[0]].p[k].val;
            oa = 0;
            ob = fx->kf[idx[0]].offset;
            va_buf = under_v;
            va = &va_buf;
            local_t = ob > oa ? prog / ob : 1;
            comp = fx->kf[idx[0]].composite >= 0
                       ? fx->kf[idx[0]].composite
                       : fx->composite;
            /* segment easing = synthesized frame: linear;
               the first frame's easing applies to the
               segment starting at it, not this one */
            an_val_interp(prop, va, vb, local_t, &result);
        } else if (seg == ni - 1) {
            int k;
            va = 0;
            for (k = 0; k < fx->kf[idx[seg]].nprop; k++)
                if (an_kf_match(&fx->kf[idx[seg]].p[k], prop))
                    va = &fx->kf[idx[seg]].p[k].val;
            oa = fx->kf[idx[seg]].offset;
            comp = fx->kf[idx[seg]].composite >= 0
                       ? fx->kf[idx[seg]].composite
                       : fx->composite;
            if (oa >= 1 || prog >= 1) {
                result = *va;
            } else {
                /* synthesize underlying at offset 1 */
                vb_buf = under_v;
                local_t = (prog - oa) / (1 - oa);
                if (fx->kf[idx[seg]].has_easing)
                    local_t = an_ease_eval(
                        &fx->kf[idx[seg]].easing,
                        an_clamp01(local_t));
                an_val_interp(prop, va, &vb_buf,
                              local_t, &result);
            }
        } else {
            int k;
            va = vb = 0;
            for (k = 0; k < fx->kf[idx[seg]].nprop; k++)
                if (an_kf_match(&fx->kf[idx[seg]].p[k], prop))
                    va = &fx->kf[idx[seg]].p[k].val;
            for (k = 0; k < fx->kf[idx[seg + 1]].nprop; k++)
                if (an_kf_match(&fx->kf[idx[seg + 1]].p[k], prop))
                    vb = &fx->kf[idx[seg + 1]].p[k].val;
            oa = fx->kf[idx[seg]].offset;
            ob = fx->kf[idx[seg + 1]].offset;
            comp = fx->kf[idx[seg]].composite >= 0
                       ? fx->kf[idx[seg]].composite
                       : fx->composite;
            local_t = ob > oa ? (prog - oa) / (ob - oa) : 1;
            if (fx->kf[idx[seg]].has_easing)
                local_t = an_ease_eval(
                    &fx->kf[idx[seg]].easing,
                    an_clamp01(local_t));
            an_val_interp(prop, va, vb, local_t, &result);
        }
        /* iterationComposite accumulate: add the
           per-iteration delta (last - first specifying
           value) times the iteration index */
        if (fx->iter_composite == AN_COMP_ACCUM &&
            iter > 0 && ni >= 1) {
            struct an_val first, last, delta;
            int k;
            first = under_v;
            last = under_v;
            for (k = 0; k < fx->kf[idx[0]].nprop; k++)
                if (an_kf_match(&fx->kf[idx[0]].p[k], prop))
                    first = fx->kf[idx[0]].p[k].val;
            for (k = 0; k < fx->kf[idx[ni - 1]].nprop; k++)
                if (an_kf_match(&fx->kf[idx[ni - 1]].p[k], prop))
                    last = fx->kf[idx[ni - 1]].p[k].val;
            if (fx->kf[idx[0]].offset > 0)
                first = under_v;
            if (fx->kf[idx[ni - 1]].offset < 1)
                last = under_v;
            delta = last;
            if (delta.kind == ANV_KIND_NUM &&
                first.kind == ANV_KIND_NUM)
                delta.v[0] = (last.v[0] - first.v[0]) * iter;
            else if (delta.kind == ANV_KIND_TF &&
                     first.kind == ANV_KIND_TF) {
                int m;
                for (m = 0; m < 7; m++)
                    delta.v[m] =
                        (last.v[m] - first.v[m]) * iter;
                delta.v[4] = pow(last.v[4] / 
                                 (first.v[4] ? first.v[4] : 1),
                                 iter);
                delta.v[5] = pow(last.v[5] /
                                 (first.v[5] ? first.v[5] : 1),
                                 iter);
                /* result scale multiplies below via add */
                {
                    struct an_val r2;
                    an_val_add(&result, &delta, &r2);
                    /* add() multiplied scale by delta
                       scale already; fix translate which
                       add() summed plainly - intended */
                    result = r2;
                }
                goto store;
            } else if (delta.kind == ANV_KIND_COLOR &&
                       first.kind == ANV_KIND_COLOR) {
                int m;
                for (m = 0; m < 4; m++)
                    delta.v[m] =
                        (last.v[m] - first.v[m]) * iter;
            } else {
                goto store;
            }
            {
                struct an_val r2;
                an_val_add(&result, &delta, &r2);
                result = r2;
            }
        }
    store:
        if (comp == AN_COMP_ADD ||
            comp == AN_COMP_ACCUM) {
            /* add onto the accumulated value so far
               (underlying + earlier animations) */
            struct an_val base, r2;
            an_under_val(prop, acc, &base);
            if (!(acc->has & an_prop_bit[prop]))
                base = under_v;
            an_val_add(&base, &result, &r2);
            result = r2;
        }
        an_val_store(prop, &result, acc);
      } /* cni */
    }
    g_an_cname = 0;
    return 1;
}

void anim_overlay(int node, const struct anim_vals *under,
                  struct anim_vals *out)
{
    int order[AN_MAX_ANIM], n = 0, i, j;
    *out = *under;
    out->has = 0;
    /* cascade order: transitions, CSS animations, WAAPI;
       within a kind, creation order */
    for (i = 0; i < AN_MAX_ANIM; i++)
        if (g_an[i].used && g_an[i].fx >= 0 &&
            g_fx[g_an[i].fx].used &&
            g_fx[g_an[i].fx].node == node)
            order[n++] = i;
    for (i = 1; i < n; i++) {
        int tmp = order[i];
        j = i - 1;
        while (j >= 0) {
            int ka = g_an[order[j]].kind == 2 ? 0 :
                     g_an[order[j]].kind == 1 ? 1 : 2;
            int kb = g_an[tmp].kind == 2 ? 0 :
                     g_an[tmp].kind == 1 ? 1 : 2;
            if (ka < kb ||
                (ka == kb &&
                 g_an[order[j]].seq < g_an[tmp].seq))
                break;
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = tmp;
    }
    for (i = 0; i < n; i++)
        an_anim_apply(&g_an[order[i]], under, out);
}

int anim_any_running(void)
{
    int i;
    for (i = 0; i < AN_MAX_ANIM; i++)
        if (g_an[i].used && an_play_state(&g_an[i]) == 1)
            return 1;
    return 0;
}

/* ---------- CSS declaration parsing ---------- */
/* split at top-level commas; returns count */
static int an_split_commas(const char *s, char parts[][192],
                           int maxparts)
{
    int n = 0, depth = 0, i = 0, start = 0;
    if (!s || !*s)
        return 0;
    for (;;) {
        char c = s[i];
        if (c == '(')
            depth++;
        else if (c == ')')
            depth--;
        if ((c == ',' && depth == 0) || c == 0) {
            int len = i - start;
            if (n < maxparts) {
                if (len > 191)
                    len = 191;
                memcpy(parts[n], s + start, len);
                parts[n][len] = 0;
                /* trim */
                {
                    char *p = parts[n];
                    int L;
                    while (*p == ' ' || *p == '\t')
                        memmove(p, p + 1, strlen(p));
                    L = (int)strlen(p);
                    while (L > 0 && (p[L - 1] == ' ' ||
                                     p[L - 1] == '\t'))
                        p[--L] = 0;
                }
                if (parts[n][0])
                    n++;
            }
            if (!c)
                break;
            start = i + 1;
        }
        i++;
    }
    return n;
}
/* next whitespace token (paren-aware) */
static int an_next_token(const char **pp, char *tok, int cap)
{
    const char *p = an_ws(*pp);
    int n = 0, depth = 0;
    if (!*p) {
        *pp = p;
        return 0;
    }
    while (*p && (depth > 0 || (*p != ' ' && *p != '\t'))) {
        if (*p == '(')
            depth++;
        else if (*p == ')')
            depth--;
        if (n < cap - 1)
            tok[n++] = *p;
        p++;
    }
    tok[n] = 0;
    *pp = p;
    return 1;
}
static int an_parse_time(const char *s, double *ms)
{
    double v;
    int n = an_parse_num(s, &v);
    if (!n)
        return 0;
    if (an_ci_eq(s + n, "ms")) {
        *ms = v;
        return 1;
    }
    if (an_ci_eq(s + n, "s")) {
        *ms = v * 1000;
        return 1;
    }
    if (!s[n] && v == 0) {
        *ms = 0;
        return 1;
    }
    return 0;
}
static int an_is_easing_tok(const char *tok)
{
    struct an_easing e;
    return an_ease_parse(tok, &e);
}
static int an_direction_id(const char *s)
{
    if (an_ci_eq(s, "normal")) return AN_DIR_NORMAL;
    if (an_ci_eq(s, "reverse")) return AN_DIR_REVERSE;
    if (an_ci_eq(s, "alternate")) return AN_DIR_ALTERNATE;
    if (an_ci_eq(s, "alternate-reverse"))
        return AN_DIR_ALTERNATE_REVERSE;
    return -1;
}
static int an_fill_id(const char *s)
{
    if (an_ci_eq(s, "none")) return AN_FILL_NONE;
    if (an_ci_eq(s, "forwards")) return AN_FILL_FORWARDS;
    if (an_ci_eq(s, "backwards")) return AN_FILL_BACKWARDS;
    if (an_ci_eq(s, "both")) return AN_FILL_BOTH;
    return -1;
}
static const char *an_direction_name(int d)
{
    return d == AN_DIR_REVERSE ? "reverse" :
           d == AN_DIR_ALTERNATE ? "alternate" :
           d == AN_DIR_ALTERNATE_REVERSE
               ? "alternate-reverse" : "normal";
}
static const char *an_fill_name(int f)
{
    return f == AN_FILL_FORWARDS ? "forwards" :
           f == AN_FILL_BACKWARDS ? "backwards" :
           f == AN_FILL_BOTH ? "both" : "none";
}
static int an_composite_id(const char *s)
{
    if (an_ci_eq(s, "replace")) return AN_COMP_REPLACE;
    if (an_ci_eq(s, "add")) return AN_COMP_ADD;
    if (an_ci_eq(s, "accumulate")) return AN_COMP_ACCUM;
    return -1;
}
static const char *an_composite_name(int c)
{
    return c == AN_COMP_ADD ? "add" :
           c == AN_COMP_ACCUM ? "accumulate" : "replace";
}

struct an_css_anim_spec {
    char name[48];
    double duration, delay, iterations;
    struct an_easing easing;
    int direction, fill, paused;
};
/* parse one animation shorthand item */
static int an_parse_anim_shorthand(const char *s,
                                   struct an_css_anim_spec *o)
{
    const char *p = s;
    char tok[192];
    int ntime = 0;
    memset(o, 0, sizeof *o);
    o->duration = 0;
    o->delay = 0;
    o->iterations = 1;
    o->direction = AN_DIR_NORMAL;
    o->fill = AN_FILL_NONE;
    an_ease_parse("ease", &o->easing);
    while (an_next_token(&p, tok, sizeof tok)) {
        double ms, v;
        int d;
        if (an_parse_time(tok, &ms)) {
            if (ntime == 0)
                o->duration = ms < 0 ? 0 : ms;
            else if (ntime == 1)
                o->delay = ms;
            ntime++;
        } else if (an_is_easing_tok(tok)) {
            an_ease_parse(tok, &o->easing);
        } else if (an_ci_eq(tok, "infinite")) {
            o->iterations = -1;
        } else if ((d = an_direction_id(tok)) >= 0) {
            o->direction = d;
        } else if (an_ci_eq(tok, "forwards") ||
                   an_ci_eq(tok, "backwards") ||
                   an_ci_eq(tok, "both")) {
            o->fill = an_fill_id(tok);
        } else if (an_ci_eq(tok, "running")) {
            o->paused = 0;
        } else if (an_ci_eq(tok, "paused")) {
            o->paused = 1;
        } else if (an_ci_eq(tok, "none")) {
            if (!o->name[0])
                strcpy(o->name, "none");
            else
                o->fill = AN_FILL_NONE;
        } else if (an_parse_num(tok, &v) ==
                   (int)strlen(tok)) {
            o->iterations = v;
        } else if (!o->name[0]) {
            /* keyframes name: case-sensitive */
            strncpy(o->name, tok, sizeof o->name - 1);
        }
    }
    return o->name[0] && strcmp(o->name, "none") != 0;
}

struct an_css_trans_spec {
    char prop[40];
    double duration, delay;
    struct an_easing easing;
};
static int an_parse_trans_shorthand(const char *s,
                                    struct an_css_trans_spec *o)
{
    const char *p = s;
    char tok[192];
    int ntime = 0;
    memset(o, 0, sizeof *o);
    strcpy(o->prop, "all");
    o->duration = 0;
    o->delay = 0;
    an_ease_parse("ease", &o->easing);
    while (an_next_token(&p, tok, sizeof tok)) {
        double ms;
        if (an_parse_time(tok, &ms)) {
            if (ntime == 0)
                o->duration = ms < 0 ? 0 : ms;
            else if (ntime == 1)
                o->delay = ms;
            ntime++;
        } else if (an_is_easing_tok(tok)) {
            an_ease_parse(tok, &o->easing);
        } else {
            an_lower(o->prop, tok, sizeof o->prop);
        }
    }
    return strcmp(o->prop, "none") != 0;
}

/* extract "prop:value" pairs from a spec string built by
   ui.c ("animation:...;animation-duration:...;") */
static int an_spec_get(const char *spec, const char *prop,
                       char *out, int cap)
{
    const char *p = spec;
    int found = 0;
    out[0] = 0;
    if (!spec)
        return 0;
    while (*p) {
        const char *semi = strchr(p, ';');
        int len = semi ? (int)(semi - p) : (int)strlen(p);
        const char *colon = memchr(p, ':', len);
        if (colon) {
            int plen = (int)(colon - p);
            if (plen == (int)strlen(prop) &&
                !memcmp(p, prop, plen)) {
                int vlen = len - plen - 1;
                if (vlen >= cap)
                    vlen = cap - 1;
                memcpy(out, colon + 1, vlen);
                out[vlen] = 0;
                found = 1;
            }
        }
        if (!semi)
            break;
        p = semi + 1;
    }
    return found;
}

/* build effect keyframes from @keyframes serialization
   "offset_milli|decls;offset_milli|decls" (ui.c) */
static int an_load_keyframes(struct an_effect *fx,
                             const char *name, double fs_px)
{
    static char buf[4096];
    char *p;
    fx->nkf = 0;
    if (dom_keyframes(name, buf, sizeof buf) < 0)
        return 0;
    p = buf;
    while (*p && fx->nkf < AN_MAX_KF) {
        char *bar = strchr(p, '|');
        char *semi;
        struct an_keyframe *kf;
        if (!bar)
            break;
        kf = &fx->kf[fx->nkf];
        memset(kf, 0, sizeof *kf);
        kf->offset = atoi(p) / 1000.0;
        kf->has_offset = 1;
        kf->composite = -1;
        an_ease_linear(&kf->easing);
        semi = strchr(bar, ';');
        {
            /* decls between bar+1 and semi (or end);
               decl separator inside is \x01 from ui.c */
            char *d = bar + 1;
            char *end = semi ? semi : bar + strlen(bar);
            while (d < end) {
                char *sep = memchr(d, 1, end - d);
                char *colon;
                int dlen = sep ? (int)(sep - d)
                               : (int)(end - d);
                colon = memchr(d, ':', dlen);
                if (colon) {
                    char prop[40], val[160];
                    int plen = (int)(colon - d);
                    int vlen = dlen - plen - 1;
                    if (plen >= (int)sizeof prop)
                        plen = sizeof prop - 1;
                    memcpy(prop, d, plen);
                    prop[plen] = 0;
                    if (vlen >= (int)sizeof val)
                        vlen = sizeof val - 1;
                    memcpy(val, colon + 1, vlen);
                    val[vlen] = 0;
                    if (!strcmp(prop,
                                "animation-timing-function")) {
                        if (an_ease_parse(val, &kf->easing))
                            kf->has_easing = 1;
                    } else {
                        int pid = an_prop_id(prop);
                        if (pid >= 0 &&
                            kf->nprop < AN_MAX_KFPROP) {
                            struct an_kfprop *kp =
                                &kf->p[kf->nprop];
                            if (pid == ANP_CUSTOM
                                    ? an_parse_custom_value(
                                          prop, val, fs_px,
                                          &kp->val)
                                    : an_parse_value(pid, val,
                                                     fs_px,
                                                     &kp->val)) {
                                kp->prop = pid;
                                strncpy(kp->raw, val,
                                        sizeof kp->raw - 1);
                                strncpy(kp->cname, prop,
                                        sizeof kp->cname - 1);
                                kf->nprop++;
                            }
                        }
                    }
                }
                if (!sep)
                    break;
                d = sep + 1;
            }
        }
        fx->nkf++;
        if (!semi)
            break;
        p = semi + 1;
    }
    an_kf_distribute(fx);
    return fx->nkf > 0;
}

/* ---------- CSS reconciliation + transitions ---------- */
#define AN_MAX_NODE 2048
static struct anim_vals g_an_prev[AN_MAX_NODE];
static unsigned char g_an_prev_seen[AN_MAX_NODE];
static int g_an_in_parse;

void anim_css_begin(void)
{
    int i;
    g_an_in_parse = 1;
    for (i = 0; i < AN_MAX_ANIM; i++)
        if (g_an[i].used && g_an[i].kind == 1)
            g_an[i].seen = 0;
}
void anim_css_end(void)
{
    int i;
    g_an_in_parse = 0;
    for (i = 0; i < AN_MAX_ANIM; i++)
        if (g_an[i].used && g_an[i].kind == 1 &&
            !g_an[i].seen) {
            int fx = g_an[i].fx;
            an_anim_free(i);
            if (fx >= 0)
                an_fx_free(fx);
        }
}

static void an_start_anim(struct an_anim *a, int paused)
{
    if (!g_an_ctx && !g_an_pending_t0)
        g_an_pending_t0 = js_host_millis();
    if (paused) {
        a->has_hold = 1;
        a->hold_time = 0;
        a->has_start = 0;
    } else {
        a->has_start = 1;
        a->start_time = g_an_ctx
                            ? an_timeline_now()
                            : (double)(js_host_millis() -
                                       g_an_pending_t0);
        a->has_hold = 0;
    }
}

/* forward */
static void an_fire_finish(struct an_anim *a, int cancelled);
static JSValue an_wrap_anim(JSContext *ctx, int idx);
static void an_new_finished_promise(struct an_anim *a);

void anim_css_declare(int node, const char *anim_spec,
                      const char *trans_spec,
                      const struct anim_vals *under)
{
    char val[512];
    double fs_px = under->fs1000 / 1000.0;
    if (node <= 0 || node >= AN_MAX_NODE)
        return;
    /* --- CSS animations --- */
    {
        struct an_css_anim_spec specs[4];
        int nspec = 0, i;
        char shorthand[512];
        if (anim_spec && an_spec_get(anim_spec, "animation",
                                     shorthand,
                                     sizeof shorthand)) {
            char parts[4][192];
            int np = an_split_commas(shorthand, parts, 4);
            for (i = 0; i < np && nspec < 4; i++)
                if (an_parse_anim_shorthand(parts[i],
                                            &specs[nspec]))
                    nspec++;
        }
        /* longhands override / define */
        {
            char names[4][192], durs[4][192], delays[4][192],
                 iters[4][192], dirs[4][192], fills[4][192],
                 easings[4][192], plays[4][192];
            int nn = 0, nd = 0, ndl = 0, ni = 0, ndr = 0,
                nf = 0, ne = 0, npl = 0;
            if (anim_spec &&
                an_spec_get(anim_spec, "animation-name",
                            val, sizeof val))
                nn = an_split_commas(val, names, 4);
            if (nn > 0 && nspec == 0) {
                for (i = 0; i < nn && nspec < 4; i++) {
                    memset(&specs[nspec], 0,
                           sizeof specs[0]);
                    specs[nspec].iterations = 1;
                    an_ease_parse("ease",
                                  &specs[nspec].easing);
                    strncpy(specs[nspec].name, names[i],
                            sizeof specs[0].name - 1);
                    if (strcmp(specs[nspec].name, "none"))
                        nspec++;
                }
            }
            if (anim_spec &&
                an_spec_get(anim_spec, "animation-duration",
                            val, sizeof val))
                nd = an_split_commas(val, durs, 4);
            if (anim_spec &&
                an_spec_get(anim_spec, "animation-delay",
                            val, sizeof val))
                ndl = an_split_commas(val, delays, 4);
            if (anim_spec &&
                an_spec_get(anim_spec,
                            "animation-iteration-count",
                            val, sizeof val))
                ni = an_split_commas(val, iters, 4);
            if (anim_spec &&
                an_spec_get(anim_spec, "animation-direction",
                            val, sizeof val))
                ndr = an_split_commas(val, dirs, 4);
            if (anim_spec &&
                an_spec_get(anim_spec, "animation-fill-mode",
                            val, sizeof val))
                nf = an_split_commas(val, fills, 4);
            if (anim_spec &&
                an_spec_get(anim_spec,
                            "animation-timing-function",
                            val, sizeof val))
                ne = an_split_commas(val, easings, 4);
            if (anim_spec &&
                an_spec_get(anim_spec, "animation-play-state",
                            val, sizeof val))
                npl = an_split_commas(val, plays, 4);
            for (i = 0; i < nspec; i++) {
                double ms, v;
                int d;
                if (nd)
                    if (an_parse_time(durs[i % nd], &ms))
                        specs[i].duration = ms < 0 ? 0 : ms;
                if (ndl)
                    if (an_parse_time(delays[i % ndl], &ms))
                        specs[i].delay = ms;
                if (ni) {
                    if (an_ci_eq(iters[i % ni], "infinite"))
                        specs[i].iterations = -1;
                    else if (an_parse_num(iters[i % ni], &v))
                        specs[i].iterations = v;
                }
                if (ndr) {
                    d = an_direction_id(dirs[i % ndr]);
                    if (d >= 0)
                        specs[i].direction = d;
                }
                if (nf) {
                    d = an_fill_id(fills[i % nf]);
                    if (d >= 0)
                        specs[i].fill = d;
                }
                if (ne)
                    an_ease_parse(easings[i % ne],
                                  &specs[i].easing);
                if (npl)
                    specs[i].paused =
                        an_ci_eq(plays[i % npl], "paused");
            }
        }
        for (i = 0; i < nspec; i++) {
            char sig[224];
            int ai, found = -1;
            snprintf(sig, sizeof sig,
                     "%d|%s|%.3f|%.3f|%.3f|%d|%d|%d|%d|"
                     "%.4f,%.4f,%.4f,%.4f|%d",
                     node, specs[i].name, specs[i].duration,
                     specs[i].delay, specs[i].iterations,
                     specs[i].direction, specs[i].fill,
                     specs[i].easing.kind,
                     specs[i].easing.steps,
                     specs[i].easing.x1, specs[i].easing.y1,
                     specs[i].easing.x2, specs[i].easing.y2,
                     specs[i].easing.jump);
            for (ai = 0; ai < AN_MAX_ANIM; ai++)
                if (g_an[ai].used && g_an[ai].kind == 1 &&
                    !strcmp(g_an[ai].sig, sig)) {
                    found = ai;
                    break;
                }
            if (found >= 0) {
                g_an[found].seen = 1;
                /* play-state may have flipped */
                if (specs[i].paused &&
                    an_play_state(&g_an[found]) == 1) {
                    g_an[found].hold_time =
                        an_current_time(&g_an[found]);
                    g_an[found].has_hold = 1;
                    g_an[found].has_start = 0;
                } else if (!specs[i].paused &&
                           an_play_state(&g_an[found]) == 2 &&
                           !g_an[found].finished_fired) {
                    g_an[found].start_time =
                        an_timeline_now() -
                        g_an[found].hold_time /
                            g_an[found].rate;
                    g_an[found].has_start = 1;
                    g_an[found].has_hold = 0;
                }
                continue;
            }
            {
                int fx = an_fx_alloc();
                int an;
                if (fx < 0)
                    continue;
                g_fx[fx].node = node;
                g_fx[fx].timing.delay = specs[i].delay;
                g_fx[fx].timing.duration = specs[i].duration;
                g_fx[fx].timing.iterations =
                    specs[i].iterations;
                g_fx[fx].timing.direction =
                    specs[i].direction;
                g_fx[fx].timing.fill = specs[i].fill;
                g_fx[fx].easing = specs[i].easing;
                if (!an_load_keyframes(&g_fx[fx],
                                       specs[i].name,
                                       fs_px)) {
                    an_fx_free(fx);
                    continue;
                }
                an = an_anim_alloc();
                if (an < 0) {
                    an_fx_free(fx);
                    continue;
                }
                g_an[an].kind = 1;
                g_an[an].fx = fx;
                g_an[an].seen = 1;
                strncpy(g_an[an].css_name, specs[i].name,
                        sizeof g_an[an].css_name - 1);
                strncpy(g_an[an].id, specs[i].name,
                        sizeof g_an[an].id - 1);
                strncpy(g_an[an].sig, sig,
                        sizeof g_an[an].sig - 1);
                an_start_anim(&g_an[an], specs[i].paused);
                an_new_finished_promise(&g_an[an]);
                {
                    char m[96];
                    snprintf(m, sizeof m,
                             "anim css start node=%d name=%s",
                             node, specs[i].name);
                    js_host_marker(m);
                }
            }
        }
    }
    /* --- transitions --- */
    {
        struct an_css_trans_spec tspecs[8];
        int nts = 0, i;
        char shorthand[512];
        if (trans_spec &&
            an_spec_get(trans_spec, "transition",
                        shorthand, sizeof shorthand)) {
            char parts[8][192];
            int np = an_split_commas(shorthand, parts, 8);
            for (i = 0; i < np && nts < 8; i++)
                if (an_parse_trans_shorthand(parts[i],
                                             &tspecs[nts]))
                    nts++;
        }
        {
            char props[8][192], durs[8][192],
                 delays[8][192], easings[8][192];
            int npr = 0, nd = 0, ndl = 0, ne = 0;
            if (trans_spec &&
                an_spec_get(trans_spec, "transition-property",
                            val, sizeof val))
                npr = an_split_commas(val, props, 8);
            if (npr > 0 && nts == 0) {
                for (i = 0; i < npr && nts < 8; i++) {
                    memset(&tspecs[nts], 0,
                           sizeof tspecs[0]);
                    an_ease_parse("ease",
                                  &tspecs[nts].easing);
                    an_lower(tspecs[nts].prop, props[i],
                             sizeof tspecs[0].prop);
                    if (strcmp(tspecs[nts].prop, "none"))
                        nts++;
                }
            }
            if (trans_spec &&
                an_spec_get(trans_spec, "transition-duration",
                            val, sizeof val))
                nd = an_split_commas(val, durs, 8);
            if (trans_spec &&
                an_spec_get(trans_spec, "transition-delay",
                            val, sizeof val))
                ndl = an_split_commas(val, delays, 8);
            if (trans_spec &&
                an_spec_get(trans_spec,
                            "transition-timing-function",
                            val, sizeof val))
                ne = an_split_commas(val, easings, 8);
            for (i = 0; i < nts; i++) {
                double ms;
                if (nd && an_parse_time(durs[i % nd], &ms))
                    tspecs[i].duration = ms < 0 ? 0 : ms;
                if (ndl && an_parse_time(delays[i % ndl], &ms))
                    tspecs[i].delay = ms;
                if (ne)
                    an_ease_parse(easings[i % ne],
                                  &tspecs[i].easing);
            }
        }
        if (nts > 0 && g_an_prev_seen[node]) {
            /* compare underlying values per property */
            int prop;
            for (prop = 0; prop < ANP_N; prop++) {
              /* HOUDINI-S1: custom names from tspecs/under */
              char cnames[4][32];
              int ncn = 1, cni;
              cnames[0][0] = 0;
              if (prop == ANP_CUSTOM) {
                  int ti2, ci2;
                  ncn = 0;
                  for (ti2 = 0; ti2 < nts; ti2++) {
                      if (tspecs[ti2].prop[0] == '-' &&
                          tspecs[ti2].prop[1] == '-' &&
                          ncn < 4) {
                          strncpy(cnames[ncn],
                                  tspecs[ti2].prop, 31);
                          cnames[ncn][31] = 0;
                          ncn++;
                      } else if (!strcmp(tspecs[ti2].prop,
                                         "all")) {
                          for (ci2 = 0;
                               ci2 < under->ncust &&
                               ncn < 4; ci2++) {
                              strncpy(cnames[ncn],
                                      under->cust[ci2].name,
                                      31);
                              cnames[ncn][31] = 0;
                              ncn++;
                          }
                      }
                  }
                  if (!ncn)
                      continue;
              }
              for (cni = 0; cni < ncn; cni++) {
                struct an_val oldv, newv;
                int ti, match = -1;
                g_an_cname = prop == ANP_CUSTOM
                                 ? cnames[cni] : 0;
                for (ti = 0; ti < nts; ti++) {
                    if (!strcmp(tspecs[ti].prop, "all") ||
                        (prop == ANP_CUSTOM
                             ? !strcmp(tspecs[ti].prop,
                                       cnames[cni])
                             : an_prop_id(tspecs[ti].prop)
                                   == prop))
                        match = ti; /* last wins */
                }
                if (match < 0)
                    continue;
                if (tspecs[match].duration <= 0 &&
                    tspecs[match].delay <= 0)
                    continue;
                an_under_val(prop, &g_an_prev[node], &oldv);
                an_under_val(prop, under, &newv);
                {
                    int same = oldv.kind == newv.kind &&
                               oldv.pct == newv.pct;
                    int m;
                    if (same)
                        for (m = 0; m < 7; m++)
                            if (fabs(oldv.v[m] - newv.v[m]) >
                                1e-9)
                                same = 0;
                    if (same)
                        continue;
                }
                /* interrupt: start from current animated
                   value if a transition on this prop is
                   running */
                {
                    int ai;
                    struct anim_vals acc;
                    anim_overlay(node, &g_an_prev[node],
                                 &acc);
                    if (acc.has & an_prop_bit[prop])
                        an_under_val(prop, &acc, &oldv);
                    for (ai = 0; ai < AN_MAX_ANIM; ai++)
                        if (g_an[ai].used &&
                            g_an[ai].kind == 2 &&
                            g_an[ai].fx >= 0 &&
                            g_fx[g_an[ai].fx].node == node &&
                            (prop == ANP_CUSTOM
                                 ? !strcmp(
                                       g_an[ai].trans_prop,
                                       cnames[cni])
                                 : an_prop_id(
                                       g_an[ai].trans_prop)
                                       == prop)) {
                            int fx = g_an[ai].fx;
                            an_queue_event(
                                node, "transitioncancel", "",
                                0, g_an_cname ? g_an_cname
                                              : an_prop_names[prop]);
                            an_anim_free(ai);
                            if (fx >= 0)
                                an_fx_free(fx);
                        }
                }
                {
                    int fx = an_fx_alloc();
                    int an;
                    struct an_keyframe *k0, *k1;
                    if (fx < 0)
                        continue;
                    g_fx[fx].node = node;
                    g_fx[fx].timing.delay =
                        tspecs[match].delay;
                    g_fx[fx].timing.duration =
                        tspecs[match].duration;
                    g_fx[fx].timing.iterations = 1;
                    g_fx[fx].timing.fill = AN_FILL_BOTH;
                    g_fx[fx].easing = tspecs[match].easing;
                    g_fx[fx].nkf = 2;
                    k0 = &g_fx[fx].kf[0];
                    k1 = &g_fx[fx].kf[1];
                    memset(k0, 0, sizeof *k0);
                    memset(k1, 0, sizeof *k1);
                    k0->offset = 0;
                    k0->has_offset = 1;
                    k0->composite = -1;
                    k0->nprop = 1;
                    k0->p[0].prop = prop;
                    k0->p[0].val = oldv;
                    if (g_an_cname)
                        strncpy(k0->p[0].cname, g_an_cname,
                                sizeof k0->p[0].cname - 1);
                    k1->offset = 1;
                    k1->has_offset = 1;
                    k1->composite = -1;
                    k1->nprop = 1;
                    k1->p[0].prop = prop;
                    k1->p[0].val = newv;
                    if (g_an_cname)
                        strncpy(k1->p[0].cname, g_an_cname,
                                sizeof k1->p[0].cname - 1);
                    an = an_anim_alloc();
                    if (an < 0) {
                        an_fx_free(fx);
                        continue;
                    }
                    g_an[an].kind = 2;
                    g_an[an].fx = fx;
                    strncpy(g_an[an].trans_prop,
                            g_an_cname ? g_an_cname
                                       : an_prop_names[prop],
                            sizeof g_an[an].trans_prop - 1);
                    an_start_anim(&g_an[an], 0);
                    an_new_finished_promise(&g_an[an]);
                    an_queue_event(node, "transitionrun",
                                      "", 0,
                                      g_an_cname ? g_an_cname
                                                 : an_prop_names[prop]);
                    {
                        char m[96];
                        snprintf(m, sizeof m,
                                 "anim trans start node=%d "
                                 "prop=%s",
                                 node, g_an_cname ? g_an_cname
                                                  : an_prop_names[prop]);
                        js_host_marker(m);
                    }
                }
              } /* cni */
            }
            g_an_cname = 0;
        }
    }
    g_an_prev[node] = *under;
    g_an_prev_seen[node] = 1;
}

/* ---------- finish/cancel events, tick ---------- */
static void an_call_handler(JSValue fn, struct an_anim *a,
                            const char *type)
{
    JSValue ev, self, r;
    if (!g_an_ctx || !JS_IsFunction(g_an_ctx, fn))
        return;
    ev = JS_NewObject(g_an_ctx);
    JS_SetPropertyStr(g_an_ctx, ev, "type",
                      JS_NewString(g_an_ctx, type));
    self = an_wrap_anim(g_an_ctx,
                        (int)(a - g_an));
    JS_SetPropertyStr(g_an_ctx, ev, "target",
                      JS_DupValue(g_an_ctx, self));
    JS_SetPropertyStr(g_an_ctx, ev, "currentTarget",
                      JS_DupValue(g_an_ctx, self));
    {
        double ct = an_current_time(a);
        if (ct == AN_NO_TIME)
            JS_SetPropertyStr(g_an_ctx, ev, "currentTime",
                              JS_NULL);
        else
            JS_SetPropertyStr(g_an_ctx, ev, "currentTime",
                              JS_NewFloat64(g_an_ctx, ct));
    }
    JS_SetPropertyStr(g_an_ctx, ev, "timelineTime",
                      JS_NewFloat64(g_an_ctx,
                                    an_timeline_now()));
    r = JS_Call(g_an_ctx, fn, self, 1, &ev);
    if (JS_IsException(r)) {
        JSValue ex = JS_GetException(g_an_ctx);
        JS_FreeValue(g_an_ctx, ex);
    }
    JS_FreeValue(g_an_ctx, r);
    JS_FreeValue(g_an_ctx, ev);
    JS_FreeValue(g_an_ctx, self);
}
static void an_fire_finish(struct an_anim *a, int cancelled)
{
    int k;
    if (!g_an_ctx)
        return 0;
    if (cancelled) {
        if (!JS_IsUndefined(a->fin_reject) &&
            JS_IsFunction(g_an_ctx, a->fin_reject)) {
            JSValue err = JS_NewError(g_an_ctx);
            JSValue r;
            JS_SetPropertyStr(g_an_ctx, err, "name",
                              JS_NewString(g_an_ctx,
                                           "AbortError"));
            JS_SetPropertyStr(g_an_ctx, err, "message",
                              JS_NewString(g_an_ctx,
                                           "animation "
                                           "cancelled"));
            r = JS_Call(g_an_ctx, a->fin_reject,
                        JS_UNDEFINED, 1, &err);
            JS_FreeValue(g_an_ctx, r);
            JS_FreeValue(g_an_ctx, err);
        }
        an_call_handler(a->oncancel, a, "cancel");
        for (k = 0; k < a->nlisteners; k++)
            if (a->listener_type[k] == 1)
                an_call_handler(a->listeners[k], a,
                                "cancel");
    } else {
        if (!JS_IsUndefined(a->fin_resolve) &&
            JS_IsFunction(g_an_ctx, a->fin_resolve)) {
            JSValue self = an_wrap_anim(g_an_ctx,
                                        (int)(a - g_an));
            JSValue r = JS_Call(g_an_ctx, a->fin_resolve,
                                JS_UNDEFINED, 1, &self);
            JS_FreeValue(g_an_ctx, r);
            JS_FreeValue(g_an_ctx, self);
        }
        an_call_handler(a->onfinish, a, "finish");
        for (k = 0; k < a->nlisteners; k++)
            if (a->listener_type[k] == 0)
                an_call_handler(a->listeners[k], a,
                                "finish");
    }
}
static void an_new_finished_promise(struct an_anim *a)
{
    JSValue resolving[2];
    if (!g_an_ctx)
        return;
    if (!JS_IsUndefined(a->fin_promise))
        JS_FreeValue(g_an_ctx, a->fin_promise);
    if (!JS_IsUndefined(a->fin_resolve))
        JS_FreeValue(g_an_ctx, a->fin_resolve);
    if (!JS_IsUndefined(a->fin_reject))
        JS_FreeValue(g_an_ctx, a->fin_reject);
    a->fin_promise = JS_NewPromiseCapability(g_an_ctx,
                                             resolving);
    a->fin_resolve = resolving[0];
    a->fin_reject = resolving[1];
}

int anim_tick(void)
{
    int i, any = 0;
    double now;
    if (!g_an_ctx)
        return 0;
    an_drain_events();
    now = an_timeline_now();
    for (i = 0; i < AN_MAX_ANIM; i++) {
        struct an_anim *a = &g_an[i];
        struct an_effect *fx;
        double ct, end;
        int state;
        if (!a->used || a->fx < 0 || !g_fx[a->fx].used)
            continue;
        fx = &g_fx[a->fx];
        state = an_play_state(a);
        ct = an_current_time(a);
        end = an_end_time(&fx->timing);
        if (state == 1)
            any = 1;
        /* CSS animationstart / transitionstart */
        if ((a->kind == 1 || a->kind == 2) &&
            !a->started_fired && ct != AN_NO_TIME &&
            ct >= fx->timing.delay) {
            a->started_fired = 1;
            if (a->kind == 1)
                an_queue_event(
                    fx->node, "animationstart",
                    a->css_name,
                    (ct - fx->timing.delay) / 1000.0, "");
            else
                an_queue_event(fx->node,
                                  "transitionstart", "",
                                  0, a->trans_prop);
        }
        /* animationiteration */
        if (a->kind == 1 && state == 1 &&
            ct != AN_NO_TIME) {
            double prog, iter, simple;
            int phase;
            if (an_timing_eval(&fx->timing, ct, &phase,
                               &prog, &iter, &simple) &&
                phase == AN_PHASE_ACTIVE) {
                if (a->last_iter >= 0 &&
                    iter > a->last_iter)
                    an_queue_event(
                        fx->node, "animationiteration",
                        a->css_name,
                        (ct - fx->timing.delay) / 1000.0,
                        "");
                a->last_iter = iter;
            }
        }
        /* finish */
        if (!a->finished_fired && state == 3 &&
            ct != AN_NO_TIME) {
            a->finished_fired = 1;
            /* hold at the boundary */
            if (a->rate >= 0 && end >= 0)
                a->hold_time = end;
            else
                a->hold_time = 0;
            a->has_hold = 1;
            a->has_start = 0;
            if (a->kind == 1) {
                an_queue_event(
                    fx->node, "animationend", a->css_name,
                    (end >= 0 ? end - fx->timing.delay
                              : 0) / 1000.0, "");
                {
                    char m[96];
                    snprintf(m, sizeof m,
                             "anim css end node=%d name=%s",
                             fx->node, a->css_name);
                    js_host_marker(m);
                }
            } else if (a->kind == 2) {
                an_queue_event(
                    fx->node, "transitionend", "",
                    fx->timing.duration / 1000.0,
                    a->trans_prop);
                {
                    char m[96];
                    snprintf(m, sizeof m,
                             "anim trans end node=%d prop=%s",
                             fx->node, a->trans_prop);
                    js_host_marker(m);
                }
            }
            an_fire_finish(a, 0);
            any = 1; /* one last relayout at the end value */
        }
    }
    /* repaint at ~30fps while anything runs */
    if (any && now - g_an_last_relayout >= 33) {
        g_an_last_relayout = now;
        anim_host_relayout();
    }
    an_drain_events();
    return any;
}

void anim_end_page(void)
{
    int i;
    for (i = 0; i < AN_MAX_ANIM; i++)
        if (g_an[i].used)
            an_anim_free(i);
    for (i = 0; i < AN_MAX_FX; i++)
        if (g_fx[i].used)
            an_fx_free(i);
    memset(g_an_prev_seen, 0, sizeof g_an_prev_seen);
    g_an_ctx = 0;
    g_an_pending_t0 = 0;
    g_an_last_relayout = 0;
}
/* live-tab blob: the two record tables + prev values.
   JSValues inside ride along as raw words - the same
   discipline waudio/rtc use (context heap is part of
   the live page state). */
struct an_live {
    struct an_anim an[AN_MAX_ANIM];
    struct an_effect fx[AN_MAX_FX];
    u64 t0;
    int seq;
    JSContext *ctx;
    JSClassID anim_class, fx_class;
};
static struct an_live g_an_live;
void *anim_live_table(int *size)
{
    *size = (int)sizeof g_an_live;
    return &g_an_live;
}
/* called around live save/restore by jsrun via the
   blob copy; this hook only shifts the timeline so a
   background stay does not advance animations */
void anim_live_shift(u64 elapsed_ms)
{
    g_anim_t0 += elapsed_ms;
    /* sync the live struct fields the blob carries */
    g_an_live.t0 = g_anim_t0;
}
/* jsrun calls these to move state in/out of the blob */
void anim_live_pack(void)
{
    memcpy(g_an_live.an, g_an, sizeof g_an);
    memcpy(g_an_live.fx, g_fx, sizeof g_fx);
    g_an_live.t0 = g_anim_t0;
    g_an_live.seq = g_an_seq;
    g_an_live.ctx = g_an_ctx;
    g_an_live.anim_class = g_anim_class_id;
    g_an_live.fx_class = g_fx_class_id;
}
void anim_live_unpack(void)
{
    memcpy(g_an, g_an_live.an, sizeof g_an);
    memcpy(g_fx, g_an_live.fx, sizeof g_fx);
    /* transition baselines re-form on the next declare;
       clearing seen prevents a spurious transition */
    memset(g_an_prev_seen, 0, sizeof g_an_prev_seen);
    g_anim_t0 = g_an_live.t0;
    g_an_seq = g_an_live.seq;
    g_an_ctx = g_an_live.ctx;
    g_anim_class_id = g_an_live.anim_class;
    g_fx_class_id = g_an_live.fx_class;
}

/* ---------- JS bindings ---------- */
static JSValue an_wrap_fx(JSContext *ctx, int idx)
{
    JSValue o;
    if (idx < 0 || !g_fx[idx].used)
        return JS_NULL;
    if (g_fx[idx].self_filled)
        return JS_DupValue(ctx, g_fx[idx].self);
    o = JS_NewObjectClass(ctx, g_fx_class_id);
    if (JS_IsException(o))
        return o;
    JS_SetOpaque(o, (void *)(uintptr_t)(idx + 1));
    g_fx[idx].self = JS_DupValue(ctx, o);
    g_fx[idx].self_filled = 1;
    return o;
}
static JSValue an_wrap_anim(JSContext *ctx, int idx)
{
    JSValue o;
    if (idx < 0 || !g_an[idx].used)
        return JS_NULL;
    if (g_an[idx].self_filled)
        return JS_DupValue(ctx, g_an[idx].self);
    o = JS_NewObjectClass(ctx, g_anim_class_id);
    if (JS_IsException(o))
        return o;
    JS_SetOpaque(o, (void *)(uintptr_t)(idx + 1));
    g_an[idx].self = JS_DupValue(ctx, o);
    g_an[idx].self_filled = 1;
    return o;
}
static int an_self_anim(JSValueConst v)
{
    void *op = JS_GetOpaque(v, g_anim_class_id);
    int i = op ? (int)(uintptr_t)op - 1 : -1;
    return (i >= 0 && i < AN_MAX_ANIM && g_an[i].used)
               ? i : -1;
}
static int an_self_fx(JSValueConst v)
{
    void *op = JS_GetOpaque(v, g_fx_class_id);
    int i = op ? (int)(uintptr_t)op - 1 : -1;
    return (i >= 0 && i < AN_MAX_FX && g_fx[i].used) ? i : -1;
}
static double an_js_num(JSContext *ctx, JSValueConst v,
                        double dflt)
{
    double d;
    if (JS_IsUndefined(v) || JS_IsNull(v))
        return dflt;
    if (JS_ToFloat64(ctx, &d, v))
        return dflt;
    return d;
}
static int an_js_str(JSContext *ctx, JSValueConst v,
                     char *buf, int cap)
{
    const char *s;
    if (JS_IsUndefined(v) || JS_IsNull(v))
        return 0;
    s = JS_ToCString(ctx, v);
    if (!s)
        return 0;
    strncpy(buf, s, cap - 1);
    buf[cap - 1] = 0;
    JS_FreeCString(ctx, s);
    return 1;
}

/* parse timing options (number or dict) into effect */
static void an_parse_options(JSContext *ctx, JSValueConst opt,
                             struct an_effect *fx,
                             struct an_anim *a)
{
    char buf[192];
    JSValue v;
    if (JS_IsNumber(opt)) {
        fx->timing.duration = an_js_num(ctx, opt, 0);
        if (fx->timing.duration < 0)
            fx->timing.duration = 0;
        return;
    }
    if (!JS_IsObject(opt))
        return;
    v = JS_GetPropertyStr(ctx, opt, "duration");
    if (!JS_IsUndefined(v)) {
        if (an_js_str(ctx, v, buf, sizeof buf) &&
            an_ci_eq(buf, "auto"))
            fx->timing.duration = 0;
        else
            fx->timing.duration = an_js_num(ctx, v, 0);
        if (fx->timing.duration < 0)
            fx->timing.duration = 0;
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, opt, "delay");
    if (!JS_IsUndefined(v))
        fx->timing.delay = an_js_num(ctx, v, 0);
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, opt, "endDelay");
    if (!JS_IsUndefined(v))
        fx->timing.end_delay = an_js_num(ctx, v, 0);
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, opt, "iterations");
    if (!JS_IsUndefined(v)) {
        double d = an_js_num(ctx, v, 1);
        fx->timing.iterations = d == INFINITY ? -1 : d;
        if (fx->timing.iterations < 0 &&
            fx->timing.iterations != -1)
            fx->timing.iterations = 0;
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, opt, "iterationStart");
    if (!JS_IsUndefined(v)) {
        fx->timing.iteration_start = an_js_num(ctx, v, 0);
        if (fx->timing.iteration_start < 0)
            fx->timing.iteration_start = 0;
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, opt, "direction");
    if (an_js_str(ctx, v, buf, sizeof buf)) {
        int d = an_direction_id(buf);
        if (d >= 0)
            fx->timing.direction = d;
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, opt, "fill");
    if (an_js_str(ctx, v, buf, sizeof buf)) {
        int d = an_fill_id(buf);
        if (d >= 0)
            fx->timing.fill = d;
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, opt, "easing");
    if (an_js_str(ctx, v, buf, sizeof buf))
        an_ease_parse(buf, &fx->easing);
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, opt, "composite");
    if (an_js_str(ctx, v, buf, sizeof buf)) {
        int d = an_composite_id(buf);
        if (d >= 0)
            fx->composite = d;
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, opt, "iterationComposite");
    if (an_js_str(ctx, v, buf, sizeof buf)) {
        int d = an_composite_id(buf);
        if (d >= 0)
            fx->iter_composite = d;
    }
    JS_FreeValue(ctx, v);
    if (a) {
        v = JS_GetPropertyStr(ctx, opt, "id");
        if (an_js_str(ctx, v, buf, sizeof buf))
            strncpy(a->id, buf, sizeof a->id - 1);
        JS_FreeValue(ctx, v);
    }
}

/* one keyframe dict -> an_keyframe */
static void an_parse_kf_dict(JSContext *ctx, JSValueConst obj,
                             struct an_keyframe *kf,
                             double fs_px)
{
    JSPropertyEnum *props;
    uint32_t nprops, i;
    memset(kf, 0, sizeof *kf);
    kf->composite = -1;
    an_ease_linear(&kf->easing);
    if (JS_GetOwnPropertyNames(ctx, &props, &nprops, obj,
                               JS_GPN_STRING_MASK |
                                   JS_GPN_ENUM_ONLY))
        return;
    for (i = 0; i < nprops; i++) {
        const char *name =
            JS_AtomToCString(ctx, props[i].atom);
        JSValue v;
        if (!name)
            continue;
        v = JS_GetProperty(ctx, obj, props[i].atom);
        if (!strcmp(name, "offset")) {
            if (!JS_IsNull(v) && !JS_IsUndefined(v)) {
                kf->offset = an_js_num(ctx, v, 0);
                kf->has_offset = 1;
            }
        } else if (!strcmp(name, "easing")) {
            char buf[192];
            if (an_js_str(ctx, v, buf, sizeof buf) &&
                an_ease_parse(buf, &kf->easing))
                kf->has_easing = 1;
        } else if (!strcmp(name, "composite")) {
            char buf[64];
            if (an_js_str(ctx, v, buf, sizeof buf))
                kf->composite = an_composite_id(buf);
        } else {
            int pid = an_prop_id(name);
            if (pid >= 0 && kf->nprop < AN_MAX_KFPROP) {
                char buf[192];
                struct an_kfprop *kp = &kf->p[kf->nprop];
                int ok = 0;
                if (JS_IsNumber(v)) {
                    double d = an_js_num(ctx, v, 0);
                    snprintf(buf, sizeof buf, "%g", d);
                    ok = pid == ANP_CUSTOM
                        ? an_parse_custom_value(name, buf,
                                                fs_px,
                                                &kp->val)
                        : an_parse_value(pid, buf, fs_px,
                                         &kp->val);
                } else if (an_js_str(ctx, v, buf,
                                     sizeof buf)) {
                    ok = pid == ANP_CUSTOM
                        ? an_parse_custom_value(name, buf,
                                                fs_px,
                                                &kp->val)
                        : an_parse_value(pid, buf, fs_px,
                                         &kp->val);
                }
                if (ok) {
                    kp->prop = pid;
                    strncpy(kp->raw, buf,
                            sizeof kp->raw - 1);
                    strncpy(kp->cname, name,
                            sizeof kp->cname - 1);
                    kf->nprop++;
                }
            }
        }
        JS_FreeValue(ctx, v);
        JS_FreeCString(ctx, name);
    }
    for (i = 0; i < nprops; i++)
        JS_FreeAtom(ctx, props[i].atom);
    js_free(ctx, props);
}

/* keyframes argument: array of dicts, property-indexed
   dict, or null */
static void an_parse_keyframes(JSContext *ctx,
                               JSValueConst kfs,
                               struct an_effect *fx)
{
    double fs_px = 36;
    fx->nkf = 0;
    if (fx->node > 0 && fx->node < AN_MAX_NODE &&
        g_an_prev_seen[fx->node])
        fs_px = g_an_prev[fx->node].fs1000 / 1000.0;
    if (JS_IsNull(kfs) || JS_IsUndefined(kfs))
        return;
    if (JS_IsArray(ctx, kfs)) {
        JSValue lv = JS_GetPropertyStr(ctx, kfs, "length");
        int n = (int)an_js_num(ctx, lv, 0), i;
        JS_FreeValue(ctx, lv);
        for (i = 0; i < n && fx->nkf < AN_MAX_KF; i++) {
            JSValue item =
                JS_GetPropertyUint32(ctx, kfs, i);
            if (JS_IsObject(item)) {
                an_parse_kf_dict(ctx, item,
                                 &fx->kf[fx->nkf], fs_px);
                fx->nkf++;
            }
            JS_FreeValue(ctx, item);
        }
    } else if (JS_IsObject(kfs)) {
        /* property-indexed: each property an array (or
           scalar); offset/easing/composite arrays align */
        JSPropertyEnum *props;
        uint32_t nprops, i;
        int maxlen = 0;
        if (JS_GetOwnPropertyNames(ctx, &props, &nprops, kfs,
                                   JS_GPN_STRING_MASK |
                                       JS_GPN_ENUM_ONLY))
            return;
        for (i = 0; i < nprops; i++) {
            const char *name =
                JS_AtomToCString(ctx, props[i].atom);
            JSValue v = JS_GetProperty(ctx, kfs,
                                       props[i].atom);
            int len = 1;
            if (JS_IsArray(ctx, v)) {
                JSValue lv =
                    JS_GetPropertyStr(ctx, v, "length");
                len = (int)an_js_num(ctx, lv, 0);
                JS_FreeValue(ctx, lv);
            }
            if (name && strcmp(name, "offset") &&
                strcmp(name, "easing") &&
                strcmp(name, "composite") &&
                an_prop_id(name) >= 0 && len > maxlen)
                maxlen = len;
            JS_FreeValue(ctx, v);
            if (name)
                JS_FreeCString(ctx, name);
        }
        if (maxlen > AN_MAX_KF)
            maxlen = AN_MAX_KF;
        fx->nkf = maxlen;
        {
            int k;
            for (k = 0; k < maxlen; k++) {
                memset(&fx->kf[k], 0, sizeof fx->kf[0]);
                fx->kf[k].composite = -1;
                an_ease_linear(&fx->kf[k].easing);
            }
        }
        for (i = 0; i < nprops; i++) {
            const char *name =
                JS_AtomToCString(ctx, props[i].atom);
            JSValue v;
            int is_arr, len, k;
            if (!name)
                continue;
            v = JS_GetProperty(ctx, kfs, props[i].atom);
            is_arr = JS_IsArray(ctx, v);
            len = maxlen;
            if (is_arr) {
                JSValue lv =
                    JS_GetPropertyStr(ctx, v, "length");
                len = (int)an_js_num(ctx, lv, 0);
                JS_FreeValue(ctx, lv);
            }
            for (k = 0; k < maxlen; k++) {
                JSValue item;
                if (is_arr) {
                    if (len == 0)
                        continue;
                    item = JS_GetPropertyUint32(
                        ctx, v, k < len ? k : len - 1);
                } else {
                    item = JS_DupValue(ctx, v);
                }
                if (!strcmp(name, "offset")) {
                    if (!JS_IsNull(item) &&
                        !JS_IsUndefined(item)) {
                        fx->kf[k].offset =
                            an_js_num(ctx, item, 0);
                        fx->kf[k].has_offset = 1;
                    }
                } else if (!strcmp(name, "easing")) {
                    char buf[192];
                    if (an_js_str(ctx, item, buf,
                                  sizeof buf) &&
                        an_ease_parse(buf,
                                      &fx->kf[k].easing))
                        fx->kf[k].has_easing = 1;
                } else if (!strcmp(name, "composite")) {
                    char buf[64];
                    if (an_js_str(ctx, item, buf,
                                  sizeof buf))
                        fx->kf[k].composite =
                            an_composite_id(buf);
                } else {
                    int pid = an_prop_id(name);
                    if (pid >= 0 &&
                        fx->kf[k].nprop < AN_MAX_KFPROP) {
                        char buf[192];
                        struct an_kfprop *kp =
                            &fx->kf[k].p[fx->kf[k].nprop];
                        int ok = 0;
                        if (JS_IsNumber(item)) {
                            snprintf(buf, sizeof buf, "%g",
                                     an_js_num(ctx, item, 0));
                            ok = pid == ANP_CUSTOM
                                ? an_parse_custom_value(
                                      name, buf, fs_px,
                                      &kp->val)
                                : an_parse_value(pid, buf,
                                                 fs_px,
                                                 &kp->val);
                        } else if (an_js_str(ctx, item, buf,
                                             sizeof buf)) {
                            ok = pid == ANP_CUSTOM
                                ? an_parse_custom_value(
                                      name, buf, fs_px,
                                      &kp->val)
                                : an_parse_value(pid, buf,
                                                 fs_px,
                                                 &kp->val);
                        }
                        if (ok) {
                            kp->prop = pid;
                            strncpy(kp->raw, buf,
                                    sizeof kp->raw - 1);
                            strncpy(kp->cname, name,
                                    sizeof kp->cname - 1);
                            fx->kf[k].nprop++;
                        }
                    }
                }
                JS_FreeValue(ctx, item);
            }
            JS_FreeValue(ctx, v);
            JS_FreeCString(ctx, name);
        }
        for (i = 0; i < nprops; i++)
            JS_FreeAtom(ctx, props[i].atom);
        js_free(ctx, props);
    }
    an_kf_distribute(fx);
}

static void an_easing_str(const struct an_easing *e,
                          char *buf, int cap)
{
    int i, off;
    switch (e->kind) {
    case AN_EASE_BEZIER:
        if (e->x1 == 0.25 && e->y1 == 0.1 &&
            e->x2 == 0.25 && e->y2 == 1)
            snprintf(buf, cap, "ease");
        else if (e->x1 == 0.42 && e->y1 == 0 &&
                 e->x2 == 1 && e->y2 == 1)
            snprintf(buf, cap, "ease-in");
        else if (e->x1 == 0 && e->y1 == 0 &&
                 e->x2 == 0.58 && e->y2 == 1)
            snprintf(buf, cap, "ease-out");
        else if (e->x1 == 0.42 && e->y1 == 0 &&
                 e->x2 == 0.58 && e->y2 == 1)
            snprintf(buf, cap, "ease-in-out");
        else
            snprintf(buf, cap, "cubic-bezier(%g, %g, %g, %g)",
                     e->x1, e->y1, e->x2, e->y2);
        break;
    case AN_EASE_STEPS:
        snprintf(buf, cap, "steps(%d, %s)", e->steps,
                 e->jump == AN_JUMP_START ? "jump-start" :
                 e->jump == AN_JUMP_NONE ? "jump-none" :
                 e->jump == AN_JUMP_BOTH ? "jump-both" :
                                           "jump-end");
        break;
    case AN_EASE_LINEAR_STOPS:
        off = snprintf(buf, cap, "linear(");
        for (i = 0; i < e->nstops && off < cap - 24; i++)
            off += snprintf(buf + off, cap - off,
                            "%s%g %g%%", i ? ", " : "",
                            e->stop_out[i],
                            e->stop_in[i] * 100);
        if (off < cap - 2)
            snprintf(buf + off, cap - off, ")");
        break;
    default:
        snprintf(buf, cap, "linear");
        break;
    }
}
static JSValue an_timing_dict(JSContext *ctx,
                              struct an_effect *fx,
                              int computed, double ct)
{
    JSValue o = JS_NewObject(ctx);
    char buf[256];
    JS_SetPropertyStr(ctx, o, "delay",
                      JS_NewFloat64(ctx, fx->timing.delay));
    JS_SetPropertyStr(ctx, o, "endDelay",
                      JS_NewFloat64(ctx,
                                    fx->timing.end_delay));
    JS_SetPropertyStr(ctx, o, "fill",
                      JS_NewString(ctx, an_fill_name(
                                            fx->timing.fill)));
    JS_SetPropertyStr(ctx, o, "iterationStart",
                      JS_NewFloat64(ctx,
                                    fx->timing
                                        .iteration_start));
    JS_SetPropertyStr(ctx, o, "iterations",
                      JS_NewFloat64(ctx,
                                    fx->timing.iterations < 0
                                        ? INFINITY
                                        : fx->timing
                                              .iterations));
    JS_SetPropertyStr(ctx, o, "duration",
                      JS_NewFloat64(ctx,
                                    fx->timing.duration));
    JS_SetPropertyStr(ctx, o, "direction",
                      JS_NewString(ctx, an_direction_name(
                                            fx->timing
                                                .direction)));
    an_easing_str(&fx->easing, buf, sizeof buf);
    JS_SetPropertyStr(ctx, o, "easing",
                      JS_NewString(ctx, buf));
    if (computed) {
        double prog, iter, simple, end;
        int phase, in_eff;
        end = an_end_time(&fx->timing);
        JS_SetPropertyStr(ctx, o, "endTime",
                          JS_NewFloat64(ctx,
                                        end < 0 ? INFINITY
                                                : end));
        JS_SetPropertyStr(ctx, o, "activeDuration",
                          JS_NewFloat64(ctx,
                                        fx->timing.iterations < 0
                                            ? INFINITY
                                            : fx->timing.duration *
                                                  fx->timing
                                                      .iterations));
        if (ct == AN_NO_TIME) {
            JS_SetPropertyStr(ctx, o, "phase",
                              JS_NewString(ctx, "idle"));
            JS_SetPropertyStr(ctx, o, "progress", JS_NULL);
            JS_SetPropertyStr(ctx, o, "currentIteration",
                              JS_NULL);
            JS_SetPropertyStr(ctx, o, "localTime", JS_NULL);
        } else {
            in_eff = an_timing_eval(&fx->timing, ct, &phase,
                                    &prog, &iter, &simple);
            JS_SetPropertyStr(ctx, o, "phase",
                              JS_NewString(ctx,
                                           phase == 0
                                               ? "before"
                                           : phase == 1
                                               ? "active"
                                               : "after"));
            if (in_eff) {
                JS_SetPropertyStr(ctx, o, "progress",
                                  JS_NewFloat64(ctx,
                                                an_ease_eval(
                                                    &fx->easing,
                                                    prog)));
                JS_SetPropertyStr(ctx, o,
                                  "currentIteration",
                                  JS_NewFloat64(ctx, iter));
            } else {
                JS_SetPropertyStr(ctx, o, "progress",
                                  JS_NULL);
                JS_SetPropertyStr(ctx, o,
                                  "currentIteration",
                                  JS_NULL);
            }
            JS_SetPropertyStr(ctx, o, "localTime",
                              JS_NewFloat64(ctx, ct));
        }
    }
    return o;
}

/* KeyframeEffect methods */
static JSValue an_fx_target_get(JSContext *ctx,
                                JSValueConst t)
{
    int i = an_self_fx(t);
    if (i < 0 || g_fx[i].node <= 0)
        return JS_NULL;
    return js_el_wrap_anim(g_fx[i].node);
}
static JSValue an_fx_target_set(JSContext *ctx,
                                JSValueConst t,
                                JSValueConst v)
{
    int i = an_self_fx(t);
    if (i >= 0) {
        if (JS_IsNull(v) || JS_IsUndefined(v))
            g_fx[i].node = -1;
        else {
            extern int js_el_node_anim(JSValueConst v);
            g_fx[i].node = js_el_node_anim(v);
        }
    }
    return JS_UNDEFINED;
}
static JSValue an_fx_get_kf(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    int i = an_self_fx(t), k, j;
    JSValue arr;
    (void)argc; (void)argv;
    arr = JS_NewArray(ctx);
    if (i < 0)
        return arr;
    for (k = 0; k < g_fx[i].nkf; k++) {
        JSValue o = JS_NewObject(ctx);
        char buf[256];
        JS_SetPropertyStr(ctx, o, "offset",
                          JS_NewFloat64(ctx,
                                        g_fx[i].kf[k].offset));
        if (g_fx[i].kf[k].has_easing) {
            an_easing_str(&g_fx[i].kf[k].easing, buf,
                          sizeof buf);
            JS_SetPropertyStr(ctx, o, "easing",
                              JS_NewString(ctx, buf));
        } else {
            JS_SetPropertyStr(ctx, o, "easing",
                              JS_NewString(ctx, "linear"));
        }
        JS_SetPropertyStr(ctx, o, "composite",
                          JS_NewString(ctx,
                                       g_fx[i].kf[k]
                                                   .composite >= 0
                                           ? an_composite_name(
                                                 g_fx[i].kf[k]
                                                     .composite)
                                           : "auto"));
        for (j = 0; j < g_fx[i].kf[k].nprop; j++) {
            int pid = g_fx[i].kf[k].p[j].prop;
            static const char *camel[ANP_N] = {
                "opacity", "color", "backgroundColor",
                "width", "height", "top", "right",
                "bottom", "left", "fontSize", "marginTop",
                "marginRight", "marginBottom", "marginLeft",
                "paddingTop", "paddingRight",
                "paddingBottom", "paddingLeft",
                "letterSpacing", "visibility",
                "borderColor", "borderWidth", "zIndex",
                "transform"
            };
            JS_SetPropertyStr(ctx, o, camel[pid],
                              JS_NewString(ctx,
                                           g_fx[i].kf[k]
                                               .p[j].raw));
        }
        JS_SetPropertyUint32(ctx, arr, k, o);
    }
    return arr;
}
static JSValue an_fx_set_kf(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    int i = an_self_fx(t);
    if (i >= 0 && argc >= 1)
        an_parse_keyframes(ctx, argv[0], &g_fx[i]);
    return JS_UNDEFINED;
}
static JSValue an_fx_get_timing(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    int i = an_self_fx(t);
    (void)argc; (void)argv;
    if (i < 0)
        return JS_NewObject(ctx);
    return an_timing_dict(ctx, &g_fx[i], 0, 0);
}
static JSValue an_fx_update_timing(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    int i = an_self_fx(t);
    if (i >= 0 && argc >= 1)
        an_parse_options(ctx, argv[0], &g_fx[i], 0);
    return JS_UNDEFINED;
}
static JSValue an_fx_get_computed(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    int i = an_self_fx(t), a;
    double ct = AN_NO_TIME;
    (void)argc; (void)argv;
    if (i < 0)
        return JS_NewObject(ctx);
    for (a = 0; a < AN_MAX_ANIM; a++)
        if (g_an[a].used && g_an[a].fx == i) {
            ct = an_current_time(&g_an[a]);
            break;
        }
    return an_timing_dict(ctx, &g_fx[i], 1, ct);
}
static JSValue an_fx_composite_get(JSContext *ctx,
                                   JSValueConst t)
{
    int i = an_self_fx(t);
    return JS_NewString(ctx, i >= 0 ? an_composite_name(
                                          g_fx[i].composite)
                                    : "replace");
}
static JSValue an_fx_composite_set(JSContext *ctx,
                                   JSValueConst t,
                                   JSValueConst v)
{
    int i = an_self_fx(t);
    char buf[64];
    if (i >= 0 && an_js_str(ctx, v, buf, sizeof buf)) {
        int d = an_composite_id(buf);
        if (d >= 0)
            g_fx[i].composite = d;
    }
    return JS_UNDEFINED;
}
static JSValue an_fx_iter_comp_get(JSContext *ctx,
                                   JSValueConst t)
{
    int i = an_self_fx(t);
    return JS_NewString(ctx, i >= 0 ? an_composite_name(
                                          g_fx[i]
                                              .iter_composite)
                                    : "replace");
}
static JSValue an_fx_iter_comp_set(JSContext *ctx,
                                   JSValueConst t,
                                   JSValueConst v)
{
    int i = an_self_fx(t);
    char buf[64];
    if (i >= 0 && an_js_str(ctx, v, buf, sizeof buf)) {
        int d = an_composite_id(buf);
        if (d >= 0)
            g_fx[i].iter_composite = d;
    }
    return JS_UNDEFINED;
}
static JSValue an_null_get(JSContext *ctx, JSValueConst t)
{
    (void)ctx; (void)t;
    return JS_NULL;
}
static const JSCFunctionListEntry an_fx_proto[] = {
    JS_CGETSET_DEF("target", an_fx_target_get,
                   an_fx_target_set),
    JS_CGETSET_DEF("pseudoElement", an_null_get, 0),
    JS_CGETSET_DEF("composite", an_fx_composite_get,
                   an_fx_composite_set),
    JS_CGETSET_DEF("iterationComposite",
                   an_fx_iter_comp_get,
                   an_fx_iter_comp_set),
    JS_CFUNC_DEF("getKeyframes", 0, an_fx_get_kf),
    JS_CFUNC_DEF("setKeyframes", 1, an_fx_set_kf),
    JS_CFUNC_DEF("getTiming", 0, an_fx_get_timing),
    JS_CFUNC_DEF("updateTiming", 1, an_fx_update_timing),
    JS_CFUNC_DEF("getComputedTiming", 0,
                 an_fx_get_computed),
};
static JSValue an_fx_ctor(JSContext *ctx, JSValueConst nt,
                          int argc, JSValueConst *argv)
{
    int fx;
    (void)nt;
    fx = an_fx_alloc();
    if (fx < 0)
        return JS_ThrowRangeError(ctx,
                                  "too many effects");
    if (argc >= 1 && !JS_IsNull(argv[0])) {
        extern int js_el_node_anim(JSValueConst v);
        g_fx[fx].node = js_el_node_anim(argv[0]);
    }
    if (argc >= 2)
        an_parse_keyframes(ctx, argv[1], &g_fx[fx]);
    if (argc >= 3)
        an_parse_options(ctx, argv[2], &g_fx[fx], 0);
    return an_wrap_fx(ctx, fx);
}

/* Animation methods */
static void an_do_play(struct an_anim *a)
{
    double ct = an_current_time(a);
    double end = a->fx >= 0 ? an_end_time(&g_fx[a->fx].timing)
                            : -1;
    if (a->rate == 0)
        a->rate = 1;
    if (ct == AN_NO_TIME) {
        ct = a->rate < 0 && end >= 0 ? end : 0;
    } else if (a->rate > 0 && end >= 0 && ct >= end) {
        ct = 0;
        a->finished_fired = 0;
        a->started_fired = 0;
        a->last_iter = -1;
        an_new_finished_promise(a);
    } else if (a->rate < 0 && ct <= 0) {
        ct = end >= 0 ? end : 0;
        a->finished_fired = 0;
        an_new_finished_promise(a);
    }
    a->start_time = an_timeline_now() - ct / a->rate;
    a->has_start = 1;
    a->has_hold = 0;
}
static JSValue an_a_play(JSContext *ctx, JSValueConst t,
                         int argc, JSValueConst *argv)
{
    int i = an_self_anim(t);
    (void)argc; (void)argv;
    if (i >= 0)
        an_do_play(&g_an[i]);
    return JS_UNDEFINED;
}
static JSValue an_a_pause(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    int i = an_self_anim(t);
    (void)argc; (void)argv;
    if (i >= 0) {
        double ct = an_current_time(&g_an[i]);
        if (ct == AN_NO_TIME)
            ct = 0;
        g_an[i].hold_time = ct;
        g_an[i].has_hold = 1;
        g_an[i].has_start = 0;
    }
    return JS_UNDEFINED;
}
static JSValue an_a_reverse(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    int i = an_self_anim(t);
    (void)argc; (void)argv;
    if (i >= 0) {
        double ct = an_current_time(&g_an[i]);
        double end = g_an[i].fx >= 0
                         ? an_end_time(&g_fx[g_an[i].fx]
                                            .timing)
                         : -1;
        g_an[i].rate = -g_an[i].rate;
        if (g_an[i].rate == 0)
            g_an[i].rate = -1;
        if (ct == AN_NO_TIME)
            ct = g_an[i].rate < 0 && end >= 0 ? end : 0;
        g_an[i].finished_fired = 0;
        an_new_finished_promise(&g_an[i]);
        g_an[i].start_time =
            an_timeline_now() - ct / g_an[i].rate;
        g_an[i].has_start = 1;
        g_an[i].has_hold = 0;
    }
    return JS_UNDEFINED;
}
static JSValue an_a_finish(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv)
{
    int i = an_self_anim(t);
    (void)argc; (void)argv;
    if (i >= 0) {
        struct an_anim *a = &g_an[i];
        double end = a->fx >= 0
                         ? an_end_time(&g_fx[a->fx].timing)
                         : -1;
        if (a->rate < 0) {
            a->hold_time = 0;
        } else {
            if (end < 0)
                return JS_ThrowTypeError(
                    ctx, "cannot finish infinite animation");
            a->hold_time = end;
        }
        a->has_hold = 1;
        a->has_start = 0;
        if (!a->finished_fired) {
            a->finished_fired = 1;
            if (a->fx >= 0 && a->kind == 1)
                an_queue_event(
                    g_fx[a->fx].node, "animationend",
                    a->css_name,
                    (end >= 0
                         ? end - g_fx[a->fx].timing.delay
                         : 0) / 1000.0, "");
            else if (a->fx >= 0 && a->kind == 2)
                an_queue_event(
                    g_fx[a->fx].node, "transitionend", "",
                    g_fx[a->fx].timing.duration / 1000.0,
                    a->trans_prop);
            an_fire_finish(a, 0);
        }
    }
    return JS_UNDEFINED;
}
static JSValue an_a_cancel(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv)
{
    int i = an_self_anim(t);
    (void)argc; (void)argv;
    if (i >= 0) {
        struct an_anim *a = &g_an[i];
        int was = an_play_state(a);
        a->has_hold = 0;
        a->has_start = 0;
        a->finished_fired = 0;
        a->started_fired = 0;
        a->last_iter = -1;
        if (was != 0) {
            an_fire_finish(a, 1);
            an_new_finished_promise(a);
        }
    }
    return JS_UNDEFINED;
}
static JSValue an_a_persist(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    int i = an_self_anim(t);
    (void)argc; (void)argv;
    if (i >= 0)
        g_an[i].persist = 1;
    return JS_UNDEFINED;
}
static JSValue an_a_update_rate(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    int i = an_self_anim(t);
    if (i >= 0 && argc >= 1) {
        struct an_anim *a = &g_an[i];
        double ct = an_current_time(a);
        a->rate = an_js_num(ctx, argv[0], 1);
        if (a->has_start && ct != AN_NO_TIME &&
            a->rate != 0)
            a->start_time =
                an_timeline_now() - ct / a->rate;
    }
    return JS_UNDEFINED;
}
static JSValue an_a_add_listener(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    int i = an_self_anim(t);
    char buf[32];
    if (i >= 0 && argc >= 2 &&
        an_js_str(ctx, argv[0], buf, sizeof buf) &&
        JS_IsFunction(ctx, argv[1]) &&
        g_an[i].nlisteners < 4) {
        int ty = !strcmp(buf, "finish") ? 0 :
                 !strcmp(buf, "cancel") ? 1 : -1;
        if (ty >= 0) {
            g_an[i].listeners[g_an[i].nlisteners] =
                JS_DupValue(ctx, argv[1]);
            g_an[i].listener_type[g_an[i].nlisteners] = ty;
            g_an[i].nlisteners++;
        }
    }
    return JS_UNDEFINED;
}
static JSValue an_a_remove_listener(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    (void)ctx; (void)t; (void)argc; (void)argv;
    return JS_UNDEFINED; /* stated no-op, waudio parity */
}
static JSValue an_a_commit(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv)
{
    int i = an_self_anim(t);
    struct anim_vals under, acc;
    int node, prop;
    char style[1024], add[1024];
    (void)argc; (void)argv;
    if (i < 0 || g_an[i].fx < 0)
        return JS_UNDEFINED;
    node = g_fx[g_an[i].fx].node;
    if (node <= 0 || node >= AN_MAX_NODE)
        return JS_UNDEFINED;
    if (g_an_prev_seen[node])
        under = g_an_prev[node];
    else
        memset(&under, 0, sizeof under);
    acc = under;
    acc.has = 0;
    if (!an_anim_apply(&g_an[i], &under, &acc))
        return JS_UNDEFINED;
    if (dom_get_attr(node, "style", style, sizeof style) < 0)
        style[0] = 0;
    add[0] = 0;
    for (prop = 0; prop < ANP_N; prop++) {
        struct an_val v;
        char decl[128];
        if (!(acc.has & an_prop_bit[prop]))
            continue;
        an_under_val(prop, &acc, &v);
        switch (prop) {
        case ANP_OPACITY:
            snprintf(decl, sizeof decl, "opacity:%g;",
                     v.v[0]);
            break;
        case ANP_COLOR: case ANP_BG: case ANP_BCOLOR:
            snprintf(decl, sizeof decl, "%s:rgb(%d,%d,%d);",
                     an_prop_names[prop],
                     an_clamp255(v.v[0]),
                     an_clamp255(v.v[1]),
                     an_clamp255(v.v[2]));
            break;
        case ANP_TRANSFORM:
            snprintf(decl, sizeof decl,
                     "transform:translate(%gpx,%gpx) "
                     "scale(%g,%g) rotate(%gdeg);",
                     v.v[0], v.v[1], v.v[4], v.v[5],
                     v.v[6]);
            break;
        case ANP_VIS:
            snprintf(decl, sizeof decl, "visibility:%s;",
                     v.v[0] ? "hidden" : "visible");
            break;
        case ANP_ZINDEX:
            if (!v.v[1])
                continue;
            snprintf(decl, sizeof decl, "z-index:%d;",
                     (int)v.v[0]);
            break;
        case ANP_CUSTOM: { /* HOUDINI-S1 */
            int ci;
            decl[0] = 0;
            for (ci = 0; ci < acc.ncust; ci++) {
                char one[160];
                snprintf(one, sizeof one, "%s:%s;",
                         acc.cust[ci].name,
                         acc.cust[ci].val);
                {
                    size_t dl = strlen(decl);
                    size_t ol = strlen(one);
                    if (dl + ol >= sizeof decl)
                        ol = sizeof decl - dl - 1;
                    memcpy(decl + dl, one, ol);
                    decl[dl + ol] = 0;
                }
            }
            break;
        }
        default:
            if (v.kind == ANV_KIND_KW)
                continue;
            snprintf(decl, sizeof decl, "%s:%g%s;",
                     an_prop_names[prop], v.v[0],
                     v.pct ? "%" : "px");
            break;
        }
        {
            int al = (int)strlen(add), di;
            for (di = 0; decl[di] &&
                         al < (int)sizeof add - 1; di++)
                add[al++] = decl[di];
            add[al] = 0;
        }
    }
    if (add[0]) {
        char out[1600];
        snprintf(out, sizeof out, "%s%s%s", style,
                 style[0] && style[strlen(style) - 1] != ';'
                     ? ";" : "",
                 add);
        dom_set_attr(node, "style", out);
    }
    return JS_UNDEFINED;
}
static JSValue an_a_id_get(JSContext *ctx, JSValueConst t)
{
    int i = an_self_anim(t);
    return JS_NewString(ctx, i >= 0 ? g_an[i].id : "");
}
static JSValue an_a_id_set(JSContext *ctx, JSValueConst t,
                           JSValueConst v)
{
    int i = an_self_anim(t);
    if (i >= 0)
        an_js_str(ctx, v, g_an[i].id, sizeof g_an[i].id);
    return JS_UNDEFINED;
}
static JSValue an_a_effect_get(JSContext *ctx,
                               JSValueConst t)
{
    int i = an_self_anim(t);
    if (i < 0 || g_an[i].fx < 0)
        return JS_NULL;
    return an_wrap_fx(ctx, g_an[i].fx);
}
static JSValue an_a_effect_set(JSContext *ctx,
                               JSValueConst t,
                               JSValueConst v)
{
    int i = an_self_anim(t);
    if (i >= 0)
        g_an[i].fx = JS_IsNull(v) ? -1 : an_self_fx(v);
    return JS_UNDEFINED;
}
static JSValue an_a_timeline_get(JSContext *ctx,
                                 JSValueConst t)
{
    (void)t;
    return JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx),
                             "__animTimeline");
}
static JSValue an_a_start_get(JSContext *ctx, JSValueConst t)
{
    int i = an_self_anim(t);
    if (i < 0 || !g_an[i].has_start)
        return JS_NULL;
    return JS_NewFloat64(ctx, g_an[i].start_time);
}
static JSValue an_a_start_set(JSContext *ctx, JSValueConst t,
                              JSValueConst v)
{
    int i = an_self_anim(t);
    if (i >= 0) {
        if (JS_IsNull(v)) {
            double ct = an_current_time(&g_an[i]);
            g_an[i].hold_time = ct == AN_NO_TIME ? 0 : ct;
            g_an[i].has_hold = 1;
            g_an[i].has_start = 0;
        } else {
            g_an[i].start_time = an_js_num(ctx, v, 0);
            g_an[i].has_start = 1;
            g_an[i].has_hold = 0;
            g_an[i].finished_fired = 0;
        }
    }
    return JS_UNDEFINED;
}
static JSValue an_a_ct_get(JSContext *ctx, JSValueConst t)
{
    int i = an_self_anim(t);
    double ct;
    if (i < 0)
        return JS_NULL;
    ct = an_current_time(&g_an[i]);
    if (ct == AN_NO_TIME)
        return JS_NULL;
    return JS_NewFloat64(ctx, ct);
}
static JSValue an_a_ct_set(JSContext *ctx, JSValueConst t,
                           JSValueConst v)
{
    int i = an_self_anim(t);
    if (i >= 0) {
        struct an_anim *a = &g_an[i];
        if (JS_IsNull(v)) {
            a->has_hold = 0;
            a->has_start = 0;
        } else {
            double ct = an_js_num(ctx, v, 0);
            a->finished_fired = 0;
            if (a->has_start && a->rate != 0) {
                a->start_time =
                    an_timeline_now() - ct / a->rate;
            } else {
                a->hold_time = ct;
                a->has_hold = 1;
                a->has_start = 0;
            }
        }
    }
    return JS_UNDEFINED;
}
static JSValue an_a_rate_get(JSContext *ctx, JSValueConst t)
{
    int i = an_self_anim(t);
    return JS_NewFloat64(ctx, i >= 0 ? g_an[i].rate : 1);
}
static JSValue an_a_rate_set(JSContext *ctx, JSValueConst t,
                             JSValueConst v)
{
    JSValue args[1];
    args[0] = v;
    return an_a_update_rate(ctx, t, 1, args);
}
static JSValue an_a_state_get(JSContext *ctx, JSValueConst t)
{
    int i = an_self_anim(t);
    static const char *names[] = {"idle", "running",
                                  "paused", "finished"};
    return JS_NewString(ctx,
                        i >= 0 ? names[an_play_state(&g_an[i])]
                               : "idle");
}
static JSValue an_a_pending_get(JSContext *ctx,
                                JSValueConst t)
{
    (void)t;
    return JS_NewBool(ctx, 0);
}
static JSValue an_a_replace_get(JSContext *ctx,
                                JSValueConst t)
{
    int i = an_self_anim(t);
    if (i < 0)
        return JS_NewString(ctx, "removed");
    if (g_an[i].persist)
        return JS_NewString(ctx, "persisted");
    if (an_play_state(&g_an[i]) == 3 &&
        g_an[i].fx >= 0 &&
        g_fx[g_an[i].fx].timing.fill != AN_FILL_FORWARDS &&
        g_fx[g_an[i].fx].timing.fill != AN_FILL_BOTH)
        return JS_NewString(ctx, "removed");
    return JS_NewString(ctx, "active");
}
static JSValue an_a_finished_get(JSContext *ctx,
                                 JSValueConst t)
{
    int i = an_self_anim(t);
    if (i < 0)
        return JS_UNDEFINED;
    if (JS_IsUndefined(g_an[i].fin_promise))
        an_new_finished_promise(&g_an[i]);
    return JS_DupValue(ctx, g_an[i].fin_promise);
}
static JSValue an_a_ready_get(JSContext *ctx, JSValueConst t)
{
    JSValue resolving[2];
    JSValue p = JS_NewPromiseCapability(ctx, resolving);
    JSValue self = JS_DupValue(ctx, t);
    JSValue r = JS_Call(ctx, resolving[0], JS_UNDEFINED, 1,
                        &self);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, self);
    JS_FreeValue(ctx, resolving[0]);
    JS_FreeValue(ctx, resolving[1]);
    return p;
}
static JSValue an_a_onfinish_get(JSContext *ctx,
                                 JSValueConst t)
{
    int i = an_self_anim(t);
    if (i < 0 || JS_IsUndefined(g_an[i].onfinish))
        return JS_NULL;
    return JS_DupValue(ctx, g_an[i].onfinish);
}
static JSValue an_a_onfinish_set(JSContext *ctx,
                                 JSValueConst t,
                                 JSValueConst v)
{
    int i = an_self_anim(t);
    if (i >= 0) {
        if (!JS_IsUndefined(g_an[i].onfinish))
            JS_FreeValue(ctx, g_an[i].onfinish);
        g_an[i].onfinish = JS_IsFunction(ctx, v)
                               ? JS_DupValue(ctx, v)
                               : JS_UNDEFINED;
    }
    return JS_UNDEFINED;
}
static JSValue an_a_oncancel_get(JSContext *ctx,
                                 JSValueConst t)
{
    int i = an_self_anim(t);
    if (i < 0 || JS_IsUndefined(g_an[i].oncancel))
        return JS_NULL;
    return JS_DupValue(ctx, g_an[i].oncancel);
}
static JSValue an_a_oncancel_set(JSContext *ctx,
                                 JSValueConst t,
                                 JSValueConst v)
{
    int i = an_self_anim(t);
    if (i >= 0) {
        if (!JS_IsUndefined(g_an[i].oncancel))
            JS_FreeValue(ctx, g_an[i].oncancel);
        g_an[i].oncancel = JS_IsFunction(ctx, v)
                               ? JS_DupValue(ctx, v)
                               : JS_UNDEFINED;
    }
    return JS_UNDEFINED;
}
static JSValue an_a_anim_name_get(JSContext *ctx,
                                  JSValueConst t)
{
    int i = an_self_anim(t);
    return JS_NewString(ctx,
                        i >= 0 ? g_an[i].css_name : "");
}
static JSValue an_a_trans_prop_get(JSContext *ctx,
                                   JSValueConst t)
{
    int i = an_self_anim(t);
    return JS_NewString(ctx,
                        i >= 0 ? g_an[i].trans_prop : "");
}
static const JSCFunctionListEntry an_anim_proto[] = {
    JS_CGETSET_DEF("id", an_a_id_get, an_a_id_set),
    JS_CGETSET_DEF("effect", an_a_effect_get,
                   an_a_effect_set),
    JS_CGETSET_DEF("timeline", an_a_timeline_get, 0),
    JS_CGETSET_DEF("startTime", an_a_start_get,
                   an_a_start_set),
    JS_CGETSET_DEF("currentTime", an_a_ct_get, an_a_ct_set),
    JS_CGETSET_DEF("playbackRate", an_a_rate_get,
                   an_a_rate_set),
    JS_CGETSET_DEF("playState", an_a_state_get, 0),
    JS_CGETSET_DEF("pending", an_a_pending_get, 0),
    JS_CGETSET_DEF("replaceState", an_a_replace_get, 0),
    JS_CGETSET_DEF("finished", an_a_finished_get, 0),
    JS_CGETSET_DEF("ready", an_a_ready_get, 0),
    JS_CGETSET_DEF("onfinish", an_a_onfinish_get,
                   an_a_onfinish_set),
    JS_CGETSET_DEF("oncancel", an_a_oncancel_get,
                   an_a_oncancel_set),
    JS_CGETSET_DEF("animationName", an_a_anim_name_get, 0),
    JS_CGETSET_DEF("transitionProperty",
                   an_a_trans_prop_get, 0),
    JS_CFUNC_DEF("play", 0, an_a_play),
    JS_CFUNC_DEF("pause", 0, an_a_pause),
    JS_CFUNC_DEF("reverse", 0, an_a_reverse),
    JS_CFUNC_DEF("finish", 0, an_a_finish),
    JS_CFUNC_DEF("cancel", 0, an_a_cancel),
    JS_CFUNC_DEF("persist", 0, an_a_persist),
    JS_CFUNC_DEF("commitStyles", 0, an_a_commit),
    JS_CFUNC_DEF("updatePlaybackRate", 1, an_a_update_rate),
    JS_CFUNC_DEF("addEventListener", 2, an_a_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 an_a_remove_listener),
};
static JSValue an_anim_ctor(JSContext *ctx, JSValueConst nt,
                            int argc, JSValueConst *argv)
{
    int an;
    (void)nt;
    an = an_anim_alloc();
    if (an < 0)
        return JS_ThrowRangeError(ctx,
                                  "too many animations");
    if (argc >= 1 && !JS_IsNull(argv[0]))
        g_an[an].fx = an_self_fx(argv[0]);
    an_new_finished_promise(&g_an[an]);
    return an_wrap_anim(ctx, an);
}

/* element.animate / getAnimations, document.getAnimations
   (called from jsrun.c bindings) */
JSValue anim_el_animate(JSContext *ctx, int node, int argc,
                        JSValueConst *argv)
{
    int fx, an;
    fx = an_fx_alloc();
    if (fx < 0)
        return JS_ThrowRangeError(ctx, "too many effects");
    g_fx[fx].node = node;
    if (argc >= 1)
        an_parse_keyframes(ctx, argv[0], &g_fx[fx]);
    an = an_anim_alloc();
    if (an < 0) {
        an_fx_free(fx);
        return JS_ThrowRangeError(ctx,
                                  "too many animations");
    }
    g_an[an].kind = 0;
    g_an[an].fx = fx;
    if (argc >= 2)
        an_parse_options(ctx, argv[1], &g_fx[fx], &g_an[an]);
    an_new_finished_promise(&g_an[an]);
    an_do_play(&g_an[an]);
    {
        char m[96];
        snprintf(m, sizeof m, "anim waapi start node=%d",
                 node);
        js_host_marker(m);
    }
    return an_wrap_anim(ctx, an);
}
static int an_in_subtree(int root, int node)
{
    int n = node, guard = 0;
    while (n > 0 && guard++ < 64) {
        if (n == root)
            return 1;
        n = dom_parent(n);
    }
    return 0;
}
JSValue anim_get_animations(JSContext *ctx, int node,
                            int subtree)
{
    JSValue arr = JS_NewArray(ctx);
    int i, n = 0;
    /* order: transitions, CSS, WAAPI by seq */
    int order[AN_MAX_ANIM], cnt = 0, j;
    for (i = 0; i < AN_MAX_ANIM; i++) {
        struct an_anim *a = &g_an[i];
        int tgt;
        if (!a->used || a->fx < 0 || !g_fx[a->fx].used)
            continue;
        tgt = g_fx[a->fx].node;
        if (node > 0) {
            if (subtree ? !an_in_subtree(node, tgt)
                        : tgt != node)
                continue;
        }
        if (an_play_state(a) == 0)
            continue;
        if (an_play_state(a) == 3 && !a->persist &&
            g_fx[a->fx].timing.fill != AN_FILL_FORWARDS &&
            g_fx[a->fx].timing.fill != AN_FILL_BOTH)
            continue;
        order[cnt++] = i;
    }
    for (i = 1; i < cnt; i++) {
        int tmp = order[i];
        j = i - 1;
        while (j >= 0) {
            int ka = g_an[order[j]].kind == 2 ? 0 :
                     g_an[order[j]].kind == 1 ? 1 : 2;
            int kb = g_an[tmp].kind == 2 ? 0 :
                     g_an[tmp].kind == 1 ? 1 : 2;
            if (ka < kb ||
                (ka == kb &&
                 g_an[order[j]].seq < g_an[tmp].seq))
                break;
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = tmp;
    }
    for (i = 0; i < cnt; i++)
        JS_SetPropertyUint32(ctx, arr, n++,
                             an_wrap_anim(ctx, order[i]));
    return arr;
}
static JSValue an_timeline_ct_get(JSContext *ctx,
                                  JSValueConst t)
{
    (void)t;
    return JS_NewFloat64(ctx, an_timeline_now());
}
static const JSCFunctionListEntry an_timeline_proto[] = {
    JS_CGETSET_DEF("currentTime", an_timeline_ct_get, 0),
};
void anim_install(JSContext *ctx, JSValue glob)
{
    JSClassDef def;
    JSValue proto, ctor, tl;
    g_an_ctx = ctx;
    /* CSS animations may already be declared (the
       post-load declare relayout runs before scripts /
       js_begin_page): keep those records, adopt their
       start as the timeline origin, and give them
       finished promises now that a context exists. */
    {
        int i, any = 0;
        for (i = 0; i < AN_MAX_ANIM; i++)
            if (g_an[i].used)
                any = 1;
        if (any) {
            g_anim_t0 = g_an_pending_t0
                            ? g_an_pending_t0
                            : js_host_millis();
            for (i = 0; i < AN_MAX_ANIM; i++)
                if (g_an[i].used &&
                    JS_IsUndefined(g_an[i].fin_promise))
                    an_new_finished_promise(&g_an[i]);
        } else {
            g_anim_t0 = js_host_millis();
            memset(g_an, 0, sizeof g_an);
            memset(g_fx, 0, sizeof g_fx);
            memset(g_an_prev_seen, 0,
                   sizeof g_an_prev_seen);
            g_an_seq = 0;
        }
        g_an_pending_t0 = 0;
    }
    g_an_last_relayout = 0;
    JS_NewClassID(&g_fx_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "KeyframeEffect";
    JS_NewClass(JS_GetRuntime(ctx), g_fx_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, proto, an_fx_proto,
                               sizeof an_fx_proto /
                                   sizeof an_fx_proto[0]);
    JS_SetClassProto(ctx, g_fx_class_id, proto);
    ctor = JS_NewCFunction2(ctx, an_fx_ctor,
                            "KeyframeEffect", 3,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, proto));
    JS_SetPropertyStr(ctx, glob, "KeyframeEffect", ctor);
    JS_NewClassID(&g_anim_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "Animation";
    JS_NewClass(JS_GetRuntime(ctx), g_anim_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, proto, an_anim_proto,
                               sizeof an_anim_proto /
                                   sizeof an_anim_proto[0]);
    JS_SetClassProto(ctx, g_anim_class_id, proto);
    ctor = JS_NewCFunction2(ctx, an_anim_ctor, "Animation",
                            2, JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, proto));
    JS_SetPropertyStr(ctx, glob, "Animation", ctor);
    /* document timeline object (also stashed on the
       global for Animation.timeline) */
    tl = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, tl, an_timeline_proto,
                               sizeof an_timeline_proto /
                                   sizeof
                                       an_timeline_proto[0]);
    JS_SetPropertyStr(ctx, glob, "__animTimeline",
                      JS_DupValue(ctx, tl));
    {
        JSValue doc = JS_GetPropertyStr(ctx, glob,
                                        "document");
        if (JS_IsObject(doc))
            JS_SetPropertyStr(ctx, doc, "timeline", tl);
        else
            JS_FreeValue(ctx, tl);
        JS_FreeValue(ctx, doc);
    }
    js_host_marker("anim install");
}
