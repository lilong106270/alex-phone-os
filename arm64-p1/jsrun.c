/* jsrun.c — JS-S1: QuickJS engine glue for the phone
 * browser. Compiled WITHOUT -mgeneral-regs-only (the JS
 * flag group in build.sh); everything it exposes to ui.c
 * is plain integer/pointer C, so the -mgeneral-regs-only
 * side never touches an FP value.
 *
 * Model (JS-S0 feasibility, JS-FEASIBILITY.md):
 *  - one runtime + context per loaded page, created by
 *    js_begin_page and destroyed by js_end_page (a fresh
 *    page never sees the previous page's globals);
 *  - runtime limits fixed: 16 MiB memory, 512 KiB JS
 *    stack budget, on a dedicated 1 MiB physical stack
 *    (js_tramp.S) that every engine entry runs on;
 *  - every eval / timer callback runs under a wall-clock
 *    deadline enforced by the interrupt handler, so a
 *    runaway script is interrupted instead of wedging
 *    the phone (the desktop line's #17 lesson);
 *  - JS only ever runs in the UI main-loop context
 *    (page load and js_tick), never in IRQ context, so
 *    FP state cannot be corrupted by interrupt handlers
 *    (which are all general-regs code);
 *  - the global surface is deliberately tiny: console,
 *    setTimeout/setInterval/clearTimeout/clearInterval,
 *    location.href (read/write; write = navigate),
 *    document.title (read), window = the global object.
 *    JS-S2 adds the minimal DOM below (the retained tree
 *    itself lives in ui.c); JS-S3 adds the fetch /
 *    XMLHttpRequest subsets further down (requests are
 *    executed by ui.c's script network engine, never by
 *    the engine side itself).
 *
 * Host services live in ui.c: serial markers + the
 * in-page console area (js_host_console), the monotonic
 * and wall clocks. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "quickjs.h"

typedef uint64_t u64;

extern void js_host_marker(const char *text);
extern void js_host_console(int kind, const char *text);
extern u64 js_host_millis(void);
extern void js_invoke(void *fn, void *arg, void *stack_top);

/* per-burst wall-clock budgets (monotonic ms) */
#define JS_EVAL_BUDGET_MS 10000
#define JS_TIMER_BUDGET_MS 3000
#define JS_MAX_TIMERS 32
#define JS_URL_MAX 512

static JSRuntime *g_rt;
static JSContext *g_ctx;
static char g_js_url[JS_URL_MAX];
static char g_js_title[256];
static char g_js_nav[JS_URL_MAX];
static int g_js_nav_set;
static u64 g_js_deadline; /* monotonic ms, 0 = disarmed */
static int g_js_interrupted; /* the current burst was cut */

static unsigned char g_js_stack[1 << 20]
    __attribute__((aligned(16)));

static void js_scopy(char *dst, const char *src, int cap)
{
    int i = 0;
    if (cap <= 0)
        return;
    while (src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static int js_interrupt(JSRuntime *rt, void *opaque)
{
    (void)rt;
    (void)opaque;
    if (g_js_deadline && js_host_millis() > g_js_deadline) {
        g_js_interrupted = 1;
        return 1;
    }
    return 0;
}

/* ---------- exception reporting ---------- */
static void js_report_exception(JSContext *ctx)
{
    JSValue ex = JS_GetException(ctx);
    const char *msg = JS_ToCString(ctx, ex);
    char line[512];
    int is_interrupt = 0;
    if (msg) {
        const char *p = msg;
        while (*p) {
            if (p[0] == 'i' && p[1] == 'n' && p[2] == 't' &&
                p[3] == 'e' && p[4] == 'r' && p[5] == 'r' &&
                p[6] == 'u' && p[7] == 'p' && p[8] == 't') {
                is_interrupt = 1;
                break;
            }
            p++;
        }
    }
    if (is_interrupt || g_js_interrupted)
        js_host_marker("interrupt");
    snprintf(line, sizeof(line), "%s", msg ? msg : "unknown error");
    js_host_console(2, line);
    JS_FreeCString(ctx, msg);
    JS_FreeValue(ctx, ex);
}

/* drain the promise job queue; bounded so a self-feeding
 * microtask chain cannot starve the UI either */
static void js_drain_jobs(void)
{
    int i;
    for (i = 0; i < 256; i++) {
        JSContext *c = 0;
        int r = JS_ExecutePendingJob(g_rt, &c);
        if (r == 0)
            break;
        if (r < 0) {
            if (c)
                js_report_exception(c);
            break;
        }
    }
}

/* ---------- console ---------- */
static JSValue js_console_fn(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv, int magic)
{
    char buf[512];
    int n = 0, i;
    (void)this_val;
    for (i = 0; i < argc; i++) {
        const char *s = JS_ToCString(ctx, argv[i]);
        const char *p;
        if (!s)
            s = "?";
        if (i && n < (int)sizeof(buf) - 1)
            buf[n++] = ' ';
        for (p = s; *p && n < (int)sizeof(buf) - 1; p++) {
            char c = *p;
            if (c == '\n' || c == '\r')
                c = ' '; /* one console entry = one page line */
            buf[n++] = c;
        }
        JS_FreeCString(ctx, s);
    }
    buf[n] = 0;
    js_host_console(magic, buf);
    return JS_UNDEFINED;
}

/* ---------- timers ---------- */
struct js_timer {
    int id;
    int active;
    int interval; /* ms, 0 = one-shot */
    u64 due;      /* monotonic ms */
    JSValue fn;
};
static struct js_timer g_timers[JS_MAX_TIMERS];
static int g_timer_seq = 1;

static JSValue js_timer_fn(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv, int magic)
{
    double msd = 0;
    int i, id;
    (void)this_val;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_NewInt32(ctx, 0);
    if (argc >= 2)
        JS_ToFloat64(ctx, &msd, argv[1]);
    if (!(msd >= 0))
        msd = 0;
    if (msd > 3600000)
        msd = 3600000;
    for (i = 0; i < JS_MAX_TIMERS; i++)
        if (!g_timers[i].active)
            break;
    if (i >= JS_MAX_TIMERS)
        return JS_NewInt32(ctx, 0);
    id = g_timer_seq++;
    g_timers[i].id = id;
    g_timers[i].active = 1;
    g_timers[i].interval = magic ? (msd < 1 ? 1 : (int)msd) : 0;
    g_timers[i].due = js_host_millis() + (u64)msd;
    g_timers[i].fn = JS_DupValue(ctx, argv[0]);
    return JS_NewInt32(ctx, id);
}

static JSValue js_clear_fn(JSContext *ctx, JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    int32_t id = 0, i;
    (void)this_val;
    if (argc >= 1)
        JS_ToInt32(ctx, &id, argv[0]);
    for (i = 0; i < JS_MAX_TIMERS; i++) {
        if (g_timers[i].active && g_timers[i].id == id) {
            JS_FreeValue(ctx, g_timers[i].fn);
            g_timers[i].active = 0;
        }
    }
    return JS_UNDEFINED;
}


/* ---------- JS-S2: minimal DOM ----------
 * The tree itself lives in ui.c (dom_* host API); this
 * section is only the binding: node indices wrapped as
 * PhoneElement objects (cached per page, so the same node
 * is the same JS object), a PhoneStyle view over the
 * element's style attribute (the CSS-S1 layer reads it
 * back at relayout), and the click listener pool.
 * Mutations are applied to the tree immediately; ui.c
 * re-lays the page out when the burst ends
 * (js_host_after_burst, called at the end of every eval /
 * timer callback / click dispatch below).
 *
 * Subset, stated: getElementById, querySelector(All)
 * (#id/.class/tag/tag.class only - DOM-S3 added the
 * compound), textContent, innerHTML,
 * get/set/removeAttribute, id/className/title, value +
 * checked against the FORMS-S1 field model, style
 * display/color/backgroundColor, addEventListener
 * ('click', bubbling), createElement, appendChild,
 * parentElement, children (a snapshot array), document
 * .body/.documentElement. FORMS-S2 adds: addEventListener
 * ('change', bubbling, fired by ui.c for user-driven
 * control changes only - programmatic sets stay silent,
 * as in a browser) and selectedIndex on selects (the
 * field model, or the option children's selected
 * attributes for script-built selects). DOM-S3 adds: classList
 * (add/remove/contains/toggle over the class attribute),
 * removeChild (detach, re-appendable), and
 * insertAdjacentHTML (all four positions). JS-S4 adds:
 * the navigator object (userAgent self-reporting this
 * browser, language(s) zh-CN, platform, onLine from the
 * network state, hardwareConcurrency from the DTB),
 * window.innerWidth/innerHeight (the real layout
 * viewport), devicePixelRatio (1, stated), dataset
 * (data-* attributes, live both ways), append/prepend
 * (mixed node/string arguments), reflected lang/dir
 * properties (writes land in the attribute, so
 * getAttribute reads them back), and getComputedStyle
 * (color / background-color / font-size only - every
 * other property reports ""). Everything else is
 * absent, not faked: no combinator selectors, no
 * screen object, no accessor properties on dataset. */
extern int dom_node_count(void);
extern int dom_by_id(const char *id);
extern int dom_query_all(const char *sel, int scope,
                         int *out, int cap);
extern int dom_parent(int n);
extern int dom_elem_child0(int n);
extern int dom_elem_next(int n);
extern void dom_tag_name(int n, char *buf, int cap);
extern int dom_get_attr(int n, const char *name, char *buf,
                        int cap);
extern void dom_set_attr(int n, const char *name,
                         const char *val);
extern void dom_del_attr(int n, const char *name);
extern int dom_has_attr(int n, const char *name);
extern int dom_text_get(int n, char *buf, int cap);
extern void dom_text_set(int n, const char *text);
extern int dom_html_get(int n, char *buf, int cap);
extern void dom_html_set(int n, const char *html);
extern int dom_create_elem(const char *tag);
extern int dom_append_child(int parent, int child);
extern int dom_remove_child(int parent, int child);
extern int dom_insert_adjacent(int n, const char *pos,
                               const char *html);
extern int dom_node_field(int n);
extern int dom_field_value(int fi, char *buf, int cap);
extern void dom_field_set_value(int fi, const char *val);
extern int dom_field_checked(int fi);
extern void dom_field_set_checked(int fi, int on);
extern int dom_field_selidx(int fi);
extern void dom_field_set_selidx(int fi, int idx);
extern int dom_node_selidx(int n);
extern void dom_node_set_selidx(int n, int idx);
extern int dom_node_select_value(int n, char *buf,
                                 int cap);
extern void dom_node_select_set_value(int n,
                                      const char *val);
extern void dom_set_clickflag(int n, int on);
extern void js_host_after_burst(void);
/* JS-S4 */
extern int dom_create_text(const char *text);
extern int dom_attach_at(int parent, int child, int ref);
extern int dom_child0(int n);
extern int dom_attr_names(int n, char names[][16], int cap);
extern int dom_computed(int n, const char *prop, char *buf,
                        int cap);
extern int js_host_online(void);
extern int js_host_view_w(void);
extern int js_host_view_h(void);
extern int js_host_cores(void);

#define JS_DOM_MAXNODES 2048 /* mirrors DOM_MAXNODES (ui.c) */
#define JS_MAX_LISTENERS 256

static JSClassID g_el_class_id, g_st_class_id,
    g_cl_class_id, g_ds_class_id, g_cs_class_id;
static JSValue g_el_cache[JS_DOM_MAXNODES];
static unsigned char g_el_filled[JS_DOM_MAXNODES];
static JSValue g_st_cache[JS_DOM_MAXNODES];
static unsigned char g_st_filled[JS_DOM_MAXNODES];
static JSValue g_cl_cache[JS_DOM_MAXNODES];
static unsigned char g_cl_filled[JS_DOM_MAXNODES];
static JSValue g_ds_cache[JS_DOM_MAXNODES];
static unsigned char g_ds_filled[JS_DOM_MAXNODES];
static JSValue g_cs_cache[JS_DOM_MAXNODES];
static unsigned char g_cs_filled[JS_DOM_MAXNODES];

struct js_listener {
    int node;
    int type; /* 0 = click, 1 = change (FORMS-S2) */
    JSValue fn;
};
static struct js_listener g_listeners[JS_MAX_LISTENERS];
static int g_nlisteners;

static int js_el_node(JSContext *ctx, JSValueConst this_val)
{
    void *op;
    (void)ctx;
    op = JS_GetOpaque(this_val, g_el_class_id);
    if (!op)
        return -1;
    return (int)(uintptr_t)op - 1;
}
static int js_cl_node(JSContext *ctx, JSValueConst this_val)
{
    void *op;
    (void)ctx;
    op = JS_GetOpaque(this_val, g_cl_class_id);
    if (!op)
        return -1;
    return (int)(uintptr_t)op - 1;
}
static int js_st_node(JSContext *ctx, JSValueConst this_val)
{
    void *op;
    (void)ctx;
    op = JS_GetOpaque(this_val, g_st_class_id);
    if (!op)
        return -1;
    return (int)(uintptr_t)op - 1;
}

static JSValue js_el_wrap(int node)
{
    JSValue o;
    if (node < 0 || node >= JS_DOM_MAXNODES ||
        node >= dom_node_count())
        return JS_NULL;
    if (g_el_filled[node])
        return JS_DupValue(g_ctx, g_el_cache[node]);
    o = JS_NewObjectClass(g_ctx, g_el_class_id);
    if (JS_IsException(o))
        return o;
    JS_SetOpaque(o, (void *)(uintptr_t)(node + 1));
    g_el_cache[node] = o;
    g_el_filled[node] = 1;
    return JS_DupValue(g_ctx, o);
}
static JSValue js_st_wrap(int node)
{
    JSValue o;
    if (node < 0 || node >= JS_DOM_MAXNODES ||
        node >= dom_node_count())
        return JS_NULL;
    if (g_st_filled[node])
        return JS_DupValue(g_ctx, g_st_cache[node]);
    o = JS_NewObjectClass(g_ctx, g_st_class_id);
    if (JS_IsException(o))
        return o;
    JS_SetOpaque(o, (void *)(uintptr_t)(node + 1));
    g_st_cache[node] = o;
    g_st_filled[node] = 1;
    return JS_DupValue(g_ctx, o);
}
static JSValue js_cl_wrap(int node)
{
    JSValue o;
    if (node < 0 || node >= JS_DOM_MAXNODES ||
        node >= dom_node_count())
        return JS_NULL;
    if (g_cl_filled[node])
        return JS_DupValue(g_ctx, g_cl_cache[node]);
    o = JS_NewObjectClass(g_ctx, g_cl_class_id);
    if (JS_IsException(o))
        return o;
    JS_SetOpaque(o, (void *)(uintptr_t)(node + 1));
    g_cl_cache[node] = o;
    g_cl_filled[node] = 1;
    return JS_DupValue(g_ctx, o);
}

static JSValue js_noop_set(JSContext *ctx,
                           JSValueConst this_val,
                           JSValueConst arg)
{
    (void)ctx;
    (void)this_val;
    return JS_DupValue(ctx, arg);
}

/* ----- element scalar properties ----- */
static JSValue js_el_tagname(JSContext *ctx,
                             JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val), i;
    char tag[24];
    if (node < 0)
        return JS_NewString(ctx, "");
    dom_tag_name(node, tag, (int)sizeof tag);
    for (i = 0; tag[i]; i++)
        if (tag[i] >= 'a' && tag[i] <= 'z')
            tag[i] = (char)(tag[i] - 'a' + 'A');
    return JS_NewString(ctx, tag);
}
static JSValue js_attr_get(JSContext *ctx,
                           JSValueConst this_val,
                           const char *name)
{
    int node = js_el_node(ctx, this_val);
    char buf[512];
    if (node < 0 ||
        dom_get_attr(node, name, buf, (int)sizeof buf) < 0)
        return JS_NewString(ctx, "");
    return JS_NewString(ctx, buf);
}
static JSValue js_attr_set(JSContext *ctx,
                           JSValueConst this_val,
                           JSValueConst arg, const char *name)
{
    int node = js_el_node(ctx, this_val);
    const char *s = JS_ToCString(ctx, arg);
    if (node >= 0 && s)
        dom_set_attr(node, name, s);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
static JSValue js_el_id_get(JSContext *ctx, JSValueConst t)
{
    return js_attr_get(ctx, t, "id");
}
static JSValue js_el_id_set(JSContext *ctx, JSValueConst t,
                              JSValueConst a)
{
    return js_attr_set(ctx, t, a, "id");
}
static JSValue js_el_class_get(JSContext *ctx,
                               JSValueConst t)
{
    return js_attr_get(ctx, t, "class");
}
static JSValue js_el_class_set(JSContext *ctx,
                               JSValueConst t, JSValueConst a)
{
    return js_attr_set(ctx, t, a, "class");
}
static JSValue js_el_title_get(JSContext *ctx,
                               JSValueConst t)
{
    return js_attr_get(ctx, t, "title");
}
static JSValue js_el_title_set(JSContext *ctx,
                               JSValueConst t, JSValueConst a)
{
    return js_attr_set(ctx, t, a, "title");
}
/* JS-S4: reflected generic attributes. DOM-S3 noted that
   an arbitrary property write (el.lang = "en", as
   example.com's /s.js does) landed in a JS own property
   and never reached the attribute, so getAttribute and
   the serializer never saw it. lang and dir are now true
   reflections, through the same dom attr store as id /
   className / title. */
static JSValue js_el_lang_get(JSContext *ctx,
                              JSValueConst t)
{
    return js_attr_get(ctx, t, "lang");
}
static JSValue js_el_lang_set(JSContext *ctx,
                              JSValueConst t, JSValueConst a)
{
    return js_attr_set(ctx, t, a, "lang");
}
static JSValue js_el_dir_get(JSContext *ctx,
                             JSValueConst t)
{
    return js_attr_get(ctx, t, "dir");
}
static JSValue js_el_dir_set(JSContext *ctx,
                             JSValueConst t, JSValueConst a)
{
    return js_attr_set(ctx, t, a, "dir");
}

/* ----- textContent / innerHTML ----- */
static JSValue js_el_text_get(JSContext *ctx,
                              JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    char *buf;
    JSValue r;
    if (node < 0)
        return JS_NewString(ctx, "");
    buf = (char *)malloc(48 * 1024);
    if (!buf)
        return JS_NewString(ctx, "");
    dom_text_get(node, buf, 48 * 1024);
    r = JS_NewString(ctx, buf);
    free(buf);
    return r;
}
static JSValue js_el_text_set(JSContext *ctx,
                              JSValueConst this_val,
                              JSValueConst arg)
{
    int node = js_el_node(ctx, this_val);
    const char *s = JS_ToCString(ctx, arg);
    if (node >= 0 && s)
        dom_text_set(node, s);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
static JSValue js_el_html_get(JSContext *ctx,
                              JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    char *buf;
    JSValue r;
    if (node < 0)
        return JS_NewString(ctx, "");
    buf = (char *)malloc(96 * 1024);
    if (!buf)
        return JS_NewString(ctx, "");
    dom_html_get(node, buf, 96 * 1024);
    r = JS_NewString(ctx, buf);
    free(buf);
    return r;
}
static JSValue js_el_html_set(JSContext *ctx,
                              JSValueConst this_val,
                              JSValueConst arg)
{
    int node = js_el_node(ctx, this_val);
    const char *s = JS_ToCString(ctx, arg);
    if (node >= 0 && s)
        dom_html_set(node, s);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}

/* ----- form values (the FORMS-S1 field model) ----- */
static int js_el_is_select(int node)
{
    char tag[24];
    if (node < 0)
        return 0;
    dom_tag_name(node, tag, (int)sizeof tag);
    return strcmp(tag, "select") == 0;
}
static JSValue js_el_value_get(JSContext *ctx,
                               JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val), fi;
    char buf[512];
    if (node < 0)
        return JS_NewString(ctx, "");
    fi = dom_node_field(node);
    if (fi >= 0) {
        dom_field_value(fi, buf, (int)sizeof buf);
        return JS_NewString(ctx, buf);
    }
    if (js_el_is_select(node) &&
        dom_node_select_value(node, buf, (int)sizeof buf) >= 0)
        /* FORMS-S2: a script-built select's value is its
           selected option's value */
        return JS_NewString(ctx, buf);
    return js_attr_get(ctx, this_val, "value");
}
static JSValue js_el_value_set(JSContext *ctx,
                               JSValueConst this_val,
                               JSValueConst arg)
{
    int node = js_el_node(ctx, this_val), fi;
    const char *s = JS_ToCString(ctx, arg);
    if (node >= 0 && s) {
        fi = dom_node_field(node);
        if (fi >= 0)
            dom_field_set_value(fi, s);
        else if (js_el_is_select(node))
            dom_node_select_set_value(node, s);
        else
            dom_set_attr(node, "value", s);
    }
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
/* FORMS-S2: selectedIndex against the field model, or
   the option children's selected attributes for a
   script-built select */
static JSValue js_el_selidx_get(JSContext *ctx,
                                JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val), fi;
    if (node < 0)
        return JS_NewInt32(ctx, -1);
    fi = dom_node_field(node);
    if (fi >= 0)
        return JS_NewInt32(ctx, dom_field_selidx(fi));
    return JS_NewInt32(ctx, dom_node_selidx(node));
}
static JSValue js_el_selidx_set(JSContext *ctx,
                                JSValueConst this_val,
                                JSValueConst arg)
{
    int node = js_el_node(ctx, this_val), fi;
    int32_t v = -1;
    if (node < 0)
        return JS_UNDEFINED;
    JS_ToInt32(ctx, &v, arg);
    fi = dom_node_field(node);
    if (fi >= 0)
        dom_field_set_selidx(fi, v);
    else
        dom_node_set_selidx(node, v);
    return JS_UNDEFINED;
}
static JSValue js_el_checked_get(JSContext *ctx,
                                 JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val), fi;
    if (node < 0)
        return JS_NewBool(ctx, 0);
    fi = dom_node_field(node);
    if (fi >= 0)
        return JS_NewBool(ctx, dom_field_checked(fi));
    return JS_NewBool(ctx, dom_has_attr(node, "checked"));
}
static JSValue js_el_checked_set(JSContext *ctx,
                                 JSValueConst this_val,
                                 JSValueConst arg)
{
    int node = js_el_node(ctx, this_val), fi, on;
    if (node < 0)
        return JS_UNDEFINED;
    on = JS_ToBool(ctx, arg);
    fi = dom_node_field(node);
    if (fi >= 0)
        dom_field_set_checked(fi, on);
    else if (on)
        dom_set_attr(node, "checked", "");
    else
        dom_del_attr(node, "checked");
    return JS_UNDEFINED;
}

/* ----- attributes ----- */
static void js_lower_name(char *dst, const char *src,
                          int cap)
{
    int i = 0;
    while (src[i] && i < cap - 1) {
        char c = src[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        dst[i] = c;
        i++;
    }
    dst[i] = 0;
}
static JSValue js_el_getattr(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    const char *nm;
    char name[24], buf[512];
    if (node < 0 || argc < 1)
        return JS_NULL;
    nm = JS_ToCString(ctx, argv[0]);
    if (!nm)
        return JS_NULL;
    js_lower_name(name, nm, (int)sizeof name);
    JS_FreeCString(ctx, nm);
    if (dom_get_attr(node, name, buf, (int)sizeof buf) < 0)
        return JS_NULL;
    return JS_NewString(ctx, buf);
}
static JSValue js_el_setattr(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    const char *nm, *v;
    char name[24];
    if (node < 0 || argc < 2)
        return JS_UNDEFINED;
    nm = JS_ToCString(ctx, argv[0]);
    v = JS_ToCString(ctx, argv[1]);
    if (nm && v) {
        js_lower_name(name, nm, (int)sizeof name);
        if (name[0])
            dom_set_attr(node, name, v);
    }
    JS_FreeCString(ctx, nm);
    JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}
static JSValue js_el_delattr(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    const char *nm;
    char name[24];
    if (node < 0 || argc < 1)
        return JS_UNDEFINED;
    nm = JS_ToCString(ctx, argv[0]);
    if (nm) {
        js_lower_name(name, nm, (int)sizeof name);
        dom_del_attr(node, name);
        JS_FreeCString(ctx, nm);
    }
    return JS_UNDEFINED;
}

/* ----- style (a view over the style attribute) ----- */

/* the shim libc has no strncmp; this is the prefix test
   the style parser needs */
static int js_starts(const char *s, const char *pfx, int n)
{
    int i;
    for (i = 0; i < n; i++)
        if (s[i] != pfx[i])
            return 0;
    return 1;
}

static void js_style_get_prop(int node, const char *prop,
                              char *buf, int cap)
{
    char st[512];
    int i = 0, pl = (int)strlen(prop);
    buf[0] = 0;
    if (dom_get_attr(node, "style", st, (int)sizeof st) < 0)
        return;
    while (st[i]) {
        while (st[i] == ' ' || st[i] == ';')
            i++;
        if (!st[i])
            break;
        if (js_starts(st + i, prop, pl) &&
            st[i + pl] == ':') {
            int j = i + pl + 1, n = 0;
            while (st[j] == ' ')
                j++;
            while (st[j] && st[j] != ';' && n < cap - 1)
                buf[n++] = st[j++];
            while (n > 0 && buf[n - 1] == ' ')
                n--;
            buf[n] = 0;
            return;
        }
        while (st[i] && st[i] != ';')
            i++;
    }
}
static void js_style_set_prop(int node, const char *prop,
                              const char *val)
{
    char st[512], out[640];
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
        if (js_starts(st + ds, prop, pl) &&
            st[ds + pl] == ':') {
            if (val && val[0] && !done) {
                o += snprintf(out + o,
                              (size_t)((int)sizeof out - o),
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
        o += snprintf(out + o, (size_t)((int)sizeof out - o),
                      "%s:%s;", prop, val);
    out[o] = 0;
    if (o == 0)
        dom_del_attr(node, "style");
    else
        dom_set_attr(node, "style", out);
}
static JSValue js_st_get(JSContext *ctx, JSValueConst t,
                         const char *prop)
{
    int node = js_st_node(ctx, t);
    char buf[128];
    if (node < 0)
        return JS_NewString(ctx, "");
    js_style_get_prop(node, prop, buf, (int)sizeof buf);
    return JS_NewString(ctx, buf);
}
static JSValue js_st_set(JSContext *ctx, JSValueConst t,
                         JSValueConst a, const char *prop)
{
    int node = js_st_node(ctx, t);
    const char *s = JS_ToCString(ctx, a);
    if (node >= 0 && s)
        js_style_set_prop(node, prop, s);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
static JSValue js_st_display_get(JSContext *ctx,
                                 JSValueConst t)
{
    return js_st_get(ctx, t, "display");
}
static JSValue js_st_display_set(JSContext *ctx,
                                 JSValueConst t, JSValueConst a)
{
    return js_st_set(ctx, t, a, "display");
}
static JSValue js_st_color_get(JSContext *ctx,
                               JSValueConst t)
{
    return js_st_get(ctx, t, "color");
}
static JSValue js_st_color_set(JSContext *ctx,
                               JSValueConst t, JSValueConst a)
{
    return js_st_set(ctx, t, a, "color");
}
static JSValue js_st_bg_get(JSContext *ctx, JSValueConst t)
{
    return js_st_get(ctx, t, "background-color");
}
static JSValue js_st_bg_set(JSContext *ctx, JSValueConst t,
                            JSValueConst a)
{
    return js_st_set(ctx, t, a, "background-color");
}
static JSValue js_el_style_get(JSContext *ctx,
                               JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    if (node < 0)
        return JS_NULL;
    return js_st_wrap(node);
}

/* ----- classList (DOM-S3: a view over the class
   attribute, like PhoneStyle over style) -----
 * Tokens are whitespace-separated. Stated subset
 * behaviour: an argument that is empty or itself
 * contains whitespace is skipped (the real DOM throws);
 * add/remove take any number of token arguments;
 * toggle's second argument forces the outcome, as in
 * the spec. Every mutation writes the class attribute
 * back (or deletes it when empty), so className, the
 * selector engine and the serializer all see it. */
static int js_cl_token_ok(const char *t)
{
    int i;
    if (!t[0])
        return 0;
    for (i = 0; t[i]; i++)
        if (t[i] == ' ' || t[i] == '\t' || t[i] == '\n' ||
            t[i] == '\r' || t[i] == '\f')
            return 0;
    return 1;
}
static int js_cl_has(const char *cls, const char *tok)
{
    int tl = (int)strlen(tok), i = 0, n = (int)strlen(cls);
    while (i < n) {
        int j;
        while (i < n && (cls[i] == ' ' || cls[i] == '\t' ||
                         cls[i] == '\n' || cls[i] == '\r'))
            i++;
        j = i;
        while (j < n && cls[j] != ' ' && cls[j] != '\t' &&
               cls[j] != '\n' && cls[j] != '\r')
            j++;
        if (j - i == tl) {
            int k, ok = 1;
            for (k = 0; k < tl; k++)
                if (cls[i + k] != tok[k])
                    ok = 0;
            if (ok)
                return 1;
        }
        i = j;
    }
    return 0;
}
/* rebuild the class string of node with tok added
   (want=1) or removed (want=0); returns tok's presence
   after the operation */
static int js_cl_apply(int node, const char *tok, int want)
{
    char cur[512], out[512];
    int i = 0, o = 0, n, present;
    cur[0] = 0;
    dom_get_attr(node, "class", cur, (int)sizeof cur);
    n = (int)strlen(cur);
    while (i < n) {
        int j, keep;
        while (i < n && (cur[i] == ' ' || cur[i] == '\t' ||
                         cur[i] == '\n' || cur[i] == '\r'))
            i++;
        if (i >= n)
            break;
        j = i;
        while (j < n && cur[j] != ' ' && cur[j] != '\t' &&
               cur[j] != '\n' && cur[j] != '\r')
            j++;
        {
            int k, seg_eq = (j - i == (int)strlen(tok));
            for (k = 0; seg_eq && k < j - i; k++)
                if (cur[i + k] != tok[k])
                    seg_eq = 0;
            keep = !seg_eq;
        }
        if (keep || want) {
            if (o > 0 && o < (int)sizeof out - 1)
                out[o++] = ' ';
            if (o + (j - i) < (int)sizeof out) {
                memcpy(out + o, cur + i, (size_t)(j - i));
                o += j - i;
            }
        }
        i = j;
    }
    out[o] = 0;
    present = js_cl_has(out, tok);
    if (want && !present) {
        if (o > 0 && o < (int)sizeof out - 1)
            out[o++] = ' ';
        js_scopy(out + o, tok, (int)sizeof out - o);
        present = 1;
    }
    if (out[0])
        dom_set_attr(node, "class", out);
    else
        dom_del_attr(node, "class");
    return present;
}
static JSValue js_cl_add(JSContext *ctx, JSValueConst t,
                         int argc, JSValueConst *argv)
{
    int node = js_cl_node(ctx, t), i;
    if (node < 0)
        return JS_UNDEFINED;
    for (i = 0; i < argc; i++) {
        const char *s = JS_ToCString(ctx, argv[i]);
        if (s && js_cl_token_ok(s))
            js_cl_apply(node, s, 1);
        JS_FreeCString(ctx, s);
    }
    return JS_UNDEFINED;
}
static JSValue js_cl_remove(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    int node = js_cl_node(ctx, t), i;
    if (node < 0)
        return JS_UNDEFINED;
    for (i = 0; i < argc; i++) {
        const char *s = JS_ToCString(ctx, argv[i]);
        if (s && js_cl_token_ok(s))
            js_cl_apply(node, s, 0);
        JS_FreeCString(ctx, s);
    }
    return JS_UNDEFINED;
}
static JSValue js_cl_contains(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    int node = js_cl_node(ctx, t);
    const char *s;
    char cur[512];
    int r = 0;
    if (node < 0 || argc < 1)
        return JS_NewBool(ctx, 0);
    s = JS_ToCString(ctx, argv[0]);
    if (s) {
        cur[0] = 0;
        dom_get_attr(node, "class", cur, (int)sizeof cur);
        r = js_cl_has(cur, s);
    }
    JS_FreeCString(ctx, s);
    return JS_NewBool(ctx, r);
}
static JSValue js_cl_toggle(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    int node = js_cl_node(ctx, t), want;
    const char *s;
    char cur[512];
    if (node < 0 || argc < 1)
        return JS_NewBool(ctx, 0);
    s = JS_ToCString(ctx, argv[0]);
    if (!s || !js_cl_token_ok(s)) {
        JS_FreeCString(ctx, s);
        return JS_NewBool(ctx, 0);
    }
    cur[0] = 0;
    dom_get_attr(node, "class", cur, (int)sizeof cur);
    want = js_cl_has(cur, s) ? 0 : 1;
    if (argc >= 2)
        want = JS_ToBool(ctx, argv[1]) ? 1 : 0;
    want = js_cl_apply(node, s, want);
    JS_FreeCString(ctx, s);
    return JS_NewBool(ctx, want);
}
static JSValue js_el_classlist_get(JSContext *ctx,
                                   JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    if (node < 0)
        return JS_NULL;
    return js_cl_wrap(node);
}

/* ----- dataset (JS-S4: a live view over the element's
   data-* attributes, via an exotic class - property
   names are not known in advance, so no fixed prototype
   can carry them) -----
 * Name mapping is the spec's: a camelCase property maps
 * to the data-kebab-case attribute and back (an ASCII
 * uppercase letter becomes "-" + lowercase on the way
 * out; "-" + lowercase becomes the uppercase letter on
 * the way in). Reads, writes, deletes and enumeration
 * all go straight to the attribute store, so dataset
 * and get/setAttribute observe each other immediately.
 * Stated limits: accessor descriptors are refused
 * (defineProperty with get/set returns failure), and a
 * property name that itself contains "-" maps
 * mechanically (the real DOM throws for those on set). */
static int js_ds_node(JSContext *ctx, JSValueConst obj)
{
    void *op;
    (void)ctx;
    op = JS_GetOpaque(obj, g_ds_class_id);
    if (!op)
        return -1;
    return (int)(uintptr_t)op - 1;
}
static JSValue js_ds_wrap(int node)
{
    JSValue o;
    if (node < 0 || node >= JS_DOM_MAXNODES ||
        node >= dom_node_count())
        return JS_NULL;
    if (g_ds_filled[node])
        return JS_DupValue(g_ctx, g_ds_cache[node]);
    o = JS_NewObjectClass(g_ctx, g_ds_class_id);
    if (JS_IsException(o))
        return o;
    JS_SetOpaque(o, (void *)(uintptr_t)(node + 1));
    g_ds_cache[node] = o;
    g_ds_filled[node] = 1;
    return JS_DupValue(g_ctx, o);
}
/* "userName" -> "data-user-name" */
static void js_ds_attr_name(const char *prop, char *out,
                            int cap)
{
    int o = 0, i;
    const char *pfx = "data-";
    while (*pfx && o < cap - 1)
        out[o++] = *pfx++;
    for (i = 0; prop[i] && o < cap - 1; i++) {
        char c = prop[i];
        if (c >= 'A' && c <= 'Z') {
            if (o < cap - 2) {
                out[o++] = '-';
                out[o++] = (char)(c - 'A' + 'a');
            }
        } else {
            out[o++] = c;
        }
    }
    out[o] = 0;
}
/* "data-user-name" -> "userName" */
static void js_ds_prop_name(const char *attr, char *out,
                            int cap)
{
    int o = 0, i = 5; /* skip "data-" */
    while (attr[i] && o < cap - 1) {
        if (attr[i] == '-' && attr[i + 1] >= 'a' &&
            attr[i + 1] <= 'z') {
            out[o++] = (char)(attr[i + 1] - 'a' + 'A');
            i += 2;
        } else {
            out[o++] = attr[i++];
        }
    }
    out[o] = 0;
}
static const char *js_ds_atom_str(JSContext *ctx,
                                  JSAtom prop, int *bad)
{
    const char *s = JS_AtomToCString(ctx, prop);
    *bad = s ? 0 : 1;
    if (!s)
        JS_FreeValue(ctx, JS_GetException(ctx));
    return s;
}
static int js_ds_get_own(JSContext *ctx,
                         JSPropertyDescriptor *desc,
                         JSValueConst obj, JSAtom prop)
{
    int node = js_ds_node(ctx, obj), bad;
    const char *name;
    char attr[24], buf[512];
    if (node < 0)
        return 0;
    name = js_ds_atom_str(ctx, prop, &bad);
    if (bad)
        return 0;
    js_ds_attr_name(name, attr, (int)sizeof attr);
    JS_FreeCString(ctx, name);
    if (dom_get_attr(node, attr, buf, (int)sizeof buf) < 0)
        return 0;
    if (desc) {
        desc->flags = JS_PROP_CONFIGURABLE |
                      JS_PROP_ENUMERABLE | JS_PROP_WRITABLE;
        desc->value = JS_NewString(ctx, buf);
        desc->getter = JS_UNDEFINED;
        desc->setter = JS_UNDEFINED;
    }
    return 1;
}
static int js_ds_get_names(JSContext *ctx,
                           JSPropertyEnum **ptab,
                           uint32_t *plen, JSValueConst obj)
{
    int node = js_ds_node(ctx, obj), cnt, i, out = 0;
    char names[16][16];
    JSPropertyEnum *tab;
    *ptab = 0;
    *plen = 0;
    if (node < 0)
        return 0;
    cnt = dom_attr_names(node, names, 16);
    tab = (JSPropertyEnum *)malloc(
        sizeof(JSPropertyEnum) * (size_t)(cnt > 0 ? cnt : 1));
    if (!tab)
        return -1;
    for (i = 0; i < cnt; i++) {
        char camel[24];
        if (!js_starts(names[i], "data-", 5))
            continue;
        js_ds_prop_name(names[i], camel, (int)sizeof camel);
        tab[out].atom = JS_NewAtom(ctx, camel);
        tab[out].is_enumerable = 1;
        out++;
    }
    *ptab = tab;
    *plen = (uint32_t)out;
    return 0;
}
static int js_ds_delete(JSContext *ctx, JSValueConst obj,
                        JSAtom prop)
{
    int node = js_ds_node(ctx, obj), bad;
    const char *name;
    char attr[24];
    if (node < 0)
        return 0;
    name = js_ds_atom_str(ctx, prop, &bad);
    if (bad)
        return 0;
    js_ds_attr_name(name, attr, (int)sizeof attr);
    JS_FreeCString(ctx, name);
    dom_del_attr(node, attr);
    return 1;
}
static int js_ds_define(JSContext *ctx,
                        JSValueConst this_obj, JSAtom prop,
                        JSValueConst val,
                        JSValueConst getter,
                        JSValueConst setter, int flags)
{
    int node = js_ds_node(ctx, this_obj), bad;
    const char *name, *v;
    char attr[24];
    (void)getter;
    (void)setter;
    if (node < 0)
        return 0;
    if ((flags & JS_PROP_HAS_GET) ||
        (flags & JS_PROP_HAS_SET))
        return 0; /* no accessors on dataset, stated */
    if (!(flags & JS_PROP_HAS_VALUE))
        return 1;
    name = js_ds_atom_str(ctx, prop, &bad);
    if (bad)
        return 0;
    js_ds_attr_name(name, attr, (int)sizeof attr);
    JS_FreeCString(ctx, name);
    v = JS_ToCString(ctx, val);
    if (v) {
        dom_set_attr(node, attr, v);
        JS_FreeCString(ctx, v);
    }
    return 1;
}
static JSClassExoticMethods js_ds_exotic = {
    .get_own_property = js_ds_get_own,
    .get_own_property_names = js_ds_get_names,
    .delete_property = js_ds_delete,
    .define_own_property = js_ds_define,
};
static JSValue js_el_dataset_get(JSContext *ctx,
                                 JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    if (node < 0)
        return JS_NULL;
    return js_ds_wrap(node);
}

/* ----- getComputedStyle (JS-S4) -----
 * A per-node view whose three supported properties are
 * read live from ui.c's cascade (dom_computed) on every
 * access - no snapshot, so a style write is visible to
 * the next read. getPropertyValue answers the same three
 * (CSS spellings) and "" for everything else, stated. */
static int js_cs_node(JSContext *ctx, JSValueConst obj)
{
    void *op;
    (void)ctx;
    op = JS_GetOpaque(obj, g_cs_class_id);
    if (!op)
        return -1;
    return (int)(uintptr_t)op - 1;
}
static JSValue js_cs_wrap(int node)
{
    JSValue o;
    if (node < 0 || node >= JS_DOM_MAXNODES ||
        node >= dom_node_count())
        return JS_NULL;
    if (g_cs_filled[node])
        return JS_DupValue(g_ctx, g_cs_cache[node]);
    o = JS_NewObjectClass(g_ctx, g_cs_class_id);
    if (JS_IsException(o))
        return o;
    JS_SetOpaque(o, (void *)(uintptr_t)(node + 1));
    g_cs_cache[node] = o;
    g_cs_filled[node] = 1;
    return JS_DupValue(g_ctx, o);
}
static JSValue js_cs_fixed(JSContext *ctx,
                           JSValueConst t, const char *prop)
{
    int node = js_cs_node(ctx, t);
    char buf[64];
    if (node < 0 ||
        dom_computed(node, prop, buf, (int)sizeof buf) != 0)
        return JS_NewString(ctx, "");
    return JS_NewString(ctx, buf);
}
static JSValue js_cs_color_get(JSContext *ctx,
                               JSValueConst t)
{
    return js_cs_fixed(ctx, t, "color");
}
static JSValue js_cs_bg_get(JSContext *ctx,
                            JSValueConst t)
{
    return js_cs_fixed(ctx, t, "background-color");
}
static JSValue js_cs_fs_get(JSContext *ctx,
                            JSValueConst t)
{
    return js_cs_fixed(ctx, t, "font-size");
}
static JSValue js_cs_getprop(JSContext *ctx,
                             JSValueConst t, int argc,
                             JSValueConst *argv)
{
    int node = js_cs_node(ctx, t);
    const char *nm;
    char name[32], buf[64];
    if (node < 0 || argc < 1)
        return JS_NewString(ctx, "");
    nm = JS_ToCString(ctx, argv[0]);
    if (!nm)
        return JS_NewString(ctx, "");
    js_lower_name(name, nm, (int)sizeof name);
    JS_FreeCString(ctx, nm);
    if (dom_computed(node, name, buf, (int)sizeof buf) != 0)
        return JS_NewString(ctx, "");
    return JS_NewString(ctx, buf);
}
static const JSCFunctionListEntry js_cs_proto_funcs[] = {
    JS_CGETSET_DEF("color", js_cs_color_get, js_noop_set),
    JS_CGETSET_DEF("backgroundColor", js_cs_bg_get,
                   js_noop_set),
    JS_CGETSET_DEF("fontSize", js_cs_fs_get, js_noop_set),
    JS_CFUNC_DEF("getPropertyValue", 1, js_cs_getprop),
};
static JSValue js_gcs_fn(JSContext *ctx, JSValueConst t,
                         int argc, JSValueConst *argv)
{
    int node;
    (void)t;
    if (argc < 1)
        return JS_NULL;
    node = js_el_node(ctx, argv[0]);
    if (node < 0)
        return JS_NULL;
    return js_cs_wrap(node);
}

/* ----- structure ----- */
static JSValue js_el_parent_get(JSContext *ctx,
                                JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val), p;
    if (node < 0)
        return JS_NULL;
    p = dom_parent(node);
    if (p <= 0)
        return JS_NULL;
    return js_el_wrap(p);
}
static JSValue js_el_children_get(JSContext *ctx,
                                  JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val), c, i = 0;
    JSValue arr;
    if (node < 0)
        return JS_NULL;
    arr = JS_NewArray(ctx);
    for (c = dom_elem_child0(node); c >= 0;
         c = dom_elem_next(c))
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i++,
                             js_el_wrap(c));
    return arr;
}
static JSValue js_el_append(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val), child;
    if (node < 0 || argc < 1)
        return JS_NULL;
    child = js_el_node(ctx, argv[0]);
    if (child < 0)
        return JS_NULL;
    if (dom_append_child(node, child) != 0)
        return JS_NULL;
    return JS_DupValue(ctx, argv[0]);
}
/* JS-S4: append / prepend with the spec's mixed argument
   lists - each argument is a node (moved, as with
   appendChild) or a string (becoming a fresh text node).
   Stated limits: at most 16 arguments are honoured per
   call; a non-node object argument is stringified into a
   text node (the real DOM throws a TypeError for those);
   a failed attach (cycle, depth) skips that argument
   silently. prepend inserts before the node's first
   child of any kind, captured before any argument is
   converted, so argument order is preserved. */
static JSValue js_el_appendmulti(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv,
                                 int prepend)
{
    int node = js_el_node(ctx, this_val), i, ref = -1;
    int kids[16], nk = 0;
    if (node < 0)
        return JS_UNDEFINED;
    if (prepend)
        ref = dom_child0(node);
    for (i = 0; i < argc && nk < 16; i++) {
        int cn = js_el_node(ctx, argv[i]);
        if (cn < 0) {
            const char *s = JS_ToCString(ctx, argv[i]);
            if (!s)
                continue;
            cn = dom_create_text(s);
            JS_FreeCString(ctx, s);
        }
        if (cn >= 0)
            kids[nk++] = cn;
    }
    for (i = 0; i < nk; i++)
        dom_attach_at(node, kids[i], prepend ? ref : -1);
    return JS_UNDEFINED;
}
static JSValue js_el_append2(JSContext *ctx,
                             JSValueConst t, int argc,
                             JSValueConst *argv)
{
    return js_el_appendmulti(ctx, t, argc, argv, 0);
}
static JSValue js_el_prepend(JSContext *ctx,
                             JSValueConst t, int argc,
                             JSValueConst *argv)
{
    return js_el_appendmulti(ctx, t, argc, argv, 1);
}
/* DOM-S3: removeChild - returns the removed child;
   removing a node that is not a child throws (the real
   DOM throws a NotFoundError DOMException; a TypeError
   is this binding's stated approximation) */
static JSValue js_el_remove(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val), child;
    if (node < 0 || argc < 1)
        return JS_NULL;
    child = js_el_node(ctx, argv[0]);
    if (child < 0 || dom_remove_child(node, child) != 0)
        return JS_ThrowTypeError(
            ctx, "removeChild: not a child of this node");
    return JS_DupValue(ctx, argv[0]);
}
/* DOM-S3: insertAdjacentHTML(position, html) */
static JSValue js_el_insert_adj(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val), rc = -1;
    const char *pos, *html;
    if (node < 0 || argc < 2)
        return JS_UNDEFINED;
    pos = JS_ToCString(ctx, argv[0]);
    html = JS_ToCString(ctx, argv[1]);
    if (pos && html)
        rc = dom_insert_adjacent(node, pos, html);
    JS_FreeCString(ctx, pos);
    JS_FreeCString(ctx, html);
    if (rc != 0)
        return JS_ThrowTypeError(
            ctx, "insertAdjacentHTML: bad position");
    return JS_UNDEFINED;
}
static JSValue js_el_addlistener(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc, JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    const char *ty;
    if (node < 0 || argc < 2 ||
        !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    ty = JS_ToCString(ctx, argv[0]);
    if (ty && (strcmp(ty, "click") == 0 ||
               strcmp(ty, "change") == 0) &&
        g_nlisteners < JS_MAX_LISTENERS) {
        g_listeners[g_nlisteners].node = node;
        g_listeners[g_nlisteners].type =
            strcmp(ty, "change") == 0 ? 1 : 0;
        g_listeners[g_nlisteners].fn =
            JS_DupValue(ctx, argv[1]);
        g_nlisteners++;
        if (g_listeners[g_nlisteners - 1].type == 0)
            dom_set_clickflag(node, 1);
    }
    JS_FreeCString(ctx, ty);
    return JS_UNDEFINED;
}

/* ----- queries ----- */
static JSValue js_qs_common(JSContext *ctx, const char *sel,
                            int scope)
{
    int out[1];
    if (dom_query_all(sel, scope, out, 1) > 0)
        return js_el_wrap(out[0]);
    return JS_NULL;
}
static JSValue js_qsa_common(JSContext *ctx,
                             const char *sel, int scope)
{
    int out[256], n, i;
    JSValue arr;
    n = dom_query_all(sel, scope, out, 256);
    arr = JS_NewArray(ctx);
    for (i = 0; i < n; i++)
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i,
                             js_el_wrap(out[i]));
    return arr;
}
static JSValue js_el_qs(JSContext *ctx, JSValueConst t,
                        int argc, JSValueConst *argv)
{
    int node = js_el_node(ctx, t);
    const char *sel;
    JSValue r;
    if (node < 0 || argc < 1)
        return JS_NULL;
    sel = JS_ToCString(ctx, argv[0]);
    if (!sel)
        return JS_NULL;
    r = js_qs_common(ctx, sel, node);
    JS_FreeCString(ctx, sel);
    return r;
}
static JSValue js_el_qsa(JSContext *ctx, JSValueConst t,
                         int argc, JSValueConst *argv)
{
    int node = js_el_node(ctx, t);
    const char *sel;
    JSValue r;
    if (node < 0 || argc < 1)
        return JS_NewArray(ctx);
    sel = JS_ToCString(ctx, argv[0]);
    if (!sel)
        return JS_NewArray(ctx);
    r = js_qsa_common(ctx, sel, node);
    JS_FreeCString(ctx, sel);
    return r;
}

static const JSCFunctionListEntry js_el_proto_funcs[] = {
    JS_CGETSET_DEF("tagName", js_el_tagname, js_noop_set),
    JS_CGETSET_DEF("id", js_el_id_get, js_el_id_set),
    JS_CGETSET_DEF("className", js_el_class_get,
                   js_el_class_set),
    JS_CGETSET_DEF("title", js_el_title_get, js_el_title_set),
    JS_CGETSET_DEF("lang", js_el_lang_get, js_el_lang_set),
    JS_CGETSET_DEF("dir", js_el_dir_get, js_el_dir_set),
    JS_CGETSET_DEF("dataset", js_el_dataset_get,
                   js_noop_set),
    JS_CGETSET_DEF("textContent", js_el_text_get,
                   js_el_text_set),
    JS_CGETSET_DEF("innerHTML", js_el_html_get,
                   js_el_html_set),
    JS_CGETSET_DEF("value", js_el_value_get, js_el_value_set),
    JS_CGETSET_DEF("selectedIndex", js_el_selidx_get,
                   js_el_selidx_set),
    JS_CGETSET_DEF("checked", js_el_checked_get,
                   js_el_checked_set),
    JS_CGETSET_DEF("style", js_el_style_get, js_noop_set),
    JS_CGETSET_DEF("classList", js_el_classlist_get,
                   js_noop_set),
    JS_CGETSET_DEF("parentElement", js_el_parent_get,
                   js_noop_set),
    JS_CGETSET_DEF("children", js_el_children_get,
                   js_noop_set),
    JS_CFUNC_DEF("getAttribute", 1, js_el_getattr),
    JS_CFUNC_DEF("setAttribute", 2, js_el_setattr),
    JS_CFUNC_DEF("removeAttribute", 1, js_el_delattr),
    JS_CFUNC_DEF("addEventListener", 2, js_el_addlistener),
    JS_CFUNC_DEF("appendChild", 1, js_el_append),
    JS_CFUNC_DEF("append", 1, js_el_append2),
    JS_CFUNC_DEF("prepend", 1, js_el_prepend),
    JS_CFUNC_DEF("removeChild", 1, js_el_remove),
    JS_CFUNC_DEF("insertAdjacentHTML", 2, js_el_insert_adj),
    JS_CFUNC_DEF("querySelector", 1, js_el_qs),
    JS_CFUNC_DEF("querySelectorAll", 1, js_el_qsa),
};
static const JSCFunctionListEntry js_cl_proto_funcs[] = {
    JS_CFUNC_DEF("add", 1, js_cl_add),
    JS_CFUNC_DEF("remove", 1, js_cl_remove),
    JS_CFUNC_DEF("contains", 1, js_cl_contains),
    JS_CFUNC_DEF("toggle", 1, js_cl_toggle),
};
static const JSCFunctionListEntry js_st_proto_funcs[] = {
    JS_CGETSET_DEF("display", js_st_display_get,
                   js_st_display_set),
    JS_CGETSET_DEF("color", js_st_color_get, js_st_color_set),
    JS_CGETSET_DEF("backgroundColor", js_st_bg_get,
                   js_st_bg_set),
};

static void js_dom_install_classes(JSContext *ctx)
{
    JSClassDef def;
    JSValue proto;
    JS_NewClassID(&g_el_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "PhoneElement";
    JS_NewClass(g_rt, g_el_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, js_el_proto_funcs,
        (int)(sizeof js_el_proto_funcs /
              sizeof js_el_proto_funcs[0]));
    JS_SetClassProto(ctx, g_el_class_id, proto);
    JS_NewClassID(&g_st_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "PhoneStyle";
    JS_NewClass(g_rt, g_st_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, js_st_proto_funcs,
        (int)(sizeof js_st_proto_funcs /
              sizeof js_st_proto_funcs[0]));
    JS_SetClassProto(ctx, g_st_class_id, proto);
    JS_NewClassID(&g_cl_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "PhoneClassList";
    JS_NewClass(g_rt, g_cl_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, js_cl_proto_funcs,
        (int)(sizeof js_cl_proto_funcs /
              sizeof js_cl_proto_funcs[0]));
    JS_SetClassProto(ctx, g_cl_class_id, proto);
    /* JS-S4: dataset (exotic - property names are data-*
       attribute names, unknowable in advance) */
    JS_NewClassID(&g_ds_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "PhoneDataset";
    def.exotic = &js_ds_exotic;
    JS_NewClass(g_rt, g_ds_class_id, &def);
    JS_SetClassProto(ctx, g_ds_class_id, JS_NewObject(ctx));
    /* JS-S4: the getComputedStyle result view */
    JS_NewClassID(&g_cs_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "PhoneComputedStyle";
    JS_NewClass(g_rt, g_cs_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, js_cs_proto_funcs,
        (int)(sizeof js_cs_proto_funcs /
              sizeof js_cs_proto_funcs[0]));
    JS_SetClassProto(ctx, g_cs_class_id, proto);
}

/* ----- document functions ----- */
static JSValue js_doc_byid(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    const char *id;
    int n;
    (void)this_val;
    if (argc < 1)
        return JS_NULL;
    id = JS_ToCString(ctx, argv[0]);
    if (!id)
        return JS_NULL;
    n = dom_by_id(id);
    JS_FreeCString(ctx, id);
    if (n < 0)
        return JS_NULL;
    return js_el_wrap(n);
}
static JSValue js_doc_qs(JSContext *ctx, JSValueConst t,
                         int argc, JSValueConst *argv)
{
    const char *sel;
    JSValue r;
    (void)t;
    if (argc < 1)
        return JS_NULL;
    sel = JS_ToCString(ctx, argv[0]);
    if (!sel)
        return JS_NULL;
    r = js_qs_common(ctx, sel, 0);
    JS_FreeCString(ctx, sel);
    return r;
}
static JSValue js_doc_qsa(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    const char *sel;
    JSValue r;
    (void)t;
    if (argc < 1)
        return JS_NewArray(ctx);
    sel = JS_ToCString(ctx, argv[0]);
    if (!sel)
        return JS_NewArray(ctx);
    r = js_qsa_common(ctx, sel, 0);
    JS_FreeCString(ctx, sel);
    return r;
}
static JSValue js_doc_create(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv)
{
    const char *tag;
    int n;
    (void)this_val;
    if (argc < 1)
        return JS_NULL;
    tag = JS_ToCString(ctx, argv[0]);
    if (!tag)
        return JS_NULL;
    n = dom_create_elem(tag);
    JS_FreeCString(ctx, tag);
    if (n < 0)
        return JS_NULL;
    return js_el_wrap(n);
}
static JSValue js_doc_body_get(JSContext *ctx,
                               JSValueConst this_val)
{
    (void)this_val;
    return js_qs_common(ctx, "body", 0);
}
static JSValue js_doc_root_get(JSContext *ctx,
                               JSValueConst this_val)
{
    (void)this_val;
    return js_qs_common(ctx, "html", 0);
}

/* ----- event dispatch (called from ui.c) -----
 * js_dom_click: a tap, dispatched by web_hit. js_dom_
 * change (FORMS-S2): a user-driven value change on a
 * form control, dispatched by the control's own tap /
 * pick path after the field state moved. Both bubble
 * through the same chain walk; listeners fire only for
 * their registered type. */
struct js_click_job {
    int node;
    int type; /* 0 = click, 1 = change */
};
static void js_click_body(void *arg)
{
    struct js_click_job *j = (struct js_click_job *)arg;
    const char *tname = j->type == 1 ? "change" : "click";
    int chain[64], nc = 0, n, i, k;
    /* the bubble chain is collected first: a handler may
       mutate the tree while it runs */
    n = j->node;
    while (n > 0 && nc < 64) {
        chain[nc++] = n;
        n = dom_parent(n);
    }
    for (i = 0; i < nc; i++) {
        JSValue ev = JS_NewObject(g_ctx);
        JS_SetPropertyStr(g_ctx, ev, "type",
                          JS_NewString(g_ctx, tname));
        JS_SetPropertyStr(g_ctx, ev, "target",
                          js_el_wrap(j->node));
        JS_SetPropertyStr(g_ctx, ev, "currentTarget",
                          js_el_wrap(chain[i]));
        for (k = 0; k < g_nlisteners; k++) {
            JSValue r, th;
            if (g_listeners[k].node != chain[i] ||
                g_listeners[k].type != j->type)
                continue;
            th = js_el_wrap(chain[i]);
            g_js_interrupted = 0;
            g_js_deadline =
                js_host_millis() + JS_TIMER_BUDGET_MS;
            r = JS_Call(g_ctx, g_listeners[k].fn, th, 1,
                        &ev);
            g_js_deadline = 0;
            if (JS_IsException(r))
                js_report_exception(g_ctx);
            JS_FreeValue(g_ctx, r);
            JS_FreeValue(g_ctx, th);
        }
        JS_FreeValue(g_ctx, ev);
    }
    js_drain_jobs();
    js_host_after_burst();
}

static void js_dom_event(int node, int type)
{
    struct js_click_job job;
    char mbuf[80], tag[24];
    if (!g_ctx || node <= 0)
        return;
    dom_tag_name(node, tag, (int)sizeof tag);
    snprintf(mbuf, sizeof mbuf, "dom%s node=%d tag=%s",
             type == 1 ? "change" : "click", node, tag);
    js_host_marker(mbuf);
    job.node = node;
    job.type = type;
    js_invoke((void *)js_click_body, &job,
              (void *)(g_js_stack + (1 << 20)));
}

void js_dom_click(int node)
{
    js_dom_event(node, 0);
}

void js_dom_change(int node)
{
    js_dom_event(node, 1);
}

/* ---------- JS-S3: fetch / XMLHttpRequest ----------
 * Scripts get real network access, but the engine side
 * owns no sockets: a request is a record in the table
 * below; ui.c's script-network engine takes records
 * (js_net_take), runs them (http incrementally, https
 * serially - see ui.c) and hands the outcome back
 * (js_net_deliver), which settles the promise / fires
 * the XHR handlers on the JS stack and drains the job
 * queue, exactly like a timer burst. fetch() therefore
 * never blocks the eval that issued it, and JS still
 * only ever runs in the UI main-loop context.
 *
 * Subset, stated: fetch(url[, {method, body}]) ->
 * Promise of a Response with status / ok / url /
 * text() / json(); XMLHttpRequest with open / send /
 * onload / onerror / onreadystatechange / readyState /
 * status / responseText. Caps are stated, not silent:
 * at most JS_NET_MAXREQ requests outstanding per page,
 * request bodies at most JS_NET_BODY_MAX bytes, the
 * ui.c engine runs at most two http requests at once
 * (https serializes alone). Absent, not faked: no
 * Headers / Request / FormData classes, no streaming
 * bodies, no abort, no credentials option - cookies
 * ride along automatically because the engine shares
 * the browser's fetch path and its jar. */
extern int js_host_resolve(const char *ref, char *out,
                           int cap);
extern void js_host_net_reset(void);

#define JS_NET_MAXREQ 8
#define JS_NET_URL_MAX 512
#define JS_NET_BODY_MAX 2048

struct js_net_desc {
    int id;
    int post;
    const char *url;
    const char *body;
    int blen;
};

struct js_net_req {
    int used;
    int id;
    int kind;  /* 0 fetch, 1 xhr */
    int state; /* 0 idle (xhr, unsent), 1 queued,
                  2 in flight, 3 settled */
    int post;
    char url[JS_NET_URL_MAX];
    char body[JS_NET_BODY_MAX];
    int blen;
    JSValue resolve, reject; /* fetch promise capability */
    int has_promise;
    int status; /* -1 = network error */
    char *resp;
    int rlen;
    JSValue xhr; /* the XHR object (kind 1) */
    int has_xhr;
};
static struct js_net_req g_net_reqs[JS_NET_MAXREQ];
static int g_net_seq = 1;
static JSClassID g_resp_class_id, g_xhr_class_id;

static int js_net_alloc(void)
{
    int i;
    for (i = 0; i < JS_NET_MAXREQ; i++)
        if (!g_net_reqs[i].used)
            return i;
    return -1;
}

static JSValue js_net_error(JSContext *ctx,
                            const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return e;
}

/* ----- Response (fetch) ----- */
static int js_resp_idx(JSContext *ctx,
                       JSValueConst this_val)
{
    void *op;
    (void)ctx;
    op = JS_GetOpaque(this_val, g_resp_class_id);
    if (!op)
        return -1;
    return (int)(uintptr_t)op - 1;
}
static JSValue js_resp_wrap(int idx)
{
    JSValue o = JS_NewObjectClass(g_ctx, g_resp_class_id);
    if (JS_IsException(o))
        return o;
    JS_SetOpaque(o, (void *)(uintptr_t)(idx + 1));
    return o;
}
static JSValue js_resp_status_get(JSContext *ctx,
                                  JSValueConst t)
{
    int i = js_resp_idx(ctx, t);
    if (i < 0)
        return JS_NewInt32(ctx, 0);
    return JS_NewInt32(ctx, g_net_reqs[i].status);
}
static JSValue js_resp_ok_get(JSContext *ctx,
                              JSValueConst t)
{
    int i = js_resp_idx(ctx, t);
    if (i < 0)
        return JS_NewBool(ctx, 0);
    return JS_NewBool(
        ctx, g_net_reqs[i].status >= 200 &&
                 g_net_reqs[i].status < 300);
}
static JSValue js_resp_url_get(JSContext *ctx,
                               JSValueConst t)
{
    int i = js_resp_idx(ctx, t);
    if (i < 0)
        return JS_NewString(ctx, "");
    return JS_NewString(ctx, g_net_reqs[i].url);
}
static JSValue js_resp_text(JSContext *ctx,
                            JSValueConst t, int argc,
                            JSValueConst *argv)
{
    int i = js_resp_idx(ctx, t);
    JSValue fns[2], prom;
    (void)argc;
    (void)argv;
    prom = JS_NewPromiseCapability(ctx, fns);
    if (JS_IsException(prom))
        return prom;
    if (i < 0 || !g_net_reqs[i].resp) {
        JSValue e = js_net_error(ctx, "no body");
        JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
        JS_FreeValue(ctx, e);
    } else {
        JSValue s = JS_NewStringLen(ctx, g_net_reqs[i].resp,
                                    (size_t)g_net_reqs[i].rlen);
        JS_Call(ctx, fns[0], JS_UNDEFINED, 1, &s);
        JS_FreeValue(ctx, s);
    }
    JS_FreeValue(ctx, fns[0]);
    JS_FreeValue(ctx, fns[1]);
    return prom;
}
static JSValue js_resp_json(JSContext *ctx,
                            JSValueConst t, int argc,
                            JSValueConst *argv)
{
    int i = js_resp_idx(ctx, t);
    JSValue fns[2], prom, v;
    (void)argc;
    (void)argv;
    prom = JS_NewPromiseCapability(ctx, fns);
    if (JS_IsException(prom))
        return prom;
    if (i < 0 || !g_net_reqs[i].resp) {
        JSValue e = js_net_error(ctx, "no body");
        JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
        JS_FreeValue(ctx, e);
    } else {
        v = JS_ParseJSON(ctx, g_net_reqs[i].resp,
                         (size_t)g_net_reqs[i].rlen,
                         "<json>");
        if (JS_IsException(v)) {
            JSValue e = JS_GetException(ctx);
            JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
            JS_FreeValue(ctx, e);
        } else {
            JS_Call(ctx, fns[0], JS_UNDEFINED, 1, &v);
            JS_FreeValue(ctx, v);
        }
    }
    JS_FreeValue(ctx, fns[0]);
    JS_FreeValue(ctx, fns[1]);
    return prom;
}
static const JSCFunctionListEntry js_resp_proto_funcs[] = {
    JS_CGETSET_DEF("status", js_resp_status_get,
                   js_noop_set),
    JS_CGETSET_DEF("ok", js_resp_ok_get, js_noop_set),
    JS_CGETSET_DEF("url", js_resp_url_get, js_noop_set),
    JS_CFUNC_DEF("text", 0, js_resp_text),
    JS_CFUNC_DEF("json", 0, js_resp_json),
};

/* ----- fetch ----- */
static JSValue js_fetch_fn(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    JSValue fns[2], prom;
    const char *u;
    char resolved[JS_NET_URL_MAX];
    int i, post = 0;
    (void)this_val;
    prom = JS_NewPromiseCapability(ctx, fns);
    if (JS_IsException(prom))
        return prom;
    if (argc < 1) {
        JSValue e = js_net_error(ctx, "fetch: no url");
        JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
        JS_FreeValue(ctx, e);
        goto out;
    }
    u = JS_ToCString(ctx, argv[0]);
    if (!u || js_host_resolve(u, resolved,
                              (int)sizeof resolved) != 0) {
        JSValue e = js_net_error(ctx, "fetch: bad url");
        if (u)
            JS_FreeCString(ctx, u);
        JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
        JS_FreeValue(ctx, e);
        goto out;
    }
    JS_FreeCString(ctx, u);
    i = js_net_alloc();
    if (i < 0) {
        JSValue e = js_net_error(
            ctx, "fetch: too many requests in flight");
        JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
        JS_FreeValue(ctx, e);
        goto out;
    }
    {
        struct js_net_req *r = &g_net_reqs[i];
        memset(r, 0, sizeof *r);
        r->used = 1;
        r->id = g_net_seq++;
        r->kind = 0;
        r->state = 1;
        js_scopy(r->url, resolved, JS_NET_URL_MAX);
        if (argc >= 2 && JS_IsObject(argv[1])) {
            JSValue mv = JS_GetPropertyStr(ctx, argv[1],
                                           "method");
            const char *ms = JS_ToCString(ctx, mv);
            if (ms) {
                if (strcmp(ms, "POST") == 0 ||
                    strcmp(ms, "post") == 0)
                    post = 1;
                JS_FreeCString(ctx, ms);
            }
            JS_FreeValue(ctx, mv);
            if (post) {
                JSValue bv = JS_GetPropertyStr(ctx, argv[1],
                                               "body");
                const char *bs = JS_ToCString(ctx, bv);
                if (bs) {
                    int n = 0;
                    while (bs[n] &&
                           n < JS_NET_BODY_MAX - 1) {
                        r->body[n] = bs[n];
                        n++;
                    }
                    r->body[n] = 0;
                    r->blen = n;
                    JS_FreeCString(ctx, bs);
                }
                JS_FreeValue(ctx, bv);
            }
        }
        r->post = post;
        r->resolve = fns[0];
        r->reject = fns[1];
        r->has_promise = 1;
        {
            char mbuf[JS_NET_URL_MAX + 32];
            snprintf(mbuf, sizeof mbuf, "fetch url=%s "
                                         "method=%s",
                     r->url, post ? "POST" : "GET");
            js_host_marker(mbuf);
        }
        return prom;
    }
out:
    JS_FreeValue(ctx, fns[0]);
    JS_FreeValue(ctx, fns[1]);
    return prom;
}

/* ----- XMLHttpRequest ----- */
static int js_xhr_idx(JSContext *ctx,
                      JSValueConst this_val)
{
    void *op;
    (void)ctx;
    op = JS_GetOpaque(this_val, g_xhr_class_id);
    if (!op)
        return -1;
    return (int)(uintptr_t)op - 1;
}
static JSValue js_xhr_ctor(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    JSValue o;
    int i;
    (void)this_val;
    (void)argc;
    (void)argv;
    o = JS_NewObjectClass(ctx, g_xhr_class_id);
    if (JS_IsException(o))
        return o;
    i = js_net_alloc();
    if (i >= 0) {
        struct js_net_req *r = &g_net_reqs[i];
        memset(r, 0, sizeof *r);
        r->used = 1;
        r->id = g_net_seq++;
        r->kind = 1;
        r->state = 0;
        r->xhr = JS_DupValue(ctx, o);
        r->has_xhr = 1;
        JS_SetOpaque(o, (void *)(uintptr_t)(i + 1));
    }
    JS_SetPropertyStr(ctx, o, "readyState",
                      JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, o, "status",
                      JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, o, "responseText",
                      JS_NewString(ctx, ""));
    return o;
}
static JSValue js_xhr_open(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    int i = js_xhr_idx(ctx, this_val);
    const char *m, *u;
    char resolved[JS_NET_URL_MAX];
    if (i < 0 || argc < 2)
        return JS_UNDEFINED;
    m = JS_ToCString(ctx, argv[0]);
    u = JS_ToCString(ctx, argv[1]);
    if (m && u &&
        js_host_resolve(u, resolved,
                        (int)sizeof resolved) == 0) {
        struct js_net_req *r = &g_net_reqs[i];
        r->post = (strcmp(m, "POST") == 0 ||
                   strcmp(m, "post") == 0)
                      ? 1
                      : 0;
        js_scopy(r->url, resolved, JS_NET_URL_MAX);
    }
    JS_FreeCString(ctx, m);
    JS_FreeCString(ctx, u);
    JS_SetPropertyStr(ctx, this_val, "readyState",
                      JS_NewInt32(ctx, 1));
    return JS_UNDEFINED;
}
static JSValue js_xhr_send(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    int i = js_xhr_idx(ctx, this_val);
    struct js_net_req *r;
    if (i < 0)
        return JS_UNDEFINED;
    r = &g_net_reqs[i];
    if (r->state != 0 || !r->url[0]) {
        /* no record (table full at construction) or a
           double send: report through onerror at once */
        JSValue h = JS_GetPropertyStr(ctx, this_val,
                                      "onerror");
        if (JS_IsFunction(ctx, h))
            JS_Call(ctx, h, this_val, 0, 0);
        JS_FreeValue(ctx, h);
        return JS_UNDEFINED;
    }
    if (r->post && argc >= 1 && !JS_IsUndefined(argv[0]) &&
        !JS_IsNull(argv[0])) {
        const char *bs = JS_ToCString(ctx, argv[0]);
        if (bs) {
            int n = 0;
            while (bs[n] && n < JS_NET_BODY_MAX - 1) {
                r->body[n] = bs[n];
                n++;
            }
            r->body[n] = 0;
            r->blen = n;
            JS_FreeCString(ctx, bs);
        }
    }
    r->state = 1;
    {
        char mbuf[JS_NET_URL_MAX + 32];
        snprintf(mbuf, sizeof mbuf, "xhr url=%s method=%s",
                 r->url, r->post ? "POST" : "GET");
        js_host_marker(mbuf);
    }
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry js_xhr_proto_funcs[] = {
    JS_CFUNC_DEF("open", 2, js_xhr_open),
    JS_CFUNC_DEF("send", 1, js_xhr_send),
};

static void js_net_install_classes(JSContext *ctx)
{
    JSClassDef def;
    JSValue proto;
    JS_NewClassID(&g_resp_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "PhoneResponse";
    JS_NewClass(g_rt, g_resp_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, js_resp_proto_funcs,
        (int)(sizeof js_resp_proto_funcs /
              sizeof js_resp_proto_funcs[0]));
    JS_SetClassProto(ctx, g_resp_class_id, proto);
    JS_NewClassID(&g_xhr_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "PhoneXHR";
    JS_NewClass(g_rt, g_xhr_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, js_xhr_proto_funcs,
        (int)(sizeof js_xhr_proto_funcs /
              sizeof js_xhr_proto_funcs[0]));
    JS_SetClassProto(ctx, g_xhr_class_id, proto);
}

/* ----- engine bridge (called from ui.c) ----- */
/* hand the oldest queued request to the ui.c engine;
   the descriptor points into the record, which stays
   put until delivery or page teardown */
int js_net_take(struct js_net_desc *d)
{
    int i;
    for (i = 0; i < JS_NET_MAXREQ; i++) {
        struct js_net_req *r = &g_net_reqs[i];
        if (r->used && r->state == 1) {
            r->state = 2;
            d->id = r->id;
            d->post = r->post;
            d->url = r->url;
            d->body = r->body;
            d->blen = r->blen;
            return 1;
        }
    }
    return 0;
}

/* JSF-S2: peek at the oldest queued request WITHOUT
   taking it. The engine looks before it takes: until
   this step, a take the engine could not accept on
   the spot (a second https request while the serial
   hold was occupied) had already flipped the record
   to in-flight, orphaning it - its promise never
   settled. Latent since JS-S3 (its fixture page had
   exactly one https request); the jspar mixed page's
   two https fetches exposed it. */
int js_net_peek(struct js_net_desc *d)
{
    int i;
    for (i = 0; i < JS_NET_MAXREQ; i++) {
        struct js_net_req *r = &g_net_reqs[i];
        if (r->used && r->state == 1) {
            d->id = r->id;
            d->post = r->post;
            d->url = r->url;
            d->body = r->body;
            d->blen = r->blen;
            return 1;
        }
    }
    return 0;
}

struct js_net_job {
    int idx;
    int status;
};
static void js_net_settle(void *arg)
{
    struct js_net_job *j = (struct js_net_job *)arg;
    struct js_net_req *r = &g_net_reqs[j->idx];
    g_js_interrupted = 0;
    g_js_deadline = js_host_millis() + JS_TIMER_BUDGET_MS;
    if (r->kind == 0) {
        if (j->status < 0) {
            JSValue e = js_net_error(g_ctx,
                                     "network error");
            JS_Call(g_ctx, r->reject, JS_UNDEFINED, 1,
                    &e);
            JS_FreeValue(g_ctx, e);
        } else {
            JSValue resp = js_resp_wrap(j->idx);
            JS_Call(g_ctx, r->resolve, JS_UNDEFINED, 1,
                    &resp);
            JS_FreeValue(g_ctx, resp);
        }
    } else {
        JSValue o = r->xhr;
        JSValue h;
        JS_SetPropertyStr(g_ctx, o, "readyState",
                          JS_NewInt32(g_ctx, 4));
        JS_SetPropertyStr(
            g_ctx, o, "status",
            JS_NewInt32(g_ctx,
                        j->status < 0 ? 0 : j->status));
        JS_SetPropertyStr(
            g_ctx, o, "responseText",
            JS_NewStringLen(g_ctx, r->resp ? r->resp : "",
                            (size_t)r->rlen));
        h = JS_GetPropertyStr(g_ctx, o,
                              "onreadystatechange");
        if (JS_IsFunction(g_ctx, h)) {
            JSValue v = JS_Call(g_ctx, h, o, 0, 0);
            if (JS_IsException(v))
                js_report_exception(g_ctx);
            JS_FreeValue(g_ctx, v);
        }
        JS_FreeValue(g_ctx, h);
        h = JS_GetPropertyStr(
            g_ctx, o, j->status < 0 ? "onerror" : "onload");
        if (JS_IsFunction(g_ctx, h)) {
            JSValue v = JS_Call(g_ctx, h, o, 0, 0);
            if (JS_IsException(v))
                js_report_exception(g_ctx);
            JS_FreeValue(g_ctx, v);
        }
        JS_FreeValue(g_ctx, h);
    }
    g_js_deadline = 0;
    js_drain_jobs();
    js_host_after_burst();
}

/* the ui.c engine reports a finished request: status
   is the HTTP status, or -1 for a transport failure.
   The body is copied before any JS runs (the caller's
   buffer is the shared network buffer). */
void js_net_deliver(int id, int status, const char *body,
                    int blen)
{
    int i;
    struct js_net_job job;
    if (!g_ctx)
        return;
    for (i = 0; i < JS_NET_MAXREQ; i++)
        if (g_net_reqs[i].used &&
            g_net_reqs[i].id == id &&
            g_net_reqs[i].state == 2)
            break;
    if (i >= JS_NET_MAXREQ)
        return;
    {
        struct js_net_req *r = &g_net_reqs[i];
        char mbuf[96];
        r->state = 3;
        r->status = status;
        if (r->resp) {
            free(r->resp);
            r->resp = 0;
            r->rlen = 0;
        }
        if (status >= 0 && body && blen > 0) {
            r->resp = (char *)malloc((size_t)blen + 1);
            if (r->resp) {
                memcpy(r->resp, body, (size_t)blen);
                r->resp[blen] = 0;
                r->rlen = blen;
            }
        }
        snprintf(mbuf, sizeof mbuf, "%s done status=%d",
                 r->kind ? "xhr" : "fetch", status);
        js_host_marker(mbuf);
    }
    job.idx = i;
    job.status = status;
    js_invoke((void *)js_net_settle, &job,
              (void *)(g_js_stack + (1 << 20)));
}

static void js_net_reset_reqs(void)
{
    int i;
    for (i = 0; i < JS_NET_MAXREQ; i++) {
        struct js_net_req *r = &g_net_reqs[i];
        if (!r->used)
            continue;
        if (r->resp)
            free(r->resp);
        if (r->has_promise) {
            JS_FreeValue(g_ctx, r->resolve);
            JS_FreeValue(g_ctx, r->reject);
        }
        if (r->has_xhr)
            JS_FreeValue(g_ctx, r->xhr);
        memset(r, 0, sizeof *r);
    }
}

/* ---------- WS-S1: WebSocket ----------
 * A long-lived socket is a record in the table below,
 * exactly like a fetch request, except it never
 * "settles": ui.c's WS engine takes connect requests
 * (js_ws_take_connect), queued sends (js_ws_take_send /
 * js_ws_send_done) and close requests (js_ws_take_close),
 * and reports lifecycle back with js_ws_event, which
 * dispatches on the JS stack in a burst like a timer.
 *
 * Subset, stated: new WebSocket(url) for ws:// and
 * wss:// (relative refs resolve against the page URL
 * with the scheme mapped http->ws / https->wss);
 * readyState / url / protocol (always "") properties;
 * send(string) - any value is stringified, sends while
 * CONNECTING throw, sends after close begins are
 * dropped silently; close([code]) - code defaults to
 * 1000; onopen / onmessage / onerror / onclose handler
 * properties plus addEventListener for the same four
 * types (property handler runs first, then listeners
 * in registration order). Message events carry {data}
 * where data is the text payload; a BINARY frame is
 * delivered as a base64 string (stated deviation: no
 * Blob / ArrayBuffer in this engine). Close events
 * carry {code}: the peer's code when a close frame was
 * exchanged, 1006 when the transport dropped or the
 * handshake failed. Caps are stated, not silent: at
 * most JS_WS_MAXCONN sockets per page, at most
 * JS_WS_MAXSEND queued sends per socket (a send past
 * the cap is dropped and marked), one message at most
 * 64 KiB (enforced engine-side, close 1009). Absent,
 * not faked: no extensions, no subprotocol negotiation
 * (a protocols argument is ignored), no bufferedAmount,
 * no removeEventListener. */
extern int js_host_ws_url(const char *ref, char *out,
                          int cap);
extern void js_host_ws_reset(void);

#define JS_WS_MAXCONN 2
#define JS_WS_URL_MAX 512
#define JS_WS_MAXSEND 4
#define JS_WS_MAXLST 4

struct js_ws_desc {
    int id;
    const char *url;
    int code; /* js_ws_take_close: the close code */
};

struct js_ws_send {
    char *data;
    int len;
};
struct js_ws_lst {
    char type[10];
    JSValue fn;
};
struct js_ws_conn {
    int used;
    int id;
    int state; /* 0 connecting, 1 open, 2 closing,
                  3 closed */
    int taken; /* the engine took the connect request */
    int want_close;
    int close_code;
    int close_taken;
    char url[JS_WS_URL_MAX];
    JSValue self;
    int has_self;
    struct js_ws_lst lst[JS_WS_MAXLST];
    int nlst;
    struct js_ws_send sq[JS_WS_MAXSEND];
    int sq_head, sq_count;
};
static struct js_ws_conn g_ws_conns[JS_WS_MAXCONN];
static int g_ws_seq = 1;
static JSClassID g_ws_class_id;

static int js_ws_alloc(void)
{
    int i;
    for (i = 0; i < JS_WS_MAXCONN; i++)
        if (!g_ws_conns[i].used)
            return i;
    return -1;
}
static int js_ws_idx(JSContext *ctx, JSValueConst this_val)
{
    void *op;
    (void)ctx;
    op = JS_GetOpaque(this_val, g_ws_class_id);
    if (!op)
        return -1;
    return (int)(uintptr_t)op - 1;
}
static struct js_ws_conn *js_ws_by_id(int id)
{
    int i;
    for (i = 0; i < JS_WS_MAXCONN; i++)
        if (g_ws_conns[i].used && g_ws_conns[i].id == id)
            return &g_ws_conns[i];
    return 0;
}

static JSValue js_ws_ctor(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    JSValue o;
    const char *u;
    char resolved[JS_WS_URL_MAX];
    int i;
    (void)this_val;
    if (argc < 1)
        return JS_ThrowTypeError(ctx,
                                 "WebSocket: url required");
    u = JS_ToCString(ctx, argv[0]);
    if (!u || js_host_ws_url(u, resolved,
                              (int)sizeof resolved) != 0) {
        if (u)
            JS_FreeCString(ctx, u);
        return JS_ThrowTypeError(ctx,
                                 "WebSocket: bad url");
    }
    JS_FreeCString(ctx, u);
    i = js_ws_alloc();
    if (i < 0)
        return JS_ThrowTypeError(
            ctx, "WebSocket: too many sockets");
    o = JS_NewObjectClass(ctx, g_ws_class_id);
    if (JS_IsException(o))
        return o;
    {
        struct js_ws_conn *w = &g_ws_conns[i];
        char mbuf[JS_WS_URL_MAX + 32];
        memset(w, 0, sizeof *w);
        w->used = 1;
        w->id = g_ws_seq++;
        w->state = 0;
        js_scopy(w->url, resolved, JS_WS_URL_MAX);
        w->self = JS_DupValue(ctx, o);
        w->has_self = 1;
        JS_SetOpaque(o, (void *)(uintptr_t)(i + 1));
        snprintf(mbuf, sizeof mbuf, "ws url=%s", w->url);
        js_host_marker(mbuf);
    }
    JS_SetPropertyStr(ctx, o, "readyState",
                      JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, o, "url",
                      JS_NewString(ctx, resolved));
    JS_SetPropertyStr(ctx, o, "protocol",
                      JS_NewString(ctx, ""));
    return o;
}

static JSValue js_ws_send(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    int i = js_ws_idx(ctx, this_val);
    struct js_ws_conn *w;
    const char *s;
    if (i < 0 || argc < 1)
        return JS_UNDEFINED;
    w = &g_ws_conns[i];
    if (w->state == 0)
        return JS_ThrowTypeError(
            ctx, "WebSocket: send while CONNECTING");
    if (w->state != 1)
        return JS_UNDEFINED; /* closing/closed: dropped */
    if (w->sq_count >= JS_WS_MAXSEND) {
        js_host_marker("ws send dropped (queue full)");
        return JS_UNDEFINED;
    }
    s = JS_ToCString(ctx, argv[0]);
    if (!s)
        return JS_UNDEFINED;
    {
        int n = 0, tail;
        char *buf;
        while (s[n])
            n++;
        buf = (char *)malloc((size_t)n + 1);
        if (!buf) {
            JS_FreeCString(ctx, s);
            return JS_UNDEFINED;
        }
        memcpy(buf, s, (size_t)n + 1);
        JS_FreeCString(ctx, s);
        tail = (w->sq_head + w->sq_count) % JS_WS_MAXSEND;
        w->sq[tail].data = buf;
        w->sq[tail].len = n;
        w->sq_count++;
    }
    return JS_UNDEFINED;
}

static JSValue js_ws_close(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    int i = js_ws_idx(ctx, this_val);
    struct js_ws_conn *w;
    int code = 1000;
    if (i < 0)
        return JS_UNDEFINED;
    w = &g_ws_conns[i];
    if (argc >= 1 && JS_IsNumber(argv[0])) {
        int32_t v = 0;
        JS_ToInt32(ctx, &v, argv[0]);
        if (v == 1000 || (v >= 3000 && v <= 4999))
            code = (int)v;
    }
    if (w->state == 0 || w->state == 1) {
        w->state = 2;
        w->want_close = 1;
        w->close_code = code;
        JS_SetPropertyStr(ctx, w->self, "readyState",
                          JS_NewInt32(ctx, 2));
    }
    return JS_UNDEFINED;
}

static JSValue js_ws_addlst(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    int i = js_ws_idx(ctx, this_val);
    struct js_ws_conn *w;
    const char *t;
    if (i < 0 || argc < 2 ||
        !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    w = &g_ws_conns[i];
    if (w->nlst >= JS_WS_MAXLST)
        return JS_UNDEFINED;
    t = JS_ToCString(ctx, argv[0]);
    if (!t)
        return JS_UNDEFINED;
    if (strcmp(t, "open") != 0 && strcmp(t, "message") != 0 &&
        strcmp(t, "error") != 0 && strcmp(t, "close") != 0) {
        JS_FreeCString(ctx, t);
        return JS_UNDEFINED;
    }
    js_scopy(w->lst[w->nlst].type, t,
             (int)sizeof w->lst[w->nlst].type);
    JS_FreeCString(ctx, t);
    w->lst[w->nlst].fn = JS_DupValue(ctx, argv[1]);
    w->nlst++;
    return JS_UNDEFINED;
}

static const JSCFunctionListEntry js_ws_proto_funcs[] = {
    JS_CFUNC_DEF("send", 1, js_ws_send),
    JS_CFUNC_DEF("close", 1, js_ws_close),
    JS_CFUNC_DEF("addEventListener", 2, js_ws_addlst),
};

static void js_ws_install_class(JSContext *ctx)
{
    JSClassDef def;
    JSValue proto;
    JS_NewClassID(&g_ws_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "PhoneWebSocket";
    JS_NewClass(g_rt, g_ws_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, js_ws_proto_funcs,
        (int)(sizeof js_ws_proto_funcs /
              sizeof js_ws_proto_funcs[0]));
    JS_SetClassProto(ctx, g_ws_class_id, proto);
}

/* ----- engine bridge (called from ui.c) ----- */
/* hand the oldest unclaimed connect request to the
   engine; the record stays put until the close event
   or page teardown */
int js_ws_take_connect(struct js_ws_desc *d)
{
    int i;
    for (i = 0; i < JS_WS_MAXCONN; i++) {
        struct js_ws_conn *w = &g_ws_conns[i];
        if (w->used && w->state != 3 && !w->taken) {
            w->taken = 1;
            d->id = w->id;
            d->url = w->url;
            return 1;
        }
    }
    return 0;
}

/* peek the oldest queued send of one socket (the bytes
   belong to the record; the engine copies them out and
   then calls js_ws_send_done) */
int js_ws_take_send(int id, const unsigned char **ptr,
                    int *len)
{
    struct js_ws_conn *w = js_ws_by_id(id);
    if (!w || w->sq_count == 0)
        return 0;
    *ptr = (const unsigned char *)w->sq[w->sq_head].data;
    *len = w->sq[w->sq_head].len;
    return 1;
}
void js_ws_send_done(int id)
{
    struct js_ws_conn *w = js_ws_by_id(id);
    if (!w || w->sq_count == 0)
        return;
    free(w->sq[w->sq_head].data);
    w->sq[w->sq_head].data = 0;
    w->sq[w->sq_head].len = 0;
    w->sq_head = (w->sq_head + 1) % JS_WS_MAXSEND;
    w->sq_count--;
}

/* a script-requested close the engine has not acted on
   yet (reported once) */
int js_ws_take_close(struct js_ws_desc *d)
{
    int i;
    for (i = 0; i < JS_WS_MAXCONN; i++) {
        struct js_ws_conn *w = &g_ws_conns[i];
        if (w->used && w->want_close && !w->close_taken) {
            w->close_taken = 1;
            d->id = w->id;
            d->code = w->close_code;
            return 1;
        }
    }
    return 0;
}

struct js_ws_job {
    int idx;
    int ev; /* 0 open, 1 message, 2 error, 3 close */
    int code;
    char *data;
    int dlen;
};
static void js_ws_dispatch(void *arg)
{
    struct js_ws_job *j = (struct js_ws_job *)arg;
    struct js_ws_conn *w = &g_ws_conns[j->idx];
    JSValue self, ev, h;
    const char *type;
    int k;
    g_js_interrupted = 0;
    g_js_deadline = js_host_millis() + JS_TIMER_BUDGET_MS;
    if (j->ev == 0) {
        w->state = 1;
        type = "open";
    } else if (j->ev == 1) {
        type = "message";
    } else if (j->ev == 2) {
        type = "error";
    } else {
        w->state = 3;
        type = "close";
    }
    self = w->self;
    JS_SetPropertyStr(g_ctx, self, "readyState",
                      JS_NewInt32(g_ctx, w->state));
    ev = JS_NewObject(g_ctx);
    JS_SetPropertyStr(g_ctx, ev, "type",
                      JS_NewString(g_ctx, type));
    if (j->ev == 1)
        JS_SetPropertyStr(
            g_ctx, ev, "data",
            JS_NewStringLen(g_ctx, j->data ? j->data : "",
                            (size_t)j->dlen));
    if (j->ev == 3)
        JS_SetPropertyStr(g_ctx, ev, "code",
                          JS_NewInt32(g_ctx, j->code));
    {
        char prop[16];
        int n = 0;
        prop[n++] = 'o';
        prop[n++] = 'n';
        while (*type && n < 15)
            prop[n++] = *type++;
        prop[n] = 0;
        h = JS_GetPropertyStr(g_ctx, self, prop);
        if (JS_IsFunction(g_ctx, h)) {
            JSValue v = JS_Call(g_ctx, h, self, 1, &ev);
            if (JS_IsException(v))
                js_report_exception(g_ctx);
            JS_FreeValue(g_ctx, v);
        }
        JS_FreeValue(g_ctx, h);
    }
    for (k = 0; k < w->nlst; k++) {
        JSValue v;
        if (strcmp(w->lst[k].type,
                   j->ev == 0   ? "open"
                   : j->ev == 1 ? "message"
                   : j->ev == 2 ? "error"
                                : "close") != 0)
            continue;
        v = JS_Call(g_ctx, w->lst[k].fn, self, 1, &ev);
        if (JS_IsException(v))
            js_report_exception(g_ctx);
        JS_FreeValue(g_ctx, v);
    }
    JS_FreeValue(g_ctx, ev);
    g_js_deadline = 0;
    js_drain_jobs();
    js_host_after_burst();
}

/* the ui.c engine reports a socket event: open, a
   complete message (text, or base64 for a binary frame
   - the engine encodes), an error, or the final close
   with its code. The payload is copied before any JS
   runs (the caller's buffer is the network stream). */
void js_ws_event(int id, int ev, const char *data,
                 int dlen, int code)
{
    int i;
    struct js_ws_job job;
    if (!g_ctx)
        return;
    for (i = 0; i < JS_WS_MAXCONN; i++)
        if (g_ws_conns[i].used && g_ws_conns[i].id == id &&
            g_ws_conns[i].state != 3)
            break;
    if (i >= JS_WS_MAXCONN)
        return;
    job.idx = i;
    job.ev = ev;
    job.code = code;
    job.data = 0;
    job.dlen = 0;
    if (ev == 1 && data && dlen > 0) {
        job.data = (char *)malloc((size_t)dlen + 1);
        if (job.data) {
            memcpy(job.data, data, (size_t)dlen);
            job.data[dlen] = 0;
            job.dlen = dlen;
        }
    }
    js_invoke((void *)js_ws_dispatch, &job,
              (void *)(g_js_stack + (1 << 20)));
    if (job.data)
        free(job.data);
}

static void js_ws_reset_conns(void)
{
    int i, k;
    for (i = 0; i < JS_WS_MAXCONN; i++) {
        struct js_ws_conn *w = &g_ws_conns[i];
        if (!w->used)
            continue;
        while (w->sq_count > 0) {
            free(w->sq[w->sq_head].data);
            w->sq_head =
                (w->sq_head + 1) % JS_WS_MAXSEND;
            w->sq_count--;
        }
        for (k = 0; k < w->nlst; k++)
            JS_FreeValue(g_ctx, w->lst[k].fn);
        if (w->has_self)
            JS_FreeValue(g_ctx, w->self);
        memset(w, 0, sizeof *w);
    }
}

/* ---------- location / document ---------- */
static JSValue js_loc_get(JSContext *ctx, JSValueConst this_val)
{
    (void)this_val;
    return JS_NewString(ctx, g_js_url);
}

static JSValue js_loc_set(JSContext *ctx, JSValueConst this_val,
                          JSValueConst arg)
{
    const char *s = JS_ToCString(ctx, arg);
    (void)this_val;
    if (s) {
        char mbuf[JS_URL_MAX + 16];
        js_scopy(g_js_nav, s, JS_URL_MAX);
        g_js_nav_set = 1;
        snprintf(mbuf, sizeof(mbuf), "nav url=%s", s);
        js_host_marker(mbuf);
        JS_FreeCString(ctx, s);
    }
    return JS_UNDEFINED;
}

static JSValue js_doc_title_get(JSContext *ctx, JSValueConst this_val)
{
    (void)this_val;
    return JS_NewString(ctx, g_js_title);
}

/* JS-S4: navigator + window environment. The userAgent
   self-reports this browser (no borrowed engine tokens
   beyond the conventional Mozilla/5.0 prefix);
   hardwareConcurrency is the DTB CPU count read at page
   start; onLine is read live from the network state on
   every access. innerWidth/innerHeight are the web
   viewport the layout uses (WEB_TEXTW x the WEB_TOP..
   WEB_BOT span); devicePixelRatio is 1 - the framebuffer
   is presented 1:1, stated. */
static JSValue js_nav_online(JSContext *ctx,
                             JSValueConst this_val)
{
    (void)this_val;
    return JS_NewBool(ctx, js_host_online());
}
static JSValue js_win_iw(JSContext *ctx,
                         JSValueConst this_val)
{
    (void)this_val;
    return JS_NewInt32(ctx, js_host_view_w());
}
static JSValue js_win_ih(JSContext *ctx,
                         JSValueConst this_val)
{
    (void)this_val;
    return JS_NewInt32(ctx, js_host_view_h());
}

static void js_install_globals(JSContext *ctx)
{
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue console = JS_NewObject(ctx);
    JSValue loc = JS_NewObject(ctx);
    JSValue doc = JS_NewObject(ctx);
    JSAtom at;

    JS_SetPropertyStr(ctx, console, "log",
                      JS_NewCFunction2(ctx, js_console_fn, "log", 1,
                                       JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(ctx, console, "warn",
                      JS_NewCFunction2(ctx, js_console_fn, "warn", 1,
                                       JS_CFUNC_generic_magic, 1));
    JS_SetPropertyStr(ctx, console, "error",
                      JS_NewCFunction2(ctx, js_console_fn, "error", 1,
                                       JS_CFUNC_generic_magic, 2));
    JS_SetPropertyStr(ctx, glob, "console", console);

    JS_SetPropertyStr(ctx, glob, "setTimeout",
                      JS_NewCFunction2(ctx, js_timer_fn, "setTimeout",
                                       2, JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(ctx, glob, "setInterval",
                      JS_NewCFunction2(ctx, js_timer_fn, "setInterval",
                                       2, JS_CFUNC_generic_magic, 1));
    JS_SetPropertyStr(ctx, glob, "clearTimeout",
                      JS_NewCFunction2(ctx, js_clear_fn, "clearTimeout",
                                       1, JS_CFUNC_generic, 0));
    JS_SetPropertyStr(ctx, glob, "clearInterval",
                      JS_NewCFunction2(ctx, js_clear_fn, "clearInterval",
                                       1, JS_CFUNC_generic, 0));

    at = JS_NewAtom(ctx, "href");
    JS_DefinePropertyGetSet(ctx, loc, at,
                            JS_NewCFunction2(ctx, (JSCFunction *)js_loc_get,
                                             "get href", 0,
                                             JS_CFUNC_getter, 0),
                            JS_NewCFunction2(ctx, (JSCFunction *)js_loc_set,
                                             "set href", 1,
                                             JS_CFUNC_setter, 0),
                            JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
    JS_SetPropertyStr(ctx, glob, "location", loc);

    at = JS_NewAtom(ctx, "title");
    JS_DefinePropertyGetSet(ctx, doc, at,
                            JS_NewCFunction2(ctx,
                                             (JSCFunction *)js_doc_title_get,
                                             "get title", 0,
                                             JS_CFUNC_getter, 0),
                            JS_UNDEFINED,
                            JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
    JS_SetPropertyStr(ctx, doc, "getElementById",
                      JS_NewCFunction2(ctx, js_doc_byid,
                                       "getElementById", 1,
                                       JS_CFUNC_generic, 0));
    JS_SetPropertyStr(ctx, doc, "querySelector",
                      JS_NewCFunction2(ctx, js_doc_qs,
                                       "querySelector", 1,
                                       JS_CFUNC_generic, 0));
    JS_SetPropertyStr(ctx, doc, "querySelectorAll",
                      JS_NewCFunction2(ctx, js_doc_qsa,
                                       "querySelectorAll", 1,
                                       JS_CFUNC_generic, 0));
    JS_SetPropertyStr(ctx, doc, "createElement",
                      JS_NewCFunction2(ctx, js_doc_create,
                                       "createElement", 1,
                                       JS_CFUNC_generic, 0));
    at = JS_NewAtom(ctx, "body");
    JS_DefinePropertyGetSet(ctx, doc, at,
                            JS_NewCFunction2(ctx,
                                             (JSCFunction *)js_doc_body_get,
                                             "get body", 0,
                                             JS_CFUNC_getter, 0),
                            JS_UNDEFINED,
                            JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
    at = JS_NewAtom(ctx, "documentElement");
    JS_DefinePropertyGetSet(ctx, doc, at,
                            JS_NewCFunction2(ctx,
                                             (JSCFunction *)js_doc_root_get,
                                             "get documentElement",
                                             0, JS_CFUNC_getter,
                                             0),
                            JS_UNDEFINED,
                            JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
    JS_SetPropertyStr(ctx, glob, "document", doc);

    JS_SetPropertyStr(ctx, glob, "window", JS_DupValue(ctx, glob));

    /* JS-S4: navigator + window environment (subset
       stated at js_nav_online above) */
    {
        JSValue nav = JS_NewObject(ctx);
        JSValue langs = JS_NewArray(ctx);
        JS_SetPropertyStr(
            ctx, nav, "userAgent",
            JS_NewString(ctx, "Mozilla/5.0 (compatible; "
                              "AlexPhoneOS/1.0; ARM64) "
                              "AlexBrowser/1.0"));
        JS_SetPropertyStr(ctx, nav, "language",
                          JS_NewString(ctx, "zh-CN"));
        JS_SetPropertyUint32(ctx, langs, 0,
                             JS_NewString(ctx, "zh-CN"));
        JS_SetPropertyUint32(ctx, langs, 1,
                             JS_NewString(ctx, "zh"));
        JS_SetPropertyStr(ctx, nav, "languages", langs);
        JS_SetPropertyStr(ctx, nav, "platform",
                          JS_NewString(ctx, "ARM64"));
        JS_SetPropertyStr(ctx, nav, "hardwareConcurrency",
                          JS_NewInt32(ctx, js_host_cores()));
        at = JS_NewAtom(ctx, "onLine");
        JS_DefinePropertyGetSet(
            ctx, nav, at,
            JS_NewCFunction2(ctx, (JSCFunction *)js_nav_online,
                             "get onLine", 0,
                             JS_CFUNC_getter, 0),
            JS_UNDEFINED,
            JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        JS_FreeAtom(ctx, at);
        JS_SetPropertyStr(ctx, glob, "navigator", nav);
    }
    at = JS_NewAtom(ctx, "innerWidth");
    JS_DefinePropertyGetSet(
        ctx, glob, at,
        JS_NewCFunction2(ctx, (JSCFunction *)js_win_iw,
                         "get innerWidth", 0,
                         JS_CFUNC_getter, 0),
        JS_NewCFunction2(ctx, (JSCFunction *)js_noop_set,
                         "set innerWidth", 1,
                         JS_CFUNC_setter, 0),
        JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
    at = JS_NewAtom(ctx, "innerHeight");
    JS_DefinePropertyGetSet(
        ctx, glob, at,
        JS_NewCFunction2(ctx, (JSCFunction *)js_win_ih,
                         "get innerHeight", 0,
                         JS_CFUNC_getter, 0),
        JS_NewCFunction2(ctx, (JSCFunction *)js_noop_set,
                         "set innerHeight", 1,
                         JS_CFUNC_setter, 0),
        JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
    JS_SetPropertyStr(ctx, glob, "devicePixelRatio",
                      JS_NewInt32(ctx, 1));
    JS_SetPropertyStr(ctx, glob, "getComputedStyle",
                      JS_NewCFunction2(ctx, js_gcs_fn,
                                       "getComputedStyle", 1,
                                       JS_CFUNC_generic, 0));

    /* JS-S3: script networking (subset stated at the
       fetch/XHR section above) */
    JS_SetPropertyStr(ctx, glob, "fetch",
                      JS_NewCFunction2(ctx, js_fetch_fn, "fetch",
                                       2, JS_CFUNC_generic, 0));
    JS_SetPropertyStr(ctx, glob, "XMLHttpRequest",
                      JS_NewCFunction2(ctx, js_xhr_ctor,
                                       "XMLHttpRequest", 0,
                                       JS_CFUNC_constructor,
                                       0));
    /* WS-S1: WebSocket (subset stated at the WS
       section above); the readyState constants ride
       on the constructor, as in browsers */
    {
        JSValue ctor = JS_NewCFunction2(
            ctx, js_ws_ctor, "WebSocket", 1,
            JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "CONNECTING",
                          JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, ctor, "OPEN",
                          JS_NewInt32(ctx, 1));
        JS_SetPropertyStr(ctx, ctor, "CLOSING",
                          JS_NewInt32(ctx, 2));
        JS_SetPropertyStr(ctx, ctor, "CLOSED",
                          JS_NewInt32(ctx, 3));
        JS_SetPropertyStr(ctx, glob, "WebSocket", ctor);
    }
    JS_FreeValue(ctx, glob);
}

/* ---------- page lifecycle ---------- */
void js_end_page(void)
{
    int i;
    /* JS-S3: abort the ui.c network engine first (no
       delivery may land in a dying page), then release
       the request records while the context still lives */
    js_host_net_reset();
    js_host_ws_reset();
    if (g_ctx) {
        js_net_reset_reqs();
        js_ws_reset_conns();
    }
    if (g_ctx) {
        for (i = 0; i < g_nlisteners; i++)
            JS_FreeValue(g_ctx, g_listeners[i].fn);
        g_nlisteners = 0;
        for (i = 0; i < JS_DOM_MAXNODES; i++) {
            if (g_el_filled[i]) {
                JS_FreeValue(g_ctx, g_el_cache[i]);
                g_el_filled[i] = 0;
            }
            if (g_st_filled[i]) {
                JS_FreeValue(g_ctx, g_st_cache[i]);
                g_st_filled[i] = 0;
            }
            if (g_cl_filled[i]) {
                JS_FreeValue(g_ctx, g_cl_cache[i]);
                g_cl_filled[i] = 0;
            }
            if (g_ds_filled[i]) {
                JS_FreeValue(g_ctx, g_ds_cache[i]);
                g_ds_filled[i] = 0;
            }
            if (g_cs_filled[i]) {
                JS_FreeValue(g_ctx, g_cs_cache[i]);
                g_cs_filled[i] = 0;
            }
        }
        for (i = 0; i < JS_MAX_TIMERS; i++) {
            if (g_timers[i].active) {
                JS_FreeValue(g_ctx, g_timers[i].fn);
                g_timers[i].active = 0;
            }
        }
        JS_FreeContext(g_ctx);
        g_ctx = 0;
    }
    if (g_rt) {
        JS_FreeRuntime(g_rt);
        g_rt = 0;
    }
    g_js_nav_set = 0;
    g_js_deadline = 0;
    g_timer_seq = 1;
}

void js_begin_page(const char *url, const char *title)
{
    char mbuf[JS_URL_MAX + 16];
    js_end_page();
    js_scopy(g_js_url, url ? url : "", JS_URL_MAX);
    js_scopy(g_js_title, title ? title : "", (int)sizeof(g_js_title));
    g_rt = JS_NewRuntime();
    if (!g_rt) {
        js_host_marker("runtime fail");
        return;
    }
    JS_SetMemoryLimit(g_rt, 16u << 20);
    JS_SetMaxStackSize(g_rt, 512u << 10);
    JS_SetInterruptHandler(g_rt, js_interrupt, 0);
    g_ctx = JS_NewContext(g_rt);
    if (!g_ctx) {
        js_host_marker("context fail");
        js_end_page();
        return;
    }
    js_install_globals(g_ctx);
    js_dom_install_classes(g_ctx);
    js_net_install_classes(g_ctx);
    js_ws_install_class(g_ctx);
    snprintf(mbuf, sizeof(mbuf), "begin url=%s", g_js_url);
    js_host_marker(mbuf);
}

/* ---------- eval (runs on the JS stack) ---------- */
struct js_eval_job {
    const char *src;
    int len;
    const char *name;
    int ok;
};
static void js_eval_body(void *arg)
{
    struct js_eval_job *j = (struct js_eval_job *)arg;
    JSValue v;
    g_js_interrupted = 0;
    g_js_deadline = js_host_millis() + JS_EVAL_BUDGET_MS;
    v = JS_Eval(g_ctx, j->src, (size_t)j->len, j->name,
                JS_EVAL_TYPE_GLOBAL);
    g_js_deadline = 0;
    if (JS_IsException(v)) {
        js_report_exception(g_ctx);
        j->ok = 0;
    } else {
        j->ok = 1;
    }
    JS_FreeValue(g_ctx, v);
    if (j->ok)
        js_drain_jobs();
    js_host_after_burst();
}

void js_eval_script(const char *src, int len, const char *name)
{
    struct js_eval_job job;
    char mbuf[JS_URL_MAX + 32];
    char *copy = 0;
    if (!g_ctx)
        return;
    /* The source is copied into the JS arena and NUL-
       terminated before the eval: the parser gets a
       private buffer owned by the engine side. Eval'ing
       directly from the web script pool (a shared UI
       buffer) proved flaky in testing - short scripts
       intermittently mis-parsed with phantom SyntaxErrors
       while the identical bytes from a private copy ran
       clean; the copy is the stable, owned form. */
    {
        int k;
        copy = (char *)malloc((size_t)len + 1);
        if (copy) {
            for (k = 0; k < len; k++)
                copy[k] = src[k];
            copy[len] = 0;
            src = copy;
        }
    }
    job.src = src;
    job.len = len;
    job.name = name;
    job.ok = 0;
    js_invoke((void *)js_eval_body, &job,
              (void *)(g_js_stack + (1 << 20)));
    if (copy)
        free(copy);
    snprintf(mbuf, sizeof(mbuf), "eval name=%s %s", name,
             job.ok ? "ok" : "err");
    js_host_marker(mbuf);
}

/* ---------- timer pump (runs callbacks on the JS stack) ---------- */
struct js_call_job {
    JSValue fn;
};
static void js_call_body(void *arg)
{
    struct js_call_job *j = (struct js_call_job *)arg;
    JSValue r;
    g_js_interrupted = 0;
    g_js_deadline = js_host_millis() + JS_TIMER_BUDGET_MS;
    r = JS_Call(g_ctx, j->fn, JS_UNDEFINED, 0, 0);
    g_js_deadline = 0;
    if (JS_IsException(r))
        js_report_exception(g_ctx);
    JS_FreeValue(g_ctx, r);
    js_drain_jobs();
    js_host_after_burst();
}

void js_tick(void)
{
    int fired = 0, i;
    if (!g_ctx)
        return;
    for (i = 0; i < JS_MAX_TIMERS && fired < 16; i++) {
        struct js_timer *t = &g_timers[i];
        struct js_call_job job;
        if (!t->active || t->due > js_host_millis())
            continue;
        job.fn = JS_DupValue(g_ctx, t->fn);
        if (t->interval > 0) {
            t->due = js_host_millis() + (u64)t->interval;
        } else {
            JS_FreeValue(g_ctx, t->fn);
            t->active = 0;
        }
        js_invoke((void *)js_call_body, &job,
                  (void *)(g_js_stack + (1 << 20)));
        JS_FreeValue(g_ctx, job.fn);
        fired++;
        if (g_js_nav_set)
            return; /* ui.c tears the page down next */
    }
}

/* take a pending location navigation, if any; the caller
 * resolves it against the page URL */
int js_take_nav(char *out, int cap)
{
    if (!g_js_nav_set)
        return 0;
    js_scopy(out, g_js_nav, cap);
    g_js_nav_set = 0;
    return 1;
}
