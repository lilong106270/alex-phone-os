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
#include "pna.h" /* PNA-S1 */
#include "fetchmeta.h" /* FETCHMETA-S1 */

extern void *malloc(size_t); /* CANVAS-S2: was implicit */

typedef uint64_t u64;

extern void js_host_marker(const char *text);
extern void js_host_console(int kind, const char *text);
extern u64 js_host_millis(void);
extern void js_invoke(void *fn, void *arg, void *stack_top);
/* SW-S1 page-side surface (defined below) */
static void js_sw_install_classes(JSContext *ctx);
static void js_sw_install_globals(JSContext *ctx,
                                  JSValue glob, JSValue nav);
static void js_sw_end_page(void);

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

/* VORBIS-S1: every burst runs on g_js_stack, but the
   runtime is created on the UI/boot stack, so
   QuickJS captured that stack top at JS_NewRuntime
   and its stack_limit (top - 512 KiB) sat wherever
   the boot stack happened to be. That only worked
   while the two stacks were within 512 KiB of each
   other; growing BSS (the Vorbis pools) moved the
   boot stack away and every eval died with a
   phantom SyntaxError stack overflow. Re-anchor
   the stack top on the JS stack at each burst. */
static void js_reanchor_stack(void)
{
    if (g_rt)
        JS_UpdateStackTop(g_rt);
}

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
extern int observer_microtask(void); /* OBSERVER-S1 */
static void js_drain_jobs(void)
{
    int i, round;
    /* OBSERVER-S1: MutationObserver delivery is a
       microtask - after the promise queue empties,
       deliver mutation records; callbacks may queue
       more jobs/mutations, so loop (bounded) */
    /* one job per round, mutation delivery between
       jobs: a mutation made inside a job queues its
       delivery microtask ahead of promise jobs queued
       after the mutation, so draining every job first
       would invert the order (stated approximation of
       the queue order) */
    for (round = 0; round < 2048; round++) {
        JSContext *c = 0;
        int m = observer_microtask();
        int r = JS_ExecutePendingJob(g_rt, &c);
        if (r < 0 && c)
            js_report_exception(c);
        if (!m && r == 0)
            break;
    }
    (void)i;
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
    int frame;    /* RESIDUAL-S2: registering frame
                     (-1 = top page); fills the old
                     padding, size unchanged */
    u64 due;      /* monotonic ms */
    JSValue fn;
};
extern int iframe_cur_frame(void);
extern int iframe_set_cur_frame(int idx);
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
    g_timers[i].frame = iframe_cur_frame();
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
/* SRI-S1: Client Hints identity (sri.c) */
extern void sri_install_uadata(JSContext *ctx,
                               JSValue nav,
                               const char *url);
extern int dom_by_id(const char *id);
extern int dom_query_all(const char *sel, int scope,
                         int *out, int cap);
extern int dom_parent(int n);
/* SHADOW-S1: Shadow DOM + Custom Elements (shadow.c)
   and the ui.c shadow engine */
extern void shadow_install(JSContext *ctx, JSRuntime *rt,
                           JSValue glob);
extern void shadow_tick(void);
extern void shadow_end_page(void);
extern void *shadow_live_table(int *size);
/* OBSERVER-S1: Intersection/Resize/Mutation Observer
   (observer.c) and the ui.c geometry/scroll bridge */
extern void observer_install(JSContext *ctx,
                             JSRuntime *rt, JSValue glob);
extern void observer_tick(void);
extern void observer_end_page(void);
extern void *observer_live_table(int *size);
/* PERF-S1: Performance API subset (perf.c) */
extern void perf_install(JSContext *ctx, JSRuntime *rt,
                         JSValue glob, const char *page_url);
extern void perf_tick(void);
extern void perf_end_page(void);
extern void *perf_live_table(int *size);
extern void perf_resource(const char *url,
                          const char *initiator,
                          unsigned long long start_ms,
                          unsigned long long end_ms,
                          unsigned long long head_ms,
                          int status, long body_bytes,
                          long hdr_bytes);
extern void perf_longtask(unsigned long long start_ms,
                          unsigned long long dur_ms);
/* A11Y-S1: accessibility / ARIA subset (a11y.c) plus
   the ui.c focus host bridge */
extern void a11y_install(JSContext *ctx, JSValue glob);
extern void a11y_tick(void);
extern void a11y_end_page(void);
extern void *a11y_live_table(int *size);
extern JSValue a11y_el_get(JSContext *ctx,
                           JSValueConst this_val,
                           int magic);
extern JSValue a11y_el_set(JSContext *ctx,
                           JSValueConst this_val,
                           JSValueConst val, int magic);
extern void a11y_focus_changed(int node, int via);
extern void a11y_host_focus_set(int node, int via);
extern int a11y_focusable(int node, int sequential);
/* INPUT-S1: Pointer/Touch/Mouse/Wheel subset (input.c) */
struct js_input_ev {
    int x, y;
    int buttons;
    int button;
    int detail;
    int related;
    int dx, dy;
    int mvx, mvy;
    int ptype;
    int pts[4][4];
    int npts;
    int changed;
    int active;
};
extern void input_install(JSContext *ctx, JSValue glob,
                          JSValue nav);
extern void input_tick(void);
extern void input_end_page(void);
extern void *input_live_table(int *size);
extern void input_decorate(JSContext *ctx, JSValue ev,
                           int type,
                           const struct js_input_ev *in,
                           int target_node);
extern JSValue input_el_set_capture(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv);
extern JSValue input_el_release_capture(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv);
extern JSValue input_el_has_capture(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv);
/* SEL-S1: Selection/Range + editing (sel.c) */
extern void sel_install(JSContext *ctx, JSRuntime *rt,
                        JSValue glob, const char *url);
extern void sel_tick(void);
extern void sel_end_page(void);
extern void *sel_live_table(int *size);
/* IFRAME-S1: iframe + postMessage (iframe.c) */
extern void iframe_install(JSContext *ctx, JSRuntime *rt,
                           JSValue glob, const char *url);
extern void iframe_tick(void);
extern void iframe_end_page(void);
extern void *iframe_live_table(int *size);
extern JSValue iframe_content_window(JSContext *ctx,
                                     int host);
extern JSValue iframe_content_document(JSContext *ctx,
                                       int host);
extern JSValue iframe_sandbox_list(JSContext *ctx,
                                   int host);
extern void iframe_src_changed(int host);
extern void iframe_dispatch_enter(int node);
extern void iframe_dispatch_exit(void);
/* ORIGIN-S1 (iframe.c / ui.c) */
extern void iframe_current_origin(char *out, int cap);
extern void iframe_page_origin(char *out, int cap);
extern const char *iframe_page_domain_get(void);
extern int iframe_page_domain_set(const char *val);
extern int js_host_cookie_get(const char *url, char *out,
                              int cap);
extern void js_host_cookie_set(const char *url,
                               const char *val);
/* CSP-S1: Content Security Policy subset (csp.c) */
extern void csp_install(JSContext *ctx, JSRuntime *rt,
                        JSValue glob, const char *url);
extern void csp_tick(void);
extern void csp_end_page(void);
extern void *csp_live_table(int *size);
extern int csp_allow_url(int dir, const char *url);
extern int csp_allow_inline_handler(const char *text,
                                    int len); /* CSP-S2 */
#define CSPD_CONNECT_JS 4
/* TT-S1: Trusted Types + Sanitizer subset (tt.c) */
extern void tt_install(JSContext *ctx, JSRuntime *rt,
                       JSValue glob, const char *url);
/* COOPCOEP-S1: cross-origin isolation (coopcoep.c) */
extern void coop_install(JSContext *ctx, JSRuntime *rt,
                         JSValue glob, const char *url);
extern void coop_tick(void);
extern void coop_end_page(void);
extern void *coop_live_table(int *size);
extern int coop_subresource_allow(const char *kind,
                                  const char *url,
                                  const char *hdrs,
                                  int hlen);
extern int coop_credentialless(void);
extern int coop_url_cross_origin(const char *url);
/* PERMPOL-S1: Permissions Policy (permpol.c) */
extern void pp_install(JSContext *ctx, JSRuntime *rt,
                       JSValue glob, const char *url);
extern void pp_end_page(void);
extern void *pp_live_table(int *size);
extern int pp_allows(const char *feature);
extern JSValue pp_make_obj(JSContext *ctx, int magic);
extern int iframe_ensure_loaded(int host);
extern void tt_end_page(void);
extern void *tt_live_table(int *size);
extern JSValue tt_unwrap_html(JSContext *ctx,
                              JSValueConst arg,
                              const char *sink);
extern JSValue tt_unwrap_script_url(JSContext *ctx,
                                    JSValueConst arg,
                                    const char *sink);
#define CSPD_WORKER_JS 9
extern int frame_is_root(int n);
extern int frame_host_root(int host);
extern int frame_of_node(int n);
extern int sel_is_content_editable(int node);
extern int dom_node_geom(int n, int *x, int *y, int *w,
                         int *h, int *fx);
extern int dom_host_scroll_y(void);
extern int dom_host_scroll_to(int y);
extern int dom_next_sib(int n);
extern int dom_prev_sib(int n);
extern int dom_text_node_set(int n, const char *text);
extern void shadow_subtree_inserted(int node);
extern int shadow_collect(int node, int include_self,
                          int *out, int cap);
extern void shadow_fire_disconnected(int *nodes, int n);
extern void shadow_attr_changed(int node,
                                const char *name,
                                const char *oldv,
                                const char *newv);
extern JSValue shadow_create_element(JSContext *ctx,
                                     const char *tag,
                                     int *handled);
extern JSValue shadow_attach_el(JSContext *ctx, int node,
                                JSValueConst opts);
extern JSValue shadow_root_get_el(JSContext *ctx,
                                  int node);
extern JSValue shadow_root_wrap(int root);
extern JSValue shadow_get_root_node_el(JSContext *ctx,
                                       int node);
extern JSValue shadow_assigned_slot_el(JSContext *ctx,
                                       int node);
extern JSValue shadow_assigned_nodes_el(JSContext *ctx,
                                        int node,
                                        JSValueConst opts,
                                        int elems_only);
extern int shadow_is_root(int n);
extern int shadow_host_root(int host);
extern int dom_root_of(int n);
extern int dom_is_connected(int n);
extern int dom_flat_parent(int n);
extern int dom_retarget(int target, int chain_node);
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
/* POP-S1: top-layer registry in ui.c (kind: 1 auto,
   2 manual, 3 hint, 4 dialog, 5 modal dialog) */
extern int pop_host_state(int node);
extern int pop_host_show(int node, int kind, int invoker);
extern int pop_host_hide(int node);
extern void pop_host_set_ret(int node, const char *val);
extern int pop_host_get_ret(int node, char *out, int cap);
extern int pop_host_count(void);
extern int pop_host_entry(int i, int *node, int *kind,
                          int *seq);
extern void dom_note_mutation(void);
static int pop_show(JSContext *ctx, int node, int invoker);
static int pop_hide(JSContext *ctx, int node);
static int pop_is_dialog(int node);
static int pop_kind_attr(int node); /* 0 = no popover attr */
extern int dom_append_child(int parent, int child);
extern int dom_remove_child(int parent, int child);
extern int dom_insert_adjacent(int n, const char *pos,
                               const char *html);
extern int dom_node_field(int n);
/* FILEAPI-S1 host accessors (ui.c) */
extern int dom_field_type(int fi);
extern int dom_field_files(int fi, int idx, char *out,
                           int cap);
static JSValue fa_make_filelist(JSContext *ctx,
                                JSValue *files, int n);
static JSValue fa_file_for_path(JSContext *ctx,
                                const char *path);
int js_on_js_stack(void);
static void js_dispatch_event_obj(JSContext *ctx,
                                  int node,
                                  const char *type,
                                  JSValue ev);
static void fa_event_decorate(JSContext *ctx, JSValue ev);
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
/* HOUDINI-S1 forward (defined in houdini.c) */
extern JSValue houdini_computed_map(JSContext *ctx,
                                    int node);
extern JSValue houdini_attribute_map(JSContext *ctx,
                                     int node);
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
    int type; /* 0 = click, 1 = change (FORMS-S2),
                 2..7 = media events (MEDIA-S1);
                 -1 = custom name in cname (SHADOW-S1) */
    char cname[24];
    JSValue fn;
};
static struct js_listener g_listeners[JS_MAX_LISTENERS];
static int g_nlisteners;
/* the built-in event names, index = listener type.
   SHADOW-S1 adds slotchange (34); any other name is
   a custom event and registers by name. */
static const char *js_event_names[] = {
    "click", "change", "loadedmetadata", "play",
    "pause", "ended", "timeupdate", "error",
    "ratechange", "waiting", "canplay", "progress",
    "loadeddata", "fullscreenchange",
    "enterpictureinpicture", "leavepictureinpicture",
    /* ANIMAPI-S1: 16..22 */
    "animationstart", "animationiteration",
    "animationend", "transitionrun", "transitionstart",
    "transitionend", "transitioncancel",
    /* FILEAPI-S1: 23..29 drag and drop */
    "dragstart", "drag", "dragenter", "dragover",
    "dragleave", "drop", "dragend",
    /* POP-S1: 30..33 */
    "beforetoggle", "toggle", "close", "cancel",
    /* SHADOW-S1: 34 */
    "slotchange",
    /* A11Y-S1: 35..40 focus + keyboard */
    "focus", "blur", "focusin", "focusout",
    "keydown", "keyup",
    /* INPUT-S1: 41..64 pointer/touch/mouse/wheel */
    "pointerdown", "pointerup", "pointermove",
    "pointercancel", "pointerover", "pointerout",
    "pointerenter", "pointerleave", "gotpointercapture",
    "lostpointercapture", "mousedown", "mouseup",
    "mousemove", "mouseover", "mouseout", "mouseenter",
    "mouseleave", "dblclick", "contextmenu", "wheel",
    "touchstart", "touchmove", "touchend", "touchcancel",
    /* SEL-S1: 65..68 selection + editing */
    "selectionchange", "beforeinput", "input",
    "selectstart",
    /* IFRAME-S1: 69..70 frame load + postMessage */
    "load", "message",
    /* CSP-S1: 71 (24 chars - cannot ride cname[24]) */
    "securitypolicyviolation"
};
#define JS_EVENT_NNAMES \
    (int)(sizeof(js_event_names) / \
          sizeof(js_event_names[0]))
static int js_event_type_of(const char *name)
{
    int k;
    for (k = 0; k < JS_EVENT_NNAMES; k++)
        if (strcmp(name, js_event_names[k]) == 0)
            return k;
    return -1;
}
int js_listener_add(int node, const char *type, JSValue fn)
{
    int t;
    if (!g_ctx || node <= 0 ||
        g_nlisteners >= JS_MAX_LISTENERS)
        return 0;
    t = js_event_type_of(type);
    g_listeners[g_nlisteners].node = node;
    g_listeners[g_nlisteners].type = t;
    g_listeners[g_nlisteners].cname[0] = 0;
    if (t < 0) {
        int i = 0;
        while (type[i] && i < 23) {
            g_listeners[g_nlisteners].cname[i] = type[i];
            i++;
        }
        g_listeners[g_nlisteners].cname[i] = 0;
    }
    g_listeners[g_nlisteners].fn =
        JS_DupValue(g_ctx, fn);
    g_nlisteners++;
    /* INPUT-S1: pointer/touch/mouse listeners also need
       hit rectangles (the same registration click uses) */
    if (t == 0 || (t >= 41 && t <= 64))
        dom_set_clickflag(node, 1);
    return 1;
}
int js_listener_remove(int node, const char *type,
                       JSValue fn)
{
    int t = js_event_type_of(type), k, i;
    for (k = 0; k < g_nlisteners; k++) {
        if (g_listeners[k].node != node ||
            g_listeners[k].type != t)
            continue;
        if (t < 0 &&
            strcmp(g_listeners[k].cname, type) != 0)
            continue;
        if (JS_VALUE_GET_OBJ(g_listeners[k].fn) !=
            JS_VALUE_GET_OBJ(fn))
            continue;
        JS_FreeValue(g_ctx, g_listeners[k].fn);
        for (i = k; i + 1 < g_nlisteners; i++)
            g_listeners[i] = g_listeners[i + 1];
        g_nlisteners--;
        if (t == 0 || (t >= 41 && t <= 64)) {
            int any = 0;
            for (i = 0; i < g_nlisteners; i++)
                if (g_listeners[i].node == node &&
                    (g_listeners[i].type == 0 ||
                     (g_listeners[i].type >= 41 &&
                      g_listeners[i].type <= 64)))
                    any = 1;
            if (!any)
                dom_set_clickflag(node, 0);
        }
        return 1;
    }
    return 0;
}

static int js_el_node(JSContext *ctx, JSValueConst this_val)
{
    void *op;
    (void)ctx;
    op = JS_GetOpaque(this_val, g_el_class_id);
    if (!op)
        return -1;
    return (int)(uintptr_t)op - 1;
}
/* CODECS-S1: element node for VideoFrame(canvas) */
int js_element_node(JSContext *ctx, JSValueConst v)
{
    return js_el_node(ctx, v);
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
/* ANIMAPI-S1: anim.c bridges */
extern JSValue anim_el_animate(JSContext *ctx, int node,
                               int argc,
                               JSValueConst *argv);
extern JSValue anim_get_animations(JSContext *ctx, int node,
                                   int subtree);
JSValue js_el_wrap_anim(int node)
{
    return js_el_wrap(node);
}
int js_el_node_anim(JSValueConst v)
{
    return js_el_node(g_ctx, v);
}
/* SHADOW-S1 bridges for shadow.c */
JSValue js_el_wrap_node(int node)
{
    return js_el_wrap(node);
}
int js_el_node_of(JSValueConst v)
{
    return js_el_node(g_ctx, v);
}
JSValue js_el_proto_value(JSContext *ctx)
{
    return JS_GetClassProto(ctx, g_el_class_id);
}
void js_report_exc(JSContext *ctx)
{
    js_report_exception(ctx);
}
/* OBSERVER-S1 bridges for observer.c */
void js_arm_deadline(int ms)
{
    g_js_deadline = js_host_millis() + (u64)ms;
}
void js_clear_deadline(void)
{
    g_js_deadline = 0;
}
/* OBSERVER-S1 geometry/scroll faces (the line-model
   box approximation is stated in ui.c dom_node_geom):
   getBoundingClientRect, offset/client sizes,
   scrollIntoView */
static JSValue js_el_gbcr(JSContext *ctx,
                          JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    int x, y, w, h, fx;
    JSValue o;
    (void)argc; (void)argv;
    if (node < 0)
        return JS_UNDEFINED;
    dom_node_geom(node, &x, &y, &w, &h, &fx);
    if (!fx)
        y -= dom_host_scroll_y();
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "x", JS_NewInt32(ctx, x));
    JS_SetPropertyStr(ctx, o, "y", JS_NewInt32(ctx, y));
    JS_SetPropertyStr(ctx, o, "width",
                      JS_NewInt32(ctx, w));
    JS_SetPropertyStr(ctx, o, "height",
                      JS_NewInt32(ctx, h));
    JS_SetPropertyStr(ctx, o, "top", JS_NewInt32(ctx, y));
    JS_SetPropertyStr(ctx, o, "left",
                      JS_NewInt32(ctx, x));
    JS_SetPropertyStr(ctx, o, "right",
                      JS_NewInt32(ctx, x + w));
    JS_SetPropertyStr(ctx, o, "bottom",
                      JS_NewInt32(ctx, y + h));
    return o;
}
static JSValue js_el_geom_get(JSContext *ctx,
                              JSValueConst this_val,
                              int magic)
{
    int node = js_el_node(ctx, this_val);
    int x, y, w, h, fx;
    if (node < 0)
        return JS_NewInt32(ctx, 0);
    dom_node_geom(node, &x, &y, &w, &h, &fx);
    /* offset* = border box (the geom box), client* =
       same box (padding split not modelled, stated),
       offsetLeft/Top = page coords (offsetParent is
       the initial containing block, stated) */
    switch (magic) {
    case 0: return JS_NewInt32(ctx, w);
    case 1: return JS_NewInt32(ctx, h);
    case 2: return JS_NewInt32(ctx, x);
    case 3: return JS_NewInt32(ctx, y);
    case 4: return JS_NewInt32(ctx, w);
    default: return JS_NewInt32(ctx, h);
    }
}
static JSValue js_el_scroll_into_view(
    JSContext *ctx, JSValueConst this_val,
    int argc, JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    int x, y, w, h, fx, align_top = 1;
    if (node < 0)
        return JS_UNDEFINED;
    if (argc >= 1 && JS_IsBool(argv[0]))
        align_top = JS_ToBool(ctx, argv[0]);
    else if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[0],
                                      "block");
        const char *s = JS_ToCString(ctx, v);
        if (s && (!strcmp(s, "end") ||
                  !strcmp(s, "center") ||
                  !strcmp(s, "nearest")))
            align_top = 0;
        if (s)
            JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, v);
    }
    dom_node_geom(node, &x, &y, &w, &h, &fx);
    if (!fx) {
        int target = align_top
                         ? y
                         : y + h - js_host_view_h();
        dom_host_scroll_to(target);
    }
    return JS_UNDEFINED;
}
/* OBSERVER-S1 node traversal faces (firstChild /
   lastChild / nextSibling / previousSibling /
   nodeName / nodeValue / data; childNodes remains
   unmodelled, stated) */
static JSValue js_el_trav_get(JSContext *ctx,
                              JSValueConst this_val,
                              int magic)
{
    int node = js_el_node(ctx, this_val);
    int r = -1, c;
    if (node < 0)
        return JS_NULL;
    switch (magic) {
    case 0:
        r = dom_child0(node);
        break;
    case 1:
        for (c = dom_child0(node); c >= 0;
             c = dom_next_sib(c))
            r = c;
        break;
    case 2:
        r = dom_next_sib(node);
        break;
    default:
        r = dom_prev_sib(node);
        break;
    }
    return r >= 0 ? js_el_wrap(r) : JS_NULL;
}
static JSValue js_el_nodename_get(JSContext *ctx,
                                  JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    char tag[24];
    int i;
    if (node < 0)
        return JS_NewString(ctx, "");
    dom_tag_name(node, tag, (int)sizeof tag);
    if (!strcmp(tag, "#text"))
        return JS_NewString(ctx, "#text");
    for (i = 0; tag[i]; i++)
        if (tag[i] >= 'a' && tag[i] <= 'z')
            tag[i] = (char)(tag[i] - 'a' + 'A');
    return JS_NewString(ctx, tag);
}
static JSValue js_el_nodevalue_get(JSContext *ctx,
                                   JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    char tag[24], buf[1024];
    if (node < 0)
        return JS_NULL;
    dom_tag_name(node, tag, (int)sizeof tag);
    if (strcmp(tag, "#text"))
        return JS_NULL;
    dom_text_get(node, buf, (int)sizeof buf);
    return JS_NewString(ctx, buf);
}
static JSValue js_el_nodevalue_set(JSContext *ctx,
                                   JSValueConst this_val,
                                   JSValueConst arg)
{
    int node = js_el_node(ctx, this_val);
    const char *s = JS_ToCString(ctx, arg);
    if (node >= 0 && s)
        dom_text_node_set(node, s);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
static JSValue js_el_animate(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    if (node < 0)
        return JS_UNDEFINED;
    return anim_el_animate(ctx, node, argc, argv);
}
static JSValue js_el_get_animations(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    int subtree = 0;
    if (node < 0)
        return JS_NewArray(ctx);
    if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[0],
                                      "subtree");
        subtree = JS_ToBool(ctx, v);
        JS_FreeValue(ctx, v);
    }
    return anim_get_animations(ctx, node, subtree);
}
static JSValue js_doc_get_animations(JSContext *ctx,
                                     JSValueConst this_val,
                                     int argc,
                                     JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return anim_get_animations(ctx, -1, 1);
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
    if (node >= 0 && s) {
        char old[512];
        int had = dom_get_attr(node, name, old,
                               (int)sizeof old) >= 0;
        dom_set_attr(node, name, s);
        /* SHADOW-S1: reflected-attribute writes are
           attribute changes */
        shadow_attr_changed(node, name, had ? old : 0,
                            s);
    }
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
    if (node >= 0 && s) {
        /* SHADOW-S1: replaced children disconnect */
        static int gone[256];
        int ngone = shadow_collect(node, 0, gone, 256);
        dom_text_set(node, s);
        shadow_fire_disconnected(gone, ngone);
    }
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
    /* TT-S1: TrustedHTML sink */
    JSValue unwrapped = tt_unwrap_html(
        ctx, arg, "Element innerHTML");
    const char *s;
    if (JS_IsException(unwrapped))
        return unwrapped;
    s = JS_ToCString(ctx, unwrapped);
    if (node >= 0 && s) {
        /* SHADOW-S1: old children disconnect, new
           children upgrade + connect */
        static int gone[256];
        int ngone = shadow_collect(node, 0, gone, 256);
        int before = dom_node_count(), n, total;
        dom_html_set(node, s);
        shadow_fire_disconnected(gone, ngone);
        total = dom_node_count();
        for (n = before; n < total; n++) {
            char tag[24];
            dom_tag_name(n, tag, (int)sizeof tag);
            if (tag[0] != '#' && dom_parent(n) == node)
                shadow_subtree_inserted(n);
        }
    }
    JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, unwrapped);
    return JS_UNDEFINED;
}
/* TT-S1: outerHTML (getter serializes tag + attrs +
   inner; setter is a TrustedHTML sink replacing the
   node with the parsed fragment) */
static JSValue js_el_outer_html_get(JSContext *ctx,
                                    JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    char tag[24];
    char *buf, *inner;
    JSValue r;
    int off;
    if (node < 0)
        return JS_NewString(ctx, "");
    dom_tag_name(node, tag, (int)sizeof tag);
    if (tag[0] == '#')
        return js_el_html_get(ctx, this_val);
    buf = (char *)malloc(96 * 1024);
    inner = (char *)malloc(96 * 1024);
    if (!buf || !inner) {
        free(buf);
        free(inner);
        return JS_NewString(ctx, "");
    }
    dom_html_get(node, inner, 96 * 1024);
    off = snprintf(buf, 96 * 1024, "<%s", tag);
    {
        char names[32][16];
        int nn = dom_attr_names(node, names, 32), i;
        for (i = 0; i < nn && off < 96 * 1024 - 600;
             i++) {
            char val[512];
            if (dom_get_attr(node, names[i], val,
                             (int)sizeof val) >= 0)
                off += snprintf(buf + off,
                                96 * 1024 - off,
                                " %s=\"%s\"",
                                names[i], val);
        }
    }
    snprintf(buf + off, 96 * 1024 - off, ">%s</%s>",
             inner, tag);
    r = JS_NewString(ctx, buf);
    free(buf);
    free(inner);
    return r;
}
static JSValue js_el_outer_html_set(JSContext *ctx,
                                    JSValueConst this_val,
                                    JSValueConst arg)
{
    int node = js_el_node(ctx, this_val);
    JSValue unwrapped = tt_unwrap_html(
        ctx, arg, "Element outerHTML");
    const char *html;
    int parent;
    if (JS_IsException(unwrapped))
        return unwrapped;
    html = JS_ToCString(ctx, unwrapped);
    if (node >= 0 && html) {
        parent = dom_parent(node);
        if (parent >= 0) {
            static int gone[256];
            int ngone = shadow_collect(node, 1, gone,
                                       256);
            int before = dom_node_count(), n, total;
            dom_insert_adjacent(node, "beforebegin",
                                html);
            dom_remove_child(parent, node);
            shadow_fire_disconnected(gone, ngone);
            total = dom_node_count();
            for (n = before; n < total; n++) {
                char tag[24];
                dom_tag_name(n, tag, (int)sizeof tag);
                if (tag[0] != '#' &&
                    dom_parent(n) == parent)
                    shadow_subtree_inserted(n);
            }
        }
    }
    JS_FreeCString(ctx, html);
    JS_FreeValue(ctx, unwrapped);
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
        if (fi >= 0 && dom_field_type(fi) == 8 && s[0]) {
            /* FILEAPI-S1: a file input's value may only
               be set to the empty string (spec rule) */
            JS_FreeCString(ctx, s);
            return JS_ThrowTypeError(
                ctx, "file input value is read-only");
        }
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
/* CLIP-S1: focus + text selection model (subset).
   focus() records the node; select() selects the whole
   field value; setSelectionRange/selectionStart/End
   track byte offsets into the field value.  The
   execCommand copy/cut/paste subset in clip.c reads
   and replaces through js_sel_info/js_sel_replace.
   Only form fields (dom_node_field) carry a selection;
   other elements focus without one (stated). */
static int g_js_focus_node = -1;
static int g_js_sel0, g_js_sel1;
/* SEL-S1: the field selection record names its node and
   direction (forward/backward/none); offsets are UTF-16
   code units at the JS surface, converted at the field
   value boundary below (the value store is UTF-8). */
static int g_js_sel_node = -1;
static char g_js_sel_dir[10] = "none";
static int js_u16_len(const char *s, int bytes)
{
    int i = 0, u = 0;
    while (i < bytes) {
        unsigned char c = (unsigned char)s[i];
        int l = c < 0x80 ? 1
                : (c & 0xE0) == 0xC0 ? 2
                : (c & 0xF0) == 0xE0 ? 3
                : (c & 0xF8) == 0xF0 ? 4 : 1;
        if (i + l > bytes)
            l = 1;
        u += l == 4 ? 2 : 1;
        i += l;
    }
    return u;
}
static int js_bytes_of_u16(const char *s, int total,
                           int u16)
{
    int i = 0, u = 0;
    while (i < total && u < u16) {
        unsigned char c = (unsigned char)s[i];
        int l = c < 0x80 ? 1
                : (c & 0xE0) == 0xC0 ? 2
                : (c & 0xF0) == 0xE0 ? 3
                : (c & 0xF8) == 0xF0 ? 4 : 1;
        if (i + l > total)
            l = 1;
        u += l == 4 ? 2 : 1;
        i += l;
    }
    return i;
}
static int js_field_value_of(int node, char *buf, int cap)
{
    int fi = node >= 0 ? dom_node_field(node) : -1;
    if (fi < 0)
        return -1;
    return dom_field_value(fi, buf, cap);
}
int js_sel_info(char *buf, int cap, int *sel0, int *sel1)
{
    int n = js_field_value_of(g_js_focus_node, buf, cap);
    if (n < 0)
        return 0;
    /* byte offsets for the clipboard path */
    *sel0 = js_bytes_of_u16(buf, n, g_js_sel0);
    *sel1 = js_bytes_of_u16(buf, n, g_js_sel1);
    if (*sel0 < 0)
        *sel0 = 0;
    if (*sel1 > n)
        *sel1 = n;
    if (*sel1 < *sel0)
        *sel1 = *sel0;
    return 1;
}
int js_sel_replace(const char *text)
{
    static char buf[8192];
    static char out[8192];
    int n = js_field_value_of(g_js_focus_node, buf,
                              (int)sizeof buf);
    int fi, s0, s1, tl, o = 0, i;
    if (n < 0 || !text)
        return 0;
    fi = dom_node_field(g_js_focus_node);
    s0 = js_bytes_of_u16(buf, n,
                         g_js_sel0 < 0 ? 0 : g_js_sel0);
    s1 = js_bytes_of_u16(buf, n, g_js_sel1);
    if (s1 < s0)
        s1 = s0;
    tl = (int)strlen(text);
    if (s0 + tl + (n - s1) >= (int)sizeof out)
        return 0;
    for (i = 0; i < s0; i++)
        out[o++] = buf[i];
    for (i = 0; i < tl; i++)
        out[o++] = text[i];
    for (i = s1; i < n; i++)
        out[o++] = buf[i];
    out[o] = 0;
    dom_field_set_value(fi, out);
    g_js_sel_node = g_js_focus_node;
    g_js_sel0 = g_js_sel1 =
        js_u16_len(out, s0 + tl);
    return 1;
}
int js_sel_select_all(void)
{
    static char buf[8192];
    int n = js_field_value_of(g_js_focus_node, buf,
                              (int)sizeof buf);
    if (n < 0)
        return 0;
    g_js_sel_node = g_js_focus_node;
    g_js_sel0 = 0;
    g_js_sel1 = js_u16_len(buf, n);
    return 1;
}
/* A11Y-S1: the one focus model. via: 0 script,
   1 tap, 2 keyboard. Defined with the event dispatch
   machinery below; every focus change in the system
   (element.focus()/blur(), tap, Tab navigation, the
   a11y panel) goes through it so activeElement, the
   :focus/:focus-visible state, focus events and the
   reader announcement can never disagree. */
int js_focus_set(int node, int via);
int js_focus_node(void);
static JSValue js_el_focus(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    (void)argc; (void)argv;
    js_focus_set(js_el_node(ctx, this_val), 0);
    g_js_sel_node = js_el_node(ctx, this_val);
    g_js_sel0 = g_js_sel1 = 0;
    return JS_UNDEFINED;
}
static JSValue js_el_blur(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    (void)argc; (void)argv;
    if (js_el_node(ctx, this_val) == g_js_focus_node)
        js_focus_set(-1, 0);
    return JS_UNDEFINED;
}
static JSValue js_el_select(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    (void)argc; (void)argv;
    js_focus_set(js_el_node(ctx, this_val), 0);
    js_sel_select_all();
    return JS_UNDEFINED;
}
static int js_field_supports_sel(int node)
{
    char tag[24], ty[32];
    if (node < 0)
        return 0;
    dom_tag_name(node, tag, (int)sizeof tag);
    if (!strcmp(tag, "textarea"))
        return 1;
    if (strcmp(tag, "input"))
        return 0;
    ty[0] = 0;
    dom_get_attr(node, "type", ty, (int)sizeof ty);
    return !ty[0] || !strcmp(ty, "text") ||
           !strcmp(ty, "search") || !strcmp(ty, "tel") ||
           !strcmp(ty, "url") || !strcmp(ty, "password") ||
           !strcmp(ty, "email");
}
static JSValue js_el_set_sel_range(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    int32_t a = 0, b = 0;
    static char buf[8192];
    int n;
    if (!js_field_supports_sel(node))
        return JS_ThrowTypeError(
            ctx, "setSelectionRange: not a text field");
    js_focus_set(node, 0);
    if (argc > 0)
        JS_ToInt32(ctx, &a, argv[0]);
    if (argc > 1)
        JS_ToInt32(ctx, &b, argv[1]);
    n = js_field_value_of(node, buf, (int)sizeof buf);
    if (n >= 0) {
        int len = js_u16_len(buf, n);
        if (a < 0) a = 0;
        if (b < 0) b = 0;
        if (a > len) a = len;
        if (b > len) b = len;
        if (b < a) b = a;
    }
    g_js_sel_node = node;
    g_js_sel0 = a;
    g_js_sel1 = b;
    js_scopy(g_js_sel_dir, "none",
             (int)sizeof g_js_sel_dir);
    if (argc > 2) {
        const char *d = JS_ToCString(ctx, argv[2]);
        if (d && (!strcmp(d, "forward") ||
                  !strcmp(d, "backward")))
            js_scopy(g_js_sel_dir, d,
                     (int)sizeof g_js_sel_dir);
        if (d)
            JS_FreeCString(ctx, d);
    }
    return JS_UNDEFINED;
}
static JSValue js_el_sel_start_get(JSContext *ctx,
                                   JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    if (!js_field_supports_sel(node))
        return JS_NULL;
    return JS_NewInt32(
        ctx, node == g_js_sel_node ? g_js_sel0 : 0);
}
static JSValue js_el_sel_end_get(JSContext *ctx,
                                 JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    if (!js_field_supports_sel(node))
        return JS_NULL;
    return JS_NewInt32(
        ctx, node == g_js_sel_node ? g_js_sel1 : 0);
}
static JSValue js_el_sel_start_set(JSContext *ctx,
                                   JSValueConst this_val,
                                   JSValueConst arg)
{
    int node = js_el_node(ctx, this_val);
    int32_t v = 0;
    JSValueConst a2[2];
    if (!js_field_supports_sel(node))
        return JS_UNDEFINED;
    JS_ToInt32(ctx, &v, arg);
    a2[0] = JS_NewInt32(ctx, v);
    a2[1] = JS_NewInt32(
        ctx, v > g_js_sel1 ? v : g_js_sel1);
    js_el_set_sel_range(ctx, this_val, 2, a2);
    JS_FreeValue(ctx, a2[0]);
    JS_FreeValue(ctx, a2[1]);
    return JS_UNDEFINED;
}
static JSValue js_el_sel_end_set(JSContext *ctx,
                                 JSValueConst this_val,
                                 JSValueConst arg)
{
    int node = js_el_node(ctx, this_val);
    int32_t v = 0;
    JSValueConst a2[2];
    if (!js_field_supports_sel(node))
        return JS_UNDEFINED;
    JS_ToInt32(ctx, &v, arg);
    a2[0] = JS_NewInt32(ctx, g_js_sel0);
    a2[1] = JS_NewInt32(ctx, v);
    js_el_set_sel_range(ctx, this_val, 2, a2);
    JS_FreeValue(ctx, a2[0]);
    JS_FreeValue(ctx, a2[1]);
    return JS_UNDEFINED;
}
static JSValue js_el_sel_dir_get(JSContext *ctx,
                                 JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    if (!js_field_supports_sel(node))
        return JS_NULL;
    return JS_NewString(ctx, g_js_sel_dir);
}
static JSValue js_el_set_range_text(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    /* setRangeText(replacement[, start, end[, mode]]):
       mode select / start / end / preserve (subset) */
    int node = js_el_node(ctx, this_val);
    const char *rep, *mode = "preserve";
    static char buf[8192];
    static char out[8192];
    int n, fi, s0, s1, rl, o = 0;
    int32_t a = -1, b = -1;
    if (!js_field_supports_sel(node) || argc < 1)
        return JS_UNDEFINED;
    rep = JS_ToCString(ctx, argv[0]);
    if (!rep)
        return JS_EXCEPTION;
    js_focus_set(node, 0);
    n = js_field_value_of(node, buf, (int)sizeof buf);
    fi = dom_node_field(node);
    if (n < 0 || fi < 0) {
        JS_FreeCString(ctx, rep);
        return JS_UNDEFINED;
    }
    if (argc > 2) {
        JS_ToInt32(ctx, &a, argv[1]);
        JS_ToInt32(ctx, &b, argv[2]);
    }
    if (argc > 3) {
        const char *m = JS_ToCString(ctx, argv[3]);
        if (m) {
            if (!strcmp(m, "select") ||
                !strcmp(m, "start") ||
                !strcmp(m, "end"))
                mode = m;
            /* keep m alive via copy below */
            {
                static char mbuf[16];
                js_scopy(mbuf, mode, (int)sizeof mbuf);
                mode = mbuf;
            }
            JS_FreeCString(ctx, m);
        }
    }
    if (a < 0) {
        a = g_js_sel0;
        b = g_js_sel1;
    }
    s0 = js_bytes_of_u16(buf, n, a);
    s1 = js_bytes_of_u16(buf, n, b);
    if (s1 < s0)
        s1 = s0;
    rl = (int)strlen(rep);
    if (s0 + rl + (n - s1) < (int)sizeof out) {
        memcpy(out, buf, (size_t)s0);
        o = s0;
        memcpy(out + o, rep, (size_t)rl);
        o += rl;
        memcpy(out + o, buf + s1, (size_t)(n - s1));
        o += n - s1;
        out[o] = 0;
        dom_field_set_value(fi, out);
        g_js_sel_node = node;
        if (!strcmp(mode, "select")) {
            g_js_sel0 = js_u16_len(out, s0);
            g_js_sel1 = js_u16_len(out, s0 + rl);
        } else if (!strcmp(mode, "start")) {
            g_js_sel0 = g_js_sel1 = js_u16_len(out, s0);
        } else if (!strcmp(mode, "end")) {
            g_js_sel0 = g_js_sel1 =
                js_u16_len(out, s0 + rl);
        }
        /* preserve: selection offsets unchanged */
    }
    JS_FreeCString(ctx, rep);
    return JS_UNDEFINED;
}
/* SEL-S1: contentEditable reflection */
static JSValue js_el_ce_get(JSContext *ctx,
                            JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    char v[32];
    if (node < 0 ||
        dom_get_attr(node, "contenteditable", v,
                     (int)sizeof v) < 0)
        return JS_NewString(ctx, "inherit");
    if (!strcmp(v, "false"))
        return JS_NewString(ctx, "false");
    return JS_NewString(ctx, "true");
}
static JSValue js_el_ce_set(JSContext *ctx,
                            JSValueConst this_val,
                            JSValueConst arg)
{
    int node = js_el_node(ctx, this_val);
    const char *v = JS_ToCString(ctx, arg);
    if (node >= 0 && v) {
        if (!strcmp(v, "inherit"))
            dom_del_attr(node, "contenteditable");
        else if (!strcmp(v, "false"))
            dom_set_attr(node, "contenteditable", "false");
        else
            dom_set_attr(node, "contenteditable", "true");
    }
    if (v)
        JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}
static JSValue js_el_is_ce_get(JSContext *ctx,
                               JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    return JS_NewBool(ctx, node > 0 &&
                           sel_is_content_editable(node));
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
    if (nm[0] == '-' && nm[1] == '-')
        js_scopy(name, nm, (int)sizeof name);
    else
        js_lower_name(name, nm, (int)sizeof name);
    JS_FreeCString(ctx, nm);
    if (dom_get_attr(node, name, buf, (int)sizeof buf) < 0)
        return JS_NULL;
    return JS_NewString(ctx, buf);
}

/* A11Y-S1: hasAttribute (the reflection legs and
   page code expect it beside get/set/remove) */
static JSValue js_el_hasattr(JSContext *ctx,
                             JSValueConst this_val,
                             int argc,
                             JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    const char *nm;
    char name[24];
    int r;
    if (node < 0 || argc < 1)
        return JS_FALSE;
    nm = JS_ToCString(ctx, argv[0]);
    if (!nm)
        return JS_FALSE;
    if (nm[0] == '-' && nm[1] == '-')
        js_scopy(name, nm, (int)sizeof name);
    else
        js_lower_name(name, nm, (int)sizeof name);
    JS_FreeCString(ctx, nm);
    r = dom_has_attr(node, name);
    return JS_NewBool(ctx, r);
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
    v = 0;
    if (nm) {
        /* TT-S1: script src is a TrustedScriptURL
           sink, iframe srcdoc a TrustedHTML sink */
        char tag[24], lname[24];
        JSValue unwrapped;
        dom_tag_name(node, tag, (int)sizeof tag);
        js_lower_name(lname, nm, (int)sizeof lname);
        if (strcmp(tag, "script") == 0 &&
            strcmp(lname, "src") == 0)
            unwrapped = tt_unwrap_script_url(
                ctx, argv[1],
                "HTMLScriptElement src");
        else if (strcmp(tag, "iframe") == 0 &&
                 strcmp(lname, "srcdoc") == 0)
            unwrapped = tt_unwrap_html(
                ctx, argv[1],
                "HTMLIFrameElement srcdoc");
        else
            unwrapped = JS_DupValue(ctx, argv[1]);
        if (JS_IsException(unwrapped)) {
            JS_FreeCString(ctx, nm);
            return unwrapped;
        }
        v = JS_ToCString(ctx, unwrapped);
        JS_FreeValue(ctx, unwrapped);
    }
    if (nm && v) {
        js_lower_name(name, nm, (int)sizeof name);
        if (name[0]) {
            char old[512];
            int had = dom_get_attr(node, name, old,
                                   (int)sizeof old) >= 0;
            dom_set_attr(node, name, v);
            shadow_attr_changed(node, name,
                                had ? old : 0, v);
        }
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
        char old[512];
        int had;
        js_lower_name(name, nm, (int)sizeof name);
        had = dom_get_attr(node, name, old,
                           (int)sizeof old) >= 0;
        dom_del_attr(node, name);
        if (had)
            shadow_attr_changed(node, name, old, 0);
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
/* HOUDINI-S1: Typed OM style maps on elements */
static JSValue js_el_computed_map(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    (void)argc; (void)argv;
    if (node < 0)
        return JS_NULL;
    return houdini_computed_map(ctx, node);
}
static JSValue js_el_attribute_map_get(JSContext *ctx,
                                       JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    if (node < 0)
        return JS_NULL;
    return houdini_attribute_map(ctx, node);
}
/* HOUDINI-S1: CSSStyleDeclaration property methods */
static JSValue js_st_set_property(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    int node = js_st_node(ctx, t);
    const char *p, *v;
    if (node < 0 || argc < 2)
        return JS_UNDEFINED;
    p = JS_ToCString(ctx, argv[0]);
    v = JS_ToCString(ctx, argv[1]);
    if (p && v)
        js_style_set_prop(node, p, v);
    if (p) JS_FreeCString(ctx, p);
    if (v) JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}
static JSValue js_st_get_property(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    int node = js_st_node(ctx, t);
    const char *p;
    char buf[256];
    if (node < 0 || argc < 1)
        return JS_NewString(ctx, "");
    p = JS_ToCString(ctx, argv[0]);
    if (!p)
        return JS_NewString(ctx, "");
    js_style_get_prop(node, p, buf, (int)sizeof buf);
    JS_FreeCString(ctx, p);
    return JS_NewString(ctx, buf);
}
static JSValue js_st_remove_property(JSContext *ctx,
                                     JSValueConst t, int argc,
                                     JSValueConst *argv)
{
    int node = js_st_node(ctx, t);
    const char *p;
    char buf[256];
    if (node < 0 || argc < 1)
        return JS_NewString(ctx, "");
    p = JS_ToCString(ctx, argv[0]);
    if (!p)
        return JS_NewString(ctx, "");
    js_style_get_prop(node, p, buf, (int)sizeof buf);
    js_style_set_prop(node, p, "");
    JS_FreeCString(ctx, p);
    return JS_NewString(ctx, buf);
}
static JSValue js_st_css_text_get(JSContext *ctx,
                                  JSValueConst t)
{
    int node = js_st_node(ctx, t);
    char buf[1024];
    buf[0] = 0;
    if (node >= 0)
        dom_get_attr(node, "style", buf, (int)sizeof buf);
    return JS_NewString(ctx, buf);
}
static JSValue js_st_css_text_set(JSContext *ctx,
                                  JSValueConst t,
                                  JSValueConst v)
{
    int node = js_st_node(ctx, t);
    const char *s = JS_ToCString(ctx, v);
    if (node >= 0 && s) {
        if (s[0])
            dom_set_attr(node, "style", s);
        else
            dom_del_attr(node, "style");
    }
    if (s)
        JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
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

/* ----- getComputedStyle (JS-S4, STYLE-S1) -----
 * A per-node view whose supported properties are read
 * live from ui.c's cascade (dom_computed) on every
 * access - no snapshot, so a style write is visible to
 * the next read. JS-S4 shipped color/backgroundColor/
 * fontSize; STYLE-S1 grows the set to everything the
 * cascade genuinely computes (see dom_computed's
 * stated list and limits). getPropertyValue answers
 * the same set (CSS spellings) and "" for everything
 * else, stated. */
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
    char buf[288]; /* ANIMAPI-S1: transform/spec text */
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
    char name[32], buf[288];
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
/* STYLE-S1: one generated getter per added property,
   all of them the generic dom_computed read above */
#define JS_CS_GETTER(fname, prop)                              \
    static JSValue js_cs_##fname##_get(JSContext *ctx,         \
                                       JSValueConst t)         \
    {                                                          \
        return js_cs_fixed(ctx, t, prop);                      \
    }
JS_CS_GETTER(font_weight, "font-weight")
JS_CS_GETTER(display, "display")
JS_CS_GETTER(visibility, "visibility")
JS_CS_GETTER(opacity, "opacity")
JS_CS_GETTER(width, "width")
JS_CS_GETTER(height, "height")
JS_CS_GETTER(margin, "margin")
JS_CS_GETTER(margin_top, "margin-top")
JS_CS_GETTER(margin_right, "margin-right")
JS_CS_GETTER(margin_bottom, "margin-bottom")
JS_CS_GETTER(margin_left, "margin-left")
JS_CS_GETTER(padding, "padding")
JS_CS_GETTER(padding_top, "padding-top")
JS_CS_GETTER(padding_right, "padding-right")
JS_CS_GETTER(padding_bottom, "padding-bottom")
JS_CS_GETTER(padding_left, "padding-left")
JS_CS_GETTER(position, "position")
JS_CS_GETTER(css_float, "float")
JS_CS_GETTER(clear, "clear")
JS_CS_GETTER(text_align, "text-align")
JS_CS_GETTER(line_height, "line-height")
JS_CS_GETTER(z_index, "z-index")
JS_CS_GETTER(text_decoration, "text-decoration")
JS_CS_GETTER(text_decoration_line, "text-decoration-line")
JS_CS_GETTER(letter_spacing, "letter-spacing")
JS_CS_GETTER(border_width, "border-width")
JS_CS_GETTER(border_color, "border-color")
JS_CS_GETTER(top, "top")
JS_CS_GETTER(right, "right")
JS_CS_GETTER(bottom, "bottom")
JS_CS_GETTER(left, "left")
JS_CS_GETTER(transform, "transform")
JS_CS_GETTER(transform_origin, "transform-origin")
JS_CS_GETTER(animation, "animation")
JS_CS_GETTER(transition, "transition")
/* NAV-S1 */
JS_CS_GETTER(view_transition_name, "view-transition-name")
/* POP-S1 */
JS_CS_GETTER(anchor_name, "anchor-name")
JS_CS_GETTER(position_anchor, "position-anchor")
/* INPUT-S1 */
JS_CS_GETTER(touch_action, "touch-action")

static const JSCFunctionListEntry js_cs_proto_funcs[] = {
    JS_CGETSET_DEF("color", js_cs_color_get, js_noop_set),
    JS_CGETSET_DEF("backgroundColor", js_cs_bg_get,
                   js_noop_set),
    JS_CGETSET_DEF("fontSize", js_cs_fs_get, js_noop_set),
    JS_CGETSET_DEF("fontWeight", js_cs_font_weight_get,
                   js_noop_set),
    JS_CGETSET_DEF("display", js_cs_display_get, js_noop_set),
    JS_CGETSET_DEF("visibility", js_cs_visibility_get,
                   js_noop_set),
    JS_CGETSET_DEF("opacity", js_cs_opacity_get, js_noop_set),
    JS_CGETSET_DEF("width", js_cs_width_get, js_noop_set),
    JS_CGETSET_DEF("height", js_cs_height_get, js_noop_set),
    JS_CGETSET_DEF("margin", js_cs_margin_get, js_noop_set),
    JS_CGETSET_DEF("marginTop", js_cs_margin_top_get,
                   js_noop_set),
    JS_CGETSET_DEF("marginRight", js_cs_margin_right_get,
                   js_noop_set),
    JS_CGETSET_DEF("marginBottom", js_cs_margin_bottom_get,
                   js_noop_set),
    JS_CGETSET_DEF("marginLeft", js_cs_margin_left_get,
                   js_noop_set),
    JS_CGETSET_DEF("padding", js_cs_padding_get, js_noop_set),
    JS_CGETSET_DEF("paddingTop", js_cs_padding_top_get,
                   js_noop_set),
    JS_CGETSET_DEF("paddingRight", js_cs_padding_right_get,
                   js_noop_set),
    JS_CGETSET_DEF("paddingBottom", js_cs_padding_bottom_get,
                   js_noop_set),
    JS_CGETSET_DEF("paddingLeft", js_cs_padding_left_get,
                   js_noop_set),
    JS_CGETSET_DEF("position", js_cs_position_get,
                   js_noop_set),
    JS_CGETSET_DEF("cssFloat", js_cs_css_float_get,
                   js_noop_set),
    JS_CGETSET_DEF("clear", js_cs_clear_get, js_noop_set),
    JS_CGETSET_DEF("textAlign", js_cs_text_align_get,
                   js_noop_set),
    JS_CGETSET_DEF("lineHeight", js_cs_line_height_get,
                   js_noop_set),
    JS_CGETSET_DEF("zIndex", js_cs_z_index_get, js_noop_set),
    JS_CGETSET_DEF("textDecoration", js_cs_text_decoration_get,
                   js_noop_set),
    JS_CGETSET_DEF("textDecorationLine",
                   js_cs_text_decoration_line_get,
                   js_noop_set),
    JS_CGETSET_DEF("letterSpacing", js_cs_letter_spacing_get,
                   js_noop_set),
    JS_CGETSET_DEF("borderWidth", js_cs_border_width_get,
                   js_noop_set),
    JS_CGETSET_DEF("borderColor", js_cs_border_color_get,
                   js_noop_set),
    JS_CGETSET_DEF("top", js_cs_top_get, js_noop_set),
    JS_CGETSET_DEF("right", js_cs_right_get, js_noop_set),
    JS_CGETSET_DEF("bottom", js_cs_bottom_get, js_noop_set),
    JS_CGETSET_DEF("left", js_cs_left_get, js_noop_set),
    /* ANIMAPI-S1 */
    JS_CGETSET_DEF("transform", js_cs_transform_get,
                   js_noop_set),
    JS_CGETSET_DEF("transformOrigin",
                   js_cs_transform_origin_get,
                   js_noop_set),
    JS_CGETSET_DEF("animation", js_cs_animation_get,
                   js_noop_set),
    JS_CGETSET_DEF("transition", js_cs_transition_get,
                   js_noop_set),
    /* NAV-S1 */
    JS_CGETSET_DEF("viewTransitionName",
                   js_cs_view_transition_name_get,
                   js_noop_set),
    /* POP-S1 */
    JS_CGETSET_DEF("anchorName", js_cs_anchor_name_get,
                   js_noop_set),
    JS_CGETSET_DEF("positionAnchor",
                   js_cs_position_anchor_get, js_noop_set),
    /* INPUT-S1 */
    JS_CGETSET_DEF("touchAction",
                   js_cs_touch_action_get, js_noop_set),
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
    /* SHADOW-S1: a shadow child's parentElement is
       null (its parentNode is the shadow root) */
    if (p <= 0 || shadow_is_root(p))
        return JS_NULL;
    return js_el_wrap(p);
}
/* SHADOW-S1: parentNode / nodeType / isConnected /
   getRootNode / attachShadow / shadowRoot /
   assignedSlot / assignedNodes / assignedElements */
static JSValue js_el_parentnode_get(JSContext *ctx,
                                    JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val), p;
    if (node < 0)
        return JS_NULL;
    p = dom_parent(node);
    if (p < 0)
        return JS_NULL;
    if (p == 0)
        return shadow_get_root_node_el(ctx, node);
    if (shadow_is_root(p))
        return shadow_root_wrap(p);
    return js_el_wrap(p);
}
static JSValue js_el_nodetype_get(JSContext *ctx,
                                  JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    char tag[24];
    if (node < 0)
        return JS_NewInt32(ctx, 1);
    dom_tag_name(node, tag, (int)sizeof tag);
    return JS_NewInt32(
        ctx, strcmp(tag, "#text") == 0 ? 3
             : strcmp(tag, "#frag") == 0 ? 11 : 1);
}
static JSValue js_el_isconnected_get(
    JSContext *ctx, JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    return JS_NewBool(ctx, node > 0 &&
                               dom_is_connected(node));
}
static JSValue js_el_getrootnode(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    (void)argc;
    (void)argv; /* {composed} not modelled (stated) */
    if (node < 0)
        return JS_NULL;
    return shadow_get_root_node_el(ctx, node);
}
static JSValue js_el_attach_shadow(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    if (node < 0 || argc < 1)
        return JS_ThrowTypeError(
            ctx, "attachShadow requires options");
    return shadow_attach_el(ctx, node, argv[0]);
}
static JSValue js_el_shadowroot_get(
    JSContext *ctx, JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    if (node < 0)
        return JS_NULL;
    return shadow_root_get_el(ctx, node);
}
static JSValue js_el_assigned_slot_get(
    JSContext *ctx, JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    if (node < 0)
        return JS_NULL;
    return shadow_assigned_slot_el(ctx, node);
}
static JSValue js_el_assigned_nodes(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    if (node < 0)
        return JS_UNDEFINED;
    return shadow_assigned_nodes_el(
        ctx, node, argc >= 1 ? argv[0] : JS_UNDEFINED,
        0);
}
static JSValue js_el_assigned_elements(
    JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    if (node < 0)
        return JS_UNDEFINED;
    return shadow_assigned_nodes_el(
        ctx, node, argc >= 1 ? argv[0] : JS_UNDEFINED,
        1);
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
    static int gone[256];
    int was, ngone = 0;
    if (node < 0 || argc < 1)
        return JS_NULL;
    child = js_el_node(ctx, argv[0]);
    if (child < 0)
        return JS_NULL;
    /* SHADOW-S1: a move disconnects then reconnects */
    was = dom_is_connected(child);
    if (was)
        ngone = shadow_collect(child, 1, gone, 256);
    if (dom_append_child(node, child) != 0)
        return JS_NULL;
    if (was)
        shadow_fire_disconnected(gone, ngone);
    shadow_subtree_inserted(child);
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
    for (i = 0; i < nk; i++) {
        static int gone[256];
        int was = dom_is_connected(kids[i]);
        int ngone = 0;
        if (was)
            ngone = shadow_collect(kids[i], 1, gone, 256);
        if (dom_attach_at(node, kids[i],
                          prepend ? ref : -1) == 0) {
            if (was)
                shadow_fire_disconnected(gone, ngone);
            shadow_subtree_inserted(kids[i]);
        }
    }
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
    if (child < 0)
        return JS_ThrowTypeError(
            ctx, "removeChild: not a child of this node");
    {
        static int gone[256];
        int ngone = shadow_collect(child, 1, gone, 256);
        if (dom_remove_child(node, child) != 0)
            return JS_ThrowTypeError(
                ctx,
                "removeChild: not a child of this node");
        shadow_fire_disconnected(gone, ngone);
    }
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
    {
        /* TT-S1: TrustedHTML sink */
        JSValue unwrapped = tt_unwrap_html(
            ctx, argv[1], "Element insertAdjacentHTML");
        if (JS_IsException(unwrapped)) {
            JS_FreeCString(ctx, pos);
            return unwrapped;
        }
        html = JS_ToCString(ctx, unwrapped);
        JS_FreeValue(ctx, unwrapped);
    }
    if (pos && html) {
        int before = dom_node_count(), n, total;
        rc = dom_insert_adjacent(node, pos, html);
        if (rc == 0) {
            /* SHADOW-S1: upgrade + connect the fresh
               top-level inserted nodes */
            total = dom_node_count();
            for (n = before; n < total; n++) {
                char tag[24];
                int p = dom_parent(n);
                dom_tag_name(n, tag, (int)sizeof tag);
                if (tag[0] != '#' && p >= 0 &&
                    p < before)
                    shadow_subtree_inserted(n);
            }
        }
    }
    JS_FreeCString(ctx, pos);
    JS_FreeCString(ctx, html);
    if (rc != 0)
        return JS_ThrowTypeError(
            ctx, "insertAdjacentHTML: bad position");
    return JS_UNDEFINED;
}
static JSValue js_el_addlistener(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    const char *ty;
    if (node < 0 || argc < 2 ||
        !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    ty = JS_ToCString(ctx, argv[0]);
    if (ty) {
        /* built-in names by type index; SHADOW-S1:
           any other name registers as a custom event
           (dispatchEvent can then reach it, composed
           or not) */
        js_listener_add(node, ty, argv[1]);
        JS_FreeCString(ctx, ty);
    }
    return JS_UNDEFINED;
}
/* SHADOW-S1: removeEventListener (element face) */
static JSValue js_el_removelistener(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    const char *ty;
    if (node < 0 || argc < 2)
        return JS_UNDEFINED;
    ty = JS_ToCString(ctx, argv[0]);
    if (ty) {
        js_listener_remove(node, ty, argv[1]);
        JS_FreeCString(ctx, ty);
    }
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
/* POP-S1: Element.matches via the shared selector
   engine (document query, membership test) */
static JSValue js_el_matches(JSContext *ctx,
                             JSValueConst t, int argc,
                             JSValueConst *argv)
{
    int node = js_el_node(ctx, t);
    const char *sel;
    int out[256], n, i, hit = 0;
    if (node < 0 || argc < 1)
        return JS_FALSE;
    sel = JS_ToCString(ctx, argv[0]);
    if (!sel)
        return JS_FALSE;
    /* SHADOW-S1: an element inside a shadow tree
       matches against that tree (the document walk
       never visits it) */
    {
        int r = dom_root_of(node);
        n = dom_query_all(sel, r > 0 ? r : 0, out, 256);
    }
    for (i = 0; i < n; i++)
        if (out[i] == node)
            hit = 1;
    JS_FreeCString(ctx, sel);
    return JS_NewBool(ctx, hit);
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


/* ---------- CANVAS-S1: Canvas 2D ----------
 * The binding owns the context state (styles, transform,
 * current path); ui.c owns the RGBA surface and the
 * rasterizer. Everything crossing to ui.c is integers
 * (milli-pixels / milli-units / packed RGBA), because
 * ui.c is compiled -mgeneral-regs-only.
 *
 * Subset, stated: getContext('2d') only (other types
 * return null, as in browsers); fillRect/strokeRect/
 * clearRect; paths beginPath/moveTo/lineTo/arc/ellipse/
 * rect/quadraticCurveTo/bezierCurveTo/closePath/fill
 * (nonzero + 'evenodd')/stroke; fillStyle/strokeStyle
 * as color names, #rgb/#rgba/#rrggbb/#rrggbbaa and
 * rgb()/rgba() (comma and space/slash forms, percents);
 * lineWidth, globalAlpha, save/restore, translate/
 * scale/rotate/transform/setTransform/resetTransform;
 * fillText/strokeText/measureText on the house glyph
 * bitmaps (font's px size is the em height in device
 * pixels; the family name is recorded, not honoured -
 * one house font); drawImage from a same-page <img> or
 * <canvas> in the 3/5/9-argument forms, nearest
 * neighbor. lineCap/lineJoin accept their values but
 * every join/cap rasterizes round (stated).
 * CANVAS-S2 adds: linear/radial gradients (premultiplied
 * stop interpolation) and patterns as fill/stroke
 * styles, clip() (intersecting, save/restore aware),
 * getImageData/putImageData/createImageData + the
 * ImageData constructor, and canvas.toDataURL/toBlob
 * (PNG, stored-block deflate) with a minimal Blob.
 * CANVAS-S3 adds: shadows (shadowColor/shadowBlur/
 * shadowOffsetX/Y; device-space offset, Gaussian
 * approximated by 3 box passes with sigma =
 * shadowBlur/2, blur capped at 128 device px),
 * globalCompositeOperation (all 11 Porter-Duff ops +
 * all 15 blend modes), and Path2D (empty / copy / SVG
 * path string constructors, addPath with optional
 * transform object, the path-building methods, and
 * fill/stroke/clip/isPointInPath/isPointInStroke
 * accepting a Path2D; user-space points, transformed
 * at draw time, same 8192-point / 256-subpath caps).
 * POLISH-S1 adds: roundRect (context + Path2D;
 * number / DOMPointInit / 1-4 element array radii,
 * negative or non-finite radius RangeError, empty or
 * over-long radii array RangeError, non-finite
 * x/y/w/h silently ignored, radii scaled down
 * proportionally when they overflow a side, negative
 * w/h flip the rect and permute the corners) and
 * CanvasPattern.setTransform (DOMMatrixInit a-f, or
 * m11..m42 aliases; no argument resets to identity;
 * the tile is sampled through the inverse pattern
 * matrix, a singular matrix paints nothing).
 * Absent, not faked: WebGL (WEBGL-S1 has it). */
extern double strtod(const char *, char **);
extern double cos(double), sin(double), sqrt(double),
    fabs(double), atan2(double, double);
extern void *calloc(size_t, size_t);
extern void *realloc(void *, size_t);
extern void free(void *);
extern int atoi(const char *);
/* MEDIA-S1 host API (ui.c); integers only across */
extern int dom_media_state(int node, int *dur_ms,
                           int *pos_ms, int *paused,
                           int *ended, int *ready,
                           int *vol_milli, int *muted,
                           int *loop, int *controls,
                           int *rate_milli,
                           int *def_rate_milli,
                           int *range_end_ms);
extern void dom_media_set_rate(int node, int rate_milli,
                               int is_default);
extern int dom_media_play(int node);
extern void dom_media_pause(int node);
extern void dom_media_seek_ms(int node, int ms);
extern void dom_media_set_volume(int node,
                                 int vol_milli);
extern void dom_media_set_muted(int node, int on);
extern void dom_media_set_loop(int node, int on);
extern void dom_media_set_controls(int node, int on);
extern void dom_media_load(int node,
                           const char *src_raw);
extern int dom_video_size(int node, int *w, int *h);
/* MEDIA-S3 host API (ui.c) */
extern int dom_media_ranges(int node, int seekable,
                            int *starts, int *ends,
                            int cap);
extern int dom_media_pip_disabled(int node);
extern void dom_media_set_disable_pip(int node, int on);
extern int dom_media_preload(int node);
extern void dom_media_set_preload(int node, int v);
extern void dom_media_detach_mse(int node);
/* RTC-S3 MediaStream srcObject bridges */
extern int dom_media_stream_frame(int node,
    const unsigned short *rgb565, int w, int h);
extern void dom_media_stream_detach(int node);
extern int record_stream_index(JSValue v);
extern int record_stream_video_track(int sidx);
extern const unsigned short *record_track_frame565(
    int idx, int *w, int *h, long *seq);
extern int record_track_info(int idx, int *kind, int *w,
    int *h, int *fps, int *enabled, int *ended,
    int *source);
extern int record_track_frame_rgba(int idx, int frame_idx,
    unsigned char *dst, int w, int h);
extern int dom_mse_create(void);
extern int dom_mse_attach(int node, int id);
extern int dom_mse_add_buffer(int id, int mime_kind);
extern int dom_mse_append(int id,
                          const unsigned char *data,
                          int len);
extern int dom_mse_ready(int id);
extern int dom_mse_has_buffer(int id);
extern int dom_mse_duration_ms(int id);
extern int dom_mse_set_duration(int id, int ms);
extern int dom_mse_tsoff(int id);
extern int dom_mse_set_tsoff(int id, int ms);
extern int dom_mse_end(int id);
extern int dom_mse_buffered(int id, int *starts,
                            int *ends, int cap);
extern int dom_mse_remove(int id, int start_ms,
                          int end_ms);
extern int dom_fs_request(int node);
extern int dom_fs_exit(void);
extern int dom_fs_node(void);
extern int dom_pip_request(int node);
extern int dom_pip_exit(void);
extern int dom_pip_node(void);
extern int dom_canvas_ensure(int node);
extern int dom_canvas_size(int node, int *w, int *h);
extern int dom_canvas_resize(int node, int w, int h);
extern int dom_canvas_img_size(int node, int *w, int *h);
/* CANVAS-S2 paint descriptor; layout mirrored in ui.c */
#define JS_CX_MAXSTOPS 32
struct dom_canvas_paint {
    int kind; /* 0 solid 1 linear 2 radial 3 pattern */
    unsigned rgba;
    int x0, y0, x1, y1, r0, r1;
    int nstops;
    int stop_off[JS_CX_MAXSTOPS];
    unsigned stop_rgba[JS_CX_MAXSTOPS];
    int src_node;
    int repeat;
    int m[6];
    /* CANVAS-S3, mirrored in ui.c */
    int comp;
    unsigned shadow_rgba;
    int shadow_blur;
    int shadow_dx, shadow_dy;
    /* POLISH-S1: pattern transform (milli units /
       milli-pixels like m); pm_on 0 = identity */
    int pm[6];
    int pm_on;
    int paint_op; /* POLISH-S1: 0 = 100 */
};
extern void dom_canvas_rect(int node, int op, int x, int y,
                            int w, int h, const int *m,
                            int lw_milli,
                            const struct dom_canvas_paint *P,
                            int alpha255);
extern void dom_canvas_path(int node, int op,
                            const int *pts,
                            const int *starts,
                            const int *lens,
                            const int *closed, int nsub,
                            int evenodd, int lw_milli,
                            const struct dom_canvas_paint *P,
                            int alpha255);
extern void dom_canvas_text(int node, const char *text,
                            int x, int y, int font_milli,
                            int align, int baseline,
                            int stroke, int lw_milli,
                            const int *m,
                            const struct dom_canvas_paint *P,
                            int alpha255);
extern void dom_canvas_clip_sync(int node, int version,
                                 const int *pts,
                                 const int *starts,
                                 const int *lens,
                                 const int *closed, int nsub,
                                 const int *path_sub0,
                                 const int *path_nsub,
                                 const int *path_evenodd,
                                 int npaths);
extern int dom_canvas_get_pixels(int node, int x, int y,
                                 int w, int h,
                                 unsigned char *out);
/* WEBGL-S1: software WebGL 1.0 subset (webgl.c) */
extern void webgl_install_classes(JSContext *ctx,
                                  JSRuntime *rt);
/* WASM-S1: WebAssembly JS API (wasm.c) */
extern void wasm_install_classes(JSContext *ctx,
                                 JSRuntime *rt);
extern void wasm_end_page(JSContext *ctx);
extern void *wasm_live_table(int *size);
/* RTC-S1: WebRTC DataChannel subset (rtc.c) */
extern void rtc_install(JSContext *ctx, JSValue glob);
extern void rtc_end_page(void);
extern void rtc_tick(void);
/* WORKER-S1: Web Workers subset (worker.c) */
extern void worker_install(JSContext *ctx, JSRuntime *rt,
                           JSValue glob, const char *page_url);
extern void worker_end_page(void);
extern void worker_tick(void);
extern void *worker_live_table(int *size);
extern int wk_blob_url_register(const unsigned char *data,
                                int len, const char *type);
extern void wk_blob_url_revoke(int id);
/* H3-S1: WebTransport + loopback H3 origin (h3.c) */
extern void h3_install(JSContext *ctx, JSValue glob);
extern void h3_end_page(void);
extern void h3_tick(void);
/* WAUDIO-S1: Web Audio subset (waudio.c) */
extern void waudio_install(JSContext *ctx, JSValue glob);
/* ANIMAPI-S1: Web Animations + CSS animations (anim.c) */
extern void anim_install(JSContext *ctx, JSValue glob);
extern void anim_end_page(void);
extern int anim_tick(void);
extern JSValue anim_el_animate(JSContext *ctx, int node,
                               int argc,
                               JSValueConst *argv);
extern JSValue anim_get_animations(JSContext *ctx, int node,
                                   int subtree);
extern void *anim_live_table(int *size);
extern void anim_live_pack(void);
extern void anim_live_unpack(void);
extern void anim_live_shift(unsigned long long elapsed);
/* CODECS-S1: WebCodecs subset (codecs.c) */
extern void codecs_install(JSContext *ctx, JSValue glob);
extern void codecs_end_page(void);
/* XR-S1: WebXR inline subset (xr.c) */
extern void xr_install(JSContext *ctx, JSRuntime *rt,
                       JSValue glob, JSValue nav);
extern void xr_tick(void);
extern void xr_end_page(void);
extern void *xr_live_table(int *size);
/* DEVICE-S1: device API subset (device.c) */
extern void device_install(JSContext *ctx, JSRuntime *rt,
                           JSValue glob, JSValue nav,
                           const char *url);
extern void device_tick(void);
extern void device_end_page(void);
extern void *device_live_table(int *size);
/* NOTIF-S1: Notifications JS surface (notif.c) */
extern void notif_install(JSContext *ctx, JSRuntime *rt,
                          JSValue glob, const char *url);
extern void notif_tick(void);
extern void notif_end_page(void);
extern void *notif_live_table(int *size);
/* CLIP-S1: Clipboard + Web Share JS surface (clip.c) */
extern void clip_install(JSContext *ctx, JSRuntime *rt,
                         JSValue glob, JSValue nav,
                         const char *url);
extern void clip_tick(void);
extern void clip_end_page(void);
extern void *clip_live_table(int *size);
/* CRED-S1: Credential Management + WebAuthn (cred.c) */
extern void cred_install(JSContext *ctx, JSRuntime *rt,
                         JSValue glob, JSValue nav,
                         const char *url);
extern void cred_tick(void);
extern void cred_end_page(void);
extern void *cred_live_table(int *size);
/* PAY-S1: Payment Request subset (pay.c) */
extern void pay_install(JSContext *ctx, JSRuntime *rt,
                        JSValue glob, JSValue nav,
                        const char *url);
extern void pay_tick(void);
extern void pay_end_page(void);
extern void *pay_live_table(int *size);
/* WEBUSB-S1: WebUSB/WebBluetooth/WebNFC (webusb.c) */
extern void webusb_install(JSContext *ctx, JSRuntime *rt,
                           JSValue glob, JSValue nav,
                           const char *url);
extern void webusb_tick(void);
extern void webusb_end_page(void);
extern void *webusb_live_table(int *size);
/* MSESSION-S1: Media Session + Document PiP (msession.c) */
extern void msession_install(JSContext *ctx, JSRuntime *rt,
                             JSValue glob, JSValue nav,
                             const char *url);
extern void msession_tick(void);
extern void msession_end_page(void);
extern void *msession_live_table(int *size);
/* SPEECH-S1: Web Speech subset (speech.c) */
extern void speech_install(JSContext *ctx, JSRuntime *rt,
                           JSValue glob, JSValue nav,
                           const char *url);
extern void speech_tick(void);
extern void speech_end_page(void);
extern void *speech_live_table(int *size);
/* MIDI-S1: Web MIDI + Gamepad (midi.c) */
extern void midi_install(JSContext *ctx, JSRuntime *rt,
                         JSValue glob, JSValue nav,
                         const char *url);
extern void midi_tick(void);
extern void midi_end_page(void);
extern void *midi_live_table(int *size);
/* SERIAL-S1: Web Serial + WebHID (serial.c) */
extern void serial_install(JSContext *ctx, JSRuntime *rt,
                           JSValue glob, JSValue nav,
                           const char *url);
extern void serial_tick(void);
extern void serial_end_page(void);
extern void *serial_live_table(int *size);
/* RECORD-S1: getUserMedia + MediaRecorder (record.c) */
extern void record_install(JSContext *ctx, JSRuntime *rt,
                           JSValue glob, JSValue nav,
                           const char *url);
extern void record_tick(void);
extern void record_end_page(void);
extern void *record_live_table(int *size);
extern JSValue record_capture_stream(JSContext *ctx,
                                     int node, int fps);
extern void notif_reg_props(JSContext *ctx, JSRuntime *rt,
                            JSValue reg, int ri);
/* BGSYNC-S1: Background Sync/Fetch + Badging (bgsync.c) */
extern void bgsync_install(JSContext *ctx, JSRuntime *rt,
                           JSValue glob, JSValue nav,
                           const char *url);
extern void bgsync_tick(void);
extern void bgsync_end_page(void);
extern void *bgsync_live_table(int *size);
extern void bgsync_reg_props(JSContext *ctx, JSRuntime *rt,
                             JSValue reg, int ri);
/* INTL-S1: Intl subset (intl.c) */
extern void intl_install(JSContext *ctx);
/* SENSOR-S1: Generic Sensor API subset (sensor.c) */
extern void sensor_install(JSContext *ctx, JSRuntime *rt,
                           JSValue glob, const char *url);
extern void sensor_tick(void);
extern void sensor_end_page(void);
extern void *sensor_live_table(int *size);
/* CRYPTO-S1: WebCrypto (crypto.c) */
extern void crypto_install(JSContext *ctx, const char *url);
/* TEMPORAL-S1: Temporal API subset (temporal.c) */
extern void temporal_install(JSContext *ctx);
/* URLPAT-S1: URLPattern + URLSearchParams (urlpat.c) */
extern void urlpat_install(JSContext *ctx);
/* STREAM-S1: Streams API (stream.c) */
extern void stream_install(JSContext *ctx);
/* NAV-S1: Navigation API + View Transitions (nav.c) */
extern void nav_install(JSContext *ctx, JSRuntime *rt,
                        JSValue glob, const char *url);
extern void nav_tick(void);
extern void nav_end_page(void);
extern void *nav_live_table(int *size);
extern const char *nav_current_url(void);
/* PWA-S1: manifest/install JS surface (pwa.c) */
extern void pwa_install(JSContext *ctx, JSValue glob);
extern void pwa_tick(void);
extern void pwa_end_page(void);
extern void *pwa_live_table(int *size);
extern int codecs_frame_pixels(JSContext *ctx,
                               JSValueConst v, int *w,
                               int *h,
                               const unsigned char **rgba);
/* HOUDINI-S1: CSS Houdini subset (houdini.c) */
extern void houdini_install(JSContext *ctx, JSValue glob,
                            const char *url);
extern void houdini_end_page(void);
extern void *houdini_live_table(int *size);
extern void waudio_end_page(void);
extern void waudio_tick(void);
extern void *waudio_live_table(int *size);
extern void waudio_live_save(void);
extern void waudio_live_restore(void);
extern void *rtc_live_table(int *size);
extern void *rtc_evq_table(int *size);
int js_deadline_exceeded(void)
{
    if (g_js_deadline && js_host_millis() > g_js_deadline) {
        g_js_interrupted = 1;
        return 1;
    }
    return 0;
}
extern JSValue webgl_get_context(JSContext *ctx, int node,
                                 JSValueConst canvas_el,
                                 JSValueConst attrs, int is2);
extern int webgl_context_kind(int node);
/* WEBGPU-S1: WebGPU software subset (webgpu.c) */
extern void webgpu_install_classes(JSContext *ctx,
                                   JSRuntime *rt);
extern JSValue webgpu_make_gpu(JSContext *ctx);
extern void webgpu_install_constants(JSContext *ctx,
                                     JSValue glob);
extern JSValue webgpu_get_context(JSContext *ctx, int node,
                                  JSValueConst canvas_el);
extern int webgpu_has_context(int node);
extern void webgpu_end_page(JSContext *ctx);
extern void *webgpu_live_table(int *size);
extern void webgl_end_page(JSContext *ctx);
extern int webgl_has_context(int node);
extern void *webgl_live_table(int *size);
extern void dom_canvas_put_pixels(int node, int x, int y,
                                  int w, int h,
                                  const unsigned char *in,
                                  int dx, int dy, int dw,
                                  int dh);
extern int dom_canvas_text_width(const char *text,
                                 int font_milli);
extern void dom_canvas_draw_image(
    int dst, int src, int sx, int sy, int sw, int sh,
    int dx, int dy, int dw, int dh, const int *m,
    int alpha255, const struct dom_canvas_paint *P);

#define JS_CX_MAXSUB 256
#define JS_CX_MAXPTS 8192
#define JS_CX_MAXSTACK 32

struct js_gradient {
    int kind; /* 1 linear 2 radial */
    double x0, y0, x1, y1, r0, r1;
    int nstops;
    double off[JS_CX_MAXSTOPS];
    unsigned rgba[JS_CX_MAXSTOPS];
};
struct js_pattern {
    int node;
    int repeat; /* 0 both 1 x 2 y 3 none */
    double pm[6]; /* POLISH-S1 setTransform matrix */
    int pm_on;
};
/* an immutable, refcounted clip: a list of device-space
   paths (each a group of subpaths) to intersect */
struct js_cx_clip {
    int ref;
    int id; /* sync version for ui.c, never 0 */
    int *pts;
    int npts;
    int *starts, *lens, *closed;
    int nsub;
    int *path_sub0, *path_nsub, *path_evenodd;
    int npaths;
};
struct js_cx_state {
    unsigned fill, stroke; /* packed straight RGBA */
    char fill_str[64], stroke_str[64];
    int fill_kind, stroke_kind; /* 0 color 1 grad 2 pat */
    JSValue fill_obj, stroke_obj;
    struct js_cx_clip *clip;
    double alpha, lw;
    char font[96];
    double font_px;
    int align;    /* 0 left/start 1 center 2 right/end */
    int baseline; /* 0 alphabetic 1 top 2 middle 3 bottom */
    double m[6];  /* a b c d e f */
    char cap[12], join[12];
    /* CANVAS-S3 */
    int comp; /* composite op code, ui.c table */
    char comp_str[24];
    unsigned shadow; /* packed straight RGBA */
    char shadow_str[64];
    double shadow_blur, shadow_dx, shadow_dy;
};
struct js_canvas {
    int node;
    struct js_cx_state st;
    struct js_cx_state stack[JS_CX_MAXSTACK];
    int nstack;
    int *pts; /* device-space milli-pixels, x/y pairs */
    int npts, cappts;
    int starts[JS_CX_MAXSUB], lens[JS_CX_MAXSUB],
        closed[JS_CX_MAXSUB];
    int nsub;
    int has_cur;
    double curx, cury; /* user space */
};
static JSClassID g_cx_class_id;
static JSClassID g_p2_class_id;
static JSClassID g_grad_class_id, g_pat_class_id;
static JSClassID g_imgdata_class_id, g_blob_class_id,
    g_file_class_id; /* OPFS-S1 */
static int g_cx_clip_seq;
static JSValue g_cx_cache[JS_DOM_MAXNODES];
static unsigned char g_cx_filled[JS_DOM_MAXNODES];
static struct js_canvas *g_cx_state[JS_DOM_MAXNODES];

static void js_cx_clip_unref(struct js_cx_clip *cl)
{
    if (!cl)
        return;
    if (--cl->ref > 0)
        return;
    free(cl->pts);
    free(cl->starts);
    free(cl->lens);
    free(cl->closed);
    free(cl->path_sub0);
    free(cl->path_nsub);
    free(cl->path_evenodd);
    free(cl);
}
static void js_cx_state_release(JSContext *ctx,
                                struct js_cx_state *st)
{
    if (!JS_IsUndefined(st->fill_obj))
        JS_FreeValue(ctx, st->fill_obj);
    if (!JS_IsUndefined(st->stroke_obj))
        JS_FreeValue(ctx, st->stroke_obj);
    st->fill_obj = JS_UNDEFINED;
    st->stroke_obj = JS_UNDEFINED;
    js_cx_clip_unref(st->clip);
    st->clip = 0;
}
/* page teardown: release every state's owned values */
static void js_cx_free_all(JSContext *ctx,
                           struct js_canvas *C)
{
    int i;
    js_cx_state_release(ctx, &C->st);
    for (i = 0; i < C->nstack; i++)
        js_cx_state_release(ctx, &C->stack[i]);
    C->nstack = 0;
}
static void js_cx_reset_state(JSContext *ctx,
                              struct js_canvas *C)
{
    int i;
    js_cx_state_release(ctx, &C->st);
    for (i = 0; i < C->nstack; i++)
        js_cx_state_release(ctx, &C->stack[i]);
    memset(&C->st, 0, sizeof C->st);
    C->st.fill_obj = JS_UNDEFINED;
    C->st.stroke_obj = JS_UNDEFINED;
    C->st.fill = 0xFF000000u;
    C->st.stroke = 0xFF000000u;
    strcpy(C->st.fill_str, "#000000");
    strcpy(C->st.stroke_str, "#000000");
    C->st.alpha = 1;
    C->st.lw = 1;
    strcpy(C->st.font, "10px sans-serif");
    C->st.font_px = 10;
    C->st.m[0] = 1;
    C->st.m[3] = 1;
    strcpy(C->st.cap, "butt");
    strcpy(C->st.join, "miter");
    strcpy(C->st.comp_str, "source-over");
    strcpy(C->st.shadow_str, "rgba(0, 0, 0, 0)");
    C->nstack = 0;
    C->npts = 0;
    C->nsub = 0;
    C->has_cur = 0;
}

static struct js_canvas *js_cx_of(JSContext *ctx,
                                  JSValueConst t)
{
    void *op = JS_GetOpaque(t, g_cx_class_id);
    (void)ctx;
    return (struct js_canvas *)op;
}

static int js_cx_milli(double v)
{
    if (!(v == v))
        return 0;
    if (v > 2000000)
        v = 2000000;
    if (v < -2000000)
        v = -2000000;
    return (int)(v * 1000 + (v >= 0 ? 0.5 : -0.5));
}
static double js_cx_num(JSContext *ctx, int argc,
                        JSValueConst *argv, int i,
                        double dflt)
{
    double v;
    if (i >= argc)
        return dflt;
    if (JS_ToFloat64(ctx, &v, argv[i]) < 0)
        return dflt;
    if (!(v == v) || v > 1e9 || v < -1e9)
        return dflt;
    return v;
}
static void js_cx_matrix(struct js_canvas *C, int *m)
{
    int i;
    for (i = 0; i < 6; i++)
        m[i] = js_cx_milli(C->st.m[i]);
}
static int js_cx_alpha255(struct js_canvas *C)
{
    int a = (int)(C->st.alpha * 255 + 0.5);
    return a < 0 ? 0 : a > 255 ? 255 : a;
}

/* ----- CANVAS-S3: path builder + Path2D -----
   One builder drives both the context's current path
   (device-space milli points, transformed as built -
   the CANVAS-S1 model) and Path2D objects (user-space
   doubles, transformed at draw time - the spec model).
   The sink receives move/line/close; the builder tracks
   the current point and flattens curves/arcs. */
struct js_pb {
    void *ud;
    void (*move)(void *ud, double x, double y);
    void (*line)(void *ud, double x, double y);
    void (*close)(void *ud);
    int has_cur;
    double curx, cury;
};
static void js_pb_move_to(struct js_pb *b, double x,
                          double y)
{
    b->move(b->ud, x, y);
    b->curx = x;
    b->cury = y;
    b->has_cur = 1;
}
static void js_pb_line_to(struct js_pb *b, double x,
                          double y)
{
    if (!b->has_cur)
        js_pb_move_to(b, x, y);
    else {
        b->line(b->ud, x, y);
        b->curx = x;
        b->cury = y;
    }
}
static void js_pb_close(struct js_pb *b)
{
    if (b->has_cur)
        b->close(b->ud);
}
static void js_pb_rect(struct js_pb *b, double x, double y,
                       double w, double h)
{
    js_pb_move_to(b, x, y);
    js_pb_line_to(b, x + w, y);
    js_pb_line_to(b, x + w, y + h);
    js_pb_line_to(b, x, y + h);
    js_pb_close(b);
    b->curx = x;
    b->cury = y;
    b->has_cur = 1;
}
static int js_pb_arc(struct js_pb *b, double x, double y,
                     double rx, double ry, double rot,
                     double a0, double a1, int ccw);
/* POLISH-S1: roundRect path construction. radii are
   the four corners tl/tr/br/bl as (rx, ry) pairs,
   already validated non-negative. Negative w/h flip
   the rect and permute the corners; radii scale down
   proportionally when adjacent sums overflow a side
   (the spec normalization). */
static void js_pb_round_rect(struct js_pb *b, double x,
                             double y, double w, double h,
                             double radii[4][2])
{
    double r[4][2];
    double f = 1, t;
    int i;
    for (i = 0; i < 4; i++) {
        r[i][0] = radii[i][0];
        r[i][1] = radii[i][1];
    }
    if (w < 0) {
        x += w;
        w = -w;
        /* swap left/right corners: tl<->tr, bl<->br */
        t = r[0][0]; r[0][0] = r[1][0]; r[1][0] = t;
        t = r[0][1]; r[0][1] = r[1][1]; r[1][1] = t;
        t = r[3][0]; r[3][0] = r[2][0]; r[2][0] = t;
        t = r[3][1]; r[3][1] = r[2][1]; r[2][1] = t;
    }
    if (h < 0) {
        y += h;
        h = -h;
        /* swap top/bottom corners: tl<->bl, tr<->br */
        t = r[0][0]; r[0][0] = r[3][0]; r[3][0] = t;
        t = r[0][1]; r[0][1] = r[3][1]; r[3][1] = t;
        t = r[1][0]; r[1][0] = r[2][0]; r[2][0] = t;
        t = r[1][1]; r[1][1] = r[2][1]; r[2][1] = t;
    }
    if (r[0][0] + r[1][0] > w && r[0][0] + r[1][0] > 0) {
        t = w / (r[0][0] + r[1][0]);
        if (t < f) f = t;
    }
    if (r[3][0] + r[2][0] > w && r[3][0] + r[2][0] > 0) {
        t = w / (r[3][0] + r[2][0]);
        if (t < f) f = t;
    }
    if (r[0][1] + r[3][1] > h && r[0][1] + r[3][1] > 0) {
        t = h / (r[0][1] + r[3][1]);
        if (t < f) f = t;
    }
    if (r[1][1] + r[2][1] > h && r[1][1] + r[2][1] > 0) {
        t = h / (r[1][1] + r[2][1]);
        if (t < f) f = t;
    }
    if (f < 1)
        for (i = 0; i < 4; i++) {
            r[i][0] *= f;
            r[i][1] *= f;
        }
    js_pb_move_to(b, x + r[0][0], y);
    js_pb_line_to(b, x + w - r[1][0], y);
    js_pb_arc(b, x + w - r[1][0], y + r[1][1], r[1][0],
              r[1][1], 0, -1.5707963267948966, 0, 0);
    js_pb_line_to(b, x + w, y + h - r[2][1]);
    js_pb_arc(b, x + w - r[2][0], y + h - r[2][1],
              r[2][0], r[2][1], 0, 0, 1.5707963267948966,
              0);
    js_pb_line_to(b, x + r[3][0], y + h);
    js_pb_arc(b, x + r[3][0], y + h - r[3][1], r[3][0],
              r[3][1], 0, 1.5707963267948966,
              3.141592653589793, 0);
    js_pb_line_to(b, x, y + r[0][1]);
    js_pb_arc(b, x + r[0][0], y + r[0][1], r[0][0],
              r[0][1], 0, 3.141592653589793,
              4.71238898038469, 0);
    js_pb_close(b);
    b->curx = x + r[0][0];
    b->cury = y;
    b->has_cur = 1;
}
/* one radius value: a number (rx = ry) or a
   DOMPointInit {x, y}. Returns 0 ok, -1 RangeError
   (negative / non-finite). */
static int js_cx_one_radius(JSContext *ctx, JSValueConst v,
                            double *rx, double *ry)
{
    double d;
    if (JS_IsObject(v)) {
        JSValue xv = JS_GetPropertyStr(ctx, v, "x");
        JSValue yv = JS_GetPropertyStr(ctx, v, "y");
        *rx = 0;
        *ry = 0;
        if (!JS_IsUndefined(xv) &&
            JS_ToFloat64(ctx, rx, xv) < 0)
            *rx = -1;
        if (!JS_IsUndefined(yv) &&
            JS_ToFloat64(ctx, ry, yv) < 0)
            *ry = -1;
        JS_FreeValue(ctx, xv);
        JS_FreeValue(ctx, yv);
    } else {
        if (JS_ToFloat64(ctx, &d, v) < 0)
            return -1;
        *rx = d;
        *ry = d;
    }
    if (!(*rx == *rx) || !(*ry == *ry) || *rx < 0 ||
        *ry < 0 || *rx > 1e9 || *ry > 1e9)
        return -1;
    return 0;
}
/* parse roundRect's radii argument into tl/tr/br/bl.
   Returns 0 ok, -1 RangeError. Absent/undefined radii
   are all zero; an Array of 1-4 radii expands per
   spec ([a] all, [a,b] tl/br + tr/bl, [a,b,c] tl,
   tr/bl, br); a bare number or {x,y} is one radius. */
static int js_cx_radii(JSContext *ctx, int argc,
                       JSValueConst *argv, int i,
                       double radii[4][2])
{
    double one[4][2];
    int n = 1, k;
    for (k = 0; k < 4; k++)
        radii[k][0] = radii[k][1] = 0;
    if (i >= argc || JS_IsUndefined(argv[i]))
        return 0;
    if (JS_IsArray(ctx, argv[i])) {
        JSValue lv = JS_GetPropertyStr(ctx, argv[i],
                                       "length");
        int len = -1;
        if (JS_ToInt32(ctx, &len, lv) < 0)
            len = -1;
        JS_FreeValue(ctx, lv);
        if (len < 1 || len > 4)
            return -1;
        n = len;
        for (k = 0; k < n; k++) {
            JSValue ev = JS_GetPropertyUint32(
                ctx, argv[i], (uint32_t)k);
            int rc = js_cx_one_radius(ctx, ev, &one[k][0],
                                      &one[k][1]);
            JS_FreeValue(ctx, ev);
            if (rc < 0)
                return -1;
        }
    } else {
        if (js_cx_one_radius(ctx, argv[i], &one[0][0],
                             &one[0][1]) < 0)
            return -1;
        n = 1;
    }
    /* expand to tl, tr, br, bl */
    radii[0][0] = one[0][0];
    radii[0][1] = one[0][1];
    radii[1][0] = one[n > 1 ? 1 : 0][0];
    radii[1][1] = one[n > 1 ? 1 : 0][1];
    radii[2][0] = one[n > 2 ? 2 : 0][0];
    radii[2][1] = one[n > 2 ? 2 : 0][1];
    radii[3][0] = one[n > 3 ? 3 : (n > 1 ? 1 : 0)][0];
    radii[3][1] = one[n > 3 ? 3 : (n > 1 ? 1 : 0)][1];
    return 0;
}
/* shared roundRect argument handling: returns 1 when
   the path was added, 0 for the silent non-finite
   return, -1 for RangeError */
static int js_cx_round_rect_args(JSContext *ctx, int argc,
                                 JSValueConst *argv,
                                 struct js_pb *b)
{
    double x, y, w, h, radii[4][2];
    int i;
    double *dst[4];
    dst[0] = &x; dst[1] = &y; dst[2] = &w; dst[3] = &h;
    for (i = 0; i < 4; i++) {
        if (i >= argc ||
            JS_ToFloat64(ctx, dst[i], argv[i]) < 0 ||
            !(*dst[i] == *dst[i]) || *dst[i] > 1e9 ||
            *dst[i] < -1e9)
            return 0;
    }
    if (js_cx_radii(ctx, argc, argv, 4, radii) < 0)
        return -1;
    js_pb_round_rect(b, x, y, w, h, radii);
    return 1;
}

/* returns -1 on a negative radius (RangeError upstream) */
static int js_pb_arc(struct js_pb *b, double x, double y,
                     double rx, double ry, double rot,
                     double a0, double a1, int ccw)
{
    double sweep;
    int i, segs;
    if (rx < 0 || ry < 0)
        return -1;
    sweep = a1 - a0;
    if (!ccw) {
        while (sweep < 0)
            sweep += 6.283185307179586;
        if (sweep > 6.283185307179586)
            sweep = 6.283185307179586;
    } else {
        while (sweep > 0)
            sweep -= 6.283185307179586;
        if (sweep < -6.283185307179586)
            sweep = -6.283185307179586;
    }
    segs = (int)(fabs(sweep) * (rx > ry ? rx : ry) / 3) + 8;
    if (segs < 8)
        segs = 8;
    if (segs > 256)
        segs = 256;
    for (i = 0; i <= segs; i++) {
        double a = a0 + sweep * i / segs;
        double ex = rx * cos(a), ey = ry * sin(a);
        double px = x + ex * cos(rot) - ey * sin(rot);
        double py = y + ex * sin(rot) + ey * cos(rot);
        if (i == 0 && !b->has_cur)
            js_pb_move_to(b, px, py);
        else
            js_pb_line_to(b, px, py);
    }
    return 0;
}
static void js_pb_quad(struct js_pb *b, double cpx,
                       double cpy, double x, double y)
{
    double x0, y0;
    int i;
    if (!b->has_cur)
        js_pb_move_to(b, cpx, cpy);
    x0 = b->curx;
    y0 = b->cury;
    for (i = 1; i <= 16; i++) {
        double u = i / 16.0, v = 1 - u;
        js_pb_line_to(b, v * v * x0 + 2 * v * u * cpx +
                             u * u * x,
                      v * v * y0 + 2 * v * u * cpy +
                          u * u * y);
    }
}
static void js_pb_bezier(struct js_pb *b, double c1x,
                         double c1y, double c2x,
                         double c2y, double x, double y)
{
    double x0, y0;
    int i;
    if (!b->has_cur)
        js_pb_move_to(b, c1x, c1y);
    x0 = b->curx;
    y0 = b->cury;
    for (i = 1; i <= 24; i++) {
        double u = i / 24.0, v = 1 - u;
        js_pb_line_to(
            b,
            v * v * v * x0 + 3 * v * v * u * c1x +
                3 * v * u * u * c2x + u * u * u * x,
            v * v * v * y0 + 3 * v * v * u * c1y +
                3 * v * u * u * c2y + u * u * u * y);
    }
}

/* a Path2D: user-space subpaths of flattened points */
struct js_path2d {
    double *pts; /* x/y pairs */
    int npts, cappts;
    int *starts, *lens, *closed;
    int nsub, capsub;
    int has_cur;
    double curx, cury;
};
static void js_p2_free(struct js_path2d *p)
{
    if (!p)
        return;
    free(p->pts);
    free(p->starts);
    free(p->lens);
    free(p->closed);
    free(p);
}
static void js_p2_finalizer(JSRuntime *rt, JSValue val)
{
    js_p2_free((struct js_path2d *)JS_GetOpaque(
        val, g_p2_class_id));
    (void)rt;
}
static struct js_path2d *js_p2_of(JSContext *ctx,
                                  JSValueConst t)
{
    (void)ctx;
    return (struct js_path2d *)JS_GetOpaque(t,
                                            g_p2_class_id);
}
static int js_p2_push(struct js_path2d *p, double x,
                      double y)
{
    if (p->nsub == 0 || p->npts >= JS_CX_MAXPTS)
        return 0;
    if (p->npts >= p->cappts) {
        int ncap = p->cappts ? p->cappts * 2 : 256;
        double *np;
        if (ncap > JS_CX_MAXPTS)
            ncap = JS_CX_MAXPTS;
        np = (double *)realloc(p->pts,
                               (size_t)ncap * 2 *
                                   sizeof(double));
        if (!np)
            return 0;
        p->pts = np;
        p->cappts = ncap;
    }
    p->pts[p->npts * 2] = x;
    p->pts[p->npts * 2 + 1] = y;
    p->npts++;
    p->lens[p->nsub - 1]++;
    return 1;
}
static void js_p2_sink_move(void *ud, double x, double y)
{
    struct js_path2d *p = (struct js_path2d *)ud;
    if (p->nsub >= JS_CX_MAXSUB)
        return;
    if (p->nsub >= p->capsub) {
        int ncap = p->capsub ? p->capsub * 2 : 16;
        int *ns, *nl, *nc;
        if (ncap > JS_CX_MAXSUB)
            ncap = JS_CX_MAXSUB;
        ns = (int *)realloc(p->starts,
                            (size_t)ncap * sizeof(int));
        nl = (int *)realloc(p->lens,
                            (size_t)ncap * sizeof(int));
        nc = (int *)realloc(p->closed,
                            (size_t)ncap * sizeof(int));
        if (!ns || !nl || !nc)
            return;
        p->starts = ns;
        p->lens = nl;
        p->closed = nc;
        p->capsub = ncap;
    }
    p->starts[p->nsub] = p->npts;
    p->lens[p->nsub] = 0;
    p->closed[p->nsub] = 0;
    p->nsub++;
    js_p2_push(p, x, y);
}
static void js_p2_sink_line(void *ud, double x, double y)
{
    struct js_path2d *p = (struct js_path2d *)ud;
    if (p->nsub == 0)
        js_p2_sink_move(ud, x, y);
    else
        js_p2_push(p, x, y);
}
static void js_p2_sink_close(void *ud)
{
    struct js_path2d *p = (struct js_path2d *)ud;
    if (p->nsub > 0 && p->lens[p->nsub - 1] > 0)
        p->closed[p->nsub - 1] = 1;
}
static void js_p2_pb_init(struct js_pb *b,
                          struct js_path2d *p)
{
    b->ud = p;
    b->move = js_p2_sink_move;
    b->line = js_p2_sink_line;
    b->close = js_p2_sink_close;
    b->has_cur = p->has_cur;
    b->curx = p->curx;
    b->cury = p->cury;
}
static void js_p2_pb_done(struct js_pb *b,
                          struct js_path2d *p)
{
    p->has_cur = b->has_cur;
    p->curx = b->curx;
    p->cury = b->cury;
    /* closePath moves the current point to the subpath
       start; the builder does not track that, so a
       closed last subpath re-anchors here */
    if (p->nsub > 0 && p->closed[p->nsub - 1] &&
        p->lens[p->nsub - 1] > 0) {
        /* only when the builder's point is the close
           target's predecessor - approximated by always
           re-anchoring after an explicit close; rect()
           and arc() set cur themselves after closing,
           and their last point differs from the start,
           so check closeness to the final point */
        int s = p->starts[p->nsub - 1];
        int e = s + p->lens[p->nsub - 1] - 1;
        if (fabs(p->curx - p->pts[e * 2]) < 1e-9 &&
            fabs(p->cury - p->pts[e * 2 + 1]) < 1e-9) {
            p->curx = p->pts[s * 2];
            p->cury = p->pts[s * 2 + 1];
        }
    }
}

/* SVG path string -> Path2D. Full command set
   M/m L/l H/h V/v C/c S/s Q/q T/t A/a Z/z with implicit
   repetition and implicit lineto after moveto.
   Returns 0 ok, -1 on a syntax error. */
struct js_svgp {
    const char *s;
    struct js_pb *b;
    double sx, sy;   /* subpath start */
    double pcx, pcy; /* previous cubic control */
    double pqx, pqy; /* previous quad control */
    int prev;        /* previous command class */
};
static void js_svgp_ws(struct js_svgp *g)
{
    while (*g->s == ' ' || *g->s == '\t' || *g->s == '\n' ||
           *g->s == '\r' || *g->s == ',')
        g->s++;
}
static int js_svgp_num(struct js_svgp *g, double *out)
{
    char *end;
    js_svgp_ws(g);
    if (!((*g->s >= '0' && *g->s <= '9') || *g->s == '.' ||
          *g->s == '-' || *g->s == '+'))
        return -1;
    *out = strtod(g->s, &end);
    if (end == g->s)
        return -1;
    g->s = end;
    return 0;
}
static int js_svgp_flag(struct js_svgp *g, int *out)
{
    js_svgp_ws(g);
    if (*g->s != '0' && *g->s != '1')
        return -1;
    *out = *g->s - '0';
    g->s++;
    return 0;
}
/* elliptical arc, endpoint to center parametrization */
static void js_svgp_arc(struct js_svgp *g, double rx,
                        double ry, double rot, int large,
                        int sweep, double x, double y)
{
    double x0 = g->b->curx, y0 = g->b->cury;
    double phi = rot * 3.141592653589793 / 180.0;
    double cp = cos(phi), sp = sin(phi);
    double dx = (x0 - x) / 2, dy = (y0 - y) / 2;
    double x1p = cp * dx + sp * dy;
    double y1p = -sp * dx + cp * dy;
    double lam, num, den, co, cxp, cyp, cx, cy;
    double th0, dth;
    int i, segs;
    if (rx == 0 || ry == 0) {
        js_pb_line_to(g->b, x, y);
        return;
    }
    if (rx < 0)
        rx = -rx;
    if (ry < 0)
        ry = -ry;
    lam = x1p * x1p / (rx * rx) + y1p * y1p / (ry * ry);
    if (lam > 1) {
        double k = sqrt(lam);
        rx *= k;
        ry *= k;
    }
    num = rx * rx * ry * ry - rx * rx * y1p * y1p -
          ry * ry * x1p * x1p;
    den = rx * rx * y1p * y1p + ry * ry * x1p * x1p;
    co = den > 0 && num > 0 ? sqrt(num / den) : 0;
    if (large == sweep)
        co = -co;
    cxp = co * rx * y1p / ry;
    cyp = -co * ry * x1p / rx;
    cx = cp * cxp - sp * cyp + (x0 + x) / 2;
    cy = sp * cxp + cp * cyp + (y0 + y) / 2;
    th0 = atan2((y1p - cyp) / ry, (x1p - cxp) / rx);
    dth = atan2((-y1p - cyp) / ry, (-x1p - cxp) / rx) -
          th0;
    while (dth < 0)
        dth += 6.283185307179586;
    if (!sweep && dth > 0)
        dth -= 6.283185307179586;
    segs = (int)(fabs(dth) * (rx > ry ? rx : ry) / 3) + 8;
    if (segs < 8)
        segs = 8;
    if (segs > 256)
        segs = 256;
    for (i = 1; i <= segs; i++) {
        double t = th0 + dth * i / segs;
        double ex = rx * cos(t), ey = ry * sin(t);
        js_pb_line_to(g->b, cx + ex * cp - ey * sp,
                      cy + ex * sp + ey * cp);
    }
}
static int js_p2_parse_svg(struct js_path2d *p,
                           const char *s)
{
    struct js_pb b;
    struct js_svgp g;
    int cmd = 0;
    js_p2_pb_init(&b, p);
    g.s = s;
    g.b = &b;
    g.sx = g.sy = g.pcx = g.pcy = g.pqx = g.pqy = 0;
    g.prev = 0;
    for (;;) {
        double v[7];
        int rel, i, n;
        js_svgp_ws(&g);
        if (!*g.s)
            break;
        if ((*g.s >= 'A' && *g.s <= 'Z') ||
            (*g.s >= 'a' && *g.s <= 'z')) {
            cmd = *g.s++;
            if (cmd == 'Z' || cmd == 'z') {
                js_pb_close(&b);
                b.curx = g.sx;
                b.cury = g.sy;
                g.prev = 'Z';
                cmd = 0;
                continue;
            }
        } else if (!cmd) {
            return -1;
        }
        rel = cmd >= 'a' && cmd <= 'z';
        switch (rel ? cmd - 'a' + 'A' : cmd) {
        case 'M':
        case 'L':
        case 'T':
            n = 2;
            break;
        case 'H':
        case 'V':
            n = 1;
            break;
        case 'C':
            n = 6;
            break;
        case 'S':
        case 'Q':
            n = 4;
            break;
        case 'A':
            n = 7;
            break;
        default:
            return -1;
        }
        for (i = 0; i < n; i++) {
            if (n == 7 && (i == 3 || i == 4)) {
                int f;
                if (js_svgp_flag(&g, &f) < 0)
                    return -1;
                v[i] = f;
            } else if (js_svgp_num(&g, &v[i]) < 0) {
                return -1;
            }
        }
        {
            double cx0 = b.has_cur ? b.curx : 0;
            double cy0 = b.has_cur ? b.cury : 0;
            double ox = rel ? cx0 : 0, oy = rel ? cy0 : 0;
            int up = rel ? cmd - 'a' + 'A' : cmd;
            if (up == 'M') {
                js_pb_move_to(&b, v[0] + ox, v[1] + oy);
                g.sx = b.curx;
                g.sy = b.cury;
                cmd = rel ? 'l' : 'L'; /* implicit lineto */
            } else if (up == 'L') {
                if (!b.has_cur)
                    js_pb_move_to(&b, v[0] + ox, v[1] + oy);
                else
                    js_pb_line_to(&b, v[0] + ox, v[1] + oy);
            } else if (up == 'H') {
                js_pb_line_to(&b, v[0] + ox, cy0);
            } else if (up == 'V') {
                js_pb_line_to(&b, cx0, v[0] + oy);
            } else if (up == 'C') {
                js_pb_bezier(&b, v[0] + ox, v[1] + oy,
                             v[2] + ox, v[3] + oy,
                             v[4] + ox, v[5] + oy);
                g.pcx = v[2] + ox;
                g.pcy = v[3] + oy;
            } else if (up == 'S') {
                double c1x = g.prev == 'C' || g.prev == 'S'
                                 ? 2 * cx0 - g.pcx
                                 : cx0;
                double c1y = g.prev == 'C' || g.prev == 'S'
                                 ? 2 * cy0 - g.pcy
                                 : cy0;
                js_pb_bezier(&b, c1x, c1y, v[0] + ox,
                             v[1] + oy, v[2] + ox,
                             v[3] + oy);
                g.pcx = v[0] + ox;
                g.pcy = v[1] + oy;
            } else if (up == 'Q') {
                js_pb_quad(&b, v[0] + ox, v[1] + oy,
                           v[2] + ox, v[3] + oy);
                g.pqx = v[0] + ox;
                g.pqy = v[1] + oy;
            } else if (up == 'T') {
                double qx = g.prev == 'Q' || g.prev == 'T'
                                ? 2 * cx0 - g.pqx
                                : cx0;
                double qy = g.prev == 'Q' || g.prev == 'T'
                                ? 2 * cy0 - g.pqy
                                : cy0;
                js_pb_quad(&b, qx, qy, v[0] + ox,
                           v[1] + oy);
                g.pqx = qx;
                g.pqy = qy;
            } else if (up == 'A') {
                if (!b.has_cur)
                    js_pb_move_to(&b, 0, 0);
                js_svgp_arc(&g, v[0], v[1], v[2], (int)v[3],
                            (int)v[4], v[5] + ox,
                            v[6] + oy);
            }
            g.prev = up;
        }
    }
    js_p2_pb_done(&b, p);
    return 0;
}

static JSValue js_p2_wrap(JSContext *ctx,
                          struct js_path2d *p)
{
    JSValue o = JS_NewObjectClass(ctx, g_p2_class_id);
    if (JS_IsException(o)) {
        js_p2_free(p);
        return o;
    }
    JS_SetOpaque(o, p);
    return o;
}
static JSValue js_p2_ctor(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    struct js_path2d *p =
        (struct js_path2d *)calloc(1, sizeof *p);
    (void)this_val;
    if (!p)
        return JS_ThrowOutOfMemory(ctx);
    if (argc >= 1 && !JS_IsUndefined(argv[0])) {
        struct js_path2d *src = js_p2_of(ctx, argv[0]);
        if (src) {
            int i;
            for (i = 0; i < src->nsub; i++) {
                int j;
                for (j = 0; j < src->lens[i]; j++) {
                    double x =
                        src->pts[(src->starts[i] + j) * 2];
                    double y =
                        src->pts[(src->starts[i] + j) * 2 +
                                 1];
                    if (j == 0)
                        js_p2_sink_move(p, x, y);
                    else
                        js_p2_sink_line(p, x, y);
                }
                if (src->closed[i])
                    js_p2_sink_close(p);
            }
            p->has_cur = src->has_cur;
            p->curx = src->curx;
            p->cury = src->cury;
        } else if (JS_IsString(argv[0])) {
            const char *s = JS_ToCString(ctx, argv[0]);
            int rc = s ? js_p2_parse_svg(p, s) : -1;
            if (s)
                JS_FreeCString(ctx, s);
            if (rc < 0) {
                js_p2_free(p);
                return JS_ThrowSyntaxError(
                    ctx, "invalid SVG path");
            }
        } else {
            js_p2_free(p);
            return JS_ThrowTypeError(
                ctx, "Path2D argument must be a Path2D or "
                     "an SVG path string");
        }
    }
    return js_p2_wrap(ctx, p);
}
static JSValue js_p2_move_to(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct js_path2d *p = js_p2_of(ctx, t);
    struct js_pb b;
    if (!p)
        return JS_UNDEFINED;
    js_p2_pb_init(&b, p);
    js_pb_move_to(&b, js_cx_num(ctx, argc, argv, 0, 0),
                  js_cx_num(ctx, argc, argv, 1, 0));
    js_p2_pb_done(&b, p);
    return JS_UNDEFINED;
}
static JSValue js_p2_line_to(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct js_path2d *p = js_p2_of(ctx, t);
    struct js_pb b;
    if (!p)
        return JS_UNDEFINED;
    js_p2_pb_init(&b, p);
    js_pb_line_to(&b, js_cx_num(ctx, argc, argv, 0, 0),
                  js_cx_num(ctx, argc, argv, 1, 0));
    js_p2_pb_done(&b, p);
    return JS_UNDEFINED;
}
static JSValue js_p2_close(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv)
{
    struct js_path2d *p = js_p2_of(ctx, t);
    struct js_pb b;
    (void)argc;
    (void)argv;
    if (!p)
        return JS_UNDEFINED;
    js_p2_pb_init(&b, p);
    js_pb_close(&b);
    if (p->nsub > 0 && p->lens[p->nsub - 1] > 0) {
        int s = p->starts[p->nsub - 1];
        b.curx = p->pts[s * 2];
        b.cury = p->pts[s * 2 + 1];
    }
    js_p2_pb_done(&b, p);
    return JS_UNDEFINED;
}
static JSValue js_p2_rect(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    struct js_path2d *p = js_p2_of(ctx, t);
    struct js_pb b;
    if (!p)
        return JS_UNDEFINED;
    js_p2_pb_init(&b, p);
    js_pb_rect(&b, js_cx_num(ctx, argc, argv, 0, 0),
               js_cx_num(ctx, argc, argv, 1, 0),
               js_cx_num(ctx, argc, argv, 2, 0),
               js_cx_num(ctx, argc, argv, 3, 0));
    js_p2_pb_done(&b, p);
    return JS_UNDEFINED;
}
static JSValue js_p2_round_rect(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    struct js_path2d *p = js_p2_of(ctx, t);
    struct js_pb b;
    int rc;
    if (!p)
        return JS_UNDEFINED;
    js_p2_pb_init(&b, p);
    rc = js_cx_round_rect_args(ctx, argc, argv, &b);
    if (rc < 0)
        return JS_ThrowRangeError(
            ctx, "roundRect radius is negative or the "
                 "radii list is empty or too long");
    js_p2_pb_done(&b, p);
    return JS_UNDEFINED;
}
static JSValue js_p2_arc_common(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv,
                                int ellipse)
{
    struct js_path2d *p = js_p2_of(ctx, t);
    struct js_pb b;
    double x, y, rx, ry, rot, a0, a1;
    int ccw = 0;
    if (!p)
        return JS_UNDEFINED;
    x = js_cx_num(ctx, argc, argv, 0, 0);
    y = js_cx_num(ctx, argc, argv, 1, 0);
    rx = js_cx_num(ctx, argc, argv, 2, 0);
    if (ellipse) {
        ry = js_cx_num(ctx, argc, argv, 3, 0);
        rot = js_cx_num(ctx, argc, argv, 4, 0);
        a0 = js_cx_num(ctx, argc, argv, 5, 0);
        a1 = js_cx_num(ctx, argc, argv, 6, 0);
        if (argc > 7)
            ccw = JS_ToBool(ctx, argv[7]);
    } else {
        ry = rx;
        rot = 0;
        a0 = js_cx_num(ctx, argc, argv, 3, 0);
        a1 = js_cx_num(ctx, argc, argv, 4, 0);
        if (argc > 5)
            ccw = JS_ToBool(ctx, argv[5]);
    }
    js_p2_pb_init(&b, p);
    if (js_pb_arc(&b, x, y, rx, ry, rot, a0, a1, ccw) < 0)
        return JS_ThrowRangeError(
            ctx, "The radius provided is negative");
    js_p2_pb_done(&b, p);
    return JS_UNDEFINED;
}
static JSValue js_p2_arc(JSContext *ctx, JSValueConst t,
                         int argc, JSValueConst *argv)
{
    return js_p2_arc_common(ctx, t, argc, argv, 0);
}
static JSValue js_p2_ellipse(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    return js_p2_arc_common(ctx, t, argc, argv, 1);
}
static JSValue js_p2_quad(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    struct js_path2d *p = js_p2_of(ctx, t);
    struct js_pb b;
    if (!p)
        return JS_UNDEFINED;
    js_p2_pb_init(&b, p);
    js_pb_quad(&b, js_cx_num(ctx, argc, argv, 0, 0),
               js_cx_num(ctx, argc, argv, 1, 0),
               js_cx_num(ctx, argc, argv, 2, 0),
               js_cx_num(ctx, argc, argv, 3, 0));
    js_p2_pb_done(&b, p);
    return JS_UNDEFINED;
}
static JSValue js_p2_bezier(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    struct js_path2d *p = js_p2_of(ctx, t);
    struct js_pb b;
    if (!p)
        return JS_UNDEFINED;
    js_p2_pb_init(&b, p);
    js_pb_bezier(&b, js_cx_num(ctx, argc, argv, 0, 0),
                 js_cx_num(ctx, argc, argv, 1, 0),
                 js_cx_num(ctx, argc, argv, 2, 0),
                 js_cx_num(ctx, argc, argv, 3, 0),
                 js_cx_num(ctx, argc, argv, 4, 0),
                 js_cx_num(ctx, argc, argv, 5, 0));
    js_p2_pb_done(&b, p);
    return JS_UNDEFINED;
}
static double js_p2_xform_prop(JSContext *ctx,
                               JSValueConst o,
                               const char *name, double dflt)
{
    JSValue v = JS_GetPropertyStr(ctx, o, name);
    double d = dflt;
    if (!JS_IsUndefined(v) && JS_ToFloat64(ctx, &d, v) < 0)
        d = dflt;
    JS_FreeValue(ctx, v);
    return d == d ? d : dflt;
}
static JSValue js_p2_add_path(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    struct js_path2d *p = js_p2_of(ctx, t);
    struct js_path2d *src;
    double m[6] = {1, 0, 0, 1, 0, 0};
    int i;
    if (!p)
        return JS_UNDEFINED;
    src = argc >= 1 ? js_p2_of(ctx, argv[0]) : 0;
    if (!src)
        return JS_ThrowTypeError(
            ctx, "addPath argument must be a Path2D");
    if (argc >= 2 && JS_IsObject(argv[1])) {
        m[0] = js_p2_xform_prop(ctx, argv[1], "a", 1);
        m[1] = js_p2_xform_prop(ctx, argv[1], "b", 0);
        m[2] = js_p2_xform_prop(ctx, argv[1], "c", 0);
        m[3] = js_p2_xform_prop(ctx, argv[1], "d", 1);
        m[4] = js_p2_xform_prop(ctx, argv[1], "e", 0);
        m[5] = js_p2_xform_prop(ctx, argv[1], "f", 0);
    }
    /* snapshot the source first: addPath(self) must not
       chase its own tail */
    {
        int nsub = src->nsub, npts = src->npts;
        double *pts = 0;
        int *starts = 0, *lens = 0, *closed = 0;
        if (npts > 0) {
            pts = (double *)malloc((size_t)npts * 2 *
                                   sizeof(double));
            starts = (int *)malloc((size_t)nsub *
                                   sizeof(int));
            lens = (int *)malloc((size_t)nsub *
                                 sizeof(int));
            closed = (int *)malloc((size_t)nsub *
                                   sizeof(int));
            if (!pts || !starts || !lens || !closed) {
                free(pts);
                free(starts);
                free(lens);
                free(closed);
                return JS_ThrowOutOfMemory(ctx);
            }
            memcpy(pts, src->pts,
                   (size_t)npts * 2 * sizeof(double));
            memcpy(starts, src->starts,
                   (size_t)nsub * sizeof(int));
            memcpy(lens, src->lens,
                   (size_t)nsub * sizeof(int));
            memcpy(closed, src->closed,
                   (size_t)nsub * sizeof(int));
        }
        for (i = 0; i < nsub; i++) {
            int j;
            for (j = 0; j < lens[i]; j++) {
                double x = pts[(starts[i] + j) * 2];
                double y = pts[(starts[i] + j) * 2 + 1];
                double tx = m[0] * x + m[2] * y + m[4];
                double ty = m[1] * x + m[3] * y + m[5];
                if (j == 0)
                    js_p2_sink_move(p, tx, ty);
                else
                    js_p2_sink_line(p, tx, ty);
                p->curx = tx;
                p->cury = ty;
                p->has_cur = 1;
            }
            if (closed[i])
                js_p2_sink_close(p);
        }
        free(pts);
        free(starts);
        free(lens);
        free(closed);
    }
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry js_p2_proto_funcs[] = {
    JS_CFUNC_DEF("moveTo", 2, js_p2_move_to),
    JS_CFUNC_DEF("lineTo", 2, js_p2_line_to),
    JS_CFUNC_DEF("closePath", 0, js_p2_close),
    JS_CFUNC_DEF("rect", 4, js_p2_rect),
    JS_CFUNC_DEF("roundRect", 4, js_p2_round_rect),
    JS_CFUNC_DEF("arc", 5, js_p2_arc),
    JS_CFUNC_DEF("ellipse", 7, js_p2_ellipse),
    JS_CFUNC_DEF("quadraticCurveTo", 4, js_p2_quad),
    JS_CFUNC_DEF("bezierCurveTo", 6, js_p2_bezier),
    JS_CFUNC_DEF("addPath", 1, js_p2_add_path),
};

/* Path2D -> device-space milli points under the current
   transform. Caller frees all four arrays. Returns the
   subpath count or -1 on OOM. */
static int js_p2_to_device(struct js_canvas *C,
                           struct js_path2d *p, int **pts,
                           int **starts, int **lens,
                           int **closed)
{
    int i;
    *pts = (int *)malloc(
        (size_t)(p->npts > 0 ? p->npts * 2 : 1) *
        sizeof(int));
    *starts = (int *)malloc(
        (size_t)(p->nsub > 0 ? p->nsub : 1) * sizeof(int));
    *lens = (int *)malloc(
        (size_t)(p->nsub > 0 ? p->nsub : 1) * sizeof(int));
    *closed = (int *)malloc(
        (size_t)(p->nsub > 0 ? p->nsub : 1) * sizeof(int));
    if (!*pts || !*starts || !*lens || !*closed) {
        free(*pts);
        free(*starts);
        free(*lens);
        free(*closed);
        return -1;
    }
    for (i = 0; i < p->npts; i++) {
        double x = p->pts[i * 2], y = p->pts[i * 2 + 1];
        double dx = C->st.m[0] * x + C->st.m[2] * y +
                    C->st.m[4];
        double dy = C->st.m[1] * x + C->st.m[3] * y +
                    C->st.m[5];
        (*pts)[i * 2] = js_cx_milli(dx);
        (*pts)[i * 2 + 1] = js_cx_milli(dy);
    }
    for (i = 0; i < p->nsub; i++) {
        (*starts)[i] = p->starts[i];
        (*lens)[i] = p->lens[i];
        (*closed)[i] = p->closed[i];
    }
    return p->nsub;
}

/* point-in-path over device-space milli points; the
   test point is in canvas coordinates (the transform
   applies to a Path2D's points, not to the point) */
static int js_cx_point_in(const int *pts, const int *starts,
                          const int *lens, int nsub,
                          double px, double py,
                          int evenodd)
{
    double X = px * 1000, Y = py * 1000;
    int wind = 0, cross = 0, s, i;
    for (s = 0; s < nsub; s++) {
        int n = lens[s];
        for (i = 0; i < n; i++) {
            int j = (i + 1) % n;
            double x0 = pts[(starts[s] + i) * 2];
            double y0 = pts[(starts[s] + i) * 2 + 1];
            double x1 = pts[(starts[s] + j) * 2];
            double y1 = pts[(starts[s] + j) * 2 + 1];
            double xi;
            if (y0 <= Y && y1 > Y) {
                xi = x0 + (Y - y0) * (x1 - x0) / (y1 - y0);
                if (xi > X) {
                    wind++;
                    cross++;
                }
            } else if (y1 <= Y && y0 > Y) {
                xi = x0 + (Y - y0) * (x1 - x0) / (y1 - y0);
                if (xi > X) {
                    wind--;
                    cross++;
                }
            }
        }
    }
    return evenodd ? (cross & 1) : (wind != 0);
}
static int js_cx_point_in_stroke(const int *pts,
                                 const int *starts,
                                 const int *lens,
                                 const int *closed,
                                 int nsub, double px,
                                 double py, double half_milli)
{
    double X = px * 1000, Y = py * 1000;
    int s, i;
    for (s = 0; s < nsub; s++) {
        int n = lens[s];
        int nseg = closed[s] ? n : n - 1;
        if (n == 1)
            nseg = 1;
        for (i = 0; i < nseg; i++) {
            int j = (i + 1) % n;
            double x0 = pts[(starts[s] + i) * 2];
            double y0 = pts[(starts[s] + i) * 2 + 1];
            double x1 = pts[(starts[s] + j) * 2];
            double y1 = pts[(starts[s] + j) * 2 + 1];
            double dx = x1 - x0, dy = y1 - y0;
            double len2 = dx * dx + dy * dy, t = 0;
            double qx, qy, ddx, ddy;
            if (len2 > 0) {
                t = ((X - x0) * dx + (Y - y0) * dy) / len2;
                if (t < 0)
                    t = 0;
                if (t > 1)
                    t = 1;
            }
            qx = x0 + t * dx;
            qy = y0 + t * dy;
            ddx = X - qx;
            ddy = Y - qy;
            if (ddx * ddx + ddy * ddy <=
                half_milli * half_milli)
                return 1;
        }
    }
    return 0;
}
static JSValue js_cx_is_point_in_path(JSContext *ctx,
                                      JSValueConst t,
                                      int argc,
                                      JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    struct js_path2d *p = 0;
    int ai = 0, evenodd = 0, inside = 0;
    double x, y;
    if (!C)
        return JS_FALSE;
    if (argc >= 1 && (p = js_p2_of(ctx, argv[0])) != 0)
        ai = 1;
    x = js_cx_num(ctx, argc, argv, ai, 0);
    y = js_cx_num(ctx, argc, argv, ai + 1, 0);
    if (argc > ai + 2) {
        const char *s = JS_ToCString(ctx, argv[ai + 2]);
        if (s && strcmp(s, "evenodd") == 0)
            evenodd = 1;
        if (s)
            JS_FreeCString(ctx, s);
    }
    if (p) {
        int *pts, *starts, *lens, *closed, nsub;
        nsub = js_p2_to_device(C, p, &pts, &starts, &lens,
                               &closed);
        if (nsub >= 0) {
            inside = js_cx_point_in(pts, starts, lens,
                                    nsub, x, y, evenodd);
            free(pts);
            free(starts);
            free(lens);
            free(closed);
        }
    } else {
        inside = js_cx_point_in(C->pts, C->starts, C->lens,
                                C->nsub, x, y, evenodd);
    }
    return inside ? JS_TRUE : JS_FALSE;
}
static JSValue js_cx_is_point_in_stroke(JSContext *ctx,
                                        JSValueConst t,
                                        int argc,
                                        JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    struct js_path2d *p = 0;
    int ai = 0, inside = 0;
    double x, y, sx, sy, half;
    if (!C)
        return JS_FALSE;
    if (argc >= 1 && (p = js_p2_of(ctx, argv[0])) != 0)
        ai = 1;
    x = js_cx_num(ctx, argc, argv, ai, 0);
    y = js_cx_num(ctx, argc, argv, ai + 1, 0);
    sx = sqrt(C->st.m[0] * C->st.m[0] +
              C->st.m[1] * C->st.m[1]);
    sy = sqrt(C->st.m[2] * C->st.m[2] +
              C->st.m[3] * C->st.m[3]);
    half = C->st.lw * (sx + sy) / 4 * 1000;
    if (p) {
        int *pts, *starts, *lens, *closed, nsub;
        nsub = js_p2_to_device(C, p, &pts, &starts, &lens,
                               &closed);
        if (nsub >= 0) {
            inside = js_cx_point_in_stroke(
                pts, starts, lens, closed, nsub, x, y, half);
            free(pts);
            free(starts);
            free(lens);
            free(closed);
        }
    } else {
        inside = js_cx_point_in_stroke(
            C->pts, C->starts, C->lens, C->closed, C->nsub,
            x, y, half);
    }
    return inside ? JS_TRUE : JS_FALSE;
}

/* ----- colors ----- */
static const struct {
    const char *name;
    unsigned rgb;
} js_cx_names[] = {
    {"black", 0x000000}, {"silver", 0xC0C0C0},
    {"gray", 0x808080}, {"grey", 0x808080},
    {"white", 0xFFFFFF}, {"maroon", 0x800000},
    {"red", 0xFF0000}, {"purple", 0x800080},
    {"fuchsia", 0xFF00FF}, {"green", 0x008000},
    {"lime", 0x00FF00}, {"olive", 0x808000},
    {"yellow", 0xFFFF00}, {"navy", 0x000080},
    {"blue", 0x0000FF}, {"teal", 0x008080},
    {"aqua", 0x00FFFF}, {"cyan", 0x00FFFF},
    {"magenta", 0xFF00FF}, {"orange", 0xFFA500},
    {"pink", 0xFFC0CB}, {"brown", 0xA52A2A},
    {"gold", 0xFFD700}, {"violet", 0xEE82EE},
    {"indigo", 0x4B0082}, {"coral", 0xFF7F50},
    {"salmon", 0xFA8072}, {"khaki", 0xF0E68C},
    {"beige", 0xF5F5DC}, {"ivory", 0xFFFFF0},
    {"turquoise", 0x40E0D0}, {"tan", 0xD2B48C},
    {"skyblue", 0x87CEEB}, {"steelblue", 0x4682B4},
    {"seagreen", 0x2E8B57}, {"forestgreen", 0x228B22},
    {"darkgreen", 0x006400}, {"darkblue", 0x00008B},
    {"darkred", 0x8B0000}, {"darkgray", 0xA9A9A9},
    {"darkgrey", 0xA9A9A9}, {"lightgray", 0xD3D3D3},
    {"lightgrey", 0xD3D3D3}, {"lightblue", 0xADD8E6},
    {"lightgreen", 0x90EE90}, {"crimson", 0xDC143C},
    {"tomato", 0xFF6347}, {"royalblue", 0x4169E1},
    {"midnightblue", 0x191970}, {"slategray", 0x708090},
    {"dimgray", 0x696969}, {"whitesmoke", 0xF5F5F5},
    {"snow", 0xFFFAFA}, {"azure", 0xF0FFFF},
    {"lavender", 0xE6E6FA}, {"plum", 0xDDA0DD},
    {"orchid", 0xDA70D6}, {"chocolate", 0xD2691E},
    {"peru", 0xCD853F}, {"sienna", 0xA0522D},
    {"firebrick", 0xB22222}, {"goldenrod", 0xDAA520},
    {"limegreen", 0x32CD32}, {"mediumblue", 0x0000CD},
    {"springgreen", 0x00FF7F}, {"hotpink", 0xFF69B4},
    {"deeppink", 0xFF1493}, {"deepskyblue", 0x00BFFF},
    {"dodgerblue", 0x1E90FF}, {"cornflowerblue", 0x6495ED},
    {"rebeccapurple", 0x663399},
};
static int js_cx_strncmp(const char *a, const char *b, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        if (a[i] != b[i])
            return (unsigned char)a[i] - (unsigned char)b[i];
        if (!a[i])
            return 0;
    }
    return 0;
}
static int js_cx_hexv(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}
/* parse a CSS color into packed straight RGBA; 0 = not a
   color (the assignment is then ignored, per spec) */
static int js_cx_parse_color(const char *s, unsigned *out)
{
    char buf[96];
    int i, n = 0;
    for (i = 0; s[i] && n < 95; i++) {
        int c = (unsigned char)s[i];
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        buf[n++] = (char)c;
    }
    buf[n] = 0;
    while (n > 0 && (buf[n - 1] == ' ' || buf[n - 1] == '\t'))
        buf[--n] = 0;
    i = 0;
    while (buf[i] == ' ' || buf[i] == '\t')
        i++;
    if (strcmp(buf + i, "transparent") == 0) {
        *out = 0;
        return 1;
    }
    if (buf[i] == '#') {
        int len = n - i - 1, v[8], k;
        if (len != 3 && len != 4 && len != 6 && len != 8)
            return 0;
        for (k = 0; k < len; k++) {
            v[k] = js_cx_hexv(buf[i + 1 + k]);
            if (v[k] < 0)
                return 0;
        }
        if (len <= 4) {
            int r = v[0] * 17, g = v[1] * 17, b = v[2] * 17;
            int a = len == 4 ? v[3] * 17 : 255;
            *out = ((unsigned)a << 24) | ((unsigned)r << 16) |
                   ((unsigned)g << 8) | (unsigned)b;
        } else {
            int r = v[0] * 16 + v[1], g = v[2] * 16 + v[3];
            int b = v[4] * 16 + v[5];
            int a = len == 8 ? v[6] * 16 + v[7] : 255;
            *out = ((unsigned)a << 24) | ((unsigned)r << 16) |
                   ((unsigned)g << 8) | (unsigned)b;
        }
        return 1;
    }
    if (js_cx_strncmp(buf + i, "rgb", 3) == 0) {
        /* rgb()/rgba(), comma or space/slash separated;
           channels may be percents, alpha 0..1 or percent */
        const char *p = buf + i + 3;
        double ch[4];
        int nc = 0;
        if (*p == 'a')
            p++;
        if (*p != '(')
            return 0;
        p++;
        while (*p && nc < 4) {
            char *end;
            double v;
            while (*p == ' ' || *p == '\t' || *p == ',' ||
                   *p == '/')
                p++;
            if (!*p || *p == ')')
                break;
            v = strtod(p, &end);
            if (end == p)
                return 0;
            p = end;
            if (*p == '%') {
                v = nc < 3 ? v * 255 / 100 : v / 100;
                p++;
            }
            ch[nc++] = v;
        }
        if (nc < 3)
            return 0;
        {
            int r = (int)(ch[0] + 0.5), g = (int)(ch[1] + 0.5);
            int b = (int)(ch[2] + 0.5);
            double a = nc > 3 ? ch[3] : 1;
            int ai;
            if (r < 0)
                r = 0;
            if (r > 255)
                r = 255;
            if (g < 0)
                g = 0;
            if (g > 255)
                g = 255;
            if (b < 0)
                b = 0;
            if (b > 255)
                b = 255;
            if (a < 0)
                a = 0;
            if (a > 1)
                a = 1;
            ai = (int)(a * 255 + 0.5);
            *out = ((unsigned)ai << 24) | ((unsigned)r << 16) |
                   ((unsigned)g << 8) | (unsigned)b;
        }
        return 1;
    }
    for (i = 0; i < (int)(sizeof js_cx_names /
                          sizeof js_cx_names[0]);
         i++)
        if (strcmp(buf, js_cx_names[i].name) == 0) {
            *out = 0xFF000000u | js_cx_names[i].rgb;
            return 1;
        }
    /* the name table compares against the trimmed buffer;
       a leading-space name retries without it */
    {
        const char *t = buf;
        while (*t == ' ' || *t == '\t')
            t++;
        if (t != buf)
            for (i = 0; i < (int)(sizeof js_cx_names /
                                  sizeof js_cx_names[0]);
                 i++)
                if (strcmp(t, js_cx_names[i].name) == 0) {
                    *out = 0xFF000000u | js_cx_names[i].rgb;
                    return 1;
                }
    }
    return 0;
}

/* ----- CANVAS-S2: gradients, patterns, clip,
   ImageData, Blob, PNG export ----- */
static JSValue js_cx_illegal_ctor(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    (void)this_val;
    (void)argc;
    (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
static int js_cx_finite(JSContext *ctx, int argc,
                        JSValueConst *argv, int i,
                        double *out)
{
    double v;
    if (i >= argc)
        return 0;
    if (JS_ToFloat64(ctx, &v, argv[i]) < 0)
        return 0;
    if (!(v == v) || v > 1e9 || v < -1e9)
        return 0;
    *out = v;
    return 1;
}
static void js_grad_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    free(JS_GetOpaque(val, g_grad_class_id));
}
static void js_pat_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    free(JS_GetOpaque(val, g_pat_class_id));
}
static JSValue js_cx_create_linear(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    struct js_gradient *g;
    JSValue o;
    (void)t;
    g = (struct js_gradient *)calloc(1, sizeof *g);
    if (!g)
        return JS_ThrowOutOfMemory(ctx);
    g->kind = 1;
    if (!js_cx_finite(ctx, argc, argv, 0, &g->x0) ||
        !js_cx_finite(ctx, argc, argv, 1, &g->y0) ||
        !js_cx_finite(ctx, argc, argv, 2, &g->x1) ||
        !js_cx_finite(ctx, argc, argv, 3, &g->y1)) {
        free(g);
        return JS_ThrowTypeError(
            ctx, "gradient coordinates must be finite");
    }
    o = JS_NewObjectClass(ctx, g_grad_class_id);
    if (JS_IsException(o)) {
        free(g);
        return o;
    }
    JS_SetOpaque(o, g);
    return o;
}
static JSValue js_cx_create_radial(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    struct js_gradient *g;
    JSValue o;
    (void)t;
    g = (struct js_gradient *)calloc(1, sizeof *g);
    if (!g)
        return JS_ThrowOutOfMemory(ctx);
    g->kind = 2;
    if (!js_cx_finite(ctx, argc, argv, 0, &g->x0) ||
        !js_cx_finite(ctx, argc, argv, 1, &g->y0) ||
        !js_cx_finite(ctx, argc, argv, 2, &g->r0) ||
        !js_cx_finite(ctx, argc, argv, 3, &g->x1) ||
        !js_cx_finite(ctx, argc, argv, 4, &g->y1) ||
        !js_cx_finite(ctx, argc, argv, 5, &g->r1)) {
        free(g);
        return JS_ThrowTypeError(
            ctx, "gradient coordinates must be finite");
    }
    if (g->r0 < 0 || g->r1 < 0) {
        free(g);
        return JS_ThrowRangeError(
            ctx, "The radius provided is negative");
    }
    o = JS_NewObjectClass(ctx, g_grad_class_id);
    if (JS_IsException(o)) {
        free(g);
        return o;
    }
    JS_SetOpaque(o, g);
    return o;
}
static JSValue js_grad_add_stop(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    struct js_gradient *g =
        (struct js_gradient *)JS_GetOpaque(t,
                                           g_grad_class_id);
    double off;
    const char *s;
    unsigned v;
    int i;
    if (!g)
        return JS_UNDEFINED;
    if (!js_cx_finite(ctx, argc, argv, 0, &off) ||
        off < 0 || off > 1)
        return JS_ThrowRangeError(
            ctx, "The offset provided is outside [0, 1]");
    s = argc > 1 ? JS_ToCString(ctx, argv[1]) : 0;
    if (!s || !js_cx_parse_color(s, &v)) {
        if (s)
            JS_FreeCString(ctx, s);
        return JS_ThrowSyntaxError(
            ctx, "The color provided could not be parsed");
    }
    JS_FreeCString(ctx, s);
    if (g->nstops >= JS_CX_MAXSTOPS)
        return JS_UNDEFINED; /* cap stated: extra stops
                                 are dropped */
    /* stable insertion by offset */
    i = g->nstops;
    while (i > 0 && g->off[i - 1] > off) {
        g->off[i] = g->off[i - 1];
        g->rgba[i] = g->rgba[i - 1];
        i--;
    }
    g->off[i] = off;
    g->rgba[i] = v;
    g->nstops++;
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry js_grad_proto_funcs[] = {
    JS_CFUNC_DEF("addColorStop", 2, js_grad_add_stop),
};
static JSValue js_cx_create_pattern(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    struct js_pattern *p;
    JSValue o;
    int src, repeat = 0, w, h;
    char tag[24];
    (void)t;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "image required");
    src = js_el_node(ctx, argv[0]);
    if (src < 0)
        return JS_ThrowTypeError(
            ctx, "pattern source must be an img or canvas");
    dom_tag_name(src, tag, (int)sizeof tag);
    if (strcmp(tag, "canvas") != 0 && strcmp(tag, "img") != 0)
        return JS_ThrowTypeError(
            ctx, "pattern source must be an img or canvas");
    if (argc > 1 && !JS_IsNull(argv[1]) &&
        !JS_IsUndefined(argv[1])) {
        const char *s = JS_ToCString(ctx, argv[1]);
        int ok = 1;
        if (!s)
            return JS_EXCEPTION;
        if (strcmp(s, "repeat") == 0 || s[0] == 0)
            repeat = 0;
        else if (strcmp(s, "repeat-x") == 0)
            repeat = 1;
        else if (strcmp(s, "repeat-y") == 0)
            repeat = 2;
        else if (strcmp(s, "no-repeat") == 0)
            repeat = 3;
        else
            ok = 0;
        JS_FreeCString(ctx, s);
        if (!ok)
            return JS_ThrowSyntaxError(
                ctx, "The repetition value is invalid");
    }
    if (strcmp(tag, "canvas") == 0) {
        dom_canvas_ensure(src);
    } else if (!dom_canvas_img_size(src, &w, &h)) {
        return JS_NULL; /* not decoded yet, per spec */
    }
    p = (struct js_pattern *)calloc(1, sizeof *p);
    if (!p)
        return JS_ThrowOutOfMemory(ctx);
    p->node = src;
    p->repeat = repeat;
    o = JS_NewObjectClass(ctx, g_pat_class_id);
    if (JS_IsException(o)) {
        free(p);
        return o;
    }
    JS_SetOpaque(o, p);
    return o;
}
/* POLISH-S1: pattern transform, honoured. The
   argument is a DOMMatrixInit (a-f, with m11..m42
   aliases); no argument (or null/undefined) resets
   to identity. Non-finite components throw TypeError
   (the WebIDL double rule). The tile is sampled
   through the inverse matrix in ui.c; a singular
   matrix paints nothing. */
static JSValue js_pat_set_transform(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    struct js_pattern *p =
        (struct js_pattern *)JS_GetOpaque(t,
                                          g_pat_class_id);
    static const char *names[6] = {"a", "b", "c",
                                   "d", "e", "f"};
    static const char *alias[6] = {"m11", "m12", "m21",
                                   "m22", "m41", "m42"};
    double m[6] = {1, 0, 0, 1, 0, 0};
    int i;
    if (!p)
        return JS_UNDEFINED;
    if (argc < 1 || JS_IsUndefined(argv[0]) ||
        JS_IsNull(argv[0])) {
        p->pm_on = 0;
        return JS_UNDEFINED;
    }
    if (!JS_IsObject(argv[0]))
        return JS_ThrowTypeError(
            ctx, "setTransform argument must be an object");
    for (i = 0; i < 6; i++) {
        JSValue v = JS_GetPropertyStr(ctx, argv[0],
                                      names[i]);
        if (JS_IsUndefined(v)) {
            JS_FreeValue(ctx, v);
            v = JS_GetPropertyStr(ctx, argv[0], alias[i]);
        }
        if (!JS_IsUndefined(v)) {
            double d;
            if (JS_ToFloat64(ctx, &d, v) < 0 ||
                !(d == d) || d > 1e9 || d < -1e9) {
                JS_FreeValue(ctx, v);
                return JS_ThrowTypeError(
                    ctx, "setTransform components must "
                         "be finite");
            }
            m[i] = d;
        }
        JS_FreeValue(ctx, v);
    }
    for (i = 0; i < 6; i++)
        p->pm[i] = m[i];
    p->pm_on = 1;
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry js_pat_proto_funcs[] = {
    JS_CFUNC_DEF("setTransform", 0, js_pat_set_transform),
};

/* build the paint descriptor for the current style */
static void js_cx_paint(struct js_canvas *C, int stroke,
                        struct dom_canvas_paint *P)
{
    int kind = stroke ? C->st.stroke_kind : C->st.fill_kind;
    JSValue obj = stroke ? C->st.stroke_obj : C->st.fill_obj;
    int i;
    memset(P, 0, sizeof *P);
    P->kind = 0;
    P->rgba = stroke ? C->st.stroke : C->st.fill;
    js_cx_matrix(C, P->m);
    P->comp = C->st.comp;
    P->shadow_rgba = C->st.shadow;
    P->shadow_blur = js_cx_milli(C->st.shadow_blur);
    P->shadow_dx = js_cx_milli(C->st.shadow_dx);
    P->shadow_dy = js_cx_milli(C->st.shadow_dy);
    if (kind == 1) {
        struct js_gradient *g =
            (struct js_gradient *)JS_GetOpaque(
                obj, g_grad_class_id);
        if (!g)
            return;
        P->kind = g->kind;
        P->x0 = js_cx_milli(g->x0);
        P->y0 = js_cx_milli(g->y0);
        P->x1 = js_cx_milli(g->x1);
        P->y1 = js_cx_milli(g->y1);
        P->r0 = js_cx_milli(g->r0);
        P->r1 = js_cx_milli(g->r1);
        P->nstops = g->nstops;
        for (i = 0; i < g->nstops; i++) {
            P->stop_off[i] = js_cx_milli(g->off[i]);
            P->stop_rgba[i] = g->rgba[i];
        }
    } else if (kind == 2) {
        struct js_pattern *p =
            (struct js_pattern *)JS_GetOpaque(obj,
                                              g_pat_class_id);
        if (!p)
            return;
        P->kind = 3;
        P->src_node = p->node;
        P->repeat = p->repeat;
        P->pm_on = p->pm_on;
        if (p->pm_on)
            for (i = 0; i < 6; i++)
                P->pm[i] = js_cx_milli(p->pm[i]);
    }
}
/* push the current clip (or its absence) to ui.c */
static void js_cx_sync_clip(struct js_canvas *C)
{
    struct js_cx_clip *cl = C->st.clip;
    if (!cl) {
        dom_canvas_clip_sync(C->node, 0, 0, 0, 0, 0, 0, 0,
                             0, 0, 0);
        return;
    }
    dom_canvas_clip_sync(C->node, cl->id, cl->pts,
                         cl->starts, cl->lens, cl->closed,
                         cl->nsub, cl->path_sub0,
                         cl->path_nsub, cl->path_evenodd,
                         cl->npaths);
}
static JSValue js_cx_clip(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    struct js_cx_clip *old, *cl;
    struct js_path2d *p = 0;
    int evenodd = 0, i, ai = 0;
    /* source path: current path, or a Path2D converted
       under the current transform (CANVAS-S3) */
    const int *spts, *sstarts, *slens, *sclosed;
    int snpts, snsub;
    int *dpts = 0, *dstarts = 0, *dlens = 0, *dclosed = 0;
    JSValue ret = JS_UNDEFINED;
    if (!C)
        return JS_UNDEFINED;
    if (argc > 0 && (p = js_p2_of(ctx, argv[0])) != 0)
        ai = 1;
    if (argc > ai) {
        const char *s = JS_ToCString(ctx, argv[ai]);
        if (s && strcmp(s, "evenodd") == 0)
            evenodd = 1;
        if (s)
            JS_FreeCString(ctx, s);
    }
    if (p) {
        snsub = js_p2_to_device(C, p, &dpts, &dstarts,
                                &dlens, &dclosed);
        if (snsub < 0)
            return JS_ThrowOutOfMemory(ctx);
        snpts = p->npts;
        spts = dpts;
        sstarts = dstarts;
        slens = dlens;
        sclosed = dclosed;
    } else {
        snpts = C->npts;
        snsub = C->nsub;
        spts = C->pts;
        sstarts = C->starts;
        slens = C->lens;
        sclosed = C->closed;
    }
    old = C->st.clip;
    cl = (struct js_cx_clip *)calloc(1, sizeof *cl);
    if (!cl) {
        ret = JS_ThrowOutOfMemory(ctx);
        goto done;
    }
    cl->ref = 1;
    cl->id = ++g_cx_clip_seq;
    cl->npts = (old ? old->npts : 0) + snpts;
    cl->nsub = (old ? old->nsub : 0) + snsub;
    cl->npaths = (old ? old->npaths : 0) + 1;
    cl->pts = (int *)calloc(cl->npts > 0 ? cl->npts * 2 : 1,
                            sizeof(int));
    cl->starts = (int *)calloc(cl->nsub > 0 ? cl->nsub : 1,
                               sizeof(int));
    cl->lens = (int *)calloc(cl->nsub > 0 ? cl->nsub : 1,
                             sizeof(int));
    cl->closed = (int *)calloc(cl->nsub > 0 ? cl->nsub : 1,
                               sizeof(int));
    cl->path_sub0 = (int *)calloc(cl->npaths, sizeof(int));
    cl->path_nsub = (int *)calloc(cl->npaths, sizeof(int));
    cl->path_evenodd =
        (int *)calloc(cl->npaths, sizeof(int));
    if (!cl->pts || !cl->starts || !cl->lens ||
        !cl->closed || !cl->path_sub0 || !cl->path_nsub ||
        !cl->path_evenodd) {
        cl->ref = 1;
        js_cx_clip_unref(cl);
        ret = JS_ThrowOutOfMemory(ctx);
        goto done;
    }
    if (old) {
        memcpy(cl->pts, old->pts,
               (size_t)old->npts * 2 * sizeof(int));
        memcpy(cl->starts, old->starts,
               (size_t)old->nsub * sizeof(int));
        memcpy(cl->lens, old->lens,
               (size_t)old->nsub * sizeof(int));
        memcpy(cl->closed, old->closed,
               (size_t)old->nsub * sizeof(int));
        memcpy(cl->path_sub0, old->path_sub0,
               (size_t)old->npaths * sizeof(int));
        memcpy(cl->path_nsub, old->path_nsub,
               (size_t)old->npaths * sizeof(int));
        memcpy(cl->path_evenodd, old->path_evenodd,
               (size_t)old->npaths * sizeof(int));
    }
    {
        int poff = old ? old->npts : 0;
        int soff = old ? old->nsub : 0;
        if (snpts > 0)
            memcpy(cl->pts + poff * 2, spts,
                   (size_t)snpts * 2 * sizeof(int));
        for (i = 0; i < snsub; i++) {
            cl->starts[soff + i] = sstarts[i] + poff;
            cl->lens[soff + i] = slens[i];
            cl->closed[soff + i] = sclosed[i];
        }
        cl->path_sub0[cl->npaths - 1] = soff;
        cl->path_nsub[cl->npaths - 1] = snsub;
        cl->path_evenodd[cl->npaths - 1] = evenodd;
    }
    C->st.clip = cl;
    js_cx_clip_unref(old);
done:
    free(dpts);
    free(dstarts);
    free(dlens);
    free(dclosed);
    return ret;
}

/* ----- ImageData ----- */
#define JS_CX_MAXPIXELS (2 * 1024 * 1024)
struct js_imgdata {
    int w, h;
    unsigned char *px; /* owned by the ArrayBuffer */
    JSValue data;      /* Uint8ClampedArray over px */
};
static void js_imgdata_buf_free(JSRuntime *rt, void *opaque,
                                void *ptr)
{
    (void)rt;
    (void)opaque;
    free(ptr);
}
static void js_imgdata_finalizer(JSRuntime *rt, JSValue val)
{
    struct js_imgdata *d =
        (struct js_imgdata *)JS_GetOpaque(val,
                                          g_imgdata_class_id);
    if (!d)
        return;
    JS_FreeValueRT(rt, d->data);
    free(d);
}
static JSValue js_imgdata_wrap(JSContext *ctx, int w, int h,
                               unsigned char *px)
{
    struct js_imgdata *d;
    JSValue o, buf, ctor, glob, arr;
    d = (struct js_imgdata *)calloc(1, sizeof *d);
    if (!d) {
        free(px);
        return JS_ThrowOutOfMemory(ctx);
    }
    d->w = w;
    d->h = h;
    d->px = px;
    buf = JS_NewArrayBuffer(ctx, px, (size_t)w * h * 4,
                            js_imgdata_buf_free, 0, 0);
    if (JS_IsException(buf)) {
        free(d);
        return buf;
    }
    glob = JS_GetGlobalObject(ctx);
    ctor = JS_GetPropertyStr(ctx, glob, "Uint8ClampedArray");
    arr = JS_CallConstructor(ctx, ctor, 1, &buf);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, glob);
    JS_FreeValue(ctx, buf);
    if (JS_IsException(arr)) {
        free(d);
        return arr;
    }
    d->data = arr;
    o = JS_NewObjectClass(ctx, g_imgdata_class_id);
    if (JS_IsException(o)) {
        JS_FreeValue(ctx, arr);
        free(d);
        return o;
    }
    JS_SetOpaque(o, d);
    return o;
}
static JSValue js_imgdata_make(JSContext *ctx, int w, int h)
{
    unsigned char *px;
    if (w <= 0 || h <= 0 ||
        (long long)w * h > JS_CX_MAXPIXELS)
        return JS_ThrowRangeError(
            ctx, "ImageData size out of range");
    px = (unsigned char *)calloc((size_t)w * h, 4);
    if (!px)
        return JS_ThrowOutOfMemory(ctx);
    return js_imgdata_wrap(ctx, w, h, px);
}
static JSValue js_imgdata_w_get(JSContext *ctx,
                                JSValueConst t)
{
    struct js_imgdata *d =
        (struct js_imgdata *)JS_GetOpaque(t,
                                          g_imgdata_class_id);
    return JS_NewInt32(ctx, d ? d->w : 0);
}
static JSValue js_imgdata_h_get(JSContext *ctx,
                                JSValueConst t)
{
    struct js_imgdata *d =
        (struct js_imgdata *)JS_GetOpaque(t,
                                          g_imgdata_class_id);
    return JS_NewInt32(ctx, d ? d->h : 0);
}
static JSValue js_imgdata_data_get(JSContext *ctx,
                                   JSValueConst t)
{
    struct js_imgdata *d =
        (struct js_imgdata *)JS_GetOpaque(t,
                                          g_imgdata_class_id);
    if (!d)
        return JS_UNDEFINED;
    return JS_DupValue(ctx, d->data);
}
static const JSCFunctionListEntry js_imgdata_proto_funcs[] = {
    JS_CGETSET_DEF("width", js_imgdata_w_get, js_noop_set),
    JS_CGETSET_DEF("height", js_imgdata_h_get, js_noop_set),
    JS_CGETSET_DEF("data", js_imgdata_data_get, js_noop_set),
};
static JSValue js_imgdata_ctor(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc >= 1 && JS_IsObject(argv[0])) {
        /* (data, width[, height]) */
        size_t off = 0, len = 0, bpe = 1;
        JSValue buf = JS_GetTypedArrayBuffer(
            ctx, argv[0], &off, &len, &bpe);
        unsigned char *src, *px;
        size_t blen = 0;
        int w, h;
        double dw, dh;
        if (JS_IsException(buf))
            return buf;
        src = JS_GetArrayBuffer(ctx, &blen, buf);
        if (!src || len % 4 != 0) {
            JS_FreeValue(ctx, buf);
            return JS_ThrowRangeError(
                ctx, "data length must be a multiple of 4");
        }
        if (!js_cx_finite(ctx, argc, argv, 1, &dw)) {
            JS_FreeValue(ctx, buf);
            return JS_ThrowTypeError(ctx, "width required");
        }
        w = (int)dw;
        if (w <= 0) {
            JS_FreeValue(ctx, buf);
            return JS_ThrowRangeError(
                ctx, "width must be positive");
        }
        if (argc > 2 && js_cx_finite(ctx, argc, argv, 2, &dh))
            h = (int)dh;
        else
            h = (int)(len / 4 / (size_t)w);
        if (h <= 0 || (size_t)w * h * 4 != len) {
            JS_FreeValue(ctx, buf);
            return JS_ThrowRangeError(
                ctx, "data length does not match dimensions");
        }
        px = (unsigned char *)malloc(len);
        if (!px) {
            JS_FreeValue(ctx, buf);
            return JS_ThrowOutOfMemory(ctx);
        }
        memcpy(px, src + off, len);
        JS_FreeValue(ctx, buf);
        return js_imgdata_wrap(ctx, w, h, px);
    }
    {
        double dw, dh;
        int w, h;
        if (!js_cx_finite(ctx, argc, argv, 0, &dw) ||
            !js_cx_finite(ctx, argc, argv, 1, &dh))
            return JS_ThrowTypeError(
                ctx, "width and height required");
        w = (int)dw;
        h = (int)dh;
        if (w < 0)
            w = -w;
        if (h < 0)
            h = -h;
        return js_imgdata_make(ctx, w, h);
    }
}
static JSValue js_cx_get_image_data(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    double dx, dy, dw, dh;
    int x, y, w, h;
    unsigned char *px;
    if (!C)
        return JS_UNDEFINED;
    if (!js_cx_finite(ctx, argc, argv, 0, &dx) ||
        !js_cx_finite(ctx, argc, argv, 1, &dy) ||
        !js_cx_finite(ctx, argc, argv, 2, &dw) ||
        !js_cx_finite(ctx, argc, argv, 3, &dh))
        return JS_ThrowTypeError(
            ctx, "getImageData arguments must be finite");
    x = (int)dx;
    y = (int)dy;
    w = (int)dw;
    h = (int)dh;
    if (w == 0 || h == 0)
        return JS_ThrowRangeError(
            ctx, "The source width is 0 or the source "
                 "height is 0");
    if (w < 0) {
        x += w;
        w = -w;
    }
    if (h < 0) {
        y += h;
        h = -h;
    }
    if ((long long)w * h > JS_CX_MAXPIXELS)
        return JS_ThrowRangeError(
            ctx, "ImageData size out of range");
    px = (unsigned char *)calloc((size_t)w * h, 4);
    if (!px)
        return JS_ThrowOutOfMemory(ctx);
    dom_canvas_get_pixels(C->node, x, y, w, h, px);
    return js_imgdata_wrap(ctx, w, h, px);
}
static JSValue js_cx_put_image_data(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    struct js_imgdata *d;
    double dx, dy;
    int x, y, ddx = 0, ddy = 0, dw, dh;
    if (!C || argc < 3)
        return JS_UNDEFINED;
    d = (struct js_imgdata *)JS_GetOpaque(argv[0],
                                          g_imgdata_class_id);
    if (!d)
        return JS_ThrowTypeError(
            ctx, "parameter 1 is not of type ImageData");
    if (!js_cx_finite(ctx, argc, argv, 1, &dx) ||
        !js_cx_finite(ctx, argc, argv, 2, &dy))
        return JS_UNDEFINED;
    x = (int)dx;
    y = (int)dy;
    dw = d->w;
    dh = d->h;
    if (argc >= 7) {
        double a, b, cw, ch;
        if (js_cx_finite(ctx, argc, argv, 3, &a) &&
            js_cx_finite(ctx, argc, argv, 4, &b) &&
            js_cx_finite(ctx, argc, argv, 5, &cw) &&
            js_cx_finite(ctx, argc, argv, 6, &ch)) {
            ddx = (int)a;
            ddy = (int)b;
            dw = (int)cw;
            dh = (int)ch;
            if (dw < 0) {
                ddx += dw;
                dw = -dw;
            }
            if (dh < 0) {
                ddy += dh;
                dh = -dh;
            }
        }
    }
    dom_canvas_put_pixels(C->node, x, y, d->w, d->h, d->px,
                          ddx, ddy, dw, dh);
    return JS_UNDEFINED;
}
static JSValue js_cx_create_image_data(JSContext *ctx,
                                       JSValueConst t,
                                       int argc,
                                       JSValueConst *argv)
{
    struct js_imgdata *d;
    double dw, dh;
    int w, h;
    (void)t;
    if (argc >= 1 &&
        (d = (struct js_imgdata *)JS_GetOpaque(
             argv[0], g_imgdata_class_id)) != 0)
        return js_imgdata_make(ctx, d->w, d->h);
    if (!js_cx_finite(ctx, argc, argv, 0, &dw) ||
        !js_cx_finite(ctx, argc, argv, 1, &dh))
        return JS_ThrowTypeError(
            ctx, "width and height required");
    w = (int)dw;
    h = (int)dh;
    if (w < 0)
        w = -w;
    if (h < 0)
        h = -h;
    return js_imgdata_make(ctx, w, h);
}

/* ----- Blob + PNG export ----- */
struct js_blob {
    unsigned char *data;
    size_t len;
    char type[64];
    char name[64]; /* OPFS-S1: File name, "" for Blob */
    int is_file;
};
static struct js_blob *js_blob_of(JSValueConst v)
{
    struct js_blob *b =
        (struct js_blob *)JS_GetOpaque(v, g_blob_class_id);
    if (!b && g_file_class_id)
        b = (struct js_blob *)JS_GetOpaque(v,
                                           g_file_class_id);
    return b;
}
static void js_blob_finalizer(JSRuntime *rt, JSValue val)
{
    struct js_blob *b = js_blob_of(val);
    (void)rt;
    if (!b)
        return;
    free(b->data);
    free(b);
}
static JSValue js_blob_wrap(JSContext *ctx,
                            unsigned char *data, size_t len,
                            const char *type)
{
    struct js_blob *b =
        (struct js_blob *)calloc(1, sizeof *b);
    JSValue o;
    if (!b) {
        free(data);
        return JS_ThrowOutOfMemory(ctx);
    }
    b->data = data;
    b->len = len;
    js_scopy(b->type, type ? type : "", (int)sizeof b->type);
    o = JS_NewObjectClass(ctx, g_blob_class_id);
    if (JS_IsException(o)) {
        free(data);
        free(b);
        return o;
    }
    JS_SetOpaque(o, b);
    return o;
}
/* CLIP-S1 bridges for clip.c */
int js_blob_bytes(JSValueConst v,
                  const unsigned char **data, size_t *len,
                  char *type, int tcap)
{
    struct js_blob *b = js_blob_of(v);
    if (!b)
        return 0;
    *data = b->data;
    *len = b->len;
    if (type && tcap > 0)
        js_scopy(type, b->type, tcap);
    return 1;
}
JSValue js_blob_make(JSContext *ctx,
                     const unsigned char *data, size_t len,
                     const char *type)
{
    unsigned char *copy =
        (unsigned char *)malloc(len ? len : 1);
    if (!copy)
        return JS_ThrowOutOfMemory(ctx);
    if (len)
        memcpy(copy, data, len);
    return js_blob_wrap(ctx, copy, len, type);
}
static JSValue js_blob_size_get(JSContext *ctx,
                                JSValueConst t)
{
    struct js_blob *b = js_blob_of(t);
    return JS_NewInt64(ctx, b ? (int64_t)b->len : 0);
}
static JSValue js_blob_type_get(JSContext *ctx,
                                JSValueConst t)
{
    struct js_blob *b = js_blob_of(t);
    return JS_NewString(ctx, b ? b->type : "");
}
static JSValue js_blob_resolved(JSContext *ctx, JSValue v)
{
    JSValue fns[2], prom;
    prom = JS_NewPromiseCapability(ctx, fns);
    if (JS_IsException(prom)) {
        JS_FreeValue(ctx, v);
        return prom;
    }
    {
        JSValue r = JS_Call(ctx, fns[0], JS_UNDEFINED, 1, &v);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, v);
    JS_FreeValue(ctx, fns[0]);
    JS_FreeValue(ctx, fns[1]);
    return prom;
}
static JSValue js_blob_array_buffer(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    struct js_blob *b = js_blob_of(t);
    (void)argc;
    (void)argv;
    if (!b)
        return JS_UNDEFINED;
    return js_blob_resolved(
        ctx, JS_NewArrayBufferCopy(ctx, b->data, b->len));
}
static JSValue js_blob_text(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    struct js_blob *b = js_blob_of(t);
    (void)argc;
    (void)argv;
    if (!b)
        return JS_UNDEFINED;
    return js_blob_resolved(
        ctx, JS_NewStringLen(ctx, (const char *)b->data,
                             b->len));
}
static JSValue js_blob_slice(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct js_blob *b = js_blob_of(t);
    double ds = 0, de;
    long long start, end;
    unsigned char *out;
    const char *type = "";
    char tbuf[64];
    tbuf[0] = 0;
    if (!b)
        return JS_UNDEFINED;
    de = (double)b->len;
    if (argc > 0)
        js_cx_finite(ctx, argc, argv, 0, &ds);
    if (argc > 1)
        js_cx_finite(ctx, argc, argv, 1, &de);
    start = (long long)ds;
    end = (long long)de;
    if (start < 0)
        start += (long long)b->len;
    if (end < 0)
        end += (long long)b->len;
    if (start < 0)
        start = 0;
    if (end > (long long)b->len)
        end = (long long)b->len;
    if (end < start)
        end = start;
    if (argc > 2) {
        const char *s = JS_ToCString(ctx, argv[2]);
        if (s) {
            js_scopy(tbuf, s, (int)sizeof tbuf);
            JS_FreeCString(ctx, s);
            type = tbuf;
        }
    }
    out = (unsigned char *)malloc(end > start
                                      ? (size_t)(end - start)
                                      : 1);
    if (!out)
        return JS_ThrowOutOfMemory(ctx);
    memcpy(out, b->data + start, (size_t)(end - start));
    return js_blob_wrap(ctx, out, (size_t)(end - start),
                        type);
}
static const JSCFunctionListEntry js_blob_proto_funcs[] = {
    JS_CGETSET_DEF("size", js_blob_size_get, js_noop_set),
    JS_CGETSET_DEF("type", js_blob_type_get, js_noop_set),
    JS_CFUNC_DEF("arrayBuffer", 0, js_blob_array_buffer),
    JS_CFUNC_DEF("text", 0, js_blob_text),
    JS_CFUNC_DEF("slice", 0, js_blob_slice),
};
static JSValue js_blob_ctor(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    unsigned char *data = 0;
    size_t len = 0, cap = 0;
    char type[64];
    (void)this_val;
    type[0] = 0;
    if (argc > 1 && JS_IsObject(argv[1])) {
        JSValue tv = JS_GetPropertyStr(ctx, argv[1], "type");
        const char *s = JS_ToCString(ctx, tv);
        if (s) {
            js_scopy(type, s, (int)sizeof type);
            JS_FreeCString(ctx, s);
        }
        JS_FreeValue(ctx, tv);
    }
    if (argc > 0 && JS_IsObject(argv[0])) {
        JSValue lv = JS_GetPropertyStr(ctx, argv[0], "length");
        int64_t n = 0, i;
        JS_ToInt64(ctx, &n, lv);
        JS_FreeValue(ctx, lv);
        for (i = 0; i < n; i++) {
            JSValue part = JS_GetPropertyUint32(
                ctx, argv[0], (uint32_t)i);
            const unsigned char *src = 0;
            size_t plen = 0;
            char *str = 0;
            struct js_blob *pb;
            if ((pb = js_blob_of(part)) != 0) {
                src = pb->data;
                plen = pb->len;
            } else if (JS_IsObject(part)) {
                size_t off = 0, tl = 0, bpe = 1, blen = 0;
                JSValue buf = JS_GetTypedArrayBuffer(
                    ctx, part, &off, &tl, &bpe);
                if (!JS_IsException(buf)) {
                    unsigned char *bp =
                        JS_GetArrayBuffer(ctx, &blen, buf);
                    if (bp) {
                        src = bp + off;
                        plen = tl;
                    }
                    JS_FreeValue(ctx, buf);
                } else {
                    JS_FreeValue(ctx, JS_GetException(ctx));
                    size_t bl = 0;
                    unsigned char *bp =
                        JS_GetArrayBuffer(ctx, &bl, part);
                    if (bp) {
                        src = bp;
                        plen = bl;
                    }
                }
            }
            if (!src) {
                size_t sl = 0;
                const char *cs =
                    JS_ToCStringLen(ctx, &sl, part);
                if (cs) {
                    str = (char *)malloc(sl + 1);
                    if (str) {
                        memcpy(str, cs, sl);
                        str[sl] = 0;
                        src = (const unsigned char *)str;
                        plen = sl;
                    }
                    JS_FreeCString(ctx, cs);
                }
            }
            if (plen > 0) {
                if (len + plen > cap) {
                    size_t ncap = (len + plen) * 2 + 64;
                    unsigned char *nd =
                        (unsigned char *)realloc(data, ncap);
                    if (!nd) {
                        free(str);
                        JS_FreeValue(ctx, part);
                        free(data);
                        return JS_ThrowOutOfMemory(ctx);
                    }
                    data = nd;
                    cap = ncap;
                }
                memcpy(data + len, src, plen);
                len += plen;
            }
            free(str);
            JS_FreeValue(ctx, part);
        }
    }
    if (!data)
        data = (unsigned char *)malloc(1);
    return js_blob_wrap(ctx, data, len, type);
}

/* OPFS-S1: File = Blob surface + name/lastModified
   (lastModified 0: no mtime stored, stated). The File
   prototype inherits the Blob prototype. */
static JSValue js_file_wrap(JSContext *ctx,
                            unsigned char *data, size_t len,
                            const char *type,
                            const char *name)
{
    struct js_blob *b =
        (struct js_blob *)calloc(1, sizeof *b);
    JSValue o;
    if (!b) {
        free(data);
        return JS_ThrowOutOfMemory(ctx);
    }
    b->data = data;
    b->len = len;
    b->is_file = 1;
    js_scopy(b->type, type ? type : "", (int)sizeof b->type);
    js_scopy(b->name, name ? name : "", (int)sizeof b->name);
    o = JS_NewObjectClass(ctx, g_file_class_id);
    if (JS_IsException(o)) {
        free(data);
        free(b);
        return o;
    }
    JS_SetOpaque(o, b);
    return o;
}
static JSValue js_file_name_get(JSContext *ctx,
                                JSValueConst t)
{
    struct js_blob *b = js_blob_of(t);
    return JS_NewString(ctx, b ? b->name : "");
}
static JSValue js_file_mtime_get(JSContext *ctx,
                                 JSValueConst t)
{
    (void)t;
    return JS_NewInt32(ctx, 0);
}
static const JSCFunctionListEntry js_file_proto_funcs[] = {
    JS_CGETSET_DEF("name", js_file_name_get, js_noop_set),
    JS_CGETSET_DEF("lastModified", js_file_mtime_get,
                   js_noop_set),
};
static JSValue js_file_ctor(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    JSValue blob, parts[2];
    struct js_blob *b;
    const char *name = "";
    char namebuf[64], typebuf[64];
    (void)this_val;
    namebuf[0] = 0;
    typebuf[0] = 0;
    if (argc >= 2) {
        const char *s = JS_ToCString(ctx, argv[1]);
        if (s) {
            js_scopy(namebuf, s, (int)sizeof namebuf);
            JS_FreeCString(ctx, s);
            name = namebuf;
        }
    }
    parts[0] = argc >= 1 ? argv[0] : JS_UNDEFINED;
    parts[1] = argc >= 3 ? argv[2] : JS_UNDEFINED;
    blob = js_blob_ctor(ctx, JS_UNDEFINED, 2, parts);
    if (JS_IsException(blob))
        return blob;
    b = js_blob_of(blob);
    if (!b) {
        JS_FreeValue(ctx, blob);
        return JS_ThrowTypeError(ctx, "File build failed");
    }
    js_scopy(typebuf, b->type, (int)sizeof typebuf);
    {
        unsigned char *data = b->data;
        size_t len = b->len;
        b->data = 0;
        b->len = 0;
        JS_FreeValue(ctx, blob);
        return js_file_wrap(ctx, data, len, typebuf, name);
    }
}
static void js_file_install(JSContext *ctx, JSValue glob)
{
    JSClassDef def;
    JSValue proto, blob_proto, ctor;
    JS_NewClassID(&g_file_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "File";
    def.finalizer = js_blob_finalizer;
    JS_NewClass(g_rt, g_file_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, js_file_proto_funcs,
        (int)(sizeof js_file_proto_funcs /
              sizeof js_file_proto_funcs[0]));
    blob_proto = JS_GetClassProto(ctx, g_blob_class_id);
    JS_SetPrototype(ctx, proto, blob_proto);
    JS_FreeValue(ctx, blob_proto);
    JS_SetClassProto(ctx, g_file_class_id, proto);
    ctor = JS_NewCFunction2(ctx, js_file_ctor, "File", 2,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, proto));
    JS_SetPropertyStr(ctx, glob, "File", ctor);
    /* JS_SetClassProto takes ownership: do not free */
}
/* WORKER-S1: page Blob/File bridge for structured clone */
int js_blob_info_c(JSValueConst v, const unsigned char **data,
                   size_t *len, char *type, int tcap,
                   char *name, int ncap, int *is_file)
{
    struct js_blob *b = js_blob_of(v);
    if (!b)
        return 0;
    *data = b->data;
    *len = b->len;
    js_scopy(type, b->type, tcap);
    js_scopy(name, b->name, ncap);
    *is_file = b->is_file;
    return 1;
}
JSValue js_blob_make_c(JSContext *ctx,
                       const unsigned char *data, size_t len,
                       const char *type, const char *name,
                       int is_file)
{
    unsigned char *copy =
        (unsigned char *)malloc(len ? len : 1);
    if (!copy)
        return JS_ThrowOutOfMemory(ctx);
    memcpy(copy, data, len);
    if (is_file && g_file_class_id)
        return js_file_wrap(ctx, copy, len, type, name);
    return js_blob_wrap(ctx, copy, len, type);
}

/* minimal PNG encoder: RGBA8, filter-none rows, zlib
   stream of stored deflate blocks (valid PNG, larger
   than compressed - stated) */
static unsigned js_png_crc_table[256];
static int js_png_crc_ready;
static unsigned js_png_crc(const unsigned char *buf,
                           size_t len)
{
    unsigned c = 0xFFFFFFFFu;
    size_t i;
    if (!js_png_crc_ready) {
        int n, k;
        for (n = 0; n < 256; n++) {
            unsigned v = (unsigned)n;
            for (k = 0; k < 8; k++)
                v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            js_png_crc_table[n] = v;
        }
        js_png_crc_ready = 1;
    }
    for (i = 0; i < len; i++)
        c = js_png_crc_table[(c ^ buf[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
static void js_png_put32(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}
static unsigned char *js_canvas_png(int node, size_t *outlen)
{
    int w = 0, h = 0, y;
    size_t rawlen, zlen, total, pos;
    unsigned char *px, *raw, *out, *z;
    unsigned adler_a = 1, adler_b = 0;
    size_t i, off;
    dom_canvas_size(node, &w, &h);
    if (w <= 0 || h <= 0) {
        w = w > 0 ? w : 1;
        h = h > 0 ? h : 1;
    }
    px = (unsigned char *)calloc((size_t)w * h, 4);
    if (!px)
        return 0;
    dom_canvas_get_pixels(node, 0, 0, w, h, px);
    rawlen = (size_t)h * (1 + (size_t)w * 4);
    raw = (unsigned char *)malloc(rawlen);
    if (!raw) {
        free(px);
        return 0;
    }
    for (y = 0; y < h; y++) {
        raw[y * (1 + (size_t)w * 4)] = 0;
        memcpy(raw + y * (1 + (size_t)w * 4) + 1,
               px + (size_t)y * w * 4, (size_t)w * 4);
    }
    free(px);
    for (i = 0; i < rawlen; i++) {
        adler_a = (adler_a + raw[i]) % 65521;
        adler_b = (adler_b + adler_a) % 65521;
    }
    zlen = 2 + rawlen + 5 * (rawlen / 65535 + 1) + 4;
    total = 8 + (12 + 13) + (12 + zlen) + 12;
    out = (unsigned char *)malloc(total);
    if (!out) {
        free(raw);
        return 0;
    }
    memcpy(out, "\x89PNG\r\n\x1a\n", 8);
    pos = 8;
    js_png_put32(out + pos, 13);
    memcpy(out + pos + 4, "IHDR", 4);
    js_png_put32(out + pos + 8, (unsigned)w);
    js_png_put32(out + pos + 12, (unsigned)h);
    out[pos + 16] = 8; /* bit depth */
    out[pos + 17] = 6; /* RGBA */
    out[pos + 18] = 0;
    out[pos + 19] = 0;
    out[pos + 20] = 0;
    js_png_put32(out + pos + 21,
                 js_png_crc(out + pos + 4, 17));
    pos += 25;
    js_png_put32(out + pos, (unsigned)zlen);
    memcpy(out + pos + 4, "IDAT", 4);
    z = out + pos + 8;
    z[0] = 0x78;
    z[1] = 0x01;
    off = 0;
    i = 2;
    while (off < rawlen) {
        size_t chunk = rawlen - off;
        int last;
        if (chunk > 65535)
            chunk = 65535;
        last = off + chunk >= rawlen;
        z[i++] = (unsigned char)(last ? 1 : 0);
        z[i++] = (unsigned char)(chunk & 0xFF);
        z[i++] = (unsigned char)((chunk >> 8) & 0xFF);
        z[i++] = (unsigned char)(~chunk & 0xFF);
        z[i++] = (unsigned char)(((~chunk) >> 8) & 0xFF);
        memcpy(z + i, raw + off, chunk);
        i += chunk;
        off += chunk;
    }
    js_png_put32(z + i, (adler_b << 16) | adler_a);
    i += 4;
    js_png_put32(out + pos + 8 + zlen,
                 js_png_crc(out + pos + 4, 4 + zlen));
    pos += 12 + zlen;
    js_png_put32(out + pos, 0);
    memcpy(out + pos + 4, "IEND", 4);
    js_png_put32(out + pos + 8, js_png_crc(out + pos + 4, 4));
    pos += 12;
    free(raw);
    *outlen = pos;
    return out;
}
static const char js_b64_tab[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
    "0123456789+/";
static char *js_b64_encode(const unsigned char *in,
                           size_t len)
{
    char *out = (char *)malloc((len + 2) / 3 * 4 + 1);
    size_t i, o = 0;
    if (!out)
        return 0;
    for (i = 0; i < len; i += 3) {
        unsigned v = (unsigned)in[i] << 16;
        int rem = (int)(len - i);
        if (rem > 1)
            v |= (unsigned)in[i + 1] << 8;
        if (rem > 2)
            v |= in[i + 2];
        out[o++] = js_b64_tab[(v >> 18) & 63];
        out[o++] = js_b64_tab[(v >> 12) & 63];
        out[o++] = rem > 1 ? js_b64_tab[(v >> 6) & 63] : '=';
        out[o++] = rem > 2 ? js_b64_tab[v & 63] : '=';
    }
    out[o] = 0;
    return out;
}

/* ----- style properties ----- */
static JSValue js_cx_style_get(JSContext *ctx,
                               struct js_canvas *C,
                               int stroke)
{
    if (!C)
        return JS_NewString(ctx, "#000000");
    if ((stroke ? C->st.stroke_kind : C->st.fill_kind) != 0)
        return JS_DupValue(
            ctx, stroke ? C->st.stroke_obj : C->st.fill_obj);
    return JS_NewString(ctx, stroke ? C->st.stroke_str
                                    : C->st.fill_str);
}
static JSValue js_cx_style_set(JSContext *ctx,
                               struct js_canvas *C,
                               int stroke, JSValueConst a)
{
    int *kind = stroke ? &C->st.stroke_kind : &C->st.fill_kind;
    JSValue *obj =
        stroke ? &C->st.stroke_obj : &C->st.fill_obj;
    if (JS_GetOpaque(a, g_grad_class_id) ||
        JS_GetOpaque(a, g_pat_class_id)) {
        if (!JS_IsUndefined(*obj))
            JS_FreeValue(ctx, *obj);
        *obj = JS_DupValue(ctx, a);
        *kind = JS_GetOpaque(a, g_grad_class_id) ? 1 : 2;
        return JS_DupValue(ctx, a);
    }
    {
        const char *s = JS_ToCString(ctx, a);
        unsigned v;
        if (s && js_cx_parse_color(s, &v)) {
            if (stroke) {
                C->st.stroke = v;
                js_scopy(C->st.stroke_str, s,
                         (int)sizeof C->st.stroke_str);
            } else {
                C->st.fill = v;
                js_scopy(C->st.fill_str, s,
                         (int)sizeof C->st.fill_str);
            }
            if (!JS_IsUndefined(*obj))
                JS_FreeValue(ctx, *obj);
            *obj = JS_UNDEFINED;
            *kind = 0;
        }
        if (s)
            JS_FreeCString(ctx, s);
    }
    return JS_DupValue(ctx, a);
}
static JSValue js_cx_fill_get(JSContext *ctx, JSValueConst t)
{
    return js_cx_style_get(ctx, js_cx_of(ctx, t), 0);
}
static JSValue js_cx_fill_set(JSContext *ctx, JSValueConst t,
                              JSValueConst a)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    if (!C)
        return JS_DupValue(ctx, a);
    return js_cx_style_set(ctx, C, 0, a);
}
static JSValue js_cx_stroke_get(JSContext *ctx,
                                JSValueConst t)
{
    return js_cx_style_get(ctx, js_cx_of(ctx, t), 1);
}
static JSValue js_cx_stroke_set(JSContext *ctx,
                                JSValueConst t,
                                JSValueConst a)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    if (!C)
        return JS_DupValue(ctx, a);
    return js_cx_style_set(ctx, C, 1, a);
}
static JSValue js_cx_alpha_get(JSContext *ctx,
                               JSValueConst t)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    return JS_NewFloat64(ctx, C ? C->st.alpha : 1);
}
static JSValue js_cx_alpha_set(JSContext *ctx,
                               JSValueConst t,
                               JSValueConst a)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    double v;
    if (C && JS_ToFloat64(ctx, &v, a) >= 0 && v == v &&
        v >= 0 && v <= 1)
        C->st.alpha = v;
    return JS_DupValue(ctx, a);
}
static JSValue js_cx_lw_get(JSContext *ctx, JSValueConst t)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    return JS_NewFloat64(ctx, C ? C->st.lw : 1);
}
static JSValue js_cx_lw_set(JSContext *ctx, JSValueConst t,
                            JSValueConst a)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    double v;
    if (C && JS_ToFloat64(ctx, &v, a) >= 0 && v == v &&
        v > 0 && v < 1e6)
        C->st.lw = v;
    return JS_DupValue(ctx, a);
}
static JSValue js_cx_font_get(JSContext *ctx, JSValueConst t)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    return JS_NewString(ctx, C ? C->st.font : "10px sans-serif");
}
static JSValue js_cx_font_set(JSContext *ctx, JSValueConst t,
                              JSValueConst a)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    const char *s = JS_ToCString(ctx, a);
    if (C && s) {
        /* the size is the first number carrying a unit:
           px as-is, pt at 4/3, em/rem at 16px */
        const char *p = s;
        int found = 0;
        double px = 0;
        while (*p && !found) {
            if ((*p >= '0' && *p <= '9') || *p == '.') {
                char *end;
                double v = strtod(p, &end);
                if (end > p) {
                    if (js_cx_strncmp(end, "px", 2) == 0) {
                        px = v;
                        found = 1;
                    } else if (js_cx_strncmp(end, "pt", 2) == 0) {
                        px = v * 4 / 3;
                        found = 1;
                    } else if (js_cx_strncmp(end, "em", 2) == 0 ||
                               js_cx_strncmp(end, "rem", 3) == 0) {
                        px = v * 16;
                        found = 1;
                    }
                    p = end;
                    continue;
                }
            }
            p++;
        }
        if (found && px > 0 && px < 1000) {
            C->st.font_px = px;
            js_scopy(C->st.font, s, (int)sizeof C->st.font);
        }
    }
    if (s)
        JS_FreeCString(ctx, s);
    return JS_DupValue(ctx, a);
}
static const char *js_cx_align_names[] = {"start", "center",
                                          "end"};
static JSValue js_cx_align_get(JSContext *ctx,
                               JSValueConst t)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    return JS_NewString(ctx,
                        js_cx_align_names[C ? C->st.align : 0]);
}
static JSValue js_cx_align_set(JSContext *ctx,
                               JSValueConst t,
                               JSValueConst a)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    const char *s = JS_ToCString(ctx, a);
    if (C && s) {
        if (strcmp(s, "left") == 0 || strcmp(s, "start") == 0)
            C->st.align = 0;
        else if (strcmp(s, "center") == 0)
            C->st.align = 1;
        else if (strcmp(s, "right") == 0 ||
                 strcmp(s, "end") == 0)
            C->st.align = 2;
    }
    if (s)
        JS_FreeCString(ctx, s);
    return JS_DupValue(ctx, a);
}
static const char *js_cx_base_names[] = {"alphabetic", "top",
                                         "middle", "bottom"};
static JSValue js_cx_base_get(JSContext *ctx, JSValueConst t)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    return JS_NewString(
        ctx, js_cx_base_names[C ? C->st.baseline : 0]);
}
static JSValue js_cx_base_set(JSContext *ctx, JSValueConst t,
                              JSValueConst a)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    const char *s = JS_ToCString(ctx, a);
    if (C && s) {
        if (strcmp(s, "alphabetic") == 0 ||
            strcmp(s, "ideographic") == 0 ||
            strcmp(s, "hanging") == 0)
            C->st.baseline = 0;
        else if (strcmp(s, "top") == 0)
            C->st.baseline = 1;
        else if (strcmp(s, "middle") == 0)
            C->st.baseline = 2;
        else if (strcmp(s, "bottom") == 0)
            C->st.baseline = 3;
    }
    if (s)
        JS_FreeCString(ctx, s);
    return JS_DupValue(ctx, a);
}
static JSValue js_cx_cap_get(JSContext *ctx, JSValueConst t)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    return JS_NewString(ctx, C ? C->st.cap : "butt");
}
static JSValue js_cx_cap_set(JSContext *ctx, JSValueConst t,
                             JSValueConst a)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    const char *s = JS_ToCString(ctx, a);
    if (C && s && (strcmp(s, "butt") == 0 ||
                   strcmp(s, "round") == 0 ||
                   strcmp(s, "square") == 0))
        js_scopy(C->st.cap, s, (int)sizeof C->st.cap);
    if (s)
        JS_FreeCString(ctx, s);
    return JS_DupValue(ctx, a);
}
static JSValue js_cx_join_get(JSContext *ctx, JSValueConst t)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    return JS_NewString(ctx, C ? C->st.join : "miter");
}
static JSValue js_cx_join_set(JSContext *ctx, JSValueConst t,
                              JSValueConst a)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    const char *s = JS_ToCString(ctx, a);
    if (C && s && (strcmp(s, "miter") == 0 ||
                   strcmp(s, "round") == 0 ||
                   strcmp(s, "bevel") == 0))
        js_scopy(C->st.join, s, (int)sizeof C->st.join);
    if (s)
        JS_FreeCString(ctx, s);
    return JS_DupValue(ctx, a);
}
/* CANVAS-S3: composite op + shadow properties. Op
   codes mirror ui.c's table. Invalid assignments are
   ignored, per spec. */
static const char *js_cx_comp_names[] = {
    "source-over", "source-in", "source-out",
    "source-atop", "destination-over", "destination-in",
    "destination-out", "destination-atop", "lighter",
    "copy", "xor", "multiply", "screen", "overlay",
    "darken", "lighten", "color-dodge", "color-burn",
    "hard-light", "soft-light", "difference", "exclusion",
    "hue", "saturation", "color", "luminosity",
};
static JSValue js_cx_comp_get(JSContext *ctx,
                              JSValueConst t)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    return JS_NewString(ctx,
                        C ? C->st.comp_str : "source-over");
}
static JSValue js_cx_comp_set(JSContext *ctx,
                              JSValueConst t,
                              JSValueConst a)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    const char *s = JS_ToCString(ctx, a);
    if (C && s) {
        int i;
        for (i = 0;
             i < (int)(sizeof js_cx_comp_names /
                       sizeof js_cx_comp_names[0]);
             i++)
            if (strcmp(s, js_cx_comp_names[i]) == 0) {
                C->st.comp = i;
                js_scopy(C->st.comp_str, s,
                         (int)sizeof C->st.comp_str);
                break;
            }
    }
    if (s)
        JS_FreeCString(ctx, s);
    return JS_DupValue(ctx, a);
}
static JSValue js_cx_shadow_color_get(JSContext *ctx,
                                      JSValueConst t)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    return JS_NewString(
        ctx, C ? C->st.shadow_str : "rgba(0, 0, 0, 0)");
}
static JSValue js_cx_shadow_color_set(JSContext *ctx,
                                      JSValueConst t,
                                      JSValueConst a)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    const char *s = JS_ToCString(ctx, a);
    unsigned v;
    if (C && s && js_cx_parse_color(s, &v)) {
        C->st.shadow = v;
        js_scopy(C->st.shadow_str, s,
                 (int)sizeof C->st.shadow_str);
    }
    if (s)
        JS_FreeCString(ctx, s);
    return JS_DupValue(ctx, a);
}
static JSValue js_cx_shadow_blur_get(JSContext *ctx,
                                     JSValueConst t)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    return JS_NewFloat64(ctx, C ? C->st.shadow_blur : 0);
}
static JSValue js_cx_shadow_blur_set(JSContext *ctx,
                                     JSValueConst t,
                                     JSValueConst a)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    double v;
    if (C && JS_ToFloat64(ctx, &v, a) >= 0 && v == v &&
        v >= 0 && v < 1e6)
        C->st.shadow_blur = v;
    return JS_DupValue(ctx, a);
}
static JSValue js_cx_shadow_dx_get(JSContext *ctx,
                                   JSValueConst t)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    return JS_NewFloat64(ctx, C ? C->st.shadow_dx : 0);
}
static JSValue js_cx_shadow_dx_set(JSContext *ctx,
                                   JSValueConst t,
                                   JSValueConst a)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    double v;
    if (C && JS_ToFloat64(ctx, &v, a) >= 0 && v == v &&
        v > -1e6 && v < 1e6)
        C->st.shadow_dx = v;
    return JS_DupValue(ctx, a);
}
static JSValue js_cx_shadow_dy_get(JSContext *ctx,
                                   JSValueConst t)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    return JS_NewFloat64(ctx, C ? C->st.shadow_dy : 0);
}
static JSValue js_cx_shadow_dy_set(JSContext *ctx,
                                   JSValueConst t,
                                   JSValueConst a)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    double v;
    if (C && JS_ToFloat64(ctx, &v, a) >= 0 && v == v &&
        v > -1e6 && v < 1e6)
        C->st.shadow_dy = v;
    return JS_DupValue(ctx, a);
}
static JSValue js_cx_canvas_get(JSContext *ctx,
                                JSValueConst t)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    if (!C)
        return JS_NULL;
    return js_el_wrap(C->node);
}

/* ----- state stack + transforms ----- */
static JSValue js_cx_save(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    (void)argc;
    (void)argv;
    if (C && C->nstack < JS_CX_MAXSTACK) {
        C->stack[C->nstack] = C->st;
        if (!JS_IsUndefined(C->st.fill_obj))
            JS_DupValue(ctx, C->st.fill_obj);
        if (!JS_IsUndefined(C->st.stroke_obj))
            JS_DupValue(ctx, C->st.stroke_obj);
        if (C->st.clip)
            C->st.clip->ref++;
        C->nstack++;
    }
    return JS_UNDEFINED;
}
static JSValue js_cx_restore(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    (void)argc;
    (void)argv;
    if (C && C->nstack > 0) {
        js_cx_state_release(ctx, &C->st);
        C->st = C->stack[--C->nstack];
    }
    return JS_UNDEFINED;
}
static void js_cx_mul(struct js_canvas *C, double a, double b,
                      double c, double d, double e, double f)
{
    double *m = C->st.m;
    double na = m[0] * a + m[2] * b;
    double nb = m[1] * a + m[3] * b;
    double nc = m[0] * c + m[2] * d;
    double nd = m[1] * c + m[3] * d;
    double ne = m[0] * e + m[2] * f + m[4];
    double nf = m[1] * e + m[3] * f + m[5];
    m[0] = na;
    m[1] = nb;
    m[2] = nc;
    m[3] = nd;
    m[4] = ne;
    m[5] = nf;
}
static JSValue js_cx_translate(JSContext *ctx, JSValueConst t,
                               int argc, JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    if (C)
        js_cx_mul(C, 1, 0, 0, 1, js_cx_num(ctx, argc, argv, 0, 0),
                  js_cx_num(ctx, argc, argv, 1, 0));
    return JS_UNDEFINED;
}
static JSValue js_cx_scale(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    if (C)
        js_cx_mul(C, js_cx_num(ctx, argc, argv, 0, 1), 0, 0,
                  js_cx_num(ctx, argc, argv, 1, 1), 0, 0);
    return JS_UNDEFINED;
}
static JSValue js_cx_rotate(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    if (C) {
        double a = js_cx_num(ctx, argc, argv, 0, 0);
        double cs = cos(a), sn = sin(a);
        js_cx_mul(C, cs, sn, -sn, cs, 0, 0);
    }
    return JS_UNDEFINED;
}
static JSValue js_cx_transform(JSContext *ctx, JSValueConst t,
                               int argc, JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    if (C)
        js_cx_mul(C, js_cx_num(ctx, argc, argv, 0, 1),
                  js_cx_num(ctx, argc, argv, 1, 0),
                  js_cx_num(ctx, argc, argv, 2, 0),
                  js_cx_num(ctx, argc, argv, 3, 1),
                  js_cx_num(ctx, argc, argv, 4, 0),
                  js_cx_num(ctx, argc, argv, 5, 0));
    return JS_UNDEFINED;
}
static JSValue js_cx_set_transform(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    if (C) {
        C->st.m[0] = js_cx_num(ctx, argc, argv, 0, 1);
        C->st.m[1] = js_cx_num(ctx, argc, argv, 1, 0);
        C->st.m[2] = js_cx_num(ctx, argc, argv, 2, 0);
        C->st.m[3] = js_cx_num(ctx, argc, argv, 3, 1);
        C->st.m[4] = js_cx_num(ctx, argc, argv, 4, 0);
        C->st.m[5] = js_cx_num(ctx, argc, argv, 5, 0);
    }
    return JS_UNDEFINED;
}
static JSValue js_cx_reset_transform(JSContext *ctx,
                                     JSValueConst t, int argc,
                                     JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    (void)argc;
    (void)argv;
    if (C) {
        C->st.m[0] = 1;
        C->st.m[1] = 0;
        C->st.m[2] = 0;
        C->st.m[3] = 1;
        C->st.m[4] = 0;
        C->st.m[5] = 0;
    }
    return JS_UNDEFINED;
}

/* ----- rects ----- */
static JSValue js_cx_rect_common(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv, int op)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    int m[6];
    struct dom_canvas_paint P;
    if (!C)
        return JS_UNDEFINED;
    js_cx_matrix(C, m);
    js_cx_paint(C, op == 1, &P);
    js_cx_sync_clip(C);
    dom_canvas_rect(
        C->node, op,
        js_cx_milli(js_cx_num(ctx, argc, argv, 0, 0)),
        js_cx_milli(js_cx_num(ctx, argc, argv, 1, 0)),
        js_cx_milli(js_cx_num(ctx, argc, argv, 2, 0)),
        js_cx_milli(js_cx_num(ctx, argc, argv, 3, 0)), m,
        js_cx_milli(C->st.lw), &P, js_cx_alpha255(C));
    return JS_UNDEFINED;
}
static JSValue js_cx_fill_rect(JSContext *ctx, JSValueConst t,
                               int argc, JSValueConst *argv)
{
    return js_cx_rect_common(ctx, t, argc, argv, 0);
}
static JSValue js_cx_stroke_rect(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    return js_cx_rect_common(ctx, t, argc, argv, 1);
}
static JSValue js_cx_clear_rect(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    return js_cx_rect_common(ctx, t, argc, argv, 2);
}

/* ----- path ----- */
static void js_cx_pt(struct js_canvas *C, double x, double y)
{
    double dx = C->st.m[0] * x + C->st.m[2] * y + C->st.m[4];
    double dy = C->st.m[1] * x + C->st.m[3] * y + C->st.m[5];
    if (C->npts >= JS_CX_MAXPTS || C->nsub == 0)
        return;
    if (C->npts >= C->cappts) {
        int ncap = C->cappts ? C->cappts * 2 : 256;
        int *np;
        if (ncap > JS_CX_MAXPTS)
            ncap = JS_CX_MAXPTS;
        np = (int *)realloc(C->pts,
                            (size_t)ncap * 2 * sizeof(int));
        if (!np)
            return;
        C->pts = np;
        C->cappts = ncap;
    }
    C->pts[C->npts * 2] = js_cx_milli(dx);
    C->pts[C->npts * 2 + 1] = js_cx_milli(dy);
    C->npts++;
    C->lens[C->nsub - 1]++;
    C->curx = x;
    C->cury = y;
    C->has_cur = 1;
}
static void js_cx_move(struct js_canvas *C, double x, double y)
{
    if (C->nsub >= JS_CX_MAXSUB)
        return;
    C->starts[C->nsub] = C->npts;
    C->lens[C->nsub] = 0;
    C->closed[C->nsub] = 0;
    C->nsub++;
    js_cx_pt(C, x, y);
}
/* CANVAS-S3: context sink for the shared path builder;
   points transform to device space as built (S1 model) */
static void js_cx_sink_move(void *ud, double x, double y)
{
    js_cx_move((struct js_canvas *)ud, x, y);
}
static void js_cx_sink_line(void *ud, double x, double y)
{
    js_cx_pt((struct js_canvas *)ud, x, y);
}
static void js_cx_sink_close(void *ud)
{
    struct js_canvas *C = (struct js_canvas *)ud;
    if (C->nsub > 0 && C->lens[C->nsub - 1] > 0)
        C->closed[C->nsub - 1] = 1;
}
static void js_cx_pb_init(struct js_pb *b,
                          struct js_canvas *C)
{
    b->ud = C;
    b->move = js_cx_sink_move;
    b->line = js_cx_sink_line;
    b->close = js_cx_sink_close;
    b->has_cur = C->has_cur;
    b->curx = C->curx;
    b->cury = C->cury;
}
static void js_cx_pb_done(struct js_pb *b,
                          struct js_canvas *C)
{
    C->has_cur = b->has_cur;
    C->curx = b->curx;
    C->cury = b->cury;
}
static JSValue js_cx_begin(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    (void)argc;
    (void)argv;
    if (C) {
        C->npts = 0;
        C->nsub = 0;
        C->has_cur = 0;
    }
    return JS_UNDEFINED;
}
static JSValue js_cx_move_to(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    struct js_pb b;
    if (!C)
        return JS_UNDEFINED;
    js_cx_pb_init(&b, C);
    js_pb_move_to(&b, js_cx_num(ctx, argc, argv, 0, 0),
                  js_cx_num(ctx, argc, argv, 1, 0));
    js_cx_pb_done(&b, C);
    return JS_UNDEFINED;
}
static JSValue js_cx_line_to(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    struct js_pb b;
    if (!C)
        return JS_UNDEFINED;
    js_cx_pb_init(&b, C);
    js_pb_line_to(&b, js_cx_num(ctx, argc, argv, 0, 0),
                  js_cx_num(ctx, argc, argv, 1, 0));
    js_cx_pb_done(&b, C);
    return JS_UNDEFINED;
}
static JSValue js_cx_close(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    struct js_pb b;
    (void)argc;
    (void)argv;
    if (!C)
        return JS_UNDEFINED;
    js_cx_pb_init(&b, C);
    js_pb_close(&b);
    /* the current point becomes the subpath start; the
       stored start is device-space, so keep cur as the
       last user point instead (stated, CANVAS-S1) */
    js_cx_pb_done(&b, C);
    return JS_UNDEFINED;
}
static JSValue js_cx_rect_path(JSContext *ctx, JSValueConst t,
                               int argc, JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    struct js_pb b;
    if (!C)
        return JS_UNDEFINED;
    js_cx_pb_init(&b, C);
    js_pb_rect(&b, js_cx_num(ctx, argc, argv, 0, 0),
               js_cx_num(ctx, argc, argv, 1, 0),
               js_cx_num(ctx, argc, argv, 2, 0),
               js_cx_num(ctx, argc, argv, 3, 0));
    js_cx_pb_done(&b, C);
    return JS_UNDEFINED;
}
static JSValue js_cx_round_rect(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    struct js_pb b;
    int rc;
    if (!C)
        return JS_UNDEFINED;
    js_cx_pb_init(&b, C);
    rc = js_cx_round_rect_args(ctx, argc, argv, &b);
    if (rc < 0)
        return JS_ThrowRangeError(
            ctx, "roundRect radius is negative or the "
                 "radii list is empty or too long");
    js_cx_pb_done(&b, C);
    return JS_UNDEFINED;
}
static JSValue js_cx_arc_common(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv,
                                int ellipse)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    struct js_pb b;
    double x, y, rx, ry, rot, a0, a1;
    int ccw = 0;
    if (!C)
        return JS_UNDEFINED;
    x = js_cx_num(ctx, argc, argv, 0, 0);
    y = js_cx_num(ctx, argc, argv, 1, 0);
    rx = js_cx_num(ctx, argc, argv, 2, 0);
    if (ellipse) {
        ry = js_cx_num(ctx, argc, argv, 3, 0);
        rot = js_cx_num(ctx, argc, argv, 4, 0);
        a0 = js_cx_num(ctx, argc, argv, 5, 0);
        a1 = js_cx_num(ctx, argc, argv, 6, 0);
        if (argc > 7)
            ccw = JS_ToBool(ctx, argv[7]);
    } else {
        ry = rx;
        rot = 0;
        a0 = js_cx_num(ctx, argc, argv, 3, 0);
        a1 = js_cx_num(ctx, argc, argv, 4, 0);
        if (argc > 5)
            ccw = JS_ToBool(ctx, argv[5]);
    }
    js_cx_pb_init(&b, C);
    if (js_pb_arc(&b, x, y, rx, ry, rot, a0, a1, ccw) < 0)
        return JS_ThrowRangeError(
            ctx, "The radius provided is negative");
    js_cx_pb_done(&b, C);
    return JS_UNDEFINED;
}
static JSValue js_cx_arc(JSContext *ctx, JSValueConst t,
                         int argc, JSValueConst *argv)
{
    return js_cx_arc_common(ctx, t, argc, argv, 0);
}
static JSValue js_cx_ellipse(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    return js_cx_arc_common(ctx, t, argc, argv, 1);
}
static JSValue js_cx_quad(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    struct js_pb b;
    if (!C)
        return JS_UNDEFINED;
    js_cx_pb_init(&b, C);
    js_pb_quad(&b, js_cx_num(ctx, argc, argv, 0, 0),
               js_cx_num(ctx, argc, argv, 1, 0),
               js_cx_num(ctx, argc, argv, 2, 0),
               js_cx_num(ctx, argc, argv, 3, 0));
    js_cx_pb_done(&b, C);
    return JS_UNDEFINED;
}
static JSValue js_cx_bezier(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    struct js_pb b;
    if (!C)
        return JS_UNDEFINED;
    js_cx_pb_init(&b, C);
    js_pb_bezier(&b, js_cx_num(ctx, argc, argv, 0, 0),
                 js_cx_num(ctx, argc, argv, 1, 0),
                 js_cx_num(ctx, argc, argv, 2, 0),
                 js_cx_num(ctx, argc, argv, 3, 0),
                 js_cx_num(ctx, argc, argv, 4, 0),
                 js_cx_num(ctx, argc, argv, 5, 0));
    js_cx_pb_done(&b, C);
    return JS_UNDEFINED;
}
static JSValue js_cx_fill(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    struct js_path2d *p = 0;
    int evenodd = 0, ai = 0;
    if (!C)
        return JS_UNDEFINED;
    if (argc > 0 && (p = js_p2_of(ctx, argv[0])) != 0)
        ai = 1;
    if (argc > ai) {
        const char *s = JS_ToCString(ctx, argv[ai]);
        if (s && strcmp(s, "evenodd") == 0)
            evenodd = 1;
        if (s)
            JS_FreeCString(ctx, s);
    }
    {
        struct dom_canvas_paint P;
        js_cx_paint(C, 0, &P);
        js_cx_sync_clip(C);
        if (p) {
            int *pts, *starts, *lens, *closed, nsub;
            nsub = js_p2_to_device(C, p, &pts, &starts,
                                   &lens, &closed);
            if (nsub >= 0) {
                dom_canvas_path(C->node, 0, pts, starts,
                                lens, closed, nsub,
                                evenodd, 0, &P,
                                js_cx_alpha255(C));
                free(pts);
                free(starts);
                free(lens);
                free(closed);
            }
        } else {
            dom_canvas_path(C->node, 0, C->pts, C->starts,
                            C->lens, C->closed, C->nsub,
                            evenodd, 0, &P,
                            js_cx_alpha255(C));
        }
    }
    return JS_UNDEFINED;
}
static JSValue js_cx_stroke_path(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    struct js_path2d *p = 0;
    double sx, sy, lw;
    if (!C)
        return JS_UNDEFINED;
    if (argc > 0)
        p = js_p2_of(ctx, argv[0]);
    /* the pen width scales with the matrix's mean axis
       (points are device-space either way) */
    sx = sqrt(C->st.m[0] * C->st.m[0] +
              C->st.m[1] * C->st.m[1]);
    sy = sqrt(C->st.m[2] * C->st.m[2] +
              C->st.m[3] * C->st.m[3]);
    lw = C->st.lw * (sx + sy) / 2;
    {
        struct dom_canvas_paint P;
        js_cx_paint(C, 1, &P);
        js_cx_sync_clip(C);
        if (p) {
            int *pts, *starts, *lens, *closed, nsub;
            nsub = js_p2_to_device(C, p, &pts, &starts,
                                   &lens, &closed);
            if (nsub >= 0) {
                dom_canvas_path(C->node, 1, pts, starts,
                                lens, closed, nsub, 0,
                                js_cx_milli(lw), &P,
                                js_cx_alpha255(C));
                free(pts);
                free(starts);
                free(lens);
                free(closed);
            }
        } else {
            dom_canvas_path(C->node, 1, C->pts, C->starts,
                            C->lens, C->closed, C->nsub, 0,
                            js_cx_milli(lw), &P,
                            js_cx_alpha255(C));
        }
    }
    return JS_UNDEFINED;
}

/* ----- text ----- */
static JSValue js_cx_text_common(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv,
                                 int stroke)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    const char *s;
    int m[6];
    if (!C || argc < 3)
        return JS_UNDEFINED;
    s = JS_ToCString(ctx, argv[0]);
    if (!s)
        return JS_UNDEFINED;
    js_cx_matrix(C, m);
    {
        struct dom_canvas_paint P;
        js_cx_paint(C, stroke, &P);
        js_cx_sync_clip(C);
        dom_canvas_text(
            C->node, s,
            js_cx_milli(js_cx_num(ctx, argc, argv, 1, 0)),
            js_cx_milli(js_cx_num(ctx, argc, argv, 2, 0)),
            js_cx_milli(C->st.font_px), C->st.align,
            C->st.baseline, stroke, js_cx_milli(C->st.lw),
            m, &P, js_cx_alpha255(C));
    }
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}
static JSValue js_cx_fill_text(JSContext *ctx, JSValueConst t,
                               int argc, JSValueConst *argv)
{
    return js_cx_text_common(ctx, t, argc, argv, 0);
}
static JSValue js_cx_stroke_text(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    return js_cx_text_common(ctx, t, argc, argv, 1);
}
static JSValue js_cx_measure(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    const char *s;
    JSValue o = JS_NewObject(ctx);
    double w = 0;
    if (C && argc >= 1) {
        s = JS_ToCString(ctx, argv[0]);
        if (s) {
            w = dom_canvas_text_width(
                    s, js_cx_milli(C->st.font_px)) /
                1000.0;
            JS_FreeCString(ctx, s);
        }
    }
    JS_SetPropertyStr(ctx, o, "width", JS_NewFloat64(ctx, w));
    return o;
}

/* ----- drawImage ----- */
static JSValue js_cx_draw_image(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    struct js_canvas *C = js_cx_of(ctx, t);
    int src, m[6];
    double sx = 0, sy = 0, sw = 0, sh = 0, dx, dy, dw, dh;
    char tag[24];
    if (!C || argc < 3)
        return JS_UNDEFINED;
    /* CODECS-S1: drawImage(VideoFrame) - nearest
       neighbour resample; transform/clip/globalAlpha/
       composite are not applied (stated). */
    {
        int fw = 0, fh = 0;
        const unsigned char *frgba = 0;
        if (codecs_frame_pixels(ctx, argv[0], &fw, &fh,
                                &frgba) == 0) {
            double fsx = 0, fsy = 0, fsw = fw, fsh = fh;
            int idx, idy, idw, idh, x, y;
            unsigned char *scaled;
            if (argc >= 9) {
                fsx = js_cx_num(ctx, argc, argv, 1, 0);
                fsy = js_cx_num(ctx, argc, argv, 2, 0);
                fsw = js_cx_num(ctx, argc, argv, 3, 0);
                fsh = js_cx_num(ctx, argc, argv, 4, 0);
                dx = js_cx_num(ctx, argc, argv, 5, 0);
                dy = js_cx_num(ctx, argc, argv, 6, 0);
                dw = js_cx_num(ctx, argc, argv, 7, 0);
                dh = js_cx_num(ctx, argc, argv, 8, 0);
            } else {
                dx = js_cx_num(ctx, argc, argv, 1, 0);
                dy = js_cx_num(ctx, argc, argv, 2, 0);
                dw = argc >= 5
                         ? js_cx_num(ctx, argc, argv, 3, 0)
                         : fw;
                dh = argc >= 5
                         ? js_cx_num(ctx, argc, argv, 4, 0)
                         : fh;
            }
            idx = (int)dx;
            idy = (int)dy;
            idw = (int)dw;
            idh = (int)dh;
            if (idw <= 0 || idh <= 0 || fsw <= 0 ||
                fsh <= 0)
                return JS_UNDEFINED;
            if (idw > 2048)
                idw = 2048;
            if (idh > 2048)
                idh = 2048;
            scaled = malloc((size_t)idw * idh * 4);
            if (!scaled)
                return JS_UNDEFINED;
            for (y = 0; y < idh; y++)
                for (x = 0; x < idw; x++) {
                    int px = (int)(fsx + fsw * x / idw);
                    int py = (int)(fsy + fsh * y / idh);
                    if (px < 0) px = 0;
                    if (py < 0) py = 0;
                    if (px >= fw) px = fw - 1;
                    if (py >= fh) py = fh - 1;
                    memcpy(scaled + (y * idw + x) * 4,
                           frgba + (py * fw + px) * 4, 4);
                }
            dom_canvas_put_pixels(C->node, idx, idy, idw,
                                  idh, scaled, 0, 0, idw,
                                  idh);
            free(scaled);
            return JS_UNDEFINED;
        }
    }
    src = js_el_node(ctx, argv[0]);
    if (src < 0)
        return JS_UNDEFINED;
    dom_tag_name(src, tag, (int)sizeof tag);
    if (strcmp(tag, "canvas") != 0 && strcmp(tag, "img") != 0)
        return JS_UNDEFINED; /* stated: element sources only */
    if (argc >= 9) {
        sx = js_cx_num(ctx, argc, argv, 1, 0);
        sy = js_cx_num(ctx, argc, argv, 2, 0);
        sw = js_cx_num(ctx, argc, argv, 3, 0);
        sh = js_cx_num(ctx, argc, argv, 4, 0);
        dx = js_cx_num(ctx, argc, argv, 5, 0);
        dy = js_cx_num(ctx, argc, argv, 6, 0);
        dw = js_cx_num(ctx, argc, argv, 7, 0);
        dh = js_cx_num(ctx, argc, argv, 8, 0);
    } else {
        int w = 0, h = 0;
        dx = js_cx_num(ctx, argc, argv, 1, 0);
        dy = js_cx_num(ctx, argc, argv, 2, 0);
        if (strcmp(tag, "canvas") == 0)
            dom_canvas_size(src, &w, &h);
        else
            dom_canvas_img_size(src, &w, &h);
        /* not decoded yet: sw/sh stay 0 and the host
           no-ops; the page redraws when it lands */
        sw = w;
        sh = h;
        if (argc >= 5) {
            dw = js_cx_num(ctx, argc, argv, 3, 0);
            dh = js_cx_num(ctx, argc, argv, 4, 0);
        } else {
            dw = sw;
            dh = sh;
        }
        sx = 0;
        sy = 0;
    }
    js_cx_matrix(C, m);
    js_cx_sync_clip(C);
    {
        struct dom_canvas_paint P;
        js_cx_paint(C, 0, &P); /* comp + shadow ride along */
        dom_canvas_draw_image(C->node, src, js_cx_milli(sx),
                              js_cx_milli(sy),
                              js_cx_milli(sw),
                              js_cx_milli(sh),
                              js_cx_milli(dx),
                              js_cx_milli(dy),
                              js_cx_milli(dw),
                              js_cx_milli(dh), m,
                              js_cx_alpha255(C), &P);
    }
    return JS_UNDEFINED;
}

static const JSCFunctionListEntry js_cx_proto_funcs[] = {
    JS_CGETSET_DEF("canvas", js_cx_canvas_get, js_noop_set),
    JS_CGETSET_DEF("fillStyle", js_cx_fill_get, js_cx_fill_set),
    JS_CGETSET_DEF("strokeStyle", js_cx_stroke_get,
                   js_cx_stroke_set),
    JS_CGETSET_DEF("globalAlpha", js_cx_alpha_get,
                   js_cx_alpha_set),
    JS_CGETSET_DEF("lineWidth", js_cx_lw_get, js_cx_lw_set),
    JS_CGETSET_DEF("font", js_cx_font_get, js_cx_font_set),
    JS_CGETSET_DEF("textAlign", js_cx_align_get,
                   js_cx_align_set),
    JS_CGETSET_DEF("textBaseline", js_cx_base_get,
                   js_cx_base_set),
    JS_CGETSET_DEF("lineCap", js_cx_cap_get, js_cx_cap_set),
    JS_CGETSET_DEF("lineJoin", js_cx_join_get, js_cx_join_set),
    JS_CFUNC_DEF("save", 0, js_cx_save),
    JS_CFUNC_DEF("restore", 0, js_cx_restore),
    JS_CFUNC_DEF("translate", 2, js_cx_translate),
    JS_CFUNC_DEF("scale", 2, js_cx_scale),
    JS_CFUNC_DEF("rotate", 1, js_cx_rotate),
    JS_CFUNC_DEF("transform", 6, js_cx_transform),
    JS_CFUNC_DEF("setTransform", 6, js_cx_set_transform),
    JS_CFUNC_DEF("resetTransform", 0, js_cx_reset_transform),
    JS_CFUNC_DEF("fillRect", 4, js_cx_fill_rect),
    JS_CFUNC_DEF("strokeRect", 4, js_cx_stroke_rect),
    JS_CFUNC_DEF("clearRect", 4, js_cx_clear_rect),
    JS_CFUNC_DEF("beginPath", 0, js_cx_begin),
    JS_CFUNC_DEF("moveTo", 2, js_cx_move_to),
    JS_CFUNC_DEF("lineTo", 2, js_cx_line_to),
    JS_CFUNC_DEF("closePath", 0, js_cx_close),
    JS_CFUNC_DEF("rect", 4, js_cx_rect_path),
    JS_CFUNC_DEF("roundRect", 4, js_cx_round_rect),
    JS_CFUNC_DEF("arc", 5, js_cx_arc),
    JS_CFUNC_DEF("ellipse", 7, js_cx_ellipse),
    JS_CFUNC_DEF("quadraticCurveTo", 4, js_cx_quad),
    JS_CFUNC_DEF("bezierCurveTo", 6, js_cx_bezier),
    JS_CFUNC_DEF("fill", 0, js_cx_fill),
    JS_CFUNC_DEF("stroke", 0, js_cx_stroke_path),
    JS_CFUNC_DEF("fillText", 3, js_cx_fill_text),
    JS_CFUNC_DEF("strokeText", 3, js_cx_stroke_text),
    JS_CFUNC_DEF("measureText", 1, js_cx_measure),
    JS_CFUNC_DEF("drawImage", 3, js_cx_draw_image),
    /* CANVAS-S2 */
    JS_CFUNC_DEF("createLinearGradient", 4,
                 js_cx_create_linear),
    JS_CFUNC_DEF("createRadialGradient", 6,
                 js_cx_create_radial),
    JS_CFUNC_DEF("createPattern", 2, js_cx_create_pattern),
    JS_CFUNC_DEF("clip", 0, js_cx_clip),
    JS_CFUNC_DEF("getImageData", 4, js_cx_get_image_data),
    JS_CFUNC_DEF("putImageData", 3, js_cx_put_image_data),
    JS_CFUNC_DEF("createImageData", 2,
                 js_cx_create_image_data),
    /* CANVAS-S3 */
    JS_CGETSET_DEF("globalCompositeOperation",
                   js_cx_comp_get, js_cx_comp_set),
    JS_CGETSET_DEF("shadowColor", js_cx_shadow_color_get,
                   js_cx_shadow_color_set),
    JS_CGETSET_DEF("shadowBlur", js_cx_shadow_blur_get,
                   js_cx_shadow_blur_set),
    JS_CGETSET_DEF("shadowOffsetX", js_cx_shadow_dx_get,
                   js_cx_shadow_dx_set),
    JS_CGETSET_DEF("shadowOffsetY", js_cx_shadow_dy_get,
                   js_cx_shadow_dy_set),
    JS_CFUNC_DEF("isPointInPath", 2, js_cx_is_point_in_path),
    JS_CFUNC_DEF("isPointInStroke", 2,
                 js_cx_is_point_in_stroke),
};

/* ----- the element side: getContext + width/height ----- */
static int js_el_is_canvas(JSContext *ctx, JSValueConst t,
                           int *node)
{
    char tag[24];
    *node = js_el_node(ctx, t);
    if (*node < 0)
        return 0;
    dom_tag_name(*node, tag, (int)sizeof tag);
    return strcmp(tag, "canvas") == 0;
}
static JSValue js_el_get_context(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    int node;
    const char *type;
    JSValue o;
    if (!js_el_is_canvas(ctx, t, &node) || argc < 1)
        return JS_NULL;
    type = JS_ToCString(ctx, argv[0]);
    if (type && (strcmp(type, "webgl") == 0 ||
                 strcmp(type, "experimental-webgl") == 0 ||
                 strcmp(type, "webgl2") == 0)) {
        int is2 = strcmp(type, "webgl2") == 0;
        int kind;
        JS_FreeCString(ctx, type);
        if (node >= JS_DOM_MAXNODES)
            return JS_NULL;
        /* canvas mode is exclusive: 2d/webgpu/other
           webgl version wins */
        if (g_cx_filled[node] || webgpu_has_context(node))
            return JS_NULL;
        kind = webgl_context_kind(node);
        if (kind && kind != (is2 ? 2 : 1))
            return JS_NULL;
        return webgl_get_context(
            ctx, node, t,
            argc > 1 ? argv[1] : JS_UNDEFINED, is2);
    }
    if (type && strcmp(type, "webgpu") == 0) {
        JS_FreeCString(ctx, type);
        if (node >= JS_DOM_MAXNODES)
            return JS_NULL;
        /* canvas mode is exclusive: 2d/webgl wins */
        if (g_cx_filled[node] || webgl_has_context(node))
            return JS_NULL;
        return webgpu_get_context(ctx, node, t);
    }
    if (!type || strcmp(type, "2d") != 0) {
        if (type)
            JS_FreeCString(ctx, type);
        return JS_NULL;
    }
    JS_FreeCString(ctx, type);
    if (node >= JS_DOM_MAXNODES)
        return JS_NULL;
    /* a canvas already in webgl/webgpu mode stays */
    if (webgl_has_context(node) || webgpu_has_context(node))
        return JS_NULL;
    if (g_cx_filled[node])
        return JS_DupValue(ctx, g_cx_cache[node]);
    if (!g_cx_state[node]) {
        g_cx_state[node] =
            (struct js_canvas *)calloc(1, sizeof(struct js_canvas));
        if (!g_cx_state[node])
            return JS_NULL;
        g_cx_state[node]->node = node;
        js_cx_reset_state(ctx, g_cx_state[node]);
    }
    dom_canvas_ensure(node);
    o = JS_NewObjectClass(ctx, g_cx_class_id);
    if (JS_IsException(o))
        return o;
    JS_SetOpaque(o, g_cx_state[node]);
    g_cx_cache[node] = o;
    g_cx_filled[node] = 1;
    return JS_DupValue(ctx, o);
}
static JSValue js_el_canvas_dim_get(JSContext *ctx,
                                    JSValueConst t, int is_w)
{
    int node, w = 0, h = 0;
    char tag[24], buf[32];
    if (js_el_is_canvas(ctx, t, &node)) {
        dom_canvas_size(node, &w, &h);
        return JS_NewInt32(ctx, is_w ? w : h);
    }
    /* <img> width/height reflect the display size
       attribute, falling back to the natural size */
    node = js_el_node(ctx, t);
    if (node < 0)
        return JS_UNDEFINED;
    dom_tag_name(node, tag, (int)sizeof tag);
    /* IFRAME-S1: iframe width/height are string
       reflections (the IDL shape) */
    if (strcmp(tag, "iframe") == 0) {
        if (dom_get_attr(node, is_w ? "width" : "height",
                         buf, (int)sizeof buf) < 0)
            buf[0] = 0;
        return JS_NewString(ctx, buf);
    }
    if (strcmp(tag, "img") != 0)
        return JS_UNDEFINED;
    if (dom_get_attr(node, is_w ? "width" : "height", buf,
                     (int)sizeof buf) >= 0)
        return JS_NewInt32(ctx, atoi(buf));
    if (dom_canvas_img_size(node, &w, &h))
        return JS_NewInt32(ctx, is_w ? w : h);
    return JS_NewInt32(ctx, 0);
}
static JSValue js_el_canvas_w_get(JSContext *ctx,
                                  JSValueConst t)
{
    return js_el_canvas_dim_get(ctx, t, 1);
}
static JSValue js_el_canvas_h_get(JSContext *ctx,
                                  JSValueConst t)
{
    return js_el_canvas_dim_get(ctx, t, 0);
}
static JSValue js_el_canvas_dim_set(JSContext *ctx,
                                    JSValueConst t,
                                    JSValueConst a, int is_w)
{
    int node, w = 0, h = 0, v;
    char buf[24], tag[24];
    if (!js_el_is_canvas(ctx, t, &node)) {
        node = js_el_node(ctx, t);
        if (node >= 0) {
            dom_tag_name(node, tag, (int)sizeof tag);
            if (strcmp(tag, "iframe") == 0) {
                const char *sv = JS_ToCString(ctx, a);
                if (sv) {
                    dom_set_attr(node,
                                 is_w ? "width" : "height",
                                 sv);
                    JS_FreeCString(ctx, sv);
                }
            } else if (strcmp(tag, "img") == 0 &&
                JS_ToInt32(ctx, &v, a) >= 0) {
                snprintf(buf, sizeof buf, "%d", v);
                dom_set_attr(node,
                             is_w ? "width" : "height", buf);
            }
        }
        return JS_DupValue(ctx, a);
    }
    if (JS_ToInt32(ctx, &v, a) < 0)
        return JS_DupValue(ctx, a);
    if (v < 0)
        v = 0;
    if (v > 100000)
        v = 100000;
    dom_canvas_size(node, &w, &h);
    if (is_w)
        w = v;
    else
        h = v;
    snprintf(buf, sizeof buf, "%d", v);
    dom_set_attr(node, is_w ? "width" : "height", buf);
    dom_canvas_resize(node, w, h);
    /* resizing resets the context state (HTML rule) */
    if (node < JS_DOM_MAXNODES && g_cx_state[node])
        js_cx_reset_state(ctx, g_cx_state[node]);
    return JS_DupValue(ctx, a);
}
static JSValue js_el_canvas_w_set(JSContext *ctx,
                                  JSValueConst t,
                                  JSValueConst a)
{
    return js_el_canvas_dim_set(ctx, t, a, 1);
}
static JSValue js_el_canvas_h_set(JSContext *ctx,
                                  JSValueConst t,
                                  JSValueConst a)
{
    return js_el_canvas_dim_set(ctx, t, a, 0);
}

/* CANVAS-S2: canvas export. toDataURL always returns
   PNG (the spec fallback for unsupported types);
   toBlob delivers asynchronously via the job queue. */
static JSValue js_el_to_data_url(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    int node;
    unsigned char *png;
    size_t len = 0;
    char *b64, *url;
    JSValue r;
    (void)argc;
    (void)argv;
    if (!js_el_is_canvas(ctx, t, &node))
        return JS_UNDEFINED;
    png = js_canvas_png(node, &len);
    if (!png)
        return JS_ThrowOutOfMemory(ctx);
    b64 = js_b64_encode(png, len);
    free(png);
    if (!b64)
        return JS_ThrowOutOfMemory(ctx);
    url = (char *)malloc(strlen(b64) + 24);
    if (!url) {
        free(b64);
        return JS_ThrowOutOfMemory(ctx);
    }
    strcpy(url, "data:image/png;base64,");
    strcat(url, b64);
    free(b64);
    r = JS_NewString(ctx, url);
    free(url);
    return r;
}
static JSValue js_el_to_blob_job(JSContext *ctx, int argc,
                                 JSValueConst *argv)
{
    JSValue cb, blob, r;
    if (argc < 2)
        return JS_UNDEFINED;
    cb = argv[0];
    blob = argv[1];
    r = JS_Call(ctx, cb, JS_UNDEFINED, 1, &blob);
    return r;
}
static JSValue js_el_to_blob(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    int node;
    unsigned char *png;
    size_t len = 0;
    JSValue blob, args[2];
    if (!js_el_is_canvas(ctx, t, &node))
        return JS_UNDEFINED;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_ThrowTypeError(
            ctx, "toBlob requires a callback");
    png = js_canvas_png(node, &len);
    if (!png)
        return JS_ThrowOutOfMemory(ctx);
    blob = js_blob_wrap(ctx, png, len, "image/png");
    if (JS_IsException(blob))
        return blob;
    args[0] = argv[0];
    args[1] = blob;
    if (JS_EnqueueJob(ctx, js_el_to_blob_job, 2, args) < 0) {
        JSValue r = JS_Call(ctx, argv[0], JS_UNDEFINED, 1,
                            &blob);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, blob);
    return JS_UNDEFINED;
}

/* ----- POP-S1: popover + dialog element face -----
   Tag/attr-gated on the shared PhoneElement prototype.
   showPopover/hidePopover/togglePopover exist on every
   element (the HTML rule) and throw InvalidStateError
   when the popover attribute is absent or the state is
   wrong; show/showModal/close/open/returnValue are
   dialog-only (undefined elsewhere, the canvas
   pattern). Errors are Error objects carrying the DOM
   name (no DOMException class, the engine-wide stated
   subset). The state machine itself is below with the
   event dispatch (pop_show/pop_hide). */
static JSValue pop_throw(JSContext *ctx, const char *name,
                         const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return JS_Throw(ctx, e);
}
static int pop_source_arg(JSContext *ctx, int argc,
                          JSValueConst *argv)
{
    /* showPopover({source}) / togglePopover({source}) */
    int i;
    for (i = 0; i < argc; i++) {
        JSValue src;
        if (!JS_IsObject(argv[i]))
            continue;
        src = JS_GetPropertyStr(ctx, argv[i], "source");
        if (!JS_IsUndefined(src) && !JS_IsNull(src)) {
            int n = js_el_node(ctx, src);
            JS_FreeValue(ctx, src);
            return n;
        }
        JS_FreeValue(ctx, src);
    }
    return -1;
}
static JSValue js_el_show_popover(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    int node = js_el_node(ctx, t);
    int r;
    if (node < 0)
        return JS_UNDEFINED;
    r = pop_show(ctx, node,
                 pop_source_arg(ctx, argc, argv));
    if (r == -2)
        return pop_throw(ctx, "InvalidStateError",
                         "element has no popover attribute");
    if (r == -3)
        return pop_throw(ctx, "InvalidStateError",
                         "popover already showing");
    return JS_UNDEFINED;
}
static JSValue js_el_hide_popover(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    int node = js_el_node(ctx, t);
    (void)argc;
    (void)argv;
    if (node < 0)
        return JS_UNDEFINED;
    if (!pop_kind_attr(node))
        return pop_throw(ctx, "InvalidStateError",
                         "element has no popover attribute");
    if (pop_host_state(node) < 1 ||
        pop_host_state(node) > 3)
        return pop_throw(ctx, "InvalidStateError",
                         "popover not showing");
    pop_hide(ctx, node);
    return JS_UNDEFINED;
}
static JSValue js_el_toggle_popover(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    int node = js_el_node(ctx, t);
    int force = -1, showing;
    if (node < 0)
        return JS_FALSE;
    if (!pop_kind_attr(node))
        return pop_throw(ctx, "InvalidStateError",
                         "element has no popover attribute");
    if (argc >= 1 && JS_IsBool(argv[0]))
        force = JS_ToBool(ctx, argv[0]);
    else if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue f = JS_GetPropertyStr(ctx, argv[0],
                                      "force");
        if (JS_IsBool(f))
            force = JS_ToBool(ctx, f);
        JS_FreeValue(ctx, f);
    }
    showing = pop_host_state(node) >= 1 &&
              pop_host_state(node) <= 3;
    if (force == 1 && showing)
        return JS_TRUE;
    if (force == 0 && !showing)
        return JS_FALSE;
    if (showing) {
        pop_hide(ctx, node);
        return JS_FALSE;
    }
    pop_show(ctx, node, pop_source_arg(ctx, argc, argv));
    return JS_NewBool(ctx, pop_host_state(node) >= 1 &&
                           pop_host_state(node) <= 3);
}
static JSValue js_el_popover_get(JSContext *ctx,
                                 JSValueConst t)
{
    int node = js_el_node(ctx, t);
    char v[24];
    if (node < 0 ||
        dom_get_attr(node, "popover", v,
                     (int)sizeof v) < 0)
        return JS_NULL;
    if (!strcmp(v, "manual"))
        return JS_NewString(ctx, "manual");
    if (!strcmp(v, "hint"))
        return JS_NewString(ctx, "hint");
    return JS_NewString(ctx, "auto");
}
static JSValue js_el_popover_set(JSContext *ctx,
                                 JSValueConst t,
                                 JSValueConst a)
{
    int node = js_el_node(ctx, t);
    const char *v;
    if (node < 0)
        return JS_UNDEFINED;
    if (JS_IsNull(a) || JS_IsUndefined(a)) {
        dom_del_attr(node, "popover");
        return JS_UNDEFINED;
    }
    v = JS_ToCString(ctx, a);
    if (v) {
        dom_set_attr(node, "popover", v);
        JS_FreeCString(ctx, v);
    }
    return JS_UNDEFINED;
}
static JSValue js_el_dialog_show(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    int node = js_el_node(ctx, t);
    (void)argc;
    (void)argv;
    if (node < 0 || !pop_is_dialog(node))
        return JS_UNDEFINED;
    if (pop_host_state(node) != 0 ||
        dom_has_attr(node, "open"))
        return pop_throw(ctx, "InvalidStateError",
                         "dialog already open");
    pop_host_show(node, 4, -1);
    dom_set_attr(node, "open", "");
    dom_note_mutation();
    return JS_UNDEFINED;
}
static JSValue js_el_dialog_show_modal(JSContext *ctx,
                                       JSValueConst t,
                                       int argc,
                                       JSValueConst *argv)
{
    int node = js_el_node(ctx, t);
    (void)argc;
    (void)argv;
    if (node < 0 || !pop_is_dialog(node))
        return JS_UNDEFINED;
    if (pop_host_state(node) != 0 ||
        dom_has_attr(node, "open"))
        return pop_throw(ctx, "InvalidStateError",
                         "dialog already open");
    pop_host_show(node, 5, -1);
    dom_set_attr(node, "open", "");
    dom_note_mutation();
    return JS_UNDEFINED;
}
static JSValue js_el_dialog_close(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    int node = js_el_node(ctx, t);
    extern void js_pop_dialog_close(int node,
                                    const char *ret);
    if (node < 0 || !pop_is_dialog(node))
        return JS_UNDEFINED;
    if (pop_host_state(node) == 0 &&
        !dom_has_attr(node, "open"))
        return JS_UNDEFINED; /* close on closed: no-op */
    if (argc >= 1 && !JS_IsUndefined(argv[0])) {
        const char *v = JS_ToCString(ctx, argv[0]);
        js_pop_dialog_close(node, v ? v : "");
        if (v)
            JS_FreeCString(ctx, v);
    } else {
        js_pop_dialog_close(node, 0);
    }
    return JS_UNDEFINED;
}
static JSValue js_el_dialog_open_get(JSContext *ctx,
                                     JSValueConst t)
{
    int node = js_el_node(ctx, t);
    if (node < 0 || !pop_is_dialog(node))
        return JS_UNDEFINED;
    return JS_NewBool(ctx, dom_has_attr(node, "open"));
}
static JSValue js_el_dialog_open_set(JSContext *ctx,
                                     JSValueConst t,
                                     JSValueConst a)
{
    int node = js_el_node(ctx, t);
    if (node < 0 || !pop_is_dialog(node))
        return JS_UNDEFINED;
    if (JS_ToBool(ctx, a)) {
        if (!dom_has_attr(node, "open") &&
            pop_host_state(node) == 0) {
            pop_host_show(node, 4, -1);
            dom_set_attr(node, "open", "");
        }
    } else if (dom_has_attr(node, "open")) {
        extern void js_pop_dialog_close(int node,
                                        const char *ret);
        js_pop_dialog_close(node, 0);
    }
    return JS_UNDEFINED;
}
static JSValue js_el_dialog_ret_get(JSContext *ctx,
                                    JSValueConst t)
{
    int node = js_el_node(ctx, t);
    char v[128];
    if (node < 0 || !pop_is_dialog(node))
        return JS_UNDEFINED;
    pop_host_get_ret(node, v, (int)sizeof v);
    return JS_NewString(ctx, v);
}
static JSValue js_el_dialog_ret_set(JSContext *ctx,
                                    JSValueConst t,
                                    JSValueConst a)
{
    int node = js_el_node(ctx, t);
    const char *v;
    if (node < 0 || !pop_is_dialog(node))
        return JS_UNDEFINED;
    v = JS_ToCString(ctx, a);
    if (v) {
        pop_host_set_ret(node, v);
        JS_FreeCString(ctx, v);
    }
    return JS_UNDEFINED;
}

/* RECORD-S1: canvas.captureStream(frameRate) */
static JSValue js_el_capture_stream(JSContext *ctx,
                                    JSValueConst t,
                                    int argc,
                                    JSValueConst *argv)
{
    int node, fps = -1;
    if (!js_el_is_canvas(ctx, t, &node))
        return JS_UNDEFINED;
    if (argc >= 1 && JS_IsNumber(argv[0])) {
        double d = 0;
        JS_ToFloat64(ctx, &d, argv[0]);
        fps = (int)d;
    }
    return record_capture_stream(ctx, node, fps);
}


/* ----- MEDIA-S1: the <audio> element side -----
   Tag-gated on the shared PhoneElement prototype (the
   canvas pattern; other tags report undefined).
   Stated scope: play() returns a Promise that resolves
   when playback actually starts and rejects when the
   source is not ready / no device / alarm holds the
   output; currentTime and duration are seconds
   (duration NaN until metadata, the HTML rule);
   volume is 0..1 (out-of-range assignment throws
   IndexSizeError, the HTML rule); readyState is 0
   before load and 4 once decoded (whole-source fetch,
   so no intermediate states); src reflects the
   attribute and setting it (or load()) refetches. */
static int js_el_is_audio(JSContext *ctx, JSValueConst t,
                          int *node)
{
    char tag[24];
    *node = js_el_node(ctx, t);
    if (*node < 0)
        return 0;
    dom_tag_name(*node, tag, (int)sizeof tag);
    return strcmp(tag, "audio") == 0 ||
           strcmp(tag, "video") == 0;
}
static int js_el_is_video(JSContext *ctx,
                          JSValueConst t, int *node)
{
    char tag[24];
    *node = js_el_node(ctx, t);
    if (*node < 0)
        return 0;
    dom_tag_name(*node, tag, (int)sizeof tag);
    return strcmp(tag, "video") == 0;
}
struct js_media_st {
    int dur_ms, pos_ms, paused, ended, ready;
    int vol_milli, muted, loop, controls;
    int rate_milli, def_rate_milli, range_end_ms;
};
static int js_media_state_of(JSContext *ctx,
                             JSValueConst t, int *node,
                             struct js_media_st *st)
{
    if (!js_el_is_audio(ctx, t, node))
        return 0;
    if (dom_media_state(*node, &st->dur_ms, &st->pos_ms,
                        &st->paused, &st->ended,
                        &st->ready, &st->vol_milli,
                        &st->muted, &st->loop,
                        &st->controls, &st->rate_milli,
                        &st->def_rate_milli,
                        &st->range_end_ms) != 0) {
        /* parsed but past the registry cap / never
           registered: the empty-media defaults */
        st->dur_ms = -1;
        st->pos_ms = 0;
        st->paused = 1;
        st->ended = 0;
        st->ready = 0;
        st->vol_milli = 1000;
        st->muted = st->loop = st->controls = 0;
        st->rate_milli = st->def_rate_milli = 1000;
        st->range_end_ms = -1;
    }
    return 1;
}
static JSValue js_el_media_play(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    int node, rc;
    JSValue fns[2], prom, r;
    (void)argc;
    (void)argv;
    if (!js_el_is_audio(ctx, t, &node))
        return JS_UNDEFINED;
    prom = JS_NewPromiseCapability(ctx, fns);
    if (JS_IsException(prom))
        return prom;
    rc = dom_media_play(node);
    if (rc == 0) {
        r = JS_Call(ctx, fns[0], JS_UNDEFINED, 0, 0);
    } else {
        JSValue e = JS_NewError(ctx);
        JS_SetPropertyStr(
            ctx, e, "name",
            JS_NewString(ctx, rc == -2 ? "NotSupportedError"
                                       : "NotAllowedError"));
        JS_SetPropertyStr(
            ctx, e, "message",
            JS_NewString(ctx,
                         rc == -2 ? "no audio device"
                         : rc == -3
                             ? "output held by alarm"
                             : "source not ready"));
        r = JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
        JS_FreeValue(ctx, e);
    }
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, fns[0]);
    JS_FreeValue(ctx, fns[1]);
    return prom;
}
static JSValue js_el_media_pause(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    int node;
    (void)argc;
    (void)argv;
    if (js_el_is_audio(ctx, t, &node))
        dom_media_pause(node);
    return JS_UNDEFINED;
}
static JSValue js_el_media_load(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    int node;
    (void)argc;
    (void)argv;
    if (js_el_is_audio(ctx, t, &node))
        dom_media_load(node, 0);
    return JS_UNDEFINED;
}
static JSValue js_el_media_paused_get(JSContext *ctx,
                                      JSValueConst t)
{
    int node;
    struct js_media_st st;
    if (!js_media_state_of(ctx, t, &node, &st))
        return JS_UNDEFINED;
    return JS_NewBool(ctx, st.paused);
}
static JSValue js_el_media_ended_get(JSContext *ctx,
                                     JSValueConst t)
{
    int node;
    struct js_media_st st;
    if (!js_media_state_of(ctx, t, &node, &st))
        return JS_UNDEFINED;
    return JS_NewBool(ctx, st.ended);
}
static JSValue js_el_media_ready_get(JSContext *ctx,
                                     JSValueConst t)
{
    int node;
    struct js_media_st st;
    if (!js_media_state_of(ctx, t, &node, &st))
        return JS_UNDEFINED;
    return JS_NewInt32(ctx, st.ready);
}
static JSValue js_el_media_dur_get(JSContext *ctx,
                                   JSValueConst t)
{
    int node;
    struct js_media_st st;
    if (!js_media_state_of(ctx, t, &node, &st))
        return JS_UNDEFINED;
    if (st.dur_ms < 0)
        return JS_NewFloat64(ctx, 0.0 / 0.0);
    return JS_NewFloat64(ctx, st.dur_ms / 1000.0);
}
static JSValue js_el_media_ct_get(JSContext *ctx,
                                  JSValueConst t)
{
    int node;
    struct js_media_st st;
    if (!js_media_state_of(ctx, t, &node, &st))
        return JS_UNDEFINED;
    return JS_NewFloat64(ctx, st.pos_ms / 1000.0);
}
static JSValue js_el_media_ct_set(JSContext *ctx,
                                  JSValueConst t,
                                  JSValueConst a)
{
    int node;
    double v;
    if (js_el_is_audio(ctx, t, &node) &&
        JS_ToFloat64(ctx, &v, a) >= 0 && v == v) {
        int ms = (int)(v * 1000.0);
        if (v < 0)
            ms = 0;
        if (v > 3600.0)
            ms = 3600000;
        dom_media_seek_ms(node, ms);
    }
    return JS_DupValue(ctx, a);
}
static JSValue js_el_media_vol_get(JSContext *ctx,
                                   JSValueConst t)
{
    int node;
    struct js_media_st st;
    if (!js_media_state_of(ctx, t, &node, &st))
        return JS_UNDEFINED;
    return JS_NewFloat64(ctx, st.vol_milli / 1000.0);
}
static JSValue js_el_media_vol_set(JSContext *ctx,
                                   JSValueConst t,
                                   JSValueConst a)
{
    int node;
    double v;
    if (!js_el_is_audio(ctx, t, &node))
        return JS_DupValue(ctx, a);
    if (JS_ToFloat64(ctx, &v, a) < 0)
        return JS_EXCEPTION;
    if (!(v >= 0.0 && v <= 1.0)) {
        JSValue e = JS_NewError(ctx);
        JS_SetPropertyStr(ctx, e, "name",
                          JS_NewString(ctx,
                                       "IndexSizeError"));
        return JS_Throw(ctx, e);
    }
    dom_media_set_volume(node, (int)(v * 1000.0 + 0.5));
    return JS_DupValue(ctx, a);
}
static JSValue js_el_media_bool_get(JSContext *ctx,
                                    JSValueConst t,
                                    int which)
{
    int node;
    struct js_media_st st;
    if (!js_media_state_of(ctx, t, &node, &st))
        return JS_UNDEFINED;
    return JS_NewBool(ctx, which == 0 ? st.muted
                           : which == 1 ? st.loop
                                        : st.controls);
}
static JSValue js_el_media_muted_get(JSContext *ctx,
                                     JSValueConst t)
{
    return js_el_media_bool_get(ctx, t, 0);
}
static JSValue js_el_media_loop_get(JSContext *ctx,
                                    JSValueConst t)
{
    return js_el_media_bool_get(ctx, t, 1);
}
static JSValue js_el_media_controls_get(JSContext *ctx,
                                        JSValueConst t)
{
    return js_el_media_bool_get(ctx, t, 2);
}
static JSValue js_el_media_bool_set(JSContext *ctx,
                                    JSValueConst t,
                                    JSValueConst a,
                                    int which)
{
    int node, on = JS_ToBool(ctx, a);
    if (js_el_is_audio(ctx, t, &node)) {
        if (which == 0)
            dom_media_set_muted(node, on);
        else if (which == 1)
            dom_media_set_loop(node, on);
        else
            dom_media_set_controls(node, on);
        dom_set_attr(node,
                     which == 0 ? "muted"
                     : which == 1 ? "loop"
                                  : "controls",
                     on ? "" : 0);
    }
    return JS_DupValue(ctx, a);
}
static JSValue js_el_media_muted_set(JSContext *ctx,
                                     JSValueConst t,
                                     JSValueConst a)
{
    return js_el_media_bool_set(ctx, t, a, 0);
}
static JSValue js_el_media_loop_set(JSContext *ctx,
                                    JSValueConst t,
                                    JSValueConst a)
{
    return js_el_media_bool_set(ctx, t, a, 1);
}
static JSValue js_el_media_controls_set(JSContext *ctx,
                                        JSValueConst t,
                                        JSValueConst a)
{
    return js_el_media_bool_set(ctx, t, a, 2);
}
static void js_mse_note_attach(JSContext *ctx, int node,
                               const char *src);
static JSValue js_el_media_src_get(JSContext *ctx,
                                   JSValueConst t)
{
    int node;
    char buf[512];
    /* IFRAME-S1: iframe src resolves against the page */
    {
        char tag[24];
        node = js_el_node(ctx, t);
        if (node >= 0) {
            dom_tag_name(node, tag, (int)sizeof tag);
            if (strcmp(tag, "iframe") == 0) {
                char abs[512];
                extern int sw_host_resolve(
                    const char *base, const char *ref,
                    char *out, int cap);
                if (dom_get_attr(node, "src", buf,
                                 (int)sizeof buf) < 0 ||
                    !buf[0])
                    return JS_NewString(ctx, "");
                if (sw_host_resolve(g_js_url, buf, abs,
                                    (int)sizeof abs) == 0)
                    return JS_NewString(ctx, abs);
                return JS_NewString(ctx, buf);
            }
        }
    }
    /* TT-S1: script src reads back the attribute */
    {
        char tag[24];
        node = js_el_node(ctx, t);
        if (node >= 0) {
            dom_tag_name(node, tag, (int)sizeof tag);
            if (strcmp(tag, "script") == 0) {
                if (dom_get_attr(node, "src", buf,
                                 (int)sizeof buf) < 0)
                    buf[0] = 0;
                return JS_NewString(ctx, buf);
            }
        }
    }
    if (!js_el_is_audio(ctx, t, &node))
        return JS_UNDEFINED;
    if (dom_get_attr(node, "src", buf, (int)sizeof buf) < 0)
        buf[0] = 0;
    return JS_NewString(ctx, buf);
}
static JSValue js_el_media_src_set(JSContext *ctx,
                                   JSValueConst t,
                                   JSValueConst a)
{
    int node;
    const char *v;
    /* IFRAME-S1: setting iframe src navigates the frame
       (queued to the tick scan) */
    {
        char tag[24];
        node = js_el_node(ctx, t);
        if (node >= 0) {
            dom_tag_name(node, tag, (int)sizeof tag);
            if (strcmp(tag, "iframe") == 0) {
                v = JS_ToCString(ctx, a);
                if (v) {
                    dom_set_attr(node, "src", v);
                    iframe_src_changed(node);
                    JS_FreeCString(ctx, v);
                }
                return JS_DupValue(ctx, a);
            }
        }
    }
    /* TT-S1: script src is a TrustedScriptURL sink
       (dynamic script execution itself is the stated
       CSP-S1 no-path residual) */
    {
        char tag[24];
        node = js_el_node(ctx, t);
        if (node >= 0) {
            dom_tag_name(node, tag, (int)sizeof tag);
            if (strcmp(tag, "script") == 0) {
                JSValue unwrapped =
                    tt_unwrap_script_url(
                        ctx, a,
                        "HTMLScriptElement src");
                if (JS_IsException(unwrapped))
                    return unwrapped;
                v = JS_ToCString(ctx, unwrapped);
                if (v) {
                    dom_set_attr(node, "src", v);
                    JS_FreeCString(ctx, v);
                }
                JS_FreeValue(ctx, unwrapped);
                return JS_DupValue(ctx, a);
            }
        }
    }
    if (!js_el_is_audio(ctx, t, &node))
        return JS_DupValue(ctx, a);
    v = JS_ToCString(ctx, a);
    if (v) {
        dom_set_attr(node, "src", v);
        dom_media_load(node, v);
        js_mse_note_attach(ctx, node, v);
        JS_FreeCString(ctx, v);
    }
    return JS_DupValue(ctx, a);
}

/* MEDIA-S2: playbackRate / defaultPlaybackRate /
   buffered / seekable / canPlayType.
   playbackRate is clamped to 0.25..4 by the engine
   (resampling render, pitch shifts - no WSOLA);
   non-positive or non-finite assignment throws
   NotSupportedError. buffered and seekable are the
   same single retained range [0, retained] (whole
   source fetched + decoded before playback; audio
   retained can be shorter than duration at the
   60 s cap), empty before metadata. canPlayType
   answers per element kind against the real
   decoder surface: container alone "maybe" (codec
   not pinned), explicit supported codecs
   "probably", anything we would refuse "". */
static JSValue js_el_media_rate_get(JSContext *ctx,
                                    JSValueConst t,
                                    int is_default)
{
    int node;
    struct js_media_st st;
    if (!js_media_state_of(ctx, t, &node, &st))
        return JS_UNDEFINED;
    return JS_NewFloat64(
        ctx, (is_default ? st.def_rate_milli
                         : st.rate_milli) / 1000.0);
}
static JSValue js_el_media_rate_get0(JSContext *ctx,
                                     JSValueConst t)
{
    return js_el_media_rate_get(ctx, t, 0);
}
static JSValue js_el_media_drate_get(JSContext *ctx,
                                     JSValueConst t)
{
    return js_el_media_rate_get(ctx, t, 1);
}
static JSValue js_el_media_rate_set(JSContext *ctx,
                                    JSValueConst t,
                                    JSValueConst a,
                                    int is_default)
{
    int node;
    double v;
    if (!js_el_is_audio(ctx, t, &node))
        return JS_DupValue(ctx, a);
    if (JS_ToFloat64(ctx, &v, a) < 0)
        return JS_EXCEPTION;
    if (!(v > 0.0) || v != v || v > 1e9) {
        JSValue e = JS_NewError(ctx);
        JS_SetPropertyStr(
            ctx, e, "name",
            JS_NewString(ctx, "NotSupportedError"));
        return JS_Throw(ctx, e);
    }
    dom_media_set_rate(node, (int)(v * 1000.0 + 0.5),
                       is_default);
    return JS_DupValue(ctx, a);
}
static JSValue js_el_media_rate_set0(JSContext *ctx,
                                     JSValueConst t,
                                     JSValueConst a)
{
    return js_el_media_rate_set(ctx, t, a, 0);
}
static JSValue js_el_media_drate_set(JSContext *ctx,
                                     JSValueConst t,
                                     JSValueConst a)
{
    return js_el_media_rate_set(ctx, t, a, 1);
}
/* TimeRanges (MEDIA-S3 multi-range): data[0] = n,
   data[1] = 0 for start() / 1 for end(),
   data[2+2i] / data[3+2i] = range i start/end ms.
   buffered is the real covered ranges; seekable is
   [0, duration] once metadata is known. */
static JSValue js_tr_fn(JSContext *ctx,
                        JSValueConst t, int argc,
                        JSValueConst *argv, int magic,
                        JSValue *data)
{
    int n, which, idx = 0, ms;
    (void)t;
    (void)magic;
    JS_ToInt32(ctx, &n, data[0]);
    JS_ToInt32(ctx, &which, data[1]);
    if (argc > 0)
        JS_ToInt32(ctx, &idx, argv[0]);
    if (idx < 0 || idx >= n || idx >= 8) {
        JSValue e = JS_NewError(ctx);
        JS_SetPropertyStr(
            ctx, e, "name",
            JS_NewString(ctx, "IndexSizeError"));
        return JS_Throw(ctx, e);
    }
    JS_ToInt32(ctx, &ms, data[2 + 2 * idx + which]);
    return JS_NewFloat64(ctx, ms / 1000.0);
}
static JSValue js_tr_make(JSContext *ctx,
                          const int *starts,
                          const int *ends, int n);
static JSValue js_el_media_ranges_common(
    JSContext *ctx, JSValueConst t, int seekable)
{
    int node, starts[8], ends[8], n;
    if (!js_el_is_audio(ctx, t, &node))
        return JS_UNDEFINED;
    n = dom_media_ranges(node, seekable, starts, ends,
                         8);
    return js_tr_make(ctx, starts, ends, n);
}
static JSValue js_el_media_buffered_get(JSContext *ctx,
                                        JSValueConst t)
{
    return js_el_media_ranges_common(ctx, t, 0);
}
static JSValue js_el_media_seekable_get(JSContext *ctx,
                                        JSValueConst t)
{
    return js_el_media_ranges_common(ctx, t, 1);
}
/* canPlayType helpers: token compare, case-insens */
static int js_mime_tok_eq(const char *a, int alen,
                          const char *b)
{
    int i;
    for (i = 0; i < alen; i++) {
        char ca = a[i], cb = b[i];
        if (!cb)
            return 0;
        if (ca >= 'A' && ca <= 'Z')
            ca = (char)(ca - 'A' + 'a');
        if (ca != cb)
            return 0;
    }
    return b[alen] == 0;
}
/* VIDEO-S8: AV1 codec token - bare "av01", or
   av01.P.<level+tier>.DD with P in 0..2 and DD a
   bit depth that profile allows (0/1: 08/10,
   2: 10/12); further fields tolerated. Chroma is
   not in the string head (profile+depth imply it
   except profile2-12); mono/superres still refuse
   at decode, matching av1dec.h. */
static int js_av1_codec_ok(const char *t, int tl)
{
    int i, prof, depth;
    if (js_mime_tok_eq(t, tl, "av01"))
        return 1;
    if (tl < 12 || !js_mime_tok_eq(t, 5, "av01."))
        return 0;
    if (t[5] < '0' || t[5] > '2' || t[6] != '.')
        return 0;
    prof = t[5] - '0';
    i = 7;
    while (i < tl && t[i] != '.')
        i++;
    if (i == 7 || i + 3 > tl)
        return 0;
    if (t[i + 1] < '0' || t[i + 1] > '9' ||
        t[i + 2] < '0' || t[i + 2] > '9')
        return 0;
    depth = (t[i + 1] - '0') * 10 + (t[i + 2] - '0');
    if (prof == 2 ? (depth != 10 && depth != 12)
                  : (depth != 8 && depth != 10))
        return 0;
    return i + 3 == tl || t[i + 3] == '.';
}
/* VIDEO-S7: HEVC codec token, supported subset
   only - bare "hev1"/"hvc1", or profile 1 Main,
   2 Main10, 3 Main Still, 4 RExt (4:2:2/4:4:4,
   8/10-bit; further fields tolerated).  The codec
   string does not encode chroma/bit depth beyond
   profile, so this answers the profile family;
   mono/PCM/range-ext streams still refuse at
   decode.  Other profiles refuse. */
static int js_hevc_codec_ok(const char *t, int tl)
{
    if (js_mime_tok_eq(t, tl, "hev1") ||
        js_mime_tok_eq(t, tl, "hvc1"))
        return 1;
    if (tl < 8)
        return 0;
    if (!js_mime_tok_eq(t, 5, "hev1.") &&
        !js_mime_tok_eq(t, 5, "hvc1."))
        return 0;
    if (t[5] < '1' || t[5] > '4' || t[6] != '.')
        return 0;
    return 1;
}
static JSValue js_el_media_canplay(JSContext *ctx,
                                   JSValueConst t,
                                   int argc,
                                   JSValueConst *argv)
{
    int node, is_video, i;
    const char *mime, *semi, *slash;
    char type[64];
    int tlen;
    /* supported codec tokens per container family */
    static const char *const wav_codecs[] = {
        "1", "pcm", 0
    };
    static const char *const mp3_codecs[] = { "mp3", 0 };
    static const char *const ogg_codecs[] = {
        "opus", "vorbis", "flac", 0
    };
    static const char *const opus_codecs[] = { "opus", 0 };
    static const char *const flac_codecs[] = { "flac", 0 };
    static const char *const aac_codecs[] = {
        "mp4a.40.2", "mp4a.40.5",
        "mp4a.40.29", 0
    };
    static const char *const webm_codecs[] = {
        "vp8", "vp9", "opus", "vorbis", 0
    };
    /* VIDEO-S2: "avc1" is a prefix sentinel - any
       avc1.PPCCLL with a supported profile byte
       (66 Baseline, 77 Main, 88 Extended, 100 High)
       counts; mp4a AAC companions as audio side */
    static const char *const mp4_codecs[] = {
        "avc1", "mp4a.40.2", "mp4a.40.5",
        "mp4a.40.29", 0
    };
    const char *const *allowed = 0;
    const char *answer = "";
    int implied = 0; /* mime names the codec itself */
    if (!js_el_is_audio(ctx, t, &node))
        return JS_UNDEFINED;
    is_video = js_el_is_video(ctx, t, &node);
    if (argc < 1)
        return JS_NewString(ctx, "");
    mime = JS_ToCString(ctx, argv[0]);
    if (!mime)
        return JS_EXCEPTION;
    while (*mime == ' ' || *mime == '\t')
        mime++;
    semi = strchr(mime, ';');
    tlen = semi ? (int)(semi - mime) : (int)strlen(mime);
    while (tlen > 0 &&
           (mime[tlen - 1] == ' ' || mime[tlen - 1] == '\t'))
        tlen--;
    if (tlen <= 0 || tlen >= (int)sizeof type)
        goto done;
    memcpy(type, mime, tlen);
    type[tlen] = 0;
    slash = strchr(type, '/');
    if (!slash || slash == type || !slash[1])
        goto done;
    if (!is_video) {
        if (js_mime_tok_eq(type, tlen, "audio/wav") ||
            js_mime_tok_eq(type, tlen, "audio/x-wav") ||
            js_mime_tok_eq(type, tlen, "audio/wave") ||
            js_mime_tok_eq(type, tlen,
                           "audio/vnd.wave"))
            allowed = wav_codecs;
        else if (js_mime_tok_eq(type, tlen, "audio/mpeg") ||
                 js_mime_tok_eq(type, tlen, "audio/mp3") ||
                 js_mime_tok_eq(type, tlen, "audio/x-mpeg"))
            allowed = mp3_codecs;
        else if (js_mime_tok_eq(type, tlen, "audio/ogg"))
            allowed = ogg_codecs;
        else if (js_mime_tok_eq(type, tlen, "audio/opus")) {
            allowed = opus_codecs;
            implied = 1;
        } else if (js_mime_tok_eq(type, tlen, "audio/flac") ||
                   js_mime_tok_eq(type, tlen,
                                  "audio/x-flac")) {
            allowed = flac_codecs;
            implied = 1;
        } else if (js_mime_tok_eq(type, tlen, "audio/aac") ||
                   js_mime_tok_eq(type, tlen, "audio/mp4") ||
                   js_mime_tok_eq(type, tlen, "audio/x-m4a") ||
                   js_mime_tok_eq(type, tlen, "audio/m4a"))
            allowed = aac_codecs;
    } else {
        if (js_mime_tok_eq(type, tlen, "video/webm"))
            allowed = webm_codecs;
        else if (js_mime_tok_eq(type, tlen,
                                "video/mp4") ||
                 js_mime_tok_eq(type, tlen,
                                "video/x-m4v"))
            allowed = mp4_codecs;
    }
    if (!allowed)
        goto done;
    /* scan parameters for codecs= */
    {
        const char *p = semi;
        const char *codecs = 0;
        int clen = 0;
        while (p && *p == ';') {
            const char *name, *eq, *vend;
            p++;
            while (*p == ' ' || *p == '\t')
                p++;
            name = p;
            eq = strchr(p, '=');
            if (!eq)
                break;
            vend = strchr(eq, ';');
            if (!vend)
                vend = eq + strlen(eq);
            if (js_mime_tok_eq(name, (int)(eq - name),
                               "codecs")) {
                codecs = eq + 1;
                clen = (int)(vend - codecs);
            }
            p = vend;
        }
        if (!codecs) {
            answer = implied ? "probably" : "maybe";
            goto done;
        }
        while (clen > 0 &&
               (codecs[0] == ' ' || codecs[0] == '\t')) {
            codecs++;
            clen--;
        }
        if (clen >= 2 && codecs[0] == '"' &&
            codecs[clen - 1] == '"') {
            codecs++;
            clen -= 2;
        }
        if (clen <= 0) {
            answer = implied ? "probably" : "maybe";
            goto done;
        }
        /* every listed codec must be supported; a
           video element additionally needs a video
           codec present (an audio-only stream does
           not play in <video> here). VIDEO-S3:
           vp09.00.* (profile 0) in webm counts as
           vp9; other vp09 profiles and vp09 in mp4
           refuse. VIDEO-S8: av01 profile 0/1/2
           counts in webm and mp4 alike. */
        {
            int saw_vp8 = 0, saw_avc1 = 0, saw_av1 = 0,
                saw_hevc = 0, ok = 1, pos = 0;
            while (pos <= clen) {
                int end = pos, a, b, found = 0;
                while (end < clen && codecs[end] != ',')
                    end++;
                a = pos;
                b = end;
                while (a < b &&
                       (codecs[a] == ' ' ||
                        codecs[a] == '\t'))
                    a++;
                while (b > a &&
                       (codecs[b - 1] == ' ' ||
                        codecs[b - 1] == '\t'))
                    b--;
                if (b > a) {
                    for (i = 0; allowed[i]; i++)
                        if (js_mime_tok_eq(codecs + a,
                                           b - a,
                                           allowed[i]))
                            found = 1;
                    if (js_mime_tok_eq(codecs + a, b - a,
                                       "vp8") ||
                        js_mime_tok_eq(codecs + a, b - a,
                                       "vp9"))
                        saw_vp8 = 1;
                    if (allowed == webm_codecs &&
                        b - a >= 7 &&
                        js_mime_tok_eq(codecs + a, 7,
                                       "vp09.00")) {
                        found = 1;
                        saw_vp8 = 1;
                    }
                    /* avc1.PPCCLL: profile byte PP is
                       hex; Baseline/Main/Extended/
                       High 8-bit 4:2:0 only - High10
                       (110), High422 (122), High444
                       (244) and friends refuse */
                    if (allowed == mp4_codecs &&
                        b - a >= 11 &&
                        js_mime_tok_eq(codecs + a, 5,
                                       "avc1.")) {
                        int pp = 0, k, hexok = 1;
                        for (k = 0; k < 2; k++) {
                            char c = codecs[a + 5 + k];
                            pp <<= 4;
                            if (c >= '0' && c <= '9')
                                pp |= c - '0';
                            else if (c >= 'a' &&
                                     c <= 'f')
                                pp |= c - 'a' + 10;
                            else if (c >= 'A' &&
                                     c <= 'F')
                                pp |= c - 'A' + 10;
                            else
                                hexok = 0;
                        }
                        if (hexok &&
                            (pp == 66 || pp == 77 ||
                             pp == 88 || pp == 100)) {
                            found = 1;
                            saw_avc1 = 1;
                        }
                    }
                    if (allowed == mp4_codecs &&
                        js_mime_tok_eq(codecs + a, b - a,
                                       "avc1"))
                        saw_avc1 = 1;
                    if ((allowed == webm_codecs ||
                         allowed == mp4_codecs) &&
                        js_av1_codec_ok(codecs + a,
                                        b - a)) {
                        found = 1;
                        saw_av1 = 1;
                    }
                    if (allowed == mp4_codecs &&
                        js_hevc_codec_ok(codecs + a,
                                         b - a)) {
                        found = 1;
                        saw_hevc = 1;
                    }
                    if (!found)
                        ok = 0;
                }
                if (end >= clen)
                    break;
                pos = end + 1;
            }
            if (ok && (!is_video || saw_vp8 ||
                       saw_avc1 || saw_av1 ||
                       saw_hevc))
                answer = "probably";
        }
    }
done:
    {
        JSValue r = JS_NewString(ctx, answer);
        JS_FreeCString(ctx, mime);
        return r;
    }
}

/* VIDEO-S1: video-only properties */
static JSValue js_el_video_w_get(JSContext *ctx,
                                 JSValueConst t)
{
    int node, w = 0, h = 0;
    if (!js_el_is_video(ctx, t, &node))
        return JS_UNDEFINED;
    dom_video_size(node, &w, &h);
    return JS_NewInt32(ctx, w);
}
static JSValue js_el_video_h_get(JSContext *ctx,
                                 JSValueConst t)
{
    int node, w = 0, h = 0;
    if (!js_el_is_video(ctx, t, &node))
        return JS_UNDEFINED;
    dom_video_size(node, &w, &h);
    return JS_NewInt32(ctx, h);
}
static JSValue js_el_video_poster_get(JSContext *ctx,
                                      JSValueConst t)
{
    int node;
    char buf[512];
    if (!js_el_is_video(ctx, t, &node))
        return JS_UNDEFINED;
    if (dom_get_attr(node, "poster", buf,
                     (int)sizeof buf) < 0)
        buf[0] = 0;
    return JS_NewString(ctx, buf);
}
static JSValue js_el_video_poster_set(JSContext *ctx,
                                      JSValueConst t,
                                      JSValueConst a)
{
    int node;
    const char *v;
    if (!js_el_is_video(ctx, t, &node))
        return JS_DupValue(ctx, a);
    v = JS_ToCString(ctx, a);
    if (v) {
        dom_set_attr(node, "poster", v);
        JS_FreeCString(ctx, v);
    }
    return JS_DupValue(ctx, a);
}

/* ---------- MEDIA-S3: MSE + fullscreen/PiP JS ---
   Subset, stated: one merged SourceBuffer (audio
   and video in the same append stream - the
   dash.js-style split A/V buffers throw
   NotSupportedError), fMP4 (init + moof/mdat) and
   WebM (init + clusters) for <video>, audio/mp4
   (AAC) and audio/webm (Opus/Vorbis) for <audio>.
   appendBuffer parses synchronously; updatestart /
   update / updateend / error and sourceopen /
   sourceended are queued as timer tasks so handlers
   never run inside the appending burst. updating is
   true from appendBuffer until just before
   updateend. timestampOffset shifts whole append
   segments (recorded at segment boundaries in
   ui.c). SourceBuffer.remove drops indexed frames
   (source bytes retained). mode is "segments" only.
   Fullscreen/PiP are <video>-only (other elements
   reject NotSupportedError); fullscreenEnabled is
   always true; no user-gesture requirement;
   document fullscreenchange listeners are mapped
   onto the <html> element (bubbling reaches them).
   URL.createObjectURL supports MediaSource (real
   attach) and Blob (returns a blob: URL that media
   elements cannot play - stated). */
static JSValue js_throw_named(JSContext *ctx,
                              const char *name,
                              const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return JS_Throw(ctx, e);
}
static JSValue js_promise_done(JSContext *ctx, int ok,
                               const char *name,
                               const char *msg,
                               JSValue val)
{
    JSValue fns[2], prom, r;
    prom = JS_NewPromiseCapability(ctx, fns);
    if (JS_IsException(prom)) {
        JS_FreeValue(ctx, val);
        return prom;
    }
    if (ok) {
        r = JS_Call(ctx, fns[0], JS_UNDEFINED, 1, &val);
    } else {
        JSValue e = JS_NewError(ctx);
        JS_SetPropertyStr(ctx, e, "name",
                          JS_NewString(ctx, name));
        JS_SetPropertyStr(ctx, e, "message",
                          JS_NewString(ctx, msg));
        r = JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
        JS_FreeValue(ctx, e);
    }
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, val);
    JS_FreeValue(ctx, fns[0]);
    JS_FreeValue(ctx, fns[1]);
    return prom;
}
/* multi-range TimeRanges: data[0]=n, data[1]=which,
   data[2+2i]=start_ms, data[3+2i]=end_ms */
static JSValue js_tr_make(JSContext *ctx,
                          const int *starts,
                          const int *ends, int n)
{
    JSValue o, data[18];
    int i;
    if (n < 0)
        n = 0;
    if (n > 8)
        n = 8;
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "length",
                      JS_NewInt32(ctx, n));
    for (i = 0; i < 18; i++)
        data[i] = JS_NewInt32(ctx, 0);
    JS_FreeValue(ctx, data[0]);
    data[0] = JS_NewInt32(ctx, n);
    for (i = 0; i < n; i++) {
        JS_FreeValue(ctx, data[2 + 2 * i]);
        JS_FreeValue(ctx, data[3 + 2 * i]);
        data[2 + 2 * i] = JS_NewInt32(ctx, starts[i]);
        data[3 + 2 * i] = JS_NewInt32(ctx, ends[i]);
    }
    JS_FreeValue(ctx, data[1]);
    data[1] = JS_NewInt32(ctx, 0);
    JS_SetPropertyStr(
        ctx, o, "start",
        JS_NewCFunctionData(ctx, js_tr_fn, 1, 0, 18,
                            data));
    JS_FreeValue(ctx, data[1]);
    data[1] = JS_NewInt32(ctx, 1);
    JS_SetPropertyStr(
        ctx, o, "end",
        JS_NewCFunctionData(ctx, js_tr_fn, 1, 0, 18,
                            data));
    for (i = 0; i < 18; i++)
        JS_FreeValue(ctx, data[i]);
    return o;
}
struct js_mse_lis {
    char type[24];
    JSValue fn;
};
struct js_mse {
    int id;
    int open_queued;
    int has_sb;
    JSValue sb;
    struct js_mse_lis lis[8];
    int nlis;
};
struct js_sb {
    int mse_id;
    int updating;
    double append_start;
    double append_end;
    struct js_mse_lis lis[8];
    int nlis;
};
static JSClassID g_mse_class_id, g_sb_class_id;
static JSValue g_mse_objs[4];
static unsigned char g_mse_filled[4];
static int g_mse_obj_ids[4];
static JSValue g_sb_objs[4];
static unsigned char g_sb_filled[4];
static struct {
    int node;
    int mse_id;     /* >=0 MSE, -1 MediaStream */
    int stream_idx; /* record.c stream slot */
    long frame_seq; /* last pushed frame seq */
    JSValue obj;
} g_srcobj[8];
static unsigned char g_srcobj_filled[8];
static void js_mse_finalizer(JSRuntime *rt, JSValue v)
{
    struct js_mse *m =
        (struct js_mse *)JS_GetOpaque(v, g_mse_class_id);
    (void)rt;
    free(m);
}
static void js_sb_finalizer(JSRuntime *rt, JSValue v)
{
    struct js_sb *b =
        (struct js_sb *)JS_GetOpaque(v, g_sb_class_id);
    (void)rt;
    free(b);
}
static struct js_mse *js_mse_of(JSValueConst v)
{
    return (struct js_mse *)JS_GetOpaque(v,
                                         g_mse_class_id);
}
static struct js_sb *js_sb_of(JSValueConst v)
{
    return (struct js_sb *)JS_GetOpaque(v,
                                        g_sb_class_id);
}
static JSValue js_mse_event_fn(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv,
                               int magic, JSValue *data)
{
    const char *type;
    struct js_mse_lis *lis = 0;
    int nlis = 0, i;
    JSValue ev;
    (void)t;
    (void)argc;
    (void)argv;
    (void)magic;
    type = JS_ToCString(ctx, data[1]);
    if (!type)
        return JS_UNDEFINED;
    {
        struct js_mse *m = js_mse_of(data[0]);
        struct js_sb *b = js_sb_of(data[0]);
        if (m) {
            lis = m->lis;
            nlis = m->nlis;
        } else if (b) {
            if (strcmp(type, "updateend") == 0)
                b->updating = 0;
            lis = b->lis;
            nlis = b->nlis;
        }
    }
    ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type",
                      JS_NewString(ctx, type));
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, data[0]));
    JS_SetPropertyStr(ctx, ev, "currentTarget",
                      JS_DupValue(ctx, data[0]));
    for (i = 0; i < nlis; i++) {
        JSValue r;
        if (strcmp(lis[i].type, type) != 0)
            continue;
        r = JS_Call(ctx, lis[i].fn, data[0], 1, &ev);
        if (JS_IsException(r))
            js_report_exception(ctx);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, ev);
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static void js_queue_obj_event(JSContext *ctx,
                               JSValue obj,
                               const char *type)
{
    int i;
    JSValue data[2], fn;
    for (i = 0; i < JS_MAX_TIMERS; i++)
        if (!g_timers[i].active)
            break;
    if (i >= JS_MAX_TIMERS)
        return;
    data[0] = JS_DupValue(ctx, obj);
    data[1] = JS_NewString(ctx, type);
    fn = JS_NewCFunctionData(ctx, js_mse_event_fn, 0, 0,
                             2, data);
    JS_FreeValue(ctx, data[0]);
    JS_FreeValue(ctx, data[1]);
    g_timers[i].id = g_timer_seq++;
    g_timers[i].active = 1;
    g_timers[i].interval = 0;
    g_timers[i].due = js_host_millis();
    g_timers[i].frame = -1;
    g_timers[i].fn = fn;
}
static void js_mse_track(JSContext *ctx, JSValue obj,
                         int id)
{
    int i;
    for (i = 0; i < 4; i++)
        if (!g_mse_filled[i]) {
            g_mse_objs[i] = JS_DupValue(ctx, obj);
            g_mse_obj_ids[i] = id;
            g_mse_filled[i] = 1;
            return;
        }
}
static JSValue js_mse_find_obj(int id)
{
    int i;
    for (i = 0; i < 4; i++)
        if (g_mse_filled[i] && g_mse_obj_ids[i] == id)
            return g_mse_objs[i];
    return JS_UNDEFINED;
}
static void js_srcobj_set(JSContext *ctx, int node,
                          int mse_id, JSValue obj)
{
    int i, slot = -1;
    for (i = 0; i < 8; i++) {
        if (g_srcobj_filled[i] &&
            g_srcobj[i].node == node) {
            slot = i;
            break;
        }
        if (!g_srcobj_filled[i] && slot < 0)
            slot = i;
    }
    if (slot < 0)
        return;
    if (g_srcobj_filled[slot])
        JS_FreeValue(ctx, g_srcobj[slot].obj);
    g_srcobj[slot].node = node;
    g_srcobj[slot].mse_id = mse_id;
    g_srcobj[slot].stream_idx = -1;
    g_srcobj[slot].frame_seq = -1;
    g_srcobj[slot].obj = JS_DupValue(ctx, obj);
    g_srcobj_filled[slot] = 1;
}
static void js_mse_clear_srcobj(JSContext *ctx, int node)
{
    int i;
    for (i = 0; i < 8; i++)
        if (g_srcobj_filled[i] &&
            g_srcobj[i].node == node) {
            JS_FreeValue(ctx, g_srcobj[i].obj);
            g_srcobj_filled[i] = 0;
        }
}
static void js_mse_maybe_sourceopen(JSContext *ctx,
                                    JSValue obj)
{
    struct js_mse *m = js_mse_of(obj);
    if (m && !m->open_queued &&
        dom_mse_ready(m->id) == 1) {
        m->open_queued = 1;
        js_queue_obj_event(ctx, obj, "sourceopen");
    }
}
static void js_mse_note_attach(JSContext *ctx, int node,
                               const char *src)
{
    /* ORIGIN-S1: blob:<origin>/alexphone-ms-<id>
       (legacy blob:alexphone-ms-<id> still parses) */
    const char *pre = strstr(src, "alexphone-ms-");
    int id = 0, i;
    JSValue obj;
    if (!pre || strncmp(src, "blob:", 5) != 0) {
        js_mse_clear_srcobj(ctx, node);
        return;
    }
    for (i = (int)(pre - src) + 13;
         src[i] >= '0' && src[i] <= '9'; i++)
        id = id * 10 + (src[i] - '0');
    obj = js_mse_find_obj(id);
    if (JS_IsUndefined(obj))
        return;
    js_srcobj_set(ctx, node, id, obj);
    js_mse_maybe_sourceopen(ctx, obj);
}
static void js_mse_end_page(JSContext *ctx)
{
    int i, k;
    for (i = 0; i < 4; i++)
        if (g_sb_filled[i]) {
            struct js_sb *b = js_sb_of(g_sb_objs[i]);
            if (b) {
                for (k = 0; k < b->nlis; k++)
                    JS_FreeValue(ctx, b->lis[k].fn);
                b->nlis = 0;
            }
        }
    for (i = 0; i < 4; i++)
        if (g_mse_filled[i]) {
            struct js_mse *m = js_mse_of(g_mse_objs[i]);
            if (m) {
                for (k = 0; k < m->nlis; k++)
                    JS_FreeValue(ctx, m->lis[k].fn);
                m->nlis = 0;
                if (m->has_sb) {
                    JS_FreeValue(ctx, m->sb);
                    m->has_sb = 0;
                }
            }
        }
    for (i = 0; i < 8; i++)
        if (g_srcobj_filled[i]) {
            JS_FreeValue(ctx, g_srcobj[i].obj);
            g_srcobj_filled[i] = 0;
        }
    for (i = 0; i < 4; i++)
        if (g_sb_filled[i]) {
            JS_FreeValue(ctx, g_sb_objs[i]);
            g_sb_filled[i] = 0;
        }
    for (i = 0; i < 4; i++)
        if (g_mse_filled[i]) {
            JS_FreeValue(ctx, g_mse_objs[i]);
            g_mse_filled[i] = 0;
            g_mse_obj_ids[i] = 0;
        }
}
/* mime -> host kind 1 v/mp4 2 v/webm 3 a/mp4
   4 a/webm, 0 unsupported. Codecs, when present,
   must all be decodable and a video kind must name
   its video codec. */
static int js_mse_mime_kind(const char *mime)
{
    const char *semi, *p, *codecs = 0;
    char type[64];
    int tlen, kind = 0, clen = 0;
    while (*mime == ' ' || *mime == '\t')
        mime++;
    semi = strchr(mime, ';');
    tlen = semi ? (int)(semi - mime) : (int)strlen(mime);
    while (tlen > 0 &&
           (mime[tlen - 1] == ' ' ||
            mime[tlen - 1] == '\t'))
        tlen--;
    if (tlen <= 0 || tlen >= (int)sizeof type)
        return 0;
    memcpy(type, mime, (size_t)tlen);
    type[tlen] = 0;
    if (js_mime_tok_eq(type, tlen, "video/mp4"))
        kind = 1;
    else if (js_mime_tok_eq(type, tlen, "video/webm"))
        kind = 2;
    else if (js_mime_tok_eq(type, tlen, "audio/mp4"))
        kind = 3;
    else if (js_mime_tok_eq(type, tlen, "audio/webm"))
        kind = 4;
    else
        return 0;
    p = semi;
    while (p && *p == ';') {
        const char *name, *eq, *vend;
        p++;
        while (*p == ' ' || *p == '\t')
            p++;
        name = p;
        eq = strchr(p, '=');
        if (!eq)
            break;
        vend = strchr(eq, ';');
        if (!vend)
            vend = eq + strlen(eq);
        if (js_mime_tok_eq(name, (int)(eq - name),
                           "codecs")) {
            codecs = eq + 1;
            clen = (int)(vend - codecs);
        }
        p = vend;
    }
    if (!codecs)
        return kind;
    while (clen > 0 &&
           (codecs[0] == ' ' || codecs[0] == '\t')) {
        codecs++;
        clen--;
    }
    if (clen >= 2 && codecs[0] == '"' &&
        codecs[clen - 1] == '"') {
        codecs++;
        clen -= 2;
    }
    if (clen <= 0)
        return kind;
    {
        int saw_video = 0, pos = 0;
        while (pos <= clen) {
            int end = pos, a, b, ok = 0;
            while (end < clen && codecs[end] != ',')
                end++;
            a = pos;
            b = end;
            while (a < b &&
                   (codecs[a] == ' ' ||
                    codecs[a] == '\t'))
                a++;
            while (b > a &&
                   (codecs[b - 1] == ' ' ||
                    codecs[b - 1] == '\t'))
                b--;
            if (b > a) {
                const char *t = codecs + a;
                int tl = b - a;
                int aac =
                    js_mime_tok_eq(t, tl, "mp4a.40.2") ||
                    js_mime_tok_eq(t, tl, "mp4a.40.5") ||
                    js_mime_tok_eq(t, tl, "mp4a.40.29");
                int opus = js_mime_tok_eq(t, tl, "opus");
                int vorbis =
                    js_mime_tok_eq(t, tl, "vorbis");
                if (kind == 1) {
                    if (aac)
                        ok = 1;
                    /* VIDEO-S8: av01 profile 0/1/2 */
                    if (js_av1_codec_ok(t, tl)) {
                        ok = 1;
                        saw_video = 1;
                    }
                    if (js_mime_tok_eq(t, tl, "avc1")) {
                        ok = 1;
                        saw_video = 1;
                    }
                    /* VIDEO-S7: hev1/hvc1 Main/Main10/RExt */
                    if (js_hevc_codec_ok(t, tl)) {
                        ok = 1;
                        saw_video = 1;
                    }
                    if (tl >= 11 &&
                        js_mime_tok_eq(t, 5, "avc1.")) {
                        int pp = 0, k, hexok = 1;
                        for (k = 0; k < 2; k++) {
                            char c = t[5 + k];
                            pp <<= 4;
                            if (c >= '0' && c <= '9')
                                pp |= c - '0';
                            else if (c >= 'a' &&
                                     c <= 'f')
                                pp |= c - 'a' + 10;
                            else if (c >= 'A' &&
                                     c <= 'F')
                                pp |= c - 'A' + 10;
                            else
                                hexok = 0;
                        }
                        if (hexok &&
                            (pp == 66 || pp == 77 ||
                             pp == 88 || pp == 100)) {
                            ok = 1;
                            saw_video = 1;
                        }
                    }
                } else if (kind == 2) {
                    if (opus || vorbis)
                        ok = 1;
                    if (js_av1_codec_ok(t, tl)) {
                        ok = 1;
                        saw_video = 1;
                    }
                    if (js_mime_tok_eq(t, tl, "vp8") ||
                        js_mime_tok_eq(t, tl, "vp9") ||
                        (tl >= 7 &&
                         js_mime_tok_eq(t, 7,
                                        "vp09.00"))) {
                        ok = 1;
                        saw_video = 1;
                    }
                } else if (kind == 3) {
                    ok = aac;
                } else {
                    ok = opus || vorbis;
                }
                if (!ok)
                    return 0;
            }
            if (end >= clen)
                break;
            pos = end + 1;
        }
        if ((kind == 1 || kind == 2) && !saw_video)
            return 0;
    }
    return kind;
}
static JSValue js_mse_ctor(JSContext *ctx,
                           JSValueConst t, int argc,
                           JSValueConst *argv)
{
    struct js_mse *m;
    JSValue o;
    int id;
    (void)t;
    (void)argc;
    (void)argv;
    id = dom_mse_create();
    if (id < 0)
        return js_throw_named(
            ctx, "QuotaExceededError",
            "too many MediaSource objects");
    m = (struct js_mse *)calloc(1, sizeof *m);
    if (!m)
        return JS_ThrowOutOfMemory(ctx);
    m->id = id;
    o = JS_NewObjectClass(ctx, g_mse_class_id);
    if (JS_IsException(o)) {
        free(m);
        return o;
    }
    JS_SetOpaque(o, m);
    js_mse_track(ctx, o, id);
    return o;
}
static JSValue js_mse_is_type_supported(
    JSContext *ctx, JSValueConst t, int argc,
    JSValueConst *argv)
{
    const char *mime;
    int kind = 0;
    (void)t;
    if (argc < 1)
        return JS_NewBool(ctx, 0);
    mime = JS_ToCString(ctx, argv[0]);
    if (mime) {
        kind = js_mse_mime_kind(mime);
        JS_FreeCString(ctx, mime);
    }
    return JS_NewBool(ctx, kind != 0);
}
static JSValue js_mse_ready_get(JSContext *ctx,
                                JSValueConst t)
{
    struct js_mse *m = js_mse_of(t);
    int r = m ? dom_mse_ready(m->id) : 0;
    return JS_NewString(ctx, r == 1   ? "open"
                             : r == 2 ? "ended"
                                      : "closed");
}
static JSValue js_mse_buffers_get(JSContext *ctx,
                                  JSValueConst t)
{
    struct js_mse *m = js_mse_of(t);
    JSValue o = JS_NewObject(ctx);
    int n = (m && m->has_sb) ? 1 : 0;
    JS_SetPropertyStr(ctx, o, "length",
                      JS_NewInt32(ctx, n));
    if (n)
        JS_SetPropertyUint32(ctx, o, 0,
                             JS_DupValue(ctx, m->sb));
    return o;
}
static JSValue js_sb_ctor_illegal(JSContext *ctx,
                                  JSValueConst t,
                                  int argc,
                                  JSValueConst *argv)
{
    (void)t;
    (void)argc;
    (void)argv;
    return JS_ThrowTypeError(
        ctx, "SourceBuffer is not constructible");
}
static JSValue js_mse_add_buffer(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    struct js_mse *m = js_mse_of(t);
    const char *mime;
    int kind, rc, i;
    struct js_sb *b;
    JSValue o;
    if (!m || argc < 1)
        return JS_ThrowTypeError(ctx,
                                 "mime type required");
    if (dom_mse_ready(m->id) != 1)
        return js_throw_named(ctx, "InvalidStateError",
                              "MediaSource is not open");
    mime = JS_ToCString(ctx, argv[0]);
    if (!mime)
        return JS_EXCEPTION;
    kind = js_mse_mime_kind(mime);
    JS_FreeCString(ctx, mime);
    if (!kind)
        return js_throw_named(ctx, "NotSupportedError",
                              "unsupported mime type");
    rc = dom_mse_add_buffer(m->id, kind);
    if (rc == -2)
        return js_throw_named(ctx, "InvalidStateError",
                              "MediaSource is not open");
    if (rc != 0)
        return js_throw_named(
            ctx, "NotSupportedError",
            "single merged SourceBuffer subset");
    b = (struct js_sb *)calloc(1, sizeof *b);
    if (!b)
        return JS_ThrowOutOfMemory(ctx);
    b->mse_id = m->id;
    b->append_end = 1e30;
    o = JS_NewObjectClass(ctx, g_sb_class_id);
    if (JS_IsException(o)) {
        free(b);
        return o;
    }
    JS_SetOpaque(o, b);
    m->sb = JS_DupValue(ctx, o);
    m->has_sb = 1;
    for (i = 0; i < 4; i++)
        if (!g_sb_filled[i]) {
            g_sb_objs[i] = JS_DupValue(ctx, o);
            g_sb_filled[i] = 1;
            break;
        }
    return o;
}
static JSValue js_mse_remove_buffer(JSContext *ctx,
                                    JSValueConst t,
                                    int argc,
                                    JSValueConst *argv)
{
    (void)t;
    (void)argc;
    (void)argv;
    return js_throw_named(
        ctx, "NotSupportedError",
        "removeSourceBuffer is not in the subset");
}
static JSValue js_mse_end_of_stream(JSContext *ctx,
                                    JSValueConst t,
                                    int argc,
                                    JSValueConst *argv)
{
    struct js_mse *m = js_mse_of(t);
    (void)argc;
    (void)argv;
    if (!m || dom_mse_ready(m->id) != 1)
        return js_throw_named(ctx, "InvalidStateError",
                              "MediaSource is not open");
    if (dom_mse_end(m->id) != 0)
        return js_throw_named(ctx, "InvalidStateError",
                              "endOfStream failed");
    js_queue_obj_event(ctx, t, "sourceended");
    return JS_UNDEFINED;
}
static JSValue js_mse_duration_get(JSContext *ctx,
                                   JSValueConst t)
{
    struct js_mse *m = js_mse_of(t);
    int ms = m ? dom_mse_duration_ms(m->id) : -1;
    if (ms == -2)
        return JS_NewFloat64(ctx, 1.0 / 0.0);
    if (ms < 0)
        return JS_NewFloat64(ctx, 0.0 / 0.0);
    return JS_NewFloat64(ctx, ms / 1000.0);
}
static JSValue js_mse_duration_set(JSContext *ctx,
                                   JSValueConst t,
                                   JSValueConst a)
{
    struct js_mse *m = js_mse_of(t);
    double v;
    if (!m || dom_mse_ready(m->id) == 0)
        return js_throw_named(ctx, "InvalidStateError",
                              "MediaSource is closed");
    if (JS_ToFloat64(ctx, &v, a) < 0)
        return JS_EXCEPTION;
    if (v != v)
        return JS_ThrowTypeError(ctx,
                                 "duration is NaN");
    if (v < 0)
        return js_throw_named(ctx, "TypeError",
                              "duration is negative");
    if (v < 1e15)
        dom_mse_set_duration(m->id,
                             (int)(v * 1000.0 + 0.5));
    return JS_DupValue(ctx, a);
}
static JSValue js_obj_add_listener(
    JSContext *ctx, JSValueConst t, int argc,
    JSValueConst *argv, struct js_mse_lis *lis,
    int *nlis)
{
    const char *type;
    (void)t;
    if (argc < 2 || !JS_IsFunction(ctx, argv[1]) ||
        *nlis >= 8)
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (type) {
        js_scopy(lis[*nlis].type, type, 24);
        lis[*nlis].fn = JS_DupValue(ctx, argv[1]);
        (*nlis)++;
        JS_FreeCString(ctx, type);
    }
    return JS_UNDEFINED;
}
static JSValue js_mse_add_listener(JSContext *ctx,
                                   JSValueConst t,
                                   int argc,
                                   JSValueConst *argv)
{
    struct js_mse *m = js_mse_of(t);
    if (!m)
        return JS_UNDEFINED;
    return js_obj_add_listener(ctx, t, argc, argv,
                               m->lis, &m->nlis);
}
static JSValue js_sb_add_listener(JSContext *ctx,
                                  JSValueConst t,
                                  int argc,
                                  JSValueConst *argv)
{
    struct js_sb *b = js_sb_of(t);
    if (!b)
        return JS_UNDEFINED;
    return js_obj_add_listener(ctx, t, argc, argv,
                               b->lis, &b->nlis);
}
static JSValue js_sb_append(JSContext *ctx,
                            JSValueConst t, int argc,
                            JSValueConst *argv)
{
    struct js_sb *b = js_sb_of(t);
    const unsigned char *src = 0;
    size_t len = 0;
    int rc;
    if (!b || argc < 1)
        return JS_ThrowTypeError(ctx,
                                 "data required");
    if (b->updating)
        return js_throw_named(ctx, "InvalidStateError",
                              "append already running");
    {
        size_t off = 0, tl = 0, bpe = 1, blen = 0;
        JSValue buf = JS_GetTypedArrayBuffer(
            ctx, argv[0], &off, &tl, &bpe);
        if (!JS_IsException(buf)) {
            unsigned char *bp =
                JS_GetArrayBuffer(ctx, &blen, buf);
            if (bp) {
                src = bp + off;
                len = tl;
            }
            JS_FreeValue(ctx, buf);
            if (!src)
                return JS_ThrowTypeError(
                    ctx, "bad BufferSource");
            b->updating = 1;
            js_queue_obj_event(ctx, t, "updatestart");
            rc = dom_mse_append(b->mse_id, src,
                                (int)len);
            if (rc == -1) {
                b->updating = 0;
                return js_throw_named(
                    ctx, "QuotaExceededError",
                    "2 MiB retained source cap");
            }
            if (rc == -3)
                js_queue_obj_event(ctx, t, "error");
            else
                js_queue_obj_event(ctx, t, "update");
            js_queue_obj_event(ctx, t, "updateend");
            return JS_UNDEFINED;
        }
        JS_FreeValue(ctx, JS_GetException(ctx));
    }
    {
        size_t bl = 0;
        unsigned char *bp =
            JS_GetArrayBuffer(ctx, &bl, argv[0]);
        if (!bp)
            return JS_ThrowTypeError(
                ctx, "BufferSource required");
        src = bp;
        len = bl;
    }
    b->updating = 1;
    js_queue_obj_event(ctx, t, "updatestart");
    rc = dom_mse_append(b->mse_id, src, (int)len);
    if (rc == -1) {
        b->updating = 0;
        return js_throw_named(ctx, "QuotaExceededError",
                              "2 MiB retained source cap");
    }
    if (rc == -3)
        js_queue_obj_event(ctx, t, "error");
    else
        js_queue_obj_event(ctx, t, "update");
    js_queue_obj_event(ctx, t, "updateend");
    return JS_UNDEFINED;
}
static JSValue js_sb_abort(JSContext *ctx,
                           JSValueConst t, int argc,
                           JSValueConst *argv)
{
    struct js_sb *b = js_sb_of(t);
    (void)argc;
    (void)argv;
    /* appends parse synchronously: nothing in flight
       to abort (stated); the append window resets */
    if (b) {
        b->append_start = 0;
        b->append_end = 1e30;
    }
    return JS_UNDEFINED;
}
static JSValue js_sb_remove(JSContext *ctx,
                            JSValueConst t, int argc,
                            JSValueConst *argv)
{
    struct js_sb *b = js_sb_of(t);
    double s = 0, e = 0;
    if (!b || argc < 2)
        return JS_ThrowTypeError(ctx,
                                 "start/end required");
    if (b->updating)
        return js_throw_named(ctx, "InvalidStateError",
                              "update already running");
    JS_ToFloat64(ctx, &s, argv[0]);
    JS_ToFloat64(ctx, &e, argv[1]);
    if (!(s >= 0) || !(e > s))
        return JS_ThrowTypeError(ctx, "bad range");
    b->updating = 1;
    js_queue_obj_event(ctx, t, "updatestart");
    dom_mse_remove(b->mse_id, (int)(s * 1000.0 + 0.5),
                   e > 1e12 ? 2000000000
                            : (int)(e * 1000.0 + 0.5));
    js_queue_obj_event(ctx, t, "update");
    js_queue_obj_event(ctx, t, "updateend");
    return JS_UNDEFINED;
}
static JSValue js_sb_buffered_get(JSContext *ctx,
                                  JSValueConst t)
{
    struct js_sb *b = js_sb_of(t);
    int starts[8], ends[8], n = 0;
    if (b)
        n = dom_mse_buffered(b->mse_id, starts, ends, 8);
    return js_tr_make(ctx, starts, ends, n);
}
static JSValue js_sb_tsoff_get(JSContext *ctx,
                               JSValueConst t)
{
    struct js_sb *b = js_sb_of(t);
    return JS_NewFloat64(
        ctx, b ? dom_mse_tsoff(b->mse_id) / 1000.0
               : 0.0);
}
static JSValue js_sb_tsoff_set(JSContext *ctx,
                               JSValueConst t,
                               JSValueConst a)
{
    struct js_sb *b = js_sb_of(t);
    double v;
    if (!b)
        return JS_DupValue(ctx, a);
    if (b->updating)
        return js_throw_named(ctx, "InvalidStateError",
                              "update already running");
    if (JS_ToFloat64(ctx, &v, a) < 0)
        return JS_EXCEPTION;
    if (v != v || v > 1e12 || v < -1e12)
        return JS_ThrowTypeError(ctx,
                                 "bad timestampOffset");
    dom_mse_set_tsoff(b->mse_id,
                      (int)(v * 1000.0 +
                            (v >= 0 ? 0.5 : -0.5)));
    return JS_DupValue(ctx, a);
}
static JSValue js_sb_updating_get(JSContext *ctx,
                                  JSValueConst t)
{
    struct js_sb *b = js_sb_of(t);
    return JS_NewBool(ctx, b && b->updating);
}
static JSValue js_sb_mode_get(JSContext *ctx,
                              JSValueConst t)
{
    (void)t;
    return JS_NewString(ctx, "segments");
}
static JSValue js_sb_mode_set(JSContext *ctx,
                              JSValueConst t,
                              JSValueConst a)
{
    const char *v = JS_ToCString(ctx, a);
    int ok = v && strcmp(v, "segments") == 0;
    (void)t;
    if (v)
        JS_FreeCString(ctx, v);
    if (!ok)
        return js_throw_named(
            ctx, "NotSupportedError",
            "only segments mode in the subset");
    return JS_DupValue(ctx, a);
}
static JSValue js_sb_win_start_get(JSContext *ctx,
                                   JSValueConst t)
{
    struct js_sb *b = js_sb_of(t);
    return JS_NewFloat64(ctx,
                         b ? b->append_start : 0.0);
}
static JSValue js_sb_win_start_set(JSContext *ctx,
                                   JSValueConst t,
                                   JSValueConst a)
{
    struct js_sb *b = js_sb_of(t);
    if (b)
        JS_ToFloat64(ctx, &b->append_start, a);
    return JS_DupValue(ctx, a);
}
static JSValue js_sb_win_end_get(JSContext *ctx,
                                 JSValueConst t)
{
    struct js_sb *b = js_sb_of(t);
    double v = b ? b->append_end : 1e30;
    return JS_NewFloat64(ctx, v >= 1e29 ? 1.0 / 0.0 : v);
}
static JSValue js_sb_win_end_set(JSContext *ctx,
                                 JSValueConst t,
                                 JSValueConst a)
{
    struct js_sb *b = js_sb_of(t);
    if (b)
        JS_ToFloat64(ctx, &b->append_end, a);
    return JS_DupValue(ctx, a);
}
static const JSCFunctionListEntry js_mse_proto_funcs[] = {
    JS_CGETSET_DEF("readyState", js_mse_ready_get,
                   js_noop_set),
    JS_CGETSET_DEF("sourceBuffers", js_mse_buffers_get,
                   js_noop_set),
    JS_CGETSET_DEF("activeSourceBuffers",
                   js_mse_buffers_get, js_noop_set),
    JS_CGETSET_DEF("duration", js_mse_duration_get,
                   js_mse_duration_set),
    JS_CFUNC_DEF("addSourceBuffer", 1,
                 js_mse_add_buffer),
    JS_CFUNC_DEF("removeSourceBuffer", 1,
                 js_mse_remove_buffer),
    JS_CFUNC_DEF("endOfStream", 0,
                 js_mse_end_of_stream),
    JS_CFUNC_DEF("addEventListener", 2,
                 js_mse_add_listener),
};
static const JSCFunctionListEntry js_sb_proto_funcs[] = {
    JS_CFUNC_DEF("appendBuffer", 1, js_sb_append),
    JS_CFUNC_DEF("abort", 0, js_sb_abort),
    JS_CFUNC_DEF("remove", 2, js_sb_remove),
    JS_CGETSET_DEF("buffered", js_sb_buffered_get,
                   js_noop_set),
    JS_CGETSET_DEF("timestampOffset", js_sb_tsoff_get,
                   js_sb_tsoff_set),
    JS_CGETSET_DEF("updating", js_sb_updating_get,
                   js_noop_set),
    JS_CGETSET_DEF("mode", js_sb_mode_get,
                   js_sb_mode_set),
    JS_CGETSET_DEF("appendWindowStart",
                   js_sb_win_start_get,
                   js_sb_win_start_set),
    JS_CGETSET_DEF("appendWindowEnd", js_sb_win_end_get,
                   js_sb_win_end_set),
    JS_CFUNC_DEF("addEventListener", 2,
                 js_sb_add_listener),
};
/* element fullscreen / PiP / srcObject / preload */
static JSValue js_el_request_fullscreen(
    JSContext *ctx, JSValueConst t, int argc,
    JSValueConst *argv)
{
    int node;
    (void)argc;
    (void)argv;
    if (!pp_allows("fullscreen"))
        return js_promise_done(
            ctx, 0, "NotAllowedError",
            "fullscreen blocked by Permissions Policy",
            JS_UNDEFINED);
    if (!js_el_is_video(ctx, t, &node) ||
        dom_fs_request(node) != 0)
        return js_promise_done(
            ctx, 0, "NotSupportedError",
            "fullscreen is video-only in the subset",
            JS_UNDEFINED);
    return js_promise_done(ctx, 1, 0, 0, JS_UNDEFINED);
}
static JSValue js_el_request_pip(JSContext *ctx,
                                 JSValueConst t,
                                 int argc,
                                 JSValueConst *argv)
{
    int node;
    JSValue win;
    (void)argc;
    (void)argv;
    if (!pp_allows("picture-in-picture"))
        return js_promise_done(
            ctx, 0, "NotAllowedError",
            "picture-in-picture blocked by "
            "Permissions Policy", JS_UNDEFINED);
    if (!js_el_is_video(ctx, t, &node) ||
        dom_pip_request(node) != 0)
        return js_promise_done(
            ctx, 0, "NotSupportedError",
            "PiP is video-only / disabled",
            JS_UNDEFINED);
    win = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, win, "width",
                      JS_NewInt32(ctx, 480));
    JS_SetPropertyStr(ctx, win, "height",
                      JS_NewInt32(ctx, 270));
    return js_promise_done(ctx, 1, 0, 0, win);
}
static JSValue js_el_disable_pip_get(JSContext *ctx,
                                     JSValueConst t)
{
    int node;
    if (!js_el_is_video(ctx, t, &node))
        return JS_UNDEFINED;
    return JS_NewBool(ctx, dom_media_pip_disabled(node));
}
static JSValue js_el_disable_pip_set(JSContext *ctx,
                                     JSValueConst t,
                                     JSValueConst a)
{
    int node, on = JS_ToBool(ctx, a);
    if (js_el_is_video(ctx, t, &node)) {
        dom_media_set_disable_pip(node, on);
        dom_set_attr(node, "disablepictureinpicture",
                     on ? "" : 0);
    }
    return JS_DupValue(ctx, a);
}
static JSValue js_el_preload_get(JSContext *ctx,
                                 JSValueConst t)
{
    int node, v;
    if (!js_el_is_audio(ctx, t, &node))
        return JS_UNDEFINED;
    v = dom_media_preload(node);
    return JS_NewString(ctx, v == 2   ? "none"
                             : v == 1 ? "metadata"
                                      : "auto");
}
static JSValue js_el_preload_set(JSContext *ctx,
                                 JSValueConst t,
                                 JSValueConst a)
{
    int node;
    const char *v;
    if (!js_el_is_audio(ctx, t, &node))
        return JS_DupValue(ctx, a);
    v = JS_ToCString(ctx, a);
    if (v) {
        dom_set_attr(node, "preload", v);
        dom_media_set_preload(
            node, strcmp(v, "none") == 0       ? 2
                  : strcmp(v, "metadata") == 0 ? 1
                                               : 0);
        JS_FreeCString(ctx, v);
    }
    return JS_DupValue(ctx, a);
}
static JSValue js_el_srcobject_get(JSContext *ctx,
                                   JSValueConst t)
{
    int node, i;
    if (!js_el_is_audio(ctx, t, &node))
        return JS_UNDEFINED;
    for (i = 0; i < 8; i++)
        if (g_srcobj_filled[i] &&
            g_srcobj[i].node == node)
            return JS_DupValue(ctx, g_srcobj[i].obj);
    return JS_NULL;
}
static JSValue js_el_srcobject_set(JSContext *ctx,
                                   JSValueConst t,
                                   JSValueConst a)
{
    int node;
    struct js_mse *m;
    if (!js_el_is_audio(ctx, t, &node))
        return JS_DupValue(ctx, a);
    if (JS_IsNull(a) || JS_IsUndefined(a)) {
        js_mse_clear_srcobj(ctx, node);
        dom_media_detach_mse(node);
        dom_media_stream_detach(node);
        dom_set_attr(node, "src", 0);
        return JS_DupValue(ctx, a);
    }
    {
        int sidx = record_stream_index(a);
        if (sidx >= 0) {
            /* RTC-S3: live MediaStream (local preview
               or remote ontrack stream) */
            js_srcobj_set(ctx, node, -1, a);
            {
                int i;
                for (i = 0; i < 8; i++)
                    if (g_srcobj_filled[i] &&
                        g_srcobj[i].node == node)
                        g_srcobj[i].stream_idx = sidx;
            }
            return JS_DupValue(ctx, a);
        }
    }
    m = js_mse_of(a);
    if (!m)
        return JS_ThrowTypeError(
            ctx, "srcObject: MediaSource/MediaStream only");
    if (dom_mse_attach(node, m->id) != 0)
        return js_throw_named(ctx, "InvalidStateError",
                              "attach failed");
    js_srcobj_set(ctx, node, m->id, a);
    js_mse_maybe_sourceopen(ctx, a);
    return JS_DupValue(ctx, a);
}
/* document fullscreen / PiP */
static JSValue js_doc_fs_element_get(JSContext *ctx,
                                     JSValueConst t)
{
    int node = dom_fs_node();
    (void)t;
    return node >= 0 ? js_el_wrap(node) : JS_NULL;
}
static JSValue js_doc_fs_enabled_get(JSContext *ctx,
                                     JSValueConst t)
{
    (void)t;
    return JS_NewBool(ctx, 1);
}
static JSValue js_doc_pip_element_get(JSContext *ctx,
                                      JSValueConst t)
{
    int node = dom_pip_node();
    (void)t;
    return node >= 0 ? js_el_wrap(node) : JS_NULL;
}
static JSValue js_doc_exit_fullscreen(JSContext *ctx,
                                      JSValueConst t,
                                      int argc,
                                      JSValueConst *argv)
{
    (void)t;
    (void)argc;
    (void)argv;
    dom_fs_exit();
    return js_promise_done(ctx, 1, 0, 0, JS_UNDEFINED);
}
static JSValue js_doc_exit_pip(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    (void)t;
    (void)argc;
    (void)argv;
    dom_pip_exit();
    return js_promise_done(ctx, 1, 0, 0, JS_UNDEFINED);
}
static JSValue js_doc_add_listener(JSContext *ctx,
                                   JSValueConst t,
                                   int argc,
                                   JSValueConst *argv)
{
    /* document has no node of its own: listeners map
       onto <html>, which fullscreenchange bubbling
       reaches (stated subset) */
    JSValue el;
    (void)t;
    if (argc < 2)
        return JS_UNDEFINED;
    el = js_qs_common(ctx, "html", 0);
    if (!JS_IsException(el) && !JS_IsNull(el))
        js_el_addlistener(ctx, el, argc, argv);
    JS_FreeValue(ctx, el);
    return JS_UNDEFINED;
}
/* URL subset: constructor stores href parts;
   createObjectURL is the load-bearing piece */
static int g_blob_url_seq;
static JSValue js_url_ctor(JSContext *ctx,
                           JSValueConst t, int argc,
                           JSValueConst *argv)
{
    JSValue o;
    const char *href = "";
    char buf[512];
    (void)t;
    buf[0] = 0;
    if (argc > 0) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) {
            js_scopy(buf, s, (int)sizeof buf);
            JS_FreeCString(ctx, s);
        }
    }
    href = buf;
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "href",
                      JS_NewString(ctx, href));
    {
        const char *colon = strchr(href, ':');
        char proto[32];
        int n = colon ? (int)(colon - href) + 1 : 0;
        if (n >= (int)sizeof proto)
            n = (int)sizeof proto - 1;
        memcpy(proto, href, (size_t)n);
        proto[n] = 0;
        JS_SetPropertyStr(ctx, o, "protocol",
                          JS_NewString(ctx, proto));
    }
    JS_SetPropertyStr(ctx, o, "host",
                      JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, o, "pathname",
                      JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, o, "search",
                      JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, o, "hash",
                      JS_NewString(ctx, ""));
    return o;
}
static JSValue js_url_create_object_url(
    JSContext *ctx, JSValueConst t, int argc,
    JSValueConst *argv)
{
    struct js_mse *m;
    char buf[64];
    (void)t;
    if (argc < 1)
        return JS_ThrowTypeError(ctx,
                                 "object required");
    m = js_mse_of(argv[0]);
    if (m) {
        char org[320];
        char big[512];
        iframe_current_origin(org, (int)sizeof org);
        snprintf(big, sizeof big,
                 "blob:%s/alexphone-ms-%d", org, m->id);
        return JS_NewString(ctx, big);
    }
    {
        struct js_blob *b = js_blob_of(argv[0]);
        if (b) {
            /* WORKER-S1: retain the bytes so a Worker can
               load from the blob: URL */
            int id = wk_blob_url_register(
                b->data, (int)b->len, b->type);
            if (id < 0)
                return JS_ThrowRangeError(
                    ctx, "too many blob URLs");
            {
                char org[320];
                char big[512];
                iframe_current_origin(org,
                                      (int)sizeof org);
                snprintf(big, sizeof big,
                         "blob:%s/alexphone-blob-%d",
                         org, id);
                return JS_NewString(ctx, big);
            }
        }
    }
    return JS_ThrowTypeError(
        ctx, "createObjectURL: MediaSource/Blob only");
}
static JSValue js_url_revoke_object_url(
    JSContext *ctx, JSValueConst t, int argc,
    JSValueConst *argv)
{
    (void)t;
    /* revoking does not detach an attached source
       (the spec rule); WORKER-S1 blob bytes are dropped */
    if (argc > 0) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) {
            const char *pre =
                strstr(s, "alexphone-blob-");
            if (pre && strncmp(s, "blob:", 5) == 0) {
                int i = (int)(pre - s) + 15, id = 0;
                while (s[i] >= '0' && s[i] <= '9')
                    id = id * 10 + (s[i++] - '0');
                if (id > 0)
                    wk_blob_url_revoke(id);
            }
            JS_FreeCString(ctx, s);
        }
    }
    return JS_UNDEFINED;
}


/* FILEAPI-S1: draggable / files / dispatchEvent */
static JSValue js_el_draggable_get(JSContext *ctx,
                                   JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val);
    char buf[32];
    if (node < 0 ||
        dom_get_attr(node, "draggable", buf,
                     (int)sizeof buf) < 0)
        return JS_FALSE;
    return JS_NewBool(ctx, strcmp(buf, "true") == 0);
}
static JSValue js_el_draggable_set(JSContext *ctx,
                                   JSValueConst this_val,
                                   JSValueConst arg)
{
    int node = js_el_node(ctx, this_val);
    if (node >= 0)
        dom_set_attr(node, "draggable",
                     JS_ToBool(ctx, arg) == 1 ? "true"
                                              : "false");
    return JS_UNDEFINED;
}
static JSValue js_el_files_get(JSContext *ctx,
                               JSValueConst this_val)
{
    int node = js_el_node(ctx, this_val), fi, i, n = 0;
    JSValue files[4];
    if (node < 0)
        return JS_NULL;
    fi = dom_node_field(node);
    if (fi < 0 || dom_field_type(fi) != 8)
        return JS_NULL; /* only file inputs (stated) */
    for (i = 0; i < 4; i++) {
        char path[256];
        if (dom_field_files(fi, i, path,
                            (int)sizeof path) < 0)
            break;
        files[n++] = fa_file_for_path(ctx, path);
    }
    return fa_make_filelist(ctx, files, n);
}
/* SHADOW-S1: shared dispatchEvent core (element and
   shadowRoot faces); node may be a shadow root */
JSValue js_dispatch_to(JSContext *ctx, int node,
                       JSValue ev)
{
    JSValue tv;
    const char *type;
    int prevented = 0;
    if (node < 0 || !JS_IsObject(ev))
        return JS_ThrowTypeError(
            ctx, "dispatchEvent: event object required");
    tv = JS_GetPropertyStr(ctx, ev, "type");
    type = JS_IsString(tv) ? JS_ToCString(ctx, tv) : 0;
    JS_FreeValue(ctx, tv);
    if (!type)
        return JS_ThrowTypeError(
            ctx, "dispatchEvent: event.type required");
    fa_event_decorate(ctx, ev);
    js_dispatch_event_obj(ctx, node, type, ev);
    {
        JSValue dp =
            JS_GetPropertyStr(ctx, ev, "defaultPrevented");
        prevented = JS_ToBool(ctx, dp) == 1;
        JS_FreeValue(ctx, dp);
    }
    JS_FreeCString(ctx, type);
    return JS_NewBool(ctx, !prevented);
}
/* CSP-S1: dispatch a caller-built event at the
   document (the <html> node, where document listeners
   register - js_doc_add_listener's mapping) */
void js_dispatch_document(JSContext *ctx, JSValue ev)
{
    JSValue el = js_qs_common(ctx, "html", 0);
    int node = -1;
    if (!JS_IsException(el) && !JS_IsNull(el))
        node = js_el_node(ctx, el);
    JS_FreeValue(ctx, el);
    if (node > 0)
        js_dispatch_to(ctx, node, ev);
}
static JSValue js_el_dispatch(JSContext *ctx,
                              JSValueConst this_val,
                              int argc,
                              JSValueConst *argv)
{
    int node = js_el_node(ctx, this_val);
    if (node < 0 || argc < 1)
        return JS_ThrowTypeError(
            ctx, "dispatchEvent: event object required");
    return js_dispatch_to(ctx, node, argv[0]);
}

/* IFRAME-S1: iframe element surface (tag-gated, the
   house rule: non-iframe elements read undefined) */
static int js_el_is_iframe(JSContext *ctx, JSValueConst t,
                           int *node_out)
{
    int node = js_el_node(ctx, t);
    char tag[24];
    if (node < 0)
        return 0;
    dom_tag_name(node, tag, (int)sizeof tag);
    if (strcmp(tag, "iframe") != 0)
        return 0;
    *node_out = node;
    return 1;
}
static JSValue js_el_content_window_get(JSContext *ctx,
                                        JSValueConst t)
{
    int node;
    if (!js_el_is_iframe(ctx, t, &node))
        return JS_UNDEFINED;
    return iframe_content_window(ctx, node);
}
static JSValue js_el_content_document_get(JSContext *ctx,
                                          JSValueConst t)
{
    int node;
    if (!js_el_is_iframe(ctx, t, &node))
        return JS_UNDEFINED;
    return iframe_content_document(ctx, node);
}
static JSValue js_el_sandbox_get(JSContext *ctx,
                                 JSValueConst t)
{
    int node;
    if (!js_el_is_iframe(ctx, t, &node))
        return JS_UNDEFINED;
    return iframe_sandbox_list(ctx, node);
}
static JSValue js_el_sandbox_set(JSContext *ctx,
                                 JSValueConst t,
                                 JSValueConst a)
{
    int node;
    const char *v;
    if (!js_el_is_iframe(ctx, t, &node))
        return JS_DupValue(ctx, a);
    v = JS_ToCString(ctx, a);
    if (v) {
        dom_set_attr(node, "sandbox", v);
        JS_FreeCString(ctx, v);
    }
    return JS_DupValue(ctx, a);
}
static JSValue js_el_iframe_attr_get(JSContext *ctx,
                                     JSValueConst t,
                                     const char *name)
{
    int node;
    if (!js_el_is_iframe(ctx, t, &node))
        return JS_UNDEFINED;
    return js_attr_get(ctx, t, name);
}
static JSValue js_el_iframe_attr_set(JSContext *ctx,
                                     JSValueConst t,
                                     JSValueConst a,
                                     const char *name)
{
    int node;
    if (!js_el_is_iframe(ctx, t, &node))
        return JS_DupValue(ctx, a);
    if (strcmp(name, "srcdoc") == 0) {
        /* TT-S1: TrustedHTML sink */
        JSValue unwrapped = tt_unwrap_html(
            ctx, a, "HTMLIFrameElement srcdoc");
        if (JS_IsException(unwrapped))
            return unwrapped;
        js_attr_set(ctx, t, unwrapped, name);
        JS_FreeValue(ctx, unwrapped);
        iframe_src_changed(node);
        return JS_DupValue(ctx, a);
    }
    js_attr_set(ctx, t, a, name);
    return JS_DupValue(ctx, a);
}
#define IFRAME_ATTR(name, attr)                              \
    static JSValue js_el_##name##_get(JSContext *ctx,        \
                                      JSValueConst t)        \
    {                                                        \
        return js_el_iframe_attr_get(ctx, t, attr);          \
    }                                                        \
    static JSValue js_el_##name##_set(JSContext *ctx,        \
                                      JSValueConst t,        \
                                      JSValueConst a)        \
    {                                                        \
        return js_el_iframe_attr_set(ctx, t, a, attr);       \
    }
IFRAME_ATTR(srcdoc, "srcdoc")
IFRAME_ATTR(ifname, "name")
IFRAME_ATTR(allow, "allow")
IFRAME_ATTR(loading, "loading")
/* FETCHMETA-S1: referrerPolicy reflection on the
   elements that carry it (a/area/img/iframe/link);
   an invalid attribute value reads back "" (the
   enumerated-attribute rule), a valid one reads back
   normalized lowercase */
static JSValue js_el_referrer_policy_get(JSContext *ctx,
                                         JSValueConst t)
{
    int node = js_el_node(ctx, t);
    char tag[24], buf[128];
    int pol;
    if (node < 0)
        return JS_UNDEFINED;
    dom_tag_name(node, tag, (int)sizeof tag);
    if (strcmp(tag, "a") && strcmp(tag, "area") &&
        strcmp(tag, "img") && strcmp(tag, "iframe") &&
        strcmp(tag, "link"))
        return JS_UNDEFINED;
    if (dom_get_attr(node, "referrerpolicy", buf,
                     (int)sizeof buf) < 0)
        return JS_NewString(ctx, "");
    pol = fm_policy_parse(buf);
    return JS_NewString(
        ctx, pol < 0 ? "" : fm_policy_name(pol));
}
/* FETCHMETA-S1: rel reflection (a/area/link) so
   script-set rel=noreferrer reaches the tap-time
   override read */
static JSValue js_el_rel_get(JSContext *ctx,
                             JSValueConst t)
{
    int node = js_el_node(ctx, t);
    char tag[24];
    if (node < 0)
        return JS_UNDEFINED;
    dom_tag_name(node, tag, (int)sizeof tag);
    if (strcmp(tag, "a") && strcmp(tag, "area") &&
        strcmp(tag, "link"))
        return JS_UNDEFINED;
    return js_attr_get(ctx, t, "rel");
}
static JSValue js_el_rel_set(JSContext *ctx,
                             JSValueConst t,
                             JSValueConst a)
{
    int node = js_el_node(ctx, t);
    char tag[24];
    if (node < 0)
        return JS_DupValue(ctx, a);
    dom_tag_name(node, tag, (int)sizeof tag);
    if (strcmp(tag, "a") && strcmp(tag, "area") &&
        strcmp(tag, "link"))
        return JS_DupValue(ctx, a);
    js_attr_set(ctx, t, a, "rel");
    return JS_DupValue(ctx, a);
}
static JSValue js_el_referrer_policy_set(JSContext *ctx,
                                         JSValueConst t,
                                         JSValueConst a)
{
    int node = js_el_node(ctx, t);
    char tag[24];
    if (node < 0)
        return JS_DupValue(ctx, a);
    dom_tag_name(node, tag, (int)sizeof tag);
    if (strcmp(tag, "a") && strcmp(tag, "area") &&
        strcmp(tag, "img") && strcmp(tag, "iframe") &&
        strcmp(tag, "link"))
        return JS_DupValue(ctx, a);
    js_attr_set(ctx, t, a, "referrerpolicy");
    return JS_DupValue(ctx, a);
}
IFRAME_ATTR(scrolling, "scrolling")
/* PERMPOL-S1: iframe element policy face */
static JSValue js_el_permissions_policy_get(
    JSContext *ctx, JSValueConst t)
{
    int node, idx;
    if (!js_el_is_iframe(ctx, t, &node))
        return JS_UNDEFINED;
    idx = iframe_ensure_loaded(node);
    if (idx < 0)
        return JS_UNDEFINED;
    return pp_make_obj(ctx, idx + 1);
}
static JSValue js_el_get_svg_document(JSContext *ctx,
                                      JSValueConst t,
                                      int argc,
                                      JSValueConst *argv)
{
    int node;
    (void)argc; (void)argv;
    if (!js_el_is_iframe(ctx, t, &node))
        return JS_UNDEFINED;
    return JS_NULL; /* no SVG document in a frame */
}

/* SRI-S1: integrity (script/link) and crossOrigin
   (script/link/img/video/audio) reflection.
   crossOrigin absent reads null; "" and invalid
   values read "anonymous"; use-credentials reads
   itself; setting null removes the attribute. */
static int js_el_tag_is(JSContext *ctx, JSValueConst t,
                        const char *a, const char *b,
                        const char *c, const char *d,
                        const char *e, int *node_out)
{
    int node = js_el_node(ctx, t);
    char tag[24];
    if (node < 0)
        return 0;
    dom_tag_name(node, tag, (int)sizeof tag);
    if (node_out)
        *node_out = node;
    return (a && strcmp(tag, a) == 0) ||
           (b && strcmp(tag, b) == 0) ||
           (c && strcmp(tag, c) == 0) ||
           (d && strcmp(tag, d) == 0) ||
           (e && strcmp(tag, e) == 0);
}
static JSValue js_el_integrity_get(JSContext *ctx,
                                   JSValueConst t)
{
    if (!js_el_tag_is(ctx, t, "script", "link", 0, 0,
                      0, 0))
        return JS_UNDEFINED;
    return js_attr_get(ctx, t, "integrity");
}
static JSValue js_el_integrity_set(JSContext *ctx,
                                   JSValueConst t,
                                   JSValueConst a)
{
    if (!js_el_tag_is(ctx, t, "script", "link", 0, 0,
                      0, 0))
        return JS_DupValue(ctx, a);
    js_attr_set(ctx, t, a, "integrity");
    return JS_DupValue(ctx, a);
}
static JSValue js_el_crossorigin_get(JSContext *ctx,
                                     JSValueConst t)
{
    int node;
    char buf[128];
    if (!js_el_tag_is(ctx, t, "script", "link", "img",
                      "video", "audio", &node))
        return JS_UNDEFINED;
    if (dom_get_attr(node, "crossorigin", buf,
                     (int)sizeof buf) < 0)
        return JS_NULL;
    if (strcmp(buf, "use-credentials") == 0)
        return JS_NewString(ctx, "use-credentials");
    return JS_NewString(ctx, "anonymous");
}
static JSValue js_el_crossorigin_set(JSContext *ctx,
                                     JSValueConst t,
                                     JSValueConst a)
{
    int node;
    if (!js_el_tag_is(ctx, t, "script", "link", "img",
                      "video", "audio", &node))
        return JS_DupValue(ctx, a);
    if (JS_IsNull(a) || JS_IsUndefined(a)) {
        dom_del_attr(node, "crossorigin");
        return JS_DupValue(ctx, a);
    }
    js_attr_set(ctx, t, a, "crossorigin");
    return JS_DupValue(ctx, a);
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
    /* TT-S1 */
    JS_CGETSET_DEF("outerHTML", js_el_outer_html_get,
                   js_el_outer_html_set),
    JS_CGETSET_DEF("value", js_el_value_get, js_el_value_set),
    /* CLIP-S1 focus/selection subset */
    JS_CFUNC_DEF("focus", 0, js_el_focus),
    JS_CFUNC_DEF("blur", 0, js_el_blur),
    JS_CFUNC_DEF("select", 0, js_el_select),
    JS_CFUNC_DEF("setSelectionRange", 2,
                 js_el_set_sel_range),
    JS_CGETSET_DEF("selectionStart", js_el_sel_start_get,
                   js_el_sel_start_set),
    JS_CGETSET_DEF("selectionEnd", js_el_sel_end_get,
                   js_el_sel_end_set),
    /* SEL-S1 */
    JS_CGETSET_DEF("selectionDirection",
                   js_el_sel_dir_get, js_noop_set),
    JS_CFUNC_DEF("setRangeText", 1, js_el_set_range_text),
    JS_CGETSET_DEF("contentEditable", js_el_ce_get,
                   js_el_ce_set),
    JS_CGETSET_DEF("isContentEditable", js_el_is_ce_get,
                   js_noop_set),
    /* IFRAME-S1 */
    JS_CGETSET_DEF("contentWindow",
                   js_el_content_window_get, js_noop_set),
    JS_CGETSET_DEF("contentDocument",
                   js_el_content_document_get,
                   js_noop_set),
    JS_CGETSET_DEF("sandbox", js_el_sandbox_get,
                   js_el_sandbox_set),
    JS_CGETSET_DEF("srcdoc", js_el_srcdoc_get,
                   js_el_srcdoc_set),
    JS_CGETSET_DEF("name", js_el_ifname_get,
                   js_el_ifname_set),
    JS_CGETSET_DEF("allow", js_el_allow_get,
                   js_el_allow_set),
    JS_CGETSET_DEF("loading", js_el_loading_get,
                   js_el_loading_set),
    JS_CGETSET_DEF("referrerPolicy",
                   js_el_referrer_policy_get,
                   js_el_referrer_policy_set),
    /* SRI-S1 */
    JS_CGETSET_DEF("integrity", js_el_integrity_get,
                   js_el_integrity_set),
    JS_CGETSET_DEF("crossOrigin",
                   js_el_crossorigin_get,
                   js_el_crossorigin_set),
    JS_CGETSET_DEF("rel", js_el_rel_get, js_el_rel_set),
    JS_CGETSET_DEF("scrolling", js_el_scrolling_get,
                   js_el_scrolling_set),
    JS_CGETSET_DEF("permissionsPolicy",
                   js_el_permissions_policy_get,
                   js_noop_set), /* PERMPOL-S1 */
    JS_CFUNC_DEF("getSVGDocument", 0,
                 js_el_get_svg_document),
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
    /* SHADOW-S1 */
    JS_CGETSET_DEF("parentNode", js_el_parentnode_get,
                   js_noop_set),
    JS_CGETSET_DEF("nodeType", js_el_nodetype_get,
                   js_noop_set),
    JS_CGETSET_DEF("isConnected",
                   js_el_isconnected_get, js_noop_set),
    JS_CFUNC_DEF("getRootNode", 0, js_el_getrootnode),
    JS_CFUNC_DEF("attachShadow", 1,
                 js_el_attach_shadow),
    JS_CGETSET_DEF("shadowRoot", js_el_shadowroot_get,
                   js_noop_set),
    JS_CGETSET_DEF("assignedSlot",
                   js_el_assigned_slot_get,
                   js_noop_set),
    JS_CFUNC_DEF("assignedNodes", 0,
                 js_el_assigned_nodes),
    JS_CFUNC_DEF("assignedElements", 0,
                 js_el_assigned_elements),
    JS_CFUNC_DEF("removeEventListener", 2,
                 js_el_removelistener),
    /* OBSERVER-S1 geometry/scroll faces */
    JS_CFUNC_DEF("getBoundingClientRect", 0, js_el_gbcr),
    JS_CFUNC_DEF("scrollIntoView", 0,
                 js_el_scroll_into_view),
    JS_CGETSET_MAGIC_DEF("offsetWidth", js_el_geom_get,
                         js_noop_set, 0),
    JS_CGETSET_MAGIC_DEF("offsetHeight", js_el_geom_get,
                         js_noop_set, 1),
    JS_CGETSET_MAGIC_DEF("offsetLeft", js_el_geom_get,
                         js_noop_set, 2),
    JS_CGETSET_MAGIC_DEF("offsetTop", js_el_geom_get,
                         js_noop_set, 3),
    JS_CGETSET_MAGIC_DEF("clientWidth", js_el_geom_get,
                         js_noop_set, 4),
    JS_CGETSET_MAGIC_DEF("clientHeight", js_el_geom_get,
                         js_noop_set, 5),
    JS_CGETSET_MAGIC_DEF("firstChild", js_el_trav_get,
                         js_noop_set, 0),
    JS_CGETSET_MAGIC_DEF("lastChild", js_el_trav_get,
                         js_noop_set, 1),
    JS_CGETSET_MAGIC_DEF("nextSibling", js_el_trav_get,
                         js_noop_set, 2),
    JS_CGETSET_MAGIC_DEF("previousSibling",
                         js_el_trav_get, js_noop_set, 3),
    JS_CGETSET_DEF("nodeName", js_el_nodename_get,
                   js_noop_set),
    JS_CGETSET_DEF("nodeValue", js_el_nodevalue_get,
                   js_el_nodevalue_set),
    JS_CGETSET_DEF("data", js_el_nodevalue_get,
                   js_el_nodevalue_set),
    /* ANIMAPI-S1 */
    JS_CFUNC_DEF("animate", 2, js_el_animate),
    /* HOUDINI-S1 */
    JS_CFUNC_DEF("computedStyleMap", 0,
                 js_el_computed_map),
    JS_CGETSET_DEF("attributeStyleMap",
                   js_el_attribute_map_get, js_noop_set),
    JS_CFUNC_DEF("getAnimations", 1,
                 js_el_get_animations),
    JS_CFUNC_DEF("getAttribute", 1, js_el_getattr),
    JS_CFUNC_DEF("hasAttribute", 1, js_el_hasattr),
    JS_CFUNC_DEF("setAttribute", 2, js_el_setattr),
    JS_CFUNC_DEF("removeAttribute", 1, js_el_delattr),
    JS_CFUNC_DEF("addEventListener", 2, js_el_addlistener),
    /* INPUT-S1 pointer capture */
    JS_CFUNC_DEF("setPointerCapture", 1,
                 input_el_set_capture),
    JS_CFUNC_DEF("releasePointerCapture", 1,
                 input_el_release_capture),
    JS_CFUNC_DEF("hasPointerCapture", 1,
                 input_el_has_capture),
    /* FILEAPI-S1 */
    JS_CFUNC_DEF("dispatchEvent", 1, js_el_dispatch),
    JS_CGETSET_DEF("draggable", js_el_draggable_get,
                   js_el_draggable_set),
    JS_CGETSET_DEF("files", js_el_files_get, js_noop_set),
    JS_CFUNC_DEF("appendChild", 1, js_el_append),
    JS_CFUNC_DEF("append", 1, js_el_append2),
    JS_CFUNC_DEF("prepend", 1, js_el_prepend),
    JS_CFUNC_DEF("removeChild", 1, js_el_remove),
    JS_CFUNC_DEF("insertAdjacentHTML", 2, js_el_insert_adj),
    JS_CFUNC_DEF("querySelector", 1, js_el_qs),
    JS_CFUNC_DEF("matches", 1, js_el_matches),
    JS_CFUNC_DEF("querySelectorAll", 1, js_el_qsa),
    /* CANVAS-S1 (canvas elements; other tags report
       undefined / null, stated) */
    JS_CGETSET_DEF("width", js_el_canvas_w_get,
                   js_el_canvas_w_set),
    JS_CGETSET_DEF("height", js_el_canvas_h_get,
                   js_el_canvas_h_set),
    JS_CFUNC_DEF("getContext", 1, js_el_get_context),
    /* CANVAS-S2 (canvas elements only) */
    JS_CFUNC_DEF("toDataURL", 0, js_el_to_data_url),
    JS_CFUNC_DEF("toBlob", 1, js_el_to_blob),
    /* RECORD-S1 (canvas elements only) */
    JS_CFUNC_DEF("captureStream", 0,
                 js_el_capture_stream),
    /* POP-S1: popover on every element; dialog face
       tag-gated (undefined elsewhere, stated) */
    JS_CFUNC_DEF("showPopover", 0, js_el_show_popover),
    JS_CFUNC_DEF("hidePopover", 0, js_el_hide_popover),
    JS_CFUNC_DEF("togglePopover", 0,
                 js_el_toggle_popover),
    JS_CGETSET_DEF("popover", js_el_popover_get,
                   js_el_popover_set),
    JS_CFUNC_DEF("show", 0, js_el_dialog_show),
    JS_CFUNC_DEF("showModal", 0, js_el_dialog_show_modal),
    JS_CFUNC_DEF("close", 0, js_el_dialog_close),
    JS_CGETSET_DEF("open", js_el_dialog_open_get,
                   js_el_dialog_open_set),
    JS_CGETSET_DEF("returnValue", js_el_dialog_ret_get,
                   js_el_dialog_ret_set),
    /* MEDIA-S1 (audio elements; other tags report
       undefined, stated) */
    JS_CFUNC_DEF("play", 0, js_el_media_play),
    JS_CFUNC_DEF("pause", 0, js_el_media_pause),
    JS_CFUNC_DEF("load", 0, js_el_media_load),
    JS_CGETSET_DEF("paused", js_el_media_paused_get,
                   js_noop_set),
    JS_CGETSET_DEF("ended", js_el_media_ended_get,
                   js_noop_set),
    JS_CGETSET_DEF("readyState", js_el_media_ready_get,
                   js_noop_set),
    JS_CGETSET_DEF("duration", js_el_media_dur_get,
                   js_noop_set),
    JS_CGETSET_DEF("currentTime", js_el_media_ct_get,
                   js_el_media_ct_set),
    JS_CGETSET_DEF("volume", js_el_media_vol_get,
                   js_el_media_vol_set),
    JS_CGETSET_DEF("muted", js_el_media_muted_get,
                   js_el_media_muted_set),
    JS_CGETSET_DEF("loop", js_el_media_loop_get,
                   js_el_media_loop_set),
    JS_CGETSET_DEF("controls",
                   js_el_media_controls_get,
                   js_el_media_controls_set),
    JS_CGETSET_DEF("src", js_el_media_src_get,
                   js_el_media_src_set),
    /* MEDIA-S2 */
    JS_CFUNC_DEF("canPlayType", 1, js_el_media_canplay),
    JS_CGETSET_DEF("playbackRate",
                   js_el_media_rate_get0,
                   js_el_media_rate_set0),
    JS_CGETSET_DEF("defaultPlaybackRate",
                   js_el_media_drate_get,
                   js_el_media_drate_set),
    JS_CGETSET_DEF("buffered",
                   js_el_media_buffered_get,
                   js_noop_set),
    JS_CGETSET_DEF("seekable",
                   js_el_media_seekable_get,
                   js_noop_set),
    /* VIDEO-S1 (video elements only) */
    JS_CGETSET_DEF("videoWidth", js_el_video_w_get,
                   js_noop_set),
    JS_CGETSET_DEF("videoHeight", js_el_video_h_get,
                   js_noop_set),
    JS_CGETSET_DEF("poster", js_el_video_poster_get,
                   js_el_video_poster_set),
    /* MEDIA-S3 (video-only fs/PiP; media preload /
       srcObject) */
    JS_CFUNC_DEF("requestFullscreen", 0,
                 js_el_request_fullscreen),
    JS_CFUNC_DEF("requestPictureInPicture", 0,
                 js_el_request_pip),
    JS_CGETSET_DEF("disablePictureInPicture",
                   js_el_disable_pip_get,
                   js_el_disable_pip_set),
    JS_CGETSET_DEF("preload", js_el_preload_get,
                   js_el_preload_set),
    JS_CGETSET_DEF("srcObject", js_el_srcobject_get,
                   js_el_srcobject_set),
    /* A11Y-S1: ARIA reflection + computedRole/Name +
       tabIndex + hidden (magic = a11y.c table row) */
    JS_CGETSET_MAGIC_DEF("role", a11y_el_get,
                         a11y_el_set, 0),
    JS_CGETSET_MAGIC_DEF("ariaLabel", a11y_el_get,
                         a11y_el_set, 1),
    JS_CGETSET_MAGIC_DEF("ariaLabelledBy", a11y_el_get,
                         a11y_el_set, 2),
    JS_CGETSET_MAGIC_DEF("ariaDescribedBy", a11y_el_get,
                         a11y_el_set, 3),
    JS_CGETSET_MAGIC_DEF("ariaDescription", a11y_el_get,
                         a11y_el_set, 4),
    JS_CGETSET_MAGIC_DEF("ariaHidden", a11y_el_get,
                         a11y_el_set, 5),
    JS_CGETSET_MAGIC_DEF("ariaChecked", a11y_el_get,
                         a11y_el_set, 6),
    JS_CGETSET_MAGIC_DEF("ariaDisabled", a11y_el_get,
                         a11y_el_set, 7),
    JS_CGETSET_MAGIC_DEF("ariaExpanded", a11y_el_get,
                         a11y_el_set, 8),
    JS_CGETSET_MAGIC_DEF("ariaSelected", a11y_el_get,
                         a11y_el_set, 9),
    JS_CGETSET_MAGIC_DEF("ariaPressed", a11y_el_get,
                         a11y_el_set, 10),
    JS_CGETSET_MAGIC_DEF("ariaCurrent", a11y_el_get,
                         a11y_el_set, 11),
    JS_CGETSET_MAGIC_DEF("ariaLevel", a11y_el_get,
                         a11y_el_set, 12),
    JS_CGETSET_MAGIC_DEF("ariaValueNow", a11y_el_get,
                         a11y_el_set, 13),
    JS_CGETSET_MAGIC_DEF("ariaValueMin", a11y_el_get,
                         a11y_el_set, 14),
    JS_CGETSET_MAGIC_DEF("ariaValueMax", a11y_el_get,
                         a11y_el_set, 15),
    JS_CGETSET_MAGIC_DEF("ariaValueText", a11y_el_get,
                         a11y_el_set, 16),
    JS_CGETSET_MAGIC_DEF("ariaRequired", a11y_el_get,
                         a11y_el_set, 17),
    JS_CGETSET_MAGIC_DEF("ariaInvalid", a11y_el_get,
                         a11y_el_set, 18),
    JS_CGETSET_MAGIC_DEF("ariaReadOnly", a11y_el_get,
                         a11y_el_set, 19),
    JS_CGETSET_MAGIC_DEF("ariaMultiline", a11y_el_get,
                         a11y_el_set, 20),
    JS_CGETSET_MAGIC_DEF("ariaOrientation", a11y_el_get,
                         a11y_el_set, 21),
    JS_CGETSET_MAGIC_DEF("ariaLive", a11y_el_get,
                         a11y_el_set, 22),
    JS_CGETSET_MAGIC_DEF("ariaAtomic", a11y_el_get,
                         a11y_el_set, 23),
    JS_CGETSET_MAGIC_DEF("ariaBusy", a11y_el_get,
                         a11y_el_set, 24),
    JS_CGETSET_MAGIC_DEF("ariaControls", a11y_el_get,
                         a11y_el_set, 25),
    JS_CGETSET_MAGIC_DEF("ariaOwns", a11y_el_get,
                         a11y_el_set, 26),
    JS_CGETSET_MAGIC_DEF("ariaFlowTo", a11y_el_get,
                         a11y_el_set, 27),
    JS_CGETSET_MAGIC_DEF("ariaActiveDescendant", a11y_el_get,
                         a11y_el_set, 28),
    JS_CGETSET_MAGIC_DEF("ariaColCount", a11y_el_get,
                         a11y_el_set, 29),
    JS_CGETSET_MAGIC_DEF("ariaColIndex", a11y_el_get,
                         a11y_el_set, 30),
    JS_CGETSET_MAGIC_DEF("ariaColSpan", a11y_el_get,
                         a11y_el_set, 31),
    JS_CGETSET_MAGIC_DEF("ariaRowCount", a11y_el_get,
                         a11y_el_set, 32),
    JS_CGETSET_MAGIC_DEF("ariaRowIndex", a11y_el_get,
                         a11y_el_set, 33),
    JS_CGETSET_MAGIC_DEF("ariaRowSpan", a11y_el_get,
                         a11y_el_set, 34),
    JS_CGETSET_MAGIC_DEF("ariaPosInSet", a11y_el_get,
                         a11y_el_set, 35),
    JS_CGETSET_MAGIC_DEF("ariaSetSize", a11y_el_get,
                         a11y_el_set, 36),
    JS_CGETSET_MAGIC_DEF("ariaSort", a11y_el_get,
                         a11y_el_set, 37),
    JS_CGETSET_MAGIC_DEF("ariaAutoComplete", a11y_el_get,
                         a11y_el_set, 38),
    JS_CGETSET_MAGIC_DEF("ariaHasPopup", a11y_el_get,
                         a11y_el_set, 39),
    JS_CGETSET_MAGIC_DEF("ariaKeyShortcuts", a11y_el_get,
                         a11y_el_set, 40),
    JS_CGETSET_MAGIC_DEF("ariaModal", a11y_el_get,
                         a11y_el_set, 41),
    JS_CGETSET_MAGIC_DEF("ariaMultiSelectable", a11y_el_get,
                         a11y_el_set, 42),
    JS_CGETSET_MAGIC_DEF("ariaPlaceholder", a11y_el_get,
                         a11y_el_set, 43),
    JS_CGETSET_MAGIC_DEF("ariaRelevant", a11y_el_get,
                         a11y_el_set, 44),
    JS_CGETSET_MAGIC_DEF("ariaRoleDescription", a11y_el_get,
                         a11y_el_set, 45),
    JS_CGETSET_MAGIC_DEF("computedRole", a11y_el_get,
                         a11y_el_set, 46),
    JS_CGETSET_MAGIC_DEF("computedName", a11y_el_get,
                         a11y_el_set, 47),
    JS_CGETSET_MAGIC_DEF("tabIndex", a11y_el_get,
                         a11y_el_set, 48),
    JS_CGETSET_MAGIC_DEF("hidden", a11y_el_get,
                         a11y_el_set, 49),
    JS_CGETSET_MAGIC_DEF("ariaDetails", a11y_el_get,
                         a11y_el_set, 50),
    JS_CGETSET_MAGIC_DEF("ariaErrorMessage", a11y_el_get,
                         a11y_el_set, 51),
};
static const JSCFunctionListEntry js_cl_proto_funcs[] = {
    JS_CFUNC_DEF("add", 1, js_cl_add),
    JS_CFUNC_DEF("remove", 1, js_cl_remove),
    JS_CFUNC_DEF("contains", 1, js_cl_contains),
    JS_CFUNC_DEF("toggle", 1, js_cl_toggle),
};
/* STYLE-S1: the style view grows the same property set
   the computed view exposes - every pair is the generic
   attribute-text get/set above under a CSS spelling, so
   a write lands in the style attribute (and therefore
   in the cascade and in getComputedStyle's next read)
   and a read returns the attribute's own text. */
#define JS_ST_PAIR(fname, prop)                                \
    static JSValue js_st_##fname##_get(JSContext *ctx,         \
                                       JSValueConst t)         \
    {                                                          \
        return js_st_get(ctx, t, prop);                        \
    }                                                          \
    static JSValue js_st_##fname##_set(JSContext *ctx,         \
                                       JSValueConst t,         \
                                       JSValueConst a)         \
    {                                                          \
        return js_st_set(ctx, t, a, prop);                     \
    }
JS_ST_PAIR(font_size, "font-size")
JS_ST_PAIR(font_weight, "font-weight")
JS_ST_PAIR(visibility, "visibility")
JS_ST_PAIR(opacity, "opacity")
JS_ST_PAIR(width, "width")
JS_ST_PAIR(height, "height")
JS_ST_PAIR(margin, "margin")
JS_ST_PAIR(margin_top, "margin-top")
JS_ST_PAIR(margin_right, "margin-right")
JS_ST_PAIR(margin_bottom, "margin-bottom")
JS_ST_PAIR(margin_left, "margin-left")
JS_ST_PAIR(padding, "padding")
JS_ST_PAIR(padding_top, "padding-top")
JS_ST_PAIR(padding_right, "padding-right")
JS_ST_PAIR(padding_bottom, "padding-bottom")
JS_ST_PAIR(padding_left, "padding-left")
JS_ST_PAIR(position, "position")
JS_ST_PAIR(css_float, "float")
JS_ST_PAIR(clear, "clear")
JS_ST_PAIR(text_align, "text-align")
JS_ST_PAIR(line_height, "line-height")
JS_ST_PAIR(z_index, "z-index")
JS_ST_PAIR(text_decoration, "text-decoration")
JS_ST_PAIR(text_decoration_line, "text-decoration-line")
JS_ST_PAIR(letter_spacing, "letter-spacing")
JS_ST_PAIR(border_width, "border-width")
JS_ST_PAIR(border_color, "border-color")
JS_ST_PAIR(top, "top")
JS_ST_PAIR(right, "right")
JS_ST_PAIR(bottom, "bottom")
JS_ST_PAIR(left, "left")
JS_ST_PAIR(transform, "transform")
JS_ST_PAIR(transform_origin, "transform-origin")
JS_ST_PAIR(animation, "animation")
JS_ST_PAIR(transition, "transition")
/* NAV-S1 */
JS_ST_PAIR(view_transition_name, "view-transition-name")
JS_ST_PAIR(view_transition_class, "view-transition-class")
/* POP-S1 */
JS_ST_PAIR(anchor_name, "anchor-name")
JS_ST_PAIR(position_anchor, "position-anchor")
/* INPUT-S1 */
JS_ST_PAIR(touch_action, "touch-action")

static const JSCFunctionListEntry js_st_proto_funcs[] = {
    JS_CGETSET_DEF("display", js_st_display_get,
                   js_st_display_set),
    JS_CGETSET_DEF("color", js_st_color_get, js_st_color_set),
    JS_CGETSET_DEF("backgroundColor", js_st_bg_get,
                   js_st_bg_set),
    JS_CGETSET_DEF("fontSize", js_st_font_size_get,
                   js_st_font_size_set),
    JS_CGETSET_DEF("fontWeight", js_st_font_weight_get,
                   js_st_font_weight_set),
    JS_CGETSET_DEF("visibility", js_st_visibility_get,
                   js_st_visibility_set),
    JS_CGETSET_DEF("opacity", js_st_opacity_get,
                   js_st_opacity_set),
    JS_CGETSET_DEF("width", js_st_width_get, js_st_width_set),
    JS_CGETSET_DEF("height", js_st_height_get,
                   js_st_height_set),
    JS_CGETSET_DEF("margin", js_st_margin_get,
                   js_st_margin_set),
    JS_CGETSET_DEF("marginTop", js_st_margin_top_get,
                   js_st_margin_top_set),
    JS_CGETSET_DEF("marginRight", js_st_margin_right_get,
                   js_st_margin_right_set),
    JS_CGETSET_DEF("marginBottom", js_st_margin_bottom_get,
                   js_st_margin_bottom_set),
    JS_CGETSET_DEF("marginLeft", js_st_margin_left_get,
                   js_st_margin_left_set),
    JS_CGETSET_DEF("padding", js_st_padding_get,
                   js_st_padding_set),
    JS_CGETSET_DEF("paddingTop", js_st_padding_top_get,
                   js_st_padding_top_set),
    JS_CGETSET_DEF("paddingRight", js_st_padding_right_get,
                   js_st_padding_right_set),
    JS_CGETSET_DEF("paddingBottom", js_st_padding_bottom_get,
                   js_st_padding_bottom_set),
    JS_CGETSET_DEF("paddingLeft", js_st_padding_left_get,
                   js_st_padding_left_set),
    JS_CGETSET_DEF("position", js_st_position_get,
                   js_st_position_set),
    JS_CGETSET_DEF("cssFloat", js_st_css_float_get,
                   js_st_css_float_set),
    JS_CGETSET_DEF("clear", js_st_clear_get, js_st_clear_set),
    JS_CGETSET_DEF("textAlign", js_st_text_align_get,
                   js_st_text_align_set),
    JS_CGETSET_DEF("lineHeight", js_st_line_height_get,
                   js_st_line_height_set),
    JS_CGETSET_DEF("zIndex", js_st_z_index_get,
                   js_st_z_index_set),
    JS_CGETSET_DEF("textDecoration", js_st_text_decoration_get,
                   js_st_text_decoration_set),
    JS_CGETSET_DEF("textDecorationLine",
                   js_st_text_decoration_line_get,
                   js_st_text_decoration_line_set),
    JS_CGETSET_DEF("letterSpacing", js_st_letter_spacing_get,
                   js_st_letter_spacing_set),
    JS_CGETSET_DEF("borderWidth", js_st_border_width_get,
                   js_st_border_width_set),
    JS_CGETSET_DEF("borderColor", js_st_border_color_get,
                   js_st_border_color_set),
    JS_CGETSET_DEF("top", js_st_top_get, js_st_top_set),
    JS_CGETSET_DEF("right", js_st_right_get, js_st_right_set),
    JS_CGETSET_DEF("bottom", js_st_bottom_get,
                   js_st_bottom_set),
    JS_CGETSET_DEF("left", js_st_left_get, js_st_left_set),
    /* ANIMAPI-S1 */
    JS_CGETSET_DEF("transform", js_st_transform_get,
                   js_st_transform_set),
    JS_CGETSET_DEF("transformOrigin",
                   js_st_transform_origin_get,
                   js_st_transform_origin_set),
    JS_CGETSET_DEF("animation", js_st_animation_get,
                   js_st_animation_set),
    JS_CGETSET_DEF("transition", js_st_transition_get,
                   js_st_transition_set),
    /* NAV-S1 */
    JS_CGETSET_DEF("viewTransitionName",
                   js_st_view_transition_name_get,
                   js_st_view_transition_name_set),
    JS_CGETSET_DEF("viewTransitionClass",
                   js_st_view_transition_class_get,
                   js_st_view_transition_class_set),
    /* POP-S1 */
    JS_CGETSET_DEF("anchorName", js_st_anchor_name_get,
                   js_st_anchor_name_set),
    JS_CGETSET_DEF("positionAnchor",
                   js_st_position_anchor_get,
                   js_st_position_anchor_set),
    /* INPUT-S1 */
    JS_CGETSET_DEF("touchAction",
                   js_st_touch_action_get,
                   js_st_touch_action_set),
    /* HOUDINI-S1 */
    JS_CFUNC_DEF("setProperty", 2, js_st_set_property),
    JS_CFUNC_DEF("getPropertyValue", 1,
                 js_st_get_property),
    JS_CFUNC_DEF("removeProperty", 1,
                 js_st_remove_property),
    JS_CGETSET_DEF("cssText", js_st_css_text_get,
                   js_st_css_text_set),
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
    /* CANVAS-S1: the 2d context */
    JS_NewClassID(&g_cx_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "CanvasRenderingContext2D";
    JS_NewClass(g_rt, g_cx_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, js_cx_proto_funcs,
        (int)(sizeof js_cx_proto_funcs /
              sizeof js_cx_proto_funcs[0]));
    JS_SetClassProto(ctx, g_cx_class_id, proto);
    /* WEBGL-S1: WebGLRenderingContext + object classes */
    webgl_install_classes(ctx, g_rt);
    /* WEBGPU-S1: GPU* object classes */
    webgpu_install_classes(ctx, g_rt);
    /* WASM-S1: WebAssembly namespace */
    wasm_install_classes(ctx, g_rt);
    /* CANVAS-S2: gradient / pattern / ImageData / Blob */
    {
        JSValue glob = JS_GetGlobalObject(ctx);
        JSValue ctor;
        JS_NewClassID(&g_grad_class_id);
        memset(&def, 0, sizeof def);
        def.class_name = "CanvasGradient";
        def.finalizer = js_grad_finalizer;
        JS_NewClass(g_rt, g_grad_class_id, &def);
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(
            ctx, proto, js_grad_proto_funcs,
            (int)(sizeof js_grad_proto_funcs /
                  sizeof js_grad_proto_funcs[0]));
        JS_SetClassProto(ctx, g_grad_class_id, proto);
        ctor = JS_NewCFunction2(ctx, js_cx_illegal_ctor,
                                "CanvasGradient", 0,
                                JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        JS_SetPropertyStr(ctx, glob, "CanvasGradient", ctor);
        JS_NewClassID(&g_pat_class_id);
        memset(&def, 0, sizeof def);
        def.class_name = "CanvasPattern";
        def.finalizer = js_pat_finalizer;
        JS_NewClass(g_rt, g_pat_class_id, &def);
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(
            ctx, proto, js_pat_proto_funcs,
            (int)(sizeof js_pat_proto_funcs /
                  sizeof js_pat_proto_funcs[0]));
        JS_SetClassProto(ctx, g_pat_class_id, proto);
        ctor = JS_NewCFunction2(ctx, js_cx_illegal_ctor,
                                "CanvasPattern", 0,
                                JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        JS_SetPropertyStr(ctx, glob, "CanvasPattern", ctor);
        JS_NewClassID(&g_imgdata_class_id);
        memset(&def, 0, sizeof def);
        def.class_name = "ImageData";
        def.finalizer = js_imgdata_finalizer;
        JS_NewClass(g_rt, g_imgdata_class_id, &def);
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(
            ctx, proto, js_imgdata_proto_funcs,
            (int)(sizeof js_imgdata_proto_funcs /
                  sizeof js_imgdata_proto_funcs[0]));
        JS_SetClassProto(ctx, g_imgdata_class_id, proto);
        ctor = JS_NewCFunction2(ctx, js_imgdata_ctor,
                                "ImageData", 2,
                                JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        JS_SetPropertyStr(ctx, glob, "ImageData", ctor);
        JS_NewClassID(&g_blob_class_id);
        memset(&def, 0, sizeof def);
        def.class_name = "Blob";
        def.finalizer = js_blob_finalizer;
        JS_NewClass(g_rt, g_blob_class_id, &def);
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(
            ctx, proto, js_blob_proto_funcs,
            (int)(sizeof js_blob_proto_funcs /
                  sizeof js_blob_proto_funcs[0]));
        JS_SetClassProto(ctx, g_blob_class_id, proto);
        ctor = JS_NewCFunction2(ctx, js_blob_ctor, "Blob", 0,
                                JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        JS_SetPropertyStr(ctx, glob, "Blob", ctor);
        /* CANVAS-S3: Path2D (constructible) */
        JS_NewClassID(&g_p2_class_id);
        memset(&def, 0, sizeof def);
        def.class_name = "Path2D";
        def.finalizer = js_p2_finalizer;
        JS_NewClass(g_rt, g_p2_class_id, &def);
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(
            ctx, proto, js_p2_proto_funcs,
            (int)(sizeof js_p2_proto_funcs /
                  sizeof js_p2_proto_funcs[0]));
        JS_SetClassProto(ctx, g_p2_class_id, proto);
        ctor = JS_NewCFunction2(ctx, js_p2_ctor, "Path2D",
                                1, JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        JS_SetPropertyStr(ctx, glob, "Path2D", ctor);
        /* MEDIA-S3: MediaSource / SourceBuffer / URL */
        JS_NewClassID(&g_mse_class_id);
        memset(&def, 0, sizeof def);
        def.class_name = "MediaSource";
        def.finalizer = js_mse_finalizer;
        JS_NewClass(g_rt, g_mse_class_id, &def);
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(
            ctx, proto, js_mse_proto_funcs,
            (int)(sizeof js_mse_proto_funcs /
                  sizeof js_mse_proto_funcs[0]));
        JS_SetClassProto(ctx, g_mse_class_id, proto);
        ctor = JS_NewCFunction2(ctx, js_mse_ctor,
                                "MediaSource", 0,
                                JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        JS_SetPropertyStr(
            ctx, ctor, "isTypeSupported",
            JS_NewCFunction2(
                ctx, js_mse_is_type_supported,
                "isTypeSupported", 1,
                JS_CFUNC_generic, 0));
        JS_SetPropertyStr(ctx, glob, "MediaSource",
                          ctor);
        JS_NewClassID(&g_sb_class_id);
        memset(&def, 0, sizeof def);
        def.class_name = "SourceBuffer";
        def.finalizer = js_sb_finalizer;
        JS_NewClass(g_rt, g_sb_class_id, &def);
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(
            ctx, proto, js_sb_proto_funcs,
            (int)(sizeof js_sb_proto_funcs /
                  sizeof js_sb_proto_funcs[0]));
        JS_SetClassProto(ctx, g_sb_class_id, proto);
        ctor = JS_NewCFunction2(ctx, js_sb_ctor_illegal,
                                "SourceBuffer", 0,
                                JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        JS_SetPropertyStr(ctx, glob, "SourceBuffer",
                          ctor);
        ctor = JS_NewCFunction2(ctx, js_url_ctor, "URL",
                                1, JS_CFUNC_constructor,
                                0);
        JS_SetPropertyStr(
            ctx, ctor, "createObjectURL",
            JS_NewCFunction2(ctx,
                             js_url_create_object_url,
                             "createObjectURL", 1,
                             JS_CFUNC_generic, 0));
        JS_SetPropertyStr(
            ctx, ctor, "revokeObjectURL",
            JS_NewCFunction2(ctx,
                             js_url_revoke_object_url,
                             "revokeObjectURL", 1,
                             JS_CFUNC_generic, 0));
        JS_SetPropertyStr(ctx, glob, "URL", ctor);
        JS_FreeValue(ctx, glob);
    }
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
    {
        /* SHADOW-S1: a defined tag constructs through
           its constructor */
        int handled = 0;
        JSValue r = shadow_create_element(ctx, tag,
                                          &handled);
        if (handled) {
            JS_FreeCString(ctx, tag);
            return r;
        }
    }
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
/* A11Y-S1: activeElement is the focused element, or
   <body> when nothing is focused (the browser rule) */
static JSValue js_doc_active_element_get(
    JSContext *ctx, JSValueConst this_val)
{
    (void)this_val;
    if (g_js_focus_node > 0)
        return js_el_wrap(g_js_focus_node);
    return js_qs_common(ctx, "body", 0);
}
static JSValue js_doc_has_focus(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    return JS_TRUE; /* single-window guest, stated */
}
static JSValue js_doc_root_get(JSContext *ctx,
                               JSValueConst this_val)
{
    (void)this_val;
    return js_qs_common(ctx, "html", 0);
}


/* FILEAPI-S1: shared event-object helpers
   (preventDefault / stopPropagation on every
   dispatched event object) */
static JSValue fa_ev_prevent(JSContext *ctx,
                             JSValueConst this_val,
                             int argc,
                             JSValueConst *argv)
{
    (void)argc;
    (void)argv;
    JS_SetPropertyStr(ctx, this_val, "defaultPrevented",
                      JS_TRUE);
    return JS_UNDEFINED;
}
static JSValue fa_ev_stop(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    (void)argc;
    (void)argv;
    JS_SetPropertyStr(ctx, this_val, "_stopped", JS_TRUE);
    return JS_UNDEFINED;
}
static JSValue fa_ev_stop_imm(JSContext *ctx,
                              JSValueConst this_val,
                              int argc,
                              JSValueConst *argv)
{
    (void)argc;
    (void)argv;
    JS_SetPropertyStr(ctx, this_val, "_stopped", JS_TRUE);
    JS_SetPropertyStr(ctx, this_val, "_imm", JS_TRUE);
    return JS_UNDEFINED;
}
static void fa_event_decorate(JSContext *ctx, JSValue ev)
{
    JSValue dp;
    JS_SetPropertyStr(
        ctx, ev, "preventDefault",
        JS_NewCFunction(ctx, fa_ev_prevent,
                        "preventDefault", 0));
    JS_SetPropertyStr(
        ctx, ev, "stopPropagation",
        JS_NewCFunction(ctx, fa_ev_stop, "stopPropagation",
                        0));
    JS_SetPropertyStr(
        ctx, ev, "stopImmediatePropagation",
        JS_NewCFunction(ctx, fa_ev_stop_imm,
                        "stopImmediatePropagation", 0));
    dp = JS_GetPropertyStr(ctx, ev, "defaultPrevented");
    if (JS_IsUndefined(dp))
        JS_SetPropertyStr(ctx, ev, "defaultPrevented",
                          JS_FALSE);
    JS_FreeValue(ctx, dp);
}
static int fa_ev_flag(JSContext *ctx, JSValue ev,
                      const char *name)
{
    JSValue v = JS_GetPropertyStr(ctx, ev, name);
    int r = JS_ToBool(ctx, v) == 1;
    JS_FreeValue(ctx, v);
    return r;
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
    int type; /* 0 = click, 1 = change, 2..7 media;
                 -1 = custom name in ctype (SHADOW-S1) */
    char ctype[24];
    int bubbles, composed; /* SHADOW-S1 */
    JSValue ev; /* FILEAPI-S1: caller-built event object
                   (JS_UNDEFINED = build here) */
    /* ANIMAPI-S1: animation/transition event fields */
    char anim_name[48];
    char trans_prop[40];
    double elapsed_s;
    /* POP-S1: ToggleEvent states + preventDefault
       readback for beforetoggle/cancel */
    char old_state[8], new_state[8];
    int *prevented_out;
    /* A11Y-S1: FocusEvent.relatedTarget and the
       KeyboardEvent fields (mods: 1 shift 2 ctrl
       4 alt 8 meta) */
    int related;
    char key[24], code[24];
    int key_code, mods;
    /* INPUT-S1: pointer/touch/mouse/wheel payload;
       in_has marks a click carrying MouseEvent fields */
    int in_has;
    struct js_input_ev in;
    /* SEL-S1: beforeinput/input payload */
    char input_type[32];
    char input_data[256];
};
/* SHADOW-S1: wrap a chain node for JS - shadow
   roots present as ShadowRoot objects */
static JSValue js_wrap_any(int node)
{
    if (shadow_is_root(node))
        return shadow_root_wrap(node);
    return js_el_wrap(node);
}
/* SHADOW-S1: the next node on an event's propagation
   path: assigned node -> slot, shadow child -> its
   root, root -> host, else the light parent */
static int js_chain_parent(int n)
{
    int p;
    extern int shadow_assigned_slot(int node);
    if (n <= 0)
        return -1;
    if (shadow_is_root(n))
        return dom_flat_parent(n); /* the host */
    if (frame_is_root(n)) /* IFRAME-S1: chain ends here */
        return -1;
    p = dom_parent(n);
    if (p < 0)
        return -1;
    if (shadow_is_root(p))
        return p;
    if (frame_is_root(p)) /* IFRAME-S1: doc-level */
        return p;
    if (p > 0 && shadow_host_root(p) >= 0) {
        int slot = shadow_assigned_slot(n);
        if (slot >= 0)
            return slot;
    }
    return p;
}
static JSValue js_ev_composed_path(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    JSValue p;
    (void)argc;
    (void)argv;
    p = JS_GetPropertyStr(ctx, this_val, "_path");
    if (JS_IsUndefined(p)) {
        JS_FreeValue(ctx, p);
        return JS_NewArray(ctx);
    }
    return p;
}
static void js_click_body(void *arg)
{
    js_reanchor_stack();
    struct js_click_job *j = (struct js_click_job *)arg;
    /* CORS-S1: an event-handler burst is a task like
       a timer callback - record its longtask (the
       perf demo's 120 ms click handler previously
       only surfaced through a buffered-replay race) */
    u64 lt_t0 = js_host_millis();
    const char *tname =
        j->type >= 0 && j->type < JS_EVENT_NNAMES
            ? js_event_names[j->type]
            : j->ctype;
    int chain[64], nc = 0, n, i, k;
    JSValue path;
    /* the propagation chain is collected first: a
       handler may mutate the tree while it runs.
       SHADOW-S1: the chain follows the flat tree
       (assigned node -> slot -> shadow ancestors ->
       root -> host -> ...); a non-composed event
       stops at its shadow root. Media events and the
       POP toggle family do not bubble (the stated
       rules); slotchange (34) bubbles and composes. */
    n = j->node;
    if ((j->type >= 2 && j->type < 16 && j->type != 13) ||
        (j->type >= 30 && j->type <= 33) ||
        j->type == 69 || /* IFRAME-S1: load */
        j->type == 35 || j->type == 36 ||
        j->type == 47 || j->type == 48 ||
        j->type == 56 || j->type == 57 ||
        !j->bubbles) {
        if (n > 0)
            chain[nc++] = n;
    } else {
        while (n > 0 && nc < 64) {
            chain[nc++] = n;
            if (shadow_is_root(n) && !j->composed)
                break;
            /* IFRAME-S1: events do not cross the frame
               boundary into the parent document */
            if (frame_is_root(n))
                break;
            n = js_chain_parent(n);
        }
    }
    path = JS_NewArray(g_ctx);
    for (i = 0; i < nc; i++)
        JS_SetPropertyUint32(g_ctx, path, (uint32_t)i,
                             js_wrap_any(chain[i]));
    /* IFRAME-S1: handlers inside a subdocument run as
       that frame's script for access checks */
    iframe_dispatch_enter(j->node);
    for (i = 0; i < nc; i++) {
        JSValue ev = JS_IsUndefined(j->ev)
                         ? JS_NewObject(g_ctx)
                         : JS_DupValue(g_ctx, j->ev);
        if (JS_IsUndefined(j->ev)) {
            JS_SetPropertyStr(g_ctx, ev, "type",
                              JS_NewString(g_ctx, tname));
            JS_SetPropertyStr(
                g_ctx, ev, "bubbles",
                JS_NewBool(g_ctx, j->bubbles));
            JS_SetPropertyStr(
                g_ctx, ev, "composed",
                JS_NewBool(g_ctx, j->composed));
            JS_SetPropertyStr(g_ctx, ev, "cancelable",
                              JS_TRUE);
        }
        /* SHADOW-S1: retargeting - listeners outside
           the target's shadow tree see the host */
        JS_SetPropertyStr(
            g_ctx, ev, "target",
            js_wrap_any(dom_retarget(j->node, chain[i])));
        JS_SetPropertyStr(g_ctx, ev, "currentTarget",
                          js_wrap_any(chain[i]));
        JS_SetPropertyStr(g_ctx, ev, "_path",
                          JS_DupValue(g_ctx, path));
        JS_SetPropertyStr(
            g_ctx, ev, "composedPath",
            JS_NewCFunction(g_ctx, js_ev_composed_path,
                            "composedPath", 0));
        fa_event_decorate(g_ctx, ev);
        if (j->type >= 30 && j->type <= 31) {
            JS_SetPropertyStr(g_ctx, ev, "oldState",
                              JS_NewString(g_ctx,
                                           j->old_state));
            JS_SetPropertyStr(g_ctx, ev, "newState",
                              JS_NewString(g_ctx,
                                           j->new_state));
        }
        if (j->type >= 35 && j->type <= 38) {
            /* A11Y-S1: FocusEvent.relatedTarget */
            if (j->related > 0)
                JS_SetPropertyStr(
                    g_ctx, ev, "relatedTarget",
                    js_wrap_any(j->related));
            else
                JS_SetPropertyStr(g_ctx, ev,
                                  "relatedTarget",
                                  JS_NULL);
        }
        if (j->type == 39 || j->type == 40) {
            /* A11Y-S1: KeyboardEvent fields */
            JS_SetPropertyStr(g_ctx, ev, "key",
                              JS_NewString(g_ctx,
                                           j->key));
            JS_SetPropertyStr(g_ctx, ev, "code",
                              JS_NewString(g_ctx,
                                           j->code));
            JS_SetPropertyStr(
                g_ctx, ev, "keyCode",
                JS_NewInt32(g_ctx, j->key_code));
            JS_SetPropertyStr(
                g_ctx, ev, "which",
                JS_NewInt32(g_ctx, j->key_code));
            JS_SetPropertyStr(
                g_ctx, ev, "shiftKey",
                JS_NewBool(g_ctx, j->mods & 1));
            JS_SetPropertyStr(
                g_ctx, ev, "ctrlKey",
                JS_NewBool(g_ctx, j->mods & 2));
            JS_SetPropertyStr(
                g_ctx, ev, "altKey",
                JS_NewBool(g_ctx, j->mods & 4));
            JS_SetPropertyStr(
                g_ctx, ev, "metaKey",
                JS_NewBool(g_ctx, j->mods & 8));
            JS_SetPropertyStr(g_ctx, ev, "repeat",
                              JS_FALSE);
            JS_SetPropertyStr(g_ctx, ev, "isComposing",
                              JS_FALSE);
        }
        if (j->type == 66 || j->type == 67) {
            /* SEL-S1: InputEvent fields */
            JS_SetPropertyStr(
                g_ctx, ev, "inputType",
                JS_NewString(g_ctx, j->input_type));
            JS_SetPropertyStr(
                g_ctx, ev, "data",
                j->input_data[0]
                    ? JS_NewString(g_ctx, j->input_data)
                    : JS_NULL);
            JS_SetPropertyStr(g_ctx, ev, "isComposing",
                              JS_FALSE);
            JS_SetPropertyStr(g_ctx, ev, "dataTransfer",
                              JS_NULL);
        }
        if (j->in_has &&
            ((j->type >= 41 && j->type <= 64) ||
             j->type == 0)) {
            /* INPUT-S1: Mouse/Pointer/Wheel/Touch fields */
            input_decorate(g_ctx, ev, j->type, &j->in,
                           j->node);
        }
        if (j->type >= 16 && j->type < 23) {
            JS_SetPropertyStr(g_ctx, ev, "animationName",
                              JS_NewString(g_ctx,
                                           j->anim_name));
            JS_SetPropertyStr(g_ctx, ev, "propertyName",
                              JS_NewString(g_ctx,
                                           j->trans_prop));
            JS_SetPropertyStr(g_ctx, ev, "elapsedTime",
                              JS_NewFloat64(g_ctx,
                                            j->elapsed_s));
            JS_SetPropertyStr(g_ctx, ev, "pseudoElement",
                              JS_NULL);
        }
        for (k = 0; k < g_nlisteners; k++) {
            JSValue r, th;
            if (g_listeners[k].node != chain[i])
                continue;
            if (j->type >= 0) {
                if (g_listeners[k].type != j->type)
                    continue;
            } else if (g_listeners[k].type != -1 ||
                       strcmp(g_listeners[k].cname,
                              j->ctype) != 0) {
                continue;
            }
            th = js_wrap_any(chain[i]);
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
            if (fa_ev_flag(g_ctx, ev, "_imm"))
                break;
        }
        /* CSP-S2: inline event-handler attribute
           (on<type>="...") runs at its chain node,
           compiled as function(event){...} with
           this=element, gated by the script-src-attr
           rule ('unsafe-hashes' + hash, or
           'unsafe-inline' when not ignored).  Before
           this step only resource onload/onerror
           attributes ran.  A script-set on<type>
           property wins over the attribute (stated;
           the property itself is not invoked by this
           dispatch - the existing subset).  Returning
           false cancels the event.  Order vs
           addEventListener listeners: after them
           (stated).  Child-document handlers route to
           the child policy via iframe_dispatch_enter
           + csp.c child routing. */
        {
            char pname[40], code[1024];
            snprintf(pname, sizeof pname, "on%s", tname);
            if (dom_get_attr(chain[i], pname, code,
                             (int)sizeof code) >= 0 &&
                code[0]) {
                JSValue el = js_wrap_any(chain[i]);
                JSValue prop = JS_GetPropertyStr(
                    g_ctx, el, pname);
                int prop_fn =
                    JS_IsFunction(g_ctx, prop);
                JS_FreeValue(g_ctx, prop);
                if (!prop_fn &&
                    csp_allow_inline_handler(
                        code, (int)strlen(code))) {
                    char src[1200];
                    JSValue f;
                    snprintf(src, sizeof src,
                             "(function(event){%s})",
                             code);
                    g_js_interrupted = 0;
                    g_js_deadline = js_host_millis() +
                                    JS_TIMER_BUDGET_MS;
                    f = JS_Eval(g_ctx, src,
                                strlen(src),
                                "inline-handler",
                                JS_EVAL_TYPE_GLOBAL);
                    if (JS_IsFunction(g_ctx, f)) {
                        JSValue r = JS_Call(g_ctx, f, el,
                                            1, &ev);
                        if (JS_IsException(r))
                            js_report_exception(g_ctx);
                        else if (JS_IsBool(r) &&
                                 JS_ToBool(g_ctx, r) == 0)
                            JS_SetPropertyStr(
                                g_ctx, ev,
                                "defaultPrevented",
                                JS_TRUE);
                        JS_FreeValue(g_ctx, r);
                    } else if (JS_IsException(f)) {
                        js_report_exception(g_ctx);
                    }
                    JS_FreeValue(g_ctx, f);
                    g_js_deadline = 0;
                }
                JS_FreeValue(g_ctx, el);
            }
        }
        {
            int stopped = fa_ev_flag(g_ctx, ev,
                                      "_stopped");
            /* INPUT-S1: preventDefault at any chain
               node counts; a fresh event object per
               node must not clear an earlier cancel */
            if (j->prevented_out &&
                fa_ev_flag(g_ctx, ev, "defaultPrevented"))
                *j->prevented_out = 1;
            JS_FreeValue(g_ctx, ev);
            if (stopped)
                break;
        }
    }
    iframe_dispatch_exit(); /* IFRAME-S1 */
    JS_FreeValue(g_ctx, path);
    perf_longtask(lt_t0, js_host_millis() - lt_t0);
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
             (type >= 0 && type < JS_EVENT_NNAMES)
                 ? js_event_names[type]
                 : "click",
             node, tag);
    js_host_marker(mbuf);
    memset(&job, 0, sizeof job);
    job.node = node;
    job.type = type;
    job.bubbles = 1;
    job.composed = 1; /* built-in events compose */
    job.ev = JS_UNDEFINED;
    /* IFRAME-S1: frame load dispatch runs inside the
       tick burst, already on the JS stack; a nested
       js_invoke would restart the stack under the live
       burst frames */
    if (js_on_js_stack())
        js_click_body(&job);
    else
        js_invoke((void *)js_click_body, &job,
                  (void *)(g_js_stack + (1 << 20)));
}
/* SHADOW-S1: dispatch a built event by name
   (slotchange from shadow.c's tick; custom names
   bubble and compose) */
/* SRI-S1: script/link load+error - resource events
   do not bubble; the onload/onerror property and
   the inline handler attribute run beside the
   addEventListener listeners */
void js_dom_resource_event(int node, const char *type)
{
    struct js_click_job job;
    int t;
    if (!g_ctx || node <= 0 || !type)
        return;
    t = js_event_type_of(type);
    if (t < 0)
        return;
    memset(&job, 0, sizeof job);
    job.node = node;
    job.type = t;
    job.bubbles = 0;
    job.composed = 0;
    job.ev = JS_UNDEFINED;
    if (js_on_js_stack())
        js_click_body(&job);
    else
        js_invoke((void *)js_click_body, &job,
                  (void *)(g_js_stack + (1 << 20)));
    /* handler property / attribute */
    {
        JSValue el = js_el_wrap(node);
        char pname[16];
        JSValue fn;
        snprintf(pname, sizeof pname, "on%s", type);
        fn = JS_GetPropertyStr(g_ctx, el, pname);
        if (JS_IsFunction(g_ctx, fn)) {
            JSValue ev = JS_NewObject(g_ctx);
            JSValue r;
            JS_SetPropertyStr(g_ctx, ev, "type",
                              JS_NewString(g_ctx, type));
            JS_SetPropertyStr(g_ctx, ev, "target",
                              JS_DupValue(g_ctx, el));
            JS_SetPropertyStr(
                g_ctx, ev, "currentTarget",
                JS_DupValue(g_ctx, el));
            r = JS_Call(g_ctx, fn, el, 1, &ev);
            if (JS_IsException(r))
                js_report_exception(g_ctx);
            JS_FreeValue(g_ctx, r);
            JS_FreeValue(g_ctx, ev);
        }
        /* CSP-S2: the inline handler attribute ran in
           js_click_body above (gated there); this
           section keeps the onload/onerror property */
        JS_FreeValue(g_ctx, fn);
        JS_FreeValue(g_ctx, el);
    }
}
void js_dom_event_named(int node, const char *type)
{
    int t;
    if (!g_ctx || node <= 0 || !type)
        return;
    t = js_event_type_of(type);
    if (t >= 0) {
        js_dom_event(node, t);
        return;
    }
    {
        struct js_click_job job;
        memset(&job, 0, sizeof job);
        job.node = node;
        job.type = -1;
        js_scopy(job.ctype, type, (int)sizeof job.ctype);
        job.bubbles = 1;
        job.composed = 1;
        job.ev = JS_UNDEFINED;
        if (js_on_js_stack())
            js_click_body(&job);
        else
            js_invoke((void *)js_click_body, &job,
                      (void *)(g_js_stack + (1 << 20)));
    }
}

/* A11Y-S1: focus change with events. Order follows
   the UI-events sequence: focusout, blur on the old
   element, then focusin, focus on the new one;
   relatedTarget names the other side. The host bridge
   (a11y_host_focus_set) moves the :focus /
   :focus-visible state first so handlers reading
   matches(':focus') see the new state. Re-entrant
   focus() from inside a handler is queued by depth:
   the innermost call wins after the outer dispatch
   (stated subset). */
static int g_focus_dispatch_depth;
static int g_focus_pending_node = -2, g_focus_pending_via;
static void js_focus_fire(int node, int type, int related,
                          int bubbles)
{
    struct js_click_job job;
    if (!g_ctx || node <= 0)
        return;
    memset(&job, 0, sizeof job);
    job.node = node;
    job.type = type;
    job.bubbles = bubbles;
    job.composed = 1;
    job.related = related;
    job.ev = JS_UNDEFINED;
    if (js_on_js_stack())
        js_click_body(&job);
    else
        js_invoke((void *)js_click_body, &job,
                  (void *)(g_js_stack + (1 << 20)));
}
int js_focus_node(void)
{
    return g_js_focus_node;
}
int js_focus_set(int node, int via)
{
    int old;
    if (g_focus_dispatch_depth > 0) {
        g_focus_pending_node = node;
        g_focus_pending_via = via;
        return g_js_focus_node;
    }
    old = g_js_focus_node;
    if (old == node) {
        a11y_host_focus_set(node, via);
        return old;
    }
    g_js_focus_node = node;
    a11y_host_focus_set(node, via);
    g_focus_dispatch_depth++;
    if (old > 0) {
        js_focus_fire(old, 38, node, 1); /* focusout */
        js_focus_fire(old, 36, node, 0); /* blur */
    }
    if (node > 0) {
        js_focus_fire(node, 37, old, 1); /* focusin */
        js_focus_fire(node, 35, old, 0); /* focus */
    }
    g_focus_dispatch_depth--;
    a11y_focus_changed(node, via);
    if (g_focus_pending_node != -2) {
        int pn = g_focus_pending_node;
        int pv = g_focus_pending_via;
        g_focus_pending_node = -2;
        if (pn != g_js_focus_node)
            js_focus_set(pn, pv);
    }
    return old;
}
/* A11Y-S1: keyboard event dispatch from the ui.c key
   channel. Returns 1 when a handler preventDefaulted
   (the caller then skips the default action: Tab
   navigation, activation, field input). */
int js_dom_key(int node, int down, const char *key,
               const char *code, int key_code, int mods)
{
    struct js_click_job job;
    int prevented = 0;
    char mbuf[96];
    if (!g_ctx || node <= 0)
        return 0;
    snprintf(mbuf, sizeof mbuf, "domkey %s node=%d key=%s",
             down ? "keydown" : "keyup", node, key);
    js_host_marker(mbuf);
    memset(&job, 0, sizeof job);
    job.node = node;
    job.type = down ? 39 : 40;
    job.bubbles = 1;
    job.composed = 1;
    job.ev = JS_UNDEFINED;
    js_scopy(job.key, key, (int)sizeof job.key);
    js_scopy(job.code, code, (int)sizeof job.code);
    job.key_code = key_code;
    job.mods = mods;
    job.prevented_out = &prevented;
    if (js_on_js_stack())
        js_click_body(&job);
    else
        js_invoke((void *)js_click_body, &job,
                  (void *)(g_js_stack + (1 << 20)));
    return prevented;
}

/* SEL-S1: beforeinput/input dispatch from sel.c;
   returns 1 when a handler preventDefaulted */
int js_dispatch_input(int node, const char *type,
                      const char *input_type,
                      const char *data)
{
    struct js_click_job job;
    int prevented = 0;
    if (!g_ctx || node <= 0)
        return 0;
    memset(&job, 0, sizeof job);
    job.node = node;
    job.type = js_event_type_of(type);
    job.bubbles = 1;
    job.composed = 1;
    job.ev = JS_UNDEFINED;
    js_scopy(job.input_type, input_type,
             (int)sizeof job.input_type);
    js_scopy(job.input_data, data ? data : "",
             (int)sizeof job.input_data);
    job.prevented_out = &prevented;
    if (js_on_js_stack())
        js_click_body(&job);
    else
        js_invoke((void *)js_click_body, &job,
                  (void *)(g_js_stack + (1 << 20)));
    return prevented;
}

/* FILEAPI-S1: dispatch a caller-built event object
   (drag family / dispatchEvent) through the same
   bubble walk on the JS stack */
static void js_dispatch_event_obj(JSContext *ctx, int node,
                                  const char *type,
                                  JSValue ev)
{
    struct js_click_job job;
    int t;
    JSValue v;
    (void)ctx;
    if (!g_ctx || node <= 0)
        return;
    t = js_event_type_of(type);
    memset(&job, 0, sizeof job);
    job.node = node;
    job.type = t;
    if (t < 0)
        js_scopy(job.ctype, type, (int)sizeof job.ctype);
    job.ev = ev;
    /* bubbles: explicit property wins; a plain
       {type} object keeps the legacy bubbling
       behaviour (stated). composed: explicit wins;
       built-in bubbling events compose by default,
       custom events do not (the spec default). */
    v = JS_GetPropertyStr(g_ctx, ev, "bubbles");
    job.bubbles = JS_IsUndefined(v)
                      ? 1
                      : (JS_ToBool(g_ctx, v) == 1);
    JS_FreeValue(g_ctx, v);
    v = JS_GetPropertyStr(g_ctx, ev, "composed");
    if (JS_IsUndefined(v))
        job.composed =
            t >= 0 &&
            !((t >= 2 && t < 16 && t != 13) ||
              (t >= 30 && t <= 33));
    else
        job.composed = JS_ToBool(g_ctx, v) == 1;
    JS_FreeValue(g_ctx, v);
    if (js_on_js_stack())
        js_click_body(&job); /* dispatchEvent from JS:
                                nested stack switch would
                                restart under live frames */
    else
        js_invoke((void *)js_click_body, &job,
                  (void *)(g_js_stack + (1 << 20)));
}

/* INPUT-S1: dispatch one input event (pointer/touch/
   mouse/wheel family) through the bubble walk; returns
   1 when a handler preventDefaulted. Called from ui.c
   (host stack) and from input.c hooks (JS stack). */
int js_input_dispatch(int node, int type,
                      const struct js_input_ev *in)
{
    struct js_click_job job;
    int prevented = 0;
    if (!g_ctx || node <= 0)
        return 0;
    memset(&job, 0, sizeof job);
    job.node = node;
    job.type = type;
    job.bubbles = !(type == 47 || type == 48 ||
                    type == 56 || type == 57);
    job.composed = 1;
    job.ev = JS_UNDEFINED;
    job.in_has = 1;
    if (in)
        job.in = *in;
    job.prevented_out = &prevented;
    if (type != 43 && type != 53 && type != 62) {
        char mbuf[96], tag[24];
        dom_tag_name(node, tag, (int)sizeof tag);
        snprintf(mbuf, sizeof mbuf,
                 "dominput %s node=%d tag=%s",
                 js_event_names[type], node, tag);
        js_host_marker(mbuf);
    }
    if (js_on_js_stack())
        js_click_body(&job);
    else
        js_invoke((void *)js_click_body, &job,
                  (void *)(g_js_stack + (1 << 20)));
    return prevented;
}
/* INPUT-S1: does the node carry a click listener?
   (web_hit fallthrough for input-only claimants) */
int js_has_click_listener(int node)
{
    int k;
    for (k = 0; k < g_nlisteners; k++)
        if (g_listeners[k].node == node &&
            g_listeners[k].type == 0)
            return 1;
    return 0;
}
/* RESIDUAL-S2: returns 1 when a handler called
   preventDefault (the tap default action checks) */
int js_dom_click_at(int node, int x, int y, int detail)
{
    struct js_click_job job;
    int prevented = 0;
    char mbuf[80], tag[24];
    if (!g_ctx || node <= 0)
        return 0;
    dom_tag_name(node, tag, (int)sizeof tag);
    snprintf(mbuf, sizeof mbuf, "domclick node=%d tag=%s",
             node, tag);
    js_host_marker(mbuf);
    memset(&job, 0, sizeof job);
    job.node = node;
    job.type = 0;
    job.bubbles = 1;
    job.composed = 1;
    job.ev = JS_UNDEFINED;
    job.in_has = 1;
    job.in.x = x;
    job.in.y = y;
    job.in.button = 0;
    job.in.buttons = 0;
    job.in.detail = detail;
    job.in.related = -1;
    job.prevented_out = &prevented;
    js_invoke((void *)js_click_body, &job,
              (void *)(g_js_stack + (1 << 20)));
    return prevented;
}
void js_dom_click(int node)
{
    js_dom_event(node, 0);
}

void js_dom_change(int node)
{
    js_dom_event(node, 1);
}

/* MEDIA-S1: ui.c dispatches queued media events by
   name from its main-loop poll */
void js_dom_media_event(int node, const char *type)
{
    static const char *names[] = {
        "loadedmetadata", "play", "pause", "ended",
        "timeupdate", "error", "ratechange", "waiting",
        "canplay", "progress", "loadeddata",
        "fullscreenchange", "enterpictureinpicture",
        "leavepictureinpicture"
    };
    int k;
    for (k = 0; k < 14; k++)
        if (strcmp(type, names[k]) == 0) {
            js_dom_event(node, k + 2);
            return;
        }
}

/* ANIMAPI-S1: CSS animation/transition events from
   anim.c (bubbling, like click) */
void js_dom_anim_event(int node, const char *type,
                       const char *name, double elapsed_s,
                       const char *prop)
{
    static const char *names[] = {
        "animationstart", "animationiteration",
        "animationend", "transitionrun",
        "transitionstart", "transitionend",
        "transitioncancel"
    };
    int k;
    if (!g_ctx || node <= 0)
        return;
    for (k = 0; k < 7; k++) {
        if (strcmp(type, names[k]) == 0) {
            struct js_click_job job;
            char mbuf[96];
            memset(&job, 0, sizeof job);
            job.node = node;
            job.ev = JS_UNDEFINED;
            job.type = 16 + k;
            job.bubbles = 1;
            job.composed = 1;
            js_scopy(job.anim_name, name ? name : "",
                     (int)sizeof job.anim_name);
            js_scopy(job.trans_prop, prop ? prop : "",
                     (int)sizeof job.trans_prop);
            job.elapsed_s = elapsed_s;
            snprintf(mbuf, sizeof mbuf,
                     "domevent %s node=%d", type, node);
            js_host_marker(mbuf);
            js_invoke((void *)js_click_body, &job,
                      (void *)(g_js_stack + (1 << 20)));
            return;
        }
    }
}

/* ---------- POP-S1: popover/dialog state machine --
   beforetoggle fires synchronously (cancelable when
   showing: preventDefault aborts the show; hiding is
   not cancelable, the HTML rule). toggle/close queue
   and fire from js_tick (the spec queues them as
   tasks). Showing an auto popover hides other auto
   and hint popovers that are not its ancestors;
   showing a hint hides other hints only; manual
   popovers never auto-hide and never light-dismiss.
   Nested-popover ancestor chains beyond that rule,
   and the invoker-relationship stacking refinements,
   are the stated subset boundary. */
static int pop_is_dialog(int node)
{
    char tag[24];
    if (node < 0)
        return 0;
    dom_tag_name(node, tag, (int)sizeof tag);
    return !strcmp(tag, "dialog");
}
static int pop_kind_attr(int node)
{
    char v[24];
    if (node < 0 ||
        dom_get_attr(node, "popover", v,
                     (int)sizeof v) < 0)
        return 0;
    if (!strcmp(v, "manual"))
        return 2;
    if (!strcmp(v, "hint"))
        return 3;
    return 1; /* auto, empty, or invalid (HTML rule) */
}
static int pop_is_ancestor(int anc, int node)
{
    int n;
    for (n = dom_parent(node); n > 0; n = dom_parent(n))
        if (n == anc)
            return 1;
    return 0;
}
static struct {
    int node, type;
    char old_state[8], new_state[8];
} g_pop_tq[32];
static int g_pop_tq_n;
static void pop_queue(int node, int type,
                      const char *old_s, const char *new_s)
{
    if (g_pop_tq_n >= 32)
        return;
    g_pop_tq[g_pop_tq_n].node = node;
    g_pop_tq[g_pop_tq_n].type = type;
    js_scopy(g_pop_tq[g_pop_tq_n].old_state, old_s, 8);
    js_scopy(g_pop_tq[g_pop_tq_n].new_state, new_s, 8);
    g_pop_tq_n++;
}
static void pop_dispatch(int node, int type,
                         const char *old_s,
                         const char *new_s, int *prevented)
{
    struct js_click_job job;
    if (!g_ctx || node <= 0)
        return;
    memset(&job, 0, sizeof job);
    job.node = node;
    job.type = type;
    job.bubbles = 1;
    job.composed = 1;
    job.ev = JS_UNDEFINED;
    js_scopy(job.old_state, old_s, (int)sizeof job.old_state);
    js_scopy(job.new_state, new_s, (int)sizeof job.new_state);
    job.prevented_out = prevented;
    if (js_on_js_stack())
        js_click_body(&job);
    else
        js_invoke((void *)js_click_body, &job,
                  (void *)(g_js_stack + (1 << 20)));
}
static void pop_tick(void)
{
    int i, n = g_pop_tq_n;
    static typeof(g_pop_tq) snap;
    if (!n || !g_ctx)
        return;
    memcpy(snap, g_pop_tq, sizeof snap);
    g_pop_tq_n = 0;
    for (i = 0; i < n; i++)
        pop_dispatch(snap[i].node, snap[i].type,
                     snap[i].old_state, snap[i].new_state,
                     0);
}
static int pop_hide(JSContext *ctx, int node)
{
    (void)ctx;
    if (pop_host_state(node) < 1 ||
        pop_host_state(node) > 3)
        return -1;
    pop_dispatch(node, 30, "open", "closed", 0);
    pop_host_hide(node);
    dom_note_mutation();
    pop_queue(node, 31, "open", "closed");
    return 0;
}
static int pop_show(JSContext *ctx, int node, int invoker)
{
    int kind = pop_kind_attr(node);
    int prevented = 0, i, cnt;
    (void)ctx;
    if (!kind)
        return -2;
    if (pop_host_state(node) >= 1 &&
        pop_host_state(node) <= 3)
        return -3;
    pop_dispatch(node, 30, "closed", "open", &prevented);
    if (prevented)
        return -4;
    /* auto/hint stacking: hide the others first */
    if (kind == 1 || kind == 3) {
        int nodes[16], kinds[16], nn = 0;
        cnt = pop_host_count();
        for (i = 0; i < cnt && nn < 16; i++) {
            int en = -1, ek = 0, es = 0;
            if (pop_host_entry(i, &en, &ek, &es) != 0)
                continue;
            if (en == node || ek < 1 || ek > 3)
                continue;
            if (kind == 3 && ek != 3)
                continue;
            if (kind == 1 && ek == 2)
                continue; /* manual survives auto */
            if (pop_is_ancestor(en, node))
                continue;
            nodes[nn] = en;
            kinds[nn] = ek;
            nn++;
        }
        for (i = 0; i < nn; i++)
            pop_hide(ctx, nodes[i]);
    }
    if (pop_host_show(node, kind, invoker) != 0)
        return -5;
    dom_note_mutation();
    pop_queue(node, 31, "closed", "open");
    return 0;
}
void js_pop_dialog_close(int node, const char *ret)
{
    if (ret)
        pop_host_set_ret(node, ret);
    pop_host_hide(node);
    dom_del_attr(node, "open");
    dom_note_mutation();
    pop_queue(node, 32, "", "");
}
/* ui.c: popovertarget invoker activation */
void js_pop_invoker(int invoker, const char *id,
                    const char *action)
{
    int tgt = dom_by_id(id);
    int showing;
    if (tgt <= 0 || !pop_kind_attr(tgt))
        return;
    showing = pop_host_state(tgt) >= 1 &&
              pop_host_state(tgt) <= 3;
    if (action && !strcmp(action, "show")) {
        if (!showing)
            pop_show(g_ctx, tgt, invoker);
    } else if (action && !strcmp(action, "hide")) {
        if (showing)
            pop_hide(g_ctx, tgt);
    } else {
        if (showing)
            pop_hide(g_ctx, tgt);
        else
            pop_show(g_ctx, tgt, invoker);
    }
    js_host_after_burst();
}
/* ui.c: light dismiss (tap outside auto/hint) */
void js_pop_light_dismiss(void)
{
    int nodes[16], seqs[16], nn = 0, i, j, cnt;
    cnt = pop_host_count();
    for (i = 0; i < cnt && nn < 16; i++) {
        int en = -1, ek = 0, es = 0;
        if (pop_host_entry(i, &en, &ek, &es) != 0)
            continue;
        if (ek == 1 || ek == 3) {
            nodes[nn] = en;
            seqs[nn] = es;
            nn++;
        }
    }
    /* topmost first */
    for (i = 0; i < nn; i++)
        for (j = i + 1; j < nn; j++)
            if (seqs[j] > seqs[i]) {
                int tn = nodes[i], ts = seqs[i];
                nodes[i] = nodes[j];
                seqs[i] = seqs[j];
                nodes[j] = tn;
                seqs[j] = ts;
            }
    for (i = 0; i < nn; i++)
        pop_hide(g_ctx, nodes[i]);
    js_host_after_burst();
}
/* ui.c: Esc. Returns 1 when consumed. */
int js_pop_esc(void)
{
    int i, cnt, best_node = -1, best_kind = 0, best_seq = -1;
    cnt = pop_host_count();
    for (i = 0; i < cnt; i++) {
        int en = -1, ek = 0, es = 0;
        if (pop_host_entry(i, &en, &ek, &es) != 0)
            continue;
        if ((ek == 1 || ek == 3 || ek == 5) &&
            es > best_seq) {
            best_seq = es;
            best_node = en;
            best_kind = ek;
        }
    }
    if (best_node < 0)
        return 0;
    if (best_kind == 5) {
        int prevented = 0;
        pop_dispatch(best_node, 33, "", "", &prevented);
        if (!prevented)
            js_pop_dialog_close(best_node, 0);
    } else {
        pop_hide(g_ctx, best_node);
    }
    js_host_after_burst();
    return 1;
}
/* ui.c: <form method=dialog> submission */
void js_pop_form_dialog(int field_node, const char *value)
{
    int n;
    for (n = field_node; n > 0; n = dom_parent(n))
        if (pop_is_dialog(n)) {
            js_pop_dialog_close(n, value ? value : "");
            js_host_after_burst();
            return;
        }
}

/* ---------- FETCH-S1: Headers / FormData / signal --
 * The value classes the fetch/XHR surface shares.
 * Headers is one implementation used for request
 * headers (fetch init and XHR setRequestHeader) and
 * for response headers (Response.headers is built by
 * parsing the raw header block the engine hands over;
 * XHR getResponseHeader scans the same block).
 * Entries are unique by case-insensitive name in
 * insertion order; append() merges into an existing
 * entry with ", " (the spec's combined-value rule),
 * set() replaces, get() returns the combined value
 * or null. Caps are stated, not silent: at most
 * JS_HDR_MAXENT entries, names JS_HDR_NAME_MAX bytes,
 * values JS_HDR_VAL_MAX bytes, the serialized wire
 * form JS_HDR_TEXT_MAX bytes - an overflow fails the
 * operation loudly, never truncates a header.
 * FormData holds string fields only (no File/Blob in
 * this engine); as a fetch/XHR body it is encoded as
 * multipart/form-data per RFC 7578 (field names get
 * the spec's %22/%0D/%0A escaping; values go raw).
 * AbortSignal is defined here (the controller and the
 * cancellation drain live after the request table,
 * next to js_net_settle): abort() only MARKS watched
 * requests - JS runs inside bursts on a dedicated
 * stack, so the engine cancel + promise rejection
 * happen in js_tick's host context, never re-entering
 * js_invoke from inside a burst. */
#define JS_HDR_MAXENT 24
#define JS_HDR_NAME_MAX 64
#define JS_HDR_VAL_MAX 512
#define JS_HDR_TEXT_MAX 1024

struct js_headers {
    int n;
    int borrowed; /* FETCH-S2: a live Headers object
                     over a Request's table - the
                     finalizer must not free it */
    char name[JS_HDR_MAXENT][JS_HDR_NAME_MAX];
    char val[JS_HDR_MAXENT][JS_HDR_VAL_MAX];
};
static JSClassID g_hdr_class_id, g_fd_class_id,
    g_sig_class_id;

static int js_hdr_ci_eq(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z')
            ca = (char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z')
            cb = (char)(cb + 32);
        if (ca != cb)
            return 0;
        a++;
        b++;
    }
    return *a == *b;
}

static int js_hdr_name_ok(const char *s)
{
    if (!*s)
        return 0;
    for (; *s; s++) {
        char c = *s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '!' || c == '#' || c == '$' || c == '&' ||
            c == '\'' || c == '*' || c == '+' || c == '.' ||
            c == '^' || c == '`' || c == '|' || c == '~')
            continue;
        return 0;
    }
    return 1;
}

/* a header value may not carry CR/LF (that would split
   the wire block); leading/trailing blanks are trimmed
   by the copy in js_hdr_append */
static int js_hdr_val_ok(const char *s)
{
    for (; *s; s++)
        if (*s == '\r' || *s == '\n')
            return 0;
    return 1;
}

static struct js_headers *js_hdr_new(void)
{
    return (struct js_headers *)calloc(1,
                                       sizeof(struct js_headers));
}
static void js_hdr_free(struct js_headers *h)
{
    free(h);
}
static int js_hdr_find(struct js_headers *h,
                       const char *name)
{
    int i;
    for (i = 0; i < h->n; i++)
        if (js_hdr_ci_eq(h->name[i], name))
            return i;
    return -1;
}
static int js_hdr_append(struct js_headers *h,
                         const char *name, const char *val)
{
    int i;
    while (*val == ' ' || *val == '\t')
        val++;
    i = js_hdr_find(h, name);
    if (i >= 0) {
        int cur = (int)strlen(h->val[i]);
        int add = (int)strlen(val);
        while (add > 0 &&
               (val[add - 1] == ' ' || val[add - 1] == '\t'))
            add--;
        if (cur + 2 + add >= JS_HDR_VAL_MAX)
            return -1;
        h->val[i][cur++] = ',';
        h->val[i][cur++] = ' ';
        memcpy(h->val[i] + cur, val, (size_t)add);
        h->val[i][cur + add] = 0;
        return 0;
    }
    if (h->n >= JS_HDR_MAXENT)
        return -1;
    if ((int)strlen(name) >= JS_HDR_NAME_MAX)
        return -1;
    {
        int add = (int)strlen(val);
        while (add > 0 &&
               (val[add - 1] == ' ' || val[add - 1] == '\t'))
            add--;
        if (add >= JS_HDR_VAL_MAX)
            return -1;
        js_scopy(h->name[h->n], name, JS_HDR_NAME_MAX);
        memcpy(h->val[h->n], val, (size_t)add);
        h->val[h->n][add] = 0;
    }
    h->n++;
    return 0;
}
static int js_hdr_set(struct js_headers *h,
                      const char *name, const char *val)
{
    int i = js_hdr_find(h, name);
    if (i < 0)
        return js_hdr_append(h, name, val);
    while (*val == ' ' || *val == '\t')
        val++;
    {
        int add = (int)strlen(val);
        while (add > 0 &&
               (val[add - 1] == ' ' || val[add - 1] == '\t'))
            add--;
        if (add >= JS_HDR_VAL_MAX)
            return -1;
        memcpy(h->val[i], val, (size_t)add);
        h->val[i][add] = 0;
    }
    return 0;
}
static void js_hdr_delete(struct js_headers *h,
                          const char *name)
{
    int i = js_hdr_find(h, name), k;
    if (i < 0)
        return;
    for (k = i + 1; k < h->n; k++) {
        js_scopy(h->name[k - 1], h->name[k],
                 JS_HDR_NAME_MAX);
        js_scopy(h->val[k - 1], h->val[k], JS_HDR_VAL_MAX);
    }
    h->n--;
}
static const char *js_hdr_get(struct js_headers *h,
                              const char *name)
{
    int i = js_hdr_find(h, name);
    return i < 0 ? 0 : h->val[i];
}

/* wire form: "Name: Value\r\n" per entry; -1 when the
   block would not fit whole */
static int js_hdr_serialize(struct js_headers *h,
                            char *out, int cap)
{
    int n = 0, i;
    for (i = 0; i < h->n; i++) {
        const char *s;
        int need = (int)strlen(h->name[i]) + 2 +
                   (int)strlen(h->val[i]) + 2;
        if (n + need >= cap)
            return -1;
        for (s = h->name[i]; *s; s++)
            out[n++] = *s;
        out[n++] = ':';
        out[n++] = ' ';
        for (s = h->val[i]; *s; s++)
            out[n++] = *s;
        out[n++] = '\r';
        out[n++] = '\n';
    }
    out[n] = 0;
    return n;
}

/* parse a raw response header block (CRLF lines, no
   status line - ui.c's split hands over exactly that)
   into entries; a continuation line (leading blank)
   is folded into the previous value with one space;
   lines without a colon are skipped */
static void js_hdr_parse_raw(struct js_headers *h,
                             const char *text, int len)
{
    int p = 0;
    while (p < len) {
        int ls = p, le = p;
        while (le < len && text[le] != '\n')
            le++;
        /* line is [ls, le), minus a trailing CR */
        {
            int e = le;
            if (e > ls && text[e - 1] == '\r')
                e--;
            if (e > ls &&
                (text[ls] == ' ' || text[ls] == '\t') &&
                h->n > 0) {
                char tmp[JS_HDR_VAL_MAX];
                int tn = 0;
                while (ls < e &&
                       (text[ls] == ' ' || text[ls] == '\t'))
                    ls++;
                while (ls < e && tn < JS_HDR_VAL_MAX - 1)
                    tmp[tn++] = text[ls++];
                tmp[tn] = 0;
                js_hdr_append(h, h->name[h->n - 1], tmp);
            } else if (e > ls) {
                int c = ls;
                while (c < e && text[c] != ':')
                    c++;
                if (c < e) {
                    char nm[JS_HDR_NAME_MAX];
                    char vv[JS_HDR_VAL_MAX];
                    int nn = 0, vn = 0, v = c + 1;
                    while (nn < c - ls &&
                           nn < JS_HDR_NAME_MAX - 1) {
                        nm[nn] = text[ls + nn];
                        nn++;
                    }
                    while (nn > 0 &&
                           (nm[nn - 1] == ' ' ||
                            nm[nn - 1] == '\t'))
                        nn--;
                    nm[nn] = 0;
                    while (v < e &&
                           (text[v] == ' ' || text[v] == '\t'))
                        v++;
                    while (v < e && vn < JS_HDR_VAL_MAX - 1)
                        vv[vn++] = text[v++];
                    while (vn > 0 &&
                           (vv[vn - 1] == ' ' ||
                            vv[vn - 1] == '\t'))
                        vn--;
                    vv[vn] = 0;
                    if (js_hdr_name_ok(nm))
                        js_hdr_append(h, nm, vv);
                }
            }
        }
        p = le + 1;
    }
}

/* find a header in a raw block without building the
   entry table (XHR getResponseHeader): duplicates are
   combined with ", "; returns the length written, or
   -1 when absent */
static int js_hdr_raw_find(const char *text, int len,
                           const char *name, char *out,
                           int cap)
{
    struct js_headers *h = js_hdr_new();
    const char *v;
    int n = -1;
    if (!h)
        return -1;
    js_hdr_parse_raw(h, text, len);
    v = js_hdr_get(h, name);
    if (v) {
        n = (int)strlen(v);
        if (n >= cap)
            n = cap - 1;
        memcpy(out, v, (size_t)n);
        out[n] = 0;
    }
    js_hdr_free(h);
    return n;
}

/* fill a header table from a JS init value: a Headers
   instance (copied), a sequence of [name, value]
   pairs, or a plain object (own enumerable string
   keys). 0 ok, -1 on a shape/type error */
static int js_hdr_fill(JSContext *ctx, struct js_headers *h,
                       JSValueConst v)
{
    if (JS_IsUndefined(v) || JS_IsNull(v))
        return 0;
    if (JS_IsObject(v)) {
        void *op = JS_GetOpaque(v, g_hdr_class_id);
        if (op) {
            struct js_headers *src =
                (struct js_headers *)op;
            int i;
            for (i = 0; i < src->n; i++)
                if (js_hdr_append(h, src->name[i],
                                  src->val[i]) != 0)
                    return -1;
            return 0;
        }
        if (JS_IsArray(ctx, v)) {
            JSValue lv = JS_GetPropertyStr(ctx, v,
                                           "length");
            int n = 0, i;
            JS_ToInt32(ctx, &n, lv);
            JS_FreeValue(ctx, lv);
            for (i = 0; i < n; i++) {
                JSValue pair = JS_GetPropertyUint32(
                    ctx, v, (uint32_t)i);
                JSValue a0, a1;
                const char *ns, *vs;
                int ok = 0;
                if (JS_IsArray(ctx, pair)) {
                    a0 = JS_GetPropertyUint32(ctx, pair, 0);
                    a1 = JS_GetPropertyUint32(ctx, pair, 1);
                    ns = JS_ToCString(ctx, a0);
                    vs = JS_ToCString(ctx, a1);
                    if (ns && vs &&
                        js_hdr_name_ok(ns) &&
                        js_hdr_val_ok(vs) &&
                        js_hdr_append(h, ns, vs) == 0)
                        ok = 1;
                    if (ns)
                        JS_FreeCString(ctx, ns);
                    if (vs)
                        JS_FreeCString(ctx, vs);
                    JS_FreeValue(ctx, a0);
                    JS_FreeValue(ctx, a1);
                }
                JS_FreeValue(ctx, pair);
                if (!ok)
                    return -1;
            }
            return 0;
        }
        {
            JSPropertyEnum *tab = 0;
            uint32_t tn = 0, i;
            if (JS_GetOwnPropertyNames(
                    ctx, &tab, &tn, v,
                    JS_GPN_STRING_MASK |
                        JS_GPN_ENUM_ONLY) != 0)
                return -1;
            for (i = 0; i < tn; i++) {
                const char *ns = JS_AtomToCString(
                    ctx, tab[i].atom);
                JSValue pv = JS_GetProperty(ctx, v,
                                            tab[i].atom);
                const char *vs = JS_ToCString(ctx, pv);
                int ok = 0;
                if (ns && vs && js_hdr_name_ok(ns) &&
                    js_hdr_val_ok(vs) &&
                    js_hdr_append(h, ns, vs) == 0)
                    ok = 1;
                if (ns)
                    JS_FreeCString(ctx, ns);
                if (vs)
                    JS_FreeCString(ctx, vs);
                JS_FreeValue(ctx, pv);
                if (!ok) {
                    js_free(ctx, tab);
                    return -1;
                }
            }
            js_free(ctx, tab);
            return 0;
        }
    }
    return -1;
}

/* ----- Headers (JS class) ----- */
static void js_hdr_finalizer(JSRuntime *rt, JSValue val)
{
    struct js_headers *h =
        (struct js_headers *)JS_GetOpaque(val,
                                          g_hdr_class_id);
    (void)rt;
    if (h && !h->borrowed)
        js_hdr_free(h);
}
static JSValue js_hdr_wrap(struct js_headers *h)
{
    JSValue o = JS_NewObjectClass(g_ctx, g_hdr_class_id);
    if (JS_IsException(o)) {
        js_hdr_free(h);
        return o;
    }
    JS_SetOpaque(o, h);
    return o;
}

/* FETCH-S2: wrap a table the caller still owns (a
   Request's): mutations through the object write
   through to the table; the finalizer leaves it */
static JSValue js_hdr_wrap_b(struct js_headers *h)
{
    JSValue o = JS_NewObjectClass(g_ctx, g_hdr_class_id);
    if (JS_IsException(o))
        return o;
    h->borrowed = 1;
    JS_SetOpaque(o, h);
    return o;
}
static struct js_headers *js_hdr_self(JSContext *ctx,
                                      JSValueConst t)
{
    return (struct js_headers *)JS_GetOpaque(t,
                                             g_hdr_class_id);
}
static JSValue js_hdr_ctor(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    struct js_headers *h = js_hdr_new();
    JSValue o;
    (void)this_val;
    if (!h)
        return JS_ThrowOutOfMemory(ctx);
    if (argc >= 1 && js_hdr_fill(ctx, h, argv[0]) != 0) {
        js_hdr_free(h);
        return JS_ThrowTypeError(ctx,
                                 "Headers: bad init value");
    }
    o = JS_NewObjectClass(ctx, g_hdr_class_id);
    if (JS_IsException(o)) {
        js_hdr_free(h);
        return o;
    }
    JS_SetOpaque(o, h);
    return o;
}
static JSValue js_hdr_m_get(JSContext *ctx,
                            JSValueConst t, int argc,
                            JSValueConst *argv)
{
    struct js_headers *h = js_hdr_self(ctx, t);
    const char *nm, *v;
    if (!h || argc < 1)
        return JS_NULL;
    nm = JS_ToCString(ctx, argv[0]);
    if (!nm)
        return JS_NULL;
    v = js_hdr_get(h, nm);
    JS_FreeCString(ctx, nm);
    return v ? JS_NewString(ctx, v) : JS_NULL;
}
static JSValue js_hdr_m_has(JSContext *ctx,
                            JSValueConst t, int argc,
                            JSValueConst *argv)
{
    struct js_headers *h = js_hdr_self(ctx, t);
    const char *nm;
    int f = 0;
    if (!h || argc < 1)
        return JS_NewBool(ctx, 0);
    nm = JS_ToCString(ctx, argv[0]);
    if (nm) {
        f = js_hdr_find(h, nm) >= 0;
        JS_FreeCString(ctx, nm);
    }
    return JS_NewBool(ctx, f);
}
static JSValue js_hdr_m_append(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    struct js_headers *h = js_hdr_self(ctx, t);
    const char *nm, *vs;
    if (!h || argc < 2)
        return JS_UNDEFINED;
    nm = JS_ToCString(ctx, argv[0]);
    vs = JS_ToCString(ctx, argv[1]);
    if (nm && vs && js_hdr_name_ok(nm) &&
        js_hdr_val_ok(vs))
        js_hdr_append(h, nm, vs);
    if (nm)
        JS_FreeCString(ctx, nm);
    if (vs)
        JS_FreeCString(ctx, vs);
    return JS_UNDEFINED;
}
static JSValue js_hdr_m_set(JSContext *ctx,
                            JSValueConst t, int argc,
                            JSValueConst *argv)
{
    struct js_headers *h = js_hdr_self(ctx, t);
    const char *nm, *vs;
    if (!h || argc < 2)
        return JS_UNDEFINED;
    nm = JS_ToCString(ctx, argv[0]);
    vs = JS_ToCString(ctx, argv[1]);
    if (nm && vs && js_hdr_name_ok(nm) &&
        js_hdr_val_ok(vs))
        js_hdr_set(h, nm, vs);
    if (nm)
        JS_FreeCString(ctx, nm);
    if (vs)
        JS_FreeCString(ctx, vs);
    return JS_UNDEFINED;
}
static JSValue js_hdr_m_delete(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    struct js_headers *h = js_hdr_self(ctx, t);
    const char *nm;
    if (!h || argc < 1)
        return JS_UNDEFINED;
    nm = JS_ToCString(ctx, argv[0]);
    if (nm) {
        js_hdr_delete(h, nm);
        JS_FreeCString(ctx, nm);
    }
    return JS_UNDEFINED;
}
static JSValue js_hdr_m_foreach(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    struct js_headers *h = js_hdr_self(ctx, t);
    int i;
    if (!h || argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_UNDEFINED;
    for (i = 0; i < h->n; i++) {
        JSValue args[3], r;
        args[0] = JS_NewString(ctx, h->val[i]);
        args[1] = JS_NewString(ctx, h->name[i]);
        args[2] = JS_DupValue(ctx, t);
        r = JS_Call(ctx, argv[0], JS_UNDEFINED, 3, args);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, args[1]);
        JS_FreeValue(ctx, args[2]);
        if (JS_IsException(r)) {
            js_report_exception(ctx);
            JS_FreeValue(ctx, r);
            break;
        }
        JS_FreeValue(ctx, r);
    }
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry js_hdr_proto_funcs[] = {
    JS_CFUNC_DEF("get", 1, js_hdr_m_get),
    JS_CFUNC_DEF("set", 2, js_hdr_m_set),
    JS_CFUNC_DEF("has", 1, js_hdr_m_has),
    JS_CFUNC_DEF("append", 2, js_hdr_m_append),
    JS_CFUNC_DEF("delete", 1, js_hdr_m_delete),
    JS_CFUNC_DEF("forEach", 1, js_hdr_m_foreach),
};

/* ----- FormData ----- */
#define JS_FD_MAXENT 32
#define JS_FD_NAME_MAX 128
#define JS_FD_VAL_MAX 1024
struct js_formdata {
    int n;
    char name[JS_FD_MAXENT][JS_FD_NAME_MAX];
    char val[JS_FD_MAXENT][JS_FD_VAL_MAX];
};
static void js_fd_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    free(JS_GetOpaque(val, g_fd_class_id));
}
static struct js_formdata *js_fd_self(JSContext *ctx,
                                      JSValueConst t)
{
    return (struct js_formdata *)JS_GetOpaque(
        t, g_fd_class_id);
}
static JSValue js_fd_ctor(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    struct js_formdata *fd;
    JSValue o;
    (void)this_val;
    (void)argc;
    (void)argv;
    fd = (struct js_formdata *)calloc(
        1, sizeof(struct js_formdata));
    if (!fd)
        return JS_ThrowOutOfMemory(ctx);
    o = JS_NewObjectClass(ctx, g_fd_class_id);
    if (JS_IsException(o)) {
        free(fd);
        return o;
    }
    JS_SetOpaque(o, fd);
    return o;
}
static int js_fd_add(struct js_formdata *fd,
                     const char *name, const char *val,
                     int replace)
{
    int i;
    if (replace) {
        int first = -1;
        for (i = 0; i < fd->n; i++) {
            if (strcmp(fd->name[i], name) != 0)
                continue;
            if (first < 0) {
                first = i;
                js_scopy(fd->val[i], val, JS_FD_VAL_MAX);
            } else {
                int k;
                for (k = i + 1; k < fd->n; k++) {
                    js_scopy(fd->name[k - 1],
                             fd->name[k], JS_FD_NAME_MAX);
                    js_scopy(fd->val[k - 1], fd->val[k],
                             JS_FD_VAL_MAX);
                }
                fd->n--;
                i--;
            }
        }
        if (first >= 0)
            return 0;
    }
    if (fd->n >= JS_FD_MAXENT)
        return -1;
    js_scopy(fd->name[fd->n], name, JS_FD_NAME_MAX);
    js_scopy(fd->val[fd->n], val, JS_FD_VAL_MAX);
    fd->n++;
    return 0;
}
static JSValue js_fd_m_append(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    struct js_formdata *fd = js_fd_self(ctx, t);
    const char *nm, *vs;
    if (!fd || argc < 2)
        return JS_UNDEFINED;
    nm = JS_ToCString(ctx, argv[0]);
    vs = JS_ToCString(ctx, argv[1]);
    if (nm && vs)
        js_fd_add(fd, nm, vs, 0);
    if (nm)
        JS_FreeCString(ctx, nm);
    if (vs)
        JS_FreeCString(ctx, vs);
    return JS_UNDEFINED;
}
static JSValue js_fd_m_set(JSContext *ctx,
                           JSValueConst t, int argc,
                           JSValueConst *argv)
{
    struct js_formdata *fd = js_fd_self(ctx, t);
    const char *nm, *vs;
    if (!fd || argc < 2)
        return JS_UNDEFINED;
    nm = JS_ToCString(ctx, argv[0]);
    vs = JS_ToCString(ctx, argv[1]);
    if (nm && vs)
        js_fd_add(fd, nm, vs, 1);
    if (nm)
        JS_FreeCString(ctx, nm);
    if (vs)
        JS_FreeCString(ctx, vs);
    return JS_UNDEFINED;
}
static JSValue js_fd_m_get(JSContext *ctx,
                           JSValueConst t, int argc,
                           JSValueConst *argv)
{
    struct js_formdata *fd = js_fd_self(ctx, t);
    const char *nm;
    int i;
    if (!fd || argc < 1)
        return JS_NULL;
    nm = JS_ToCString(ctx, argv[0]);
    if (!nm)
        return JS_NULL;
    for (i = 0; i < fd->n; i++)
        if (strcmp(fd->name[i], nm) == 0) {
            JSValue r = JS_NewString(ctx, fd->val[i]);
            JS_FreeCString(ctx, nm);
            return r;
        }
    JS_FreeCString(ctx, nm);
    return JS_NULL;
}
static JSValue js_fd_m_getall(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    struct js_formdata *fd = js_fd_self(ctx, t);
    const char *nm;
    JSValue arr;
    int i, k = 0;
    if (!fd || argc < 1)
        return JS_NewArray(ctx);
    nm = JS_ToCString(ctx, argv[0]);
    arr = JS_NewArray(ctx);
    if (nm) {
        for (i = 0; i < fd->n; i++)
            if (strcmp(fd->name[i], nm) == 0)
                JS_SetPropertyUint32(
                    ctx, arr, (uint32_t)k++,
                    JS_NewString(ctx, fd->val[i]));
        JS_FreeCString(ctx, nm);
    }
    return arr;
}
static JSValue js_fd_m_has(JSContext *ctx,
                           JSValueConst t, int argc,
                           JSValueConst *argv)
{
    struct js_formdata *fd = js_fd_self(ctx, t);
    const char *nm;
    int i, f = 0;
    if (!fd || argc < 1)
        return JS_NewBool(ctx, 0);
    nm = JS_ToCString(ctx, argv[0]);
    if (nm) {
        for (i = 0; i < fd->n; i++)
            if (strcmp(fd->name[i], nm) == 0) {
                f = 1;
                break;
            }
        JS_FreeCString(ctx, nm);
    }
    return JS_NewBool(ctx, f);
}
static JSValue js_fd_m_delete(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    struct js_formdata *fd = js_fd_self(ctx, t);
    const char *nm;
    int i = 0;
    if (!fd || argc < 1)
        return JS_UNDEFINED;
    nm = JS_ToCString(ctx, argv[0]);
    if (nm) {
        while (i < fd->n) {
            if (strcmp(fd->name[i], nm) == 0) {
                int k;
                for (k = i + 1; k < fd->n; k++) {
                    js_scopy(fd->name[k - 1],
                             fd->name[k], JS_FD_NAME_MAX);
                    js_scopy(fd->val[k - 1], fd->val[k],
                             JS_FD_VAL_MAX);
                }
                fd->n--;
            } else {
                i++;
            }
        }
        JS_FreeCString(ctx, nm);
    }
    return JS_UNDEFINED;
}
/* encode as multipart/form-data (RFC 7578): field
   names get the spec's percent-escaping of quote /
   CR / LF; values go raw. -1 when it cannot fit */
static int js_fd_encode(struct js_formdata *fd,
                        const char *boundary, char *out,
                        int cap)
{
    int n = 0, i;
    for (i = 0; i < fd->n; i++) {
        const char *s;
        for (s = "--"; *s; s++) {
            if (n >= cap - 1)
                return -1;
            out[n++] = *s;
        }
        for (s = boundary; *s; s++) {
            if (n >= cap - 1)
                return -1;
            out[n++] = *s;
        }
        for (s = "\r\nContent-Disposition: form-data; "
                 "name=\"";
             *s; s++) {
            if (n >= cap - 1)
                return -1;
            out[n++] = *s;
        }
        for (s = fd->name[i]; *s; s++) {
            const char *esc = 0;
            if (*s == '"')
                esc = "%22";
            else if (*s == '\r')
                esc = "%0D";
            else if (*s == '\n')
                esc = "%0A";
            if (esc) {
                const char *e;
                for (e = esc; *e; e++) {
                    if (n >= cap - 1)
                        return -1;
                    out[n++] = *e;
                }
            } else {
                if (n >= cap - 1)
                    return -1;
                out[n++] = *s;
            }
        }
        for (s = "\"\r\n\r\n"; *s; s++) {
            if (n >= cap - 1)
                return -1;
            out[n++] = *s;
        }
        for (s = fd->val[i]; *s; s++) {
            if (n >= cap - 1)
                return -1;
            out[n++] = *s;
        }
        for (s = "\r\n"; *s; s++) {
            if (n >= cap - 1)
                return -1;
            out[n++] = *s;
        }
    }
    {
        const char *s;
        for (s = "--"; *s; s++) {
            if (n >= cap - 1)
                return -1;
            out[n++] = *s;
        }
        for (s = boundary; *s; s++) {
            if (n >= cap - 1)
                return -1;
            out[n++] = *s;
        }
        for (s = "--\r\n"; *s; s++) {
            if (n >= cap - 1)
                return -1;
            out[n++] = *s;
        }
    }
    out[n] = 0;
    return n;
}
static const JSCFunctionListEntry js_fd_proto_funcs[] = {
    JS_CFUNC_DEF("append", 2, js_fd_m_append),
    JS_CFUNC_DEF("set", 2, js_fd_m_set),
    JS_CFUNC_DEF("get", 1, js_fd_m_get),
    JS_CFUNC_DEF("getAll", 1, js_fd_m_getall),
    JS_CFUNC_DEF("has", 1, js_fd_m_has),
    JS_CFUNC_DEF("delete", 1, js_fd_m_delete),
};

/* ----- AbortSignal (the class + watched-request
   registry; the controller and the drain are below,
   next to js_net_settle) ----- */
#define JS_SIG_MAXREQ 8 /* == JS_NET_MAXREQ below */
struct js_signal {
    int aborted;
    int nreq;
    int reqs[JS_SIG_MAXREQ]; /* js_net_req indices */
};
static void js_sig_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    free(JS_GetOpaque(val, g_sig_class_id));
}
static int js_signal_is_aborted(JSValueConst sig)
{
    struct js_signal *s = (struct js_signal *)JS_GetOpaque(
        sig, g_sig_class_id);
    return s ? s->aborted : 0;
}
static int js_signal_watch(JSValueConst sig, int idx)
{
    struct js_signal *s = (struct js_signal *)JS_GetOpaque(
        sig, g_sig_class_id);
    if (!s)
        return -1;
    if (s->nreq < JS_SIG_MAXREQ)
        s->reqs[s->nreq++] = idx;
    return 0;
}
static JSValue js_sig_aborted_get(JSContext *ctx,
                                  JSValueConst t)
{
    struct js_signal *s = (struct js_signal *)JS_GetOpaque(
        t, g_sig_class_id);
    return JS_NewBool(ctx, s ? s->aborted : 0);
}
static JSValue js_sig_addel(JSContext *ctx,
                            JSValueConst t, int argc,
                            JSValueConst *argv)
{
    const char *ty;
    if (argc < 2)
        return JS_UNDEFINED;
    ty = JS_ToCString(ctx, argv[0]);
    if (ty && strcmp(ty, "abort") == 0 &&
        JS_IsFunction(ctx, argv[1])) {
        JSValue arr = JS_GetPropertyStr(ctx, t, "_ablist");
        JSValue lv;
        int n = 0;
        if (!JS_IsArray(ctx, arr)) {
            JS_FreeValue(ctx, arr);
            arr = JS_NewArray(ctx);
            JS_SetPropertyStr(ctx, t, "_ablist", arr);
            arr = JS_GetPropertyStr(ctx, t, "_ablist");
        }
        lv = JS_GetPropertyStr(ctx, arr, "length");
        JS_ToInt32(ctx, &n, lv);
        JS_FreeValue(ctx, lv);
        JS_SetPropertyUint32(ctx, arr, (uint32_t)n,
                             JS_DupValue(ctx, argv[1]));
        JS_FreeValue(ctx, arr);
    }
    if (ty)
        JS_FreeCString(ctx, ty);
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry js_sig_proto_funcs[] = {
    JS_CGETSET_DEF("aborted", js_sig_aborted_get,
                   js_noop_set),
    JS_CFUNC_DEF("addEventListener", 2, js_sig_addel),
};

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
 * Subset, stated: fetch(url[, {method, headers, body,
 * signal}]) -> Promise of a Response with status / ok
 * / url / headers / body / bodyUsed / text() / json() /
 * arrayBuffer() / clone(); XMLHttpRequest
 * with open / send / abort / setRequestHeader /
 * getResponseHeader / getAllResponseHeaders / onload /
 * onerror / onabort / ontimeout / onloadend /
 * onprogress / upload / onreadystatechange /
 * readyState / status / responseText / response /
 * responseType / timeout / withCredentials. Caps are
 * stated, not silent: at most
 * JS_NET_MAXREQ requests outstanding per page, request
 * bodies at most JS_NET_BODY_MAX bytes, the ui.c
 * engine runs at most JSF_MAX requests at once (http
 * and https alike since JSF-S2).
 * FETCH-S1 adds: the Headers class (shared by fetch
 * and XHR, request side and response side), arbitrary
 * request methods with string or FormData bodies,
 * FormData itself, and AbortController/AbortSignal
 * for fetch. XHR-S1 adds: XHR abort() (same js_tick
 * drain as fetch's signal), the timeout property
 * (ontimeout), responseType ""/text/json shaping the
 * response property, and withCredentials (accepted,
 * inert - every request rides the browser's own
 * cookie jar). FETCH-S2 adds: the Request class,
 * streaming response bodies (the fetch promise
 * resolves at the head; response.body.getReader()
 * yields decoded bytes as the transport delivers
 * them, chunked and Content-Length alike), and XHR
 * progress (onprogress / onloadend / upload progress
 * from peer acknowledgements, readyState 2/3 as the
 * head and body land). Still absent, not faked: no
 * credentials option for fetch, open()'s async
 * argument is accepted and ignored (requests are
 * always async),
 * a FormData body overrides any explicit Content-Type
 * (the spec rule) - cookies ride along automatically
 * because the engine shares the browser's fetch path
 * and its jar. */
extern int js_host_resolve(const char *ref, char *out,
                           int cap);
extern int sw_host_resolve(const char *base,
                           const char *ref, char *out,
                           int cap);
/* RESIDUAL-S2: a child frame's relative fetch/XHR/
   Request URL resolves against the child document,
   not the top page */
static int js_resolve_current(const char *ref, char *out,
                              int cap)
{
    char init[512];
    if (iframe_cur_frame() >= 0) {
        fm_current_initiator(init, (int)sizeof init);
        if (init[0])
            return sw_host_resolve(init, ref, out, cap);
    }
    return js_host_resolve(ref, out, cap);
}
extern void js_host_net_reset(void);
extern void js_host_net_cancel(int id);

/* FETCH-S2: 8 -> 24. Records are held until page
   teardown (Response/XHR objects reference them by
   slot), so the cap is requests per page, not just
   in flight; a page doing more than eight fetches
   over its life used to fail the ninth. */
#define JS_NET_MAXREQ 24
#define JS_NET_URL_MAX 512
#define JS_NET_BODY_MAX 2048

struct js_net_desc {
    int id;
    int post;
    const char *url;
    const char *body;
    int blen;
    /* FETCH-S1: borrowed from the record, which stays
       put until delivery or page teardown (same
       lifetime rule as url/body) */
    const char *method; /* request method token */
    const char *hdrs;   /* serialized custom headers,
                           "" when none */
    const char *ctype;  /* explicit Content-Type for
                           the body (FormData), "" when
                           the builder default applies */
    /* CORS-S1: cred=1 suppresses the cookie jar both
       ways for this job (no Cookie header, no Set-Cookie
       harvest); preflight=1 marks a CORS preflight
       (the engine must not follow its redirects) */
    int cred;
    int preflight;
    /* FETCHMETA-S1: borrowed initiator URL, effective
       policy, explicit-empty-referrer flag, Sec-Fetch
       mode token */
    const char *fm_init;
    int fm_pol;
    int fm_no_ref;
    const char *fm_mode;
};

struct js_net_req {
    int used;
    int id;
    int kind;  /* 0 fetch, 1 xhr, 2 CORS preflight */
    int state; /* 0 idle (xhr, unsent), 1 queued,
                  2 in flight, 3 settled,
                  4 held (actual request awaiting its
                  preflight / the SW decision),
                  5 preflight awaiting the SW decision,
                  6 held, SW passed, preflight running */
    int post;
    char url[JS_NET_URL_MAX];
    char body[JS_NET_BODY_MAX];
    int blen;
    JSValue resolve, reject; /* fetch promise capability */
    int has_promise;
    int status; /* -1 = network error, -2 = aborted */
    char *resp;
    int rlen;
    JSValue xhr; /* the XHR object (kind 1) */
    int has_xhr;
    /* FETCH-S1 */
    char method[16]; /* request method token */
    char hdrtext[JS_HDR_TEXT_MAX]; /* serialized
                       custom request headers */
    char ctype[160]; /* explicit body Content-Type */
    struct js_headers *reqh; /* XHR setRequestHeader
                       accumulation (owned) */
    char *hdrs; /* response header block copy (owned) */
    int hdlen;
    JSValue signal; /* watched AbortSignal (fetch) */
    int has_signal;
    int abort_pending; /* abort() marked this record;
                          js_tick drains it */
    /* XHR-S1 */
    int xhr_timeout_ms; /* xhr.timeout; 0 = none */
    u64 xhr_t0; /* host millis at send() */
    char rtype[16]; /* responseType ("" default) */
    /* FETCH-S2: streaming state. resp accumulates the
       decoded body as chunks land (rcap its capacity);
       head_done marks js_net_head delivered (fetch
       resolved / XHR at readyState 2); ended and
       stream_err are the terminal pair; disturbed and
       locked are the bodyUsed rules; rd_off is the
       reader cursor; the rd_/bd_ pairs park a pending
       read() / text()-family capability. */
    int rcap;
    int head_done;
    int ended;
    int stream_err;
    int total; /* Content-Length, -1 unknown */
    int disturbed;
    int locked;
    int rd_off;
    int cancelled;
    int cancel_pending;
    JSValue stream_obj;
    int has_stream;
    JSValue rd_resolve, rd_reject;
    int has_rd_pend;
    JSValue bd_resolve, bd_reject;
    int has_bd_pend;
    int bd_kind; /* 0 text, 1 json, 2 arrayBuffer */
    int xhr_rs;  /* last readyState fired (2/3) */
    int up_started, up_done;
    /* PERF-S1: resource timing stamps */
    u64 perf_start, perf_head;
    int perf_done;
    /* CORS-S1: mode 0 cors / 1 no-cors / 2 same-origin;
       cred 0 same-origin / 1 omit / 2 include;
       cors_xo cross-origin (initial URL, refreshed to
       the final URL at the head); cors_blocked the
       response failed the CORS check (body discarded,
       network error at the end); cors_opaque a no-cors
       opaque response; pre_idx/act_idx link an actual
       request and its preflight record (-1 = none) */
    int mode;
    int cred;
    int cors_xo;
    int cors_blocked;
    int cors_opaque;
    int pna; /* PNA-S1: private-network preflight */
    int pre_idx;
    int act_idx;
    char cors_origin[320]; /* page origin snapshot */
    char final_url[JS_NET_URL_MAX];
    /* FETCHMETA-S1 */
    char fm_init[JS_NET_URL_MAX];
    int fm_pol;
    int fm_no_ref;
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
/* ---------- CORS-S1: cross-origin resource sharing --
 * The CORS state machine lives in this record layer:
 * the plan (simple vs preflight, cookie decision,
 * Origin header) is made at enqueue, a preflight is an
 * internal record (kind 2) the engine runs like any
 * other request while the actual record is held
 * (state 4), and the response check runs at the head
 * (js_net_head) before anything is exposed to script.
 * ui.c only learns two job flags through the
 * descriptor: suppress cookies, and do not follow a
 * preflight's redirects.
 *
 * Subset, stated: mode cors/no-cors/same-origin and
 * credentials omit/same-origin/include for fetch;
 * XHR is always cors mode with withCredentials mapping
 * to include vs same-origin. Simple requests, preflight
 * OPTIONS with Access-Control-Request-Method/Headers,
 * Allow-Origin (* / exact echo / credentials
 * combination), Allow-Methods/Headers/Max-Age with a
 * preflight cache (16 entries, origin+URL+credentials
 * keyed, Max-Age default 5 s clamped to 86400 s, kept
 * across pages like the spec's origin-level cache but
 * not persisted), Expose-Headers filtering, opaque
 * no-cors responses. The Origin header rides
 * cross-origin cors/no-cors requests and same-origin
 * non-GET/HEAD requests; forbidden request headers
 * are stripped at the fetch/XHR/Request entry points
 * (the Headers object itself has no guard - stated).
 * Residuals, stated: worker/SW-realm fetch is not
 * CORS-gated (the CSP-S1 precedent; a SW respondWith
 * answer to a page request IS checked); redirect hops
 * are not checked one by one - the final response is
 * checked against the final URL, and the cookie
 * decision is fixed at enqueue; the Origin header is
 * not recomputed across redirects; Range safelisting
 * covers a single bytes range. PNA-S1: a fetch/XHR
 * target in a more-private address space than the
 * page forces a preflight (even for simple and
 * no-cors requests) carrying Access-Control-Request-
 * Private-Network: true, and the answer must carry
 * Access-Control-Allow-Private-Network: true. */
#define CORS_MODE_CORS 0
#define CORS_MODE_NOCORS 1
#define CORS_MODE_SAMEORIGIN 2
#define CORS_CRED_SAMEORIGIN 0
#define CORS_CRED_OMIT 1
#define CORS_CRED_INCLUDE 2

static int cors_lower(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}
/* origin of an http(s) URL: scheme://authority,
   lowercased, default port stripped; "null" for
   anything else (an opaque origin) */
static void cors_origin_of(const char *url, char *out,
                           int cap)
{
    const char *p = url, *auth;
    int n = 0, https = 0, alen;
    if (cap <= 0)
        return;
    out[0] = 0;
    /* ORIGIN-S1: blob: carries the creator origin */
    if (url && (url[0] == 'b' || url[0] == 'B') &&
        (url[1] == 'l' || url[1] == 'L') &&
        (url[2] == 'o' || url[2] == 'O') &&
        (url[3] == 'b' || url[3] == 'B') &&
        url[4] == ':') {
        cors_origin_of(url + 5, out, cap);
        return;
    }
    while (p[n] && p[n] != ':' && n < 8)
        n++;
    if (p[n] != ':' || p[n + 1] != '/' || p[n + 2] != '/' ||
        !(n == 4 || n == 5)) {
        js_scopy(out, "null", cap);
        return;
    }
    {
        char sch[8];
        int i;
        for (i = 0; i < n; i++)
            sch[i] = (char)cors_lower(p[i]);
        sch[n] = 0;
        if (strcmp(sch, "http") == 0)
            https = 0;
        else if (strcmp(sch, "https") == 0)
            https = 1;
        else {
            js_scopy(out, "null", cap);
            return;
        }
        auth = p + n + 3;
        alen = 0;
        while (auth[alen] && auth[alen] != '/' &&
               auth[alen] != '?' && auth[alen] != '#')
            alen++;
        /* strip userinfo */
        {
            int at = -1, i2;
            for (i2 = 0; i2 < alen; i2++)
                if (auth[i2] == '@')
                    at = i2;
            if (at >= 0) {
                auth += at + 1;
                alen -= at + 1;
            }
        }
        if (!https && alen > 3 &&
            auth[alen - 3] == ':' && auth[alen - 2] == '8' &&
            auth[alen - 1] == '0')
            alen -= 3;
        if (https && alen > 4 && auth[alen - 4] == ':' &&
            auth[alen - 3] == '4' && auth[alen - 2] == '4' &&
            auth[alen - 1] == '3')
            alen -= 4;
        if (alen <= 0 || n + 3 + alen >= cap) {
            js_scopy(out, "null", cap);
            return;
        }
        {
            int o = 0, i3;
            for (i3 = 0; i3 < n; i3++)
                out[o++] = sch[i3];
            out[o++] = ':';
            out[o++] = '/';
            out[o++] = '/';
            for (i3 = 0; i3 < alen; i3++)
                out[o++] = (char)cors_lower(auth[i3]);
            out[o] = 0;
        }
    }
}
static void cors_page_origin(char *out, int cap)
{
    cors_origin_of(g_js_url, out, cap);
}
/* 1 when url's origin differs from the page origin;
   a non-http(s) target is never gated (stated) */
static int cors_is_xo(const char *url,
                      const char *page_origin)
{
    char o[320];
    cors_origin_of(url, o, (int)sizeof o);
    if (strcmp(o, "null") == 0)
        return 0;
    return strcmp(o, page_origin) != 0;
}
static int cors_forbidden_req_hdr(const char *name)
{
    static const char *bad[] = {
        "accept-charset", "accept-encoding",
        "access-control-request-headers",
        "access-control-request-method",
        "access-control-request-private-network",
        "connection",
        "content-length", "cookie", "cookie2", "date",
        "dnt", "expect", "host", "keep-alive", "origin",
        "referer", "te", "trailer",
        "transfer-encoding", "upgrade", "via"
    };
    int i;
    if ((name[0] == 'p' || name[0] == 'P') &&
        (name[1] == 'r' || name[1] == 'R') &&
        (name[2] == 'o' || name[2] == 'O') &&
        (name[3] == 'x' || name[3] == 'X') &&
        (name[4] == 'y' || name[4] == 'Y') &&
        name[5] == '-')
        return 1; /* Proxy-* */
    if ((name[0] == 's' || name[0] == 'S') &&
        (name[1] == 'e' || name[1] == 'E') &&
        (name[2] == 'c' || name[2] == 'C') &&
        name[3] == '-')
        return 1; /* Sec-* */
    for (i = 0; i < (int)(sizeof bad / sizeof bad[0]); i++)
        if (js_hdr_ci_eq(name, bad[i]))
            return 1;
    return 0;
}
static void cors_strip_forbidden(struct js_headers *hh)
{
    int i = 0;
    if (!hh)
        return;
    while (i < hh->n) {
        if (cors_forbidden_req_hdr(hh->name[i]))
            js_hdr_delete(hh, hh->name[i]);
        else
            i++;
    }
}
/* a CORS-safelisted request-header value carries no
   forbidden bytes (controls, DEL, and the separator
   set) - the spec byte check, subset-exact */
static int cors_safe_val(const char *v)
{
    for (; *v; v++) {
        unsigned char c = (unsigned char)*v;
        if (c < 0x20 || c == 0x7f)
            return 0;
        if (c == '"' || c == '(' || c == ')' || c == ':' ||
            c == '<' || c == '>' || c == '?' || c == '@' ||
            c == '[' || c == '\\' || c == ']' || c == '^' ||
            c == '{' || c == '}' || c == 0x7f)
            return 0;
    }
    return 1;
}
static int cors_ct_simple(const char *ct)
{
    char ess[128];
    int n = 0;
    while (ct[n] && ct[n] != ';' && n < 127) {
        ess[n] = (char)cors_lower((unsigned char)ct[n]);
        n++;
    }
    while (n > 0 && (ess[n - 1] == ' ' || ess[n - 1] == '\t'))
        n--;
    ess[n] = 0;
    return strcmp(ess, "application/x-www-form-urlencoded") == 0 ||
           strcmp(ess, "multipart/form-data") == 0 ||
           strcmp(ess, "text/plain") == 0;
}
static int cors_range_simple(const char *v)
{
    /* single range: bytes=N- or bytes=N-M (stated) */
    int i = 6, digits = 0;
    if (!(cors_lower(v[0]) == 'b' && cors_lower(v[1]) == 'y' &&
          cors_lower(v[2]) == 't' && cors_lower(v[3]) == 'e' &&
          cors_lower(v[4]) == 's' && v[5] == '='))
        return 0;
    while (v[i] >= '0' && v[i] <= '9') {
        i++;
        digits++;
    }
    if (!digits || v[i] != '-')
        return 0;
    i++;
    while (v[i] >= '0' && v[i] <= '9')
        i++;
    return v[i] == 0;
}
static int cors_hdr_safelisted(const char *name,
                               const char *val)
{
    if (js_hdr_ci_eq(name, "accept") ||
        js_hdr_ci_eq(name, "accept-language") ||
        js_hdr_ci_eq(name, "content-language"))
        return cors_safe_val(val);
    if (js_hdr_ci_eq(name, "content-type"))
        return cors_ct_simple(val);
    if (js_hdr_ci_eq(name, "range"))
        return cors_range_simple(val);
    return 0;
}
static int cors_method_simple(const char *m)
{
    return strcmp(m, "GET") == 0 || strcmp(m, "HEAD") == 0 ||
           strcmp(m, "POST") == 0;
}
/* comma-separated header value contains token
   (case-insensitive, blanks trimmed) */
static int cors_list_has(const char *list, const char *tok)
{
    int tl = (int)strlen(tok);
    const char *p = list;
    if (!list)
        return 0;
    while (*p) {
        const char *e;
        int n, i, ok = 1;
        while (*p == ' ' || *p == '\t' || *p == ',')
            p++;
        e = p;
        while (*e && *e != ',')
            e++;
        n = (int)(e - p);
        while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t'))
            n--;
        if (n == tl) {
            for (i = 0; i < n; i++)
                if (cors_lower((unsigned char)p[i]) !=
                    cors_lower((unsigned char)tok[i]))
                    ok = 0;
            if (ok)
                return 1;
        }
        p = *e ? e + 1 : e;
    }
    return 0;
}
/* the CORS check on a response header block:
   Allow-Origin must be * (non-credentialed only) or
   the exact page origin; credentialed also needs
   Allow-Credentials: true */
static int cors_acao_ok(const char *hdrs, int hdlen,
                        int cred_include,
                        const char *page_origin)
{
    char acao[JS_HDR_VAL_MAX], acac[64];
    int n;
    if (!hdrs)
        return 0;
    n = js_hdr_raw_find(hdrs, hdlen,
                        "access-control-allow-origin",
                        acao, (int)sizeof acao);
    if (n < 0)
        return 0;
    if (strcmp(acao, "*") == 0) {
        if (cred_include)
            return 0;
    } else if (strcmp(acao, page_origin) != 0) {
        return 0;
    }
    if (cred_include) {
        n = js_hdr_raw_find(
            hdrs, hdlen,
            "access-control-allow-credentials", acac,
            (int)sizeof acac);
        if (n < 0 || !js_hdr_ci_eq(acac, "true"))
            return 0;
    }
    return 1;
}
/* preflight cache: origin + URL + credentials keyed */
#define CORS_CACHE_MAX 16
struct cors_cache_ent {
    int used;
    int cred;
    int pna; /* PNA-S1: answer allowed private net */
    char origin[320];
    char url[JS_NET_URL_MAX];
    char methods[256];
    char headers[512];
    u64 expiry; /* host millis */
};
static struct cors_cache_ent g_cors_cache[CORS_CACHE_MAX];
static int cors_cache_covers(const char *origin,
                             const char *url, int cred,
                             const char *method,
                             const char *nonsafe,
                             int pna)
{
    int i;
    u64 now = js_host_millis();
    for (i = 0; i < CORS_CACHE_MAX; i++) {
        struct cors_cache_ent *e = &g_cors_cache[i];
        const char *p;
        if (!e->used || e->cred != cred ||
            (pna && !e->pna) ||
            strcmp(e->origin, origin) != 0 ||
            strcmp(e->url, url) != 0)
            continue;
        if (now > e->expiry) {
            e->used = 0;
            continue;
        }
        if (!cors_method_simple(method) &&
            !cors_list_has(e->methods, method) &&
            !(cred != CORS_CRED_INCLUDE &&
              cors_list_has(e->methods, "*")))
            return 0;
        p = nonsafe;
        while (*p) {
            char tok[JS_HDR_NAME_MAX];
            int n = 0;
            while (*p == ',' || *p == ' ')
                p++;
            while (*p && *p != ',' &&
                   n < JS_HDR_NAME_MAX - 1)
                tok[n++] = *p++;
            tok[n] = 0;
            if (!n)
                break;
            if (!cors_list_has(e->headers, tok) &&
                !(cred != CORS_CRED_INCLUDE &&
                  cors_list_has(e->headers, "*")))
                return 0;
        }
        return 1;
    }
    return 0;
}
static void cors_cache_store(const char *origin,
                             const char *url, int cred,
                             const char *methods,
                             const char *headers,
                             const char *hdrs, int hdlen,
                             int pna)
{
    char ma[64];
    long secs = 5;
    int i, slot = -1;
    u64 now = js_host_millis();
    if (hdrs &&
        js_hdr_raw_find(hdrs, hdlen,
                        "access-control-max-age", ma,
                        (int)sizeof ma) >= 0) {
        long v = 0;
        int any = 0;
        const char *p = ma;
        while (*p == ' ' || *p == '\t')
            p++;
        while (*p >= '0' && *p <= '9') {
            v = v * 10 + (*p - '0');
            if (v > 86400)
                v = 86400;
            p++;
            any = 1;
        }
        if (any)
            secs = v;
    }
    for (i = 0; i < CORS_CACHE_MAX; i++) {
        struct cors_cache_ent *e = &g_cors_cache[i];
        if (e->used && e->cred == cred &&
            strcmp(e->origin, origin) == 0 &&
            strcmp(e->url, url) == 0) {
            slot = i;
            break;
        }
        if (!e->used && slot < 0)
            slot = i;
    }
    if (slot < 0)
        slot = 0; /* full: evict the first (stated cap) */
    {
        struct cors_cache_ent *e = &g_cors_cache[slot];
        e->used = 1;
        e->cred = cred;
        e->pna = pna;
        js_scopy(e->origin, origin, (int)sizeof e->origin);
        js_scopy(e->url, url, (int)sizeof e->url);
        js_scopy(e->methods, methods ? methods : "",
                 (int)sizeof e->methods);
        js_scopy(e->headers, headers ? headers : "",
                 (int)sizeof e->headers);
        e->expiry = now + (u64)secs * 1000;
    }
}
/* is a response header script-visible on this record?
   Set-Cookie never; same-origin everything else;
   cross-origin the safelisted response headers plus
   Expose-Headers names (* non-credentialed only);
   opaque nothing */
static int cors_hdr_visible(struct js_net_req *r,
                            const char *name)
{
    static const char *safe[] = {
        "cache-control", "content-language",
        "content-length", "content-type", "expires",
        "last-modified", "pragma"
    };
    char aceh[JS_HDR_VAL_MAX];
    int i;
    if (js_hdr_ci_eq(name, "set-cookie") ||
        js_hdr_ci_eq(name, "set-cookie2"))
        return 0;
    if (r->cors_opaque)
        return 0;
    if (!r->cors_xo)
        return 1;
    for (i = 0; i < (int)(sizeof safe / sizeof safe[0]); i++)
        if (js_hdr_ci_eq(name, safe[i]))
            return 1;
    if (r->hdrs &&
        js_hdr_raw_find(r->hdrs, r->hdlen,
                        "access-control-expose-headers",
                        aceh, (int)sizeof aceh) >= 0) {
        if (cors_list_has(aceh, name))
            return 1;
        if (r->cred != CORS_CRED_INCLUDE &&
            cors_list_has(aceh, "*"))
            return 1;
    }
    return 0;
}
/* the enqueue plan, computed before the record is
   filled: strips forbidden headers from hh (and, for
   no-cors, every non-safelisted header), decides
   cross-origin / preflight / cookie suppression /
   Origin injection, and lists the non-safelisted
   header names (lowercase, comma-joined, sorted by
   insertion - the spec sorts; stated subset) */
struct cors_plan {
    int xo;
    int pna;
    int need_preflight;
    int suppress_cookies;
    int send_origin;
    char origin[320];
    char nonsafe[512];
};
static void cors_plan_make(struct cors_plan *pl,
                           const char *url,
                           const char *method,
                           struct js_headers *hh,
                           const char *ctype, int has_body,
                           int mode, int cred)
{
    int i, simple;
    memset(pl, 0, sizeof *pl);
    /* ORIGIN-S1: the fetching document's origin - a
       child frame fetches as itself (cross-origin
       child = its origin, opaque child = "null",
       which is cross-origin to every http(s) target
       and rides the Origin header as null) */
    iframe_current_origin(pl->origin,
                          (int)sizeof pl->origin);
    pl->xo = cors_is_xo(url, pl->origin);
    if (strcmp(pl->origin, "null") == 0) {
        char to[320];
        cors_origin_of(url, to, (int)sizeof to);
        pl->xo = strcmp(to, "null") != 0;
    }
    cors_strip_forbidden(hh);
    if (mode == CORS_MODE_NOCORS && hh) {
        i = 0;
        while (i < hh->n) {
            if (!cors_hdr_safelisted(hh->name[i],
                                     hh->val[i]))
                js_hdr_delete(hh, hh->name[i]);
            else
                i++;
        }
    }
    /* non-safelisted author headers; the effective
       Content-Type (explicit ctype wins on the wire,
       an author Content-Type header also rides) must
       be safelisted for a simple request */
    simple = cors_method_simple(method);
    if (hh) {
        for (i = 0; i < hh->n; i++) {
            if (cors_hdr_safelisted(hh->name[i],
                                    hh->val[i]))
                continue;
            simple = 0;
            {
                int cur = (int)strlen(pl->nonsafe);
                int k;
                if (cur > 0 && cur < 510) {
                    pl->nonsafe[cur++] = ',';
                    pl->nonsafe[cur] = 0;
                }
                for (k = 0; hh->name[i][k] && cur < 511;
                     k++)
                    pl->nonsafe[cur++] =
                        (char)cors_lower(
                            (unsigned char)hh->name[i][k]);
                pl->nonsafe[cur] = 0;
            }
        }
    }
    if (ctype && ctype[0] && !cors_ct_simple(ctype)) {
        simple = 0;
        if (!cors_list_has(pl->nonsafe, "content-type")) {
            int cur = (int)strlen(pl->nonsafe);
            const char *ct = "content-type";
            if (cur > 0 && cur < 510)
                pl->nonsafe[cur++] = ',';
            while (*ct && cur < 511)
                pl->nonsafe[cur++] = *ct++;
            pl->nonsafe[cur] = 0;
        }
    }
    if (has_body && !(ctype && ctype[0]) &&
        !(hh && js_hdr_get(hh, "content-type"))) {
        /* the builder's default Content-Type rides;
           urlencoded is safelisted, so still simple */
    }
    /* PNA-S1: a more-private target forces the
       preflight even for simple and no-cors requests
       (same-origin mode cross-origin already rejects
       before enqueue, and a same-origin target is by
       construction in the page's own space) */
    {
        char init_url[JS_NET_URL_MAX];
        fm_current_initiator(init_url,
                             (int)sizeof init_url);
        pl->pna = mode != CORS_MODE_SAMEORIGIN &&
                  pna_more_private(
                      init_url[0] ? init_url : g_js_url,
                      url);
    }
    pl->need_preflight = (pl->xo &&
                          mode == CORS_MODE_CORS &&
                          !simple) || pl->pna;
    if (pl->need_preflight &&
        cors_cache_covers(pl->origin, url, cred, method,
                          pl->nonsafe, pl->pna))
        pl->need_preflight = 0;
    pl->suppress_cookies =
        cred == CORS_CRED_OMIT ||
        (cred == CORS_CRED_SAMEORIGIN && pl->xo) ||
        /* COOPCOEP-S1: credentialless no-cors */
        (mode == CORS_MODE_NOCORS && pl->xo &&
         coop_credentialless());
    pl->send_origin =
        (pl->xo && mode != CORS_MODE_SAMEORIGIN) ||
        (!pl->xo && strcmp(method, "GET") != 0 &&
         strcmp(method, "HEAD") != 0);
}
/* prepend the Origin header to a serialized header
   block; -1 when it would not fit whole */
static int cors_prepend_origin(char *hdrtext, int cap,
                               const char *origin)
{
    char tmp[JS_HDR_TEXT_MAX];
    int n = snprintf(tmp, sizeof tmp, "Origin: %s\r\n%s",
                     origin, hdrtext);
    if (n < 0 || n >= cap)
        return -1;
    memcpy(hdrtext, tmp, (size_t)n + 1);
    return 0;
}
/* after the actual record is filled: when the plan
   needs a preflight, allocate the internal preflight
   record and hold the actual (state 4; the preflight
   waits in state 5 for the SW decision in
   js_sw_drain, which releases it to state 1).
   Returns 0, or -1 when no record slot is free. */
static int cors_enqueue(int idx, struct cors_plan *pl)
{
    struct js_net_req *r = &g_net_reqs[idx];
    int pi;
    struct js_net_req *pr;
    char mbuf[JS_NET_URL_MAX + 64];
    r->cors_xo = pl->xo;
    r->pna = pl->pna;
    js_scopy(r->cors_origin, pl->origin,
             (int)sizeof r->cors_origin);
    r->pre_idx = -1;
    r->act_idx = -1;
    if (!pl->need_preflight) {
        r->state = 1;
        return 0;
    }
    pi = js_net_alloc();
    if (pi < 0)
        return -1;
    pr = &g_net_reqs[pi];
    memset(pr, 0, sizeof *pr);
    pr->used = 1;
    pr->id = g_net_seq++;
    pr->kind = 2;
    pr->state = 5;
    pr->total = -1;
    pr->mode = CORS_MODE_CORS;
    pr->cred = CORS_CRED_OMIT;
    pr->cors_xo = 1;
    pr->pna = pl->pna;
    js_scopy(pr->fm_init, r->fm_init, JS_NET_URL_MAX);
    pr->fm_pol = r->fm_pol;
    pr->fm_no_ref = r->fm_no_ref;
    pr->pre_idx = -1;
    pr->act_idx = idx;
    js_scopy(pr->url, r->url, JS_NET_URL_MAX);
    js_scopy(pr->method, "OPTIONS",
             (int)sizeof pr->method);
    js_scopy(pr->cors_origin, pl->origin,
             (int)sizeof pr->cors_origin);
    snprintf(pr->hdrtext, sizeof pr->hdrtext,
             "Origin: %s\r\n"
             "Access-Control-Request-Method: %s\r\n%s%s%s%s",
             pl->origin, r->method,
             pl->nonsafe[0]
                 ? "Access-Control-Request-Headers: "
                 : "",
             pl->nonsafe,
             pl->nonsafe[0] ? "\r\n" : "",
             pl->pna ? "Access-Control-Request-"
                       "Private-Network: true\r\n"
                     : "");
    r->pre_idx = pi;
    r->state = 4;
    snprintf(mbuf, sizeof mbuf,
             "%s preflight url=%s method=%s",
             pl->pna ? "pna" : "cors", r->url,
             r->method);
    js_host_marker(mbuf);
    return 0;
}
/* kill a held actual request's preflight record
   (SW answered, abort, timeout): the engine job is
   cancelled when one is in flight */
static void cors_kill_preflight(struct js_net_req *r)
{
    if (r->pre_idx >= 0) {
        struct js_net_req *pr = &g_net_reqs[r->pre_idx];
        if (pr->used && pr->kind == 2 &&
            pr->state != 3) {
            if (pr->state == 2)
                js_host_net_cancel(pr->id);
            pr->state = 3;
        }
        r->pre_idx = -1;
    }
}



/* ----- FETCH-S2: body streams (ReadableStream subset) -----
 * A stream object is a view over a body source: a fetch
 * record (kind 0, bytes accumulate in the record as the
 * engine delivers chunks) or a Request (kind 1, the
 * stored body bytes). getReader() locks the body;
 * read() resolves {done, value:Uint8Array} slices as
 * bytes arrive - for a fetch record that is genuinely
 * as the transport delivers them (ui.c scans the raw
 * receive buffer each pump pass and hands over decoded
 * body bytes; nothing is buffered-then-sliced here).
 * cancel() ends the stream and, for a fetch record
 * still in flight, asks the engine to drop the job
 * (the js_tick drain, like abort). Disturbed/locked
 * rules follow the spec: text()/json()/arrayBuffer()
 * and getReader() disturb the body, a second disturb
 * rejects (or throws, for getReader/clone), and a
 * locked body cannot be disturbed at all. Stated
 * subset: no BYOB readers, no tee, no pipeTo/pipeThrough,
 * no underlying-source ReadableStream constructor (the
 * class exists so response.body has the right shape and
 * instanceof works), reader.closed is absent. */
struct js_request; /* below */
struct js_stream_src {
    int kind; /* 0 fetch record, 1 request */
    int idx;  /* record index (kind 0) */
    struct js_request *req; /* kind 1 */
};
static JSClassID g_stream_class_id, g_reader_class_id,
    g_req_class_id;

static JSValue js_u8_from(JSContext *ctx, const char *data,
                          int len)
{
    JSValue buf, ctor, arr, glob;
    buf = JS_NewArrayBufferCopy(ctx, (const uint8_t *)data,
                                (size_t)len);
    if (JS_IsException(buf))
        return buf;
    glob = JS_GetGlobalObject(ctx);
    ctor = JS_GetPropertyStr(ctx, glob, "Uint8Array");
    arr = JS_CallConstructor(ctx, ctor, 1, &buf);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, glob);
    JS_FreeValue(ctx, buf);
    return arr;
}
static JSValue js_type_error(JSContext *ctx,
                             const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, "TypeError"));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return e;
}
/* resolve/reject a stored promise capability pair,
   consuming the stored values */
static void js_pend_settle(JSValue *res, JSValue *rej,
                           int *has, JSValue val,
                           int is_reject)
{
    if (!*has) {
        JS_FreeValue(g_ctx, val);
        return;
    }
    *has = 0;
    JS_Call(g_ctx, is_reject ? *rej : *res, JS_UNDEFINED,
            1, &val);
    JS_FreeValue(g_ctx, val);
    JS_FreeValue(g_ctx, *res);
    JS_FreeValue(g_ctx, *rej);
}
/* build the value a disturbed-body consumer asked for
   (0 text, 1 json, 2 arrayBuffer) from a complete
   body; json parse failure yields an exception value
   the caller turns into a rejection */
static JSValue js_body_value(JSContext *ctx, int kind,
                             const char *data, int len)
{
    if (kind == 1)
        return JS_ParseJSON(ctx, data ? data : "",
                            (size_t)len, "<json>");
    if (kind == 2)
        return JS_NewArrayBufferCopy(
            ctx, (const uint8_t *)(data ? data : ""),
            (size_t)len);
    return JS_NewStringLen(ctx, data ? data : "",
                           (size_t)len);
}

static JSValue js_abort_error(JSContext *ctx);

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
struct js_request {
    char url[JS_NET_URL_MAX];
    char method[16];
    struct js_headers *hdrs; /* owned */
    char *body;              /* owned, NULL = no body */
    int blen;
    char ctype[160]; /* explicit body Content-Type */
    int disturbed;
    int locked;
    int rd_off;
    int cancelled;
    JSValue signal;
    int has_signal;
    JSValue hdr_obj; /* cached live Headers object */
    int has_hdr_obj;
    JSValue stream_obj;
    int has_stream;
    int mode; /* CORS-S1: CORS_MODE_* */
    int cred; /* CORS-S1: CORS_CRED_* */
    int tas;  /* PNA-S1: declared target space, 0=unknown */
    /* FETCHMETA-S1: initiator snapshot, effective
       policy, override (-1 none), referrer kind
       0 client / 1 empty / 2 explicit / 3 about:client */
    char fm_init[JS_NET_URL_MAX];
    int fm_pol;
    int fm_pol_ovr;
    int fm_ref_kind;
};
static JSValue js_stream_wrap(int kind, int idx,
                              struct js_request *q);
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
    if (i < 0 || g_net_reqs[i].cors_opaque)
        return JS_NewInt32(ctx, 0);
    return JS_NewInt32(ctx, g_net_reqs[i].status);
}
/* CORS-S1: Response.type - opaque (no-cors), cors
   (cross-origin, check passed), basic (same-origin) */
static JSValue js_resp_type_get(JSContext *ctx,
                                JSValueConst t)
{
    int i = js_resp_idx(ctx, t);
    if (i < 0)
        return JS_NewString(ctx, "basic");
    if (g_net_reqs[i].cors_opaque)
        return JS_NewString(ctx, "opaque");
    return JS_NewString(ctx, g_net_reqs[i].cors_xo
                                 ? "cors"
                                 : "basic");
}
/* CORS-S1: the reason phrase is not carried by the
   engine bridge - statusText is honestly "" */
static JSValue js_resp_statustext_get(JSContext *ctx,
                                      JSValueConst t)
{
    (void)t;
    return JS_NewString(ctx, "");
}
static JSValue js_resp_redirected_get(JSContext *ctx,
                                      JSValueConst t)
{
    int i = js_resp_idx(ctx, t);
    if (i < 0 || g_net_reqs[i].cors_opaque ||
        !g_net_reqs[i].final_url[0])
        return JS_NewBool(ctx, 0);
    return JS_NewBool(
        ctx, strcmp(g_net_reqs[i].final_url,
                    g_net_reqs[i].url) != 0);
}
static JSValue js_resp_ok_get(JSContext *ctx,
                              JSValueConst t)
{
    int i = js_resp_idx(ctx, t);
    if (i < 0)
        return JS_NewBool(ctx, 0);
    return JS_NewBool(
        ctx, !g_net_reqs[i].cors_opaque &&
                 g_net_reqs[i].status >= 200 &&
                 g_net_reqs[i].status < 300);
}
static JSValue js_resp_url_get(JSContext *ctx,
                               JSValueConst t)
{
    int i = js_resp_idx(ctx, t);
    if (i < 0 || g_net_reqs[i].cors_opaque)
        return JS_NewString(ctx, "");
    return JS_NewString(ctx, g_net_reqs[i].url);
}
/* FETCH-S1: Response.headers - a fresh Headers object
   parsed from the raw header block the engine handed
   over with the body (a new object per access; the
   entries are the response's, combined per the shared
   Headers rules). CORS-S1: entries the CORS filter
   hides (Set-Cookie always; cross-origin everything
   but the safelisted response headers and
   Expose-Headers names; opaque all) are removed. */
static JSValue js_resp_headers_get(JSContext *ctx,
                                   JSValueConst t)
{
    int i = js_resp_idx(ctx, t);
    struct js_headers *h = js_hdr_new();
    int k = 0;
    if (!h)
        return JS_NULL;
    if (i >= 0 && g_net_reqs[i].hdrs) {
        js_hdr_parse_raw(h, g_net_reqs[i].hdrs,
                         g_net_reqs[i].hdlen);
        while (k < h->n) {
            if (!cors_hdr_visible(&g_net_reqs[i],
                                  h->name[k]))
                js_hdr_delete(h, h->name[k]);
            else
                k++;
        }
    }
    return js_hdr_wrap(h);
}
/* FETCH-S2: consuming a Response body. The fetch
   promise resolves at the head, so text()/json()/
   arrayBuffer() may be called while the body is
   still streaming: the capability parks on the record
   and js_net_end wakes it with the whole body. A
   disturbed or locked body rejects with a TypeError
   (the spec's bodyUsed rule); a transport failure
   mid-body rejects with the network error. */
static JSValue js_resp_consume(JSContext *ctx, int i,
                               int kind)
{
    JSValue fns[2], prom;
    struct js_net_req *r;
    prom = JS_NewPromiseCapability(ctx, fns);
    if (JS_IsException(prom))
        return prom;
    if (i < 0) {
        JSValue e = js_net_error(ctx, "no body");
        JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
        JS_FreeValue(ctx, e);
        goto out;
    }
    r = &g_net_reqs[i];
    if (r->cors_opaque) {
        /* CORS-S1: an opaque body is null; text() is
           "", arrayBuffer() empty, json() rejects on
           the empty parse - the spec shape */
        JSValue v = js_body_value(ctx, kind, "", 0);
        if (JS_IsException(v)) {
            JSValue e = JS_GetException(ctx);
            JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
            JS_FreeValue(ctx, e);
        } else {
            JS_Call(ctx, fns[0], JS_UNDEFINED, 1, &v);
            JS_FreeValue(ctx, v);
        }
        goto out;
    }
    if (r->disturbed || r->locked) {
        JSValue e = js_type_error(
            ctx, "Body has already been used");
        JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
        JS_FreeValue(ctx, e);
        goto out;
    }
    r->disturbed = 1;
    if (r->stream_err) {
        JSValue e = r->status == -2
                        ? js_abort_error(ctx)
                        : js_net_error(ctx,
                                       "network error");
        JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
        JS_FreeValue(ctx, e);
        goto out;
    }
    if (r->ended) {
        JSValue v = js_body_value(ctx, kind, r->resp,
                                  r->rlen);
        if (JS_IsException(v)) {
            JSValue e = JS_GetException(ctx);
            JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
            JS_FreeValue(ctx, e);
        } else {
            JS_Call(ctx, fns[0], JS_UNDEFINED, 1, &v);
            JS_FreeValue(ctx, v);
        }
        goto out;
    }
    r->bd_resolve = fns[0];
    r->bd_reject = fns[1];
    r->has_bd_pend = 1;
    r->bd_kind = kind;
    return prom;
out:
    JS_FreeValue(ctx, fns[0]);
    JS_FreeValue(ctx, fns[1]);
    return prom;
}
static JSValue js_resp_text(JSContext *ctx,
                            JSValueConst t, int argc,
                            JSValueConst *argv)
{
    (void)argc;
    (void)argv;
    return js_resp_consume(ctx, js_resp_idx(ctx, t), 0);
}
static JSValue js_resp_json(JSContext *ctx,
                            JSValueConst t, int argc,
                            JSValueConst *argv)
{
    (void)argc;
    (void)argv;
    return js_resp_consume(ctx, js_resp_idx(ctx, t), 1);
}
static JSValue js_resp_arraybuf(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    (void)argc;
    (void)argv;
    return js_resp_consume(ctx, js_resp_idx(ctx, t), 2);
}
/* FETCH-S2: response.body - the stream over the
   accumulating record (null for null-body statuses);
   the same object on every access */
static JSValue js_resp_body_get(JSContext *ctx,
                                JSValueConst t)
{
    int i = js_resp_idx(ctx, t);
    struct js_net_req *r;
    if (i < 0)
        return JS_NULL;
    r = &g_net_reqs[i];
    if (r->cors_opaque || r->status == 204 ||
        r->status == 304)
        return JS_NULL;
    if (!r->has_stream) {
        r->stream_obj = js_stream_wrap(0, i, 0);
        r->has_stream = 1;
    }
    return JS_DupValue(ctx, r->stream_obj);
}
static JSValue js_resp_bodyused_get(JSContext *ctx,
                                    JSValueConst t)
{
    int i = js_resp_idx(ctx, t);
    return JS_NewBool(ctx,
                      i >= 0 ? g_net_reqs[i].disturbed
                             : 0);
}
/* FETCH-S2: clone() of a completed, undisturbed
   response - a detached record slot holding copies.
   Cloning mid-stream (the spec's tee) is not
   implemented and throws, stated; a disturbed body
   throws as in browsers. */
static JSValue js_resp_clone(JSContext *ctx,
                             JSValueConst t, int argc,
                             JSValueConst *argv)
{
    int i = js_resp_idx(ctx, t), n;
    struct js_net_req *r, *nr;
    (void)argc;
    (void)argv;
    if (i < 0)
        return JS_ThrowTypeError(ctx, "not a Response");
    r = &g_net_reqs[i];
    if (r->disturbed || r->locked)
        return JS_ThrowTypeError(
            ctx, "Cannot clone a disturbed body");
    if (!r->ended)
        return JS_ThrowTypeError(
            ctx, "Cannot clone a streaming body");
    n = js_net_alloc();
    if (n < 0)
        return JS_ThrowTypeError(
            ctx, "too many requests in flight");
    nr = &g_net_reqs[n];
    memset(nr, 0, sizeof *nr);
    nr->used = 1;
    nr->id = g_net_seq++;
    nr->kind = 0;
    nr->state = 3;
    nr->head_done = 1;
    nr->ended = 1;
    nr->stream_err = r->stream_err;
    nr->status = r->status;
    nr->total = r->total;
    js_scopy(nr->url, r->url, JS_NET_URL_MAX);
    js_scopy(nr->method, r->method,
             (int)sizeof nr->method);
    nr->mode = r->mode;
    nr->cred = r->cred;
    nr->cors_xo = r->cors_xo;
    nr->cors_opaque = r->cors_opaque;
    nr->pre_idx = -1;
    nr->act_idx = -1;
    js_scopy(nr->cors_origin, r->cors_origin,
             (int)sizeof nr->cors_origin);
    js_scopy(nr->final_url, r->final_url,
             JS_NET_URL_MAX);
    if (r->resp) {
        nr->resp = (char *)malloc((size_t)r->rlen + 1);
        if (nr->resp) {
            memcpy(nr->resp, r->resp,
                   (size_t)r->rlen + 1);
            nr->rlen = r->rlen;
            nr->rcap = r->rlen + 1;
        }
    }
    if (r->hdrs) {
        nr->hdrs = (char *)malloc((size_t)r->hdlen + 1);
        if (nr->hdrs) {
            memcpy(nr->hdrs, r->hdrs,
                   (size_t)r->hdlen + 1);
            nr->hdlen = r->hdlen;
        }
    }
    return js_resp_wrap(n);
}
static const JSCFunctionListEntry js_resp_proto_funcs[] = {
    JS_CGETSET_DEF("status", js_resp_status_get,
                   js_noop_set),
    JS_CGETSET_DEF("type", js_resp_type_get,
                   js_noop_set),
    JS_CGETSET_DEF("statusText",
                   js_resp_statustext_get, js_noop_set),
    JS_CGETSET_DEF("redirected",
                   js_resp_redirected_get, js_noop_set),
    JS_CGETSET_DEF("ok", js_resp_ok_get, js_noop_set),
    JS_CGETSET_DEF("url", js_resp_url_get, js_noop_set),
    JS_CGETSET_DEF("headers", js_resp_headers_get,
                   js_noop_set),
    JS_CGETSET_DEF("body", js_resp_body_get,
                   js_noop_set),
    JS_CGETSET_DEF("bodyUsed", js_resp_bodyused_get,
                   js_noop_set),
    JS_CFUNC_DEF("text", 0, js_resp_text),
    JS_CFUNC_DEF("json", 0, js_resp_json),
    JS_CFUNC_DEF("arrayBuffer", 0, js_resp_arraybuf),
    JS_CFUNC_DEF("clone", 0, js_resp_clone),
};

/* ----- fetch ----- */
/* FETCH-S1: an AbortError-shaped rejection value */
static JSValue js_abort_error(JSContext *ctx)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, "AbortError"));
    JS_SetPropertyStr(
        ctx, e, "message",
        JS_NewString(ctx, "The operation was aborted"));
    return e;
}

/* FETCH-S1: validate a method token and normalize the
   standard methods to upper case (the spec rule);
   custom tokens keep their case. -1 on a bad token or
   a forbidden method (CONNECT / TRACE / TRACK) */
static int js_method_norm(const char *ms, char *out,
                          int cap)
{
    static const char *std[] = {
        "GET", "POST", "PUT", "DELETE", "HEAD",
        "OPTIONS", "PATCH"
    };
    int i, n = (int)strlen(ms);
    if (n == 0 || n >= cap)
        return -1;
    for (i = 0; i < n; i++) {
        char c = ms[i];
        if (!((c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' ||
              c == '_' || c == '.' || c == '!' ||
              c == '~' || c == '*' || c == '\'' ||
              c == '+'))
            return -1;
    }
    for (i = 0; i < (int)(sizeof std / sizeof std[0]);
         i++) {
        const char *a = ms, *b = std[i];
        while (*a && *b) {
            char ca = *a, cb = *b;
            if (ca >= 'a' && ca <= 'z')
                ca = (char)(ca - 32);
            if (ca != cb)
                break;
            a++;
            b++;
        }
        if (!*a && !*b) {
            js_scopy(out, std[i], cap);
            return 0;
        }
    }
    if (js_hdr_ci_eq(ms, "connect") ||
        js_hdr_ci_eq(ms, "trace") ||
        js_hdr_ci_eq(ms, "track"))
        return -1;
    js_scopy(out, ms, cap);
    return 0;
}

/* ----- FETCH-S2: stream + reader objects ----- */
struct js_stream_obj {
    int kind; /* 0 fetch record, 1 request */
    int idx;
    struct js_request *req;
    JSValue owner; /* keeps a Request alive (kind 1) */
    int has_owner;
};
static void js_stream_finalizer(JSRuntime *rt,
                                JSValue val)
{
    struct js_stream_obj *s =
        (struct js_stream_obj *)JS_GetOpaque(
            val, g_stream_class_id);
    (void)rt;
    if (!s)
        return;
    if (s->has_owner)
        JS_FreeValue(g_ctx, s->owner);
    free(s);
}
static void js_reader_finalizer(JSRuntime *rt,
                                JSValue val)
{
    struct js_stream_obj *s =
        (struct js_stream_obj *)JS_GetOpaque(
            val, g_reader_class_id);
    (void)rt;
    if (!s)
        return;
    if (s->has_owner)
        JS_FreeValue(g_ctx, s->owner);
    free(s);
}
static JSValue js_stream_wrap2(int kind, int idx,
                               struct js_request *q,
                               JSValueConst owner)
{
    struct js_stream_obj *s =
        (struct js_stream_obj *)calloc(1, sizeof *s);
    JSValue o;
    if (!s)
        return JS_ThrowOutOfMemory(g_ctx);
    s->kind = kind;
    s->idx = idx;
    s->req = q;
    if (kind == 1) {
        s->owner = JS_DupValue(g_ctx, owner);
        s->has_owner = 1;
    }
    o = JS_NewObjectClass(g_ctx, g_stream_class_id);
    if (JS_IsException(o)) {
        if (s->has_owner)
            JS_FreeValue(g_ctx, s->owner);
        free(s);
        return o;
    }
    JS_SetOpaque(o, s);
    return o;
}
static JSValue js_stream_wrap(int kind, int idx,
                              struct js_request *q)
{
    return js_stream_wrap2(kind, idx, q, JS_UNDEFINED);
}
static JSValue js_reader_wrap2(struct js_stream_obj *src)
{
    struct js_stream_obj *s =
        (struct js_stream_obj *)calloc(1, sizeof *s);
    JSValue o;
    if (!s)
        return JS_ThrowOutOfMemory(g_ctx);
    *s = *src;
    if (s->has_owner)
        s->owner = JS_DupValue(g_ctx, src->owner);
    o = JS_NewObjectClass(g_ctx, g_reader_class_id);
    if (JS_IsException(o)) {
        if (s->has_owner)
            JS_FreeValue(g_ctx, s->owner);
        free(s);
        return o;
    }
    JS_SetOpaque(o, s);
    return o;
}
static int *js_src_locked(struct js_stream_obj *s)
{
    if (s->kind == 1)
        return &s->req->locked;
    return &g_net_reqs[s->idx].locked;
}
static int *js_src_disturbed(struct js_stream_obj *s)
{
    if (s->kind == 1)
        return &s->req->disturbed;
    return &g_net_reqs[s->idx].disturbed;
}
static JSValue js_stream_locked_get(JSContext *ctx,
                                    JSValueConst t)
{
    struct js_stream_obj *s =
        (struct js_stream_obj *)JS_GetOpaque(
            t, g_stream_class_id);
    if (!s)
        return JS_NewBool(ctx, 0);
    return JS_NewBool(ctx, *js_src_locked(s));
}
static JSValue js_stream_get_reader(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    struct js_stream_obj *s =
        (struct js_stream_obj *)JS_GetOpaque(
            t, g_stream_class_id);
    (void)argc;
    (void)argv;
    if (!s)
        return JS_ThrowTypeError(ctx, "not a stream");
    if (*js_src_locked(s))
        return JS_ThrowTypeError(
            ctx, "ReadableStream is locked");
    if (*js_src_disturbed(s))
        return JS_ThrowTypeError(
            ctx, "Body has already been used");
    *js_src_locked(s) = 1;
    *js_src_disturbed(s) = 1;
    return js_reader_wrap2(s);
}
static const JSCFunctionListEntry
    js_stream_proto_funcs[] = {
        JS_CGETSET_DEF("locked", js_stream_locked_get,
                       js_noop_set),
        JS_CFUNC_DEF("getReader", 0,
                     js_stream_get_reader),
    };

/* one read() result object {done, value} */
static JSValue js_read_result(JSContext *ctx, int done,
                              const char *data, int len)
{
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "done",
                      JS_NewBool(ctx, done));
    if (done)
        JS_SetPropertyStr(ctx, o, "value", JS_UNDEFINED);
    else
        JS_SetPropertyStr(ctx, o, "value",
                          js_u8_from(ctx, data, len));
    return o;
}
#define JS_STREAM_CHUNK_MAX 16384
static JSValue js_reader_read(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    struct js_stream_obj *s =
        (struct js_stream_obj *)JS_GetOpaque(
            t, g_reader_class_id);
    JSValue fns[2], prom;
    (void)argc;
    (void)argv;
    prom = JS_NewPromiseCapability(ctx, fns);
    if (JS_IsException(prom))
        return prom;
    if (!s || !*js_src_locked(s)) {
        JSValue e = js_type_error(
            ctx, "Reader is not locked to a stream");
        JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
        JS_FreeValue(ctx, e);
        goto out;
    }
    if (s->kind == 1) {
        struct js_request *q = s->req;
        if (q->cancelled || q->rd_off >= q->blen) {
            JSValue v = js_read_result(ctx, 1, 0, 0);
            JS_Call(ctx, fns[0], JS_UNDEFINED, 1, &v);
            JS_FreeValue(ctx, v);
        } else {
            int n = q->blen - q->rd_off;
            JSValue v;
            if (n > JS_STREAM_CHUNK_MAX)
                n = JS_STREAM_CHUNK_MAX;
            v = js_read_result(ctx, 0, q->body + q->rd_off,
                               n);
            q->rd_off += n;
            JS_Call(ctx, fns[0], JS_UNDEFINED, 1, &v);
            JS_FreeValue(ctx, v);
        }
        goto out;
    }
    {
        struct js_net_req *r = &g_net_reqs[s->idx];
        if (r->cancelled) {
            JSValue v = js_read_result(ctx, 1, 0, 0);
            JS_Call(ctx, fns[0], JS_UNDEFINED, 1, &v);
            JS_FreeValue(ctx, v);
        } else if (r->rd_off < r->rlen) {
            int n = r->rlen - r->rd_off;
            JSValue v;
            if (n > JS_STREAM_CHUNK_MAX)
                n = JS_STREAM_CHUNK_MAX;
            v = js_read_result(ctx, 0,
                               r->resp + r->rd_off, n);
            r->rd_off += n;
            JS_Call(ctx, fns[0], JS_UNDEFINED, 1, &v);
            JS_FreeValue(ctx, v);
        } else if (r->stream_err) {
            JSValue e = r->status == -2
                            ? js_abort_error(ctx)
                            : js_net_error(
                                  ctx, "network error");
            JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
            JS_FreeValue(ctx, e);
        } else if (r->ended) {
            JSValue v = js_read_result(ctx, 1, 0, 0);
            JS_Call(ctx, fns[0], JS_UNDEFINED, 1, &v);
            JS_FreeValue(ctx, v);
        } else if (r->has_rd_pend) {
            JSValue e = js_type_error(
                ctx, "A read is already pending");
            JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
            JS_FreeValue(ctx, e);
        } else {
            /* park the capability; js_net_chunk /
               js_net_end wakes it as bytes land */
            r->rd_resolve = fns[0];
            r->rd_reject = fns[1];
            r->has_rd_pend = 1;
            return prom;
        }
    }
out:
    JS_FreeValue(ctx, fns[0]);
    JS_FreeValue(ctx, fns[1]);
    return prom;
}
static JSValue js_reader_cancel(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    struct js_stream_obj *s =
        (struct js_stream_obj *)JS_GetOpaque(
            t, g_reader_class_id);
    JSValue fns[2], prom;
    (void)argc;
    (void)argv;
    prom = JS_NewPromiseCapability(ctx, fns);
    if (JS_IsException(prom))
        return prom;
    if (s && *js_src_locked(s)) {
        if (s->kind == 1) {
            s->req->cancelled = 1;
        } else {
            struct js_net_req *r = &g_net_reqs[s->idx];
            if (!r->ended && !r->cancelled) {
                r->cancelled = 1;
                /* the engine job is dropped by the
                   js_tick drain (host context), the
                   same discipline as abort() */
                r->cancel_pending = 1;
                js_host_marker("stream cancel");
            }
            if (r->has_rd_pend) {
                JSValue v = js_read_result(ctx, 1, 0, 0);
                js_pend_settle(&r->rd_resolve,
                               &r->rd_reject,
                               &r->has_rd_pend, v, 0);
            }
        }
    }
    {
        JSValue u = JS_UNDEFINED;
        JS_Call(ctx, fns[0], JS_UNDEFINED, 1, &u);
    }
    JS_FreeValue(ctx, fns[0]);
    JS_FreeValue(ctx, fns[1]);
    return prom;
}
static JSValue js_reader_release(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    struct js_stream_obj *s =
        (struct js_stream_obj *)JS_GetOpaque(
            t, g_reader_class_id);
    (void)argc;
    (void)argv;
    if (s && *js_src_locked(s)) {
        /* a pending read rejects, per spec */
        if (s->kind == 0) {
            struct js_net_req *r = &g_net_reqs[s->idx];
            if (r->has_rd_pend) {
                JSValue e = js_type_error(
                    ctx, "Reader was released");
                js_pend_settle(&r->rd_resolve,
                               &r->rd_reject,
                               &r->has_rd_pend, e, 1);
            }
        }
        *js_src_locked(s) = 0;
    }
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry
    js_reader_proto_funcs[] = {
        JS_CFUNC_DEF("read", 0, js_reader_read),
        JS_CFUNC_DEF("cancel", 0, js_reader_cancel),
        JS_CFUNC_DEF("releaseLock", 0, js_reader_release),
    };

/* wake a parked reader / body consumer after new
   bytes or the end landed (JS burst context) */
static void js_net_wake(struct js_net_req *r)
{
    if (r->has_rd_pend) {
        if (r->cancelled) {
            JSValue v = js_read_result(g_ctx, 1, 0, 0);
            js_pend_settle(&r->rd_resolve, &r->rd_reject,
                           &r->has_rd_pend, v, 0);
        } else if (r->rd_off < r->rlen) {
            int n = r->rlen - r->rd_off;
            JSValue v;
            if (n > JS_STREAM_CHUNK_MAX)
                n = JS_STREAM_CHUNK_MAX;
            v = js_read_result(g_ctx, 0,
                               r->resp + r->rd_off, n);
            r->rd_off += n;
            js_pend_settle(&r->rd_resolve, &r->rd_reject,
                           &r->has_rd_pend, v, 0);
        } else if (r->stream_err) {
            JSValue e = r->status == -2
                            ? js_abort_error(g_ctx)
                            : js_net_error(
                                  g_ctx, "network error");
            js_pend_settle(&r->rd_resolve, &r->rd_reject,
                           &r->has_rd_pend, e, 1);
        } else if (r->ended) {
            JSValue v = js_read_result(g_ctx, 1, 0, 0);
            js_pend_settle(&r->rd_resolve, &r->rd_reject,
                           &r->has_rd_pend, v, 0);
        }
    }
    if (r->has_bd_pend && (r->ended || r->stream_err)) {
        if (r->stream_err) {
            JSValue e = r->status == -2
                            ? js_abort_error(g_ctx)
                            : js_net_error(
                                  g_ctx, "network error");
            js_pend_settle(&r->bd_resolve, &r->bd_reject,
                           &r->has_bd_pend, e, 1);
        } else {
            JSValue v = js_body_value(g_ctx, r->bd_kind,
                                      r->resp, r->rlen);
            if (JS_IsException(v)) {
                JSValue e = JS_GetException(g_ctx);
                js_pend_settle(&r->bd_resolve,
                               &r->bd_reject,
                               &r->has_bd_pend, e, 1);
            } else
                js_pend_settle(&r->bd_resolve,
                               &r->bd_reject,
                               &r->has_bd_pend, v, 0);
        }
    }
}

/* ----- FETCH-S2: Request -----
 * new Request(url[, init]) / new Request(request[, init]).
 * Properties: url, method, headers (a live Headers
 * object over the request's own table - mutations
 * write through and ride the fetch), body (a stream
 * over the stored bytes, or null), bodyUsed, signal.
 * text()/json()/arrayBuffer() consume the stored body;
 * clone() deep-copies it (the two bodies then disturb
 * independently - the spec's tee, exact here because
 * the body is stored bytes). fetch(request) disturbs
 * the request's body; a disturbed request rejects.
 * Stated subset: init honours method/headers/body/
 * signal (mode/credentials land in CORS-S1 below;
 * cache/redirect are still accepted and ignored -
 * every request rides the browser's redirect walk);
 * GET/HEAD with a body and forbidden
 * methods throw TypeError from the constructor, as in
 * browsers; the body cap is the engine's
 * JS_NET_BODY_MAX, exceeded loudly, never truncated. */
static void js_req_free(struct js_request *q)
{
    if (!q)
        return;
    if (q->hdrs)
        js_hdr_free(q->hdrs);
    free(q->body);
    if (q->has_signal)
        JS_FreeValue(g_ctx, q->signal);
    if (q->has_hdr_obj) {
        /* the live Headers object may outlive the
           Request in JS hands: hand it a private copy
           of the table before freeing ours */
        struct js_headers *cp = js_hdr_new();
        if (cp && q->hdrs) {
            int i;
            for (i = 0; i < q->hdrs->n; i++)
                js_hdr_append(cp, q->hdrs->name[i],
                              q->hdrs->val[i]);
            JS_SetOpaque(q->hdr_obj, cp);
        }
        JS_FreeValue(g_ctx, q->hdr_obj);
    }
    if (q->has_stream)
        JS_FreeValue(g_ctx, q->stream_obj);
    free(q);
}
static void js_req_finalizer(JSRuntime *rt, JSValue val)
{
    (void)rt;
    js_req_free((struct js_request *)JS_GetOpaque(
        val, g_req_class_id));
}
static struct js_request *js_req_self(JSValueConst t)
{
    return (struct js_request *)JS_GetOpaque(
        t, g_req_class_id);
}
/* a Headers object that borrows the table (finalizer
   must not free it): the borrowed flag rides in the
   table's spare entry count sign - see js_hdr_wrap_b */
static JSValue js_hdr_wrap_b(struct js_headers *h);


/* extract a request body value (string / FormData /
   ArrayBuffer / typed array / Blob) into out[cap];
   sets *blen, *has_body and ctype (explicit
   Content-Type, "" for the builder default). Returns
   0, or a static failure message. FormData overrides
   an explicit Content-Type header in hh (spec rule),
   exactly as FETCH-S1 did inline. */
static const char *js_body_extract(JSContext *ctx,
                                   JSValueConst bv,
                                   char *out, int cap,
                                   int *blen, int *has_body,
                                   char *ctype, int ccap,
                                   struct js_headers *hh)
{
    struct js_formdata *fd =
        (struct js_formdata *)JS_GetOpaque(bv,
                                           g_fd_class_id);
    struct js_blob *bl;
    *blen = 0;
    *has_body = 0;
    ctype[0] = 0;
    if (fd) {
        static unsigned fd_seq = 0;
        char bnd[64];
        int en;
        snprintf(bnd, sizeof bnd,
                 "----AlexPhoneFormBoundary%lx",
                 (unsigned long)(js_host_millis() &
                                 0xffffff) +
                     (fd_seq++ << 24));
        en = js_fd_encode(fd, bnd, out, cap);
        if (en < 0)
            return "form data too large";
        *blen = en;
        *has_body = 1;
        snprintf(ctype, (size_t)ccap,
                 "multipart/form-data; boundary=%s", bnd);
        if (hh)
            js_hdr_delete(hh, "Content-Type");
        return 0;
    }
    bl = (struct js_blob *)JS_GetOpaque(bv,
                                        g_blob_class_id);
    if (bl) {
        if (bl->len > (size_t)(cap - 1))
            return "body too large";
        memcpy(out, bl->data, bl->len);
        out[bl->len] = 0;
        *blen = (int)bl->len;
        *has_body = 1;
        js_scopy(ctype,
                 bl->type[0] ? bl->type
                             : "application/octet-stream",
                 ccap);
        return 0;
    }
    {
        size_t alen = 0;
        uint8_t *ap = JS_GetArrayBuffer(ctx, &alen, bv);
        if (ap) {
            if (alen > (size_t)(cap - 1))
                return "body too large";
            memcpy(out, ap, alen);
            out[alen] = 0;
            *blen = (int)alen;
            *has_body = 1;
            js_scopy(ctype, "application/octet-stream",
                     ccap);
            return 0;
        }
        if (JS_IsException(JS_GetException(ctx))) {
            JSValue e = JS_GetException(ctx);
            JS_FreeValue(ctx, e);
        }
    }
    {
        JSValue buf = JS_GetTypedArrayBuffer(ctx, bv, 0,
                                             0, 0);
        if (!JS_IsException(buf)) {
            size_t alen = 0;
            uint8_t *ap =
                JS_GetArrayBuffer(ctx, &alen, buf);
            JS_FreeValue(ctx, buf);
            if (ap) {
                if (alen > (size_t)(cap - 1))
                    return "body too large";
                memcpy(out, ap, alen);
                out[alen] = 0;
                *blen = (int)alen;
                *has_body = 1;
                js_scopy(ctype,
                         "application/octet-stream",
                         ccap);
                return 0;
            }
        } else {
            JSValue e = JS_GetException(ctx);
            JS_FreeValue(ctx, e);
        }
    }
    {
        const char *bs = JS_ToCString(ctx, bv);
        size_t n;
        if (!bs) {
            JSValue e = JS_GetException(ctx);
            JS_FreeValue(ctx, e);
            return "bad body";
        }
        n = strlen(bs);
        if (n > (size_t)(cap - 1)) {
            JS_FreeCString(ctx, bs);
            return "body too large";
        }
        memcpy(out, bs, n + 1);
        *blen = (int)n;
        *has_body = 1;
        JS_FreeCString(ctx, bs);
        return 0;
    }
}

/* consume a stored body (Request): disturbed/locked
   rules, then an already-resolved promise (the bytes
   are in hand) */
static JSValue js_req_consume(JSContext *ctx,
                              struct js_request *q,
                              int kind)
{
    JSValue fns[2], prom, v;
    prom = JS_NewPromiseCapability(ctx, fns);
    if (JS_IsException(prom))
        return prom;
    if (q->disturbed || q->locked) {
        JSValue e = js_type_error(
            ctx, "Body has already been used");
        JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
        JS_FreeValue(ctx, e);
    } else {
        q->disturbed = 1;
        v = js_body_value(ctx, kind, q->body, q->blen);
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
static JSValue js_req_text(JSContext *ctx,
                           JSValueConst t, int argc,
                           JSValueConst *argv)
{
    struct js_request *q = js_req_self(t);
    (void)argc;
    (void)argv;
    if (!q)
        return JS_ThrowTypeError(ctx, "not a Request");
    return js_req_consume(ctx, q, 0);
}
static JSValue js_req_json(JSContext *ctx,
                           JSValueConst t, int argc,
                           JSValueConst *argv)
{
    struct js_request *q = js_req_self(t);
    (void)argc;
    (void)argv;
    if (!q)
        return JS_ThrowTypeError(ctx, "not a Request");
    return js_req_consume(ctx, q, 1);
}
static JSValue js_req_arraybuf(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    struct js_request *q = js_req_self(t);
    (void)argc;
    (void)argv;
    if (!q)
        return JS_ThrowTypeError(ctx, "not a Request");
    return js_req_consume(ctx, q, 2);
}
static JSValue js_req_url_get(JSContext *ctx,
                              JSValueConst t)
{
    struct js_request *q = js_req_self(t);
    return JS_NewString(ctx, q ? q->url : "");
}
static JSValue js_req_method_get(JSContext *ctx,
                                 JSValueConst t)
{
    struct js_request *q = js_req_self(t);
    return JS_NewString(ctx, q ? q->method : "GET");
}
static JSValue js_req_headers_get(JSContext *ctx,
                                  JSValueConst t)
{
    struct js_request *q = js_req_self(t);
    if (!q)
        return JS_NULL;
    if (!q->has_hdr_obj) {
        q->hdr_obj = js_hdr_wrap_b(q->hdrs);
        q->has_hdr_obj = 1;
    }
    return JS_DupValue(ctx, q->hdr_obj);
}
static JSValue js_req_body_get(JSContext *ctx,
                               JSValueConst t)
{
    struct js_request *q = js_req_self(t);
    if (!q || !q->body)
        return JS_NULL;
    if (!q->has_stream) {
        q->stream_obj = js_stream_wrap2(1, -1, q, t);
        q->has_stream = 1;
    }
    return JS_DupValue(ctx, q->stream_obj);
}
static JSValue js_req_bodyused_get(JSContext *ctx,
                                   JSValueConst t)
{
    struct js_request *q = js_req_self(t);
    return JS_NewBool(ctx, q ? q->disturbed : 0);
}
static JSValue js_req_mode_get(JSContext *ctx,
                               JSValueConst t)
{
    struct js_request *q = js_req_self(t);
    return JS_NewString(
        ctx, !q ? "cors"
                : q->mode == CORS_MODE_NOCORS
                      ? "no-cors"
                      : q->mode == CORS_MODE_SAMEORIGIN
                            ? "same-origin"
                            : "cors");
}
static JSValue js_req_cred_get(JSContext *ctx,
                               JSValueConst t)
{
    struct js_request *q = js_req_self(t);
    return JS_NewString(
        ctx, !q ? "same-origin"
                : q->cred == CORS_CRED_OMIT
                      ? "omit"
                      : q->cred == CORS_CRED_INCLUDE
                            ? "include"
                            : "same-origin");
}
static JSValue js_req_tas_get(JSContext *ctx,
                              JSValueConst t)
{
    struct js_request *q = js_req_self(t);
    return JS_NewString(
        ctx, !q || !q->tas ? "unknown"
                           : pna_space_name(q->tas));
}
static JSValue js_req_signal_get(JSContext *ctx,
                                 JSValueConst t)
{
    struct js_request *q = js_req_self(t);
    if (!q || !q->has_signal)
        return JS_NULL;
    return JS_DupValue(ctx, q->signal);
}
static JSValue js_req_referrer_get(JSContext *ctx,
                                   JSValueConst t)
{
    struct js_request *q = js_req_self(t);
    if (!q || q->fm_ref_kind == 1)
        return JS_NewString(ctx, "");
    if (q->fm_ref_kind == 3)
        return JS_NewString(ctx, "about:client");
    return JS_NewString(ctx, q->fm_init);
}
static JSValue js_req_refpol_get(JSContext *ctx,
                                 JSValueConst t)
{
    struct js_request *q = js_req_self(t);
    if (!q || q->fm_pol_ovr < 0)
        return JS_NewString(ctx, "");
    return JS_NewString(ctx,
                        fm_policy_name(q->fm_pol_ovr));
}
static JSValue js_req_clone(JSContext *ctx,
                            JSValueConst t, int argc,
                            JSValueConst *argv)
{
    struct js_request *q = js_req_self(t), *nq;
    JSValue o;
    int i;
    (void)argc;
    (void)argv;
    if (!q)
        return JS_ThrowTypeError(ctx, "not a Request");
    if (q->disturbed || q->locked)
        return JS_ThrowTypeError(
            ctx, "Cannot clone a disturbed body");
    nq = (struct js_request *)calloc(1, sizeof *nq);
    if (!nq)
        return JS_ThrowOutOfMemory(ctx);
    js_scopy(nq->url, q->url, JS_NET_URL_MAX);
    js_scopy(nq->method, q->method,
             (int)sizeof nq->method);
    js_scopy(nq->ctype, q->ctype, (int)sizeof nq->ctype);
    nq->hdrs = js_hdr_new();
    if (nq->hdrs && q->hdrs)
        for (i = 0; i < q->hdrs->n; i++)
            js_hdr_append(nq->hdrs, q->hdrs->name[i],
                          q->hdrs->val[i]);
    if (q->body) {
        nq->body = (char *)malloc((size_t)q->blen + 1);
        if (!nq->body) {
            js_req_free(nq);
            return JS_ThrowOutOfMemory(ctx);
        }
        memcpy(nq->body, q->body, (size_t)q->blen + 1);
        nq->blen = q->blen;
    }
    if (q->has_signal) {
        nq->signal = JS_DupValue(ctx, q->signal);
        nq->has_signal = 1;
    }
    nq->mode = q->mode;
    nq->cred = q->cred;
    nq->tas = q->tas;
    js_scopy(nq->fm_init, q->fm_init, JS_NET_URL_MAX);
    nq->fm_pol = q->fm_pol;
    nq->fm_pol_ovr = q->fm_pol_ovr;
    nq->fm_ref_kind = q->fm_ref_kind;
    o = JS_NewObjectClass(ctx, g_req_class_id);
    if (JS_IsException(o)) {
        js_req_free(nq);
        return o;
    }
    JS_SetOpaque(o, nq);
    return o;
}
static const JSCFunctionListEntry js_req_proto_funcs[] = {
    JS_CGETSET_DEF("url", js_req_url_get, js_noop_set),
    JS_CGETSET_DEF("method", js_req_method_get,
                   js_noop_set),
    JS_CGETSET_DEF("headers", js_req_headers_get,
                   js_noop_set),
    JS_CGETSET_DEF("body", js_req_body_get, js_noop_set),
    JS_CGETSET_DEF("bodyUsed", js_req_bodyused_get,
                   js_noop_set),
    JS_CGETSET_DEF("signal", js_req_signal_get,
                   js_noop_set),
    JS_CGETSET_DEF("mode", js_req_mode_get, js_noop_set),
    JS_CGETSET_DEF("credentials", js_req_cred_get,
                   js_noop_set),
    JS_CGETSET_DEF("targetAddressSpace", js_req_tas_get,
                   js_noop_set),
    JS_CGETSET_DEF("referrer", js_req_referrer_get,
                   js_noop_set),
    JS_CGETSET_DEF("referrerPolicy", js_req_refpol_get,
                   js_noop_set),
    JS_CFUNC_DEF("text", 0, js_req_text),
    JS_CFUNC_DEF("json", 0, js_req_json),
    JS_CFUNC_DEF("arrayBuffer", 0, js_req_arraybuf),
    JS_CFUNC_DEF("clone", 0, js_req_clone),
};

/* parse an init object onto (method, hh, body fields,
   signal): shared by the Request constructor and
   fetch(). Returns 0 or a static failure message;
   *fail_abort set when the signal is already aborted
   (fetch rejects with AbortError; the constructor
   accepts an aborted signal, as browsers do - the
   caller decides). */
struct js_init_out {
    char method[16];
    struct js_headers *hh; /* owned by caller */
    char body[JS_NET_BODY_MAX];
    int blen;
    int has_body;
    char ctype[160];
    JSValue signal;
    int has_signal;
    int mode; /* CORS-S1 */
    int cred;
    int tas; /* PNA-S1 */
    /* FETCHMETA-S1 */
    char fm_init[JS_NET_URL_MAX];
    int fm_pol;
    int fm_pol_ovr;
    int fm_ref_kind;
    int fm_set;
};
static const char *js_init_parse(JSContext *ctx,
                                 JSValueConst init,
                                 struct js_init_out *o,
                                 int *fail_abort)
{
    JSValue mv, hv, bv, sv, xv;
    *fail_abort = 0;
    if (!JS_IsObject(init))
        return 0;
    mv = JS_GetPropertyStr(ctx, init, "method");
    if (!JS_IsUndefined(mv) && !JS_IsNull(mv)) {
        const char *ms = JS_ToCString(ctx, mv);
        if (!ms ||
            js_method_norm(ms, o->method,
                           (int)sizeof o->method) != 0) {
            if (ms)
                JS_FreeCString(ctx, ms);
            JS_FreeValue(ctx, mv);
            return "bad method";
        }
        JS_FreeCString(ctx, ms);
    }
    JS_FreeValue(ctx, mv);
    hv = JS_GetPropertyStr(ctx, init, "headers");
    if (!JS_IsUndefined(hv) && !JS_IsNull(hv)) {
        struct js_headers *nh = js_hdr_new();
        if (!nh || js_hdr_fill(ctx, nh, hv) != 0) {
            if (nh)
                js_hdr_free(nh);
            JS_FreeValue(ctx, hv);
            return "bad headers";
        }
        if (o->hh)
            js_hdr_free(o->hh);
        o->hh = nh;
    }
    JS_FreeValue(ctx, hv);
    bv = JS_GetPropertyStr(ctx, init, "body");
    if (!JS_IsUndefined(bv) && !JS_IsNull(bv)) {
        const char *f = js_body_extract(
            ctx, bv, o->body, (int)sizeof o->body,
            &o->blen, &o->has_body, o->ctype,
            (int)sizeof o->ctype, o->hh);
        if (f) {
            JS_FreeValue(ctx, bv);
            return f;
        }
    }
    JS_FreeValue(ctx, bv);
    sv = JS_GetPropertyStr(ctx, init, "signal");
    if (JS_IsObject(sv) &&
        JS_GetOpaque(sv, g_sig_class_id)) {
        if (o->has_signal)
            JS_FreeValue(ctx, o->signal);
        o->signal = JS_DupValue(ctx, sv);
        o->has_signal = 1;
        if (js_signal_is_aborted(sv))
            *fail_abort = 1;
    }
    JS_FreeValue(ctx, sv);
    /* CORS-S1: mode / credentials enums; an unknown
       value is a TypeError, as in browsers */
    xv = JS_GetPropertyStr(ctx, init, "mode");
    if (!JS_IsUndefined(xv) && !JS_IsNull(xv)) {
        const char *ms = JS_ToCString(ctx, xv);
        if (!ms) {
            JS_FreeValue(ctx, xv);
            return "bad mode";
        }
        if (strcmp(ms, "cors") == 0)
            o->mode = CORS_MODE_CORS;
        else if (strcmp(ms, "no-cors") == 0)
            o->mode = CORS_MODE_NOCORS;
        else if (strcmp(ms, "same-origin") == 0)
            o->mode = CORS_MODE_SAMEORIGIN;
        else {
            JS_FreeCString(ctx, ms);
            JS_FreeValue(ctx, xv);
            return "bad mode";
        }
        JS_FreeCString(ctx, ms);
    }
    JS_FreeValue(ctx, xv);
    xv = JS_GetPropertyStr(ctx, init, "credentials");
    if (!JS_IsUndefined(xv) && !JS_IsNull(xv)) {
        const char *ms = JS_ToCString(ctx, xv);
        if (!ms) {
            JS_FreeValue(ctx, xv);
            return "bad credentials";
        }
        if (strcmp(ms, "same-origin") == 0)
            o->cred = CORS_CRED_SAMEORIGIN;
        else if (strcmp(ms, "omit") == 0)
            o->cred = CORS_CRED_OMIT;
        else if (strcmp(ms, "include") == 0)
            o->cred = CORS_CRED_INCLUDE;
        else {
            JS_FreeCString(ctx, ms);
            JS_FreeValue(ctx, xv);
            return "bad credentials";
        }
        JS_FreeCString(ctx, ms);
    }
    JS_FreeValue(ctx, xv);
    /* PNA-S1: targetAddressSpace enum */
    xv = JS_GetPropertyStr(ctx, init, "targetAddressSpace");
    if (!JS_IsUndefined(xv) && !JS_IsNull(xv)) {
        const char *ms = JS_ToCString(ctx, xv);
        if (!ms) {
            JS_FreeValue(ctx, xv);
            return "bad targetAddressSpace";
        }
        if (strcmp(ms, "unknown") == 0)
            o->tas = 0;
        else if (strcmp(ms, "public") == 0)
            o->tas = PNA_PUBLIC;
        else if (strcmp(ms, "private") == 0)
            o->tas = PNA_PRIVATE;
        else if (strcmp(ms, "local") == 0)
            o->tas = PNA_LOCAL;
        else {
            JS_FreeCString(ctx, ms);
            JS_FreeValue(ctx, xv);
            return "bad targetAddressSpace";
        }
        JS_FreeCString(ctx, ms);
    }
    JS_FreeValue(ctx, xv);
    /* FETCHMETA-S1: referrerPolicy enum; "" clears the
       override back to the document policy */
    xv = JS_GetPropertyStr(ctx, init, "referrerPolicy");
    if (!JS_IsUndefined(xv) && !JS_IsNull(xv)) {
        const char *ms = JS_ToCString(ctx, xv);
        if (!ms) {
            JS_FreeValue(ctx, xv);
            return "bad referrerPolicy";
        }
        if (!ms[0]) {
            o->fm_pol_ovr = -1;
            o->fm_pol = fm_current_policy();
        } else {
            int pol = fm_policy_parse(ms);
            if (pol < 0) {
                JS_FreeCString(ctx, ms);
                JS_FreeValue(ctx, xv);
                return "bad referrerPolicy";
            }
            o->fm_pol_ovr = pol;
            o->fm_pol = pol;
        }
        o->fm_set = 1;
        JS_FreeCString(ctx, ms);
    }
    JS_FreeValue(ctx, xv);
    /* FETCHMETA-S1: referrer - "" suppresses the
       Referer (site still computed from the client),
       "about:client" is the default initiator, any
       other value must resolve same-origin with the
       client (the spec TypeError otherwise) */
    xv = JS_GetPropertyStr(ctx, init, "referrer");
    if (!JS_IsUndefined(xv) && !JS_IsNull(xv)) {
        const char *ms = JS_ToCString(ctx, xv);
        if (!ms) {
            JS_FreeValue(ctx, xv);
            return "bad referrer";
        }
        if (!ms[0]) {
            o->fm_ref_kind = 1;
        } else if (strcmp(ms, "about:client") == 0) {
            o->fm_ref_kind = 3;
            fm_current_initiator(o->fm_init,
                                 JS_NET_URL_MAX);
        } else {
            char res[JS_NET_URL_MAX];
            char oo[320], co[320];
            if (js_host_resolve(ms, res,
                                (int)sizeof res) != 0) {
                JS_FreeCString(ctx, ms);
                JS_FreeValue(ctx, xv);
                return "bad referrer";
            }
            cors_origin_of(res, oo, (int)sizeof oo);
            fm_current_initiator(co, (int)sizeof co);
            {
                char io[320];
                cors_origin_of(co, io, (int)sizeof io);
                if (strcmp(oo, io) != 0) {
                    JS_FreeCString(ctx, ms);
                    JS_FreeValue(ctx, xv);
                    return "referrer must be same-origin";
                }
            }
            js_scopy(o->fm_init, res, JS_NET_URL_MAX);
            o->fm_ref_kind = 2;
        }
        o->fm_set = 1;
        JS_FreeCString(ctx, ms);
    }
    JS_FreeValue(ctx, xv);
    return 0;
}

/* FETCHMETA-S1: seed an init-out with the current
   document as initiator + its policy (callers then
   let js_init_parse override, or copy from a source
   Request) */
static void js_fm_seed(struct js_init_out *o)
{
    fm_current_initiator(o->fm_init, JS_NET_URL_MAX);
    o->fm_pol = fm_current_policy();
    o->fm_pol_ovr = -1;
    o->fm_ref_kind = 0;
    o->fm_set = 1;
}
static JSValue js_req_ctor(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    struct js_init_out o;
    struct js_request *q, *src = 0;
    char resolved[JS_NET_URL_MAX];
    const char *fail;
    int fail_abort = 0, i;
    JSValue obj;
    (void)this_val;
    memset(&o, 0, sizeof o);
    js_scopy(o.method, "GET", (int)sizeof o.method);
    js_fm_seed(&o);
    if (argc < 1)
        return JS_ThrowTypeError(
            ctx, "Request requires a URL");
    src = js_req_self(argv[0]);
    if (src) {
        if (src->disturbed || src->locked)
            return JS_ThrowTypeError(
                ctx, "Request body is disturbed");
        js_scopy(resolved, src->url, JS_NET_URL_MAX);
        js_scopy(o.method, src->method,
                 (int)sizeof o.method);
        o.hh = js_hdr_new();
        if (o.hh && src->hdrs)
            for (i = 0; i < src->hdrs->n; i++)
                js_hdr_append(o.hh, src->hdrs->name[i],
                              src->hdrs->val[i]);
        if (src->body) {
            memcpy(o.body, src->body,
                   (size_t)src->blen + 1);
            o.blen = src->blen;
            o.has_body = 1;
            js_scopy(o.ctype, src->ctype,
                     (int)sizeof o.ctype);
        }
        if (src->has_signal) {
            o.signal = JS_DupValue(ctx, src->signal);
            o.has_signal = 1;
        }
        o.mode = src->mode;
        o.cred = src->cred;
        o.tas = src->tas;
        js_scopy(o.fm_init, src->fm_init,
                 JS_NET_URL_MAX);
        o.fm_pol = src->fm_pol;
        o.fm_pol_ovr = src->fm_pol_ovr;
        o.fm_ref_kind = src->fm_ref_kind;
    } else {
        const char *u = JS_ToCString(ctx, argv[0]);
        if (!u ||
            js_resolve_current(u, resolved,
                            (int)sizeof resolved) != 0) {
            if (u)
                JS_FreeCString(ctx, u);
            return JS_ThrowTypeError(ctx,
                                     "Request: bad URL");
        }
        JS_FreeCString(ctx, u);
    }
    if (argc >= 2) {
        fail = js_init_parse(ctx, argv[1], &o,
                             &fail_abort);
        if (fail) {
            if (o.hh)
                js_hdr_free(o.hh);
            if (o.has_signal)
                JS_FreeValue(ctx, o.signal);
            return JS_ThrowTypeError(ctx, fail);
        }
    }
    if (o.has_body &&
        (strcmp(o.method, "GET") == 0 ||
         strcmp(o.method, "HEAD") == 0)) {
        if (o.hh)
            js_hdr_free(o.hh);
        if (o.has_signal)
            JS_FreeValue(ctx, o.signal);
        return JS_ThrowTypeError(
            ctx, "GET/HEAD cannot have a body");
    }
    if (o.mode == CORS_MODE_NOCORS &&
        !cors_method_simple(o.method)) {
        if (o.hh)
            js_hdr_free(o.hh);
        if (o.has_signal)
            JS_FreeValue(ctx, o.signal);
        return JS_ThrowTypeError(
            ctx, "no-cors method must be simple");
    }
    q = (struct js_request *)calloc(1, sizeof *q);
    if (!q) {
        if (o.hh)
            js_hdr_free(o.hh);
        if (o.has_signal)
            JS_FreeValue(ctx, o.signal);
        return JS_ThrowOutOfMemory(ctx);
    }
    js_scopy(q->url, resolved, JS_NET_URL_MAX);
    js_scopy(q->method, o.method, (int)sizeof q->method);
    js_scopy(q->ctype, o.ctype, (int)sizeof q->ctype);
    q->hdrs = o.hh ? o.hh : js_hdr_new();
    if (o.has_body) {
        q->body = (char *)malloc((size_t)o.blen + 1);
        if (!q->body) {
            js_req_free(q);
            if (o.has_signal)
                JS_FreeValue(ctx, o.signal);
            return JS_ThrowOutOfMemory(ctx);
        }
        memcpy(q->body, o.body, (size_t)o.blen + 1);
        q->blen = o.blen;
    }
    if (o.has_signal) {
        q->signal = o.signal;
        q->has_signal = 1;
    }
    q->mode = o.mode;
    q->cred = o.cred;
    q->tas = o.tas;
    js_scopy(q->fm_init, o.fm_init, JS_NET_URL_MAX);
    q->fm_pol = o.fm_pol;
    q->fm_pol_ovr = o.fm_pol_ovr;
    q->fm_ref_kind = o.fm_ref_kind;
    obj = JS_NewObjectClass(ctx, g_req_class_id);
    if (JS_IsException(obj)) {
        js_req_free(q);
        return obj;
    }
    JS_SetOpaque(obj, q);
    return obj;
}

static JSValue js_fetch_fn(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    JSValue fns[2], prom;
    char resolved[JS_NET_URL_MAX];
    struct js_init_out o;
    struct js_request *src = 0;
    const char *fail = 0;
    int fail_abort = 0, post = 0, i;
    (void)this_val;
    memset(&o, 0, sizeof o);
    js_scopy(o.method, "GET", (int)sizeof o.method);
    js_fm_seed(&o);
    prom = JS_NewPromiseCapability(ctx, fns);
    if (JS_IsException(prom))
        return prom;
    if (argc < 1) {
        fail = "fetch: no url";
        goto reject;
    }
    /* FETCH-S2: the input may be a Request - its
       fields seed the init, an init object overrides
       them, and fetching disturbs its body (a
       disturbed request rejects, the spec rule) */
    src = js_req_self(argv[0]);
    if (src) {
        if (src->disturbed || src->locked) {
            fail = "fetch: request body already used";
            goto reject;
        }
        js_scopy(resolved, src->url, JS_NET_URL_MAX);
        js_scopy(o.method, src->method,
                 (int)sizeof o.method);
        o.hh = js_hdr_new();
        if (o.hh && src->hdrs) {
            int k;
            for (k = 0; k < src->hdrs->n; k++)
                js_hdr_append(o.hh, src->hdrs->name[k],
                              src->hdrs->val[k]);
        }
        if (src->body) {
            memcpy(o.body, src->body,
                   (size_t)src->blen + 1);
            o.blen = src->blen;
            o.has_body = 1;
            js_scopy(o.ctype, src->ctype,
                     (int)sizeof o.ctype);
        }
        if (src->has_signal) {
            o.signal = JS_DupValue(ctx, src->signal);
            o.has_signal = 1;
            if (js_signal_is_aborted(src->signal))
                fail_abort = 1;
        }
        o.mode = src->mode;
        o.cred = src->cred;
        o.tas = src->tas;
        js_scopy(o.fm_init, src->fm_init,
                 JS_NET_URL_MAX);
        o.fm_pol = src->fm_pol;
        o.fm_pol_ovr = src->fm_pol_ovr;
        o.fm_ref_kind = src->fm_ref_kind;
    } else {
        const char *u = JS_ToCString(ctx, argv[0]);
        if (!u || js_resolve_current(
                      u, resolved,
                      (int)sizeof resolved) != 0) {
            if (u)
                JS_FreeCString(ctx, u);
            fail = "fetch: bad url";
            goto reject;
        }
        JS_FreeCString(ctx, u);
    }
    if (argc >= 2 && JS_IsObject(argv[1])) {
        fail = js_init_parse(ctx, argv[1], &o,
                             &fail_abort);
        if (fail)
            goto reject;
    }
    if (!fail_abort && o.has_body &&
        (strcmp(o.method, "GET") == 0 ||
         strcmp(o.method, "HEAD") == 0))
        fail = "fetch: GET/HEAD cannot have a body";
    if (fail || fail_abort)
        goto reject;
    /* CORS-S1: no-cors with a non-simple method throws
       synchronously (the Request constructor rule) */
    if (o.mode == CORS_MODE_NOCORS &&
        !cors_method_simple(o.method)) {
        if (o.hh)
            js_hdr_free(o.hh);
        if (o.has_signal)
            JS_FreeValue(ctx, o.signal);
        JS_FreeValue(ctx, fns[0]);
        JS_FreeValue(ctx, fns[1]);
        JS_FreeValue(ctx, prom);
        return JS_ThrowTypeError(
            ctx, "no-cors method must be simple");
    }
    /* CSP-S1: connect-src gates fetch (before the SW
       intercept drain and the network engine) */
    if (!csp_allow_url(CSPD_CONNECT_JS, resolved)) {
        fail = "fetch: blocked by Content Security "
               "Policy";
        goto reject;
    }
    /* PNA-S1: a declared targetAddressSpace that
       disagrees with the URL host's space rejects
       before any request is sent (stated subset) */
    if (o.tas && pna_url_space(resolved) != o.tas) {
        char mbuf[JS_NET_URL_MAX + 64];
        snprintf(mbuf, sizeof mbuf,
                 "pna tas-mismatch url=%s declared=%s",
                 resolved, pna_space_name(o.tas));
        js_host_marker(mbuf);
        fail = "fetch: targetAddressSpace mismatch";
        goto reject;
    }
    {
        char hdrtext[JS_HDR_TEXT_MAX];
        struct cors_plan pl;
        hdrtext[0] = 0;
        /* CORS-S1: the plan strips forbidden (and, for
           no-cors, non-safelisted) headers from o.hh */
        cors_plan_make(&pl, resolved, o.method, o.hh,
                       o.ctype, o.has_body, o.mode,
                       o.cred);
        if (o.mode == CORS_MODE_SAMEORIGIN && pl.xo) {
            fail = "fetch: same-origin mode, "
                   "cross-origin URL";
            goto reject;
        }
        if (o.hh &&
            js_hdr_serialize(o.hh, hdrtext,
                             (int)sizeof hdrtext) < 0) {
            fail = "fetch: headers too large";
            goto reject;
        }
        if (pl.send_origin &&
            cors_prepend_origin(hdrtext,
                                (int)sizeof hdrtext,
                                pl.origin) < 0) {
            fail = "fetch: headers too large";
            goto reject;
        }
        post = o.has_body || strcmp(o.method, "POST") == 0;
        i = js_net_alloc();
        if (i < 0) {
            fail = "fetch: too many requests in flight";
            goto reject;
        }
        {
            struct js_net_req *r = &g_net_reqs[i];
            memset(r, 0, sizeof *r);
            r->used = 1;
            r->id = g_net_seq++;
            r->kind = 0;
            r->state = 1;
            r->perf_start = js_host_millis();
            r->total = -1;
            r->mode = o.mode;
            r->cred = o.cred;
            js_scopy(r->fm_init, o.fm_init,
                     JS_NET_URL_MAX);
            r->fm_pol = o.fm_pol;
            r->fm_no_ref = o.fm_ref_kind == 1;
            js_scopy(r->url, resolved, JS_NET_URL_MAX);
            js_scopy(r->method, o.method,
                     (int)sizeof r->method);
            js_scopy(r->hdrtext, hdrtext,
                     (int)sizeof r->hdrtext);
            js_scopy(r->ctype, o.ctype,
                     (int)sizeof r->ctype);
            if (o.has_body) {
                memcpy(r->body, o.body, (size_t)o.blen);
                r->body[o.blen] = 0;
                r->blen = o.blen;
            }
            r->post = post;
            r->resolve = fns[0];
            r->reject = fns[1];
            r->has_promise = 1;
            if (o.has_signal) {
                r->signal = o.signal;
                o.has_signal = 0;
                r->has_signal = 1;
                js_signal_watch(r->signal, i);
            }
            if (src && src->body)
                src->disturbed = 1;
            {
                char mbuf[JS_NET_URL_MAX + 32];
                snprintf(mbuf, sizeof mbuf,
                         "fetch url=%s method=%s", r->url,
                         r->method);
                js_host_marker(mbuf);
            }
            if (o.hh)
                js_hdr_free(o.hh);
            /* CORS-S1: hold for a preflight when the
               plan needs one (state 4; js_sw_drain
               releases the preflight) */
            if (cors_enqueue(i, &pl) < 0) {
                fail = "fetch: too many requests "
                       "in flight";
                /* the record stays queued without its
                   preflight would break CORS; settle
                   it as a network error instead */
                r->state = 3;
                r->status = -1;
                r->ended = 1;
                r->stream_err = 1;
                {
                    JSValue e = js_type_error(
                        ctx, "network error");
                    JS_Call(ctx, r->reject,
                            JS_UNDEFINED, 1, &e);
                    JS_FreeValue(ctx, e);
                }
                return prom;
            }
            return prom;
        }
    }
reject:
    {
        JSValue e = fail_abort
                        ? js_abort_error(ctx)
                        : js_type_error(ctx, fail);
        JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &e);
        JS_FreeValue(ctx, e);
    }
    if (o.hh)
        js_hdr_free(o.hh);
    if (o.has_signal)
        JS_FreeValue(ctx, o.signal);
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
        js_scopy(r->method, "GET",
                 (int)sizeof r->method);
        r->reqh = js_hdr_new(); /* FETCH-S1:
                       setRequestHeader accumulates here */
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
    /* XHR-S1: response mirrors responseText for the
       text types and is the parsed value (or null)
       for responseType "json". CORS-S1:
       withCredentials is read at send() - true maps
       to credentials include, false to same-origin
       (cross-origin cookies suppressed) */
    JS_SetPropertyStr(ctx, o, "response",
                      JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, o, "withCredentials",
                      JS_NewBool(ctx, 0));
    /* FETCH-S2: the upload object - handler properties
       (onloadstart/onprogress/onload/onloadend) are
       read fresh by the settle path, like the XHR's
       own; progress counts request-body bytes the
       peer has acknowledged */
    JS_SetPropertyStr(ctx, o, "upload",
                      JS_NewObject(ctx));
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
        js_resolve_current(u, resolved,
                           (int)sizeof resolved) == 0) {
        struct js_net_req *r = &g_net_reqs[i];
        char mm[16];
        /* FETCH-S1: any method token (validated and
           normalized like fetch); an invalid one keeps
           the previous method. The third argument
           (async) is accepted and ignored - requests
           are always asynchronous in this engine */
        if (js_method_norm(m, mm, (int)sizeof mm) == 0)
            js_scopy(r->method, mm,
                     (int)sizeof r->method);
        r->post = strcmp(r->method, "POST") == 0 ? 1 : 0;
        js_scopy(r->url, resolved, JS_NET_URL_MAX);
    }
    JS_FreeCString(ctx, m);
    JS_FreeCString(ctx, u);
    JS_SetPropertyStr(ctx, this_val, "readyState",
                      JS_NewInt32(ctx, 1));
    return JS_UNDEFINED;
}
/* FETCH-S1: XHR setRequestHeader - combines into the
   record's header table (the spec's append rule);
   only meaningful before send(), afterwards it is
   ignored, as is an invalid name/value */
static JSValue js_xhr_setrh(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    int i = js_xhr_idx(ctx, this_val);
    struct js_net_req *r;
    const char *nm, *vs;
    if (i < 0 || argc < 2)
        return JS_UNDEFINED;
    r = &g_net_reqs[i];
    if (r->state != 0 || !r->reqh)
        return JS_UNDEFINED;
    nm = JS_ToCString(ctx, argv[0]);
    vs = JS_ToCString(ctx, argv[1]);
    /* CORS-S1: a forbidden request header is silently
       ignored, as in browsers */
    if (nm && vs && js_hdr_name_ok(nm) &&
        js_hdr_val_ok(vs) &&
        !cors_forbidden_req_hdr(nm))
        js_hdr_append(r->reqh, nm, vs);
    if (nm)
        JS_FreeCString(ctx, nm);
    if (vs)
        JS_FreeCString(ctx, vs);
    return JS_UNDEFINED;
}
/* FETCH-S1: XHR getResponseHeader - case-insensitive,
   duplicates combined, null when absent */
static JSValue js_xhr_getrh(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    int i = js_xhr_idx(ctx, this_val);
    struct js_net_req *r;
    const char *nm;
    char buf[JS_HDR_VAL_MAX];
    int n;
    if (i < 0 || argc < 1)
        return JS_NULL;
    r = &g_net_reqs[i];
    if (!r->hdrs)
        return JS_NULL;
    nm = JS_ToCString(ctx, argv[0]);
    if (!nm)
        return JS_NULL;
    /* CORS-S1: a header the CORS filter hides reads
       as absent */
    if (!cors_hdr_visible(r, nm)) {
        JS_FreeCString(ctx, nm);
        return JS_NULL;
    }
    n = js_hdr_raw_find(r->hdrs, r->hdlen, nm, buf,
                        (int)sizeof buf);
    JS_FreeCString(ctx, nm);
    return n >= 0 ? JS_NewString(ctx, buf) : JS_NULL;
}
/* FETCH-S1: XHR getAllResponseHeaders - the raw
   header block as received (CRLF lines, no status
   line); stated subset: names are not lowercased or
   re-sorted the way the spec's serialization does.
   CORS-S1: lines the CORS filter hides are dropped. */
static JSValue js_xhr_getallrh(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    int i = js_xhr_idx(ctx, this_val);
    struct js_net_req *r;
    struct js_headers *h;
    char out[4096];
    int k, n = 0;
    (void)argc;
    (void)argv;
    if (i < 0)
        return JS_NewString(ctx, "");
    r = &g_net_reqs[i];
    if (!r->hdrs)
        return JS_NewString(ctx, "");
    h = js_hdr_new();
    if (!h)
        return JS_NewString(ctx, "");
    js_hdr_parse_raw(h, r->hdrs, r->hdlen);
    out[0] = 0;
    for (k = 0; k < h->n; k++) {
        int need;
        if (!cors_hdr_visible(r, h->name[k]))
            continue;
        need = (int)strlen(h->name[k]) + 2 +
               (int)strlen(h->val[k]) + 2;
        if (n + need >= (int)sizeof out)
            break;
        n += snprintf(out + n, sizeof out - (size_t)n,
                      "%s: %s\r\n", h->name[k],
                      h->val[k]);
    }
    js_hdr_free(h);
    return JS_NewStringLen(ctx, out, (size_t)n);
}
static void js_xhr_fire(struct js_net_req *r,
                        const char *name, int loaded,
                        int total, int computable);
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
    /* CSP-S1: connect-src gates XHR at send() - the
       error sequence, no network job is queued */
    if (!csp_allow_url(CSPD_CONNECT_JS, r->url)) {
        JSValue h = JS_GetPropertyStr(ctx, this_val,
                                      "onerror");
        js_xhr_fire(r, "loadstart", 0, 0, 0);
        if (JS_IsFunction(ctx, h))
            JS_Call(ctx, h, this_val, 0, 0);
        JS_FreeValue(ctx, h);
        js_xhr_fire(r, "loadend", 0, 0, 0);
        r->state = 3;
        JS_SetPropertyStr(ctx, this_val, "readyState",
                          JS_NewInt32(ctx, 4));
        return JS_UNDEFINED;
    }
    /* FETCH-S1: the body may be a string (any method
       that carries one; a GET/HEAD body is ignored,
       the pre-FETCH-S1 rule for GET) or a FormData,
       which is multipart-encoded exactly like fetch */
    if (argc >= 1 && !JS_IsUndefined(argv[0]) &&
        !JS_IsNull(argv[0])) {
        struct js_formdata *fd =
            (struct js_formdata *)JS_GetOpaque(
                argv[0], g_fd_class_id);
        if (fd) {
            static unsigned fd_seq = 0;
            char bnd[64];
            int en;
            snprintf(bnd, sizeof bnd,
                     "----AlexPhoneFormBoundary%lx",
                     (unsigned long)(js_host_millis() &
                                     0xffffff) +
                         (fd_seq++ << 24));
            en = js_fd_encode(fd, bnd, r->body,
                              (int)sizeof r->body);
            if (en >= 0) {
                r->blen = en;
                r->body[en] = 0;
                snprintf(r->ctype, sizeof r->ctype,
                         "multipart/form-data; "
                         "boundary=%s",
                         bnd);
                if (r->reqh)
                    js_hdr_delete(r->reqh,
                                  "Content-Type");
            }
        } else if (strcmp(r->method, "GET") != 0 &&
                   strcmp(r->method, "HEAD") != 0) {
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
    }
    r->post = (r->blen > 0) ||
                      strcmp(r->method, "POST") == 0
                  ? 1
                  : 0;
    /* CORS-S1: XHR is cors mode; withCredentials maps
       to credentials include vs same-origin. The plan
       strips forbidden headers from reqh and decides
       preflight / cookies / Origin. */
    {
        JSValue wcv = JS_GetPropertyStr(
            ctx, this_val, "withCredentials");
        struct cors_plan pl;
        r->mode = CORS_MODE_CORS;
        fm_current_initiator(r->fm_init,
                             JS_NET_URL_MAX);
        r->fm_pol = fm_current_policy();
        r->fm_no_ref = 0;
        r->cred = JS_ToBool(ctx, wcv)
                      ? CORS_CRED_INCLUDE
                      : CORS_CRED_SAMEORIGIN;
        JS_FreeValue(ctx, wcv);
        cors_plan_make(&pl, r->url, r->method, r->reqh,
                       r->ctype, r->blen > 0, r->mode,
                       r->cred);
        /* FETCH-S1: freeze the accumulated request
           headers into the record's wire text */
        if (r->reqh &&
            js_hdr_serialize(r->reqh, r->hdrtext,
                             (int)sizeof r->hdrtext) < 0) {
            JSValue h = JS_GetPropertyStr(ctx, this_val,
                                          "onerror");
            if (JS_IsFunction(ctx, h))
                JS_Call(ctx, h, this_val, 0, 0);
            JS_FreeValue(ctx, h);
            return JS_UNDEFINED;
        }
        if (pl.send_origin &&
            cors_prepend_origin(r->hdrtext,
                                (int)sizeof r->hdrtext,
                                pl.origin) < 0) {
            JSValue h = JS_GetPropertyStr(ctx, this_val,
                                          "onerror");
            if (JS_IsFunction(ctx, h))
                JS_Call(ctx, h, this_val, 0, 0);
            JS_FreeValue(ctx, h);
            return JS_UNDEFINED;
        }
        if (cors_enqueue(i, &pl) < 0) {
            JSValue h = JS_GetPropertyStr(ctx, this_val,
                                          "onerror");
            r->state = 3;
            if (JS_IsFunction(ctx, h))
                JS_Call(ctx, h, this_val, 0, 0);
            JS_FreeValue(ctx, h);
            return JS_UNDEFINED;
        }
    }
    r->xhr_t0 = js_host_millis();
    r->perf_start = r->xhr_t0; /* XHR-S1: the
                       timeout clock starts at send() */
    /* FETCH-S2: loadstart opens the event sequence */
    js_xhr_fire(r, "loadstart", 0,
                r->total >= 0 ? r->total : 0,
                r->total >= 0);
    {
        char mbuf[JS_NET_URL_MAX + 32];
        snprintf(mbuf, sizeof mbuf, "xhr url=%s method=%s",
                 r->url, r->method);
        js_host_marker(mbuf);
    }
    return JS_UNDEFINED;
}
/* ----- XHR-S1: abort / timeout / responseType -----
 * abort() on a queued or in-flight request marks the
 * record abort_pending; the js_tick drain shared with
 * fetch's AbortController cancels the engine job (its
 * slot frees at once) and settles the record with the
 * -2 sentinel, which js_net_settle turns into the
 * browser's abort sequence. abort() in any other
 * state (unsent, opened but not sent, already
 * settled) has no effect - stated subset. */
static JSValue js_xhr_abort(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    int i = js_xhr_idx(ctx, this_val);
    (void)argc;
    (void)argv;
    if (i < 0)
        return JS_UNDEFINED;
    if (g_net_reqs[i].state == 1 ||
        g_net_reqs[i].state == 2 ||
        g_net_reqs[i].state == 4 ||
        g_net_reqs[i].state == 6)
        g_net_reqs[i].abort_pending = 1;
    return JS_UNDEFINED;
}
/* timeout: milliseconds from send() until the request
   settles through ontimeout (the -4 sentinel),
   enforced by js_net_timeout_drain in js_tick. 0
   disables it - the pre-XHR-S1 behaviour; a negative
   assignment clamps to 0 (browsers wrap it to a huge
   unsigned value; stated deviation). */
static JSValue js_xhr_timeout_get(JSContext *ctx,
                                  JSValueConst this_val)
{
    int i = js_xhr_idx(ctx, this_val);
    if (i < 0)
        return JS_NewInt32(ctx, 0);
    return JS_NewInt32(ctx,
                       g_net_reqs[i].xhr_timeout_ms);
}
static JSValue js_xhr_timeout_set(JSContext *ctx,
                                  JSValueConst this_val,
                                  JSValueConst arg)
{
    int i = js_xhr_idx(ctx, this_val);
    double d = 0;
    if (i < 0)
        return JS_UNDEFINED;
    if (JS_ToFloat64(ctx, &d, arg) == 0) {
        if (!(d > 0))
            d = 0; /* negatives and NaN disable */
        if (d > 2147483647.0)
            d = 2147483647.0;
        g_net_reqs[i].xhr_timeout_ms = (int)d;
    }
    return JS_UNDEFINED;
}
/* responseType: "", "text" and "json" have effects
   (see js_net_settle); any other value is accepted
   and stored - the getter reads it back - but behaves
   as text. Stated subset: browsers throw on values
   outside the enum and offer blob/document/arraybuffer
   types this engine has no value to give for them. */
static JSValue js_xhr_rtype_get(JSContext *ctx,
                                JSValueConst this_val)
{
    int i = js_xhr_idx(ctx, this_val);
    if (i < 0)
        return JS_NewString(ctx, "");
    return JS_NewString(ctx, g_net_reqs[i].rtype);
}
static JSValue js_xhr_rtype_set(JSContext *ctx,
                                JSValueConst this_val,
                                JSValueConst arg)
{
    int i = js_xhr_idx(ctx, this_val);
    const char *s;
    if (i < 0)
        return JS_UNDEFINED;
    s = JS_ToCString(ctx, arg);
    if (s) {
        struct js_net_req *r = &g_net_reqs[i];
        js_scopy(r->rtype, s, (int)sizeof r->rtype);
        JS_FreeCString(ctx, s);
        if (r->state != 3) {
            /* before completion, response reads ""
               for the text types, null for json */
            if (strcmp(r->rtype, "json") == 0)
                JS_SetPropertyStr(ctx, this_val,
                                  "response", JS_NULL);
            else
                JS_SetPropertyStr(
                    ctx, this_val, "response",
                    JS_NewString(ctx, ""));
        }
    }
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry js_xhr_proto_funcs[] = {
    JS_CFUNC_DEF("open", 2, js_xhr_open),
    JS_CFUNC_DEF("send", 1, js_xhr_send),
    JS_CFUNC_DEF("abort", 0, js_xhr_abort),
    JS_CFUNC_DEF("setRequestHeader", 2, js_xhr_setrh),
    JS_CFUNC_DEF("getResponseHeader", 1, js_xhr_getrh),
    JS_CFUNC_DEF("getAllResponseHeaders", 0,
                 js_xhr_getallrh),
    JS_CGETSET_DEF("timeout", js_xhr_timeout_get,
                   js_xhr_timeout_set),
    JS_CGETSET_DEF("responseType", js_xhr_rtype_get,
                   js_xhr_rtype_set),
};

static JSValue js_stream_ctor(JSContext *ctx,
                              JSValueConst this_val,
                              int argc,
                              JSValueConst *argv)
{
    (void)this_val;
    (void)argc;
    (void)argv;
    return JS_ThrowTypeError(
        ctx, "ReadableStream constructor not supported");
}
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
    /* FETCH-S1: Headers / FormData / AbortSignal */
    JS_NewClassID(&g_hdr_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "PhoneHeaders";
    def.finalizer = js_hdr_finalizer;
    JS_NewClass(g_rt, g_hdr_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, js_hdr_proto_funcs,
        (int)(sizeof js_hdr_proto_funcs /
              sizeof js_hdr_proto_funcs[0]));
    JS_SetClassProto(ctx, g_hdr_class_id, proto);
    JS_NewClassID(&g_fd_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "PhoneFormData";
    def.finalizer = js_fd_finalizer;
    JS_NewClass(g_rt, g_fd_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, js_fd_proto_funcs,
        (int)(sizeof js_fd_proto_funcs /
              sizeof js_fd_proto_funcs[0]));
    JS_SetClassProto(ctx, g_fd_class_id, proto);
    JS_NewClassID(&g_sig_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "PhoneAbortSignal";
    def.finalizer = js_sig_finalizer;
    JS_NewClass(g_rt, g_sig_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, js_sig_proto_funcs,
        (int)(sizeof js_sig_proto_funcs /
              sizeof js_sig_proto_funcs[0]));
    JS_SetClassProto(ctx, g_sig_class_id, proto);
    /* FETCH-S2: stream / reader / Request */
    JS_NewClassID(&g_stream_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "ReadableStream";
    def.finalizer = js_stream_finalizer;
    JS_NewClass(g_rt, g_stream_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, js_stream_proto_funcs,
        (int)(sizeof js_stream_proto_funcs /
              sizeof js_stream_proto_funcs[0]));
    JS_SetClassProto(ctx, g_stream_class_id, proto);
    JS_NewClassID(&g_reader_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "ReadableStreamDefaultReader";
    def.finalizer = js_reader_finalizer;
    JS_NewClass(g_rt, g_reader_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, js_reader_proto_funcs,
        (int)(sizeof js_reader_proto_funcs /
              sizeof js_reader_proto_funcs[0]));
    JS_SetClassProto(ctx, g_reader_class_id, proto);
    JS_NewClassID(&g_req_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "Request";
    def.finalizer = js_req_finalizer;
    JS_NewClass(g_rt, g_req_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, js_req_proto_funcs,
        (int)(sizeof js_req_proto_funcs /
              sizeof js_req_proto_funcs[0]));
    JS_SetClassProto(ctx, g_req_class_id, proto);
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
            d->method = r->method;
            d->hdrs = r->hdrtext;
            d->ctype = r->ctype;
            d->cred = (r->kind == 2 ||
                       r->cred == CORS_CRED_OMIT ||
                       (r->cred ==
                            CORS_CRED_SAMEORIGIN &&
                        r->cors_xo))
                          ? 1
                          : 0;
            d->preflight = r->kind == 2;
            d->fm_init = r->fm_init;
            d->fm_pol = r->fm_pol;
            d->fm_no_ref = r->fm_no_ref;
            d->fm_mode =
                r->mode == CORS_MODE_NOCORS
                    ? "no-cors"
                    : r->mode == CORS_MODE_SAMEORIGIN
                          ? "same-origin"
                          : "cors";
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
            d->method = r->method;
            d->hdrs = r->hdrtext;
            d->ctype = r->ctype;
            d->cred = (r->kind == 2 ||
                       r->cred == CORS_CRED_OMIT ||
                       (r->cred ==
                            CORS_CRED_SAMEORIGIN &&
                        r->cors_xo))
                          ? 1
                          : 0;
            d->preflight = r->kind == 2;
            d->fm_init = r->fm_init;
            d->fm_pol = r->fm_pol;
            d->fm_no_ref = r->fm_no_ref;
            d->fm_mode =
                r->mode == CORS_MODE_NOCORS
                    ? "no-cors"
                    : r->mode == CORS_MODE_SAMEORIGIN
                          ? "same-origin"
                          : "cors";
            return 1;
        }
    }
    return 0;
}

struct js_net_job {
    int idx;
    int status;
    int kind; /* 0 settle (legacy deliver / sentinel),
                 1 head, 2 chunk, 3 end, 4 upload */
    int loaded, total; /* upload progress */
};

/* FETCH-S2: fire one XHR event (on<name>) with a
   ProgressEvent-shaped argument; the handler property
   is read fresh, as the terminal dispatch always did */
static void js_xhr_fire(struct js_net_req *r,
                        const char *name, int loaded,
                        int total, int computable)
{
    JSValue o = r->xhr, h, ev;
    char prop[24];
    snprintf(prop, sizeof prop, "on%s", name);
    h = JS_GetPropertyStr(g_ctx, o, prop);
    if (JS_IsFunction(g_ctx, h)) {
        JSValue v;
        ev = JS_NewObject(g_ctx);
        JS_SetPropertyStr(g_ctx, ev, "type",
                          JS_NewString(g_ctx, name));
        JS_SetPropertyStr(g_ctx, ev, "loaded",
                          JS_NewInt32(g_ctx, loaded));
        JS_SetPropertyStr(g_ctx, ev, "total",
                          JS_NewInt32(g_ctx, total));
        JS_SetPropertyStr(
            g_ctx, ev, "lengthComputable",
            JS_NewBool(g_ctx, computable));
        JS_SetPropertyStr(g_ctx, ev, "target",
                          JS_DupValue(g_ctx, o));
        v = JS_Call(g_ctx, h, o, 1, &ev);
        if (JS_IsException(v))
            js_report_exception(g_ctx);
        JS_FreeValue(g_ctx, v);
        JS_FreeValue(g_ctx, ev);
    }
    JS_FreeValue(g_ctx, h);
}
static void js_xhr_rsc(struct js_net_req *r)
{
    JSValue h = JS_GetPropertyStr(g_ctx, r->xhr,
                                  "onreadystatechange");
    if (JS_IsFunction(g_ctx, h)) {
        JSValue v = JS_Call(g_ctx, h, r->xhr, 0, 0);
        if (JS_IsException(v))
            js_report_exception(g_ctx);
        JS_FreeValue(g_ctx, v);
    }
    JS_FreeValue(g_ctx, h);
}
/* the XHR terminal sequence, shared by the legacy
   deliver, the stream end and the abort/timeout
   sentinels: readyState 4, status, response shaping,
   readystatechange, the outcome handler, loadend
   (FETCH-S2), and the abort readyState fallback */
static void js_xhr_terminal(struct js_net_req *r, int st)
{
    JSValue o = r->xhr;
    JS_SetPropertyStr(g_ctx, o, "readyState",
                      JS_NewInt32(g_ctx, 4));
    JS_SetPropertyStr(g_ctx, o, "status",
                      JS_NewInt32(g_ctx, st < 0 ? 0 : st));
    if (strcmp(r->rtype, "json") == 0) {
        JSValue rv = JS_NULL;
        if (st >= 0 && r->resp && r->rlen > 0) {
            JSValue pv = JS_ParseJSON(
                g_ctx, r->resp, (size_t)r->rlen, "<xhr>");
            if (JS_IsException(pv)) {
                JSValue e = JS_GetException(g_ctx);
                JS_FreeValue(g_ctx, e);
            } else
                rv = pv;
        }
        JS_SetPropertyStr(g_ctx, o, "responseText",
                          JS_NewString(g_ctx, ""));
        JS_SetPropertyStr(g_ctx, o, "response", rv);
    } else {
        JSValue tv = JS_NewStringLen(
            g_ctx, r->resp ? r->resp : "",
            (size_t)r->rlen);
        JS_SetPropertyStr(g_ctx, o, "responseText",
                          JS_DupValue(g_ctx, tv));
        JS_SetPropertyStr(g_ctx, o, "response", tv);
    }
    js_xhr_rsc(r);
    js_xhr_fire(r,
                st == -2 ? "abort"
                         : st == -4 ? "timeout"
                                    : st < 0 ? "error"
                                             : "load",
                r->rlen, r->total >= 0 ? r->total : 0,
                r->total >= 0);
    /* FETCH-S2: loadend follows every terminal
       outcome, as in browsers */
    js_xhr_fire(r, "loadend", r->rlen,
                r->total >= 0 ? r->total : 0,
                r->total >= 0);
    if (st == -2)
        JS_SetPropertyStr(g_ctx, o, "readyState",
                          JS_NewInt32(g_ctx, 0));
}

static void js_net_settle(void *arg)
{
    js_reanchor_stack();
    struct js_net_job *j = (struct js_net_job *)arg;
    struct js_net_req *r = &g_net_reqs[j->idx];
    g_js_interrupted = 0;
    g_js_deadline = js_host_millis() + JS_TIMER_BUDGET_MS;
    if (j->kind == 1) {
        /* FETCH-S2 head: the final response's status
           and headers are in; fetch resolves NOW (the
           body streams behind it), XHR enters
           HEADERS_RECEIVED */
        if (r->kind == 0) {
            JSValue resp = js_resp_wrap(j->idx);
            JS_Call(g_ctx, r->resolve, JS_UNDEFINED, 1,
                    &resp);
            JS_FreeValue(g_ctx, resp);
        } else {
            JS_SetPropertyStr(g_ctx, r->xhr,
                              "readyState",
                              JS_NewInt32(g_ctx, 2));
            JS_SetPropertyStr(g_ctx, r->xhr, "status",
                              JS_NewInt32(g_ctx,
                                          r->status));
            r->xhr_rs = 2;
            js_xhr_rsc(r);
        }
    } else if (j->kind == 2) {
        /* FETCH-S2 chunk: bytes already appended to the
           record in host context */
        if (r->kind == 0) {
            js_net_wake(r);
        } else {
            if (r->xhr_rs < 3) {
                r->xhr_rs = 3;
                JS_SetPropertyStr(g_ctx, r->xhr,
                                  "readyState",
                                  JS_NewInt32(g_ctx, 3));
                js_xhr_rsc(r);
            }
            if (strcmp(r->rtype, "json") != 0) {
                JSValue tv = JS_NewStringLen(
                    g_ctx, r->resp ? r->resp : "",
                    (size_t)r->rlen);
                JS_SetPropertyStr(g_ctx, r->xhr,
                                  "responseText",
                                  JS_DupValue(g_ctx, tv));
                JS_SetPropertyStr(g_ctx, r->xhr,
                                  "response", tv);
            }
            js_xhr_fire(r, "progress", r->rlen,
                        r->total >= 0 ? r->total : 0,
                        r->total >= 0);
        }
    } else if (j->kind == 4) {
        /* FETCH-S2 upload progress (XHR only): the
           engine reports request-body bytes the peer
           has acknowledged */
        if (r->kind == 1) {
            JSValue up = JS_GetPropertyStr(g_ctx, r->xhr,
                                           "upload");
            if (JS_IsObject(up)) {
                JSValue h;
                if (!r->up_started) {
                    r->up_started = 1;
                    h = JS_GetPropertyStr(
                        g_ctx, up, "onloadstart");
                    if (JS_IsFunction(g_ctx, h)) {
                        JSValue ev = JS_NewObject(g_ctx);
                        JSValue v;
                        JS_SetPropertyStr(
                            g_ctx, ev, "type",
                            JS_NewString(g_ctx,
                                         "loadstart"));
                        JS_SetPropertyStr(
                            g_ctx, ev, "loaded",
                            JS_NewInt32(g_ctx, 0));
                        JS_SetPropertyStr(
                            g_ctx, ev, "total",
                            JS_NewInt32(g_ctx,
                                        j->total));
                        JS_SetPropertyStr(
                            g_ctx, ev,
                            "lengthComputable",
                            JS_NewBool(g_ctx, 1));
                        v = JS_Call(g_ctx, h, up, 1, &ev);
                        if (JS_IsException(v))
                            js_report_exception(g_ctx);
                        JS_FreeValue(g_ctx, v);
                        JS_FreeValue(g_ctx, ev);
                    }
                    JS_FreeValue(g_ctx, h);
                }
                h = JS_GetPropertyStr(g_ctx, up,
                                      "onprogress");
                if (JS_IsFunction(g_ctx, h)) {
                    JSValue ev = JS_NewObject(g_ctx);
                    JSValue v;
                    JS_SetPropertyStr(
                        g_ctx, ev, "type",
                        JS_NewString(g_ctx, "progress"));
                    JS_SetPropertyStr(
                        g_ctx, ev, "loaded",
                        JS_NewInt32(g_ctx, j->loaded));
                    JS_SetPropertyStr(
                        g_ctx, ev, "total",
                        JS_NewInt32(g_ctx, j->total));
                    JS_SetPropertyStr(
                        g_ctx, ev, "lengthComputable",
                        JS_NewBool(g_ctx, 1));
                    v = JS_Call(g_ctx, h, up, 1, &ev);
                    if (JS_IsException(v))
                        js_report_exception(g_ctx);
                    JS_FreeValue(g_ctx, v);
                    JS_FreeValue(g_ctx, ev);
                }
                JS_FreeValue(g_ctx, h);
                if (j->loaded >= j->total && !r->up_done) {
                    const char *names[2] = { "load",
                                             "loadend" };
                    int k;
                    r->up_done = 1;
                    for (k = 0; k < 2; k++) {
                        char prop[16];
                        snprintf(prop, sizeof prop, "on%s",
                                 names[k]);
                        h = JS_GetPropertyStr(g_ctx, up,
                                              prop);
                        if (JS_IsFunction(g_ctx, h)) {
                            JSValue ev =
                                JS_NewObject(g_ctx);
                            JSValue v;
                            JS_SetPropertyStr(
                                g_ctx, ev, "type",
                                JS_NewString(g_ctx,
                                             names[k]));
                            JS_SetPropertyStr(
                                g_ctx, ev, "loaded",
                                JS_NewInt32(g_ctx,
                                            j->loaded));
                            JS_SetPropertyStr(
                                g_ctx, ev, "total",
                                JS_NewInt32(g_ctx,
                                            j->total));
                            JS_SetPropertyStr(
                                g_ctx, ev,
                                "lengthComputable",
                                JS_NewBool(g_ctx, 1));
                            v = JS_Call(g_ctx, h, up, 1,
                                        &ev);
                            if (JS_IsException(v))
                                js_report_exception(
                                    g_ctx);
                            JS_FreeValue(g_ctx, v);
                            JS_FreeValue(g_ctx, ev);
                        }
                        JS_FreeValue(g_ctx, h);
                    }
                }
            }
            JS_FreeValue(g_ctx, up);
        }
    } else if (j->kind == 3) {
        /* FETCH-S2 stream end: status >= 0 is the final
           status (body whole, or the partial body the
           engine's timeout口径 already accepted);
           status < 0 is a transport failure mid-body */
        if (r->kind == 0) {
            js_net_wake(r);
        } else {
            js_xhr_terminal(r, j->status);
        }
    } else if (r->kind == 0) {
        if (r->head_done && j->status < 0) {
            /* abort/timeout after the head: the fetch
               promise already resolved; the body
               stream errors instead (spec) */
            r->ended = 1;
            r->stream_err = 1;
            r->status = j->status;
            js_net_wake(r);
        } else if (j->status == -2) {
            JSValue e = js_abort_error(g_ctx);
            JS_Call(g_ctx, r->reject, JS_UNDEFINED, 1,
                    &e);
            JS_FreeValue(g_ctx, e);
        } else if (j->status < 0) {
            /* CORS-S1: a network error (transport or
               CORS block) rejects with a TypeError,
               as in browsers */
            JSValue e = js_type_error(g_ctx,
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
        js_xhr_terminal(r, j->status);
    }
    g_js_deadline = 0;
    js_drain_jobs();
    js_host_after_burst();
}

static void js_perf_net_done(struct js_net_req *r,
                             int status);
/* CORS-S1: recompute the non-safelisted header names
   of a held actual request from its wire header text
   (the Origin line we prepended is not an author
   header) plus its explicit Content-Type */
static void cors_nonsafe_of(struct js_net_req *r,
                            char *out, int cap)
{
    struct js_headers *h = js_hdr_new();
    int i;
    out[0] = 0;
    if (h) {
        js_hdr_parse_raw(h, r->hdrtext,
                         (int)strlen(r->hdrtext));
        for (i = 0; i < h->n; i++) {
            int cur;
            if (js_hdr_ci_eq(h->name[i], "origin"))
                continue;
            if (cors_hdr_safelisted(h->name[i],
                                    h->val[i]))
                continue;
            cur = (int)strlen(out);
            if (cur > 0 && cur < cap - 2) {
                out[cur++] = ',';
                out[cur] = 0;
            }
            {
                int k;
                for (k = 0; h->name[i][k] &&
                            cur < cap - 1; k++)
                    out[cur++] = (char)cors_lower(
                        (unsigned char)h->name[i][k]);
                out[cur] = 0;
            }
        }
        js_hdr_free(h);
    }
    if (r->ctype[0] && !cors_ct_simple(r->ctype) &&
        !cors_list_has(out, "content-type")) {
        int cur = (int)strlen(out);
        const char *ct = "content-type";
        if (cur > 0 && cur < cap - 2)
            out[cur++] = ',';
        while (*ct && cur < cap - 1)
            out[cur++] = *ct++;
        out[cur] = 0;
    }
}
/* CORS-S1: a preflight response landed (head or whole
   delivery). Validate it; on success cache the answer
   and release the held actual request to the engine,
   on failure settle the actual request as a network
   error - it is never sent. */
static void cors_preflight_done(int pi, int status,
                                const char *hdrs,
                                int hlen)
{
    struct js_net_req *pr = &g_net_reqs[pi];
    struct js_net_req *r;
    int ai = pr->act_idx, ok = 0;
    char methods[JS_HDR_VAL_MAX], headers[JS_HDR_VAL_MAX];
    char nonsafe[512];
    pr->state = 3;
    pr->ended = 1;
    if (ai < 0 || ai >= JS_NET_MAXREQ)
        return;
    r = &g_net_reqs[ai];
    r->pre_idx = -1;
    if (!r->used || (r->state != 4 && r->state != 6))
        return; /* aborted / settled meanwhile */
    methods[0] = 0;
    headers[0] = 0;
    if (status >= 200 && status < 300 && hdrs &&
        cors_acao_ok(hdrs, hlen,
                     r->cred == CORS_CRED_INCLUDE,
                     r->cors_origin)) {
        ok = 1;
        js_hdr_raw_find(hdrs, hlen,
                        "access-control-allow-methods",
                        methods, (int)sizeof methods);
        js_hdr_raw_find(hdrs, hlen,
                        "access-control-allow-headers",
                        headers, (int)sizeof headers);
        if (!cors_method_simple(r->method) &&
            !cors_list_has(methods, r->method) &&
            !(r->cred != CORS_CRED_INCLUDE &&
              cors_list_has(methods, "*")))
            ok = 0;
        /* PNA-S1: the answer must opt in to private-
           network access explicitly */
        if (r->pna && !pna_header_allow(hdrs, hlen))
            ok = 0;
        cors_nonsafe_of(r, nonsafe, (int)sizeof nonsafe);
        {
            const char *p = nonsafe;
            while (ok && *p) {
                char tok[JS_HDR_NAME_MAX];
                int n = 0;
                while (*p == ',' || *p == ' ')
                    p++;
                while (*p && *p != ',' &&
                       n < JS_HDR_NAME_MAX - 1)
                    tok[n++] = *p++;
                tok[n] = 0;
                if (!n)
                    break;
                if (!cors_list_has(headers, tok) &&
                    !(r->cred != CORS_CRED_INCLUDE &&
                      cors_list_has(headers, "*") &&
                      !js_hdr_ci_eq(tok,
                                    "authorization")))
                    ok = 0;
            }
        }
    }
    if (ok) {
        char mbuf[JS_NET_URL_MAX + 64];
        cors_cache_store(r->cors_origin, r->url, r->cred,
                         methods, headers, hdrs, hlen,
                         r->pna);
        r->state = 1;
        snprintf(mbuf, sizeof mbuf,
                 "%s preflight ok url=%s",
                 r->pna ? "pna" : "cors", r->url);
        js_host_marker(mbuf);
        return;
    }
    {
        char mbuf[JS_NET_URL_MAX + 64];
        struct js_net_job job;
        snprintf(mbuf, sizeof mbuf,
                 "%s preflight blocked url=%s "
                 "status=%d",
                 r->pna ? "pna" : "cors", r->url,
                 status);
        js_host_marker(mbuf);
        r->state = 3;
        r->status = -1;
        r->ended = 1;
        r->stream_err = 1;
        js_perf_net_done(r, -1);
        memset(&job, 0, sizeof job);
        job.idx = ai;
        job.status = -1;
        js_invoke((void *)js_net_settle, &job,
                  (void *)(g_js_stack + (1 << 20)));
    }
}

/* the ui.c engine reports a finished request: status
   is the HTTP status, or -1 for a transport failure.
   The body is copied before any JS runs (the caller's
   buffer is the shared network buffer). FETCH-S1:
   hdrs/hlen carry the response's raw header block
   (lines after the status line), copied the same way
   for Response.headers and the XHR header readers.
   FETCH-S2: this legacy whole-body delivery now only
   carries failures before the head and the serial
   baseline path; a streamed response ends through
   js_net_end instead. */
void js_net_deliver(int id, int status, const char *body,
                    int blen, const char *hdrs, int hlen)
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
    if (g_net_reqs[i].kind == 2) {
        /* CORS-S1: a preflight delivered whole */
        cors_preflight_done(i, status, hdrs, hlen);
        return;
    }
    {
        struct js_net_req *r = &g_net_reqs[i];
        char mbuf[96];
        /* CORS-S1: the whole-body path checks the
           initial URL's origin (the final URL is not
           carried here - stated residual; the streamed
           head path checks the final URL) */
        if (status >= 0 && r->cors_xo &&
            r->mode == CORS_MODE_CORS &&
            !cors_acao_ok(hdrs, hlen,
                          r->cred == CORS_CRED_INCLUDE,
                          r->cors_origin)) {
            char bbuf[JS_NET_URL_MAX + 64];
            snprintf(bbuf, sizeof bbuf,
                     "cors blocked url=%s", r->url);
            js_host_marker(bbuf);
            status = -1;
            body = 0;
            blen = 0;
            hdrs = 0;
            hlen = 0;
        } else if (status >= 0 && r->cors_xo &&
                   r->mode == CORS_MODE_NOCORS) {
            /* COOPCOEP-S1: CORP / COEP gate */
            if (!coop_subresource_allow(
                    "fetch", r->url, hdrs, hlen)) {
                status = -1;
                hdrs = 0;
                hlen = 0;
            }
            r->cors_opaque = 1;
            body = 0;
            blen = 0;
        }
        r->state = 3;
        r->status = status;
        r->ended = 1;
        if (status < 0)
            r->stream_err = 1;
        if (r->resp) {
            free(r->resp);
            r->resp = 0;
            r->rlen = 0;
            r->rcap = 0;
        }
        if (r->hdrs) {
            free(r->hdrs);
            r->hdrs = 0;
            r->hdlen = 0;
        }
        if (status >= 0 && hdrs && hlen > 0) {
            r->hdrs = (char *)malloc((size_t)hlen + 1);
            if (r->hdrs) {
                memcpy(r->hdrs, hdrs, (size_t)hlen);
                r->hdrs[hlen] = 0;
                r->hdlen = hlen;
            }
        }
        if (status >= 0 && body && blen > 0) {
            r->resp = (char *)malloc((size_t)blen + 1);
            if (r->resp) {
                memcpy(r->resp, body, (size_t)blen);
                r->resp[blen] = 0;
                r->rlen = blen;
                r->rcap = blen + 1;
            }
        }
        snprintf(mbuf, sizeof mbuf, "%s done status=%d",
                 r->kind ? "xhr" : "fetch", status);
        js_host_marker(mbuf);
    }
    memset(&job, 0, sizeof job);
    job.idx = i;
    job.status = status;
    js_invoke((void *)js_net_settle, &job,
              (void *)(g_js_stack + (1 << 20)));
}

/* ----- FETCH-S2 streaming bridge (called from ui.c) --
 * head: the final response's status + raw header block
 * + Content-Length (-1 when chunked/unknown). chunk:
 * decoded body bytes as they arrive (appended to the
 * record here, in host context, before any JS runs -
 * the caller's buffer is the engine's receive buffer).
 * end: the body is whole (status >= 0) or the
 * transport failed mid-body (status < 0). upload:
 * request-body bytes acknowledged by the peer. */
static struct js_net_req *js_net_by_id(int id, int *idx)
{
    int i;
    for (i = 0; i < JS_NET_MAXREQ; i++)
        if (g_net_reqs[i].used &&
            g_net_reqs[i].id == id &&
            g_net_reqs[i].state == 2) {
            *idx = i;
            return &g_net_reqs[i];
        }
    return 0;
}
/* PERF-S1: one resource timing entry per completed
   fetch/XHR (end, abort and timeout drains all land
   here; perf_done makes it once-only) */
static void js_perf_net_done(struct js_net_req *r, int status)
{
    if (r->perf_done || !r->perf_start)
        return;
    r->perf_done = 1;
    perf_resource(r->url,
                  r->kind ? "xmlhttprequest" : "fetch",
                  r->perf_start, js_host_millis(),
                  r->perf_head,
                  status > 0 ? status : 0,
                  r->rlen > 0 ? r->rlen : 0,
                  r->hdlen > 0 ? r->hdlen : 0);
}
/* CORS-S1: returns 1 when the head may stream to
   script, 0 when the CORS check blocked it (the
   engine then stops streaming and suppresses the
   cookie harvest; js_net_end settles the network
   error). final_url is the URL after redirects. */
int js_net_head(int id, int status, const char *hdrs,
                int hlen, int total,
                const char *final_url)
{
    int i;
    struct js_net_req *r;
    struct js_net_job job;
    char mbuf[96];
    if (!g_ctx)
        return 0;
    r = js_net_by_id(id, &i);
    if (!r)
        return 0;
    if (r->kind == 2) {
        cors_preflight_done(i, status, hdrs, hlen);
        return 1;
    }
    if (r->head_done)
        return 1;
    if (final_url && final_url[0]) {
        js_scopy(r->final_url, final_url,
                 JS_NET_URL_MAX);
        r->cors_xo = cors_is_xo(final_url,
                                r->cors_origin);
    }
    if (r->cors_xo && r->mode == CORS_MODE_SAMEORIGIN) {
        char bbuf[JS_NET_URL_MAX + 64];
        snprintf(bbuf, sizeof bbuf,
                 "cors blocked url=%s", r->url);
        js_host_marker(bbuf);
        r->cors_blocked = 1;
        r->status = status;
        return 0;
    }
    if (r->cors_xo && r->mode == CORS_MODE_CORS &&
        !cors_acao_ok(hdrs, hlen,
                      r->cred == CORS_CRED_INCLUDE,
                      r->cors_origin)) {
        char bbuf[JS_NET_URL_MAX + 64];
        snprintf(bbuf, sizeof bbuf,
                 "cors blocked url=%s", r->url);
        js_host_marker(bbuf);
        r->cors_blocked = 1;
        r->status = status;
        return 0;
    }
    if (r->cors_xo && r->mode == CORS_MODE_NOCORS &&
        !coop_subresource_allow(
            "fetch",
            r->final_url[0] ? r->final_url : r->url,
            hdrs, hlen)) {
        /* COOPCOEP-S1: CORP / COEP blocked */
        r->cors_blocked = 1;
        r->status = status;
        return 0;
    }
    if (r->cors_xo && r->mode == CORS_MODE_NOCORS) {
        char bbuf[JS_NET_URL_MAX + 64];
        r->cors_opaque = 1;
        snprintf(bbuf, sizeof bbuf,
                 "cors opaque url=%s", r->url);
        js_host_marker(bbuf);
    }
    r->head_done = 1;
    r->perf_head = js_host_millis();
    r->status = status;
    r->total = total;
    if (hdrs && hlen > 0) {
        r->hdrs = (char *)malloc((size_t)hlen + 1);
        if (r->hdrs) {
            memcpy(r->hdrs, hdrs, (size_t)hlen);
            r->hdrs[hlen] = 0;
            r->hdlen = hlen;
        }
    }
    snprintf(mbuf, sizeof mbuf,
             "%s head status=%d total=%d",
             r->kind ? "xhr" : "fetch", status, total);
    js_host_marker(mbuf);
    memset(&job, 0, sizeof job);
    job.idx = i;
    job.status = status;
    job.kind = 1;
    js_invoke((void *)js_net_settle, &job,
              (void *)(g_js_stack + (1 << 20)));
    return 1;
}
#define JS_NET_RESP_MAX (256 * 1024)
void js_net_chunk(int id, const char *data, int len)
{
    int i;
    struct js_net_req *r;
    struct js_net_job job;
    if (!g_ctx || len <= 0)
        return;
    r = js_net_by_id(id, &i);
    if (!r || !r->head_done || r->ended)
        return;
    if (r->kind == 2 || r->cors_blocked ||
        r->cors_opaque)
        return; /* CORS-S1: never exposed to script */
    if (r->rlen + len > JS_NET_RESP_MAX)
        len = JS_NET_RESP_MAX - r->rlen;
    if (len <= 0)
        return;
    if (r->rlen + len + 1 > r->rcap) {
        int ncap = r->rcap ? r->rcap * 2 : 8192;
        char *nb;
        while (ncap < r->rlen + len + 1)
            ncap *= 2;
        nb = (char *)realloc(r->resp, (size_t)ncap);
        if (!nb)
            return;
        r->resp = nb;
        r->rcap = ncap;
    }
    memcpy(r->resp + r->rlen, data, (size_t)len);
    r->rlen += len;
    r->resp[r->rlen] = 0;
    memset(&job, 0, sizeof job);
    job.idx = i;
    job.kind = 2;
    js_invoke((void *)js_net_settle, &job,
              (void *)(g_js_stack + (1 << 20)));
}
void js_net_end(int id, int status)
{
    int i;
    struct js_net_req *r;
    struct js_net_job job;
    char mbuf[96];
    if (!g_ctx)
        return;
    r = js_net_by_id(id, &i);
    if (!r)
        return;
    if (r->kind == 2) {
        r->state = 3;
        r->ended = 1;
        return;
    }
    r->state = 3;
    r->ended = 1;
    if (r->cors_blocked) {
        /* CORS-S1: the head failed the CORS check and
           was never exposed; settle as a network
           error now the transport is done */
        js_perf_net_done(r, -1);
        r->stream_err = 1;
        r->status = -1;
        snprintf(mbuf, sizeof mbuf,
                 "%s done status=-1",
                 r->kind ? "xhr" : "fetch");
        js_host_marker(mbuf);
        memset(&job, 0, sizeof job);
        job.idx = i;
        job.status = -1;
        js_invoke((void *)js_net_settle, &job,
                  (void *)(g_js_stack + (1 << 20)));
        return;
    }
    js_perf_net_done(r, status);
    if (status < 0)
        r->stream_err = 1;
    else
        r->status = status;
    snprintf(mbuf, sizeof mbuf, "%s done status=%d",
             r->kind ? "xhr" : "fetch", status);
    js_host_marker(mbuf);
    memset(&job, 0, sizeof job);
    job.idx = i;
    job.status = status;
    job.kind = 3;
    js_invoke((void *)js_net_settle, &job,
              (void *)(g_js_stack + (1 << 20)));
}
void js_net_upload(int id, int loaded, int total)
{
    int i;
    struct js_net_req *r;
    struct js_net_job job;
    if (!g_ctx)
        return;
    r = js_net_by_id(id, &i);
    if (!r || r->kind != 1)
        return;
    if (loaded < 0) {
        /* the engine requeued the attempt (redirect /
           heal): upload reporting restarts */
        r->up_started = 0;
        r->up_done = 0;
        return;
    }
    memset(&job, 0, sizeof job);
    job.idx = i;
    job.kind = 4;
    job.loaded = loaded;
    job.total = total;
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
        if (r->hdrs)
            free(r->hdrs);
        if (r->reqh)
            js_hdr_free(r->reqh);
        if (r->has_promise) {
            JS_FreeValue(g_ctx, r->resolve);
            JS_FreeValue(g_ctx, r->reject);
        }
        if (r->has_xhr)
            JS_FreeValue(g_ctx, r->xhr);
        if (r->has_signal)
            JS_FreeValue(g_ctx, r->signal);
        if (r->has_stream)
            JS_FreeValue(g_ctx, r->stream_obj);
        if (r->has_rd_pend) {
            JS_FreeValue(g_ctx, r->rd_resolve);
            JS_FreeValue(g_ctx, r->rd_reject);
        }
        if (r->has_bd_pend) {
            JS_FreeValue(g_ctx, r->bd_resolve);
            JS_FreeValue(g_ctx, r->bd_reject);
        }
        memset(r, 0, sizeof *r);
    }
}

/* ---------- FETCH-S1: AbortController ----------
 * The controller is a plain object carrying a
 * PhoneAbortSignal in its "signal" property and the
 * abort() function. abort() runs inside a JS burst:
 * it flips the flag, fires the signal's 'abort'
 * listeners (ordinary JS calls, safe here) and MARKS
 * every watched request abort_pending. It must not
 * touch the engine or settle promises itself -
 * js_invoke restarts the dedicated JS stack, which
 * the burst calling abort() is still using. The real
 * cancellation happens in js_net_abort_drain, called
 * from js_tick (host context, right after the engine
 * pump): an in-flight request's engine job is freed
 * through js_host_net_cancel (its TC/TLS slot returns
 * to the pool at once, so a later request is not
 * stuck behind the aborted one) and the record is
 * settled with the -2 sentinel, which js_net_settle
 * turns into an AbortError rejection. A request that
 * completes between abort() and the drain is
 * delivered normally - the abort lost that race,
 * which the drain's state check honours. Without a
 * signal nothing changes anywhere. Subset, stated:
 * signals wire to fetch only, and a signal can watch
 * at most JS_SIG_MAXREQ requests. XHR-S1: XHR has its
 * own abort(), which marks abort_pending directly and
 * rides this same drain (no signal involved). */
static JSValue js_abort_fn(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    JSValue sig;
    struct js_signal *s;
    (void)argc;
    (void)argv;
    sig = JS_GetPropertyStr(ctx, this_val, "signal");
    s = (struct js_signal *)JS_GetOpaque(sig,
                                         g_sig_class_id);
    if (s && !s->aborted) {
        int k;
        JSValue arr;
        s->aborted = 1;
        arr = JS_GetPropertyStr(ctx, sig, "_ablist");
        if (JS_IsArray(ctx, arr)) {
            JSValue lv = JS_GetPropertyStr(ctx, arr,
                                           "length");
            int n = 0, i;
            JS_ToInt32(ctx, &n, lv);
            JS_FreeValue(ctx, lv);
            for (i = 0; i < n; i++) {
                JSValue fn = JS_GetPropertyUint32(
                    ctx, arr, (uint32_t)i);
                if (JS_IsFunction(ctx, fn)) {
                    JSValue r = JS_Call(ctx, fn, sig,
                                        0, 0);
                    if (JS_IsException(r))
                        js_report_exception(ctx);
                    JS_FreeValue(ctx, r);
                }
                JS_FreeValue(ctx, fn);
            }
        }
        JS_FreeValue(ctx, arr);
        for (k = 0; k < s->nreq; k++) {
            int idx = s->reqs[k];
            if (idx >= 0 && idx < JS_NET_MAXREQ) {
                struct js_net_req *r = &g_net_reqs[idx];
                if (r->used && r->has_signal &&
                    (r->state == 1 || r->state == 2 ||
                     r->state == 4 || r->state == 6))
                    r->abort_pending = 1;
            }
        }
        js_host_marker("abort fired");
    }
    JS_FreeValue(ctx, sig);
    return JS_UNDEFINED;
}
static JSValue js_abortctrl_ctor(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    JSValue obj, sig;
    struct js_signal *s;
    (void)this_val;
    (void)argc;
    (void)argv;
    s = (struct js_signal *)calloc(1,
                                   sizeof(struct js_signal));
    if (!s)
        return JS_ThrowOutOfMemory(ctx);
    sig = JS_NewObjectClass(ctx, g_sig_class_id);
    if (JS_IsException(sig)) {
        free(s);
        return sig;
    }
    JS_SetOpaque(sig, s);
    obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "signal", sig);
    JS_SetPropertyStr(
        ctx, obj, "abort",
        JS_NewCFunction(ctx, js_abort_fn, "abort", 0));
    return obj;
}

/* host-context drain (js_tick): settle every request
   abort() marked, freeing engine jobs first */
static void js_net_abort_drain(void)
{
    int i;
    for (i = 0; i < JS_NET_MAXREQ; i++) {
        struct js_net_req *r = &g_net_reqs[i];
        struct js_net_job job;
        if (!r->used || !r->abort_pending)
            continue;
        r->abort_pending = 0;
        if (r->state != 1 && r->state != 2 &&
            r->state != 4 && r->state != 6)
            continue; /* completed in the meantime */
        cors_kill_preflight(r); /* CORS-S1 */
        if (r->state == 2)
            js_host_net_cancel(r->id);
        r->state = 3;
        r->status = -2;
        js_perf_net_done(r, 0);
        {
            char mbuf[64];
            snprintf(mbuf, sizeof mbuf,
                     "%s aborted id=%d",
                     r->kind ? "xhr" : "fetch", r->id);
            js_host_marker(mbuf);
        }
        memset(&job, 0, sizeof job);
        job.idx = i;
        job.status = -2;
        js_invoke((void *)js_net_settle, &job,
                  (void *)(g_js_stack + (1 << 20)));
    }
}

/* XHR-S1 host-context drain (js_tick, right after the
   abort drain, so an abort marked in the same pass
   wins): settle every XHR whose timeout has elapsed
   since send(). The engine job is cancelled first -
   the same slot-freeing path as abort - then the
   record settles with the -4 sentinel, which
   js_net_settle turns into the ontimeout sequence
   (readyState stays DONE, unlike abort). */
static void js_net_timeout_drain(void)
{
    int i;
    u64 now = js_host_millis();
    for (i = 0; i < JS_NET_MAXREQ; i++) {
        struct js_net_req *r = &g_net_reqs[i];
        struct js_net_job job;
        if (!r->used || r->kind != 1 ||
            r->xhr_timeout_ms <= 0)
            continue;
        if (r->state != 1 && r->state != 2 &&
            r->state != 4 && r->state != 6)
            continue;
        if (now - r->xhr_t0 < (u64)r->xhr_timeout_ms)
            continue;
        cors_kill_preflight(r); /* CORS-S1 */
        if (r->state == 2)
            js_host_net_cancel(r->id);
        r->state = 3;
        r->status = -4;
        js_perf_net_done(r, 0);
        {
            char mbuf[64];
            snprintf(mbuf, sizeof mbuf,
                     "xhr timeout id=%d", r->id);
            js_host_marker(mbuf);
        }
        memset(&job, 0, sizeof job);
        job.idx = i;
        job.status = -4;
        js_invoke((void *)js_net_settle, &job,
                  (void *)(g_js_stack + (1 << 20)));
    }
}

/* FETCH-S2 host-context drain (js_tick, after the
   abort/timeout drains): a reader.cancel() marked the
   record; drop the engine job so the download really
   stops. The record ends silently - the reader
   already saw done, the fetch promise already
   resolved at the head. */
static void js_net_cancel_drain(void)
{
    int i;
    for (i = 0; i < JS_NET_MAXREQ; i++) {
        struct js_net_req *r = &g_net_reqs[i];
        if (!r->used || !r->cancel_pending)
            continue;
        r->cancel_pending = 0;
        if (r->state != 1 && r->state != 2)
            continue;
        if (r->state == 2)
            js_host_net_cancel(r->id);
        r->state = 3;
        r->ended = 1;
        {
            char mbuf[64];
            snprintf(mbuf, sizeof mbuf,
                     "stream cancelled id=%d", r->id);
            js_host_marker(mbuf);
        }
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

/* NET-S3: 2 -> 8 sockets per page, matching the
   engine's WS_MAXCONN (ui.c states the resource
   accounting; the 4-slot transport ceiling is
   unchanged) */
#define JS_WS_MAXCONN 8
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
    int csp_blocked; /* CSP-S1: connect-src refused -
                        error+close queued for the tick */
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
        /* CSP-S1: connect-src gates the socket; the
           constructor does not throw (browser rule) -
           error + close(1006) fire from the tick */
        if (!csp_allow_url(CSPD_CONNECT_JS, resolved)) {
            w->taken = 1; /* engine never sees it */
            w->csp_blocked = 1;
        }
        /* PNA-S1: a socket to a more-private address
           space is refused the same way (no preflight
           exists for WebSocket; stated) */
        if (pna_more_private(g_js_url, resolved)) {
            char mbuf[JS_WS_URL_MAX + 64];
            snprintf(mbuf, sizeof mbuf,
                     "PNA blocked websocket url=%s",
                     resolved);
            js_host_marker(mbuf);
            w->taken = 1;
            w->csp_blocked = 1;
        }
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
    js_reanchor_stack();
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

/* ---------- Web Storage (STORAGE-S1) ----------
 * localStorage / sessionStorage over the ui.c host
 * store (origin isolation, quota and persistence live
 * there; see the STORAGE-S1 block in ui.c for the
 * stated semantics). The surface here:
 *  - Storage exotic class: named properties are the
 *    stored keys (get/set/delete/enumerate straight
 *    through to the host store), except the built-in
 *    names length/getItem/setItem/removeItem/clear/key,
 *    which always resolve to the prototype members -
 *    a stored key of the same name is reachable only
 *    via getItem, as in browsers;
 *  - getItem/setItem/removeItem/clear/key/length with
 *    WebIDL argument counts (missing argument throws
 *    TypeError) and ToString conversion of key/value
 *    (null -> "null", 42 -> "42", Symbol throws);
 *    getItem of a missing key and key() out of range
 *    return null;
 *  - key(n): n is truncated toward zero; negative or
 *    >= length returns null (the unsigned-long wrap
 *    for huge n is not modelled, stated);
 *  - quota failure throws an Error named
 *    "QuotaExceededError" with legacy code 22 (no
 *    DOMException class, stated);
 *  - window.Storage exists and instances pass
 *    instanceof; calling it throws TypeError
 *    ("Illegal constructor"), as in browsers.
 * Fresh objects per page realm; the backing store is
 * host-side, so values survive the realm. */
extern int js_host_store_len(int kind);
extern int js_host_store_key(int kind, int idx, char *out,
                             int cap);
extern int js_host_store_get(int kind, const char *key,
                             char *out, int cap);
extern int js_host_store_set(int kind, const char *key,
                             const char *val);
extern void js_host_store_remove(int kind, const char *key);
extern void js_host_store_clear(int kind);

static JSClassID g_storage_class_id;

static int js_storage_kind(JSContext *ctx, JSValueConst obj)
{
    void *op = JS_GetOpaque(obj, g_storage_class_id);
    (void)ctx;
    if (!op)
        return -1;
    return (int)(uintptr_t)op - 1;
}
static JSValue js_storage_quota_err(JSContext *ctx)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx,
                                   "QuotaExceededError"));
    JS_SetPropertyStr(
        ctx, e, "message",
        JS_NewString(ctx, "storage quota exceeded"));
    JS_SetPropertyStr(ctx, e, "code", JS_NewInt32(ctx, 22));
    return JS_Throw(ctx, e);
}
static int js_storage_is_builtin(const char *name)
{
    static const char *const names[] = {
        "length", "getItem", "setItem",
        "removeItem", "clear", "key",
    };
    size_t i;
    for (i = 0; i < sizeof names / sizeof names[0]; i++)
        if (strcmp(name, names[i]) == 0)
            return 1;
    return 0;
}
static JSValue js_storage_length_get(JSContext *ctx,
                                     JSValueConst this_val)
{
    int kind = js_storage_kind(ctx, this_val);
    if (kind < 0)
        return JS_ThrowTypeError(ctx, "not a Storage");
    return JS_NewInt32(ctx, js_host_store_len(kind));
}
static JSValue js_storage_get_item(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    int kind = js_storage_kind(ctx, this_val), n;
    const char *key;
    char buf[4200];
    JSValue r;
    if (kind < 0)
        return JS_ThrowTypeError(ctx, "not a Storage");
    if (argc < 1)
        return JS_ThrowTypeError(
            ctx, "getItem requires 1 argument");
    key = JS_ToCString(ctx, argv[0]);
    if (!key)
        return JS_EXCEPTION;
    n = js_host_store_get(kind, key, buf, (int)sizeof buf);
    JS_FreeCString(ctx, key);
    if (n < 0)
        return JS_NULL;
    r = JS_NewStringLen(ctx, buf, (size_t)n);
    return r;
}
static JSValue js_storage_set_item(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    int kind = js_storage_kind(ctx, this_val), rc;
    const char *key, *val;
    if (kind < 0)
        return JS_ThrowTypeError(ctx, "not a Storage");
    if (argc < 2)
        return JS_ThrowTypeError(
            ctx, "setItem requires 2 arguments");
    key = JS_ToCString(ctx, argv[0]);
    if (!key)
        return JS_EXCEPTION;
    val = JS_ToCString(ctx, argv[1]);
    if (!val) {
        JS_FreeCString(ctx, key);
        return JS_EXCEPTION;
    }
    rc = js_host_store_set(kind, key, val);
    JS_FreeCString(ctx, key);
    JS_FreeCString(ctx, val);
    if (rc != 0)
        return js_storage_quota_err(ctx);
    return JS_UNDEFINED;
}
static JSValue js_storage_remove_item(JSContext *ctx,
                                      JSValueConst this_val,
                                      int argc,
                                      JSValueConst *argv)
{
    int kind = js_storage_kind(ctx, this_val);
    const char *key;
    if (kind < 0)
        return JS_ThrowTypeError(ctx, "not a Storage");
    if (argc < 1)
        return JS_ThrowTypeError(
            ctx, "removeItem requires 1 argument");
    key = JS_ToCString(ctx, argv[0]);
    if (!key)
        return JS_EXCEPTION;
    js_host_store_remove(kind, key);
    JS_FreeCString(ctx, key);
    return JS_UNDEFINED;
}
static JSValue js_storage_clear(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    int kind = js_storage_kind(ctx, this_val);
    (void)argc;
    (void)argv;
    if (kind < 0)
        return JS_ThrowTypeError(ctx, "not a Storage");
    js_host_store_clear(kind);
    return JS_UNDEFINED;
}
static JSValue js_storage_key(JSContext *ctx,
                              JSValueConst this_val, int argc,
                              JSValueConst *argv)
{
    int kind = js_storage_kind(ctx, this_val), n;
    double d;
    char buf[4200];
    if (kind < 0)
        return JS_ThrowTypeError(ctx, "not a Storage");
    if (argc < 1)
        return JS_ThrowTypeError(
            ctx, "key requires 1 argument");
    if (JS_ToFloat64(ctx, &d, argv[0]) != 0)
        return JS_EXCEPTION;
    if (!(d >= 0) || d >= 2147483647.0)
        return JS_NULL;
    n = js_host_store_key(kind, (int)d, buf,
                          (int)sizeof buf);
    if (n < 0)
        return JS_NULL;
    return JS_NewStringLen(ctx, buf, (size_t)n);
}
static const JSCFunctionListEntry js_storage_proto_funcs[] = {
    JS_CGETSET_DEF("length", js_storage_length_get,
                   js_noop_set),
    JS_CFUNC_DEF("getItem", 1, js_storage_get_item),
    JS_CFUNC_DEF("setItem", 2, js_storage_set_item),
    JS_CFUNC_DEF("removeItem", 1, js_storage_remove_item),
    JS_CFUNC_DEF("clear", 0, js_storage_clear),
    JS_CFUNC_DEF("key", 1, js_storage_key),
};
static int js_storage_get_own(JSContext *ctx,
                              JSPropertyDescriptor *desc,
                              JSValueConst obj, JSAtom prop)
{
    int kind = js_storage_kind(ctx, obj), bad, n;
    const char *name;
    char buf[4200];
    if (kind < 0)
        return 0;
    name = js_ds_atom_str(ctx, prop, &bad);
    if (bad)
        return 0;
    if (js_storage_is_builtin(name)) {
        JS_FreeCString(ctx, name);
        return 0;
    }
    n = js_host_store_get(kind, name, buf, (int)sizeof buf);
    JS_FreeCString(ctx, name);
    if (n < 0)
        return 0;
    if (desc) {
        desc->flags = JS_PROP_CONFIGURABLE |
                      JS_PROP_ENUMERABLE | JS_PROP_WRITABLE;
        desc->value = JS_NewStringLen(ctx, buf, (size_t)n);
        desc->getter = JS_UNDEFINED;
        desc->setter = JS_UNDEFINED;
    }
    return 1;
}
static int js_storage_get_names(JSContext *ctx,
                                JSPropertyEnum **ptab,
                                uint32_t *plen,
                                JSValueConst obj)
{
    int kind = js_storage_kind(ctx, obj), cnt, i;
    JSPropertyEnum *tab;
    *ptab = 0;
    *plen = 0;
    if (kind < 0)
        return 0;
    cnt = js_host_store_len(kind);
    tab = (JSPropertyEnum *)malloc(
        sizeof(JSPropertyEnum) * (size_t)(cnt > 0 ? cnt : 1));
    if (!tab)
        return -1;
    for (i = 0; i < cnt; i++) {
        char buf[4200];
        int n = js_host_store_key(kind, i, buf,
                                  (int)sizeof buf);
        if (n < 0) {
            int j;
            for (j = 0; j < i; j++)
                JS_FreeAtom(ctx, tab[j].atom);
            free(tab);
            return -1;
        }
        tab[i].atom = JS_NewAtomLen(ctx, buf, (size_t)n);
        tab[i].is_enumerable = 1;
    }
    *ptab = tab;
    *plen = (uint32_t)cnt;
    return 0;
}
static int js_storage_delete(JSContext *ctx,
                             JSValueConst obj, JSAtom prop)
{
    int kind = js_storage_kind(ctx, obj), bad;
    const char *name;
    if (kind < 0)
        return 0;
    name = js_ds_atom_str(ctx, prop, &bad);
    if (bad)
        return 0;
    if (!js_storage_is_builtin(name))
        js_host_store_remove(kind, name);
    JS_FreeCString(ctx, name);
    return 1;
}
static int js_storage_define(JSContext *ctx,
                             JSValueConst this_obj,
                             JSAtom prop, JSValueConst val,
                             JSValueConst getter,
                             JSValueConst setter, int flags)
{
    int kind = js_storage_kind(ctx, this_obj), bad, rc;
    const char *name, *v;
    (void)getter;
    (void)setter;
    if (kind < 0)
        return 0;
    if ((flags & JS_PROP_HAS_GET) ||
        (flags & JS_PROP_HAS_SET))
        return 0; /* no accessors on Storage, stated */
    if (!(flags & JS_PROP_HAS_VALUE))
        return 1;
    name = js_ds_atom_str(ctx, prop, &bad);
    if (bad)
        return 0;
    if (js_storage_is_builtin(name)) {
        JS_FreeCString(ctx, name);
        return 0; /* built-ins are not shadowable */
    }
    v = JS_ToCString(ctx, val);
    if (!v) {
        JS_FreeCString(ctx, name);
        return -1;
    }
    rc = js_host_store_set(kind, name, v);
    JS_FreeCString(ctx, name);
    JS_FreeCString(ctx, v);
    if (rc != 0) {
        js_storage_quota_err(ctx);
        return -1;
    }
    return 1;
}
static JSClassExoticMethods js_storage_exotic = {
    .get_own_property = js_storage_get_own,
    .get_own_property_names = js_storage_get_names,
    .delete_property = js_storage_delete,
    .define_own_property = js_storage_define,
};
static JSValue js_storage_ctor(JSContext *ctx,
                               JSValueConst this_val, int argc,
                               JSValueConst *argv)
{
    (void)this_val;
    (void)argc;
    (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
static void js_storage_install_class(JSContext *ctx)
{
    JSClassDef def;
    JSValue proto, ctor, glob, local, session;
    JS_NewClassID(&g_storage_class_id);
    memset(&def, 0, sizeof def);
    def.class_name = "Storage";
    def.exotic = &js_storage_exotic;
    JS_NewClass(g_rt, g_storage_class_id, &def);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, js_storage_proto_funcs,
        (int)(sizeof js_storage_proto_funcs /
              sizeof js_storage_proto_funcs[0]));
    JS_SetClassProto(ctx, g_storage_class_id, proto);
    ctor = JS_NewCFunction2(ctx, js_storage_ctor, "Storage",
                            0, JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, proto));
    glob = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, glob, "Storage", ctor);
    local = JS_NewObjectClass(ctx, g_storage_class_id);
    JS_SetOpaque(local, (void *)(uintptr_t)1);
    JS_SetPropertyStr(ctx, glob, "localStorage", local);
    session = JS_NewObjectClass(ctx, g_storage_class_id);
    JS_SetOpaque(session, (void *)(uintptr_t)2);
    JS_SetPropertyStr(ctx, glob, "sessionStorage", session);
    JS_FreeValue(ctx, glob);
}

/* ---------- IndexedDB (IDB-S1) ----------
 * Subset over the ui.c host engine (origin isolation,
 * quota and persistence live there; see the IDB-S1 block
 * in ui.c for the stated caps). The surface here:
 *  - indexedDB.open/deleteDatabase/cmp, IDBDatabase
 *    (name/version/objectStoreNames/transaction/
 *    createObjectStore/deleteObjectStore/close),
 *    IDBTransaction (objectStore/abort/commit, mode
 *    readonly/readwrite/versionchange), IDBObjectStore
 *    (put/add/get/getKey/getAll/getAllKeys/delete/
 *    clear/count/createIndex/deleteIndex/index),
 *    IDBIndex (get/getKey/getAll/getAllKeys/count),
 *    IDBKeyRange (only/bound/lowerBound/upperBound/
 *    includes), IDBRequest/IDBOpenDBRequest with
 *    result/error/readyState/source/transaction;
 *    illegal constructors throw TypeError and instances
 *    pass instanceof, as in browsers. Errors are plain
 *    Error objects with the DOM name (no DOMException
 *    class, the STORAGE-S1 rule).
 *  - keys: number (not NaN), string, Date (valid),
 *    ArrayBuffer/Uint8Array (binary), and arrays of
 *    keys nested; ordering number < Date < string <
 *    binary < array, arrays lexicographic. keyPath is
 *    a dotted identifier path (compound array keyPaths
 *    throw SyntaxError, stated). autoIncrement key
 *    generators persist and are not rolled back by an
 *    abort (the spec rule); a numeric key above the
 *    generator advances it.
 *  - values: structured-clone subset - undefined,
 *    null, boolean, number, string, Date, Array, plain
 *    object (own enumerable string keys; class
 *    instances clone as plain objects), ArrayBuffer,
 *    the nine numeric typed arrays, Blob (type+bytes).
 *    Functions, symbols, RegExp, Map/Set and cycles
 *    throw DataCloneError synchronously at put/add;
 *    a serialized value over 4096 bytes throws
 *    QuotaExceededError synchronously (host quota
 *    failures at execution are async request errors).
 *  - async model: requests execute FIFO on the job
 *    queue (microtask timing; the spec task queue is
 *    not modelled, stated). A transaction stays alive
 *    while it has pending requests, including ones
 *    created inside a success handler; it completes
 *    (oncomplete) when the last request's handler has
 *    returned, and creating a request afterwards
 *    throws TransactionInactiveError. Request errors
 *    bubble request -> transaction -> database;
 *    preventDefault() keeps the transaction alive,
 *    otherwise it aborts: queued requests fail with
 *    AbortError and every write of the transaction is
 *    rolled back (undo log), including schema changes
 *    of a versionchange transaction. on* handlers and
 *    addEventListener both work; event objects carry
 *    type/target/currentTarget/preventDefault/
 *    stopPropagation (oldVersion/newVersion on
 *    upgradeneeded).
 *  - OPFS-S1 completed the IDB-S1 residuals: cursors
 *    (openCursor/openKeyCursor on store and index,
 *    continue/continuePrimaryKey is not modelled,
 *    advance, update/delete, all four directions) and
 *    blocked/versionchange. Cursor model (stated): the
 *    key order is snapshotted at the first step, each
 *    step live-reads the record by primary key and
 *    skips records deleted since; records inserted
 *    after the snapshot are not visited. Connections
 *    are registered per page; an upgrade open or
 *    deleteDatabase first fires versionchange at every
 *    other open connection to the same database, then
 *    blocked on the request if any stay open, and the
 *    request is parked until a close() wakes it (no
 *    busy retry). Navigating away mid-transaction
 *    drops queued requests; executed writes stay
 *    (stated). */
extern int js_host_idb_info(const char *name, uint32_t *ver);
extern int js_host_idb_create(const char *name, uint32_t ver);
extern int js_host_idb_set_version(const char *name,
                                   uint32_t ver);
extern int js_host_idb_delete_db(const char *name);
extern int js_host_idb_store_list(const char *db, int idx,
                                  char *out, int cap);
extern int js_host_idb_store_info(const char *db,
                                  const char *store,
                                  char *kp_out, int kp_cap,
                                  int *kp_len, int *autoinc);
extern int js_host_idb_store_add(const char *db,
                                 const char *store,
                                 const char *kp, int autoinc);
extern int js_host_idb_store_del(const char *db,
                                 const char *store);
extern int js_host_idb_index_list(const char *db,
                                  const char *store, int idx,
                                  char *out, int cap,
                                  char *kp_out, int kp_cap,
                                  int *unique, int *multi);
extern int js_host_idb_index_add(const char *db,
                                 const char *store,
                                 const char *name,
                                 const char *kp, int unique,
                                 int multi);
extern int js_host_idb_index_del(const char *db,
                                 const char *store,
                                 const char *name);
extern int js_host_idb_put(const char *db, const char *store,
                           const unsigned char *k, int klen,
                           const unsigned char *v, int vlen,
                           int add_only);
extern int js_host_idb_get(const char *db, const char *store,
                           const unsigned char *k, int klen,
                           unsigned char *out, int cap);
extern int js_host_idb_del(const char *db, const char *store,
                           const unsigned char *k, int klen);
extern int js_host_idb_clear(const char *db,
                             const char *store);
extern int js_host_idb_count(const char *db,
                             const char *store);
extern int js_host_idb_rec(const char *db, const char *store,
                           int idx, unsigned char *kout,
                           int kcap, int *klen,
                           unsigned char *vout, int vcap,
                           int *vlen);
extern uint64_t js_host_idb_keygen_next(const char *db,
                                        const char *store);
extern void js_host_idb_keygen_observe(const char *db,
                                       const char *store,
                                       uint64_t v);

#define IDB_VAL_MAX 4096
#define IDB_KEY_MAX 1024
#define IDB_NAME_MAX 127
#define IDB_LIS_MAX 8
enum {
    IDB_K_FACTORY, IDB_K_DB, IDB_K_TX, IDB_K_STORE,
    IDB_K_INDEX, IDB_K_REQ, IDB_K_RANGE, IDB_K_CURSOR
};
struct idb_lis {
    char type[20];
    JSValue fn;
};
struct idb_hdr {
    int kind;
    int nlis;
    struct idb_lis lis[IDB_LIS_MAX];
};
static JSClassID g_idb_factory_class_id, g_idb_db_class_id,
    g_idb_tx_class_id, g_idb_store_class_id,
    g_idb_index_class_id, g_idb_req_class_id,
    g_idb_openreq_class_id, g_idb_range_class_id,
    g_idb_cursor_class_id, g_idb_cursorval_class_id;

static JSValue idb_err(JSContext *ctx, const char *name,
                       const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name", JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return e;
}
static JSValue idb_throw(JSContext *ctx, const char *name,
                         const char *msg)
{
    return JS_Throw(ctx, idb_err(ctx, name, msg));
}
static void idb_hdr_free(JSRuntime *rt, struct idb_hdr *h)
{
    int i;
    for (i = 0; i < h->nlis; i++)
        JS_FreeValueRT(rt, h->lis[i].fn);
    h->nlis = 0;
}
static JSValue idb_illegal_ctor(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    (void)this_val;
    (void)argc;
    (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
/* add/removeEventListener shared by every IDB object;
   the opaque of each class starts with struct idb_hdr */
static struct idb_hdr *idb_hdr_of(JSContext *ctx,
                                  JSValueConst v)
{
    static const JSClassID *const ids[] = {
        &g_idb_factory_class_id, &g_idb_db_class_id,
        &g_idb_tx_class_id, &g_idb_store_class_id,
        &g_idb_index_class_id, &g_idb_req_class_id,
        &g_idb_openreq_class_id, &g_idb_range_class_id,
        &g_idb_cursor_class_id, &g_idb_cursorval_class_id,
    };
    size_t i;
    (void)ctx;
    for (i = 0; i < sizeof ids / sizeof ids[0]; i++) {
        void *op = JS_GetOpaque(v, *ids[i]);
        if (op)
            return (struct idb_hdr *)op;
    }
    return 0;
}
static JSValue idb_add_listener(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    struct idb_hdr *h = idb_hdr_of(ctx, this_val);
    const char *type;
    int i;
    if (!h || argc < 2 || !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    for (i = 0; i < h->nlis; i++)
        if (strcmp(h->lis[i].type, type) == 0 &&
            JS_VALUE_GET_PTR(h->lis[i].fn) ==
                JS_VALUE_GET_PTR(argv[1])) {
            JS_FreeCString(ctx, type);
            return JS_UNDEFINED;
        }
    if (h->nlis < IDB_LIS_MAX) {
        js_scopy(h->lis[h->nlis].type, type,
                 (int)sizeof h->lis[0].type);
        h->lis[h->nlis].fn = JS_DupValue(ctx, argv[1]);
        h->nlis++;
    }
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static JSValue idb_remove_listener(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    struct idb_hdr *h = idb_hdr_of(ctx, this_val);
    const char *type;
    int i;
    if (!h || argc < 2)
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    for (i = 0; i < h->nlis; i++)
        if (strcmp(h->lis[i].type, type) == 0 &&
            JS_VALUE_GET_PTR(h->lis[i].fn) ==
                JS_VALUE_GET_PTR(argv[1])) {
            JS_FreeValue(ctx, h->lis[i].fn);
            memmove(&h->lis[i], &h->lis[i + 1],
                    (size_t)(h->nlis - i - 1) *
                        sizeof h->lis[0]);
            h->nlis--;
            break;
        }
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static JSValue idb_ev_flag(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv, int magic)
{
    (void)argc;
    (void)argv;
    JS_SetPropertyStr(ctx, this_val,
                      magic ? "__sp" : "__pd",
                      JS_NewBool(ctx, 1));
    return JS_UNDEFINED;
}
/* dispatch an event at target; chain[] lists the bubble
   path starting at target (length nchain). Returns 1 if
   preventDefault was called, 2 if a handler threw (the
   exception is reported and consumed), 0 otherwise;
   both bits may be set. */
static int idb_dispatch(JSContext *ctx, JSValueConst *chain,
                        int nchain, const char *type,
                        uint32_t old_ver, uint32_t new_ver,
                        int has_versions)
{
    JSValue ev = JS_NewObject(ctx);
    char onname[24];
    int i, flags = 0;
    JS_SetPropertyStr(ctx, ev, "type",
                      JS_NewString(ctx, type));
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, chain[0]));
    JS_SetPropertyStr(ctx, ev, "bubbles",
                      JS_NewBool(ctx, nchain > 1));
    JS_SetPropertyStr(ctx, ev, "cancelable",
                      JS_NewBool(ctx, 1));
    if (has_versions) {
        JS_SetPropertyStr(ctx, ev, "oldVersion",
                          JS_NewInt64(ctx, old_ver));
        JS_SetPropertyStr(
            ctx, ev, "newVersion",
            has_versions == 2
                ? JS_NULL
                : JS_NewInt64(ctx, new_ver));
    }
    JS_SetPropertyStr(
        ctx, ev, "preventDefault",
        JS_NewCFunction2(ctx, idb_ev_flag, "preventDefault",
                         0, JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(
        ctx, ev, "stopPropagation",
        JS_NewCFunction2(ctx, idb_ev_flag, "stopPropagation",
                         0, JS_CFUNC_generic_magic, 1));
    snprintf(onname, sizeof onname, "on%s", type);
    for (i = 0; i < nchain; i++) {
        struct idb_hdr *h = idb_hdr_of(ctx, chain[i]);
        JSValue on, r;
        int j, nlis;
        JSValue fns[IDB_LIS_MAX];
        JS_SetPropertyStr(ctx, ev, "currentTarget",
                          JS_DupValue(ctx, chain[i]));
        on = JS_GetPropertyStr(ctx, chain[i], onname);
        if (JS_IsFunction(ctx, on)) {
            r = JS_Call(ctx, on, chain[i], 1, &ev);
            if (JS_IsException(r)) {
                js_report_exception(ctx);
                flags |= 2;
            }
            JS_FreeValue(ctx, r);
        }
        JS_FreeValue(ctx, on);
        nlis = 0;
        if (h)
            for (j = 0; j < h->nlis; j++)
                if (strcmp(h->lis[j].type, type) == 0)
                    fns[nlis++] = JS_DupValue(ctx,
                                              h->lis[j].fn);
        for (j = 0; j < nlis; j++) {
            r = JS_Call(ctx, fns[j], chain[i], 1, &ev);
            if (JS_IsException(r)) {
                js_report_exception(ctx);
                flags |= 2;
            }
            JS_FreeValue(ctx, r);
            JS_FreeValue(ctx, fns[j]);
        }
        r = JS_GetPropertyStr(ctx, ev, "__sp");
        if (JS_ToBool(ctx, r) == 1) {
            JS_FreeValue(ctx, r);
            break;
        }
        JS_FreeValue(ctx, r);
    }
    {
        JSValue r = JS_GetPropertyStr(ctx, ev, "__pd");
        if (JS_ToBool(ctx, r) == 1)
            flags |= 1;
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, ev);
    return flags;
}

/* ----- value serialization (structured-clone subset) -- */
struct idb_w {
    unsigned char *buf;
    int len, cap, err;
};
static void idb_w_bytes(struct idb_w *w, const void *p, int n)
{
    if (w->err)
        return;
    if (w->len + n > w->cap) {
        int ncap = w->cap ? w->cap : 256;
        unsigned char *nb;
        while (ncap < w->len + n)
            ncap *= 2;
        nb = (unsigned char *)realloc(w->buf, (size_t)ncap);
        if (!nb) {
            w->err = 1;
            return;
        }
        w->buf = nb;
        w->cap = ncap;
    }
    memcpy(w->buf + w->len, p, (size_t)n);
    w->len += n;
}
static void idb_w_u8(struct idb_w *w, int v)
{
    unsigned char b = (unsigned char)v;
    idb_w_bytes(w, &b, 1);
}
static void idb_w_u32(struct idb_w *w, uint32_t v)
{
    unsigned char b[4];
    b[0] = (unsigned char)v;
    b[1] = (unsigned char)(v >> 8);
    b[2] = (unsigned char)(v >> 16);
    b[3] = (unsigned char)(v >> 24);
    idb_w_bytes(w, b, 4);
}
static void idb_w_f64(struct idb_w *w, double d)
{
    unsigned char b[8];
    memcpy(b, &d, 8);
    idb_w_bytes(w, b, 8);
}
struct idb_r {
    const unsigned char *buf;
    int len, pos, err;
};
static int idb_r_u8(struct idb_r *r)
{
    if (r->pos + 1 > r->len) {
        r->err = 1;
        return 0;
    }
    return r->buf[r->pos++];
}
static uint32_t idb_r_u32(struct idb_r *r)
{
    uint32_t v = 0;
    int i;
    for (i = 0; i < 4; i++)
        v |= (uint32_t)idb_r_u8(r) << (8 * i);
    return v;
}
static double idb_r_f64(struct idb_r *r)
{
    double d = 0;
    if (r->pos + 8 > r->len) {
        r->err = 1;
        return 0;
    }
    memcpy(&d, r->buf + r->pos, 8);
    r->pos += 8;
    return d;
}
static int idb_is_instance(JSContext *ctx, JSValueConst v,
                           const char *ctor_name)
{
    JSValue glob = JS_GetGlobalObject(ctx);
    JSValue ctor = JS_GetPropertyStr(ctx, glob, ctor_name);
    int r = 0;
    if (JS_IsFunction(ctx, ctor))
        r = JS_IsInstanceOf(ctx, v, ctor);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, glob);
    return r == 1;
}
static const char *const idb_ta_names[] = {
    "Int8Array", "Uint8Array", "Uint8ClampedArray",
    "Int16Array", "Uint16Array", "Int32Array",
    "Uint32Array", "Float32Array", "Float64Array",
};
/* returns 0 ok, -1 not cloneable, -2 exception pending */
static int idb_ser_value(JSContext *ctx, JSValueConst v,
                         struct idb_w *w, int depth,
                         void **seen, int nseen)
{
    int tag = JS_VALUE_GET_TAG(v);
    if (depth > 32)
        return -1;
    if (tag == JS_TAG_UNDEFINED) {
        idb_w_u8(w, 'u');
        return 0;
    }
    if (tag == JS_TAG_NULL) {
        idb_w_u8(w, 'n');
        return 0;
    }
    if (tag == JS_TAG_BOOL) {
        idb_w_u8(w, JS_ToBool(ctx, v) ? 't' : 'f');
        return 0;
    }
    if (tag == JS_TAG_INT || tag == JS_TAG_FLOAT64) {
        double d;
        JS_ToFloat64(ctx, &d, v);
        idb_w_u8(w, 'd');
        idb_w_f64(w, d);
        return 0;
    }
    if (tag == JS_TAG_STRING) {
        size_t slen;
        const char *s = JS_ToCStringLen(ctx, &slen, v);
        if (!s)
            return -2;
        idb_w_u8(w, 's');
        idb_w_u32(w, (uint32_t)slen);
        idb_w_bytes(w, s, (int)slen);
        JS_FreeCString(ctx, s);
        return 0;
    }
    if (tag != JS_TAG_OBJECT)
        return -1; /* symbol, bigint, ... */
    if (JS_IsFunction(ctx, v))
        return -1;
    {
        void *ptr = JS_VALUE_GET_PTR(v);
        int i;
        struct js_blob *blob;
        for (i = 0; i < nseen; i++)
            if (seen[i] == ptr)
                return -1; /* cycle */
        if (nseen >= 64)
            return -1;
        blob = (struct js_blob *)JS_GetOpaque(
            v, g_blob_class_id);
        if (blob) {
            int tl = (int)strlen(blob->type);
            idb_w_u8(w, 'b');
            idb_w_u32(w, (uint32_t)tl);
            idb_w_bytes(w, blob->type, tl);
            idb_w_u32(w, (uint32_t)blob->len);
            idb_w_bytes(w, blob->data, (int)blob->len);
            return 0;
        }
        if (idb_is_instance(ctx, v, "Date")) {
            JSValue t = JS_GetPropertyStr(ctx, v, "getTime");
            JSValue r = JS_Call(ctx, t, v, 0, 0);
            double d;
            JS_FreeValue(ctx, t);
            if (JS_IsException(r))
                return -2;
            JS_ToFloat64(ctx, &d, r);
            JS_FreeValue(ctx, r);
            idb_w_u8(w, 'D');
            idb_w_f64(w, d);
            return 0;
        }
        if (idb_is_instance(ctx, v, "ArrayBuffer")) {
            size_t blen;
            uint8_t *p = JS_GetArrayBuffer(ctx, &blen, v);
            if (!p) {
                JSValue e = JS_GetException(ctx);
                JS_FreeValue(ctx, e);
                return -1;
            }
            idb_w_u8(w, 'B');
            idb_w_u32(w, (uint32_t)blen);
            idb_w_bytes(w, p, (int)blen);
            return 0;
        }
        for (i = 0; i < 9; i++) {
            if (idb_is_instance(ctx, v, idb_ta_names[i])) {
                size_t off, blen, bpe;
                JSValue buf = JS_GetTypedArrayBuffer(
                    ctx, v, &off, &blen, &bpe);
                size_t alen;
                uint8_t *p;
                if (JS_IsException(buf)) {
                    JSValue e = JS_GetException(ctx);
                    JS_FreeValue(ctx, e);
                    return -1;
                }
                p = JS_GetArrayBuffer(ctx, &alen, buf);
                if (!p) {
                    JSValue e = JS_GetException(ctx);
                    JS_FreeValue(ctx, e);
                    JS_FreeValue(ctx, buf);
                    return -1;
                }
                idb_w_u8(w, 'y');
                idb_w_u8(w, i);
                idb_w_u32(w, (uint32_t)blen);
                idb_w_bytes(w, p + off, (int)blen);
                JS_FreeValue(ctx, buf);
                return 0;
            }
        }
        if (idb_is_instance(ctx, v, "RegExp") ||
            idb_is_instance(ctx, v, "Map") ||
            idb_is_instance(ctx, v, "Set") ||
            idb_is_instance(ctx, v, "WeakMap") ||
            idb_is_instance(ctx, v, "WeakSet") ||
            idb_is_instance(ctx, v, "Promise") ||
            idb_is_instance(ctx, v, "Error"))
            return -1;
        seen[nseen] = ptr;
        if (JS_IsArray(ctx, v)) {
            JSValue lv = JS_GetPropertyStr(ctx, v, "length");
            int64_t n = 0, k;
            if (JS_IsException(lv))
                return -2;
            JS_ToInt64(ctx, &n, lv);
            JS_FreeValue(ctx, lv);
            if (n < 0 || n > 100000)
                return -1;
            idb_w_u8(w, 'a');
            idb_w_u32(w, (uint32_t)n);
            for (k = 0; k < n; k++) {
                JSValue item = JS_GetPropertyUint32(
                    ctx, v, (uint32_t)k);
                int rc;
                if (JS_IsException(item))
                    return -2;
                rc = idb_ser_value(ctx, item, w, depth + 1,
                                   seen, nseen + 1);
                JS_FreeValue(ctx, item);
                if (rc)
                    return rc;
            }
            return 0;
        }
        {
            JSPropertyEnum *tab = 0;
            uint32_t count = 0, k;
            struct idb_w body = {0, 0, 0, 0};
            int nprops = 0, rc = 0;
            if (JS_GetOwnPropertyNames(
                    ctx, &tab, &count, v,
                    JS_GPN_STRING_MASK |
                        JS_GPN_ENUM_ONLY) < 0)
                return -2;
            for (k = 0; k < count && !rc; k++) {
                const char *name =
                    JS_AtomToCString(ctx, tab[k].atom);
                JSValue item;
                if (!name) {
                    rc = -2;
                    break;
                }
                item = JS_GetProperty(ctx, v, tab[k].atom);
                if (JS_IsException(item)) {
                    JS_FreeCString(ctx, name);
                    rc = -2;
                    break;
                }
                idb_w_u32(&body, (uint32_t)strlen(name));
                idb_w_bytes(&body, name, (int)strlen(name));
                JS_FreeCString(ctx, name);
                rc = idb_ser_value(ctx, item, &body,
                                   depth + 1, seen,
                                   nseen + 1);
                JS_FreeValue(ctx, item);
                if (!rc)
                    nprops++;
            }
            for (k = 0; k < count; k++)
                JS_FreeAtom(ctx, tab[k].atom);
            free(tab);
            if (rc) {
                free(body.buf);
                return rc;
            }
            idb_w_u8(w, 'o');
            idb_w_u32(w, (uint32_t)nprops);
            idb_w_bytes(w, body.buf, body.len);
            free(body.buf);
            return 0;
        }
    }
}
static JSValue idb_deser_value(JSContext *ctx,
                               struct idb_r *r, int depth)
{
    int tag;
    if (depth > 32) {
        r->err = 1;
        return JS_UNDEFINED;
    }
    tag = idb_r_u8(r);
    switch (tag) {
    case 'u':
        return JS_UNDEFINED;
    case 'n':
        return JS_NULL;
    case 't':
        return JS_NewBool(ctx, 1);
    case 'f':
        return JS_NewBool(ctx, 0);
    case 'd':
        return JS_NewFloat64(ctx, idb_r_f64(r));
    case 's': {
        uint32_t n = idb_r_u32(r);
        JSValue v;
        if (r->err || r->pos + (int)n > r->len) {
            r->err = 1;
            return JS_UNDEFINED;
        }
        v = JS_NewStringLen(ctx, (const char *)r->buf +
                                     r->pos, n);
        r->pos += (int)n;
        return v;
    }
    case 'D': {
        double ms = idb_r_f64(r);
        JSValue glob = JS_GetGlobalObject(ctx);
        JSValue ctor = JS_GetPropertyStr(ctx, glob, "Date");
        JSValue arg = JS_NewFloat64(ctx, ms);
        JSValue v = JS_CallConstructor(ctx, ctor, 1, &arg);
        JS_FreeValue(ctx, arg);
        JS_FreeValue(ctx, ctor);
        JS_FreeValue(ctx, glob);
        return v;
    }
    case 'B': {
        uint32_t n = idb_r_u32(r);
        if (r->err || r->pos + (int)n > r->len) {
            r->err = 1;
            return JS_UNDEFINED;
        }
        {
            JSValue v = JS_NewArrayBufferCopy(
                ctx, r->buf + r->pos, n);
            r->pos += (int)n;
            return v;
        }
    }
    case 'y': {
        int code = idb_r_u8(r);
        uint32_t n = idb_r_u32(r);
        JSValue buf, glob, ctor, v;
        if (r->err || code > 8 || r->pos + (int)n > r->len) {
            r->err = 1;
            return JS_UNDEFINED;
        }
        buf = JS_NewArrayBufferCopy(ctx, r->buf + r->pos, n);
        r->pos += (int)n;
        glob = JS_GetGlobalObject(ctx);
        ctor = JS_GetPropertyStr(ctx, glob,
                                 idb_ta_names[code]);
        v = JS_CallConstructor(ctx, ctor, 1, &buf);
        JS_FreeValue(ctx, buf);
        JS_FreeValue(ctx, ctor);
        JS_FreeValue(ctx, glob);
        return v;
    }
    case 'b': {
        uint32_t tl = idb_r_u32(r);
        char type[64];
        uint32_t n;
        unsigned char *data;
        if (r->err || tl >= sizeof type ||
            r->pos + (int)tl > r->len) {
            r->err = 1;
            return JS_UNDEFINED;
        }
        memcpy(type, r->buf + r->pos, tl);
        type[tl] = 0;
        r->pos += (int)tl;
        n = idb_r_u32(r);
        if (r->err || r->pos + (int)n > r->len) {
            r->err = 1;
            return JS_UNDEFINED;
        }
        data = (unsigned char *)malloc(n ? n : 1);
        if (!data)
            return JS_ThrowOutOfMemory(ctx);
        memcpy(data, r->buf + r->pos, n);
        r->pos += (int)n;
        return js_blob_wrap(ctx, data, n, type);
    }
    case 'a': {
        uint32_t n = idb_r_u32(r), k;
        JSValue v = JS_NewArray(ctx);
        if (n > 100000) {
            r->err = 1;
            JS_FreeValue(ctx, v);
            return JS_UNDEFINED;
        }
        for (k = 0; k < n; k++) {
            JSValue item =
                idb_deser_value(ctx, r, depth + 1);
            if (r->err) {
                JS_FreeValue(ctx, item);
                JS_FreeValue(ctx, v);
                return JS_UNDEFINED;
            }
            JS_SetPropertyUint32(ctx, v, k, item);
        }
        return v;
    }
    case 'o': {
        uint32_t n = idb_r_u32(r), k;
        JSValue v = JS_NewObject(ctx);
        if (n > 100000) {
            r->err = 1;
            JS_FreeValue(ctx, v);
            return JS_UNDEFINED;
        }
        for (k = 0; k < n; k++) {
            uint32_t nl = idb_r_u32(r);
            char *name;
            JSValue item;
            if (r->err || r->pos + (int)nl > r->len) {
                r->err = 1;
                JS_FreeValue(ctx, v);
                return JS_UNDEFINED;
            }
            name = (char *)malloc(nl + 1);
            if (!name) {
                JS_FreeValue(ctx, v);
                return JS_ThrowOutOfMemory(ctx);
            }
            memcpy(name, r->buf + r->pos, nl);
            name[nl] = 0;
            r->pos += (int)nl;
            item = idb_deser_value(ctx, r, depth + 1);
            if (r->err) {
                free(name);
                JS_FreeValue(ctx, item);
                JS_FreeValue(ctx, v);
                return JS_UNDEFINED;
            }
            JS_SetPropertyStr(ctx, v, name, item);
            free(name);
        }
        return v;
    }
    default:
        r->err = 1;
        return JS_UNDEFINED;
    }
}

/* ----- keys ----- */
/* rank: 1 number, 2 Date, 3 string, 4 binary, 5 array;
   -1 invalid key */
static int idb_key_rank(JSContext *ctx, JSValueConst v)
{
    int tag = JS_VALUE_GET_TAG(v);
    if (tag == JS_TAG_INT || tag == JS_TAG_FLOAT64) {
        double d;
        JS_ToFloat64(ctx, &d, v);
        return d != d ? -1 : 1;
    }
    if (tag == JS_TAG_STRING)
        return 3;
    if (tag != JS_TAG_OBJECT || JS_IsFunction(ctx, v))
        return -1;
    if (JS_IsArray(ctx, v))
        return 5;
    if (idb_is_instance(ctx, v, "Date")) {
        JSValue t = JS_GetPropertyStr(ctx, v, "getTime");
        JSValue r = JS_Call(ctx, t, v, 0, 0);
        double d = 0;
        JS_FreeValue(ctx, t);
        if (JS_IsException(r)) {
            JSValue e = JS_GetException(ctx);
            JS_FreeValue(ctx, e);
            return -1;
        }
        JS_ToFloat64(ctx, &d, r);
        JS_FreeValue(ctx, r);
        return d != d ? -1 : 2;
    }
    if (idb_is_instance(ctx, v, "ArrayBuffer") ||
        idb_is_instance(ctx, v, "Uint8Array"))
        return 4;
    return -1;
}
static int idb_key_valid(JSContext *ctx, JSValueConst v,
                         int depth)
{
    int rank;
    if (depth > 16)
        return 0;
    rank = idb_key_rank(ctx, v);
    if (rank < 0)
        return 0;
    if (rank == 5) {
        JSValue lv = JS_GetPropertyStr(ctx, v, "length");
        int64_t n = 0, k;
        JS_ToInt64(ctx, &n, lv);
        JS_FreeValue(ctx, lv);
        if (n < 0 || n > 1024)
            return 0;
        for (k = 0; k < n; k++) {
            JSValue item =
                JS_GetPropertyUint32(ctx, v, (uint32_t)k);
            int ok = !JS_IsException(item) &&
                     idb_key_valid(ctx, item, depth + 1);
            JS_FreeValue(ctx, item);
            if (!ok)
                return 0;
        }
    }
    return 1;
}
/* encode a validated key; canonical so equality is
   memcmp (-0 normalized to 0) */
static void idb_key_encode(JSContext *ctx, JSValueConst v,
                           struct idb_w *w)
{
    int rank = idb_key_rank(ctx, v);
    if (rank == 1) {
        double d;
        JS_ToFloat64(ctx, &d, v);
        if (d == 0)
            d = 0;
        idb_w_u8(w, 'd');
        idb_w_f64(w, d);
    } else if (rank == 2) {
        JSValue t = JS_GetPropertyStr(ctx, v, "getTime");
        JSValue r = JS_Call(ctx, t, v, 0, 0);
        double d = 0;
        JS_FreeValue(ctx, t);
        JS_ToFloat64(ctx, &d, r);
        JS_FreeValue(ctx, r);
        idb_w_u8(w, 'D');
        idb_w_f64(w, d);
    } else if (rank == 3) {
        size_t slen;
        const char *s = JS_ToCStringLen(ctx, &slen, v);
        idb_w_u8(w, 's');
        idb_w_u32(w, (uint32_t)slen);
        if (s) {
            idb_w_bytes(w, s, (int)slen);
            JS_FreeCString(ctx, s);
        }
    } else if (rank == 4) {
        if (idb_is_instance(ctx, v, "ArrayBuffer")) {
            size_t blen;
            uint8_t *p = JS_GetArrayBuffer(ctx, &blen, v);
            idb_w_u8(w, 'B');
            idb_w_u32(w, (uint32_t)(p ? blen : 0));
            if (p)
                idb_w_bytes(w, p, (int)blen);
            else {
                JSValue e = JS_GetException(ctx);
                JS_FreeValue(ctx, e);
            }
        } else {
            size_t off, blen, bpe, alen;
            JSValue buf = JS_GetTypedArrayBuffer(ctx, v, &off,
                                                 &blen, &bpe);
            uint8_t *p = 0;
            if (!JS_IsException(buf))
                p = JS_GetArrayBuffer(ctx, &alen, buf);
            idb_w_u8(w, 'B');
            idb_w_u32(w, (uint32_t)(p ? blen : 0));
            if (p)
                idb_w_bytes(w, p + off, (int)blen);
            if (JS_IsException(buf)) {
                JSValue e = JS_GetException(ctx);
                JS_FreeValue(ctx, e);
            } else
                JS_FreeValue(ctx, buf);
        }
    } else if (rank == 5) {
        JSValue lv = JS_GetPropertyStr(ctx, v, "length");
        int64_t n = 0, k;
        JS_ToInt64(ctx, &n, lv);
        JS_FreeValue(ctx, lv);
        idb_w_u8(w, 'a');
        idb_w_u32(w, (uint32_t)n);
        for (k = 0; k < n; k++) {
            JSValue item =
                JS_GetPropertyUint32(ctx, v, (uint32_t)k);
            idb_key_encode(ctx, item, w);
            JS_FreeValue(ctx, item);
        }
    }
}
static JSValue idb_key_decode(JSContext *ctx, struct idb_r *r)
{
    /* key blobs share the value tag space for d/D/s/B/a */
    return idb_deser_value(ctx, r, 0);
}
static double idb_date_ms(JSContext *ctx, JSValueConst v)
{
    JSValue t = JS_GetPropertyStr(ctx, v, "getTime");
    JSValue r = JS_Call(ctx, t, v, 0, 0);
    double d = 0;
    JS_FreeValue(ctx, t);
    if (!JS_IsException(r))
        JS_ToFloat64(ctx, &d, r);
    else {
        JSValue e = JS_GetException(ctx);
        JS_FreeValue(ctx, e);
    }
    JS_FreeValue(ctx, r);
    return d;
}
static int idb_key_cmp_js(JSContext *ctx, JSValueConst a,
                          JSValueConst b)
{
    int ra = idb_key_rank(ctx, a), rb = idb_key_rank(ctx, b);
    if (ra != rb)
        return ra < rb ? -1 : 1;
    if (ra == 1) {
        double da, db;
        JS_ToFloat64(ctx, &da, a);
        JS_ToFloat64(ctx, &db, b);
        return da < db ? -1 : da > db ? 1 : 0;
    }
    if (ra == 2) {
        double da = idb_date_ms(ctx, a);
        double db = idb_date_ms(ctx, b);
        return da < db ? -1 : da > db ? 1 : 0;
    }
    if (ra == 3) {
        size_t la, lb, n;
        const char *sa = JS_ToCStringLen(ctx, &la, a);
        const char *sb = JS_ToCStringLen(ctx, &lb, b);
        int c = 0;
        if (sa && sb) {
            n = la < lb ? la : lb;
            c = memcmp(sa, sb, n);
            if (c == 0)
                c = la < lb ? -1 : la > lb ? 1 : 0;
            else
                c = c < 0 ? -1 : 1;
        }
        if (sa)
            JS_FreeCString(ctx, sa);
        if (sb)
            JS_FreeCString(ctx, sb);
        return c;
    }
    if (ra == 4) {
        /* compare via canonical encodings */
        struct idb_w wa = {0, 0, 0, 0}, wb = {0, 0, 0, 0};
        int c, n;
        idb_key_encode(ctx, a, &wa);
        idb_key_encode(ctx, b, &wb);
        /* skip tag + length */
        n = (wa.len - 5) < (wb.len - 5) ? wa.len - 5
                                        : wb.len - 5;
        c = n > 0 ? memcmp(wa.buf + 5, wb.buf + 5,
                           (size_t)n) : 0;
        if (c == 0)
            c = wa.len < wb.len ? -1 : wa.len > wb.len ? 1 : 0;
        else
            c = c < 0 ? -1 : 1;
        free(wa.buf);
        free(wb.buf);
        return c;
    }
    /* arrays, lexicographic */
    {
        JSValue la = JS_GetPropertyStr(ctx, a, "length");
        JSValue lb = JS_GetPropertyStr(ctx, b, "length");
        int64_t na = 0, nb = 0, k, n;
        JS_ToInt64(ctx, &na, la);
        JS_ToInt64(ctx, &nb, lb);
        JS_FreeValue(ctx, la);
        JS_FreeValue(ctx, lb);
        n = na < nb ? na : nb;
        for (k = 0; k < n; k++) {
            JSValue ia =
                JS_GetPropertyUint32(ctx, a, (uint32_t)k);
            JSValue ib =
                JS_GetPropertyUint32(ctx, b, (uint32_t)k);
            int c = idb_key_cmp_js(ctx, ia, ib);
            JS_FreeValue(ctx, ia);
            JS_FreeValue(ctx, ib);
            if (c)
                return c;
        }
        return na < nb ? -1 : na > nb ? 1 : 0;
    }
}
/* keyPath: dotted identifier segments (ASCII subset) */
static int idb_kp_valid(const char *kp)
{
    const char *p = kp;
    if (!*p)
        return 0;
    for (;;) {
        if (!((*p >= 'A' && *p <= 'Z') ||
              (*p >= 'a' && *p <= 'z') || *p == '_' ||
              *p == '$'))
            return 0;
        p++;
        while ((*p >= 'A' && *p <= 'Z') ||
               (*p >= 'a' && *p <= 'z') ||
               (*p >= '0' && *p <= '9') || *p == '_' ||
               *p == '$')
            p++;
        if (*p == 0)
            return 1;
        if (*p != '.')
            return 0;
        p++;
    }
}
/* extract keyPath from value; *found=0 when any step is
   missing or not an object. Caller frees the result. */
static JSValue idb_kp_extract(JSContext *ctx, JSValueConst v,
                              const char *kp, int *found)
{
    JSValue cur = JS_DupValue(ctx, v);
    const char *p = kp;
    *found = 0;
    for (;;) {
        const char *dot = strchr(p, '.');
        int n = dot ? (int)(dot - p) : (int)strlen(p);
        char seg[64];
        JSValue next;
        if (n <= 0 || n >= (int)sizeof seg ||
            JS_VALUE_GET_TAG(cur) != JS_TAG_OBJECT) {
            JS_FreeValue(ctx, cur);
            return JS_UNDEFINED;
        }
        memcpy(seg, p, (size_t)n);
        seg[n] = 0;
        next = JS_GetPropertyStr(ctx, cur, seg);
        JS_FreeValue(ctx, cur);
        if (JS_IsException(next) ||
            JS_VALUE_GET_TAG(next) == JS_TAG_UNDEFINED) {
            JS_FreeValue(ctx, next);
            return JS_UNDEFINED;
        }
        cur = next;
        if (!dot)
            break;
        p = dot + 1;
    }
    *found = 1;
    return cur;
}
/* set keyPath on value (autoIncrement injection);
   intermediate steps must already be objects */
static int idb_kp_inject(JSContext *ctx, JSValueConst v,
                         const char *kp, JSValueConst key)
{
    JSValue cur = JS_DupValue(ctx, v);
    const char *p = kp;
    for (;;) {
        const char *dot = strchr(p, '.');
        int n = dot ? (int)(dot - p) : (int)strlen(p);
        char seg[64];
        if (n <= 0 || n >= (int)sizeof seg ||
            JS_VALUE_GET_TAG(cur) != JS_TAG_OBJECT) {
            JS_FreeValue(ctx, cur);
            return -1;
        }
        memcpy(seg, p, (size_t)n);
        seg[n] = 0;
        if (!dot) {
            int rc = JS_SetPropertyStr(
                ctx, cur, seg, JS_DupValue(ctx, key));
            JS_FreeValue(ctx, cur);
            return rc < 0 ? -1 : 0;
        }
        {
            JSValue next = JS_GetPropertyStr(ctx, cur, seg);
            JS_FreeValue(ctx, cur);
            if (JS_IsException(next) ||
                JS_VALUE_GET_TAG(next) != JS_TAG_OBJECT) {
                JS_FreeValue(ctx, next);
                return -1;
            }
            cur = next;
        }
        p = dot + 1;
    }
}

/* ----- IDB objects ----- */
struct idb_dbobj {
    struct idb_hdr h;
    char name[IDB_NAME_MAX + 1];
    uint32_t version;
    int closed;
    JSValue vc_tx; /* live versionchange tx or UNDEFINED */
};
struct idb_snap_rec {
    unsigned char *k, *v;
    int klen, vlen;
};
enum {
    IDB_U_PUT, IDB_U_DEL, IDB_U_CLEAR, IDB_U_STORE_ADD,
    IDB_U_STORE_DEL, IDB_U_INDEX_ADD, IDB_U_INDEX_DEL,
    IDB_U_DB_CREATE, IDB_U_VERSION
};
struct idb_undo {
    int type;
    char store[64];
    char name[64]; /* index name */
    unsigned char *k, *v;
    int klen, vlen, existed;
    char kp[128];
    int kp_len; /* -1 none */
    int autoinc, unique, multi;
    uint32_t version;
    struct idb_snap_rec *snap;
    int nsnap;
    char idxname[4][64];
    char idxkp[4][128];
    int idxflags[4];
    int nidx;
};
enum { IDB_MODE_RO, IDB_MODE_RW, IDB_MODE_VC };
enum { IDB_TX_ACTIVE, IDB_TX_DONE, IDB_TX_ABORTED };
struct idb_txobj {
    struct idb_hdr h;
    JSValue db;
    char dbname[IDB_NAME_MAX + 1];
    int mode, state, pending, committing;
    char scope[6][64];
    int nscope;
    struct idb_undo *undo;
    int nundo, capundo;
    JSValue open_req; /* vc tx: request to finish */
    JSValue err;      /* abort error or NULL */
};
struct idb_storeobj {
    struct idb_hdr h;
    JSValue db, tx;
    char dbname[IDB_NAME_MAX + 1];
    char name[64];
};
struct idb_indexobj {
    struct idb_hdr h;
    JSValue db, tx;
    char dbname[IDB_NAME_MAX + 1];
    char store[64];
    char name[64];
    char kp[128];
    int unique, multi;
};
enum {
    IDB_OP_OPEN, IDB_OP_DELETE_DB, IDB_OP_PUT, IDB_OP_GET,
    IDB_OP_GETALL, IDB_OP_COUNT, IDB_OP_DELETE,
    IDB_OP_CLEAR, IDB_OP_CURSOR
};
enum {
    IDB_DIR_NEXT, IDB_DIR_PREV, IDB_DIR_NEXTUNIQUE,
    IDB_DIR_PREVUNIQUE
};
struct idb_reqobj {
    struct idb_hdr h;
    JSValue tx, source;
    int ready; /* 0 pending, 1 done */
    JSValue result, error;
    int op;
    char dbname[IDB_NAME_MAX + 1];
    char store[64];
    char index[64]; /* "" = store operation */
    int add_only, key_only;
    unsigned char *key;
    int keylen; /* -1: no exact key (range query) */
    unsigned char *val;
    int vallen;
    int has_lo, lo_open, has_hi, hi_open;
    unsigned char *lo, *hi;
    int lolen, hilen;
    int64_t count; /* getAll limit, 0 = all */
    uint32_t open_version; /* 0 = unspecified */
    int open_done;         /* success/error delivered */
    /* OPFS-S1 cursor state */
    int cur_dir;
    struct idb_cursorobj *cur;
    int cur_step; /* 0 first, 1 continue, 2 advance */
    int64_t cur_adv;
    unsigned char *cur_key; /* continue(key), encoded */
    int cur_keylen;         /* -1: plain continue */
    /* OPFS-S1 blocked state */
    int vc_sent, blocked_sent;
};
struct idb_cur_ent {
    unsigned char *pk;
    int pklen;
    JSValue key;  /* cursor key (index key or pk) */
    JSValue pkey; /* primary key */
};
struct idb_cursorobj {
    struct idb_hdr h;
    JSValue request, source;
    char dbname[IDB_NAME_MAX + 1];
    char store[64];
    char index[64];
    int dir, key_only, started, done, busy;
    struct idb_cur_ent *ents; /* ascending key snapshot */
    int nent, pos;            /* pos: next index to try */
    JSValue cur_key, cur_pkey, cur_value;
};
struct idb_rangeobj {
    struct idb_hdr h;
    int has_lo, lo_open, has_hi, hi_open;
    unsigned char *lo, *hi;
    int lolen, hilen;
};
static void idb_undo_free_entry(struct idb_undo *u)
{
    int i;
    free(u->k);
    free(u->v);
    for (i = 0; i < u->nsnap; i++) {
        free(u->snap[i].k);
        free(u->snap[i].v);
    }
    free(u->snap);
    u->k = u->v = 0;
    u->snap = 0;
    u->nsnap = 0;
}
static void idb_db_finalizer(JSRuntime *rt, JSValue val)
{
    struct idb_dbobj *d =
        (struct idb_dbobj *)JS_GetOpaque(val,
                                         g_idb_db_class_id);
    if (!d)
        return;
    idb_hdr_free(rt, &d->h);
    JS_FreeValueRT(rt, d->vc_tx);
    free(d);
}
static void idb_tx_finalizer(JSRuntime *rt, JSValue val)
{
    struct idb_txobj *t =
        (struct idb_txobj *)JS_GetOpaque(val,
                                         g_idb_tx_class_id);
    int i;
    if (!t)
        return;
    idb_hdr_free(rt, &t->h);
    JS_FreeValueRT(rt, t->db);
    JS_FreeValueRT(rt, t->open_req);
    JS_FreeValueRT(rt, t->err);
    for (i = 0; i < t->nundo; i++)
        idb_undo_free_entry(&t->undo[i]);
    free(t->undo);
    free(t);
}
static void idb_store_finalizer(JSRuntime *rt, JSValue val)
{
    struct idb_storeobj *s = (struct idb_storeobj *)
        JS_GetOpaque(val, g_idb_store_class_id);
    if (!s)
        return;
    idb_hdr_free(rt, &s->h);
    JS_FreeValueRT(rt, s->db);
    JS_FreeValueRT(rt, s->tx);
    free(s);
}
static void idb_index_finalizer(JSRuntime *rt, JSValue val)
{
    struct idb_indexobj *s = (struct idb_indexobj *)
        JS_GetOpaque(val, g_idb_index_class_id);
    if (!s)
        return;
    idb_hdr_free(rt, &s->h);
    JS_FreeValueRT(rt, s->db);
    JS_FreeValueRT(rt, s->tx);
    free(s);
}
static void idb_req_finalizer(JSRuntime *rt, JSValue val)
{
    struct idb_reqobj *r = (struct idb_reqobj *)JS_GetOpaque(
        val, g_idb_req_class_id);
    if (!r)
        r = (struct idb_reqobj *)JS_GetOpaque(
            val, g_idb_openreq_class_id);
    if (!r)
        return;
    idb_hdr_free(rt, &r->h);
    JS_FreeValueRT(rt, r->tx);
    JS_FreeValueRT(rt, r->source);
    JS_FreeValueRT(rt, r->result);
    JS_FreeValueRT(rt, r->error);
    free(r->key);
    free(r->val);
    free(r->cur_key);
    free(r->lo);
    free(r->hi);
    free(r);
}
static void idb_cursor_finalizer(JSRuntime *rt,
                                 JSValue val)
{
    struct idb_cursorobj *c =
        (struct idb_cursorobj *)JS_GetOpaque(
            val, g_idb_cursor_class_id);
    int i;
    if (!c)
        c = (struct idb_cursorobj *)JS_GetOpaque(
            val, g_idb_cursorval_class_id);
    if (!c)
        return;
    idb_hdr_free(rt, &c->h);
    JS_FreeValueRT(rt, c->request);
    JS_FreeValueRT(rt, c->source);
    JS_FreeValueRT(rt, c->cur_key);
    JS_FreeValueRT(rt, c->cur_pkey);
    JS_FreeValueRT(rt, c->cur_value);
    for (i = 0; i < c->nent; i++) {
        free(c->ents[i].pk);
        JS_FreeValueRT(rt, c->ents[i].key);
        JS_FreeValueRT(rt, c->ents[i].pkey);
    }
    free(c->ents);
    free(c);
}
static void idb_range_finalizer(JSRuntime *rt, JSValue val)
{
    struct idb_rangeobj *r = (struct idb_rangeobj *)
        JS_GetOpaque(val, g_idb_range_class_id);
    if (!r)
        return;
    idb_hdr_free(rt, &r->h);
    free(r->lo);
    free(r->hi);
    free(r);
}
static void idb_factory_finalizer(JSRuntime *rt, JSValue val)
{
    struct idb_hdr *h = (struct idb_hdr *)JS_GetOpaque(
        val, g_idb_factory_class_id);
    if (!h)
        return;
    idb_hdr_free(rt, h);
    free(h);
}
static JSValue idb_wrap(JSContext *ctx, JSClassID id,
                        void *opaque)
{
    JSValue o = JS_NewObjectClass(ctx, id);
    if (JS_IsException(o)) {
        free(opaque);
        return o;
    }
    JS_SetOpaque(o, opaque);
    return o;
}
static struct idb_dbobj *idb_db_of(JSValueConst v)
{
    return (struct idb_dbobj *)JS_GetOpaque(
        v, g_idb_db_class_id);
}
static struct idb_txobj *idb_tx_of(JSValueConst v)
{
    return (struct idb_txobj *)JS_GetOpaque(
        v, g_idb_tx_class_id);
}
static struct idb_storeobj *idb_store_of(JSValueConst v)
{
    return (struct idb_storeobj *)JS_GetOpaque(
        v, g_idb_store_class_id);
}
static struct idb_indexobj *idb_index_of(JSValueConst v)
{
    return (struct idb_indexobj *)JS_GetOpaque(
        v, g_idb_index_class_id);
}
static struct idb_reqobj *idb_req_of(JSValueConst v)
{
    struct idb_reqobj *r = (struct idb_reqobj *)JS_GetOpaque(
        v, g_idb_req_class_id);
    if (!r)
        r = (struct idb_reqobj *)JS_GetOpaque(
            v, g_idb_openreq_class_id);
    return r;
}
static struct idb_cursorobj *idb_cursor_of(JSValueConst v)
{
    struct idb_cursorobj *c =
        (struct idb_cursorobj *)JS_GetOpaque(
            v, g_idb_cursor_class_id);
    if (!c)
        c = (struct idb_cursorobj *)JS_GetOpaque(
            v, g_idb_cursorval_class_id);
    return c;
}
static struct idb_rangeobj *idb_range_of(JSValueConst v)
{
    return (struct idb_rangeobj *)JS_GetOpaque(
        v, g_idb_range_class_id);
}
/* OPFS-S1: per-page connection registry for
   blocked/versionchange. Entries hold a dup of the db
   object; closed or collected connections are skipped
   (the dup keeps the object alive for the page, at most
   16, dropped wholesale at the next page install). */
#define IDB_CONN_MAX 16
static JSValue g_idb_conns[IDB_CONN_MAX];
static int g_idb_nconns;
static JSValue g_idb_parked[8];
static int g_idb_nparked;
static JSValue idb_req_job(JSContext *ctx, int argc,
                           JSValueConst *argv);
static void idb_wake_parked(JSContext *ctx)
{
    while (g_idb_nparked > 0) {
        JSValue arg = g_idb_parked[0];
        int i;
        for (i = 1; i < g_idb_nparked; i++)
            g_idb_parked[i - 1] = g_idb_parked[i];
        g_idb_nparked--;
        if (JS_EnqueueJob(ctx, idb_req_job, 1, &arg) < 0)
            JS_FreeValue(ctx, arg);
    }
}
static JSValue idb_new_db(JSContext *ctx, const char *name,
                          uint32_t version)
{
    struct idb_dbobj *d =
        (struct idb_dbobj *)calloc(1, sizeof *d);
    if (!d)
        return JS_ThrowOutOfMemory(ctx);
    d->h.kind = IDB_K_DB;
    js_scopy(d->name, name, (int)sizeof d->name);
    d->version = version;
    d->vc_tx = JS_UNDEFINED;
    {
        JSValue o = idb_wrap(ctx, g_idb_db_class_id, d);
        if (!JS_IsException(o) &&
            g_idb_nconns < IDB_CONN_MAX)
            g_idb_conns[g_idb_nconns++] =
                JS_DupValue(ctx, o);
        return o;
    }
}
static JSValue idb_new_store(JSContext *ctx, JSValueConst db,
                             JSValueConst tx,
                             const char *dbname,
                             const char *name)
{
    struct idb_storeobj *s =
        (struct idb_storeobj *)calloc(1, sizeof *s);
    if (!s)
        return JS_ThrowOutOfMemory(ctx);
    s->h.kind = IDB_K_STORE;
    s->db = JS_DupValue(ctx, db);
    s->tx = JS_DupValue(ctx, tx);
    js_scopy(s->dbname, dbname, (int)sizeof s->dbname);
    js_scopy(s->name, name, (int)sizeof s->name);
    return idb_wrap(ctx, g_idb_store_class_id, s);
}
static JSValue idb_new_index(JSContext *ctx, JSValueConst db,
                             JSValueConst tx,
                             const char *dbname,
                             const char *store,
                             const char *name, const char *kp,
                             int unique, int multi)
{
    struct idb_indexobj *s =
        (struct idb_indexobj *)calloc(1, sizeof *s);
    if (!s)
        return JS_ThrowOutOfMemory(ctx);
    s->h.kind = IDB_K_INDEX;
    s->db = JS_DupValue(ctx, db);
    s->tx = JS_DupValue(ctx, tx);
    js_scopy(s->dbname, dbname, (int)sizeof s->dbname);
    js_scopy(s->store, store, (int)sizeof s->store);
    js_scopy(s->name, name, (int)sizeof s->name);
    js_scopy(s->kp, kp, (int)sizeof s->kp);
    s->unique = unique;
    s->multi = multi;
    return idb_wrap(ctx, g_idb_index_class_id, s);
}
static void idb_undo_push(struct idb_txobj *t,
                          struct idb_undo *u)
{
    if (t->nundo >= t->capundo) {
        int ncap = t->capundo ? t->capundo * 2 : 16;
        struct idb_undo *nu = (struct idb_undo *)realloc(
            t->undo, (size_t)ncap * sizeof *nu);
        if (!nu) {
            idb_undo_free_entry(u);
            return;
        }
        t->undo = nu;
        t->capundo = ncap;
    }
    t->undo[t->nundo++] = *u;
}
static unsigned char *idb_dup_bytes(const unsigned char *p,
                                    int n)
{
    unsigned char *q =
        (unsigned char *)malloc(n > 0 ? (size_t)n : 1);
    if (q && n > 0)
        memcpy(q, p, (size_t)n);
    return q;
}
/* snapshot every record of a store (clear / store
   delete undo); returns count or -1 */
static int idb_snapshot_store(const char *db,
                              const char *store,
                              struct idb_snap_rec **out)
{
    int n = js_host_idb_count(db, store), i;
    struct idb_snap_rec *snap;
    *out = 0;
    if (n < 0)
        return -1;
    if (n == 0)
        return 0;
    snap = (struct idb_snap_rec *)calloc(
        (size_t)n, sizeof *snap);
    if (!snap)
        return -1;
    for (i = 0; i < n; i++) {
        unsigned char kb[IDB_KEY_MAX], vb[IDB_VAL_MAX];
        int klen, vlen;
        if (js_host_idb_rec(db, store, i, kb,
                            (int)sizeof kb, &klen, vb,
                            (int)sizeof vb, &vlen) != 0) {
            int j;
            for (j = 0; j < i; j++) {
                free(snap[j].k);
                free(snap[j].v);
            }
            free(snap);
            return -1;
        }
        snap[i].k = idb_dup_bytes(kb, klen);
        snap[i].klen = klen;
        snap[i].v = idb_dup_bytes(vb, vlen);
        snap[i].vlen = vlen;
    }
    *out = snap;
    return n;
}
static void idb_tx_rollback(struct idb_txobj *t)
{
    int i, j;
    for (i = t->nundo - 1; i >= 0; i--) {
        struct idb_undo *u = &t->undo[i];
        switch (u->type) {
        case IDB_U_PUT:
            if (u->existed)
                js_host_idb_put(t->dbname, u->store, u->k,
                                u->klen, u->v, u->vlen, 0);
            else
                js_host_idb_del(t->dbname, u->store, u->k,
                                u->klen);
            break;
        case IDB_U_DEL:
            js_host_idb_put(t->dbname, u->store, u->k,
                            u->klen, u->v, u->vlen, 0);
            break;
        case IDB_U_CLEAR:
            js_host_idb_clear(t->dbname, u->store);
            for (j = 0; j < u->nsnap; j++)
                js_host_idb_put(t->dbname, u->store,
                                u->snap[j].k, u->snap[j].klen,
                                u->snap[j].v, u->snap[j].vlen,
                                0);
            break;
        case IDB_U_STORE_ADD:
            js_host_idb_store_del(t->dbname, u->store);
            break;
        case IDB_U_STORE_DEL:
            js_host_idb_store_add(
                t->dbname, u->store,
                u->kp_len >= 0 ? u->kp : 0, u->autoinc);
            for (j = 0; j < u->nidx; j++)
                js_host_idb_index_add(
                    t->dbname, u->store, u->idxname[j],
                    u->idxkp[j], u->idxflags[j] & 1,
                    (u->idxflags[j] >> 1) & 1);
            for (j = 0; j < u->nsnap; j++)
                js_host_idb_put(t->dbname, u->store,
                                u->snap[j].k, u->snap[j].klen,
                                u->snap[j].v, u->snap[j].vlen,
                                0);
            break;
        case IDB_U_INDEX_ADD:
            js_host_idb_index_del(t->dbname, u->store,
                                  u->name);
            break;
        case IDB_U_INDEX_DEL:
            js_host_idb_index_add(t->dbname, u->store,
                                  u->name, u->kp, u->unique,
                                  u->multi);
            break;
        case IDB_U_DB_CREATE:
            js_host_idb_delete_db(t->dbname);
            break;
        case IDB_U_VERSION:
            js_host_idb_set_version(t->dbname, u->version);
            break;
        }
        idb_undo_free_entry(u);
    }
    t->nundo = 0;
}

/* ----- record rows for query execution ----- */
struct idb_row {
    unsigned char *k, *v;
    int klen, vlen;
    JSValue kjs;
};
static void idb_rows_free(JSContext *ctx, struct idb_row *rows,
                          int n)
{
    int i;
    for (i = 0; i < n; i++) {
        free(rows[i].k);
        free(rows[i].v);
        JS_FreeValue(ctx, rows[i].kjs);
    }
    free(rows);
}
static int idb_fetch_rows(JSContext *ctx, const char *db,
                          const char *store,
                          struct idb_row **out)
{
    int n = js_host_idb_count(db, store), i, j;
    struct idb_row *rows;
    *out = 0;
    if (n < 0)
        return -1;
    rows = (struct idb_row *)calloc(n > 0 ? (size_t)n : 1,
                                    sizeof *rows);
    if (!rows)
        return -1;
    for (i = 0; i < n; i++) {
        unsigned char kb[IDB_KEY_MAX], vb[IDB_VAL_MAX];
        int klen, vlen;
        struct idb_r r;
        if (js_host_idb_rec(db, store, i, kb,
                            (int)sizeof kb, &klen, vb,
                            (int)sizeof vb, &vlen) != 0) {
            idb_rows_free(ctx, rows, i);
            return -1;
        }
        rows[i].k = idb_dup_bytes(kb, klen);
        rows[i].klen = klen;
        rows[i].v = idb_dup_bytes(vb, vlen);
        rows[i].vlen = vlen;
        r.buf = kb;
        r.len = klen;
        r.pos = 0;
        r.err = 0;
        rows[i].kjs = idb_key_decode(ctx, &r);
    }
    /* insertion sort by primary key (n <= 48) */
    for (i = 1; i < n; i++) {
        struct idb_row tmp = rows[i];
        j = i - 1;
        while (j >= 0 &&
               idb_key_cmp_js(ctx, rows[j].kjs, tmp.kjs) > 0) {
            rows[j + 1] = rows[j];
            j--;
        }
        rows[j + 1] = tmp;
    }
    *out = rows;
    return n;
}
static int idb_range_match(JSContext *ctx,
                           struct idb_reqobj *rq,
                           JSValueConst key)
{
    if (rq->has_lo) {
        struct idb_r r = {rq->lo, rq->lolen, 0, 0};
        JSValue lo = idb_key_decode(ctx, &r);
        int c = idb_key_cmp_js(ctx, key, lo);
        JS_FreeValue(ctx, lo);
        if (c < 0 || (c == 0 && rq->lo_open))
            return 0;
    }
    if (rq->has_hi) {
        struct idb_r r = {rq->hi, rq->hilen, 0, 0};
        JSValue hi = idb_key_decode(ctx, &r);
        int c = idb_key_cmp_js(ctx, key, hi);
        JS_FreeValue(ctx, hi);
        if (c > 0 || (c == 0 && rq->hi_open))
            return 0;
    }
    return 1;
}
struct idb_entry {
    int row;
    JSValue ikey;
};
/* build index entries sorted by (index key, primary
   key); rows must already be primary-sorted */
static int idb_index_entries(JSContext *ctx,
                             struct idb_row *rows, int n,
                             const char *kp, int multi,
                             struct idb_entry **out)
{
    struct idb_entry *ents = 0;
    int nent = 0, cap = 0, i, j;
    *out = 0;
    for (i = 0; i < n; i++) {
        struct idb_r r = {rows[i].v, rows[i].vlen, 0, 0};
        JSValue val = idb_deser_value(ctx, &r, 0);
        JSValue ik;
        int found = 0;
        if (r.err) {
            JS_FreeValue(ctx, val);
            continue;
        }
        ik = idb_kp_extract(ctx, val, kp, &found);
        JS_FreeValue(ctx, val);
        if (!found)
            continue;
        if (multi && JS_IsArray(ctx, ik)) {
            JSValue lv = JS_GetPropertyStr(ctx, ik, "length");
            int64_t m = 0, k;
            JS_ToInt64(ctx, &m, lv);
            JS_FreeValue(ctx, lv);
            for (k = 0; k < m; k++) {
                JSValue item =
                    JS_GetPropertyUint32(ctx, ik,
                                         (uint32_t)k);
                if (idb_key_valid(ctx, item, 0)) {
                    if (nent >= cap) {
                        cap = cap ? cap * 2 : 16;
                        ents = (struct idb_entry *)realloc(
                            ents, (size_t)cap *
                                      sizeof *ents);
                    }
                    ents[nent].row = i;
                    ents[nent].ikey = item;
                    nent++;
                } else
                    JS_FreeValue(ctx, item);
            }
            JS_FreeValue(ctx, ik);
        } else if (idb_key_valid(ctx, ik, 0)) {
            if (nent >= cap) {
                cap = cap ? cap * 2 : 16;
                ents = (struct idb_entry *)realloc(
                    ents, (size_t)cap * sizeof *ents);
            }
            ents[nent].row = i;
            ents[nent].ikey = ik;
            nent++;
        } else
            JS_FreeValue(ctx, ik);
    }
    for (i = 1; i < nent; i++) {
        struct idb_entry tmp = ents[i];
        j = i - 1;
        while (j >= 0) {
            int c = idb_key_cmp_js(ctx, ents[j].ikey,
                                   tmp.ikey);
            if (c == 0)
                c = idb_key_cmp_js(
                    ctx, rows[ents[j].row].kjs,
                    rows[tmp.row].kjs);
            if (c <= 0)
                break;
            ents[j + 1] = ents[j];
            j--;
        }
        ents[j + 1] = tmp;
    }
    *out = ents;
    return nent;
}
static void idb_entries_free(JSContext *ctx,
                             struct idb_entry *ents, int n)
{
    int i;
    for (i = 0; i < n; i++)
        JS_FreeValue(ctx, ents[i].ikey);
    free(ents);
}

/* ----- transaction lifecycle + request execution ----- */
static JSValue idb_req_job(JSContext *ctx, int argc,
                           JSValueConst *argv);
static JSValue idb_tx_check_job(JSContext *ctx, int argc,
                                JSValueConst *argv);
static JSValue idb_tx_complete_job(JSContext *ctx, int argc,
                                   JSValueConst *argv);
static JSValue idb_open_error_job(JSContext *ctx, int argc,
                                  JSValueConst *argv);
static void idb_tx_maybe_complete(JSContext *ctx,
                                  JSValueConst tx_val)
{
    struct idb_txobj *t = idb_tx_of(tx_val);
    JSValue arg;
    if (!t || t->state != IDB_TX_ACTIVE || t->pending > 0)
        return;
    t->state = IDB_TX_DONE;
    arg = JS_DupValue(ctx, tx_val);
    if (JS_EnqueueJob(ctx, idb_tx_complete_job, 1, &arg) < 0)
        JS_FreeValue(ctx, arg);
}
static void idb_clear_vc_tx(JSContext *ctx,
                            struct idb_txobj *t,
                            JSValueConst tx_val)
{
    struct idb_dbobj *d = idb_db_of(t->db);
    if (d && JS_VALUE_GET_PTR(d->vc_tx) ==
                 JS_VALUE_GET_PTR(tx_val)) {
        JS_FreeValue(ctx, d->vc_tx);
        d->vc_tx = JS_UNDEFINED;
    }
}
static JSValue idb_tx_complete_job(JSContext *ctx, int argc,
                                   JSValueConst *argv)
{
    struct idb_txobj *t;
    JSValueConst chain[1];
    if (argc < 1)
        return JS_UNDEFINED;
    t = idb_tx_of(argv[0]);
    if (!t)
        return JS_UNDEFINED;
    chain[0] = argv[0];
    idb_dispatch(ctx, chain, 1, "complete", 0, 0, 0);
    idb_clear_vc_tx(ctx, t, argv[0]);
    if (JS_VALUE_GET_TAG(t->open_req) == JS_TAG_OBJECT) {
        struct idb_reqobj *rq = idb_req_of(t->open_req);
        if (rq && !rq->open_done) {
            JSValueConst rchain[1];
            rq->open_done = 1;
            rq->ready = 1;
            JS_FreeValue(ctx, rq->tx);
            rq->tx = JS_UNDEFINED;
            rchain[0] = t->open_req;
            idb_dispatch(ctx, rchain, 1, "success", 0, 0, 0);
        }
    }
    return JS_UNDEFINED;
}
static JSValue idb_tx_check_job(JSContext *ctx, int argc,
                                JSValueConst *argv)
{
    if (argc >= 1)
        idb_tx_maybe_complete(ctx, argv[0]);
    return JS_UNDEFINED;
}
static JSValue idb_open_error_job(JSContext *ctx, int argc,
                                  JSValueConst *argv)
{
    struct idb_reqobj *rq;
    JSValueConst chain[1];
    if (argc < 1)
        return JS_UNDEFINED;
    rq = idb_req_of(argv[0]);
    if (!rq || rq->open_done)
        return JS_UNDEFINED;
    rq->open_done = 1;
    rq->ready = 1;
    JS_FreeValue(ctx, rq->error);
    rq->error = idb_err(ctx, "AbortError",
                        "transaction aborted");
    JS_FreeValue(ctx, rq->tx);
    rq->tx = JS_UNDEFINED;
    chain[0] = argv[0];
    idb_dispatch(ctx, chain, 1, "error", 0, 0, 0);
    return JS_UNDEFINED;
}
static void idb_tx_do_abort(JSContext *ctx,
                            JSValueConst tx_val,
                            const char *errname)
{
    struct idb_txobj *t = idb_tx_of(tx_val);
    JSValueConst chain[1];
    if (!t || t->state != IDB_TX_ACTIVE)
        return;
    t->state = IDB_TX_ABORTED;
    idb_tx_rollback(t);
    JS_FreeValue(ctx, t->err);
    t->err = idb_err(ctx, errname, "transaction aborted");
    chain[0] = tx_val;
    idb_dispatch(ctx, chain, 1, "abort", 0, 0, 0);
    idb_clear_vc_tx(ctx, t, tx_val);
    if (JS_VALUE_GET_TAG(t->open_req) == JS_TAG_OBJECT) {
        struct idb_dbobj *dd = idb_db_of(t->db);
        JSValue arg;
        if (dd)
            dd->closed = 1; /* OPFS-S1: aborted upgrade
                               closes the connection */
        arg = JS_DupValue(ctx, t->open_req);
        if (JS_EnqueueJob(ctx, idb_open_error_job, 1,
                          &arg) < 0)
            JS_FreeValue(ctx, arg);
    }
}
static JSValue idb_new_tx(JSContext *ctx, JSValueConst db,
                          const char *dbname, int mode)
{
    struct idb_txobj *t =
        (struct idb_txobj *)calloc(1, sizeof *t);
    JSValue o, arg;
    if (!t)
        return JS_ThrowOutOfMemory(ctx);
    t->h.kind = IDB_K_TX;
    t->db = JS_DupValue(ctx, db);
    js_scopy(t->dbname, dbname, (int)sizeof t->dbname);
    t->mode = mode;
    t->state = IDB_TX_ACTIVE;
    t->open_req = JS_UNDEFINED;
    t->err = JS_NULL;
    o = idb_wrap(ctx, g_idb_tx_class_id, t);
    if (JS_IsException(o))
        return o;
    arg = JS_DupValue(ctx, o);
    if (JS_EnqueueJob(ctx, idb_tx_check_job, 1, &arg) < 0)
        JS_FreeValue(ctx, arg);
    return o;
}
static JSValue idb_new_request(JSContext *ctx,
                               JSValueConst tx,
                               JSValueConst source, int op,
                               const char *dbname,
                               const char *store,
                               const char *index, int openreq)
{
    struct idb_reqobj *rq =
        (struct idb_reqobj *)calloc(1, sizeof *rq);
    JSValue o, arg;
    struct idb_txobj *t;
    if (!rq)
        return JS_ThrowOutOfMemory(ctx);
    rq->h.kind = IDB_K_REQ;
    rq->tx = JS_DupValue(ctx, tx);
    rq->source = JS_DupValue(ctx, source);
    rq->result = JS_UNDEFINED;
    rq->error = JS_NULL;
    rq->op = op;
    rq->keylen = -1;
    js_scopy(rq->dbname, dbname, (int)sizeof rq->dbname);
    js_scopy(rq->store, store ? store : "",
             (int)sizeof rq->store);
    js_scopy(rq->index, index ? index : "",
             (int)sizeof rq->index);
    o = idb_wrap(ctx, openreq ? g_idb_openreq_class_id
                              : g_idb_req_class_id,
                 rq);
    if (JS_IsException(o))
        return o;
    t = idb_tx_of(tx);
    if (t)
        t->pending++;
    arg = JS_DupValue(ctx, o);
    if (JS_EnqueueJob(ctx, idb_req_job, 1, &arg) < 0)
        JS_FreeValue(ctx, arg);
    return o;
}
/* find an index definition in the host schema */
static int idb_index_def(const char *db, const char *store,
                         const char *name, char *kp,
                         int kp_cap, int *unique, int *multi)
{
    int i;
    for (i = 0; i < 4; i++) {
        char nm[64];
        int rc = js_host_idb_index_list(db, store, i, nm,
                                        (int)sizeof nm, kp,
                                        kp_cap, unique,
                                        multi);
        if (rc < 0)
            return 0;
        if (strcmp(nm, name) == 0)
            return 1;
    }
    return 0;
}
/* execute one request; NULL on success (result set),
   else the DOM error name */
static const char *idb_exec(JSContext *ctx,
                            struct idb_reqobj *rq,
                            JSValue *result)
{
    *result = JS_UNDEFINED;
    if (rq->op == IDB_OP_PUT) {
        struct idb_txobj *t = idb_tx_of(rq->tx);
        int i;
        /* unique index enforcement */
        for (i = 0; i < 4; i++) {
            char nm[64], kp[128];
            int unique, multi;
            if (js_host_idb_index_list(
                    rq->dbname, rq->store, i, nm,
                    (int)sizeof nm, kp, (int)sizeof kp,
                    &unique, &multi) < 0)
                break;
            if (!unique)
                continue;
            {
                struct idb_r vr = {rq->val, rq->vallen, 0,
                                   0};
                JSValue val = idb_deser_value(ctx, &vr, 0);
                JSValue ik;
                int found = 0, n, ne, e;
                struct idb_row *rows = 0;
                struct idb_entry *ents = 0;
                const char *conflict = 0;
                if (vr.err) {
                    JS_FreeValue(ctx, val);
                    continue;
                }
                ik = idb_kp_extract(ctx, val, kp, &found);
                JS_FreeValue(ctx, val);
                if (!found)
                    continue;
                n = idb_fetch_rows(ctx, rq->dbname,
                                   rq->store, &rows);
                if (n < 0) {
                    JS_FreeValue(ctx, ik);
                    return "InvalidStateError";
                }
                ne = idb_index_entries(ctx, rows, n, kp,
                                       multi, &ents);
                for (e = 0; e < ne && !conflict; e++) {
                    /* skip the record being replaced */
                    if (rows[ents[e].row].klen ==
                            rq->keylen &&
                        memcmp(rows[ents[e].row].k, rq->key,
                               (size_t)rq->keylen) == 0)
                        continue;
                    if (multi && JS_IsArray(ctx, ik)) {
                        JSValue lv = JS_GetPropertyStr(
                            ctx, ik, "length");
                        int64_t m = 0, k;
                        JS_ToInt64(ctx, &m, lv);
                        JS_FreeValue(ctx, lv);
                        for (k = 0; k < m; k++) {
                            JSValue item =
                                JS_GetPropertyUint32(
                                    ctx, ik, (uint32_t)k);
                            if (idb_key_valid(ctx, item, 0) &&
                                idb_key_cmp_js(
                                    ctx, item,
                                    ents[e].ikey) == 0)
                                conflict = "ConstraintError";
                            JS_FreeValue(ctx, item);
                            if (conflict)
                                break;
                        }
                    } else if (idb_key_valid(ctx, ik, 0) &&
                               idb_key_cmp_js(
                                   ctx, ik, ents[e].ikey) ==
                                   0)
                        conflict = "ConstraintError";
                }
                idb_entries_free(ctx, ents, ne);
                idb_rows_free(ctx, rows, n);
                JS_FreeValue(ctx, ik);
                if (conflict)
                    return conflict;
            }
        }
        {
            unsigned char old[IDB_VAL_MAX];
            int oldlen = js_host_idb_get(
                rq->dbname, rq->store, rq->key, rq->keylen,
                old, (int)sizeof old);
            int rc = js_host_idb_put(
                rq->dbname, rq->store, rq->key, rq->keylen,
                rq->val, rq->vallen, rq->add_only);
            struct idb_r kr = {rq->key, rq->keylen, 0, 0};
            if (rc == 1)
                return "ConstraintError";
            if (rc == 2)
                return "QuotaExceededError";
            if (rc != 0)
                return "InvalidStateError";
            if (t) {
                struct idb_undo u;
                memset(&u, 0, sizeof u);
                u.type = IDB_U_PUT;
                js_scopy(u.store, rq->store,
                         (int)sizeof u.store);
                u.k = idb_dup_bytes(rq->key, rq->keylen);
                u.klen = rq->keylen;
                u.existed = oldlen >= 0;
                if (u.existed) {
                    u.v = idb_dup_bytes(old, oldlen);
                    u.vlen = oldlen;
                }
                idb_undo_push(t, &u);
            }
            *result = idb_key_decode(ctx, &kr);
            return 0;
        }
    }
    if (rq->op == IDB_OP_CLEAR) {
        struct idb_txobj *t = idb_tx_of(rq->tx);
        struct idb_snap_rec *snap = 0;
        int nsnap = idb_snapshot_store(rq->dbname, rq->store,
                                       &snap);
        if (nsnap < 0)
            return "InvalidStateError";
        if (js_host_idb_clear(rq->dbname, rq->store) != 0) {
            int i;
            for (i = 0; i < nsnap; i++) {
                free(snap[i].k);
                free(snap[i].v);
            }
            free(snap);
            return "InvalidStateError";
        }
        if (t) {
            struct idb_undo u;
            memset(&u, 0, sizeof u);
            u.type = IDB_U_CLEAR;
            js_scopy(u.store, rq->store,
                     (int)sizeof u.store);
            u.snap = snap;
            u.nsnap = nsnap;
            idb_undo_push(t, &u);
        } else {
            int i;
            for (i = 0; i < nsnap; i++) {
                free(snap[i].k);
                free(snap[i].v);
            }
            free(snap);
        }
        return 0;
    }
    if (rq->op == IDB_OP_CURSOR) {
        /* OPFS-S1 cursor step. First step snapshots the
           ascending key order (range-filtered); later
           steps walk it in the cursor direction, live-
           reading each record and skipping deleted
           ones (stated model). */
        struct idb_cursorobj *c = rq->cur;
        int rev, uniq, steps, i;
        if (!c)
            return "InvalidStateError";
        rev = c->dir == IDB_DIR_PREV ||
              c->dir == IDB_DIR_PREVUNIQUE;
        uniq = c->dir == IDB_DIR_NEXTUNIQUE ||
               c->dir == IDB_DIR_PREVUNIQUE;
        if (!c->started) {
            struct idb_row *rows = 0;
            struct idb_entry *ents = 0;
            int n = idb_fetch_rows(ctx, rq->dbname,
                                   rq->store, &rows);
            int ne = 0;
            if (n < 0)
                return "InvalidStateError";
            if (rq->index[0]) {
                char kp[128];
                int unique, multi;
                if (!idb_index_def(rq->dbname, rq->store,
                                   rq->index, kp,
                                   (int)sizeof kp, &unique,
                                   &multi)) {
                    idb_rows_free(ctx, rows, n);
                    return "InvalidStateError";
                }
                ne = idb_index_entries(ctx, rows, n, kp,
                                       multi, &ents);
            }
            c->ents = (struct idb_cur_ent *)calloc(
                (size_t)((rq->index[0] ? ne : n) > 0
                             ? (rq->index[0] ? ne : n)
                             : 1),
                sizeof *c->ents);
            if (!c->ents) {
                idb_entries_free(ctx, ents, ne);
                idb_rows_free(ctx, rows, n);
                return "InvalidStateError";
            }
            for (i = 0; i < (rq->index[0] ? ne : n); i++) {
                int row = rq->index[0] ? ents[i].row : i;
                JSValue qkey = rq->index[0]
                                   ? ents[i].ikey
                                   : rows[row].kjs;
                struct idb_cur_ent *e;
                if (!idb_range_match(ctx, rq, qkey))
                    continue;
                e = &c->ents[c->nent++];
                e->pk = idb_dup_bytes(rows[row].k,
                                      rows[row].klen);
                e->pklen = rows[row].klen;
                e->key = JS_DupValue(ctx, qkey);
                e->pkey = JS_DupValue(ctx, rows[row].kjs);
            }
            idb_entries_free(ctx, ents, ne);
            idb_rows_free(ctx, rows, n);
            c->started = 1;
            c->pos = rev ? c->nent - 1 : 0;
        }
        steps = rq->cur_step == 2
                    ? (rq->cur_adv > 0
                           ? (int)rq->cur_adv
                           : 1)
                    : 1;
        while (steps > 0) {
            struct idb_cur_ent *e = 0;
            unsigned char vb[IDB_VAL_MAX];
            int vlen = -1;
            while (c->pos >= 0 && c->pos < c->nent) {
                e = &c->ents[c->pos];
                c->pos += rev ? -1 : 1;
                if (rq->cur_keylen >= 0) {
                    /* continue(key): skip until the key
                       is reached in direction order */
                    struct idb_r kr = {rq->cur_key,
                                       rq->cur_keylen,
                                       0, 0};
                    JSValue want = idb_key_decode(ctx, &kr);
                    int cmp = idb_key_cmp_js(ctx, e->key,
                                             want);
                    JS_FreeValue(ctx, want);
                    if (rev ? cmp > 0 : cmp < 0)
                        continue;
                }
                if (uniq &&
                    JS_VALUE_GET_TAG(c->cur_key) !=
                        JS_TAG_UNDEFINED &&
                    idb_key_cmp_js(ctx, e->key,
                                   c->cur_key) == 0)
                    continue;
                vlen = js_host_idb_get(
                    rq->dbname, rq->store, e->pk, e->pklen,
                    vb, (int)sizeof vb);
                if (vlen < 0)
                    continue; /* deleted since snapshot */
                break;
            }
            if (vlen < 0 || !e) {
                c->done = 1;
                c->busy = 0;
                JS_FreeValue(ctx, c->cur_key);
                JS_FreeValue(ctx, c->cur_pkey);
                JS_FreeValue(ctx, c->cur_value);
                c->cur_key = JS_UNDEFINED;
                c->cur_pkey = JS_UNDEFINED;
                c->cur_value = JS_UNDEFINED;
                *result = JS_NULL;
                return 0;
            }
            JS_FreeValue(ctx, c->cur_key);
            JS_FreeValue(ctx, c->cur_pkey);
            JS_FreeValue(ctx, c->cur_value);
            c->cur_key = JS_DupValue(ctx, e->key);
            c->cur_pkey = JS_DupValue(ctx, e->pkey);
            if (c->key_only) {
                c->cur_value = JS_UNDEFINED;
            } else {
                struct idb_r vr = {vb, vlen, 0, 0};
                c->cur_value = idb_deser_value(ctx, &vr, 0);
            }
            steps--;
        }
        c->busy = 0;
        /* result is the cursor object itself; the dup
           is taken from the request's previous result
           slot chain: rq->result held it from creation
           or the last step */
        *result = JS_DupValue(ctx, rq->result);
        return 0;
    }
    /* query operations over rows or index entries */
    {
        struct idb_row *rows = 0;
        struct idb_entry *ents = 0;
        int n = idb_fetch_rows(ctx, rq->dbname, rq->store,
                               &rows);
        int ne = 0, i, matched = 0;
        JSValue arr = JS_UNDEFINED;
        if (n < 0)
            return "InvalidStateError";
        if (rq->index[0]) {
            char kp[128];
            int unique, multi;
            if (!idb_index_def(rq->dbname, rq->store,
                               rq->index, kp,
                               (int)sizeof kp, &unique,
                               &multi)) {
                idb_rows_free(ctx, rows, n);
                return "InvalidStateError";
            }
            ne = idb_index_entries(ctx, rows, n, kp, multi,
                                   &ents);
        }
        if (rq->op == IDB_OP_GETALL)
            arr = JS_NewArray(ctx);
        for (i = 0; i < (rq->index[0] ? ne : n); i++) {
            int row = rq->index[0] ? ents[i].row : i;
            JSValue qkey = rq->index[0] ? ents[i].ikey
                                        : rows[row].kjs;
            if (!idb_range_match(ctx, rq, qkey))
                continue;
            if (rq->op == IDB_OP_GET) {
                if (rq->key_only)
                    *result =
                        JS_DupValue(ctx, rows[row].kjs);
                else {
                    struct idb_r vr = {rows[row].v,
                                       rows[row].vlen, 0,
                                       0};
                    *result = idb_deser_value(ctx, &vr, 0);
                }
                matched = 1;
                break;
            }
            if (rq->op == IDB_OP_GETALL) {
                if (rq->count > 0 && matched >= rq->count)
                    break;
                if (rq->key_only)
                    JS_SetPropertyUint32(
                        ctx, arr, (uint32_t)matched,
                        JS_DupValue(ctx, rows[row].kjs));
                else {
                    struct idb_r vr = {rows[row].v,
                                       rows[row].vlen, 0,
                                       0};
                    JS_SetPropertyUint32(
                        ctx, arr, (uint32_t)matched,
                        idb_deser_value(ctx, &vr, 0));
                }
                matched++;
                continue;
            }
            if (rq->op == IDB_OP_COUNT) {
                matched++;
                continue;
            }
            if (rq->op == IDB_OP_DELETE) {
                struct idb_txobj *t = idb_tx_of(rq->tx);
                if (t) {
                    struct idb_undo u;
                    memset(&u, 0, sizeof u);
                    u.type = IDB_U_DEL;
                    js_scopy(u.store, rq->store,
                             (int)sizeof u.store);
                    u.k = idb_dup_bytes(rows[row].k,
                                        rows[row].klen);
                    u.klen = rows[row].klen;
                    u.v = idb_dup_bytes(rows[row].v,
                                        rows[row].vlen);
                    u.vlen = rows[row].vlen;
                    idb_undo_push(t, &u);
                }
                js_host_idb_del(rq->dbname, rq->store,
                                rows[row].k, rows[row].klen);
                matched++;
                continue;
            }
        }
        if (rq->op == IDB_OP_GETALL)
            *result = arr;
        else if (rq->op == IDB_OP_COUNT)
            *result = JS_NewInt32(ctx, matched);
        idb_entries_free(ctx, ents, ne);
        idb_rows_free(ctx, rows, n);
        return 0;
    }
}
static void idb_finish_request(JSContext *ctx,
                               JSValueConst req_val,
                               const char *errname,
                               JSValue result)
{
    struct idb_reqobj *rq = idb_req_of(req_val);
    struct idb_txobj *t = idb_tx_of(rq->tx);
    JSValueConst chain[3];
    int nchain = 1, flags;
    rq->ready = 1;
    if (errname) {
        JS_FreeValue(ctx, rq->error);
        rq->error = idb_err(ctx, errname, errname);
        JS_FreeValue(ctx, result);
    } else {
        JS_FreeValue(ctx, rq->result);
        rq->result = result;
    }
    chain[0] = req_val;
    if (t) {
        chain[nchain++] = rq->tx;
        chain[nchain++] = t->db;
    }
    flags = idb_dispatch(ctx, chain, nchain,
                         errname ? "error" : "success", 0,
                         0, 0);
    if (t && t->state == IDB_TX_ACTIVE &&
        ((errname && !(flags & 1)) || (flags & 2)))
        idb_tx_do_abort(ctx, rq->tx,
                        errname ? errname : "AbortError");
    if (t) {
        t->pending--;
        idb_tx_maybe_complete(ctx, rq->tx);
    }
}
/* OPFS-S1 blocked/versionchange gate for upgrade opens
   and deleteDatabase. Returns 1 if the request must
   park: versionchange has been fired at every other
   open connection (once), blocked at the request
   (once), and the request is queued for the next
   close() wake. old/new version args follow the
   dispatch convention (has_versions 1 or 2). */
static int idb_blocked_gate(JSContext *ctx,
                            JSValueConst req_val,
                            struct idb_reqobj *rq,
                            uint32_t old_ver,
                            uint32_t new_ver,
                            int has_versions)
{
    int i, blockers = 0;
    for (i = 0; i < g_idb_nconns; i++) {
        struct idb_dbobj *d = idb_db_of(g_idb_conns[i]);
        if (d && !d->closed &&
            strcmp(d->name, rq->dbname) == 0)
            blockers++;
    }
    if (!blockers)
        return 0;
    if (!rq->vc_sent) {
        rq->vc_sent = 1;
        for (i = 0; i < g_idb_nconns; i++) {
            struct idb_dbobj *d =
                idb_db_of(g_idb_conns[i]);
            JSValueConst chain[1];
            if (!d || d->closed ||
                strcmp(d->name, rq->dbname) != 0)
                continue;
            chain[0] = g_idb_conns[i];
            idb_dispatch(ctx, chain, 1, "versionchange",
                         old_ver, new_ver, has_versions);
        }
        /* handlers may have closed synchronously */
        blockers = 0;
        for (i = 0; i < g_idb_nconns; i++) {
            struct idb_dbobj *d =
                idb_db_of(g_idb_conns[i]);
            if (d && !d->closed &&
                strcmp(d->name, rq->dbname) == 0)
                blockers++;
        }
        if (!blockers)
            return 0;
    }
    /* park BEFORE dispatching blocked: the handler
       typically close()s the blocker synchronously,
       and close wakes parked requests - parking after
       the dispatch would miss that wake and hang */
    if (g_idb_nparked <
        (int)(sizeof g_idb_parked /
              sizeof g_idb_parked[0]))
        g_idb_parked[g_idb_nparked++] =
            JS_DupValue(ctx, req_val);
    if (!rq->blocked_sent) {
        JSValueConst chain[1];
        rq->blocked_sent = 1;
        chain[0] = req_val;
        idb_dispatch(ctx, chain, 1, "blocked", old_ver,
                     new_ver, has_versions);
    }
    return 1;
}
static JSValue idb_req_job(JSContext *ctx, int argc,
                           JSValueConst *argv)
{
    struct idb_reqobj *rq;
    struct idb_txobj *t;
    JSValue result;
    const char *err;
    if (argc < 1)
        return JS_UNDEFINED;
    rq = idb_req_of(argv[0]);
    if (!rq)
        return JS_UNDEFINED;
    if (rq->op == IDB_OP_DELETE_DB) {
        uint32_t cur = 0;
        js_host_idb_info(rq->dbname, &cur);
        if (idb_blocked_gate(ctx, argv[0], rq, cur, 0, 2))
            return JS_UNDEFINED; /* parked until close */
        js_host_idb_delete_db(rq->dbname);
        rq->ready = 1;
        {
            JSValueConst chain[1];
            chain[0] = argv[0];
            idb_dispatch(ctx, chain, 1, "success", 0, 0, 0);
        }
        return JS_UNDEFINED;
    }
    if (rq->op == IDB_OP_OPEN) {
        uint32_t cur = 0;
        int info = js_host_idb_info(rq->dbname, &cur);
        uint32_t want = rq->open_version;
        if (info == 0 && want && want < cur) {
            rq->ready = 1;
            rq->open_done = 1;
            JS_FreeValue(ctx, rq->error);
            rq->error = idb_err(ctx, "VersionError",
                                "requested version is "
                                "lower than existing");
            {
                JSValueConst chain[1];
                chain[0] = argv[0];
                idb_dispatch(ctx, chain, 1, "error", 0, 0,
                             0);
            }
            return JS_UNDEFINED;
        }
        if (info == 1 || (want && want > cur)) {
            uint32_t newver = want ? want : 1;
            if (info == 0 &&
                idb_blocked_gate(ctx, argv[0], rq, cur,
                                 newver, 1))
                return JS_UNDEFINED; /* parked */
            uint32_t oldver = info ? 0 : cur;
            JSValue db = idb_new_db(ctx, rq->dbname, newver);
            JSValue tx;
            struct idb_dbobj *d;
            struct idb_txobj *tt;
            int flags;
            JSValueConst chain[1];
            if (JS_IsException(db))
                return db;
            tx = idb_new_tx(ctx, db, rq->dbname,
                            IDB_MODE_VC);
            if (JS_IsException(tx)) {
                JS_FreeValue(ctx, db);
                return tx;
            }
            tt = idb_tx_of(tx);
            tt->open_req = JS_DupValue(ctx, argv[0]);
            if (info == 1) {
                int rc = js_host_idb_create(rq->dbname,
                                            newver);
                if (rc != 0) {
                    rq->ready = 1;
                    rq->open_done = 1;
                    JS_FreeValue(ctx, rq->error);
                    rq->error = idb_err(
                        ctx, "QuotaExceededError",
                        "database quota exceeded");
                    chain[0] = argv[0];
                    idb_dispatch(ctx, chain, 1, "error", 0,
                                 0, 0);
                    JS_FreeValue(ctx, tx);
                    JS_FreeValue(ctx, db);
                    return JS_UNDEFINED;
                }
                {
                    struct idb_undo u;
                    memset(&u, 0, sizeof u);
                    u.type = IDB_U_DB_CREATE;
                    idb_undo_push(tt, &u);
                }
            } else {
                struct idb_undo u;
                memset(&u, 0, sizeof u);
                u.type = IDB_U_VERSION;
                u.version = cur;
                idb_undo_push(tt, &u);
                js_host_idb_set_version(rq->dbname, newver);
            }
            d = idb_db_of(db);
            d->vc_tx = JS_DupValue(ctx, tx);
            JS_FreeValue(ctx, rq->result);
            rq->result = JS_DupValue(ctx, db);
            JS_FreeValue(ctx, rq->tx);
            rq->tx = JS_DupValue(ctx, tx);
            chain[0] = argv[0];
            flags = idb_dispatch(ctx, chain, 1,
                                 "upgradeneeded", oldver,
                                 newver, 1);
            if ((flags & 2) && tt->state == IDB_TX_ACTIVE)
                idb_tx_do_abort(ctx, tx, "AbortError");
            JS_FreeValue(ctx, tx);
            JS_FreeValue(ctx, db);
            return JS_UNDEFINED;
        }
        {
            JSValue db = idb_new_db(ctx, rq->dbname, cur);
            JSValueConst chain[1];
            if (JS_IsException(db))
                return db;
            rq->ready = 1;
            rq->open_done = 1;
            JS_FreeValue(ctx, rq->result);
            rq->result = db;
            chain[0] = argv[0];
            idb_dispatch(ctx, chain, 1, "success", 0, 0, 0);
            return JS_UNDEFINED;
        }
    }
    t = idb_tx_of(rq->tx);
    if (t && t->state == IDB_TX_ABORTED) {
        idb_finish_request(ctx, argv[0], "AbortError",
                           JS_UNDEFINED);
        return JS_UNDEFINED;
    }
    err = idb_exec(ctx, rq, &result);
    idb_finish_request(ctx, argv[0], err, result);
    return JS_UNDEFINED;
}

/* ----- API methods ----- */
static int idb_name_arg(JSContext *ctx, JSValueConst v,
                        char *out, int cap)
{
    const char *s = JS_ToCString(ctx, v);
    int n;
    if (!s)
        return -1;
    n = (int)strlen(s);
    if (n >= cap) {
        JS_FreeCString(ctx, s);
        idb_throw(ctx, "DataError", "name too long");
        return -1;
    }
    memcpy(out, s, (size_t)n + 1);
    JS_FreeCString(ctx, s);
    return 0;
}
static int idb_tx_check(JSContext *ctx, JSValueConst tx_val,
                        int write)
{
    struct idb_txobj *t = idb_tx_of(tx_val);
    if (!t) {
        JS_ThrowTypeError(ctx, "not a transaction");
        return -1;
    }
    if (t->state != IDB_TX_ACTIVE || t->committing) {
        idb_throw(ctx, "TransactionInactiveError",
                  "transaction is not active");
        return -1;
    }
    if (write && t->mode == IDB_MODE_RO) {
        idb_throw(ctx, "ReadOnlyError",
                  "transaction is read-only");
        return -1;
    }
    return 0;
}
static int idb_parse_query(JSContext *ctx,
                           struct idb_reqobj *rq,
                           JSValueConst q, int allow_none)
{
    struct idb_rangeobj *r = idb_range_of(q);
    struct idb_w w = {0, 0, 0, 0};
    if (JS_VALUE_GET_TAG(q) == JS_TAG_UNDEFINED ||
        JS_VALUE_GET_TAG(q) == JS_TAG_NULL) {
        if (allow_none)
            return 0;
        idb_throw(ctx, "DataError", "invalid key");
        return -1;
    }
    if (r) {
        rq->has_lo = r->has_lo;
        rq->lo_open = r->lo_open;
        rq->has_hi = r->has_hi;
        rq->hi_open = r->hi_open;
        rq->lo = idb_dup_bytes(r->lo, r->lolen);
        rq->lolen = r->lolen;
        rq->hi = idb_dup_bytes(r->hi, r->hilen);
        rq->hilen = r->hilen;
        return 0;
    }
    if (!idb_key_valid(ctx, q, 0)) {
        idb_throw(ctx, "DataError", "invalid key");
        return -1;
    }
    idb_key_encode(ctx, q, &w);
    rq->has_lo = rq->has_hi = 1;
    rq->lo = idb_dup_bytes(w.buf, w.len);
    rq->lolen = w.len;
    rq->hi = idb_dup_bytes(w.buf, w.len);
    rq->hilen = w.len;
    free(w.buf);
    return 0;
}
static JSValue idb_store_put(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv, int magic)
{
    struct idb_storeobj *s = idb_store_of(this_val);
    char kp[128];
    int kp_len = -1, autoinc = 0, has_key_arg, rc;
    JSValue key = JS_UNDEFINED, req;
    struct idb_w kw = {0, 0, 0, 0}, vw = {0, 0, 0, 0};
    void *seen[64];
    struct idb_reqobj *rq;
    if (!s)
        return JS_ThrowTypeError(ctx, "not an object store");
    if (argc < 1)
        return JS_ThrowTypeError(ctx,
                                 "put requires a value");
    if (idb_tx_check(ctx, s->tx, 1) < 0)
        return JS_EXCEPTION;
    if (js_host_idb_store_info(s->dbname, s->name, kp,
                               (int)sizeof kp, &kp_len,
                               &autoinc) != 0)
        return idb_throw(ctx, "InvalidStateError",
                         "object store deleted");
    has_key_arg = argc >= 2 &&
                  JS_VALUE_GET_TAG(argv[1]) !=
                      JS_TAG_UNDEFINED;
    if (kp_len >= 0 && has_key_arg)
        return idb_throw(ctx, "DataError",
                         "key argument with keyPath store");
    /* serialize the value first (clone), then resolve
       the key against the clone so autoIncrement
       injection never mutates the caller's object */
    rc = idb_ser_value(ctx, argv[0], &vw, 0, seen, 0);
    if (rc == -2) {
        free(vw.buf);
        return JS_EXCEPTION;
    }
    if (rc != 0) {
        free(vw.buf);
        return idb_throw(ctx, "DataCloneError",
                         "value is not cloneable");
    }
    if (kp_len >= 0) {
        struct idb_r r = {vw.buf, vw.len, 0, 0};
        JSValue clone = idb_deser_value(ctx, &r, 0);
        int found = 0;
        key = idb_kp_extract(ctx, clone, kp, &found);
        if (!found) {
            if (!autoinc) {
                JS_FreeValue(ctx, clone);
                free(vw.buf);
                return idb_throw(ctx, "DataError",
                                 "keyPath did not yield "
                                 "a key");
            }
            key = JS_NewInt64(
                ctx, (int64_t)js_host_idb_keygen_next(
                         s->dbname, s->name));
            if (idb_kp_inject(ctx, clone, kp, key) < 0) {
                JS_FreeValue(ctx, clone);
                JS_FreeValue(ctx, key);
                free(vw.buf);
                return idb_throw(ctx, "DataError",
                                 "cannot inject key");
            }
            free(vw.buf);
            memset(&vw, 0, sizeof vw);
            rc = idb_ser_value(ctx, clone, &vw, 0, seen, 0);
            JS_FreeValue(ctx, clone);
            if (rc != 0) {
                JS_FreeValue(ctx, key);
                free(vw.buf);
                return idb_throw(ctx, "DataCloneError",
                                 "value is not cloneable");
            }
        } else
            JS_FreeValue(ctx, clone);
    } else if (has_key_arg) {
        key = JS_DupValue(ctx, argv[1]);
    } else if (autoinc) {
        key = JS_NewInt64(
            ctx, (int64_t)js_host_idb_keygen_next(s->dbname,
                                                  s->name));
    } else {
        free(vw.buf);
        return idb_throw(ctx, "DataError",
                         "no key provided");
    }
    if (!idb_key_valid(ctx, key, 0)) {
        JS_FreeValue(ctx, key);
        free(vw.buf);
        return idb_throw(ctx, "DataError", "invalid key");
    }
    if (autoinc &&
        (JS_VALUE_GET_TAG(key) == JS_TAG_INT ||
         JS_VALUE_GET_TAG(key) == JS_TAG_FLOAT64)) {
        double d;
        JS_ToFloat64(ctx, &d, key);
        if (d >= 1 && d < 9007199254740992.0)
            js_host_idb_keygen_observe(s->dbname, s->name,
                                       (uint64_t)d);
    }
    idb_key_encode(ctx, key, &kw);
    JS_FreeValue(ctx, key);
    if (kw.len > IDB_KEY_MAX) {
        free(kw.buf);
        free(vw.buf);
        return idb_throw(ctx, "DataError", "key too large");
    }
    if (vw.len > IDB_VAL_MAX) {
        free(kw.buf);
        free(vw.buf);
        return idb_throw(ctx, "QuotaExceededError",
                         "value too large");
    }
    req = idb_new_request(ctx, s->tx, this_val, IDB_OP_PUT,
                          s->dbname, s->name, 0, 0);
    if (JS_IsException(req)) {
        free(kw.buf);
        free(vw.buf);
        return req;
    }
    rq = idb_req_of(req);
    rq->add_only = magic;
    rq->key = kw.buf;
    rq->keylen = kw.len;
    rq->val = vw.buf;
    rq->vallen = vw.len;
    return req;
}
static JSValue idb_query_request(JSContext *ctx,
                                 JSValueConst tx,
                                 JSValueConst source,
                                 const char *dbname,
                                 const char *store,
                                 const char *index, int op,
                                 int key_only, int argc,
                                 JSValueConst *argv,
                                 int allow_none)
{
    struct idb_reqobj tmp;
    JSValue req;
    struct idb_reqobj *rq;
    memset(&tmp, 0, sizeof tmp);
    if (argc >= 1) {
        if (idb_parse_query(ctx, &tmp, argv[0],
                            allow_none) < 0) {
            free(tmp.lo);
            free(tmp.hi);
            return JS_EXCEPTION;
        }
    } else if (!allow_none) {
        return JS_ThrowTypeError(ctx,
                                 "query argument required");
    }
    req = idb_new_request(ctx, tx, source, op, dbname,
                          store, index, 0);
    if (JS_IsException(req)) {
        free(tmp.lo);
        free(tmp.hi);
        return req;
    }
    rq = idb_req_of(req);
    rq->key_only = key_only;
    rq->has_lo = tmp.has_lo;
    rq->lo_open = tmp.lo_open;
    rq->lo = tmp.lo;
    rq->lolen = tmp.lolen;
    rq->has_hi = tmp.has_hi;
    rq->hi_open = tmp.hi_open;
    rq->hi = tmp.hi;
    rq->hilen = tmp.hilen;
    if (op == IDB_OP_GETALL && argc >= 2 &&
        JS_VALUE_GET_TAG(argv[1]) != JS_TAG_UNDEFINED) {
        double d = 0;
        JS_ToFloat64(ctx, &d, argv[1]);
        rq->count = d > 0 ? (int64_t)d : 0;
    }
    return req;
}
static JSValue idb_store_query(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv,
                               int magic)
{
    struct idb_storeobj *s = idb_store_of(this_val);
    int op, key_only = 0, allow_none = 0, write = 0;
    if (!s)
        return JS_ThrowTypeError(ctx, "not an object store");
    switch (magic) {
    case 0: op = IDB_OP_GET; break;
    case 1: op = IDB_OP_GET; key_only = 1; break;
    case 2: op = IDB_OP_GETALL; allow_none = 1; break;
    case 3: op = IDB_OP_GETALL; key_only = 1;
            allow_none = 1; break;
    case 4: op = IDB_OP_COUNT; allow_none = 1; break;
    case 5: op = IDB_OP_DELETE; write = 1; break;
    default: op = IDB_OP_CLEAR; write = 1;
             allow_none = 1; break;
    }
    if (idb_tx_check(ctx, s->tx, write) < 0)
        return JS_EXCEPTION;
    if (js_host_idb_count(s->dbname, s->name) < 0)
        return idb_throw(ctx, "InvalidStateError",
                         "object store deleted");
    if (op == IDB_OP_CLEAR)
        return idb_query_request(ctx, s->tx, this_val,
                                 s->dbname, s->name, 0, op,
                                 0, 0, argv, 1);
    return idb_query_request(ctx, s->tx, this_val, s->dbname,
                             s->name, 0, op, key_only, argc,
                             argv, allow_none);
}
static JSValue idb_index_query(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv,
                               int magic)
{
    struct idb_indexobj *s = idb_index_of(this_val);
    int op, key_only = 0, allow_none = 0;
    char kp[128];
    int unique, multi;
    if (!s)
        return JS_ThrowTypeError(ctx, "not an index");
    switch (magic) {
    case 0: op = IDB_OP_GET; break;
    case 1: op = IDB_OP_GET; key_only = 1; break;
    case 2: op = IDB_OP_GETALL; allow_none = 1; break;
    case 3: op = IDB_OP_GETALL; key_only = 1;
            allow_none = 1; break;
    default: op = IDB_OP_COUNT; allow_none = 1; break;
    }
    if (idb_tx_check(ctx, s->tx, 0) < 0)
        return JS_EXCEPTION;
    if (!idb_index_def(s->dbname, s->store, s->name, kp,
                       (int)sizeof kp, &unique, &multi))
        return idb_throw(ctx, "InvalidStateError",
                         "index deleted");
    return idb_query_request(ctx, s->tx, this_val, s->dbname,
                             s->store, s->name, op,
                             key_only, argc, argv,
                             allow_none);
}
/* OPFS-S1: openCursor / openKeyCursor (store + index) */
static JSValue idb_open_cursor(JSContext *ctx,
                               JSValueConst tx,
                               JSValueConst source,
                               const char *dbname,
                               const char *store,
                               const char *index,
                               int key_only, int argc,
                               JSValueConst *argv)
{
    int dir = IDB_DIR_NEXT;
    JSValue req, cur;
    struct idb_reqobj *rq;
    struct idb_cursorobj *c;
    if (argc >= 2 &&
        JS_VALUE_GET_TAG(argv[1]) != JS_TAG_UNDEFINED) {
        const char *ds = JS_ToCString(ctx, argv[1]);
        if (!ds)
            return JS_EXCEPTION;
        if (strcmp(ds, "next") == 0)
            dir = IDB_DIR_NEXT;
        else if (strcmp(ds, "prev") == 0)
            dir = IDB_DIR_PREV;
        else if (strcmp(ds, "nextunique") == 0)
            dir = IDB_DIR_NEXTUNIQUE;
        else if (strcmp(ds, "prevunique") == 0)
            dir = IDB_DIR_PREVUNIQUE;
        else {
            JS_FreeCString(ctx, ds);
            return JS_ThrowTypeError(
                ctx, "invalid cursor direction");
        }
        JS_FreeCString(ctx, ds);
    }
    req = idb_query_request(ctx, tx, source, dbname, store,
                            index, IDB_OP_CURSOR, key_only,
                            argc >= 1 ? 1 : 0, argv, 1);
    if (JS_IsException(req))
        return req;
    rq = idb_req_of(req);
    c = (struct idb_cursorobj *)calloc(1, sizeof *c);
    if (!c) {
        JS_FreeValue(ctx, req);
        return JS_ThrowOutOfMemory(ctx);
    }
    c->h.kind = IDB_K_CURSOR;
    c->request = JS_DupValue(ctx, req);
    c->source = JS_DupValue(ctx, source);
    js_scopy(c->dbname, dbname, (int)sizeof c->dbname);
    js_scopy(c->store, store, (int)sizeof c->store);
    js_scopy(c->index, index ? index : "",
             (int)sizeof c->index);
    c->dir = dir;
    c->key_only = key_only;
    c->cur_key = JS_UNDEFINED;
    c->cur_pkey = JS_UNDEFINED;
    c->cur_value = JS_UNDEFINED;
    c->busy = 1;
    cur = idb_wrap(ctx, key_only ? g_idb_cursor_class_id
                                 : g_idb_cursorval_class_id,
                   c);
    if (JS_IsException(cur)) {
        JS_FreeValue(ctx, req);
        return cur;
    }
    rq->cur = c;
    rq->cur_dir = dir;
    rq->cur_step = 0;
    rq->cur_keylen = -1;
    /* the request result slot holds the cursor from
       creation; each step dups it back out (exec), and
       the final step replaces it with null */
    JS_FreeValue(ctx, rq->result);
    rq->result = cur;
    return req;
}
static JSValue idb_store_cursor(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv,
                                int magic)
{
    struct idb_storeobj *s = idb_store_of(this_val);
    if (!s)
        return JS_ThrowTypeError(ctx, "not an object store");
    if (idb_tx_check(ctx, s->tx, 0) < 0)
        return JS_EXCEPTION;
    if (js_host_idb_count(s->dbname, s->name) < 0)
        return idb_throw(ctx, "InvalidStateError",
                         "object store deleted");
    return idb_open_cursor(ctx, s->tx, this_val, s->dbname,
                           s->name, 0, magic, argc, argv);
}
static JSValue idb_index_cursor(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv,
                                int magic)
{
    struct idb_indexobj *s = idb_index_of(this_val);
    char kp[128];
    int unique, multi;
    if (!s)
        return JS_ThrowTypeError(ctx, "not an index");
    if (idb_tx_check(ctx, s->tx, 0) < 0)
        return JS_EXCEPTION;
    if (!idb_index_def(s->dbname, s->store, s->name, kp,
                       (int)sizeof kp, &unique, &multi))
        return idb_throw(ctx, "InvalidStateError",
                         "index deleted");
    return idb_open_cursor(ctx, s->tx, this_val, s->dbname,
                           s->store, s->name, magic, argc,
                           argv);
}
static int idb_cursor_requeue(JSContext *ctx,
                              struct idb_cursorobj *c,
                              int step, int64_t adv,
                              JSValueConst key, int has_key)
{
    struct idb_reqobj *rq = idb_req_of(c->request);
    struct idb_txobj *t;
    JSValue arg;
    if (!rq)
        return -1;
    t = idb_tx_of(rq->tx);
    if (!t || t->state != IDB_TX_ACTIVE || t->committing) {
        idb_throw(ctx, "TransactionInactiveError",
                  "transaction is not active");
        return -1;
    }
    free(rq->cur_key);
    rq->cur_key = 0;
    rq->cur_keylen = -1;
    if (has_key) {
        struct idb_w w = {0, 0, 0, 0};
        idb_key_encode(ctx, key, &w);
        rq->cur_key = w.buf;
        rq->cur_keylen = w.len;
    }
    rq->cur_step = step;
    rq->cur_adv = adv;
    rq->ready = 0;
    c->busy = 1;
    t->pending++;
    arg = JS_DupValue(ctx, c->request);
    if (JS_EnqueueJob(ctx, idb_req_job, 1, &arg) < 0) {
        JS_FreeValue(ctx, arg);
        t->pending--;
        return -1;
    }
    return 0;
}
static JSValue idb_cursor_continue(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    struct idb_cursorobj *c = idb_cursor_of(this_val);
    int has_key = argc >= 1 &&
                  JS_VALUE_GET_TAG(argv[0]) !=
                      JS_TAG_UNDEFINED;
    if (!c)
        return JS_ThrowTypeError(ctx, "not a cursor");
    if (c->done || c->busy ||
        JS_VALUE_GET_TAG(c->cur_key) == JS_TAG_UNDEFINED)
        return idb_throw(ctx, "InvalidStateError",
                         "cursor is not positioned");
    if (has_key) {
        int rev = c->dir == IDB_DIR_PREV ||
                  c->dir == IDB_DIR_PREVUNIQUE;
        int cmp;
        if (!idb_key_valid(ctx, argv[0], 0))
            return idb_throw(ctx, "DataError",
                             "invalid key");
        cmp = idb_key_cmp_js(ctx, argv[0], c->cur_key);
        if (rev ? cmp >= 0 : cmp <= 0)
            return idb_throw(
                ctx, "DataError",
                "continue key not ahead of cursor");
    }
    if (idb_cursor_requeue(ctx, c, 1, 1,
                           has_key ? argv[0] : JS_UNDEFINED,
                           has_key) < 0)
        return JS_EXCEPTION;
    return JS_UNDEFINED;
}
static JSValue idb_cursor_advance(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    struct idb_cursorobj *c = idb_cursor_of(this_val);
    double d = 0;
    if (!c)
        return JS_ThrowTypeError(ctx, "not a cursor");
    if (argc < 1 || JS_ToFloat64(ctx, &d, argv[0]) < 0)
        return JS_EXCEPTION;
    if (!(d >= 1))
        return JS_ThrowTypeError(ctx,
                                 "advance count < 1");
    if (c->done || c->busy ||
        JS_VALUE_GET_TAG(c->cur_key) == JS_TAG_UNDEFINED)
        return idb_throw(ctx, "InvalidStateError",
                         "cursor is not positioned");
    if (idb_cursor_requeue(ctx, c, 2, (int64_t)d,
                           JS_UNDEFINED, 0) < 0)
        return JS_EXCEPTION;
    return JS_UNDEFINED;
}
static JSValue idb_cursor_update(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    struct idb_cursorobj *c = idb_cursor_of(this_val);
    struct idb_reqobj *rq;
    JSValue req;
    struct idb_reqobj *nrq;
    struct idb_w kw = {0, 0, 0, 0}, vw = {0, 0, 0, 0};
    void *seen[64];
    char kp[128];
    int kp_len = -1, autoinc = 0, rc;
    if (!c)
        return JS_ThrowTypeError(ctx, "not a cursor");
    if (argc < 1)
        return JS_ThrowTypeError(ctx,
                                 "update requires a value");
    if (c->done ||
        JS_VALUE_GET_TAG(c->cur_pkey) == JS_TAG_UNDEFINED)
        return idb_throw(ctx, "InvalidStateError",
                         "cursor is not positioned");
    rq = idb_req_of(c->request);
    if (!rq || idb_tx_check(ctx, rq->tx, 1) < 0)
        return JS_EXCEPTION;
    if (js_host_idb_store_info(c->dbname, c->store, kp,
                               (int)sizeof kp, &kp_len,
                               &autoinc) != 0)
        return idb_throw(ctx, "InvalidStateError",
                         "object store deleted");
    rc = idb_ser_value(ctx, argv[0], &vw, 0, seen, 0);
    if (rc == -2) {
        free(vw.buf);
        return JS_EXCEPTION;
    }
    if (rc != 0) {
        free(vw.buf);
        return idb_throw(ctx, "DataCloneError",
                         "value is not cloneable");
    }
    if (vw.len > IDB_VAL_MAX) {
        free(vw.buf);
        return idb_throw(ctx, "QuotaExceededError",
                         "value too large");
    }
    if (kp_len >= 0) {
        struct idb_r r = {vw.buf, vw.len, 0, 0};
        JSValue clone = idb_deser_value(ctx, &r, 0);
        JSValue k;
        int found = 0, same;
        k = idb_kp_extract(ctx, clone, kp, &found);
        JS_FreeValue(ctx, clone);
        same = found &&
               idb_key_cmp_js(ctx, k, c->cur_pkey) == 0;
        JS_FreeValue(ctx, k);
        if (!same) {
            free(vw.buf);
            return idb_throw(
                ctx, "DataError",
                "update value key does not match cursor");
        }
    }
    idb_key_encode(ctx, c->cur_pkey, &kw);
    req = idb_new_request(ctx, rq->tx, this_val,
                          IDB_OP_PUT, c->dbname, c->store,
                          0, 0);
    if (JS_IsException(req)) {
        free(kw.buf);
        free(vw.buf);
        return req;
    }
    nrq = idb_req_of(req);
    nrq->key = kw.buf;
    nrq->keylen = kw.len;
    nrq->val = vw.buf;
    nrq->vallen = vw.len;
    return req;
}
static JSValue idb_cursor_delete(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    struct idb_cursorobj *c = idb_cursor_of(this_val);
    struct idb_reqobj *rq;
    JSValue req;
    struct idb_reqobj *nrq;
    struct idb_w kw = {0, 0, 0, 0};
    (void)argc;
    (void)argv;
    if (!c)
        return JS_ThrowTypeError(ctx, "not a cursor");
    if (c->done ||
        JS_VALUE_GET_TAG(c->cur_pkey) == JS_TAG_UNDEFINED)
        return idb_throw(ctx, "InvalidStateError",
                         "cursor is not positioned");
    rq = idb_req_of(c->request);
    if (!rq || idb_tx_check(ctx, rq->tx, 1) < 0)
        return JS_EXCEPTION;
    idb_key_encode(ctx, c->cur_pkey, &kw);
    req = idb_new_request(ctx, rq->tx, this_val,
                          IDB_OP_DELETE, c->dbname,
                          c->store, 0, 0);
    if (JS_IsException(req)) {
        free(kw.buf);
        return req;
    }
    nrq = idb_req_of(req);
    nrq->has_lo = nrq->has_hi = 1;
    nrq->lo = idb_dup_bytes(kw.buf, kw.len);
    nrq->lolen = kw.len;
    nrq->hi = kw.buf;
    nrq->hilen = kw.len;
    return req;
}
static JSValue idb_cursor_key_get(JSContext *ctx,
                                  JSValueConst this_val)
{
    struct idb_cursorobj *c = idb_cursor_of(this_val);
    return c ? JS_DupValue(ctx, c->cur_key) : JS_UNDEFINED;
}
static JSValue idb_cursor_pkey_get(JSContext *ctx,
                                   JSValueConst this_val)
{
    struct idb_cursorobj *c = idb_cursor_of(this_val);
    return c ? JS_DupValue(ctx, c->cur_pkey)
             : JS_UNDEFINED;
}
static JSValue idb_cursor_value_get(JSContext *ctx,
                                    JSValueConst this_val)
{
    struct idb_cursorobj *c = idb_cursor_of(this_val);
    return c ? JS_DupValue(ctx, c->cur_value)
             : JS_UNDEFINED;
}
static JSValue idb_cursor_dir_get(JSContext *ctx,
                                  JSValueConst this_val)
{
    static const char *const names[4] = {
        "next", "prev", "nextunique", "prevunique"};
    struct idb_cursorobj *c = idb_cursor_of(this_val);
    return JS_NewString(ctx, c ? names[c->dir & 3]
                               : "next");
}
static JSValue idb_cursor_source_get(JSContext *ctx,
                                     JSValueConst this_val)
{
    struct idb_cursorobj *c = idb_cursor_of(this_val);
    return c ? JS_DupValue(ctx, c->source) : JS_NULL;
}
static JSValue idb_cursor_req_get(JSContext *ctx,
                                  JSValueConst this_val)
{
    struct idb_cursorobj *c = idb_cursor_of(this_val);
    return c ? JS_DupValue(ctx, c->request) : JS_NULL;
}
static const JSCFunctionListEntry idb_cursor_proto_funcs[] = {
    JS_CFUNC_DEF("continue", 0, idb_cursor_continue),
    JS_CFUNC_DEF("advance", 1, idb_cursor_advance),
    JS_CFUNC_DEF("update", 1, idb_cursor_update),
    JS_CFUNC_DEF("delete", 0, idb_cursor_delete),
    JS_CFUNC_DEF("addEventListener", 2, idb_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 idb_remove_listener),
    JS_CGETSET_DEF("key", idb_cursor_key_get, 0),
    JS_CGETSET_DEF("primaryKey", idb_cursor_pkey_get, 0),
    JS_CGETSET_DEF("direction", idb_cursor_dir_get, 0),
    JS_CGETSET_DEF("source", idb_cursor_source_get, 0),
    JS_CGETSET_DEF("request", idb_cursor_req_get, 0),
};
static const JSCFunctionListEntry
    idb_cursorval_proto_funcs[] = {
        JS_CFUNC_DEF("continue", 0, idb_cursor_continue),
        JS_CFUNC_DEF("advance", 1, idb_cursor_advance),
        JS_CFUNC_DEF("update", 1, idb_cursor_update),
        JS_CFUNC_DEF("delete", 0, idb_cursor_delete),
        JS_CFUNC_DEF("addEventListener", 2,
                     idb_add_listener),
        JS_CFUNC_DEF("removeEventListener", 2,
                     idb_remove_listener),
        JS_CGETSET_DEF("key", idb_cursor_key_get, 0),
        JS_CGETSET_DEF("primaryKey", idb_cursor_pkey_get, 0),
        JS_CGETSET_DEF("value", idb_cursor_value_get, 0),
        JS_CGETSET_DEF("direction", idb_cursor_dir_get, 0),
        JS_CGETSET_DEF("source", idb_cursor_source_get, 0),
        JS_CGETSET_DEF("request", idb_cursor_req_get, 0),
    };
static JSValue idb_store_create_index(JSContext *ctx,
                                      JSValueConst this_val,
                                      int argc,
                                      JSValueConst *argv)
{
    struct idb_storeobj *s = idb_store_of(this_val);
    struct idb_txobj *t;
    char name[64], kp[128];
    int unique = 0, multi = 0, rc;
    if (!s)
        return JS_ThrowTypeError(ctx, "not an object store");
    t = idb_tx_of(s->tx);
    if (!t || t->mode != IDB_MODE_VC ||
        t->state != IDB_TX_ACTIVE)
        return idb_throw(ctx, "InvalidStateError",
                         "createIndex outside "
                         "versionchange");
    if (argc < 2)
        return JS_ThrowTypeError(
            ctx, "createIndex requires name and keyPath");
    if (idb_name_arg(ctx, argv[0], name,
                     (int)sizeof name) < 0)
        return JS_EXCEPTION;
    if (JS_VALUE_GET_TAG(argv[1]) != JS_TAG_STRING ||
        idb_name_arg(ctx, argv[1], kp, (int)sizeof kp) < 0 ||
        !idb_kp_valid(kp))
        return idb_throw(ctx, "SyntaxError",
                         "invalid index keyPath");
    if (argc >= 3 &&
        JS_VALUE_GET_TAG(argv[2]) == JS_TAG_OBJECT) {
        JSValue v = JS_GetPropertyStr(ctx, argv[2],
                                      "unique");
        unique = JS_ToBool(ctx, v) == 1;
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[2], "multiEntry");
        multi = JS_ToBool(ctx, v) == 1;
        JS_FreeValue(ctx, v);
    }
    rc = js_host_idb_index_add(s->dbname, s->name, name, kp,
                               unique, multi);
    if (rc == 3)
        return idb_throw(ctx, "ConstraintError",
                         "index already exists");
    if (rc == 2)
        return idb_throw(ctx, "QuotaExceededError",
                         "index quota exceeded");
    if (rc != 0)
        return idb_throw(ctx, "InvalidStateError",
                         "object store deleted");
    {
        struct idb_undo u;
        memset(&u, 0, sizeof u);
        u.type = IDB_U_INDEX_ADD;
        js_scopy(u.store, s->name, (int)sizeof u.store);
        js_scopy(u.name, name, (int)sizeof u.name);
        idb_undo_push(t, &u);
    }
    return idb_new_index(ctx, s->db, s->tx, s->dbname,
                         s->name, name, kp, unique, multi);
}
static JSValue idb_store_delete_index(JSContext *ctx,
                                      JSValueConst this_val,
                                      int argc,
                                      JSValueConst *argv)
{
    struct idb_storeobj *s = idb_store_of(this_val);
    struct idb_txobj *t;
    char name[64], kp[128];
    int unique, multi;
    if (!s)
        return JS_ThrowTypeError(ctx, "not an object store");
    t = idb_tx_of(s->tx);
    if (!t || t->mode != IDB_MODE_VC ||
        t->state != IDB_TX_ACTIVE)
        return idb_throw(ctx, "InvalidStateError",
                         "deleteIndex outside "
                         "versionchange");
    if (argc < 1 ||
        idb_name_arg(ctx, argv[0], name,
                     (int)sizeof name) < 0)
        return JS_EXCEPTION;
    if (!idb_index_def(s->dbname, s->name, name, kp,
                       (int)sizeof kp, &unique, &multi))
        return idb_throw(ctx, "NotFoundError",
                         "no such index");
    js_host_idb_index_del(s->dbname, s->name, name);
    {
        struct idb_undo u;
        memset(&u, 0, sizeof u);
        u.type = IDB_U_INDEX_DEL;
        js_scopy(u.store, s->name, (int)sizeof u.store);
        js_scopy(u.name, name, (int)sizeof u.name);
        js_scopy(u.kp, kp, (int)sizeof u.kp);
        u.unique = unique;
        u.multi = multi;
        idb_undo_push(t, &u);
    }
    return JS_UNDEFINED;
}
static JSValue idb_store_index(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    struct idb_storeobj *s = idb_store_of(this_val);
    char name[64], kp[128];
    int unique, multi;
    if (!s)
        return JS_ThrowTypeError(ctx, "not an object store");
    if (argc < 1 ||
        idb_name_arg(ctx, argv[0], name,
                     (int)sizeof name) < 0)
        return JS_EXCEPTION;
    if (!idb_index_def(s->dbname, s->name, name, kp,
                       (int)sizeof kp, &unique, &multi))
        return idb_throw(ctx, "NotFoundError",
                         "no such index");
    return idb_new_index(ctx, s->db, s->tx, s->dbname,
                         s->name, name, kp, unique, multi);
}
static JSValue idb_name_list(JSContext *ctx, char names[][64],
                             int n)
{
    JSValue arr = JS_NewArray(ctx);
    int i, j;
    for (i = 1; i < n; i++) {
        char tmp[64];
        strcpy(tmp, names[i]);
        j = i - 1;
        while (j >= 0 && strcmp(names[j], tmp) > 0) {
            strcpy(names[j + 1], names[j]);
            j--;
        }
        strcpy(names[j + 1], tmp);
    }
    for (i = 0; i < n; i++)
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i,
                             JS_NewString(ctx, names[i]));
    return arr;
}
static JSValue idb_store_name_get(JSContext *ctx,
                                  JSValueConst this_val)
{
    struct idb_storeobj *s = idb_store_of(this_val);
    return JS_NewString(ctx, s ? s->name : "");
}
static JSValue idb_store_kp_get(JSContext *ctx,
                                JSValueConst this_val)
{
    struct idb_storeobj *s = idb_store_of(this_val);
    char kp[128];
    int kp_len = -1, autoinc = 0;
    if (!s || js_host_idb_store_info(s->dbname, s->name, kp,
                                     (int)sizeof kp,
                                     &kp_len,
                                     &autoinc) != 0)
        return JS_NULL;
    return kp_len >= 0 ? JS_NewString(ctx, kp) : JS_NULL;
}
static JSValue idb_store_autoinc_get(JSContext *ctx,
                                     JSValueConst this_val)
{
    struct idb_storeobj *s = idb_store_of(this_val);
    char kp[128];
    int kp_len = -1, autoinc = 0;
    if (s)
        js_host_idb_store_info(s->dbname, s->name, kp,
                               (int)sizeof kp, &kp_len,
                               &autoinc);
    return JS_NewBool(ctx, autoinc);
}
static JSValue idb_store_indexes_get(JSContext *ctx,
                                     JSValueConst this_val)
{
    struct idb_storeobj *s = idb_store_of(this_val);
    char names[4][64];
    int n = 0, i;
    if (s)
        for (i = 0; i < 4; i++) {
            char kp[128];
            int unique, multi;
            if (js_host_idb_index_list(
                    s->dbname, s->name, i, names[n],
                    64, kp, (int)sizeof kp, &unique,
                    &multi) < 0)
                break;
            n++;
        }
    return idb_name_list(ctx, names, n);
}
static JSValue idb_store_tx_get(JSContext *ctx,
                                JSValueConst this_val)
{
    struct idb_storeobj *s = idb_store_of(this_val);
    return s ? JS_DupValue(ctx, s->tx) : JS_UNDEFINED;
}
static JSValue idb_index_name_get(JSContext *ctx,
                                  JSValueConst this_val)
{
    struct idb_indexobj *s = idb_index_of(this_val);
    return JS_NewString(ctx, s ? s->name : "");
}
static JSValue idb_index_kp_get(JSContext *ctx,
                                JSValueConst this_val)
{
    struct idb_indexobj *s = idb_index_of(this_val);
    return JS_NewString(ctx, s ? s->kp : "");
}
static JSValue idb_index_unique_get(JSContext *ctx,
                                    JSValueConst this_val)
{
    struct idb_indexobj *s = idb_index_of(this_val);
    return JS_NewBool(ctx, s ? s->unique : 0);
}
static JSValue idb_index_multi_get(JSContext *ctx,
                                   JSValueConst this_val)
{
    struct idb_indexobj *s = idb_index_of(this_val);
    return JS_NewBool(ctx, s ? s->multi : 0);
}
static JSValue idb_index_store_get(JSContext *ctx,
                                   JSValueConst this_val)
{
    struct idb_indexobj *s = idb_index_of(this_val);
    if (!s)
        return JS_UNDEFINED;
    return idb_new_store(ctx, s->db, s->tx, s->dbname,
                         s->store);
}
static const JSCFunctionListEntry idb_store_proto_funcs[] = {
    JS_CFUNC_MAGIC_DEF("put", 1, idb_store_put, 0),
    JS_CFUNC_MAGIC_DEF("add", 1, idb_store_put, 1),
    JS_CFUNC_MAGIC_DEF("get", 1, idb_store_query, 0),
    JS_CFUNC_MAGIC_DEF("getKey", 1, idb_store_query, 1),
    JS_CFUNC_MAGIC_DEF("getAll", 0, idb_store_query, 2),
    JS_CFUNC_MAGIC_DEF("getAllKeys", 0, idb_store_query, 3),
    JS_CFUNC_MAGIC_DEF("count", 0, idb_store_query, 4),
    JS_CFUNC_MAGIC_DEF("delete", 1, idb_store_query, 5),
    JS_CFUNC_MAGIC_DEF("clear", 0, idb_store_query, 6),
    JS_CFUNC_DEF("createIndex", 2, idb_store_create_index),
    JS_CFUNC_DEF("deleteIndex", 1, idb_store_delete_index),
    JS_CFUNC_DEF("index", 1, idb_store_index),
    JS_CFUNC_MAGIC_DEF("openCursor", 0, idb_store_cursor,
                       0),
    JS_CFUNC_MAGIC_DEF("openKeyCursor", 0,
                       idb_store_cursor, 1),
    JS_CFUNC_DEF("addEventListener", 2, idb_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 idb_remove_listener),
    JS_CGETSET_DEF("name", idb_store_name_get, 0),
    JS_CGETSET_DEF("keyPath", idb_store_kp_get, 0),
    JS_CGETSET_DEF("autoIncrement", idb_store_autoinc_get,
                   0),
    JS_CGETSET_DEF("indexNames", idb_store_indexes_get, 0),
    JS_CGETSET_DEF("transaction", idb_store_tx_get, 0),
};
static const JSCFunctionListEntry idb_index_proto_funcs[] = {
    JS_CFUNC_MAGIC_DEF("get", 1, idb_index_query, 0),
    JS_CFUNC_MAGIC_DEF("getKey", 1, idb_index_query, 1),
    JS_CFUNC_MAGIC_DEF("getAll", 0, idb_index_query, 2),
    JS_CFUNC_MAGIC_DEF("getAllKeys", 0, idb_index_query, 3),
    JS_CFUNC_MAGIC_DEF("count", 0, idb_index_query, 4),
    JS_CFUNC_MAGIC_DEF("openCursor", 0, idb_index_cursor,
                       0),
    JS_CFUNC_MAGIC_DEF("openKeyCursor", 0,
                       idb_index_cursor, 1),
    JS_CFUNC_DEF("addEventListener", 2, idb_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 idb_remove_listener),
    JS_CGETSET_DEF("name", idb_index_name_get, 0),
    JS_CGETSET_DEF("keyPath", idb_index_kp_get, 0),
    JS_CGETSET_DEF("unique", idb_index_unique_get, 0),
    JS_CGETSET_DEF("multiEntry", idb_index_multi_get, 0),
    JS_CGETSET_DEF("objectStore", idb_index_store_get, 0),
};
/* ----- transaction methods ----- */
static JSValue idb_tx_object_store(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    struct idb_txobj *t = idb_tx_of(this_val);
    char name[64];
    int i, in_scope = 0;
    if (!t)
        return JS_ThrowTypeError(ctx, "not a transaction");
    if (argc < 1 ||
        idb_name_arg(ctx, argv[0], name,
                     (int)sizeof name) < 0)
        return JS_EXCEPTION;
    if (t->mode == IDB_MODE_VC)
        in_scope = js_host_idb_count(t->dbname, name) >= 0;
    else {
        for (i = 0; i < t->nscope; i++)
            if (strcmp(t->scope[i], name) == 0)
                in_scope = 1;
    }
    if (!in_scope)
        return idb_throw(ctx, "NotFoundError",
                         "store not in transaction scope");
    return idb_new_store(ctx, t->db, this_val, t->dbname,
                         name);
}
static JSValue idb_tx_abort(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    struct idb_txobj *t = idb_tx_of(this_val);
    (void)argc;
    (void)argv;
    if (!t)
        return JS_ThrowTypeError(ctx, "not a transaction");
    if (t->state != IDB_TX_ACTIVE)
        return idb_throw(ctx, "InvalidStateError",
                         "transaction already finished");
    idb_tx_do_abort(ctx, this_val, "AbortError");
    return JS_UNDEFINED;
}
static JSValue idb_tx_commit(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv)
{
    struct idb_txobj *t = idb_tx_of(this_val);
    (void)argc;
    (void)argv;
    if (!t)
        return JS_ThrowTypeError(ctx, "not a transaction");
    if (t->state != IDB_TX_ACTIVE)
        return idb_throw(ctx, "InvalidStateError",
                         "transaction already finished");
    t->committing = 1;
    idb_tx_maybe_complete(ctx, this_val);
    return JS_UNDEFINED;
}
static JSValue idb_tx_db_get(JSContext *ctx,
                             JSValueConst this_val)
{
    struct idb_txobj *t = idb_tx_of(this_val);
    return t ? JS_DupValue(ctx, t->db) : JS_UNDEFINED;
}
static JSValue idb_tx_mode_get(JSContext *ctx,
                               JSValueConst this_val)
{
    struct idb_txobj *t = idb_tx_of(this_val);
    return JS_NewString(
        ctx, !t ? "readonly"
                : t->mode == IDB_MODE_RW ? "readwrite"
                : t->mode == IDB_MODE_VC ? "versionchange"
                                         : "readonly");
}
static JSValue idb_tx_scope_get(JSContext *ctx,
                                JSValueConst this_val)
{
    struct idb_txobj *t = idb_tx_of(this_val);
    char names[6][64];
    int n = 0, i;
    if (t && t->mode == IDB_MODE_VC) {
        for (i = 0; i < 6; i++) {
            if (js_host_idb_store_list(t->dbname, i,
                                       names[n], 64) < 0)
                break;
            n++;
        }
    } else if (t) {
        n = t->nscope;
        for (i = 0; i < n; i++)
            strcpy(names[i], t->scope[i]);
    }
    return idb_name_list(ctx, names, n);
}
static JSValue idb_tx_error_get(JSContext *ctx,
                                JSValueConst this_val)
{
    struct idb_txobj *t = idb_tx_of(this_val);
    return t ? JS_DupValue(ctx, t->err) : JS_NULL;
}
static JSValue idb_tx_durability_get(JSContext *ctx,
                                     JSValueConst this_val)
{
    (void)this_val;
    return JS_NewString(ctx, "default");
}
static const JSCFunctionListEntry idb_tx_proto_funcs[] = {
    JS_CFUNC_DEF("objectStore", 1, idb_tx_object_store),
    JS_CFUNC_DEF("abort", 0, idb_tx_abort),
    JS_CFUNC_DEF("commit", 0, idb_tx_commit),
    JS_CFUNC_DEF("addEventListener", 2, idb_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 idb_remove_listener),
    JS_CGETSET_DEF("db", idb_tx_db_get, 0),
    JS_CGETSET_DEF("mode", idb_tx_mode_get, 0),
    JS_CGETSET_DEF("objectStoreNames", idb_tx_scope_get, 0),
    JS_CGETSET_DEF("error", idb_tx_error_get, 0),
    JS_CGETSET_DEF("durability", idb_tx_durability_get, 0),
};
/* ----- database methods ----- */
static JSValue idb_db_name_get(JSContext *ctx,
                               JSValueConst this_val)
{
    struct idb_dbobj *d = idb_db_of(this_val);
    return JS_NewString(ctx, d ? d->name : "");
}
static JSValue idb_db_version_get(JSContext *ctx,
                                  JSValueConst this_val)
{
    struct idb_dbobj *d = idb_db_of(this_val);
    return JS_NewInt64(ctx, d ? d->version : 0);
}
static JSValue idb_db_stores_get(JSContext *ctx,
                                 JSValueConst this_val)
{
    struct idb_dbobj *d = idb_db_of(this_val);
    char names[6][64];
    int n = 0, i;
    if (d)
        for (i = 0; i < 6; i++) {
            if (js_host_idb_store_list(d->name, i, names[n],
                                       64) < 0)
                break;
            n++;
        }
    return idb_name_list(ctx, names, n);
}
static JSValue idb_db_transaction(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    struct idb_dbobj *d = idb_db_of(this_val);
    char names[6][64];
    int n = 0, mode = IDB_MODE_RO, i;
    JSValue tx;
    struct idb_txobj *t;
    if (!d)
        return JS_ThrowTypeError(ctx, "not a database");
    if (d->closed)
        return idb_throw(ctx, "InvalidStateError",
                         "database connection closed");
    if (argc < 1)
        return JS_ThrowTypeError(
            ctx, "transaction requires store names");
    if (JS_IsArray(ctx, argv[0])) {
        JSValue lv = JS_GetPropertyStr(ctx, argv[0],
                                       "length");
        int64_t m = 0;
        JS_ToInt64(ctx, &m, lv);
        JS_FreeValue(ctx, lv);
        if (m <= 0)
            return idb_throw(ctx, "InvalidStateError",
                             "empty store list");
        if (m > 6)
            return idb_throw(ctx, "DataError",
                             "too many stores");
        for (i = 0; i < m; i++) {
            JSValue item =
                JS_GetPropertyUint32(ctx, argv[0],
                                     (uint32_t)i);
            int rc = idb_name_arg(ctx, item, names[n], 64);
            JS_FreeValue(ctx, item);
            if (rc < 0)
                return JS_EXCEPTION;
            n++;
        }
    } else {
        if (idb_name_arg(ctx, argv[0], names[0], 64) < 0)
            return JS_EXCEPTION;
        n = 1;
    }
    if (argc >= 2 &&
        JS_VALUE_GET_TAG(argv[1]) != JS_TAG_UNDEFINED) {
        const char *m = JS_ToCString(ctx, argv[1]);
        if (!m)
            return JS_EXCEPTION;
        if (strcmp(m, "readonly") == 0)
            mode = IDB_MODE_RO;
        else if (strcmp(m, "readwrite") == 0)
            mode = IDB_MODE_RW;
        else {
            JS_FreeCString(ctx, m);
            return JS_ThrowTypeError(ctx,
                                     "invalid mode");
        }
        JS_FreeCString(ctx, m);
    }
    for (i = 0; i < n; i++)
        if (js_host_idb_count(d->name, names[i]) < 0)
            return idb_throw(ctx, "NotFoundError",
                             "no such object store");
    tx = idb_new_tx(ctx, this_val, d->name, mode);
    if (JS_IsException(tx))
        return tx;
    t = idb_tx_of(tx);
    t->nscope = n;
    for (i = 0; i < n; i++)
        strcpy(t->scope[i], names[i]);
    return tx;
}
static JSValue idb_db_create_store(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    struct idb_dbobj *d = idb_db_of(this_val);
    struct idb_txobj *t;
    char name[64], kp[128];
    int has_kp = 0, autoinc = 0, rc;
    if (!d)
        return JS_ThrowTypeError(ctx, "not a database");
    t = idb_tx_of(d->vc_tx);
    if (!t || t->state != IDB_TX_ACTIVE)
        return idb_throw(ctx, "InvalidStateError",
                         "createObjectStore outside "
                         "versionchange");
    if (argc < 1 ||
        idb_name_arg(ctx, argv[0], name,
                     (int)sizeof name) < 0)
        return JS_EXCEPTION;
    if (argc >= 2 &&
        JS_VALUE_GET_TAG(argv[1]) == JS_TAG_OBJECT) {
        JSValue v = JS_GetPropertyStr(ctx, argv[1],
                                      "keyPath");
        if (JS_VALUE_GET_TAG(v) == JS_TAG_STRING) {
            if (idb_name_arg(ctx, v, kp,
                             (int)sizeof kp) < 0 ||
                !idb_kp_valid(kp)) {
                JS_FreeValue(ctx, v);
                return idb_throw(ctx, "SyntaxError",
                                 "invalid keyPath");
            }
            has_kp = 1;
        } else if (JS_VALUE_GET_TAG(v) != JS_TAG_UNDEFINED &&
                   JS_VALUE_GET_TAG(v) != JS_TAG_NULL) {
            JS_FreeValue(ctx, v);
            return idb_throw(ctx, "SyntaxError",
                             "invalid keyPath");
        }
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "autoIncrement");
        autoinc = JS_ToBool(ctx, v) == 1;
        JS_FreeValue(ctx, v);
    }
    rc = js_host_idb_store_add(d->name, name,
                               has_kp ? kp : 0, autoinc);
    if (rc == 3)
        return idb_throw(ctx, "ConstraintError",
                         "object store already exists");
    if (rc == 2)
        return idb_throw(ctx, "QuotaExceededError",
                         "object store quota exceeded");
    if (rc != 0)
        return idb_throw(ctx, "InvalidStateError",
                         "database gone");
    {
        struct idb_undo u;
        memset(&u, 0, sizeof u);
        u.type = IDB_U_STORE_ADD;
        js_scopy(u.store, name, (int)sizeof u.store);
        idb_undo_push(t, &u);
    }
    return idb_new_store(ctx, this_val, d->vc_tx, d->name,
                         name);
}
static JSValue idb_db_delete_store(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    struct idb_dbobj *d = idb_db_of(this_val);
    struct idb_txobj *t;
    char name[64], kp[128];
    int kp_len = -1, autoinc = 0, i;
    struct idb_undo u;
    if (!d)
        return JS_ThrowTypeError(ctx, "not a database");
    t = idb_tx_of(d->vc_tx);
    if (!t || t->state != IDB_TX_ACTIVE)
        return idb_throw(ctx, "InvalidStateError",
                         "deleteObjectStore outside "
                         "versionchange");
    if (argc < 1 ||
        idb_name_arg(ctx, argv[0], name,
                     (int)sizeof name) < 0)
        return JS_EXCEPTION;
    if (js_host_idb_store_info(d->name, name, kp,
                               (int)sizeof kp, &kp_len,
                               &autoinc) != 0)
        return idb_throw(ctx, "NotFoundError",
                         "no such object store");
    memset(&u, 0, sizeof u);
    u.type = IDB_U_STORE_DEL;
    js_scopy(u.store, name, (int)sizeof u.store);
    u.kp_len = kp_len;
    if (kp_len > 0)
        js_scopy(u.kp, kp, (int)sizeof u.kp);
    u.autoinc = autoinc;
    for (i = 0; i < 4; i++) {
        char ikp[128];
        int unique, multi;
        if (js_host_idb_index_list(d->name, name, i,
                                   u.idxname[u.nidx], 64,
                                   ikp, (int)sizeof ikp,
                                   &unique, &multi) < 0)
            break;
        js_scopy(u.idxkp[u.nidx], ikp,
                 (int)sizeof u.idxkp[0]);
        u.idxflags[u.nidx] = unique | (multi << 1);
        u.nidx++;
    }
    u.nsnap = idb_snapshot_store(d->name, name, &u.snap);
    if (u.nsnap < 0)
        u.nsnap = 0;
    js_host_idb_store_del(d->name, name);
    idb_undo_push(t, &u);
    return JS_UNDEFINED;
}
static JSValue idb_db_close(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    struct idb_dbobj *d = idb_db_of(this_val);
    (void)argc;
    (void)argv;
    if (d && !d->closed) {
        d->closed = 1;
        idb_wake_parked(ctx); /* OPFS-S1 blocked wake */
    }
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry idb_db_proto_funcs[] = {
    JS_CFUNC_DEF("transaction", 1, idb_db_transaction),
    JS_CFUNC_DEF("createObjectStore", 1,
                 idb_db_create_store),
    JS_CFUNC_DEF("deleteObjectStore", 1,
                 idb_db_delete_store),
    JS_CFUNC_DEF("close", 0, idb_db_close),
    JS_CFUNC_DEF("addEventListener", 2, idb_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 idb_remove_listener),
    JS_CGETSET_DEF("name", idb_db_name_get, 0),
    JS_CGETSET_DEF("version", idb_db_version_get, 0),
    JS_CGETSET_DEF("objectStoreNames", idb_db_stores_get, 0),
};
/* ----- request properties ----- */
static JSValue idb_req_result_get(JSContext *ctx,
                                  JSValueConst this_val)
{
    struct idb_reqobj *rq = idb_req_of(this_val);
    if (!rq)
        return JS_UNDEFINED;
    if (!rq->ready && rq->op != IDB_OP_OPEN)
        return idb_throw(ctx, "InvalidStateError",
                         "request not finished");
    if (!rq->ready &&
        JS_VALUE_GET_TAG(rq->result) == JS_TAG_UNDEFINED)
        return idb_throw(ctx, "InvalidStateError",
                         "request not finished");
    return JS_DupValue(ctx, rq->result);
}
static JSValue idb_req_error_get(JSContext *ctx,
                                 JSValueConst this_val)
{
    struct idb_reqobj *rq = idb_req_of(this_val);
    if (!rq)
        return JS_NULL;
    if (!rq->ready)
        return idb_throw(ctx, "InvalidStateError",
                         "request not finished");
    return JS_DupValue(ctx, rq->error);
}
static JSValue idb_req_ready_get(JSContext *ctx,
                                 JSValueConst this_val)
{
    struct idb_reqobj *rq = idb_req_of(this_val);
    return JS_NewString(ctx,
                        rq && rq->ready ? "done"
                                        : "pending");
}
static JSValue idb_req_source_get(JSContext *ctx,
                                  JSValueConst this_val)
{
    struct idb_reqobj *rq = idb_req_of(this_val);
    return rq ? JS_DupValue(ctx, rq->source) : JS_NULL;
}
static JSValue idb_req_tx_get(JSContext *ctx,
                              JSValueConst this_val)
{
    struct idb_reqobj *rq = idb_req_of(this_val);
    if (!rq ||
        JS_VALUE_GET_TAG(rq->tx) != JS_TAG_OBJECT)
        return JS_NULL;
    return JS_DupValue(ctx, rq->tx);
}
static const JSCFunctionListEntry idb_req_proto_funcs[] = {
    JS_CFUNC_DEF("addEventListener", 2, idb_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 idb_remove_listener),
    JS_CGETSET_DEF("result", idb_req_result_get, 0),
    JS_CGETSET_DEF("error", idb_req_error_get, 0),
    JS_CGETSET_DEF("readyState", idb_req_ready_get, 0),
    JS_CGETSET_DEF("source", idb_req_source_get, 0),
    JS_CGETSET_DEF("transaction", idb_req_tx_get, 0),
};
/* ----- key range ----- */
static JSValue idb_new_range(JSContext *ctx, int has_lo,
                             JSValueConst lo, int lo_open,
                             int has_hi, JSValueConst hi,
                             int hi_open)
{
    struct idb_rangeobj *r =
        (struct idb_rangeobj *)calloc(1, sizeof *r);
    struct idb_w w = {0, 0, 0, 0};
    if (!r)
        return JS_ThrowOutOfMemory(ctx);
    r->h.kind = IDB_K_RANGE;
    r->has_lo = has_lo;
    r->lo_open = lo_open;
    r->has_hi = has_hi;
    r->hi_open = hi_open;
    if (has_lo) {
        idb_key_encode(ctx, lo, &w);
        r->lo = w.buf;
        r->lolen = w.len;
        memset(&w, 0, sizeof w);
    }
    if (has_hi) {
        idb_key_encode(ctx, hi, &w);
        r->hi = w.buf;
        r->hilen = w.len;
    }
    return idb_wrap(ctx, g_idb_range_class_id, r);
}
static JSValue idb_range_only(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 1 || !idb_key_valid(ctx, argv[0], 0))
        return idb_throw(ctx, "DataError", "invalid key");
    return idb_new_range(ctx, 1, argv[0], 0, 1, argv[0], 0);
}
static JSValue idb_range_bound(JSContext *ctx,
                               JSValueConst this_val, int argc,
                               JSValueConst *argv)
{
    int lo_open, hi_open, c;
    (void)this_val;
    if (argc < 2 || !idb_key_valid(ctx, argv[0], 0) ||
        !idb_key_valid(ctx, argv[1], 0))
        return idb_throw(ctx, "DataError", "invalid key");
    lo_open = argc >= 3 && JS_ToBool(ctx, argv[2]) == 1;
    hi_open = argc >= 4 && JS_ToBool(ctx, argv[3]) == 1;
    c = idb_key_cmp_js(ctx, argv[0], argv[1]);
    if (c > 0 || (c == 0 && (lo_open || hi_open)))
        return idb_throw(ctx, "DataError",
                         "invalid key range");
    return idb_new_range(ctx, 1, argv[0], lo_open, 1, argv[1],
                         hi_open);
}
static JSValue idb_range_lower(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 1 || !idb_key_valid(ctx, argv[0], 0))
        return idb_throw(ctx, "DataError", "invalid key");
    return idb_new_range(
        ctx, 1, argv[0],
        argc >= 2 && JS_ToBool(ctx, argv[1]) == 1, 0,
        JS_UNDEFINED, 0);
}
static JSValue idb_range_upper(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 1 || !idb_key_valid(ctx, argv[0], 0))
        return idb_throw(ctx, "DataError", "invalid key");
    return idb_new_range(
        ctx, 0, JS_UNDEFINED, 0, 1, argv[0],
        argc >= 2 && JS_ToBool(ctx, argv[1]) == 1);
}
static JSValue idb_range_lower_get(JSContext *ctx,
                                   JSValueConst this_val)
{
    struct idb_rangeobj *r = idb_range_of(this_val);
    struct idb_r rd;
    if (!r || !r->has_lo)
        return JS_UNDEFINED;
    rd.buf = r->lo;
    rd.len = r->lolen;
    rd.pos = 0;
    rd.err = 0;
    return idb_key_decode(ctx, &rd);
}
static JSValue idb_range_upper_get(JSContext *ctx,
                                   JSValueConst this_val)
{
    struct idb_rangeobj *r = idb_range_of(this_val);
    struct idb_r rd;
    if (!r || !r->has_hi)
        return JS_UNDEFINED;
    rd.buf = r->hi;
    rd.len = r->hilen;
    rd.pos = 0;
    rd.err = 0;
    return idb_key_decode(ctx, &rd);
}
static JSValue idb_range_lo_open_get(JSContext *ctx,
                                     JSValueConst this_val)
{
    struct idb_rangeobj *r = idb_range_of(this_val);
    return JS_NewBool(ctx, r ? r->lo_open : 0);
}
static JSValue idb_range_hi_open_get(JSContext *ctx,
                                     JSValueConst this_val)
{
    struct idb_rangeobj *r = idb_range_of(this_val);
    return JS_NewBool(ctx, r ? r->hi_open : 0);
}
static JSValue idb_range_includes(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    struct idb_rangeobj *r = idb_range_of(this_val);
    struct idb_reqobj rq;
    if (!r)
        return JS_ThrowTypeError(ctx, "not a key range");
    if (argc < 1 || !idb_key_valid(ctx, argv[0], 0))
        return idb_throw(ctx, "DataError", "invalid key");
    memset(&rq, 0, sizeof rq);
    rq.has_lo = r->has_lo;
    rq.lo_open = r->lo_open;
    rq.lo = r->lo;
    rq.lolen = r->lolen;
    rq.has_hi = r->has_hi;
    rq.hi_open = r->hi_open;
    rq.hi = r->hi;
    rq.hilen = r->hilen;
    return JS_NewBool(ctx,
                      idb_range_match(ctx, &rq, argv[0]));
}
static const JSCFunctionListEntry idb_range_proto_funcs[] = {
    JS_CFUNC_DEF("includes", 1, idb_range_includes),
    JS_CGETSET_DEF("lower", idb_range_lower_get, 0),
    JS_CGETSET_DEF("upper", idb_range_upper_get, 0),
    JS_CGETSET_DEF("lowerOpen", idb_range_lo_open_get, 0),
    JS_CGETSET_DEF("upperOpen", idb_range_hi_open_get, 0),
};
/* ----- factory ----- */
static JSValue idb_factory_open(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    char name[IDB_NAME_MAX + 1];
    uint32_t version = 0;
    JSValue req;
    struct idb_reqobj *rq;
    (void)this_val;
    if (argc < 1 ||
        idb_name_arg(ctx, argv[0], name,
                     (int)sizeof name) < 0)
        return JS_EXCEPTION;
    if (argc >= 2 &&
        JS_VALUE_GET_TAG(argv[1]) != JS_TAG_UNDEFINED) {
        double d;
        if (JS_ToFloat64(ctx, &d, argv[1]) < 0)
            return JS_EXCEPTION;
        d = (double)(int64_t)d;
        if (!(d >= 1) || d > 2147483647.0)
            return JS_ThrowTypeError(ctx,
                                     "invalid version");
        version = (uint32_t)d;
    }
    req = idb_new_request(ctx, JS_UNDEFINED, JS_NULL,
                          IDB_OP_OPEN, name, 0, 0, 1);
    if (JS_IsException(req))
        return req;
    rq = idb_req_of(req);
    rq->open_version = version;
    return req;
}
static JSValue idb_factory_delete(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    char name[IDB_NAME_MAX + 1];
    (void)this_val;
    if (argc < 1 ||
        idb_name_arg(ctx, argv[0], name,
                     (int)sizeof name) < 0)
        return JS_EXCEPTION;
    return idb_new_request(ctx, JS_UNDEFINED, JS_NULL,
                           IDB_OP_DELETE_DB, name, 0, 0, 1);
}
static JSValue idb_factory_cmp(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    (void)this_val;
    if (argc < 2 || !idb_key_valid(ctx, argv[0], 0) ||
        !idb_key_valid(ctx, argv[1], 0))
        return idb_throw(ctx, "DataError", "invalid key");
    return JS_NewInt32(ctx,
                       idb_key_cmp_js(ctx, argv[0], argv[1]));
}
static const JSCFunctionListEntry idb_factory_proto_funcs[] = {
    JS_CFUNC_DEF("open", 1, idb_factory_open),
    JS_CFUNC_DEF("deleteDatabase", 1, idb_factory_delete),
    JS_CFUNC_DEF("cmp", 2, idb_factory_cmp),
    JS_CFUNC_DEF("addEventListener", 2, idb_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 idb_remove_listener),
};
static void idb_install_one_class(
    JSContext *ctx, JSClassID *id, const char *name,
    JSClassFinalizer *fin,
    const JSCFunctionListEntry *funcs, int nfuncs,
    const char *global_name)
{
    JSClassDef def;
    JSValue proto, ctor, glob;
    JS_NewClassID(id);
    memset(&def, 0, sizeof def);
    def.class_name = name;
    def.finalizer = fin;
    JS_NewClass(g_rt, *id, &def);
    proto = JS_NewObject(ctx);
    if (funcs)
        JS_SetPropertyFunctionList(ctx, proto, funcs,
                                   nfuncs);
    JS_SetClassProto(ctx, *id, proto);
    if (global_name) {
        ctor = JS_NewCFunction2(ctx, idb_illegal_ctor, name,
                                0, JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        glob = JS_GetGlobalObject(ctx);
        JS_SetPropertyStr(ctx, glob, global_name, ctor);
        JS_FreeValue(ctx, glob);
    }
}
#define IDB_NFUNCS(a) \
    ((int)(sizeof(a) / sizeof((a)[0])))
static void js_idb_install_class(JSContext *ctx)
{
    JSValue glob, factory;
    struct idb_hdr *fh;
    /* OPFS-S1: fresh page, fresh connection registry
       (old entries belonged to the dead runtime) */
    g_idb_nconns = 0;
    g_idb_nparked = 0;
    idb_install_one_class(ctx, &g_idb_factory_class_id,
                          "IDBFactory",
                          idb_factory_finalizer,
                          idb_factory_proto_funcs,
                          IDB_NFUNCS(
                              idb_factory_proto_funcs),
                          "IDBFactory");
    idb_install_one_class(ctx, &g_idb_db_class_id,
                          "IDBDatabase", idb_db_finalizer,
                          idb_db_proto_funcs,
                          IDB_NFUNCS(idb_db_proto_funcs),
                          "IDBDatabase");
    idb_install_one_class(ctx, &g_idb_tx_class_id,
                          "IDBTransaction",
                          idb_tx_finalizer,
                          idb_tx_proto_funcs,
                          IDB_NFUNCS(idb_tx_proto_funcs),
                          "IDBTransaction");
    idb_install_one_class(ctx, &g_idb_store_class_id,
                          "IDBObjectStore",
                          idb_store_finalizer,
                          idb_store_proto_funcs,
                          IDB_NFUNCS(idb_store_proto_funcs),
                          "IDBObjectStore");
    idb_install_one_class(ctx, &g_idb_index_class_id,
                          "IDBIndex", idb_index_finalizer,
                          idb_index_proto_funcs,
                          IDB_NFUNCS(idb_index_proto_funcs),
                          "IDBIndex");
    idb_install_one_class(ctx, &g_idb_req_class_id,
                          "IDBRequest", idb_req_finalizer,
                          idb_req_proto_funcs,
                          IDB_NFUNCS(idb_req_proto_funcs),
                          "IDBRequest");
    idb_install_one_class(ctx, &g_idb_openreq_class_id,
                          "IDBOpenDBRequest",
                          idb_req_finalizer,
                          idb_req_proto_funcs,
                          IDB_NFUNCS(idb_req_proto_funcs),
                          "IDBOpenDBRequest");
    idb_install_one_class(ctx, &g_idb_range_class_id,
                          "IDBKeyRange",
                          idb_range_finalizer,
                          idb_range_proto_funcs,
                          IDB_NFUNCS(idb_range_proto_funcs),
                          "IDBKeyRange");
    idb_install_one_class(ctx, &g_idb_cursor_class_id,
                          "IDBCursor",
                          idb_cursor_finalizer,
                          idb_cursor_proto_funcs,
                          IDB_NFUNCS(
                              idb_cursor_proto_funcs),
                          "IDBCursor");
    idb_install_one_class(ctx, &g_idb_cursorval_class_id,
                          "IDBCursorWithValue",
                          idb_cursor_finalizer,
                          idb_cursorval_proto_funcs,
                          IDB_NFUNCS(
                              idb_cursorval_proto_funcs),
                          "IDBCursorWithValue");
    /* IDBCursorWithValue inherits IDBCursor (stated:
       prototype chain only, methods duplicated) */
    {
        JSValue vp = JS_GetClassProto(
            ctx, g_idb_cursorval_class_id);
        JSValue bp =
            JS_GetClassProto(ctx, g_idb_cursor_class_id);
        JS_SetPrototype(ctx, vp, bp);
        JS_FreeValue(ctx, vp);
        JS_FreeValue(ctx, bp);
    }
    /* IDBKeyRange statics live on the constructor */
    glob = JS_GetGlobalObject(ctx);
    {
        JSValue ctor = JS_GetPropertyStr(ctx, glob,
                                         "IDBKeyRange");
        JS_SetPropertyStr(
            ctx, ctor, "only",
            JS_NewCFunction(ctx, idb_range_only, "only", 1));
        JS_SetPropertyStr(
            ctx, ctor, "bound",
            JS_NewCFunction(ctx, idb_range_bound, "bound",
                            2));
        JS_SetPropertyStr(
            ctx, ctor, "lowerBound",
            JS_NewCFunction(ctx, idb_range_lower,
                            "lowerBound", 1));
        JS_SetPropertyStr(
            ctx, ctor, "upperBound",
            JS_NewCFunction(ctx, idb_range_upper,
                            "upperBound", 1));
        JS_FreeValue(ctx, ctor);
    }
    fh = (struct idb_hdr *)calloc(1, sizeof *fh);
    fh->kind = IDB_K_FACTORY;
    factory = idb_wrap(ctx, g_idb_factory_class_id, fh);
    JS_SetPropertyStr(ctx, glob, "indexedDB", factory);
    JS_FreeValue(ctx, glob);
}


/* FILEAPI-S1 state (declared before OPFS-S1: the
   handle family enforces shared-area permissions).
   The full surface is further down, after OPFS. */
int fa_host_picker(int mode, const char *origin,
                   const char *start_dir,
                   const char *suggested,
                   const char *exts, int multiple,
                   int rw);
int fa_host_picker_event(char *paths, int cap);
int fa_host_perm(const char *origin, const char *path,
                 int write);
int fa_host_perm_request(const char *origin,
                         const char *path, int write);
int fa_host_perm_event(void);
void fa_host_close_all(void);
int dom_field_files(int fi, int idx, char *out, int cap);
int dom_field_type(int fi);
static struct fa_state {
    JSContext *ctx;
    int pending; /* 1 picker, 2 permission */
    int mode;    /* picker mode 1/2/3 */
    JSValue resolve, reject;
    char origin[128];
    int secure;
    JSValue dt;
    int drag_node, drag_target, drop_ok, dragging;
    char perm_path[256];
} g_fa_js;
static int fa_check(const char *path, int write)
{
    if (path[0] != '/')
        return 1; /* OPFS: origin-private, always */
    return fa_host_perm(g_fa_js.origin, path, write) == 1;
}

/* ---------- OPFS-S1: Origin Private File System ----
   navigator.storage.getDirectory() + FileSystemHandle/
   FileSystemDirectoryHandle/FileSystemFileHandle over
   the ui.c host engine (origin computed host-side from
   the page URL, never passed in; state written through
   to the KV "opfs" key on every mutation, so files
   survive reboot). Subset, stated:
   - quota is kv-bound like IDB-S1: serialized
     all-origins state <= 8176 bytes, <= 96 entries,
     path <= 255 bytes, single file <= 4096 bytes.
     estimate() reports that real cap; persist() /
     persisted() resolve true because every mutation
     is already written through to disk (no separate
     persistence grant exists in this subset).
   - getFile() returns a File (Blob subclass surface:
     size/type/arrayBuffer/text/slice + name;
     lastModified is 0 - no mtime is stored, stated).
   - createWritable({keepExistingData}): write(string|
     Blob|ArrayBuffer|TypedArray|DataView|{type:"write",
     position,data}|{type:"seek",position}|{type:
     "truncate",size}), seek, truncate, close (flushes
     whole buffer; quota failure rejects and the stream
     stays open), abort. Buffer cap 4096 bytes; a write
     past it rejects QuotaExceededError, buffer intact.
   - createSyncAccessHandle() is available on the main
     thread here (browsers restrict it to workers;
     this guest has no worker model, stated):
     read/write/getSize/truncate/flush/close, buffered
     until flush/close (other handles see the data
     after flush, stated).
   - directory iteration keys()/values()/entries()
     (async iterators over a snapshot taken at iterator
     creation), resolve(), isSameEntry(),
     queryPermission()/requestPermission() resolve
     "granted" (OPFS needs no permission prompt).
   - errors are plain Error objects with the DOM name
     (NotFoundError/TypeMismatchError/
     InvalidModificationError/QuotaExceededError/
     InvalidStateError), the STORAGE-S1 rule.
   - move()/rename are not implemented (stated). */
extern int js_host_opfs_stat(const char *path, int *isdir,
                             int *size);
extern int js_host_opfs_create(const char *path, int isdir);
extern int js_host_opfs_write(const char *path,
                              const unsigned char *data,
                              int len);
extern int js_host_opfs_read(const char *path,
                             unsigned char *out, int cap);
extern int js_host_opfs_remove(const char *path);
extern int js_host_opfs_child(const char *dir, int idx,
                              char *out, int cap,
                              int *isdir);
extern int js_host_opfs_usage(int *quota);
#define OPFS_PATH_MAX 255
#define OPFS_BUF_MAX 4096
static JSClassID g_opfs_handle_class_id,
    g_opfs_dir_class_id, g_opfs_file_class_id,
    g_opfs_writable_class_id, g_opfs_sync_class_id,
    g_opfs_iter_class_id;
struct opfs_handle {
    char path[OPFS_PATH_MAX + 1];
    int isdir;
};
struct opfs_stream {
    char path[OPFS_PATH_MAX + 1];
    unsigned char *buf;
    int len, cap, pos, closed;
};
struct opfs_iter {
    int mode; /* 0 keys, 1 values, 2 entries */
    int n, idx;
    char (*names)[64];
    int *isdirs;
    char dir[OPFS_PATH_MAX + 1];
};
static JSValue opfs_err(JSContext *ctx, const char *name,
                        const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return e;
}
static JSValue opfs_throw(JSContext *ctx, const char *name,
                          const char *msg)
{
    return JS_Throw(ctx, opfs_err(ctx, name, msg));
}
static JSValue opfs_rejected(JSContext *ctx,
                             const char *name,
                             const char *msg)
{
    JSValue fns[2], prom;
    prom = JS_NewPromiseCapability(ctx, fns);
    if (JS_IsException(prom))
        return prom;
    {
        JSValue e = opfs_err(ctx, name, msg);
        JSValue r = JS_Call(ctx, fns[1], JS_UNDEFINED, 1,
                            &e);
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, e);
    }
    JS_FreeValue(ctx, fns[0]);
    JS_FreeValue(ctx, fns[1]);
    return prom;
}
static JSValue opfs_resolved(JSContext *ctx, JSValue v)
{
    return js_blob_resolved(ctx, v);
}
static void opfs_handle_finalizer(JSRuntime *rt,
                                  JSValue val)
{
    struct opfs_handle *h =
        (struct opfs_handle *)JS_GetOpaque(
            val, g_opfs_dir_class_id);
    (void)rt;
    if (!h)
        h = (struct opfs_handle *)JS_GetOpaque(
            val, g_opfs_file_class_id);
    if (!h)
        h = (struct opfs_handle *)JS_GetOpaque(
            val, g_opfs_handle_class_id);
    free(h);
}
static void opfs_stream_finalizer(JSRuntime *rt,
                                  JSValue val)
{
    struct opfs_stream *st =
        (struct opfs_stream *)JS_GetOpaque(
            val, g_opfs_writable_class_id);
    (void)rt;
    if (!st)
        st = (struct opfs_stream *)JS_GetOpaque(
            val, g_opfs_sync_class_id);
    if (!st)
        return;
    free(st->buf);
    free(st);
}
static void opfs_iter_finalizer(JSRuntime *rt, JSValue val)
{
    struct opfs_iter *it =
        (struct opfs_iter *)JS_GetOpaque(
            val, g_opfs_iter_class_id);
    (void)rt;
    if (!it)
        return;
    free(it->names);
    free(it->isdirs);
    free(it);
}
static struct opfs_handle *opfs_handle_of(JSValueConst v)
{
    struct opfs_handle *h =
        (struct opfs_handle *)JS_GetOpaque(
            v, g_opfs_dir_class_id);
    if (!h)
        h = (struct opfs_handle *)JS_GetOpaque(
            v, g_opfs_file_class_id);
    if (!h)
        h = (struct opfs_handle *)JS_GetOpaque(
            v, g_opfs_handle_class_id);
    return h;
}
static JSValue opfs_new_handle(JSContext *ctx,
                               const char *path, int isdir)
{
    struct opfs_handle *h =
        (struct opfs_handle *)calloc(1, sizeof *h);
    JSValue o;
    if (!h)
        return JS_ThrowOutOfMemory(ctx);
    js_scopy(h->path, path, (int)sizeof h->path);
    h->isdir = isdir;
    o = JS_NewObjectClass(
        ctx, isdir ? g_opfs_dir_class_id
                   : g_opfs_file_class_id);
    if (JS_IsException(o)) {
        free(h);
        return o;
    }
    JS_SetOpaque(o, h);
    return o;
}
static const char *opfs_basename(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}
static int opfs_name_valid(const char *name)
{
    int n = (int)strlen(name);
    if (n == 0 || n > 63)
        return 0;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return 0;
    return strchr(name, '/') == 0;
}
static int opfs_join(char *out, int cap, const char *dir,
                     const char *name)
{
    int dl = (int)strlen(dir), nl = (int)strlen(name);
    /* FILEAPI-S1: dir "/" joins without a second slash */
    if (dl + ((dl && dir[dl - 1] != '/') ? 1 : 0) + nl >=
        cap)
        return -1;
    memcpy(out, dir, (size_t)dl);
    if (dl && dir[dl - 1] != '/')
        out[dl++] = '/';
    memcpy(out + dl, name, (size_t)nl + 1);
    return 0;
}
/* ----- handle common ----- */
static JSValue opfs_kind_get(JSContext *ctx,
                             JSValueConst this_val)
{
    struct opfs_handle *h = opfs_handle_of(this_val);
    return JS_NewString(
        ctx, h && h->isdir ? "directory" : "file");
}
static JSValue opfs_name_get(JSContext *ctx,
                             JSValueConst this_val)
{
    struct opfs_handle *h = opfs_handle_of(this_val);
    if (h && strcmp(h->path, "/") == 0)
        return JS_NewString(ctx, "Files"); /* FILEAPI-S1
            shared root display name, stated */
    return JS_NewString(
        ctx, h ? opfs_basename(h->path) : "");
}
static JSValue opfs_is_same(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    struct opfs_handle *h = opfs_handle_of(this_val);
    struct opfs_handle *o =
        argc >= 1 ? opfs_handle_of(argv[0]) : 0;
    int same = h && o && h->isdir == o->isdir &&
               strcmp(h->path, o->path) == 0;
    return opfs_resolved(ctx, JS_NewBool(ctx, same));
}
/* FILEAPI-S1: real permissions for shared-area
   handles (magic 0 = query, 1 = request); OPFS handles
   always resolve "granted" (origin-private) */
static JSValue opfs_perm(JSContext *ctx,
                         JSValueConst this_val, int argc,
                         JSValueConst *argv, int magic)
{
    struct opfs_handle *h = opfs_handle_of(this_val);
    int write = 0, st;
    if (!h || h->path[0] != '/')
        return opfs_resolved(
            ctx, JS_NewString(ctx, "granted"));
    if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue mv = JS_GetPropertyStr(ctx, argv[0],
                                       "mode");
        if (JS_IsString(mv)) {
            const char *m = JS_ToCString(ctx, mv);
            if (m && !strcmp(m, "readwrite"))
                write = 1;
            if (m)
                JS_FreeCString(ctx, m);
        }
        JS_FreeValue(ctx, mv);
    }
    st = fa_host_perm(g_fa_js.origin, h->path, write);
    if (magic == 0 || st == 1)
        return opfs_resolved(
            ctx, JS_NewString(ctx, st == 1 ? "granted"
                                  : st == -1 ? "denied"
                                             : "prompt"));
    if (g_fa_js.pending)
        return opfs_resolved(
            ctx, JS_NewString(ctx, "prompt"));
    if (fa_host_perm_request(g_fa_js.origin, h->path,
                             write) != 0)
        return opfs_resolved(
            ctx, JS_NewString(ctx, "prompt"));
    {
        JSValue fns[2], prom;
        prom = JS_NewPromiseCapability(ctx, fns);
        if (JS_IsException(prom))
            return prom;
        g_fa_js.pending = 2;
        g_fa_js.resolve = fns[0];
        g_fa_js.reject = fns[1];
        js_scopy(g_fa_js.perm_path, h->path,
                 (int)sizeof g_fa_js.perm_path);
        return prom;
    }
}
static JSValue fa_not_allowed(JSContext *ctx)
{
    return opfs_rejected(
        ctx, "NotAllowedError",
        "permission not granted for this file "
        "(requestPermission first)");
}
/* ----- directory ----- */
static JSValue opfs_get_child(JSContext *ctx,
                              JSValueConst this_val,
                              int argc,
                              JSValueConst *argv, int magic)
{
    struct opfs_handle *h = opfs_handle_of(this_val);
    char name[128], path[OPFS_PATH_MAX + 1];
    const char *s;
    int create = 0, isdir, size, rc;
    if (!h || !h->isdir)
        return JS_ThrowTypeError(ctx,
                                 "not a directory handle");
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "name required");
    s = JS_ToCString(ctx, argv[0]);
    if (!s)
        return JS_EXCEPTION;
    js_scopy(name, s, (int)sizeof name);
    JS_FreeCString(ctx, s);
    if (!opfs_name_valid(name))
        return opfs_rejected(ctx, "TypeError",
                             "invalid entry name");
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue cv = JS_GetPropertyStr(ctx, argv[1],
                                       "create");
        create = JS_ToBool(ctx, cv) == 1;
        JS_FreeValue(ctx, cv);
    }
    if (!fa_check(h->path, create))
        return fa_not_allowed(ctx); /* FILEAPI-S1 */
    if (js_host_opfs_stat(h->path, &isdir, &size) != 0 ||
        !isdir)
        return opfs_rejected(ctx, "NotFoundError",
                             "directory no longer exists");
    if (opfs_join(path, (int)sizeof path, h->path, name) < 0)
        return opfs_rejected(ctx, "QuotaExceededError",
                             "path too long");
    rc = js_host_opfs_stat(path, &isdir, &size);
    if (rc == 0) {
        if (isdir != magic)
            return opfs_rejected(
                ctx, "TypeMismatchError",
                magic ? "entry is a file"
                      : "entry is a directory");
        return opfs_resolved(
            ctx, opfs_new_handle(ctx, path, magic));
    }
    if (!create)
        return opfs_rejected(ctx, "NotFoundError",
                             "entry not found");
    rc = js_host_opfs_create(path, magic);
    if (rc == 2)
        return opfs_rejected(ctx, "QuotaExceededError",
                             "storage quota exceeded");
    if (rc != 0)
        return opfs_rejected(ctx, "InvalidStateError",
                             "create failed");
    return opfs_resolved(ctx,
                         opfs_new_handle(ctx, path, magic));
}
static int opfs_remove_tree(const char *path, int isdir)
{
    if (isdir) {
        char name[64];
        int cisdir;
        while (js_host_opfs_child(path, 0, name,
                                  (int)sizeof name,
                                  &cisdir) >= 0) {
            char child[OPFS_PATH_MAX + 1];
            if (opfs_join(child, (int)sizeof child, path,
                          name) < 0)
                return -1;
            if (opfs_remove_tree(child, cisdir) < 0)
                return -1;
        }
    }
    return js_host_opfs_remove(path) == 0 ? 0 : -1;
}
static JSValue opfs_remove_entry(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    struct opfs_handle *h = opfs_handle_of(this_val);
    char name[128], path[OPFS_PATH_MAX + 1];
    const char *s;
    int recursive = 0, isdir, size;
    if (!h || !h->isdir)
        return JS_ThrowTypeError(ctx,
                                 "not a directory handle");
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "name required");
    s = JS_ToCString(ctx, argv[0]);
    if (!s)
        return JS_EXCEPTION;
    js_scopy(name, s, (int)sizeof name);
    JS_FreeCString(ctx, s);
    if (!opfs_name_valid(name))
        return opfs_rejected(ctx, "TypeError",
                             "invalid entry name");
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue rv = JS_GetPropertyStr(ctx, argv[1],
                                       "recursive");
        recursive = JS_ToBool(ctx, rv) == 1;
        JS_FreeValue(ctx, rv);
    }
    if (!fa_check(h->path, 1))
        return fa_not_allowed(ctx); /* FILEAPI-S1 */
    if (opfs_join(path, (int)sizeof path, h->path, name) < 0)
        return opfs_rejected(ctx, "NotFoundError",
                             "entry not found");
    if (js_host_opfs_stat(path, &isdir, &size) != 0)
        return opfs_rejected(ctx, "NotFoundError",
                             "entry not found");
    if (isdir && !recursive) {
        char cn[64];
        int ci;
        if (js_host_opfs_child(path, 0, cn, (int)sizeof cn,
                               &ci) >= 0)
            return opfs_rejected(
                ctx, "InvalidModificationError",
                "directory not empty");
    }
    if (opfs_remove_tree(path, isdir) < 0)
        return opfs_rejected(ctx, "InvalidStateError",
                             "remove failed");
    return opfs_resolved(ctx, JS_UNDEFINED);
}
static JSValue opfs_resolve(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    struct opfs_handle *h = opfs_handle_of(this_val);
    struct opfs_handle *o =
        argc >= 1 ? opfs_handle_of(argv[0]) : 0;
    JSValue arr;
    const char *rest;
    int idx = 0;
    if (!h || !h->isdir || !o)
        return opfs_resolved(ctx, JS_NULL);
    if ((h->path[0] == '/') != (o->path[0] == '/'))
        return opfs_resolved(ctx, JS_NULL); /* FILEAPI-S1:
            shared and OPFS trees never resolve */
    if (strcmp(h->path, o->path) == 0)
        return opfs_resolved(ctx, JS_NewArray(ctx));
    if (h->path[0] == 0) {
        rest = o->path;
    } else if (strcmp(h->path, "/") == 0) {
        rest = o->path + 1; /* FILEAPI-S1 shared root */
    } else {
        int dl = (int)strlen(h->path);
        if (strncmp(o->path, h->path, (size_t)dl) != 0 ||
            o->path[dl] != '/')
            return opfs_resolved(ctx, JS_NULL);
        rest = o->path + dl + 1;
    }
    arr = JS_NewArray(ctx);
    while (*rest) {
        const char *slash = strchr(rest, '/');
        int n = slash ? (int)(slash - rest)
                      : (int)strlen(rest);
        JS_SetPropertyUint32(
            ctx, arr, (uint32_t)idx++,
            JS_NewStringLen(ctx, rest, (size_t)n));
        rest += n + (slash ? 1 : 0);
    }
    return opfs_resolved(ctx, arr);
}
static JSValue opfs_iter_next(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    struct opfs_iter *it =
        (struct opfs_iter *)JS_GetOpaque(
            this_val, g_opfs_iter_class_id);
    JSValue res = JS_NewObject(ctx);
    (void)argc;
    (void)argv;
    if (!it || it->idx >= it->n) {
        JS_SetPropertyStr(ctx, res, "value",
                          JS_UNDEFINED);
        JS_SetPropertyStr(ctx, res, "done",
                          JS_NewBool(ctx, 1));
        return opfs_resolved(ctx, res);
    }
    {
        char path[OPFS_PATH_MAX + 1];
        JSValue val;
        opfs_join(path, (int)sizeof path, it->dir,
                  it->names[it->idx]);
        if (it->mode == 0) {
            val = JS_NewString(ctx, it->names[it->idx]);
        } else if (it->mode == 1) {
            val = opfs_new_handle(ctx, path,
                                  it->isdirs[it->idx]);
        } else {
            val = JS_NewArray(ctx);
            JS_SetPropertyUint32(
                ctx, val, 0,
                JS_NewString(ctx, it->names[it->idx]));
            JS_SetPropertyUint32(
                ctx, val, 1,
                opfs_new_handle(ctx, path,
                                it->isdirs[it->idx]));
        }
        it->idx++;
        JS_SetPropertyStr(ctx, res, "value", val);
        JS_SetPropertyStr(ctx, res, "done",
                          JS_NewBool(ctx, 0));
    }
    return opfs_resolved(ctx, res);
}
static JSValue opfs_iter_self(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    (void)argc;
    (void)argv;
    return JS_DupValue(ctx, this_val);
}
static JSValue opfs_iterate(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv,
                            int magic)
{
    struct opfs_handle *h = opfs_handle_of(this_val);
    struct opfs_iter *it;
    JSValue o;
    int i;
    (void)argc;
    (void)argv;
    if (!h || !h->isdir)
        return JS_ThrowTypeError(ctx,
                                 "not a directory handle");
    if (!fa_check(h->path, 0)) {
        /* FILEAPI-S1: iteration without a read grant
           yields an empty iterator (stated; the async
           iterator surface has no rejection channel
           at creation) */
        it = (struct opfs_iter *)calloc(1, sizeof *it);
        if (!it)
            return JS_ThrowOutOfMemory(ctx);
        it->mode = magic;
        js_scopy(it->dir, h->path, (int)sizeof it->dir);
        it->names = (char (*)[64])calloc(1, 64);
        it->isdirs = (int *)calloc(1, sizeof(int));
        o = JS_NewObjectClass(ctx, g_opfs_iter_class_id);
        if (JS_IsException(o)) {
            free(it->names);
            free(it->isdirs);
            free(it);
            return o;
        }
        JS_SetOpaque(o, it);
        return o;
    }
    it = (struct opfs_iter *)calloc(1, sizeof *it);
    if (!it)
        return JS_ThrowOutOfMemory(ctx);
    it->mode = magic;
    js_scopy(it->dir, h->path, (int)sizeof it->dir);
    it->names = (char (*)[64])calloc(96, 64);
    it->isdirs = (int *)calloc(96, sizeof(int));
    if (!it->names || !it->isdirs) {
        free(it->names);
        free(it->isdirs);
        free(it);
        return JS_ThrowOutOfMemory(ctx);
    }
    for (i = 0; i < 96; i++) {
        if (js_host_opfs_child(h->path, i, it->names[i],
                               64, &it->isdirs[i]) < 0)
            break;
        it->n++;
    }
    o = JS_NewObjectClass(ctx, g_opfs_iter_class_id);
    if (JS_IsException(o)) {
        free(it->names);
        free(it->isdirs);
        free(it);
        return o;
    }
    JS_SetOpaque(o, it);
    return o;
}
/* ----- file ----- */
static JSValue opfs_get_file(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    struct opfs_handle *h = opfs_handle_of(this_val);
    unsigned char *buf;
    int n;
    (void)argc;
    (void)argv;
    if (!h || h->isdir)
        return JS_ThrowTypeError(ctx, "not a file handle");
    if (!fa_check(h->path, 0))
        return fa_not_allowed(ctx); /* FILEAPI-S1 */
    buf = (unsigned char *)malloc(OPFS_BUF_MAX);
    if (!buf)
        return JS_ThrowOutOfMemory(ctx);
    n = js_host_opfs_read(h->path, buf, OPFS_BUF_MAX);
    if (n < 0) {
        free(buf);
        return opfs_rejected(ctx, "NotFoundError",
                             "file no longer exists");
    }
    return opfs_resolved(
        ctx, js_file_wrap(ctx, buf, (size_t)n, "",
                          opfs_basename(h->path)));
}
static int opfs_stream_reserve(struct opfs_stream *st,
                               int need)
{
    unsigned char *nb;
    int ncap;
    if (need <= st->cap)
        return 0;
    if (need > OPFS_BUF_MAX)
        return -1;
    ncap = st->cap ? st->cap : 256;
    while (ncap < need)
        ncap *= 2;
    if (ncap > OPFS_BUF_MAX)
        ncap = OPFS_BUF_MAX;
    nb = (unsigned char *)realloc(st->buf, (size_t)ncap);
    if (!nb)
        return -1;
    st->buf = nb;
    st->cap = ncap;
    return 0;
}
static int opfs_stream_write_at(struct opfs_stream *st,
                                int pos,
                                const unsigned char *data,
                                int len)
{
    int end = pos + len, i;
    if (pos < 0 || end > OPFS_BUF_MAX)
        return -1;
    if (opfs_stream_reserve(st, end) < 0)
        return -1;
    for (i = st->len; i < pos; i++)
        st->buf[i] = 0;
    memcpy(st->buf + pos, data, (size_t)len);
    if (end > st->len)
        st->len = end;
    return 0;
}
static int opfs_stream_truncate(struct opfs_stream *st,
                                int size)
{
    int i;
    if (size < 0 || size > OPFS_BUF_MAX)
        return -1;
    if (opfs_stream_reserve(st, size) < 0)
        return -1;
    for (i = st->len; i < size; i++)
        st->buf[i] = 0;
    st->len = size;
    if (st->pos > size)
        st->pos = size;
    return 0;
}
static struct opfs_stream *opfs_new_stream(JSContext *ctx,
                                           const char *path,
                                           int keep)
{
    struct opfs_stream *st =
        (struct opfs_stream *)calloc(1, sizeof *st);
    (void)ctx;
    if (!st)
        return 0;
    js_scopy(st->path, path, (int)sizeof st->path);
    if (keep) {
        unsigned char tmp[OPFS_BUF_MAX];
        int n = js_host_opfs_read(path, tmp,
                                  (int)sizeof tmp);
        if (n > 0)
            opfs_stream_write_at(st, 0, tmp, n);
    }
    st->pos = 0;
    return st;
}
static JSValue opfs_create_writable(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    struct opfs_handle *h = opfs_handle_of(this_val);
    struct opfs_stream *st;
    JSValue o;
    int keep = 0, isdir, size;
    if (!h || h->isdir)
        return JS_ThrowTypeError(ctx, "not a file handle");
    if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue kv = JS_GetPropertyStr(
            ctx, argv[0], "keepExistingData");
        keep = JS_ToBool(ctx, kv) == 1;
        JS_FreeValue(ctx, kv);
    }
    if (!fa_check(h->path, 1))
        return fa_not_allowed(ctx); /* FILEAPI-S1 */
    if (js_host_opfs_stat(h->path, &isdir, &size) != 0 ||
        isdir)
        return opfs_rejected(ctx, "NotFoundError",
                             "file no longer exists");
    st = opfs_new_stream(ctx, h->path, keep);
    if (!st)
        return JS_ThrowOutOfMemory(ctx);
    o = JS_NewObjectClass(ctx, g_opfs_writable_class_id);
    if (JS_IsException(o)) {
        free(st->buf);
        free(st);
        return o;
    }
    JS_SetOpaque(o, st);
    return opfs_resolved(ctx, o);
}
static JSValue opfs_create_sync(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    struct opfs_handle *h = opfs_handle_of(this_val);
    struct opfs_stream *st;
    JSValue o;
    int isdir, size;
    (void)argc;
    (void)argv;
    if (!h || h->isdir)
        return JS_ThrowTypeError(ctx, "not a file handle");
    if (!fa_check(h->path, 1))
        return fa_not_allowed(ctx); /* FILEAPI-S1 */
    if (js_host_opfs_stat(h->path, &isdir, &size) != 0 ||
        isdir)
        return opfs_rejected(ctx, "NotFoundError",
                             "file no longer exists");
    st = opfs_new_stream(ctx, h->path, 1);
    if (!st)
        return JS_ThrowOutOfMemory(ctx);
    o = JS_NewObjectClass(ctx, g_opfs_sync_class_id);
    if (JS_IsException(o)) {
        free(st->buf);
        free(st);
        return o;
    }
    JS_SetOpaque(o, st);
    return opfs_resolved(ctx, o);
}
/* extract bytes from string/Blob/ArrayBuffer/view;
   returns malloc'd copy or NULL with *err set */
static unsigned char *opfs_data_bytes(JSContext *ctx,
                                      JSValueConst v,
                                      int *len, int *err)
{
    struct js_blob *b = js_blob_of(v);
    unsigned char *out;
    *err = 0;
    if (b) {
        out = (unsigned char *)malloc(b->len ? b->len : 1);
        if (out) {
            memcpy(out, b->data, b->len);
            *len = (int)b->len;
        }
        return out;
    }
    if (JS_IsObject(v)) {
        size_t off = 0, tl = 0, bpe = 1, blen = 0;
        JSValue buf = JS_GetTypedArrayBuffer(ctx, v, &off,
                                             &tl, &bpe);
        if (!JS_IsException(buf)) {
            unsigned char *bp =
                JS_GetArrayBuffer(ctx, &blen, buf);
            out = 0;
            if (bp) {
                out = (unsigned char *)malloc(tl ? tl : 1);
                if (out) {
                    memcpy(out, bp + off, tl);
                    *len = (int)tl;
                }
            }
            JS_FreeValue(ctx, buf);
            return out;
        }
        JS_FreeValue(ctx, JS_GetException(ctx));
        {
            size_t bl = 0;
            unsigned char *bp =
                JS_GetArrayBuffer(ctx, &bl, v);
            if (bp) {
                out = (unsigned char *)malloc(bl ? bl : 1);
                if (out) {
                    memcpy(out, bp, bl);
                    *len = (int)bl;
                }
                return out;
            }
        }
    }
    {
        size_t sl = 0;
        const char *cs = JS_ToCStringLen(ctx, &sl, v);
        if (!cs) {
            *err = 1;
            return 0;
        }
        out = (unsigned char *)malloc(sl ? sl : 1);
        if (out) {
            memcpy(out, cs, sl);
            *len = (int)sl;
        }
        JS_FreeCString(ctx, cs);
        return out;
    }
}
static struct opfs_stream *opfs_writable_of(
    JSValueConst v)
{
    return (struct opfs_stream *)JS_GetOpaque(
        v, g_opfs_writable_class_id);
}
static JSValue opfs_w_write(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    struct opfs_stream *st = opfs_writable_of(this_val);
    JSValue data;
    int pos, err = 0, len = 0;
    unsigned char *bytes;
    if (!st)
        return JS_ThrowTypeError(ctx, "not a writable");
    if (st->closed)
        return opfs_rejected(ctx, "InvalidStateError",
                             "stream is closed");
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "data required");
    data = argv[0];
    pos = st->pos;
    if (JS_IsObject(argv[0]) && !js_blob_of(argv[0])) {
        JSValue tv = JS_GetPropertyStr(ctx, argv[0],
                                       "type");
        const char *ts = JS_ToCString(ctx, tv);
        int is_cmd = ts && (strcmp(ts, "write") == 0 ||
                            strcmp(ts, "seek") == 0 ||
                            strcmp(ts, "truncate") == 0);
        if (is_cmd) {
            JSValue pv = JS_GetPropertyStr(
                ctx, argv[0],
                strcmp(ts, "truncate") == 0 ? "size"
                                            : "position");
            double d = 0;
            JS_ToFloat64(ctx, &d, pv);
            JS_FreeValue(ctx, pv);
            if (strcmp(ts, "seek") == 0) {
                JS_FreeCString(ctx, ts);
                JS_FreeValue(ctx, tv);
                if (d < 0 || d > OPFS_BUF_MAX)
                    return opfs_rejected(
                        ctx, "TypeError",
                        "seek position out of range");
                st->pos = (int)d;
                return opfs_resolved(ctx, JS_UNDEFINED);
            }
            if (strcmp(ts, "truncate") == 0) {
                JS_FreeCString(ctx, ts);
                JS_FreeValue(ctx, tv);
                if (opfs_stream_truncate(st, (int)d) < 0)
                    return opfs_rejected(
                        ctx, "QuotaExceededError",
                        "truncate past quota");
                return opfs_resolved(ctx, JS_UNDEFINED);
            }
            /* type:"write" */
            pos = (int)d;
            data = JS_GetPropertyStr(ctx, argv[0], "data");
            JS_FreeCString(ctx, ts);
            JS_FreeValue(ctx, tv);
            bytes = opfs_data_bytes(ctx, data, &len, &err);
            JS_FreeValue(ctx, data);
            if (!bytes)
                return err ? JS_EXCEPTION
                           : JS_ThrowOutOfMemory(ctx);
            if (opfs_stream_write_at(st, pos, bytes,
                                     len) < 0) {
                free(bytes);
                return opfs_rejected(
                    ctx, "QuotaExceededError",
                    "write past quota");
            }
            st->pos = pos + len;
            free(bytes);
            return opfs_resolved(ctx, JS_UNDEFINED);
        }
        if (ts)
            JS_FreeCString(ctx, ts);
        JS_FreeValue(ctx, tv);
    }
    bytes = opfs_data_bytes(ctx, data, &len, &err);
    if (!bytes)
        return err ? JS_EXCEPTION
                   : JS_ThrowOutOfMemory(ctx);
    if (opfs_stream_write_at(st, pos, bytes, len) < 0) {
        free(bytes);
        return opfs_rejected(ctx, "QuotaExceededError",
                             "write past quota");
    }
    st->pos = pos + len;
    free(bytes);
    return opfs_resolved(ctx, JS_UNDEFINED);
}
static JSValue opfs_w_seek(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    struct opfs_stream *st = opfs_writable_of(this_val);
    double d = 0;
    if (!st)
        return JS_ThrowTypeError(ctx, "not a writable");
    if (st->closed)
        return opfs_rejected(ctx, "InvalidStateError",
                             "stream is closed");
    if (argc < 1 || JS_ToFloat64(ctx, &d, argv[0]) < 0)
        return JS_EXCEPTION;
    if (d < 0 || d > OPFS_BUF_MAX)
        return opfs_rejected(ctx, "TypeError",
                             "seek position out of range");
    st->pos = (int)d;
    return opfs_resolved(ctx, JS_UNDEFINED);
}
static JSValue opfs_w_truncate(JSContext *ctx,
                               JSValueConst this_val,
                               int argc,
                               JSValueConst *argv)
{
    struct opfs_stream *st = opfs_writable_of(this_val);
    double d = 0;
    if (!st)
        return JS_ThrowTypeError(ctx, "not a writable");
    if (st->closed)
        return opfs_rejected(ctx, "InvalidStateError",
                             "stream is closed");
    if (argc < 1 || JS_ToFloat64(ctx, &d, argv[0]) < 0)
        return JS_EXCEPTION;
    if (opfs_stream_truncate(st, (int)d) < 0)
        return opfs_rejected(ctx, "QuotaExceededError",
                             "truncate past quota");
    return opfs_resolved(ctx, JS_UNDEFINED);
}
static JSValue opfs_w_close(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv, int magic)
{
    struct opfs_stream *st = opfs_writable_of(this_val);
    int rc;
    (void)argc;
    (void)argv;
    if (!st)
        return JS_ThrowTypeError(ctx, "not a writable");
    if (st->closed)
        return opfs_resolved(ctx, JS_UNDEFINED);
    if (magic) { /* abort: discard */
        st->closed = 1;
        return opfs_resolved(ctx, JS_UNDEFINED);
    }
    rc = js_host_opfs_write(st->path, st->buf, st->len);
    if (rc == 2)
        return opfs_rejected(ctx, "QuotaExceededError",
                             "storage quota exceeded");
    if (rc != 0)
        return opfs_rejected(ctx, "NotFoundError",
                             "file no longer exists");
    st->closed = 1;
    return opfs_resolved(ctx, JS_UNDEFINED);
}
/* ----- sync access handle ----- */
static struct opfs_stream *opfs_sync_of(JSValueConst v)
{
    return (struct opfs_stream *)JS_GetOpaque(
        v, g_opfs_sync_class_id);
}
static int opfs_sync_at(JSContext *ctx, int argc,
                        JSValueConst *argv, int idx)
{
    int at = 0;
    if (argc > idx && JS_IsObject(argv[idx])) {
        JSValue av = JS_GetPropertyStr(ctx, argv[idx],
                                       "at");
        double d = 0;
        if (JS_VALUE_GET_TAG(av) != JS_TAG_UNDEFINED) {
            JS_ToFloat64(ctx, &d, av);
            at = (int)d;
        }
        JS_FreeValue(ctx, av);
    }
    return at;
}
static JSValue opfs_sync_read(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    struct opfs_stream *st = opfs_sync_of(this_val);
    size_t off = 0, tl = 0, bpe = 1, blen = 0;
    JSValue buf;
    unsigned char *bp;
    int at, n;
    if (!st)
        return JS_ThrowTypeError(ctx,
                                 "not a sync access handle");
    if (st->closed)
        return opfs_throw(ctx, "InvalidStateError",
                          "handle is closed");
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "buffer required");
    buf = JS_GetTypedArrayBuffer(ctx, argv[0], &off, &tl,
                                 &bpe);
    if (JS_IsException(buf)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        bp = JS_GetArrayBuffer(ctx, &blen, argv[0]);
        if (!bp)
            return JS_ThrowTypeError(
                ctx, "buffer must be a view or ArrayBuffer");
        off = 0;
        tl = blen;
    } else {
        bp = JS_GetArrayBuffer(ctx, &blen, buf);
        JS_FreeValue(ctx, buf);
        if (!bp)
            return JS_ThrowTypeError(ctx, "bad buffer");
    }
    at = opfs_sync_at(ctx, argc, argv, 1);
    if (at < 0)
        return JS_ThrowTypeError(ctx, "at < 0");
    n = 0;
    if (at < st->len) {
        n = st->len - at;
        if (n > (int)tl)
            n = (int)tl;
        memcpy(bp + off, st->buf + at, (size_t)n);
    }
    return JS_NewInt32(ctx, n);
}
static JSValue opfs_sync_write(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    struct opfs_stream *st = opfs_sync_of(this_val);
    int err = 0, len = 0, at;
    unsigned char *bytes;
    if (!st)
        return JS_ThrowTypeError(ctx,
                                 "not a sync access handle");
    if (st->closed)
        return opfs_throw(ctx, "InvalidStateError",
                          "handle is closed");
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "buffer required");
    bytes = opfs_data_bytes(ctx, argv[0], &len, &err);
    if (!bytes)
        return err ? JS_EXCEPTION
                   : JS_ThrowOutOfMemory(ctx);
    at = opfs_sync_at(ctx, argc, argv, 1);
    if (opfs_stream_write_at(st, at, bytes, len) < 0) {
        free(bytes);
        return opfs_throw(ctx, "QuotaExceededError",
                          "write past quota");
    }
    free(bytes);
    return JS_NewInt32(ctx, len);
}
static JSValue opfs_sync_size(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    struct opfs_stream *st = opfs_sync_of(this_val);
    (void)argc;
    (void)argv;
    if (!st)
        return JS_ThrowTypeError(ctx,
                                 "not a sync access handle");
    if (st->closed)
        return opfs_throw(ctx, "InvalidStateError",
                          "handle is closed");
    return JS_NewInt32(ctx, st->len);
}
static JSValue opfs_sync_truncate(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    struct opfs_stream *st = opfs_sync_of(this_val);
    double d = 0;
    if (!st)
        return JS_ThrowTypeError(ctx,
                                 "not a sync access handle");
    if (st->closed)
        return opfs_throw(ctx, "InvalidStateError",
                          "handle is closed");
    if (argc < 1 || JS_ToFloat64(ctx, &d, argv[0]) < 0)
        return JS_EXCEPTION;
    if (opfs_stream_truncate(st, (int)d) < 0)
        return opfs_throw(ctx, "QuotaExceededError",
                          "truncate past quota");
    return JS_UNDEFINED;
}
static JSValue opfs_sync_flush(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv,
                               int magic)
{
    struct opfs_stream *st = opfs_sync_of(this_val);
    int rc;
    (void)argc;
    (void)argv;
    if (!st)
        return JS_ThrowTypeError(ctx,
                                 "not a sync access handle");
    if (st->closed)
        return JS_UNDEFINED;
    rc = js_host_opfs_write(st->path, st->buf, st->len);
    if (rc == 2)
        return opfs_throw(ctx, "QuotaExceededError",
                          "storage quota exceeded");
    if (rc != 0)
        return opfs_throw(ctx, "NotFoundError",
                          "file no longer exists");
    if (magic)
        st->closed = 1;
    return JS_UNDEFINED;
}
/* ----- navigator.storage ----- */
static JSValue opfs_storage_get_dir(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    (void)this_val;
    (void)argc;
    (void)argv;
    return opfs_resolved(ctx, opfs_new_handle(ctx, "", 1));
}
static JSValue opfs_storage_estimate(JSContext *ctx,
                                     JSValueConst this_val,
                                     int argc,
                                     JSValueConst *argv)
{
    JSValue o = JS_NewObject(ctx);
    JSValue det = JS_NewObject(ctx);
    int quota = 0, used;
    (void)this_val;
    (void)argc;
    (void)argv;
    used = js_host_opfs_usage(&quota);
    JS_SetPropertyStr(ctx, o, "usage",
                      JS_NewInt32(ctx, used));
    JS_SetPropertyStr(ctx, o, "quota",
                      JS_NewInt32(ctx, quota));
    JS_SetPropertyStr(ctx, det, "indexedDB",
                      JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, o, "usageDetails", det);
    return opfs_resolved(ctx, o);
}
static JSValue opfs_storage_persist(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    (void)this_val;
    (void)argc;
    (void)argv;
    /* stated: write-through persistence, always true */
    return opfs_resolved(ctx, JS_NewBool(ctx, 1));
}
static const JSCFunctionListEntry opfs_handle_funcs[] = {
    JS_CFUNC_DEF("isSameEntry", 1, opfs_is_same),
    JS_CFUNC_MAGIC_DEF("queryPermission", 0, opfs_perm, 0),
    JS_CFUNC_MAGIC_DEF("requestPermission", 0, opfs_perm, 1),
    JS_CGETSET_DEF("kind", opfs_kind_get, 0),
    JS_CGETSET_DEF("name", opfs_name_get, 0),
};
static const JSCFunctionListEntry opfs_dir_funcs[] = {
    JS_CFUNC_MAGIC_DEF("getDirectoryHandle", 1,
                       opfs_get_child, 1),
    JS_CFUNC_MAGIC_DEF("getFileHandle", 1, opfs_get_child,
                       0),
    JS_CFUNC_DEF("removeEntry", 1, opfs_remove_entry),
    JS_CFUNC_DEF("resolve", 1, opfs_resolve),
    JS_CFUNC_MAGIC_DEF("keys", 0, opfs_iterate, 0),
    JS_CFUNC_MAGIC_DEF("values", 0, opfs_iterate, 1),
    JS_CFUNC_MAGIC_DEF("entries", 0, opfs_iterate, 2),
    JS_CFUNC_DEF("isSameEntry", 1, opfs_is_same),
    JS_CFUNC_MAGIC_DEF("queryPermission", 0, opfs_perm, 0),
    JS_CFUNC_MAGIC_DEF("requestPermission", 0, opfs_perm, 1),
    JS_CGETSET_DEF("kind", opfs_kind_get, 0),
    JS_CGETSET_DEF("name", opfs_name_get, 0),
};
static const JSCFunctionListEntry opfs_file_funcs[] = {
    JS_CFUNC_DEF("getFile", 0, opfs_get_file),
    JS_CFUNC_DEF("createWritable", 0,
                 opfs_create_writable),
    JS_CFUNC_DEF("createSyncAccessHandle", 0,
                 opfs_create_sync),
    JS_CFUNC_DEF("isSameEntry", 1, opfs_is_same),
    JS_CFUNC_MAGIC_DEF("queryPermission", 0, opfs_perm, 0),
    JS_CFUNC_MAGIC_DEF("requestPermission", 0, opfs_perm, 1),
    JS_CGETSET_DEF("kind", opfs_kind_get, 0),
    JS_CGETSET_DEF("name", opfs_name_get, 0),
};
static const JSCFunctionListEntry opfs_writable_funcs[] = {
    JS_CFUNC_DEF("write", 1, opfs_w_write),
    JS_CFUNC_MAGIC_DEF("close", 0, opfs_w_close, 0),
    JS_CFUNC_MAGIC_DEF("abort", 0, opfs_w_close, 1),
    JS_CFUNC_DEF("seek", 1, opfs_w_seek),
    JS_CFUNC_DEF("truncate", 1, opfs_w_truncate),
};
static const JSCFunctionListEntry opfs_sync_funcs[] = {
    JS_CFUNC_DEF("read", 1, opfs_sync_read),
    JS_CFUNC_DEF("write", 1, opfs_sync_write),
    JS_CFUNC_DEF("getSize", 0, opfs_sync_size),
    JS_CFUNC_DEF("truncate", 1, opfs_sync_truncate),
    JS_CFUNC_MAGIC_DEF("flush", 0, opfs_sync_flush, 0),
    JS_CFUNC_MAGIC_DEF("close", 0, opfs_sync_flush, 1),
};
static const JSCFunctionListEntry opfs_iter_funcs[] = {
    JS_CFUNC_DEF("next", 0, opfs_iter_next),
};
#define OPFS_NFUNCS(a) ((int)(sizeof(a) / sizeof((a)[0])))
static void opfs_install_one(JSContext *ctx, JSClassID *id,
                             const char *name,
                             JSClassFinalizer *fin,
                             const JSCFunctionListEntry *f,
                             int nf, const char *global)
{
    JSClassDef def;
    JSValue proto, glob;
    JS_NewClassID(id);
    memset(&def, 0, sizeof def);
    def.class_name = name;
    def.finalizer = fin;
    JS_NewClass(g_rt, *id, &def);
    proto = JS_NewObject(ctx);
    if (f)
        JS_SetPropertyFunctionList(ctx, proto, f, nf);
    JS_SetClassProto(ctx, *id, proto);
    if (global) {
        JSValue ctor = JS_NewCFunction2(
            ctx, idb_illegal_ctor, name, 0,
            JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        glob = JS_GetGlobalObject(ctx);
        JS_SetPropertyStr(ctx, glob, global, ctor);
        JS_FreeValue(ctx, glob);
    }
    /* JS_SetClassProto takes ownership: do not free */
}
static void opfs_install(JSContext *ctx, JSValue glob,
                         JSValue nav)
{
    JSValue storage, proto, base, sym, async_iter;
    opfs_install_one(ctx, &g_opfs_handle_class_id,
                     "FileSystemHandle",
                     opfs_handle_finalizer,
                     opfs_handle_funcs,
                     OPFS_NFUNCS(opfs_handle_funcs),
                     "FileSystemHandle");
    opfs_install_one(ctx, &g_opfs_dir_class_id,
                     "FileSystemDirectoryHandle",
                     opfs_handle_finalizer, opfs_dir_funcs,
                     OPFS_NFUNCS(opfs_dir_funcs),
                     "FileSystemDirectoryHandle");
    opfs_install_one(ctx, &g_opfs_file_class_id,
                     "FileSystemFileHandle",
                     opfs_handle_finalizer, opfs_file_funcs,
                     OPFS_NFUNCS(opfs_file_funcs),
                     "FileSystemFileHandle");
    opfs_install_one(ctx, &g_opfs_writable_class_id,
                     "FileSystemWritableFileStream",
                     opfs_stream_finalizer,
                     opfs_writable_funcs,
                     OPFS_NFUNCS(opfs_writable_funcs),
                     "FileSystemWritableFileStream");
    opfs_install_one(ctx, &g_opfs_sync_class_id,
                     "FileSystemSyncAccessHandle",
                     opfs_stream_finalizer, opfs_sync_funcs,
                     OPFS_NFUNCS(opfs_sync_funcs),
                     "FileSystemSyncAccessHandle");
    opfs_install_one(ctx, &g_opfs_iter_class_id,
                     "FileSystemDirectoryIterator",
                     opfs_iter_finalizer, opfs_iter_funcs,
                     OPFS_NFUNCS(opfs_iter_funcs), 0);
    /* prototype chains: dir/file handles inherit
       FileSystemHandle */
    base = JS_GetClassProto(ctx, g_opfs_handle_class_id);
    proto = JS_GetClassProto(ctx, g_opfs_dir_class_id);
    JS_SetPrototype(ctx, proto, base);
    JS_FreeValue(ctx, proto);
    proto = JS_GetClassProto(ctx, g_opfs_file_class_id);
    JS_SetPrototype(ctx, proto, base);
    JS_FreeValue(ctx, proto);
    JS_FreeValue(ctx, base);
    /* Symbol.asyncIterator: directory handle iterates
       entries; the iterator iterates itself */
    sym = JS_GetPropertyStr(ctx, glob, "Symbol");
    if (JS_IsObject(sym)) {
        async_iter =
            JS_GetPropertyStr(ctx, sym, "asyncIterator");
        if (JS_VALUE_GET_TAG(async_iter) == JS_TAG_SYMBOL) {
            JSAtom at = JS_ValueToAtom(ctx, async_iter);
            proto = JS_GetClassProto(ctx,
                                     g_opfs_dir_class_id);
            JS_SetProperty(
                ctx, proto, at,
                JS_NewCFunctionMagic(
                    ctx, (JSCFunctionMagic *)opfs_iterate,
                    "entries", 0, JS_CFUNC_generic_magic,
                    2));
            JS_FreeValue(ctx, proto);
            proto = JS_GetClassProto(ctx,
                                     g_opfs_iter_class_id);
            JS_SetProperty(
                ctx, proto, at,
                JS_NewCFunction(ctx, opfs_iter_self,
                                "[Symbol.asyncIterator]",
                                0));
            JS_FreeValue(ctx, proto);
            JS_FreeAtom(ctx, at);
        }
        JS_FreeValue(ctx, async_iter);
    }
    JS_FreeValue(ctx, sym);
    storage = JS_NewObject(ctx);
    JS_SetPropertyStr(
        ctx, storage, "getDirectory",
        JS_NewCFunction(ctx, opfs_storage_get_dir,
                        "getDirectory", 0));
    JS_SetPropertyStr(
        ctx, storage, "estimate",
        JS_NewCFunction(ctx, opfs_storage_estimate,
                        "estimate", 0));
    JS_SetPropertyStr(
        ctx, storage, "persist",
        JS_NewCFunction(ctx, opfs_storage_persist,
                        "persist", 0));
    JS_SetPropertyStr(
        ctx, storage, "persisted",
        JS_NewCFunction(ctx, opfs_storage_persist,
                        "persisted", 0));
    JS_SetPropertyStr(ctx, nav, "storage", storage);
    /* File constructor + class */
    js_file_install(ctx, glob);
}


/* ---------- FILEAPI-S1: File System Access + drag and
   drop + input type=file ----------
   showOpenFilePicker / showSaveFilePicker /
   showDirectoryPicker drive the native file picker
   (ui.c) over the shared user file area (paths with a
   leading '/': /Documents, /Pictures, /Music, /Videos,
   /Downloads, /Desktop, seeded, kv-persisted, completed
   downloads visible read-only under /Downloads, the
   Files app lists them under Documents). Handles are
   the OPFS-S1 FileSystemHandle family; the host routes
   '/'-paths to the shared area, OPFS paths never start
   with '/'. Permissions are real per (origin, path)
   read/write grants: pickers grant what they picked,
   queryPermission reports, requestPermission shows the
   native dialog; handle operations enforce them
   (NotAllowedError). Drag and drop: draggable elements
   drag in-page (dragstart/drag/dragenter/dragover/
   dragleave/drop/dragend, DataTransfer with data +
   files/items); a long press opens the picker in
   file-drop mode and the chosen file drops on the
   pressed element (simulated OS file drag, stated).
   input type=file opens the same picker; .files is a
   FileList, value is C:\fakepath\<name>.
   Caps (stated): shared area 64 entries, one file
   4096 bytes, serialized 8176 bytes; one picker at a
   time; picker needs a secure context. */
static void fa_origin_of(const char *url, char *out,
                         int cap)
{
    const char *p = strstr(url, "://");
    int i = 0;
    if (!p) {
        js_scopy(out, url, cap);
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
static int fa_url_secure(const char *url)
{
    return url &&
           (!strncmp(url, "https://", 8) ||
            strstr(url, "://127.0.0.1") ||
            strstr(url, "://localhost") ||
            strstr(url, "://[::1]"));
}
static JSValue fa_dom_error(JSContext *ctx,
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
static JSValue fa_promise(JSContext *ctx, JSValue val,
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
static JSValue fa_reject(JSContext *ctx, const char *name,
                         const char *msg)
{
    return fa_promise(ctx, fa_dom_error(ctx, name, msg), 1);
}
/* ---- FileList / DataTransfer ---- */
static JSValue fa_filelist_item(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    int idx = 0;
    JSValue v;
    char key[16];
    if (argc > 0)
        JS_ToInt32(ctx, &idx, argv[0]);
    if (idx < 0)
        return JS_NULL;
    snprintf(key, sizeof key, "%d", idx);
    v = JS_GetPropertyStr(ctx, this_val, key);
    if (JS_IsUndefined(v))
        return JS_NULL;
    return v;
}
static JSValue fa_make_filelist(JSContext *ctx,
                                JSValue *files, int n)
{
    JSValue o = JS_NewObject(ctx);
    int i;
    for (i = 0; i < n; i++) {
        char key[16];
        snprintf(key, sizeof key, "%d", i);
        JS_SetPropertyStr(ctx, o, key, files[i]);
    }
    JS_SetPropertyStr(ctx, o, "length",
                      JS_NewInt32(ctx, n));
    JS_SetPropertyStr(
        ctx, o, "item",
        JS_NewCFunction(ctx, fa_filelist_item, "item", 1));
    return o;
}
/* a File object for a shared-area path (content read
   through the OPFS host route) */
static JSValue fa_file_for_path(JSContext *ctx,
                                const char *path)
{
    static unsigned char buf[4096];
    const char *base = path;
    const char *p;
    int n;
    for (p = path; *p; p++)
        if (*p == '/')
            base = p + 1;
    n = js_host_opfs_read(path, buf, (int)sizeof buf);
    if (n < 0)
        n = 0;
    return js_blob_make_c(ctx, buf, n,
                          "", base, 1);
}
static JSValue fa_dt_set_data(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    const char *type, *data;
    JSValue store, types;
    int i, n, found = 0;
    if (argc < 2)
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    data = JS_ToCString(ctx, argv[1]);
    if (!type || !data) {
        if (type)
            JS_FreeCString(ctx, type);
        if (data)
            JS_FreeCString(ctx, data);
        return JS_UNDEFINED;
    }
    store = JS_GetPropertyStr(ctx, this_val, "_data");
    JS_SetPropertyStr(ctx, store, type,
                      JS_NewString(ctx, data));
    JS_FreeValue(ctx, store);
    types = JS_GetPropertyStr(ctx, this_val, "types");
    n = 0;
    {
        JSValue lv = JS_GetPropertyStr(ctx, types,
                                       "length");
        JS_ToInt32(ctx, &n, lv);
        JS_FreeValue(ctx, lv);
    }
    for (i = 0; i < n; i++) {
        JSValue t = JS_GetPropertyUint32(ctx, types, i);
        const char *ts = JS_ToCString(ctx, t);
        if (ts && !strcmp(ts, type))
            found = 1;
        if (ts)
            JS_FreeCString(ctx, ts);
        JS_FreeValue(ctx, t);
    }
    if (!found) {
        char key[16];
        snprintf(key, sizeof key, "%d", n);
        JS_SetPropertyStr(ctx, types, key,
                          JS_NewString(ctx, type));
        JS_SetPropertyStr(ctx, types, "length",
                          JS_NewInt32(ctx, n + 1));
        /* items entry */
        {
            JSValue items = JS_GetPropertyStr(
                ctx, this_val, "items");
            JSValue it = JS_NewObject(ctx);
            JSValue lv = JS_GetPropertyStr(ctx, items,
                                           "length");
            int m = 0;
            JS_ToInt32(ctx, &m, lv);
            JS_FreeValue(ctx, lv);
            JS_SetPropertyStr(ctx, it, "kind",
                              JS_NewString(ctx,
                                           "string"));
            JS_SetPropertyStr(ctx, it, "type",
                              JS_NewString(ctx, type));
            JS_SetPropertyStr(ctx, it, "_data",
                              JS_NewString(ctx, data));
            snprintf(key, sizeof key, "%d", m);
            JS_SetPropertyStr(ctx, items, key, it);
            JS_SetPropertyStr(ctx, items, "length",
                              JS_NewInt32(ctx, m + 1));
            JS_FreeValue(ctx, items);
        }
    }
    JS_FreeValue(ctx, types);
    JS_FreeCString(ctx, type);
    JS_FreeCString(ctx, data);
    return JS_UNDEFINED;
}
static JSValue fa_dt_get_data(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    const char *type;
    JSValue store, v;
    if (argc < 1)
        return JS_NewString(ctx, "");
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_NewString(ctx, "");
    store = JS_GetPropertyStr(ctx, this_val, "_data");
    v = JS_GetPropertyStr(ctx, store, type);
    JS_FreeValue(ctx, store);
    JS_FreeCString(ctx, type);
    if (JS_IsUndefined(v))
        return JS_NewString(ctx, "");
    return v;
}
static JSValue fa_dt_clear_data(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    (void)argc;
    (void)argv;
    JS_SetPropertyStr(ctx, this_val, "_data",
                      JS_NewObject(ctx));
    return JS_UNDEFINED;
}
static JSValue fa_dt_set_drag_image(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    (void)this_val;
    (void)argc;
    (void)argv;
    /* stated: the drag image is not rendered */
    return JS_UNDEFINED;
}
static JSValue fa_item_get_as_file(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    (void)argc;
    (void)argv;
    return JS_GetPropertyStr(ctx, this_val, "_file");
}
static JSValue fa_item_get_as_string(JSContext *ctx,
                                     JSValueConst this_val,
                                     int argc,
                                     JSValueConst *argv)
{
    JSValue d;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_UNDEFINED;
    d = JS_GetPropertyStr(ctx, this_val, "_data");
    {
        JSValue r = JS_Call(ctx, argv[0], JS_UNDEFINED, 1,
                            &d);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, d);
    return JS_UNDEFINED;
}
static JSValue fa_make_dt(JSContext *ctx)
{
    JSValue o = JS_NewObject(ctx);
    JSValue types = JS_NewArray(ctx);
    JSValue items = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, items, "length",
                      JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, o, "_data", JS_NewObject(ctx));
    JS_SetPropertyStr(ctx, o, "types", types);
    JS_SetPropertyStr(ctx, o, "items", items);
    JS_SetPropertyStr(ctx, o, "files",
                      fa_make_filelist(ctx, 0, 0));
    JS_SetPropertyStr(ctx, o, "dropEffect",
                      JS_NewString(ctx, "none"));
    JS_SetPropertyStr(ctx, o, "effectAllowed",
                      JS_NewString(ctx, "uninitialized"));
    JS_SetPropertyStr(
        ctx, o, "setData",
        JS_NewCFunction(ctx, fa_dt_set_data, "setData",
                        2));
    JS_SetPropertyStr(
        ctx, o, "getData",
        JS_NewCFunction(ctx, fa_dt_get_data, "getData",
                        1));
    JS_SetPropertyStr(
        ctx, o, "clearData",
        JS_NewCFunction(ctx, fa_dt_clear_data,
                        "clearData", 0));
    JS_SetPropertyStr(
        ctx, o, "setDragImage",
        JS_NewCFunction(ctx, fa_dt_set_drag_image,
                        "setDragImage", 3));
    return o;
}
static void fa_dt_add_file(JSContext *ctx, JSValue dt,
                           JSValue file)
{
    JSValue files = JS_GetPropertyStr(ctx, dt, "files");
    JSValue lv = JS_GetPropertyStr(ctx, files, "length");
    JSValue items, types, it;
    int n = 0, m = 0, i, has_files = 0;
    char key[16];
    JS_ToInt32(ctx, &n, lv);
    JS_FreeValue(ctx, lv);
    snprintf(key, sizeof key, "%d", n);
    JS_SetPropertyStr(ctx, files, key,
                      JS_DupValue(ctx, file));
    JS_SetPropertyStr(ctx, files, "length",
                      JS_NewInt32(ctx, n + 1));
    JS_FreeValue(ctx, files);
    items = JS_GetPropertyStr(ctx, dt, "items");
    lv = JS_GetPropertyStr(ctx, items, "length");
    JS_ToInt32(ctx, &m, lv);
    JS_FreeValue(ctx, lv);
    it = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, it, "kind",
                      JS_NewString(ctx, "file"));
    {
        JSValue tv = JS_GetPropertyStr(ctx, file, "type");
        JS_SetPropertyStr(ctx, it, "type", tv);
    }
    JS_SetPropertyStr(ctx, it, "_file",
                      JS_DupValue(ctx, file));
    JS_SetPropertyStr(
        ctx, it, "getAsFile",
        JS_NewCFunction(ctx, fa_item_get_as_file,
                        "getAsFile", 0));
    JS_SetPropertyStr(
        ctx, it, "getAsString",
        JS_NewCFunction(ctx, fa_item_get_as_string,
                        "getAsString", 1));
    snprintf(key, sizeof key, "%d", m);
    JS_SetPropertyStr(ctx, items, key, it);
    JS_SetPropertyStr(ctx, items, "length",
                      JS_NewInt32(ctx, m + 1));
    JS_FreeValue(ctx, items);
    types = JS_GetPropertyStr(ctx, dt, "types");
    lv = JS_GetPropertyStr(ctx, types, "length");
    n = 0;
    JS_ToInt32(ctx, &n, lv);
    JS_FreeValue(ctx, lv);
    for (i = 0; i < n; i++) {
        JSValue t = JS_GetPropertyUint32(ctx, types, i);
        const char *ts = JS_ToCString(ctx, t);
        if (ts && !strcmp(ts, "Files"))
            has_files = 1;
        if (ts)
            JS_FreeCString(ctx, ts);
        JS_FreeValue(ctx, t);
    }
    if (!has_files) {
        snprintf(key, sizeof key, "%d", n);
        JS_SetPropertyStr(ctx, types, key,
                          JS_NewString(ctx, "Files"));
        JS_SetPropertyStr(ctx, types, "length",
                          JS_NewInt32(ctx, n + 1));
    }
    JS_FreeValue(ctx, types);
    JS_FreeValue(ctx, file);
}
static JSValue fa_dt_ctor(JSContext *ctx,
                          JSValueConst new_target,
                          int argc, JSValueConst *argv)
{
    (void)new_target;
    (void)argc;
    (void)argv;
    return fa_make_dt(ctx);
}
static JSValue fa_dragevent_ctor(JSContext *ctx,
                                 JSValueConst new_target,
                                 int argc,
                                 JSValueConst *argv)
{
    JSValue o = JS_NewObject(ctx);
    const char *type = "drag";
    if (argc > 0) {
        const char *t = JS_ToCString(ctx, argv[0]);
        if (t) {
            JS_SetPropertyStr(ctx, o, "type",
                              JS_NewString(ctx, t));
            JS_FreeCString(ctx, t);
        } else
            JS_SetPropertyStr(ctx, o, "type",
                              JS_NewString(ctx, type));
    } else
        JS_SetPropertyStr(ctx, o, "type",
                          JS_NewString(ctx, type));
    JS_SetPropertyStr(ctx, o, "bubbles", JS_TRUE);
    JS_SetPropertyStr(ctx, o, "cancelable", JS_TRUE);
    JS_SetPropertyStr(ctx, o, "dataTransfer",
                      fa_make_dt(ctx));
    JS_SetPropertyStr(ctx, o, "clientX",
                      JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, o, "clientY",
                      JS_NewInt32(ctx, 0));
    if (argc > 1 && JS_IsObject(argv[1])) {
        JSValue v;
        v = JS_GetPropertyStr(ctx, argv[1],
                              "dataTransfer");
        if (!JS_IsUndefined(v))
            JS_SetPropertyStr(ctx, o, "dataTransfer", v);
        else
            JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "clientX");
        if (!JS_IsUndefined(v))
            JS_SetPropertyStr(ctx, o, "clientX", v);
        else
            JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "clientY");
        if (!JS_IsUndefined(v))
            JS_SetPropertyStr(ctx, o, "clientY", v);
        else
            JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "bubbles");
        if (!JS_IsUndefined(v))
            JS_SetPropertyStr(ctx, o, "bubbles", v);
        else
            JS_FreeValue(ctx, v);
    }
    fa_event_decorate(ctx, o);
    (void)new_target;
    return o;
}

/* dispatch a drag-family event on a node with bubbling;
   returns 1 when default was prevented */
static int fa_dispatch(JSContext *ctx, int node,
                       const char *type, JSValue dt,
                       int x, int y)
{
    JSValue ev = JS_NewObject(ctx);
    JSValue target = js_el_wrap(node);
    int prevented = 0;
    JS_SetPropertyStr(ctx, ev, "type",
                      JS_NewString(ctx, type));
    JS_SetPropertyStr(ctx, ev, "target",
                      JS_DupValue(ctx, target));
    JS_SetPropertyStr(ctx, ev, "bubbles", JS_TRUE);
    JS_SetPropertyStr(ctx, ev, "cancelable", JS_TRUE);
    JS_SetPropertyStr(ctx, ev, "clientX",
                      JS_NewInt32(ctx, x));
    JS_SetPropertyStr(ctx, ev, "clientY",
                      JS_NewInt32(ctx, y));
    if (!JS_IsUndefined(dt))
        JS_SetPropertyStr(ctx, ev, "dataTransfer",
                          JS_DupValue(ctx, dt));
    fa_event_decorate(ctx, ev);
    js_dispatch_event_obj(ctx, node, type, ev);
    {
        JSValue dp = JS_GetPropertyStr(
            ctx, ev, "defaultPrevented");
        prevented = JS_ToBool(ctx, dp) == 1;
        JS_FreeValue(ctx, dp);
    }
    JS_FreeValue(ctx, target);
    JS_FreeValue(ctx, ev);
    return prevented;
}

/* ui.c drag session hooks (page coordinates) */
int js_dom_drag_start(int node, int x, int y)
{
    JSContext *ctx = g_fa_js.ctx;
    if (!ctx)
        return 0;
    if (!JS_IsUndefined(g_fa_js.dt))
        JS_FreeValue(ctx, g_fa_js.dt);
    g_fa_js.dt = fa_make_dt(ctx);
    g_fa_js.drag_node = node;
    g_fa_js.drag_target = -1;
    g_fa_js.drop_ok = 0;
    g_fa_js.dragging = 1;
    fa_dispatch(ctx, node, "dragstart", g_fa_js.dt, x, y);
    {
        char mbuf[64];
        snprintf(mbuf, sizeof mbuf,
                 "FILEAPI dragstart node=%d", node);
        js_host_marker(mbuf);
    }
    return 1;
}
void js_dom_drag_move(int target, int x, int y)
{
    JSContext *ctx = g_fa_js.ctx;
    if (!ctx || !g_fa_js.dragging)
        return;
    fa_dispatch(ctx, g_fa_js.drag_node, "drag",
                g_fa_js.dt, x, y);
    if (target >= 0 && target != g_fa_js.drag_target) {
        if (g_fa_js.drag_target >= 0)
            fa_dispatch(ctx, g_fa_js.drag_target,
                        "dragleave", g_fa_js.dt, x, y);
        fa_dispatch(ctx, target, "dragenter",
                    g_fa_js.dt, x, y);
        g_fa_js.drag_target = target;
    }
    if (target >= 0)
        g_fa_js.drop_ok = fa_dispatch(
            ctx, target, "dragover", g_fa_js.dt, x, y);
}
void js_dom_drag_end(int target, int x, int y)
{
    JSContext *ctx = g_fa_js.ctx;
    int dropped = 0;
    if (!ctx || !g_fa_js.dragging)
        return;
    if (target >= 0) {
        int ok = fa_dispatch(ctx, target, "dragover",
                             g_fa_js.dt, x, y);
        if (ok || g_fa_js.drop_ok) {
            fa_dispatch(ctx, target, "drop", g_fa_js.dt,
                        x, y);
            dropped = 1;
        }
    }
    fa_dispatch(ctx, g_fa_js.drag_node, "dragend",
                g_fa_js.dt, x, y);
    {
        char mbuf[64];
        snprintf(mbuf, sizeof mbuf,
                 "FILEAPI dragend dropped=%d", dropped);
        js_host_marker(mbuf);
    }
    JS_FreeValue(ctx, g_fa_js.dt);
    g_fa_js.dt = JS_UNDEFINED;
    g_fa_js.dragging = 0;
}
/* long-press file drop only arms on elements that
   actually listen for dragover/drop (otherwise every
   held press - :active styling, text selection -
   would pop the picker) */
int js_dom_drop_listener(int node)
{
    int n = node, k;
    while (n > 0) {
        for (k = 0; k < g_nlisteners; k++)
            if (g_listeners[k].node == n &&
                (g_listeners[k].type == 26 ||
                 g_listeners[k].type == 28))
                return 1;
        n = dom_parent(n);
    }
    return 0;
}
/* simulated OS file drop: chosen paths (newline list)
   drop on the pressed node */
void js_dom_drop_files(int node, const char *paths,
                       int x, int y)
{
    JSContext *ctx = g_fa_js.ctx;
    JSValue dt;
    const char *p = paths;
    int n = 0;
    if (!ctx)
        return;
    dt = fa_make_dt(ctx);
    while (*p) {
        char path[256];
        int i = 0;
        while (p[i] && p[i] != '\n' && i < 255) {
            path[i] = p[i];
            i++;
        }
        path[i] = 0;
        if (path[0]) {
            fa_dt_add_file(ctx, dt,
                           fa_file_for_path(ctx, path));
            n++;
        }
        p += i + (p[i] == '\n' ? 1 : 0);
    }
    fa_dispatch(ctx, node, "dragenter", dt, x, y);
    fa_dispatch(ctx, node, "dragover", dt, x, y);
    fa_dispatch(ctx, node, "drop", dt, x, y);
    {
        char mbuf[64];
        snprintf(mbuf, sizeof mbuf,
                 "FILEAPI filedrop files=%d", n);
        js_host_marker(mbuf);
    }
    JS_FreeValue(ctx, dt);
}

/* ---- pickers ---- */
static int fa_parse_options(JSContext *ctx,
                            JSValueConst opt, int mode,
                            char *exts, int extcap,
                            char *suggested, int sugcap,
                            char *start, int startcap,
                            int *multiple, int *rw)
{
    JSValue v;
    exts[0] = 0;
    suggested[0] = 0;
    js_scopy(start, mode == 2 ? "/Documents" : "/",
             startcap);
    *multiple = 0;
    *rw = 0;
    if (!JS_IsObject(opt))
        return 0;
    v = JS_GetPropertyStr(ctx, opt, "multiple");
    *multiple = JS_ToBool(ctx, v) == 1;
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, opt, "mode");
    if (JS_IsString(v)) {
        const char *m = JS_ToCString(ctx, v);
        if (m && !strcmp(m, "readwrite"))
            *rw = 1;
        if (m)
            JS_FreeCString(ctx, m);
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, opt, "suggestedName");
    if (JS_IsString(v)) {
        const char *sn = JS_ToCString(ctx, v);
        if (sn) {
            js_scopy(suggested, sn, sugcap);
            JS_FreeCString(ctx, sn);
        }
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, opt, "startIn");
    if (JS_IsString(v)) {
        const char *si = JS_ToCString(ctx, v);
        static const char *names[6] = {
            "documents", "downloads", "pictures",
            "music",    "videos",    "desktop"};
        static const char *dirs[6] = {
            "/Documents", "/Downloads", "/Pictures",
            "/Music",     "/Videos",    "/Desktop"};
        int i;
        if (si)
            for (i = 0; i < 6; i++)
                if (!strcmp(si, names[i]))
                    js_scopy(start, dirs[i], startcap);
        if (si)
            JS_FreeCString(ctx, si);
    } else if (JS_IsObject(v)) {
        struct opfs_handle *o = opfs_handle_of(v);
        if (o && o->path[0] == '/') {
            if (o->isdir)
                js_scopy(start, o->path, startcap);
            else {
                /* parent directory */
                int i, last = -1;
                js_scopy(start, o->path, startcap);
                for (i = 0; start[i]; i++)
                    if (start[i] == '/')
                        last = i;
                if (last > 0)
                    start[last] = 0;
                else
                    js_scopy(start, "/", startcap);
            }
        }
    }
    JS_FreeValue(ctx, v);
    /* types[].accept { mime: [".ext", ...] } */
    v = JS_GetPropertyStr(ctx, opt, "types");
    if (JS_IsArray(ctx, v)) {
        JSValue lv = JS_GetPropertyStr(ctx, v, "length");
        int n = 0, i;
        JS_ToInt32(ctx, &n, lv);
        JS_FreeValue(ctx, lv);
        for (i = 0; i < n && i < 8; i++) {
            JSValue t = JS_GetPropertyUint32(ctx, v, i);
            JSValue acc = JS_GetPropertyStr(ctx, t,
                                            "accept");
            JS_FreeValue(ctx, t);
            if (JS_IsObject(acc)) {
                /* enumerate accept values via
                   Object.values (small, bounded) */
                JSValue glob = JS_GetGlobalObject(ctx);
                JSValue obj = JS_GetPropertyStr(
                    ctx, glob, "Object");
                JSValue vals = JS_GetPropertyStr(
                    ctx, obj, "values");
                JSValue arr = JS_Call(ctx, vals, obj, 1,
                                      &acc);
                JSValue alv = JS_GetPropertyStr(
                    ctx, arr, "length");
                int an = 0, j;
                JS_ToInt32(ctx, &an, alv);
                JS_FreeValue(ctx, alv);
                for (j = 0; j < an && j < 8; j++) {
                    JSValue lst =
                        JS_GetPropertyUint32(ctx, arr, j);
                    if (JS_IsArray(ctx, lst)) {
                        JSValue llv = JS_GetPropertyStr(
                            ctx, lst, "length");
                        int ln = 0, k;
                        JS_ToInt32(ctx, &ln, llv);
                        JS_FreeValue(ctx, llv);
                        for (k = 0; k < ln && k < 16;
                             k++) {
                            JSValue e =
                                JS_GetPropertyUint32(
                                    ctx, lst, k);
                            if (JS_IsString(e)) {
                                const char *es =
                                    JS_ToCString(ctx, e);
                                if (es && es[0] == '.') {
                                    int cur = 0;
                                    while (exts[cur])
                                        cur++;
                                    if (cur > 0 &&
                                        cur < extcap - 2)
                                        exts[cur++] = ',';
                                    {
                                        int q = 0;
                                        while (es[q] &&
                                               cur <
                                                   extcap -
                                                       1)
                                            exts[cur++] =
                                                es[q++];
                                        exts[cur] = 0;
                                    }
                                }
                                if (es)
                                    JS_FreeCString(ctx,
                                                   es);
                            }
                            JS_FreeValue(ctx, e);
                        }
                    }
                    JS_FreeValue(ctx, lst);
                }
                JS_FreeValue(ctx, arr);
                JS_FreeValue(ctx, vals);
                JS_FreeValue(ctx, obj);
                JS_FreeValue(ctx, glob);
            }
            JS_FreeValue(ctx, acc);
        }
    }
    JS_FreeValue(ctx, v);
    return 0;
}
static JSValue fa_picker_common(JSContext *ctx, int mode,
                                JSValueConst opt)
{
    char exts[256], suggested[128], start[256];
    int multiple, rw;
    JSValue prom, resolve, reject;
    if (!g_fa_js.secure)
        return fa_reject(ctx, "SecurityError",
                         "file pickers need a secure "
                         "context");
    if (g_fa_js.pending)
        return fa_reject(ctx, "InvalidStateError",
                         "another picker is open "
                         "(one at a time, stated)");
    fa_parse_options(ctx, opt, mode, exts, sizeof exts,
                     suggested, sizeof suggested, start,
                     sizeof start, &multiple, &rw);
    if (fa_host_picker(mode, g_fa_js.origin, start,
                       suggested, exts, multiple,
                       rw) != 0)
        return fa_reject(ctx, "InvalidStateError",
                         "picker busy");
    {
        JSValue fns[2];
        prom = JS_NewPromiseCapability(ctx, fns);
        if (JS_IsException(prom)) {
            fa_host_close_all();
            return prom;
        }
        resolve = fns[0];
        reject = fns[1];
    }
    g_fa_js.pending = 1;
    g_fa_js.mode = mode;
    g_fa_js.resolve = resolve;
    g_fa_js.reject = reject;
    {
        char mbuf[64];
        snprintf(mbuf, sizeof mbuf,
                 "FILEAPI picker mode=%d", mode);
        js_host_marker(mbuf);
    }
    return prom;
}
static JSValue fa_show_open(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    (void)this_val;
    return fa_picker_common(
        ctx, 1, argc > 0 ? argv[0] : JS_UNDEFINED);
}
static JSValue fa_show_save(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    (void)this_val;
    return fa_picker_common(
        ctx, 2, argc > 0 ? argv[0] : JS_UNDEFINED);
}
static JSValue fa_show_dir(JSContext *ctx,
                           JSValueConst this_val,
                           int argc, JSValueConst *argv)
{
    (void)this_val;
    return fa_picker_common(
        ctx, 3, argc > 0 ? argv[0] : JS_UNDEFINED);
}

/* settle pending picker / permission from js_tick;
   runs on the JS stack (js_burst_call) so promise
   continuations drain like timer callbacks */
static void fa_tick_body(void *arg)
{
    (void)arg;
    JSContext *ctx = g_fa_js.ctx;
    if (!ctx || !g_fa_js.pending)
        return;
    if (g_fa_js.pending == 1) {
        static char paths[2048];
        int ev = fa_host_picker_event(paths,
                                      (int)sizeof paths);
        JSValue resolve, reject;
        int mode;
        if (ev == 0)
            return;
        resolve = g_fa_js.resolve;
        reject = g_fa_js.reject;
        mode = g_fa_js.mode;
        g_fa_js.pending = 0;
        g_fa_js.resolve = JS_UNDEFINED;
        g_fa_js.reject = JS_UNDEFINED;
        if (ev < 0) {
            JSValue e = fa_dom_error(
                ctx, "AbortError",
                "the user aborted the picker");
            JSValue r = JS_Call(ctx, reject, JS_UNDEFINED,
                                1, &e);
            JS_FreeValue(ctx, r);
            JS_FreeValue(ctx, e);
        } else {
            /* split newline paths */
            JSValue arr = JS_NewArray(ctx);
            const char *p = paths;
            int idx = 0;
            JSValue single = JS_UNDEFINED;
            while (*p) {
                char path[256];
                int i = 0, isdir = 0, size = 0;
                while (p[i] && p[i] != '\n' && i < 255) {
                    path[i] = p[i];
                    i++;
                }
                path[i] = 0;
                if (path[0]) {
                    JSValue h;
                    js_host_opfs_stat(path, &isdir,
                                      &size);
                    h = opfs_new_handle(ctx, path,
                                         isdir);
                    if (mode == 1) {
                        JS_SetPropertyUint32(ctx, arr,
                                             idx++, h);
                    } else
                        single = h;
                }
                p += i + (p[i] == '\n' ? 1 : 0);
            }
            {
                JSValue val = mode == 1 ? arr : single;
                JSValue r;
                if (mode != 1)
                    JS_FreeValue(ctx, arr);
                r = JS_Call(ctx, resolve, JS_UNDEFINED, 1,
                            &val);
                JS_FreeValue(ctx, r);
                JS_FreeValue(ctx, val);
            }
        }
        JS_FreeValue(ctx, resolve);
        JS_FreeValue(ctx, reject);
        {
            char mbuf[64];
            snprintf(mbuf, sizeof mbuf,
                     "FILEAPI picker settled ev=%d",
                     ev > 0);
            js_host_marker(mbuf);
        }
    } else if (g_fa_js.pending == 2) {
        int ev = fa_host_perm_event();
        JSValue resolve, reject;
        if (ev == 0)
            return;
        resolve = g_fa_js.resolve;
        reject = g_fa_js.reject;
        g_fa_js.pending = 0;
        g_fa_js.resolve = JS_UNDEFINED;
        g_fa_js.reject = JS_UNDEFINED;
        {
            JSValue v = JS_NewString(
                ctx, ev > 0 ? "granted" : "denied");
            JSValue r = JS_Call(ctx, resolve,
                                JS_UNDEFINED, 1, &v);
            JS_FreeValue(ctx, r);
            JS_FreeValue(ctx, v);
        }
        JS_FreeValue(ctx, resolve);
        JS_FreeValue(ctx, reject);
    }
}
void js_burst_call(void (*fn)(void *), void *arg);
void fa_tick(void)
{
    if (g_fa_js.ctx && g_fa_js.pending)
        js_burst_call(fa_tick_body, 0);
}
static void fa_end_page(void)
{
    if (g_fa_js.ctx) {
        if (g_fa_js.pending) {
            JS_FreeValue(g_fa_js.ctx, g_fa_js.resolve);
            JS_FreeValue(g_fa_js.ctx, g_fa_js.reject);
        }
        if (!JS_IsUndefined(g_fa_js.dt))
            JS_FreeValue(g_fa_js.ctx, g_fa_js.dt);
    }
    g_fa_js.ctx = 0;
    g_fa_js.pending = 0;
    g_fa_js.dragging = 0;
    g_fa_js.dt = JS_UNDEFINED;
    fa_host_close_all();
}
static void fa_install(JSContext *ctx, JSValue glob,
                       const char *url)
{
    g_fa_js.ctx = ctx;
    g_fa_js.pending = 0;
    g_fa_js.dragging = 0;
    g_fa_js.dt = JS_UNDEFINED;
    g_fa_js.resolve = JS_UNDEFINED;
    g_fa_js.reject = JS_UNDEFINED;
    fa_origin_of(url ? url : "", g_fa_js.origin,
                 (int)sizeof g_fa_js.origin);
    g_fa_js.secure = fa_url_secure(url);
    JS_SetPropertyStr(
        ctx, glob, "showOpenFilePicker",
        JS_NewCFunction(ctx, fa_show_open,
                        "showOpenFilePicker", 1));
    JS_SetPropertyStr(
        ctx, glob, "showSaveFilePicker",
        JS_NewCFunction(ctx, fa_show_save,
                        "showSaveFilePicker", 1));
    JS_SetPropertyStr(
        ctx, glob, "showDirectoryPicker",
        JS_NewCFunction(ctx, fa_show_dir,
                        "showDirectoryPicker", 1));
    JS_SetPropertyStr(
        ctx, glob, "DataTransfer",
        JS_NewCFunction2(ctx, (JSCFunction *)fa_dt_ctor,
                         "DataTransfer", 0,
                         JS_CFUNC_constructor, 0));
    JS_SetPropertyStr(
        ctx, glob, "DragEvent",
        JS_NewCFunction2(ctx,
                         (JSCFunction *)fa_dragevent_ctor,
                         "DragEvent", 2,
                         JS_CFUNC_constructor, 0));
}

/* ---------- location / document ---------- */
static JSValue js_loc_get(JSContext *ctx, JSValueConst this_val)
{
    const char *u;
    (void)this_val;
    /* NAV-S1: same-document commits move the URL ahead
       of the loaded document */
    u = nav_current_url();
    return JS_NewString(ctx, u ? u : g_js_url);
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

/* SW-S1 + ORIGIN-S1: location parts parsed live
   from the page URL, canonical form: scheme/host
   lowercased, userinfo stripped, default port
   stripped from host/port/origin, origin is the
   serialized origin ("null" for opaque schemes -
   data:/file:/about: - blob: carries its creator).
   magic: 0 protocol 1 host 2 hostname 3 pathname
   4 search 5 origin 6 port 7 hash */
static JSValue js_loc_part_get(JSContext *ctx,
                               JSValueConst this_val,
                               int magic)
{
    const char *u = nav_current_url(), *p, *auth, *path;
    char buf[JS_URL_MAX];
    int n, i;
    (void)this_val;
    if (!u)
        u = g_js_url;
    if (magic == 5) { /* origin */
        /* the effective origin (document.domain
           relaxation included) for the loaded
           document; a same-document URL move does
           not change it */
        char org[320];
        iframe_page_origin(org, (int)sizeof org);
        if (strcmp(org, "null") != 0 ||
            strncmp(u, "http", 4) != 0)
            return JS_NewString(ctx, org);
        cors_origin_of(u, org, (int)sizeof org);
        return JS_NewString(ctx, org);
    }
    if (magic == 7) { /* hash */
        const char *h = strchr(u, '#');
        return JS_NewString(ctx, h ? h : "");
    }
    p = strstr(u, "://");
    if (!p) {
        if (magic == 0) {
            const char *c = strchr(u, ':');
            if (c && c - u < 30) {
                n = (int)(c - u);
                for (i = 0; i < n; i++)
                    buf[i] = (char)cors_lower(
                        (unsigned char)u[i]);
                buf[n] = ':';
                buf[n + 1] = 0;
                return JS_NewString(ctx, buf);
            }
        }
        if (magic == 3)
            return JS_NewString(ctx, u);
        return JS_NewString(ctx, "");
    }
    auth = p + 3;
    path = auth;
    while (*path && *path != '/' && *path != '?' &&
           *path != '#')
        path++;
    /* strip userinfo */
    {
        const char *at = 0, *q;
        for (q = auth; q < path; q++)
            if (*q == '@')
                at = q;
        if (at)
            auth = at + 1;
    }
    if (magic == 0) { /* protocol */
        n = (int)(p - u);
        if (n > 30)
            n = 30;
        for (i = 0; i < n; i++)
            buf[i] = (char)cors_lower(
                (unsigned char)u[i]);
        buf[n] = ':';
        buf[n + 1] = 0;
        return JS_NewString(ctx, buf);
    }
    if (magic == 1 || magic == 2 || magic == 6) {
        const char *colon = 0, *q;
        int bracket = auth[0] == '[';
        int is_https = (p - u == 5);
        for (q = auth; q < path; q++) {
            if (bracket) {
                if (*q == ']')
                    bracket = 0;
            } else if (*q == ':')
                colon = q;
        }
        /* default port reads as "" */
        if (colon) {
            int port = atoi(colon + 1);
            if (port == (is_https ? 443 : 80) &&
                (p - u == 4 || is_https))
                colon = 0;
        }
        if (magic == 6) {
            if (!colon)
                return JS_NewString(ctx, "");
            n = (int)(path - (colon + 1));
            if (n >= JS_URL_MAX)
                n = JS_URL_MAX - 1;
            memcpy(buf, colon + 1, (size_t)n);
            buf[n] = 0;
            return JS_NewString(ctx, buf);
        }
        {
            const char *end = magic == 1
                                  ? (colon ? path
                                           : (strchr(auth, ':') &&
                                                      auth[0] != '['
                                                  ? strchr(auth, ':')
                                                  : path))
                                  : (colon ? colon
                                           : (auth[0] == '['
                                                  ? path
                                                  : (strchr(auth, ':')
                                                         ? strchr(auth, ':')
                                                         : path)));
            /* host with a default port: cut at the
               port colon even though colon was
               cleared above */
            if (magic == 1 && !colon && auth[0] != '[') {
                const char *c2 = 0;
                for (q = auth; q < path; q++)
                    if (*q == ':')
                        c2 = q;
                if (c2 && atoi(c2 + 1) ==
                              (is_https ? 443 : 80))
                    end = c2;
                else
                    end = path;
            }
            if (magic == 1 && !colon && auth[0] == '[') {
                const char *rb = strchr(auth, ']');
                if (rb && rb + 1 < path &&
                    rb[1] == ':' &&
                    atoi(rb + 2) ==
                        (is_https ? 443 : 80))
                    end = rb + 1;
                else
                    end = path;
            }
            if (magic == 2 && auth[0] == '[') {
                const char *rb = strchr(auth, ']');
                end = rb ? rb + 1 : path;
            }
            n = (int)(end - auth);
            if (n >= JS_URL_MAX)
                n = JS_URL_MAX - 1;
            for (i = 0; i < n; i++)
                buf[i] = (char)cors_lower(
                    (unsigned char)auth[i]);
            buf[n] = 0;
            return JS_NewString(ctx, buf);
        }
    }
    if (magic == 3) { /* pathname */
        const char *e = path;
        if (*path != '/')
            return JS_NewString(ctx, "/");
        while (*e && *e != '?' && *e != '#')
            e++;
        n = (int)(e - path);
        if (n >= JS_URL_MAX)
            n = JS_URL_MAX - 1;
        memcpy(buf, path, (size_t)n);
        buf[n] = 0;
        return JS_NewString(ctx, buf);
    }
    /* search */
    {
        const char *q = strchr(u, '?');
        const char *e;
        if (!q)
            return JS_NewString(ctx, "");
        e = q;
        while (*e && *e != '#')
            e++;
        n = (int)(e - q);
        if (n >= JS_URL_MAX)
            n = JS_URL_MAX - 1;
        memcpy(buf, q, (size_t)n);
        buf[n] = 0;
        return JS_NewString(ctx, buf);
    }
}
/* ORIGIN-S1: window.origin / document.domain /
   document.cookie / document.URL */
static JSValue js_win_origin_get(JSContext *ctx,
                                 JSValueConst this_val)
{
    char org[320];
    (void)this_val;
    iframe_page_origin(org, (int)sizeof org);
    return JS_NewString(ctx, org);
}
static JSValue js_doc_domain_get(JSContext *ctx,
                                 JSValueConst this_val)
{
    (void)this_val;
    return JS_NewString(ctx,
                        iframe_page_domain_get());
}
static JSValue js_doc_domain_set(JSContext *ctx,
                                 JSValueConst this_val,
                                 JSValueConst arg)
{
    const char *v = JS_ToCString(ctx, arg);
    int rc;
    (void)this_val;
    rc = v ? iframe_page_domain_set(v) : -1;
    JS_FreeCString(ctx, v);
    if (rc != 0) {
        JSValue e = JS_NewError(ctx);
        JS_SetPropertyStr(ctx, e, "name",
                          JS_NewString(ctx,
                                       "SecurityError"));
        JS_SetPropertyStr(
            ctx, e, "message",
            JS_NewString(
                ctx,
                "Failed to set the 'domain' property "
                "on 'Document': the value is not a "
                "suffix of the current domain."));
        return JS_Throw(ctx, e);
    }
    return JS_UNDEFINED;
}
static JSValue js_doc_cookie_get(JSContext *ctx,
                                 JSValueConst this_val)
{
    char buf[2048], org[320];
    (void)this_val;
    iframe_page_origin(org, (int)sizeof org);
    if (strcmp(org, "null") == 0)
        return JS_NewString(ctx, "");
    js_host_cookie_get(g_js_url, buf, (int)sizeof buf);
    return JS_NewString(ctx, buf);
}
static JSValue js_doc_cookie_set(JSContext *ctx,
                                 JSValueConst this_val,
                                 JSValueConst arg)
{
    const char *v = JS_ToCString(ctx, arg);
    char org[320];
    (void)this_val;
    iframe_page_origin(org, (int)sizeof org);
    if (v && strcmp(org, "null") != 0)
        js_host_cookie_set(g_js_url, v);
    JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}
static JSValue js_doc_url_get(JSContext *ctx,
                              JSValueConst this_val)
{
    const char *u;
    (void)this_val;
    u = nav_current_url();
    return JS_NewString(ctx, u ? u : g_js_url);
}

static JSValue js_doc_title_get(JSContext *ctx, JSValueConst this_val)
{
    (void)this_val;
    return JS_NewString(ctx, g_js_title);
}
/* FETCHMETA-S1: document.referrer - the referrer
   actually sent for this navigation, policy-trimmed */
static JSValue js_doc_referrer_get(JSContext *ctx,
                                   JSValueConst this_val)
{
    (void)this_val;
    return JS_NewString(ctx, fm_document_referrer());
}
/* TT-S1: document.write/writeln - TrustedHTML sinks.
   Subset semantics (stated): the parsed markup is
   appended at the end of <body>; there is no
   parser-insertion point in this engine. */
static JSValue js_doc_write(JSContext *ctx,
                            JSValueConst t, int argc,
                            JSValueConst *argv,
                            int magic)
{
    int i, out[1], body;
    (void)t;
    body = dom_query_all("body", 0, out, 1) > 0
               ? out[0] : -1;
    for (i = 0; i < argc; i++) {
        JSValue unwrapped = tt_unwrap_html(
            ctx, argv[i], "Document write");
        const char *html;
        if (JS_IsException(unwrapped))
            return unwrapped;
        html = JS_ToCString(ctx, unwrapped);
        if (body >= 0 && html)
            dom_insert_adjacent(body, "beforeend", html);
        JS_FreeCString(ctx, html);
        JS_FreeValue(ctx, unwrapped);
    }
    if (magic && body >= 0)
        dom_insert_adjacent(body, "beforeend", "\n");
    return JS_UNDEFINED;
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
/* OBSERVER-S1: window scroll faces (instant scroll;
   behavior:"smooth" is accepted and applied instantly,
   stated) */
static JSValue js_win_sy(JSContext *ctx,
                         JSValueConst this_val)
{
    (void)this_val;
    return JS_NewInt32(ctx, dom_host_scroll_y());
}
static JSValue js_win_sx(JSContext *ctx,
                         JSValueConst this_val)
{
    (void)this_val;
    return JS_NewInt32(ctx, 0);
}
static JSValue js_win_scroll_to(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    double y = 0;
    (void)this_val;
    if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[0],
                                      "top");
        JS_ToFloat64(ctx, &y, v);
        JS_FreeValue(ctx, v);
    } else if (argc >= 2) {
        JS_ToFloat64(ctx, &y, argv[1]);
    }
    dom_host_scroll_to((int)y);
    return JS_UNDEFINED;
}
static JSValue js_win_scroll_by(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    double y = 0;
    (void)this_val;
    if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[0],
                                      "top");
        JS_ToFloat64(ctx, &y, v);
        JS_FreeValue(ctx, v);
    } else if (argc >= 2) {
        JS_ToFloat64(ctx, &y, argv[1]);
    }
    dom_host_scroll_to(dom_host_scroll_y() + (int)y);
    return JS_UNDEFINED;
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
    {
        static const char *parts[8] = {
            "protocol", "host", "hostname", "pathname",
            "search", "origin", "port", "hash"};
        int pi;
        for (pi = 0; pi < 8; pi++) {
            at = JS_NewAtom(ctx, parts[pi]);
            JS_DefinePropertyGetSet(
                ctx, loc, at,
                JS_NewCFunctionMagic(
                    ctx, (JSCFunction *)js_loc_part_get,
                    "get", 0, JS_CFUNC_getter_magic, pi),
                JS_UNDEFINED,
                JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
            JS_FreeAtom(ctx, at);
        }
    }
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
    at = JS_NewAtom(ctx, "referrer");
    JS_DefinePropertyGetSet(ctx, doc, at,
                            JS_NewCFunction2(ctx,
                                             (JSCFunction *)js_doc_referrer_get,
                                             "get referrer", 0,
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
    /* ANIMAPI-S1 */
    JS_SetPropertyStr(ctx, doc, "getAnimations",
                      JS_NewCFunction2(
                          ctx, js_doc_get_animations,
                          "getAnimations", 0,
                          JS_CFUNC_generic, 0));
    JS_SetPropertyStr(ctx, doc, "createElement",
                      JS_NewCFunction2(ctx, js_doc_create,
                                       "createElement", 1,
                                       JS_CFUNC_generic, 0));
    /* MEDIA-S3: document fullscreen / PiP surface */
    JS_SetPropertyStr(
        ctx, doc, "addEventListener",
        JS_NewCFunction2(ctx, js_doc_add_listener,
                         "addEventListener", 2,
                         JS_CFUNC_generic, 0));
    JS_SetPropertyStr(
        ctx, doc, "exitFullscreen",
        JS_NewCFunction2(ctx, js_doc_exit_fullscreen,
                         "exitFullscreen", 0,
                         JS_CFUNC_generic, 0));
    JS_SetPropertyStr(
        ctx, doc, "exitPictureInPicture",
        JS_NewCFunction2(ctx, js_doc_exit_pip,
                         "exitPictureInPicture", 0,
                         JS_CFUNC_generic, 0));
    at = JS_NewAtom(ctx, "fullscreenElement");
    JS_DefinePropertyGetSet(
        ctx, doc, at,
        JS_NewCFunction2(
            ctx, (JSCFunction *)js_doc_fs_element_get,
            "get fullscreenElement", 0,
            JS_CFUNC_getter, 0),
        JS_UNDEFINED,
        JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
    at = JS_NewAtom(ctx, "fullscreenEnabled");
    JS_DefinePropertyGetSet(
        ctx, doc, at,
        JS_NewCFunction2(
            ctx, (JSCFunction *)js_doc_fs_enabled_get,
            "get fullscreenEnabled", 0,
            JS_CFUNC_getter, 0),
        JS_UNDEFINED,
        JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
    at = JS_NewAtom(ctx, "pictureInPictureElement");
    JS_DefinePropertyGetSet(
        ctx, doc, at,
        JS_NewCFunction2(
            ctx, (JSCFunction *)js_doc_pip_element_get,
            "get pictureInPictureElement", 0,
            JS_CFUNC_getter, 0),
        JS_UNDEFINED,
        JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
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
    /* A11Y-S1: document.activeElement / hasFocus */
    at = JS_NewAtom(ctx, "activeElement");
    JS_DefinePropertyGetSet(
        ctx, doc, at,
        JS_NewCFunction2(ctx,
                         (JSCFunction *)
                             js_doc_active_element_get,
                         "get activeElement", 0,
                         JS_CFUNC_getter, 0),
        JS_UNDEFINED,
        JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
    /* TT-S1: document.write/writeln */
    JS_SetPropertyStr(
        ctx, doc, "write",
        JS_NewCFunctionMagic(ctx, js_doc_write, "write",
                             1, JS_CFUNC_generic_magic,
                             0));
    JS_SetPropertyStr(
        ctx, doc, "writeln",
        JS_NewCFunctionMagic(ctx, js_doc_write,
                             "writeln", 1,
                             JS_CFUNC_generic_magic, 1));
    JS_SetPropertyStr(ctx, doc, "hasFocus",
                      JS_NewCFunction2(
                          ctx, js_doc_has_focus,
                          "hasFocus", 0,
                          JS_CFUNC_generic, 0));
    /* ORIGIN-S1: document.domain / cookie / URL */
    {
        static const struct {
            const char *name;
            void *get;
            void *set;
        } doc_props[] = {
            { "domain", (void *)js_doc_domain_get,
              (void *)js_doc_domain_set },
            { "cookie", (void *)js_doc_cookie_get,
              (void *)js_doc_cookie_set },
            { "URL", (void *)js_doc_url_get, 0 },
            { "documentURI", (void *)js_doc_url_get, 0 },
        };
        int di;
        for (di = 0; di < 4; di++) {
            at = JS_NewAtom(ctx, doc_props[di].name);
            JS_DefinePropertyGetSet(
                ctx, doc, at,
                JS_NewCFunction2(
                    ctx,
                    (JSCFunction *)doc_props[di].get,
                    "get", 0, JS_CFUNC_getter, 0),
                doc_props[di].set
                    ? JS_NewCFunction2(
                          ctx,
                          (JSCFunction *)
                              doc_props[di].set,
                          "set", 1, JS_CFUNC_setter, 0)
                    : JS_UNDEFINED,
                JS_PROP_CONFIGURABLE |
                    JS_PROP_ENUMERABLE);
            JS_FreeAtom(ctx, at);
        }
    }
    JS_SetPropertyStr(ctx, glob, "document", doc);
    /* ORIGIN-S1: window.origin (self.origin is the
       same object) */
    at = JS_NewAtom(ctx, "origin");
    JS_DefinePropertyGetSet(
        ctx, glob, at,
        JS_NewCFunction2(ctx,
                         (JSCFunction *)
                             js_win_origin_get,
                         "get origin", 0,
                         JS_CFUNC_getter, 0),
        JS_UNDEFINED,
        JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);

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
        /* SRI-S1: navigator.userAgentData (secure
           context only, inside the installer) */
        sri_install_uadata(ctx, nav, g_js_url);
        JS_SetPropertyStr(ctx, glob, "navigator",
                          JS_DupValue(ctx, nav));
        /* SW-S1: navigator.serviceWorker + caches */
        js_sw_install_globals(ctx, glob, nav);
        /* RTC-S1: RTCPeerConnection + data channels */
        rtc_install(ctx, glob);
        /* H3-S1: WebTransport */
        h3_install(ctx, glob);
        /* WAUDIO-S1: Web Audio API subset */
        waudio_install(ctx, glob);
        /* ANIMAPI-S1: Animation/KeyframeEffect +
           document.timeline */
        anim_install(ctx, glob);
        /* OPFS-S1: navigator.storage + File */
        opfs_install(ctx, glob, nav);
        /* WORKER-S1: Worker/SharedWorker/MessageChannel */
        worker_install(ctx, g_rt, glob, g_js_url);
        /* HOUDINI-S1: CSS namespace + Typed OM */
        houdini_install(ctx, glob, g_js_url);
        /* CODECS-S1: WebCodecs decoders/frames */
        codecs_install(ctx, glob);
        /* XR-S1: navigator.xr (inline only) */
        xr_install(ctx, g_rt, glob, nav);
        /* DEVICE-S1: geolocation/battery/vibrate/
           orientation/motion/screen-orientation/
           wake-lock/connection/permissions */
        device_install(ctx, g_rt, glob, nav, g_js_url);
        /* PWA-S1: beforeinstallprompt/appinstalled/
           matchMedia (wraps window addEventListener,
           chaining to the device registry) */
        pwa_install(ctx, glob);
        /* NOTIF-S1: Notification constructor/permission */
        notif_install(ctx, g_rt, glob, g_js_url);
        /* CLIP-S1: navigator.clipboard/share/canShare,
           ClipboardItem, document.execCommand subset */
        clip_install(ctx, g_rt, glob, nav, g_js_url);
        /* CRED-S1: navigator.credentials +
           PasswordCredential/PublicKeyCredential */
        cred_install(ctx, g_rt, glob, nav, g_js_url);
        /* PAY-S1: PaymentRequest/PaymentResponse */
        pay_install(ctx, g_rt, glob, nav, g_js_url);
        /* WEBUSB-S1: navigator.usb/bluetooth + NDEFReader */
        webusb_install(ctx, g_rt, glob, nav, g_js_url);
        /* MSESSION-S1: navigator.mediaSession +
           documentPictureInPicture */
        msession_install(ctx, g_rt, glob, nav, g_js_url);
        /* SPEECH-S1: speechSynthesis + SpeechRecognition */
        speech_install(ctx, g_rt, glob, nav, g_js_url);
        /* FILEAPI-S1: file pickers + drag and drop */
        fa_install(ctx, glob, g_js_url);
        /* MIDI-S1: navigator.requestMIDIAccess +
           getGamepads (wraps window listeners last,
           chaining to the previous registry) */
        midi_install(ctx, g_rt, glob, nav, g_js_url);
        /* SERIAL-S1: navigator.serial + navigator.hid */
        serial_install(ctx, g_rt, glob, nav, g_js_url);
        /* RECORD-S1: navigator.mediaDevices +
           MediaStream/MediaRecorder */
        record_install(ctx, g_rt, glob, nav, g_js_url);
        /* BGSYNC-S1: navigator.setAppBadge/clearAppBadge */
        bgsync_install(ctx, g_rt, glob, nav, g_js_url);
        /* INTL-S1: Intl (zh-CN/en-US subset) */
        intl_install(ctx);
        /* SENSOR-S1: Generic Sensor API (simulated) */
        sensor_install(ctx, g_rt, glob, g_js_url);
        /* CRYPTO-S1: WebCrypto (lazy subtle) */
        crypto_install(ctx, g_js_url);
        /* TEMPORAL-S1: Temporal (lazy) */
        temporal_install(ctx);
        /* NAV-S1: navigation/history + view transitions
           (installs last: its window listener wrap chains
           over every earlier registry) */
        nav_install(ctx, g_rt, glob, g_js_url);
        /* SHADOW-S1: customElements + HTMLElement +
           declarative shadow scan (before page
           scripts run) */
        shadow_install(ctx, g_rt, glob);
        /* OBSERVER-S1: Intersection/Resize/Mutation
           Observer + DOMRect */
        observer_install(ctx, g_rt, glob);
        /* PERF-S1: Performance API (replaces the midi.c
           performance stub; origin = navigation start) */
        perf_install(ctx, g_rt, glob, g_js_url);
        /* A11Y-S1: ARIA reflection lives on the element
           prototype; this wraps matchMedia for live
           change events (after PWA-S1 installed it) */
        a11y_install(ctx, glob);
        /* INPUT-S1: Pointer/Touch/Mouse/Wheel events */
        input_install(ctx, glob, nav);
        /* SEL-S1: Selection/Range + editing (extends
           CLIP-S1 execCommand; after clip_install) */
        sel_install(ctx, g_rt, glob, g_js_url);
        /* URLPAT-S1: URLPattern + URLSearchParams
           (lazy; also upgrades the URL stub) */
        urlpat_install(ctx);
        /* IFRAME-S1: iframe + postMessage; scans the DOM
           and loads subdocuments synchronously so parent
           scripts see contentDocument; chains the window
           addEventListener for message */
        iframe_install(ctx, g_rt, glob, g_js_url);
        /* CSP-S1: SecurityPolicyViolationEvent +
           eval/Function gate on policy pages */
        csp_install(ctx, g_rt, glob, g_js_url);
        /* TT-S1: Trusted Types + Sanitizer (after CSP:
           eval/Function/timer wrappers chain over the
           CSP gate; require-trusted-types-for state
           comes from the parsed policy) */
        tt_install(ctx, g_rt, glob, g_js_url);
        /* COOPCOEP-S1: crossOriginIsolated truth,
           SAB exposure gate, window.open proxy */
        coop_install(ctx, g_rt, glob, g_js_url);
        /* PERMPOL-S1: document.permissionsPolicy */
        pp_install(ctx, g_rt, glob, g_js_url);
        /* WEBGPU-S1: navigator.gpu + GPU*Usage constants */
        JS_SetPropertyStr(ctx, nav, "gpu",
                          webgpu_make_gpu(ctx));
        webgpu_install_constants(ctx, glob);
        JS_FreeValue(ctx, nav);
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
    /* OBSERVER-S1: window scroll faces */
    {
        static const char *names[4] = {
            "scrollY", "pageYOffset", "scrollX",
            "pageXOffset"
        };
        int i;
        for (i = 0; i < 4; i++) {
            at = JS_NewAtom(ctx, names[i]);
            JS_DefinePropertyGetSet(
                ctx, glob, at,
                JS_NewCFunction2(
                    ctx,
                    (JSCFunction *)(i < 2 ? js_win_sy
                                          : js_win_sx),
                    "get scroll", 0, JS_CFUNC_getter, 0),
                JS_NewCFunction2(
                    ctx, (JSCFunction *)js_noop_set,
                    "set scroll", 1, JS_CFUNC_setter, 0),
                JS_PROP_CONFIGURABLE |
                    JS_PROP_ENUMERABLE);
            JS_FreeAtom(ctx, at);
        }
    }
    JS_SetPropertyStr(ctx, glob, "scrollTo",
                      JS_NewCFunction2(ctx,
                                       js_win_scroll_to,
                                       "scrollTo", 2,
                                       JS_CFUNC_generic,
                                       0));
    JS_SetPropertyStr(ctx, glob, "scrollBy",
                      JS_NewCFunction2(ctx,
                                       js_win_scroll_by,
                                       "scrollBy", 2,
                                       JS_CFUNC_generic,
                                       0));
    JS_SetPropertyStr(ctx, glob, "scroll",
                      JS_NewCFunction2(ctx,
                                       js_win_scroll_to,
                                       "scroll", 2,
                                       JS_CFUNC_generic,
                                       0));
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
    /* FETCH-S1: the shared value classes */
    JS_SetPropertyStr(ctx, glob, "Headers",
                      JS_NewCFunction2(ctx, js_hdr_ctor,
                                       "Headers", 1,
                                       JS_CFUNC_constructor,
                                       0));
    JS_SetPropertyStr(ctx, glob, "FormData",
                      JS_NewCFunction2(ctx, js_fd_ctor,
                                       "FormData", 0,
                                       JS_CFUNC_constructor,
                                       0));
    /* FETCH-S2: Request + ReadableStream (the stream
       constructor itself is not implemented - bodies
       come from fetch/Request - but the class and its
       prototype are real, so instanceof works) */
    {
        JSValue ctor = JS_NewCFunction2(
            ctx, js_req_ctor, "Request", 2,
            JS_CFUNC_constructor, 0);
        JSValue proto =
            JS_GetClassProto(ctx, g_req_class_id);
        JS_SetPropertyStr(ctx, ctor, "prototype", proto);
        JS_SetPropertyStr(ctx, glob, "Request", ctor);
    }
    {
        JSValue ctor = JS_NewCFunction2(
            ctx, js_stream_ctor, "ReadableStream", 0,
            JS_CFUNC_constructor, 0);
        JSValue proto =
            JS_GetClassProto(ctx, g_stream_class_id);
        JS_SetPropertyStr(ctx, ctor, "prototype", proto);
        JS_SetPropertyStr(ctx, glob, "ReadableStream",
                          ctor);
    }
    /* STREAM-S1: Streams API (lazy; must install after
       the native ReadableStream global above so the
       bootstrap can capture it and share the body-stream
       prototype) */
    stream_install(ctx);
    JS_SetPropertyStr(ctx, glob, "AbortController",
                      JS_NewCFunction2(ctx, js_abortctrl_ctor,
                                       "AbortController", 0,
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


/* ---------- SW-S1: service worker + caches (page side) --
   navigator.serviceWorker and window.caches over the
   sw.c engine. Registration/update/message calls are
   synchronous into the worker realm (stated subset in
   sw.c); the promises returned are already settled.
   Worker/registration objects keep identity per page
   (cached wrappers); statechange/updatefound/
   controllerchange events queue in sw.c transitions and
   are delivered here on the page stack (after the call
   that caused them, and on every jsf pump pass).
   postMessage data crosses as JSON (structured-clone
   subset, stated). Push/sync are absent. */
extern int sw_register_c(const char *page_url,
                         const char *script_in,
                         const char *scope_in, int *out_reg,
                         char *err, int errcap);
extern int sw_update_c(int ri, char *err, int errcap);
extern int sw_unregister_c(int ri);
extern int sw_post_message_c(int wi, const char *json);
extern int sw_reg_nth_c(int nth);
extern int sw_reg_info_c(int ri, char *scope, int scap,
                         int *active, int *waiting,
                         int *installing);
extern int sw_worker_info_c(int wi, char *script_url, int cap,
                            char *state, int scap);
extern int sw_find_reg_for_url_c(const char *url);
extern int sw_controller_c(const char *page_url,
                           char *script_url, int cap);
extern int sw_page_controlled_c(const char *page_url);
extern int sw_page_fetch_c(const char *page_url,
                           const char *url,
                           const char *method,
                           const char *hdrtext,
                           const char *body, int blen,
                           const char *ctype,
                           const char *mode,
                           const char *fm_init, int fm_pol,
                           int fm_no_ref, int *status,
                           char **hdrs, int *hlen,
                           char **body_out, int *blen_out);
extern void sw_origin_c(const char *url, char *out, int cap);
extern int sw_cache_open_c(const char *origin,
                           const char *name);
extern int sw_cache_has_c(const char *origin,
                          const char *name);
extern int sw_cache_delete_c(const char *origin,
                             const char *name);
extern int sw_cache_names_c(const char *origin,
                            char names[][128], int max);
extern int sw_cache_match_c(int ci, const char *origin,
                            const char *url,
                            int ignore_search, int *status,
                            char **hdrs, int *hlen,
                            char **body, int *blen,
                            char *matched_url, int mcap);
extern int sw_cache_put_c(int ci, const char *url, int status,
                          const char *hdrs, int hlen,
                          const char *body, int blen);
extern int sw_cache_add_c(int ci, const char *url,
                          const char *csp_realm_url);
extern int sw_cache_delete_entry_c(int ci, const char *url,
                                   int ignore_search);
extern int sw_cache_keys_c(int ci, char urls[][512], int max);

static JSClassID g_swreg_class_id, g_swworker_class_id,
    g_swcache_class_id, g_swcaches_class_id;
static JSValue g_sw_reg_obj[4];
static int g_sw_reg_filled[4];
static JSValue g_sw_worker_obj[8];
static int g_sw_worker_filled[8];
static JSValue g_sw_container_obj;
static int g_sw_container_filled;
static JSValue g_sw_ready_promise, g_sw_ready_resolve;
static int g_sw_ready_pending;
struct js_sw_ev {
    int kind, reg, worker;
    char json[2048]; /* kind 3: SW -> page message */
};
static struct js_sw_ev g_sw_evq[32];
static int g_sw_evq_n;

void js_sw_event(int kind, int reg, int worker)
{
    if (g_sw_evq_n < 32) {
        g_sw_evq[g_sw_evq_n].kind = kind;
        g_sw_evq[g_sw_evq_n].reg = reg;
        g_sw_evq[g_sw_evq_n].worker = worker;
        g_sw_evq[g_sw_evq_n].json[0] = 0;
        g_sw_evq_n++;
    }
}
/* ORIGIN-S1: SW client.postMessage / event.source
   .postMessage lands here; delivered as a message
   event on navigator.serviceWorker */
void js_sw_page_message(const char *json)
{
    if (g_sw_evq_n < 32 && json) {
        g_sw_evq[g_sw_evq_n].kind = 3;
        g_sw_evq[g_sw_evq_n].reg = -1;
        g_sw_evq[g_sw_evq_n].worker = -1;
        js_scopy(g_sw_evq[g_sw_evq_n].json, json, 2048);
        g_sw_evq_n++;
    }
}
static JSValue js_sw_promise_resolved(JSContext *ctx,
                                      JSValue val)
{
    JSValue fns[2], prom, r;
    prom = JS_NewPromiseCapability(ctx, fns);
    r = JS_Call(ctx, fns[0], JS_UNDEFINED, 1, &val);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, val);
    JS_FreeValue(ctx, fns[0]);
    JS_FreeValue(ctx, fns[1]);
    return prom;
}
static JSValue js_sw_promise_rejected(JSContext *ctx,
                                      JSValue val)
{
    JSValue fns[2], prom, r;
    prom = JS_NewPromiseCapability(ctx, fns);
    r = JS_Call(ctx, fns[1], JS_UNDEFINED, 1, &val);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, val);
    JS_FreeValue(ctx, fns[0]);
    JS_FreeValue(ctx, fns[1]);
    return prom;
}
static JSValue js_sw_error(JSContext *ctx, const char *name,
                           const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name", JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return e;
}
static JSValue js_sw_reg_wrap(int ri)
{
    JSValue o;
    if (ri < 0 || ri >= 4)
        return JS_NULL;
    if (g_sw_reg_filled[ri])
        return JS_DupValue(g_ctx, g_sw_reg_obj[ri]);
    o = JS_NewObjectClass(g_ctx, g_swreg_class_id);
    if (JS_IsException(o))
        return o;
    JS_SetOpaque(o, (void *)(uintptr_t)(ri + 1));
    /* NOTIF-S1: showNotification/getNotifications/
       pushManager on the registration */
    notif_reg_props(g_ctx, g_rt, o, ri);
    /* BGSYNC-S1: sync/periodicSync/backgroundFetch */
    bgsync_reg_props(g_ctx, g_rt, o, ri);
    g_sw_reg_obj[ri] = JS_DupValue(g_ctx, o);
    g_sw_reg_filled[ri] = 1;
    return o;
}
static JSValue js_sw_worker_wrap(int wi)
{
    JSValue o;
    if (wi < 0 || wi >= 8)
        return JS_NULL;
    if (g_sw_worker_filled[wi])
        return JS_DupValue(g_ctx, g_sw_worker_obj[wi]);
    o = JS_NewObjectClass(g_ctx, g_swworker_class_id);
    if (JS_IsException(o))
        return o;
    JS_SetOpaque(o, (void *)(uintptr_t)(wi + 1));
    g_sw_worker_obj[wi] = JS_DupValue(g_ctx, o);
    g_sw_worker_filled[wi] = 1;
    return o;
}
static int js_sw_reg_self(JSValueConst v)
{
    void *op = JS_GetOpaque(v, g_swreg_class_id);
    return op ? (int)(uintptr_t)op - 1 : -1;
}
static int js_sw_worker_self(JSValueConst v)
{
    void *op = JS_GetOpaque(v, g_swworker_class_id);
    return op ? (int)(uintptr_t)op - 1 : -1;
}
/* listeners live in a hidden __swl {type:[fns]} prop */
static JSValue js_sw_add_listener(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    JSValue bag, arr;
    const char *type;
    int len = 0;
    JSValue lv;
    if (argc < 2 || !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    bag = JS_GetPropertyStr(ctx, t, "__swl");
    if (!JS_IsObject(bag)) {
        JS_FreeValue(ctx, bag);
        bag = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, t, "__swl",
                          JS_DupValue(ctx, bag));
    }
    arr = JS_GetPropertyStr(ctx, bag, type);
    if (!JS_IsArray(ctx, arr)) {
        JS_FreeValue(ctx, arr);
        arr = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, bag, type,
                          JS_DupValue(ctx, arr));
    }
    lv = JS_GetPropertyStr(ctx, arr, "length");
    JS_ToInt32(ctx, &len, lv);
    JS_FreeValue(ctx, lv);
    JS_SetPropertyUint32(ctx, arr, (uint32_t)len,
                         JS_DupValue(ctx, argv[1]));
    JS_FreeValue(ctx, arr);
    JS_FreeValue(ctx, bag);
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static void js_sw_fire_on(JSValue target, const char *type)
{
    JSValue bag, arr, ev, on;
    char onname[40];
    int len = 0, i;
    JSValue lv;
    if (!g_ctx || JS_IsNull(target) || JS_IsUndefined(target))
        return;
    ev = JS_NewObject(g_ctx);
    JS_SetPropertyStr(g_ctx, ev, "type",
                      JS_NewString(g_ctx, type));
    JS_SetPropertyStr(g_ctx, ev, "target",
                      JS_DupValue(g_ctx, target));
    bag = JS_GetPropertyStr(g_ctx, target, "__swl");
    if (JS_IsObject(bag)) {
        arr = JS_GetPropertyStr(g_ctx, bag, type);
        if (JS_IsArray(g_ctx, arr)) {
            lv = JS_GetPropertyStr(g_ctx, arr, "length");
            JS_ToInt32(g_ctx, &len, lv);
            JS_FreeValue(g_ctx, lv);
            for (i = 0; i < len; i++) {
                JSValue fn =
                    JS_GetPropertyUint32(g_ctx, arr,
                                         (uint32_t)i);
                if (JS_IsFunction(g_ctx, fn)) {
                    JSValue r = JS_Call(g_ctx, fn, target, 1,
                                        &ev);
                    if (JS_IsException(r))
                        js_report_exception(g_ctx);
                    JS_FreeValue(g_ctx, r);
                }
                JS_FreeValue(g_ctx, fn);
            }
        }
        JS_FreeValue(g_ctx, arr);
    }
    JS_FreeValue(g_ctx, bag);
    snprintf(onname, sizeof onname, "on%s", type);
    on = JS_GetPropertyStr(g_ctx, target, onname);
    if (JS_IsFunction(g_ctx, on)) {
        JSValue r = JS_Call(g_ctx, on, target, 1, &ev);
        if (JS_IsException(r))
            js_report_exception(g_ctx);
        JS_FreeValue(g_ctx, r);
    }
    JS_FreeValue(g_ctx, on);
    JS_FreeValue(g_ctx, ev);
}
static void js_sw_fire_message(const char *json)
{
    JSValue bag, arr, ev, data, on;
    int len = 0, i;
    JSValue lv;
    if (!g_ctx || !g_sw_container_filled)
        return;
    ev = JS_NewObject(g_ctx);
    JS_SetPropertyStr(g_ctx, ev, "type",
                      JS_NewString(g_ctx, "message"));
    data = JS_ParseJSON(g_ctx, json, strlen(json),
                        "<sw-msg>");
    if (JS_IsException(data)) {
        JSValue e = JS_GetException(g_ctx);
        JS_FreeValue(g_ctx, e);
        data = JS_NULL;
    }
    JS_SetPropertyStr(g_ctx, ev, "data", data);
    {
        char org[320];
        iframe_page_origin(org, (int)sizeof org);
        JS_SetPropertyStr(g_ctx, ev, "origin",
                          JS_NewString(g_ctx, org));
    }
    JS_SetPropertyStr(g_ctx, ev, "source", JS_NULL);
    JS_SetPropertyStr(g_ctx, ev, "target",
                      JS_DupValue(g_ctx,
                                  g_sw_container_obj));
    bag = JS_GetPropertyStr(g_ctx, g_sw_container_obj,
                            "__swl");
    if (JS_IsObject(bag)) {
        arr = JS_GetPropertyStr(g_ctx, bag, "message");
        if (JS_IsArray(g_ctx, arr)) {
            lv = JS_GetPropertyStr(g_ctx, arr, "length");
            JS_ToInt32(g_ctx, &len, lv);
            JS_FreeValue(g_ctx, lv);
            for (i = 0; i < len; i++) {
                JSValue fn =
                    JS_GetPropertyUint32(g_ctx, arr,
                                         (uint32_t)i);
                if (JS_IsFunction(g_ctx, fn)) {
                    JSValue r = JS_Call(
                        g_ctx, fn, g_sw_container_obj, 1,
                        &ev);
                    if (JS_IsException(r))
                        js_report_exception(g_ctx);
                    JS_FreeValue(g_ctx, r);
                }
                JS_FreeValue(g_ctx, fn);
            }
        }
        JS_FreeValue(g_ctx, arr);
    }
    JS_FreeValue(g_ctx, bag);
    on = JS_GetPropertyStr(g_ctx, g_sw_container_obj,
                           "onmessage");
    if (JS_IsFunction(g_ctx, on)) {
        JSValue r = JS_Call(g_ctx, on,
                            g_sw_container_obj, 1, &ev);
        if (JS_IsException(r))
            js_report_exception(g_ctx);
        JS_FreeValue(g_ctx, r);
    }
    JS_FreeValue(g_ctx, on);
    JS_FreeValue(g_ctx, ev);
}
static void js_sw_deliver_events(void)
{
    int i, n;
    struct js_sw_ev evs[32];
    if (!g_ctx)
        return;
    n = g_sw_evq_n;
    for (i = 0; i < n; i++)
        evs[i] = g_sw_evq[i];
    g_sw_evq_n = 0;
    for (i = 0; i < n; i++) {
        if (evs[i].kind == 0) {
            if (g_sw_container_filled)
                js_sw_fire_on(g_sw_container_obj,
                              "controllerchange");
        } else if (evs[i].kind == 1) {
            if (evs[i].reg >= 0 && evs[i].reg < 4 &&
                g_sw_reg_filled[evs[i].reg])
                js_sw_fire_on(g_sw_reg_obj[evs[i].reg],
                              "updatefound");
        } else if (evs[i].kind == 3) {
            js_sw_fire_message(evs[i].json);
        } else if (evs[i].kind == 2) {
            if (evs[i].worker >= 0 && evs[i].worker < 8 &&
                g_sw_worker_filled[evs[i].worker])
                js_sw_fire_on(g_sw_worker_obj[evs[i].worker],
                              "statechange");
        }
    }
    /* ready promise: resolve once an active registration
       covers this page */
    if (g_sw_ready_pending) {
        int ri = sw_find_reg_for_url_c(g_js_url);
        char scope[512];
        int active, waiting, installing;
        if (ri >= 0 &&
            sw_reg_info_c(ri, scope, (int)sizeof scope,
                          &active, &waiting,
                          &installing) == 0 &&
            active >= 0) {
            JSValue reg = js_sw_reg_wrap(ri);
            JSValue r = JS_Call(g_ctx, g_sw_ready_resolve,
                                JS_UNDEFINED, 1, &reg);
            JS_FreeValue(g_ctx, r);
            JS_FreeValue(g_ctx, reg);
            JS_FreeValue(g_ctx, g_sw_ready_resolve);
            g_sw_ready_pending = 0;
        }
    }
}
/* registration object surface */
static JSValue js_swreg_scope_get(JSContext *ctx,
                                  JSValueConst t)
{
    int ri = js_sw_reg_self(t);
    char scope[512];
    int a, w, ins;
    if (ri < 0 ||
        sw_reg_info_c(ri, scope, (int)sizeof scope, &a, &w,
                      &ins) != 0)
        return JS_NewString(ctx, "");
    return JS_NewString(ctx, scope);
}
static JSValue js_swreg_worker_get(JSContext *ctx,
                                   JSValueConst t, int magic)
{
    int ri = js_sw_reg_self(t);
    char scope[512];
    int a, w, ins, wi;
    if (ri < 0 ||
        sw_reg_info_c(ri, scope, (int)sizeof scope, &a, &w,
                      &ins) != 0)
        return JS_NULL;
    wi = magic == 0 ? a : magic == 1 ? w : ins;
    if (wi < 0)
        return JS_NULL;
    return js_sw_worker_wrap(wi);
}
static JSValue js_swreg_update(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    int ri = js_sw_reg_self(t);
    char err[256];
    (void)argc;
    (void)argv;
    if (ri < 0)
        return js_sw_promise_rejected(
            ctx, js_sw_error(ctx, "TypeError", "no reg"));
    if (sw_update_c(ri, err, (int)sizeof err) != 0) {
        js_sw_deliver_events();
        return js_sw_promise_rejected(
            ctx, js_sw_error(ctx, "TypeError", err));
    }
    js_sw_deliver_events();
    return js_sw_promise_resolved(ctx, JS_UNDEFINED);
}
static JSValue js_swreg_unregister(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    int ri = js_sw_reg_self(t);
    int r = 0;
    (void)argc;
    (void)argv;
    if (ri >= 0)
        r = sw_unregister_c(ri);
    js_sw_deliver_events();
    return js_sw_promise_resolved(ctx, JS_NewBool(ctx, r));
}
static const JSCFunctionListEntry js_swreg_proto[] = {
    JS_CGETSET_DEF("scope", js_swreg_scope_get, 0),
    JS_CGETSET_MAGIC_DEF("active", js_swreg_worker_get, 0, 0),
    JS_CGETSET_MAGIC_DEF("waiting", js_swreg_worker_get, 0, 1),
    JS_CGETSET_MAGIC_DEF("installing", js_swreg_worker_get,
                         0, 2),
    JS_CFUNC_DEF("update", 0, js_swreg_update),
    JS_CFUNC_DEF("unregister", 0, js_swreg_unregister),
    JS_CFUNC_DEF("addEventListener", 2, js_sw_add_listener),
};
/* worker object surface */
static JSValue js_swworker_url_get(JSContext *ctx,
                                   JSValueConst t)
{
    int wi = js_sw_worker_self(t);
    char url[512], state[32];
    if (wi < 0 ||
        sw_worker_info_c(wi, url, (int)sizeof url, state,
                         (int)sizeof state) != 0)
        return JS_NewString(ctx, "");
    return JS_NewString(ctx, url);
}
static JSValue js_swworker_state_get(JSContext *ctx,
                                     JSValueConst t)
{
    int wi = js_sw_worker_self(t);
    char url[512], state[32];
    if (wi < 0 ||
        sw_worker_info_c(wi, url, (int)sizeof url, state,
                         (int)sizeof state) != 0)
        return JS_NewString(ctx, "redundant");
    return JS_NewString(ctx, state);
}
static JSValue js_swworker_postmessage(JSContext *ctx,
                                       JSValueConst t,
                                       int argc,
                                       JSValueConst *argv)
{
    int wi = js_sw_worker_self(t);
    JSValue json;
    const char *s;
    if (wi < 0 || argc < 1)
        return JS_UNDEFINED;
    json = JS_JSONStringify(ctx, argv[0], JS_UNDEFINED,
                            JS_UNDEFINED);
    s = JS_ToCString(ctx, json);
    if (s) {
        sw_post_message_c(wi, s);
        JS_FreeCString(ctx, s);
    }
    JS_FreeValue(ctx, json);
    js_sw_deliver_events();
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry js_swworker_proto[] = {
    JS_CGETSET_DEF("scriptURL", js_swworker_url_get, 0),
    JS_CGETSET_DEF("state", js_swworker_state_get, 0),
    JS_CFUNC_DEF("postMessage", 1, js_swworker_postmessage),
    JS_CFUNC_DEF("addEventListener", 2, js_sw_add_listener),
};
/* container (navigator.serviceWorker) surface */
static JSValue js_swcont_register(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    const char *script, *scope = 0;
    char scope_buf[512];
    char err[256];
    int ri = -1;
    (void)t;
    if (argc < 1)
        return js_sw_promise_rejected(
            ctx, js_sw_error(ctx, "TypeError",
                             "register needs script URL"));
    script = JS_ToCString(ctx, argv[0]);
    if (!script)
        return JS_EXCEPTION;
    scope_buf[0] = 0;
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue sv = JS_GetPropertyStr(ctx, argv[1], "scope");
        if (JS_IsString(sv)) {
            const char *ss = JS_ToCString(ctx, sv);
            if (ss) {
                js_scopy(scope_buf, ss, (int)sizeof scope_buf);
                scope = scope_buf;
                JS_FreeCString(ctx, ss);
            }
        }
        JS_FreeValue(ctx, sv);
    }
    err[0] = 0;
    /* CSP-S1: worker-src gates service-worker scripts */
    {
        char resolved[512];
        if (js_host_resolve(script, resolved,
                            (int)sizeof resolved) == 0 &&
            !csp_allow_url(CSPD_WORKER_JS, resolved)) {
            JS_FreeCString(ctx, script);
            return js_sw_promise_rejected(
                ctx, js_sw_error(
                         ctx, "SecurityError",
                         "service worker blocked by "
                         "Content Security Policy"));
        }
    }
    if (sw_register_c(g_js_url, script, scope, &ri, err,
                      (int)sizeof err) != 0) {
        const char *name = "TypeError";
        if (strstr(err, "secure") ||
            strstr(err, "same-origin") ||
            strstr(err, "scope"))
            name = "SecurityError";
        JS_FreeCString(ctx, script);
        js_sw_deliver_events();
        return js_sw_promise_rejected(
            ctx, js_sw_error(ctx, name, err));
    }
    JS_FreeCString(ctx, script);
    js_sw_deliver_events();
    return js_sw_promise_resolved(ctx, js_sw_reg_wrap(ri));
}
static JSValue js_swcont_getreg(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    char url[512];
    int ri;
    (void)t;
    js_scopy(url, g_js_url, (int)sizeof url);
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *u = JS_ToCString(ctx, argv[0]);
        if (u) {
            char resolved[512];
            if (js_host_resolve(u, resolved,
                                (int)sizeof resolved) == 0)
                js_scopy(url, resolved, (int)sizeof url);
            JS_FreeCString(ctx, u);
        }
    }
    ri = sw_find_reg_for_url_c(url);
    if (ri < 0)
        return js_sw_promise_resolved(ctx, JS_UNDEFINED);
    return js_sw_promise_resolved(ctx, js_sw_reg_wrap(ri));
}
static JSValue js_swcont_getregs(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    JSValue arr = JS_NewArray(ctx);
    char page_origin[320];
    int nth, out = 0;
    (void)t;
    (void)argc;
    (void)argv;
    sw_origin_c(g_js_url, page_origin, 320);
    for (nth = 0;; nth++) {
        int ri = sw_reg_nth_c(nth);
        char scope[512], origin[320];
        int a, w, ins;
        if (ri < 0)
            break;
        if (sw_reg_info_c(ri, scope, (int)sizeof scope, &a,
                          &w, &ins) != 0)
            continue;
        sw_origin_c(scope, origin, 320);
        if (strcmp(origin, page_origin) != 0)
            continue;
        JS_SetPropertyUint32(ctx, arr, (uint32_t)out++,
                             js_sw_reg_wrap(ri));
    }
    return js_sw_promise_resolved(ctx, arr);
}
static JSValue js_swcont_controller_get(JSContext *ctx,
                                        JSValueConst t)
{
    int wi;
    (void)t;
    wi = sw_controller_c(g_js_url, 0, 0);
    if (wi < 0)
        return JS_NULL;
    return js_sw_worker_wrap(wi);
}
static JSValue js_swcont_ready_get(JSContext *ctx,
                                   JSValueConst t)
{
    int ri;
    char scope[512];
    int a, w, ins;
    (void)t;
    ri = sw_find_reg_for_url_c(g_js_url);
    if (ri >= 0 &&
        sw_reg_info_c(ri, scope, (int)sizeof scope, &a, &w,
                      &ins) == 0 &&
        a >= 0)
        return js_sw_promise_resolved(ctx,
                                      js_sw_reg_wrap(ri));
    if (!g_sw_ready_pending) {
        JSValue fns[2];
        g_sw_ready_promise = JS_NewPromiseCapability(ctx, fns);
        g_sw_ready_resolve = fns[0];
        JS_FreeValue(ctx, fns[1]);
        g_sw_ready_pending = 1;
    }
    return JS_DupValue(ctx, g_sw_ready_promise);
}
static const JSCFunctionListEntry js_swcont_proto[] = {
    JS_CFUNC_DEF("register", 1, js_swcont_register),
    JS_CFUNC_DEF("getRegistration", 0, js_swcont_getreg),
    JS_CFUNC_DEF("getRegistrations", 0, js_swcont_getregs),
    JS_CGETSET_DEF("controller", js_swcont_controller_get, 0),
    JS_CGETSET_DEF("ready", js_swcont_ready_get, 0),
    JS_CFUNC_DEF("addEventListener", 2, js_sw_add_listener),
};
/* page caches surface */
struct js_swcache_obj {
    int ci;
    char origin[320];
};
static struct js_swcache_obj *js_swcache_self(JSValueConst v)
{
    return (struct js_swcache_obj *)JS_GetOpaque(
        v, g_swcache_class_id);
}
static char *js_swcaches_origin(JSValueConst v)
{
    return (char *)JS_GetOpaque(v, g_swcaches_class_id);
}
static void js_swcache_finalizer(JSRuntime *rt, JSValue val)
{
    void *p = JS_GetOpaque(val, g_swcache_class_id);
    (void)rt;
    if (p)
        free(p);
}
static void js_swcaches_finalizer(JSRuntime *rt, JSValue val)
{
    void *p = JS_GetOpaque(val, g_swcaches_class_id);
    (void)rt;
    if (p)
        free(p);
}
static JSValue js_swcache_wrap(JSContext *ctx, int ci,
                               const char *origin)
{
    struct js_swcache_obj *o =
        (struct js_swcache_obj *)calloc(1, sizeof *o);
    JSValue v;
    if (!o)
        return JS_ThrowOutOfMemory(ctx);
    o->ci = ci;
    js_scopy(o->origin, origin, 320);
    v = JS_NewObjectClass(ctx, g_swcache_class_id);
    if (JS_IsException(v)) {
        free(o);
        return v;
    }
    JS_SetOpaque(v, o);
    return v;
}
/* request arg -> resolved url + method (page realm) */
static int js_sw_arg_url(JSContext *ctx, JSValueConst arg,
                         char *url, int cap, char *method,
                         int mcap)
{
    struct js_request *q = js_req_self(arg);
    if (q) {
        js_scopy(url, q->url, cap);
        if (method)
            js_scopy(method, q->method, mcap);
        return 0;
    }
    {
        const char *u = JS_ToCString(ctx, arg);
        int rc;
        if (!u)
            return -1;
        rc = js_host_resolve(u, url, cap);
        JS_FreeCString(ctx, u);
        if (method)
            js_scopy(method, "GET", mcap);
        return rc;
    }
}
static int js_sw_arg_ignore(JSContext *ctx, int argc,
                            JSValueConst *argv, int idx)
{
    JSValue v;
    int r;
    if (idx >= argc || !JS_IsObject(argv[idx]))
        return 0;
    v = JS_GetPropertyStr(ctx, argv[idx], "ignoreSearch");
    r = JS_ToBool(ctx, v) == 1;
    JS_FreeValue(ctx, v);
    return r;
}
/* build a page Response from cache parts via a net
   record slot (the FETCH-S2 record model) */
static JSValue js_sw_resp_from_parts(int status,
                                     const char *hdrs,
                                     int hlen,
                                     const char *body,
                                     int blen,
                                     const char *url)
{
    int i = js_net_alloc();
    struct js_net_req *r;
    if (i < 0)
        return JS_UNDEFINED;
    r = &g_net_reqs[i];
    memset(r, 0, sizeof *r);
    r->used = 1;
    r->id = g_net_seq++;
    r->kind = 0;
    r->state = 3;
    r->status = status;
    js_scopy(r->url, url, JS_NET_URL_MAX);
    js_scopy(r->method, "GET", (int)sizeof r->method);
    if (hlen > 0) {
        r->hdrs = (char *)malloc((size_t)hlen + 1);
        if (r->hdrs) {
            memcpy(r->hdrs, hdrs, (size_t)hlen);
            r->hdrs[hlen] = 0;
            r->hdlen = hlen;
        }
    }
    r->resp = (char *)malloc((size_t)blen + 1);
    if (r->resp) {
        memcpy(r->resp, body ? body : "", (size_t)blen);
        r->resp[blen] = 0;
        r->rlen = blen;
        r->rcap = blen + 1;
    }
    r->head_done = 1;
    r->ended = 1;
    r->total = blen;
    return js_resp_wrap(i);
}
/* BGSYNC-S1: full-body Response for bgfetch
   responseReady (the page Response constructor's
   4096-byte body subset would truncate records) */
JSValue js_bgsync_response(JSContext *ctx, const char *body,
                           int blen, const char *url)
{
    static const char hdrs[] =
        "content-type: application/octet-stream\r\n";
    (void)ctx;
    return js_sw_resp_from_parts(200, hdrs,
                                 (int)sizeof hdrs - 1,
                                 body, blen, url);
}
static JSValue js_swcache_match(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    struct js_swcache_obj *o = js_swcache_self(t);
    char url[512], murl[512];
    int status, hlen, blen;
    char *hdrs = 0, *body = 0;
    if (!o || argc < 1 ||
        js_sw_arg_url(ctx, argv[0], url, (int)sizeof url, 0,
                      0) != 0)
        return js_sw_promise_rejected(
            ctx, js_sw_error(ctx, "TypeError", "bad request"));
    if (!sw_cache_match_c(o->ci, o->origin, url,
                          js_sw_arg_ignore(ctx, argc, argv,
                                           1),
                          &status, &hdrs, &hlen, &body,
                          &blen, murl, (int)sizeof murl))
        return js_sw_promise_resolved(ctx, JS_UNDEFINED);
    {
        JSValue r = js_sw_resp_from_parts(status, hdrs, hlen,
                                          body, blen, murl);
        free(hdrs);
        free(body);
        return js_sw_promise_resolved(ctx, r);
    }
}
static JSValue js_swcache_matchall(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    struct js_swcache_obj *o = js_swcache_self(t);
    JSValue arr = JS_NewArray(ctx);
    static char urls[64][512];
    int n, i, out = 0;
    char want[512];
    int have_want = 0, ignore = 0;
    if (!o)
        return js_sw_promise_resolved(ctx, arr);
    if (argc >= 1 && !JS_IsUndefined(argv[0])) {
        if (js_sw_arg_url(ctx, argv[0], want,
                          (int)sizeof want, 0, 0) == 0)
            have_want = 1;
        ignore = js_sw_arg_ignore(ctx, argc, argv, 1);
    }
    n = sw_cache_keys_c(o->ci, urls, 64);
    for (i = 0; i < n; i++) {
        int status, hlen, blen;
        char *hdrs = 0, *body = 0;
        char murl[512];
        if (have_want) {
            /* prefix compare up to '?' when ignoring */
            int k = 0, eq = 1;
            if (ignore) {
                while (urls[i][k] && want[k] &&
                       urls[i][k] != '?' && want[k] != '?') {
                    if (urls[i][k] != want[k]) {
                        eq = 0;
                        break;
                    }
                    k++;
                }
                if (eq &&
                    !((urls[i][k] == 0 || urls[i][k] == '?') &&
                      (want[k] == 0 || want[k] == '?')))
                    eq = 0;
            } else {
                eq = strcmp(urls[i], want) == 0;
            }
            if (!eq)
                continue;
        }
        if (!sw_cache_match_c(o->ci, o->origin, urls[i], 0,
                              &status, &hdrs, &hlen, &body,
                              &blen, murl,
                              (int)sizeof murl))
            continue;
        JS_SetPropertyUint32(
            ctx, arr, (uint32_t)out++,
            js_sw_resp_from_parts(status, hdrs, hlen, body,
                                  blen, murl));
        free(hdrs);
        free(body);
    }
    return js_sw_promise_resolved(ctx, arr);
}
static JSValue js_swcache_put(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    struct js_swcache_obj *o = js_swcache_self(t);
    char url[512], method[16];
    int ri, rc;
    struct js_net_req *r;
    if (!o || argc < 2 ||
        js_sw_arg_url(ctx, argv[0], url, (int)sizeof url,
                      method, (int)sizeof method) != 0)
        return js_sw_promise_rejected(
            ctx, js_sw_error(ctx, "TypeError", "bad request"));
    if (strcmp(method, "GET") != 0)
        return js_sw_promise_rejected(
            ctx, js_sw_error(ctx, "TypeError",
                             "Cache.put: method not GET"));
    ri = js_resp_idx(ctx, argv[1]);
    if (ri < 0)
        return js_sw_promise_rejected(
            ctx, js_sw_error(ctx, "TypeError",
                             "not a Response"));
    r = &g_net_reqs[ri];
    if (r->status == 206)
        return js_sw_promise_rejected(
            ctx, js_sw_error(ctx, "TypeError",
                             "206 not cacheable"));
    if (r->disturbed)
        return js_sw_promise_rejected(
            ctx, js_sw_error(ctx, "TypeError",
                             "body already used"));
    r->disturbed = 1;
    rc = sw_cache_put_c(o->ci, url, r->status,
                        r->hdrs ? r->hdrs : "", r->hdlen,
                        r->resp ? r->resp : "", r->rlen);
    if (rc == -1)
        return js_sw_promise_rejected(
            ctx, js_sw_error(ctx, "QuotaExceededError",
                             "cache storage quota exceeded"));
    if (rc != 0)
        return js_sw_promise_rejected(
            ctx, js_sw_error(ctx, "TypeError", "cache full"));
    return js_sw_promise_resolved(ctx, JS_UNDEFINED);
}
static JSValue js_swcache_add(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv,
                              int magic)
{
    struct js_swcache_obj *o = js_swcache_self(t);
    if (!o || argc < 1)
        return js_sw_promise_rejected(
            ctx, js_sw_error(ctx, "TypeError", "bad request"));
    if (!magic) {
        char url[512];
        int rc;
        if (js_sw_arg_url(ctx, argv[0], url, (int)sizeof url,
                          0, 0) != 0)
            return js_sw_promise_rejected(
                ctx, js_sw_error(ctx, "TypeError",
                                 "bad request"));
        rc = sw_cache_add_c(o->ci, url, 0);
        if (rc == -1)
            return js_sw_promise_rejected(
                ctx, js_sw_error(ctx, "QuotaExceededError",
                                 "quota exceeded"));
        if (rc != 0)
            return js_sw_promise_rejected(
                ctx, js_sw_error(ctx, "TypeError",
                                 "add fetch failed"));
        return js_sw_promise_resolved(ctx, JS_UNDEFINED);
    }
    {
        JSValue lv;
        int len = 0, i;
        if (!JS_IsArray(ctx, argv[0]))
            return js_sw_promise_rejected(
                ctx, js_sw_error(ctx, "TypeError",
                                 "addAll needs array"));
        lv = JS_GetPropertyStr(ctx, argv[0], "length");
        JS_ToInt32(ctx, &len, lv);
        JS_FreeValue(ctx, lv);
        for (i = 0; i < len; i++) {
            JSValue item =
                JS_GetPropertyUint32(ctx, argv[0],
                                     (uint32_t)i);
            char url[512];
            int rc;
            if (js_sw_arg_url(ctx, item, url,
                              (int)sizeof url, 0, 0) != 0) {
                JS_FreeValue(ctx, item);
                return js_sw_promise_rejected(
                    ctx, js_sw_error(ctx, "TypeError",
                                     "bad request"));
            }
            JS_FreeValue(ctx, item);
            rc = sw_cache_add_c(o->ci, url, 0);
            if (rc == -1)
                return js_sw_promise_rejected(
                    ctx, js_sw_error(ctx, "QuotaExceededError",
                                     "quota exceeded"));
            if (rc != 0)
                return js_sw_promise_rejected(
                    ctx, js_sw_error(ctx, "TypeError",
                                     "addAll fetch failed"));
        }
        return js_sw_promise_resolved(ctx, JS_UNDEFINED);
    }
}
static JSValue js_swcache_delete(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    struct js_swcache_obj *o = js_swcache_self(t);
    char url[512];
    if (!o || argc < 1 ||
        js_sw_arg_url(ctx, argv[0], url, (int)sizeof url, 0,
                      0) != 0)
        return js_sw_promise_resolved(ctx, JS_NewBool(ctx, 0));
    return js_sw_promise_resolved(
        ctx, JS_NewBool(ctx, sw_cache_delete_entry_c(
                                 o->ci, url,
                                 js_sw_arg_ignore(ctx, argc,
                                                  argv, 1))));
}
static JSValue js_swcache_keys(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    struct js_swcache_obj *o = js_swcache_self(t);
    JSValue arr = JS_NewArray(ctx);
    static char urls[64][512];
    int n, i;
    (void)argc;
    (void)argv;
    if (!o)
        return js_sw_promise_resolved(ctx, arr);
    n = sw_cache_keys_c(o->ci, urls, 64);
    for (i = 0; i < n; i++) {
        struct js_request *q =
            (struct js_request *)calloc(1, sizeof *q);
        JSValue obj;
        if (!q)
            break;
        js_scopy(q->url, urls[i], JS_NET_URL_MAX);
        js_scopy(q->method, "GET", (int)sizeof q->method);
        q->hdrs = js_hdr_new();
        obj = JS_NewObjectClass(ctx, g_req_class_id);
        if (JS_IsException(obj)) {
            js_req_free(q);
            break;
        }
        JS_SetOpaque(obj, q);
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i, obj);
    }
    return js_sw_promise_resolved(ctx, arr);
}
static const JSCFunctionListEntry js_swcache_proto[] = {
    JS_CFUNC_DEF("match", 1, js_swcache_match),
    JS_CFUNC_DEF("matchAll", 0, js_swcache_matchall),
    JS_CFUNC_DEF("put", 2, js_swcache_put),
    JS_CFUNC_MAGIC_DEF("add", 1, js_swcache_add, 0),
    JS_CFUNC_MAGIC_DEF("addAll", 1, js_swcache_add, 1),
    JS_CFUNC_DEF("delete", 1, js_swcache_delete),
    JS_CFUNC_DEF("keys", 0, js_swcache_keys),
};
static JSValue js_swcaches_open(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    char *origin = js_swcaches_origin(t);
    const char *name;
    int ci;
    if (!origin || argc < 1)
        return js_sw_promise_rejected(
            ctx, js_sw_error(ctx, "TypeError", "bad name"));
    name = JS_ToCString(ctx, argv[0]);
    if (!name)
        return JS_EXCEPTION;
    ci = sw_cache_open_c(origin, name);
    JS_FreeCString(ctx, name);
    if (ci < 0)
        return js_sw_promise_rejected(
            ctx, js_sw_error(ctx, "QuotaExceededError",
                             "quota exceeded"));
    return js_sw_promise_resolved(
        ctx, js_swcache_wrap(ctx, ci, origin));
}
static JSValue js_swcaches_has(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    char *origin = js_swcaches_origin(t);
    const char *name;
    int r = 0;
    if (origin && argc >= 1) {
        name = JS_ToCString(ctx, argv[0]);
        if (name) {
            r = sw_cache_has_c(origin, name);
            JS_FreeCString(ctx, name);
        }
    }
    return js_sw_promise_resolved(ctx, JS_NewBool(ctx, r));
}
static JSValue js_swcaches_delete(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    char *origin = js_swcaches_origin(t);
    const char *name;
    int r = 0;
    if (origin && argc >= 1) {
        name = JS_ToCString(ctx, argv[0]);
        if (name) {
            r = sw_cache_delete_c(origin, name);
            JS_FreeCString(ctx, name);
        }
    }
    return js_sw_promise_resolved(ctx, JS_NewBool(ctx, r));
}
static JSValue js_swcaches_keys(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    char *origin = js_swcaches_origin(t);
    JSValue arr = JS_NewArray(ctx);
    static char names[8][128];
    int n, i;
    (void)argc;
    (void)argv;
    if (!origin)
        return js_sw_promise_resolved(ctx, arr);
    n = sw_cache_names_c(origin, names, 8);
    for (i = 0; i < n; i++)
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i,
                             JS_NewString(ctx, names[i]));
    return js_sw_promise_resolved(ctx, arr);
}
static JSValue js_swcaches_match(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    char *origin = js_swcaches_origin(t);
    char url[512], murl[512];
    int status, hlen, blen;
    char *hdrs = 0, *body = 0;
    if (!origin || argc < 1 ||
        js_sw_arg_url(ctx, argv[0], url, (int)sizeof url, 0,
                      0) != 0)
        return js_sw_promise_rejected(
            ctx, js_sw_error(ctx, "TypeError", "bad request"));
    if (!sw_cache_match_c(-1, origin, url,
                          js_sw_arg_ignore(ctx, argc, argv,
                                           1),
                          &status, &hdrs, &hlen, &body,
                          &blen, murl, (int)sizeof murl))
        return js_sw_promise_resolved(ctx, JS_UNDEFINED);
    {
        JSValue r = js_sw_resp_from_parts(status, hdrs, hlen,
                                          body, blen, murl);
        free(hdrs);
        free(body);
        return js_sw_promise_resolved(ctx, r);
    }
}
static const JSCFunctionListEntry js_swcaches_proto[] = {
    JS_CFUNC_DEF("open", 1, js_swcaches_open),
    JS_CFUNC_DEF("has", 1, js_swcaches_has),
    JS_CFUNC_DEF("delete", 1, js_swcaches_delete),
    JS_CFUNC_DEF("keys", 0, js_swcaches_keys),
    JS_CFUNC_DEF("match", 1, js_swcaches_match),
};
static JSClassID g_swcont_class_id;
static void js_sw_install_classes(JSContext *ctx)
{
    static int ids_done;
    struct {
        JSClassID *id;
        const char *name;
        JSClassFinalizer *fin;
        const JSCFunctionListEntry *proto;
        int nproto;
    } defs[5] = {
        {&g_swreg_class_id, "ServiceWorkerRegistration", 0,
         js_swreg_proto, 7},
        {&g_swworker_class_id, "ServiceWorker", 0,
         js_swworker_proto, 4},
        {&g_swcache_class_id, "Cache", js_swcache_finalizer,
         js_swcache_proto, 7},
        {&g_swcaches_class_id, "CacheStorage",
         js_swcaches_finalizer, js_swcaches_proto, 5},
        {&g_swcont_class_id, "ServiceWorkerContainer", 0,
         js_swcont_proto, 6},
    };
    int i;
    if (!ids_done) {
        for (i = 0; i < 5; i++)
            JS_NewClassID(defs[i].id);
        ids_done = 1;
    }
    for (i = 0; i < 5; i++) {
        JSClassDef def;
        JSValue proto;
        memset(&def, 0, sizeof def);
        def.class_name = defs[i].name;
        def.finalizer = defs[i].fin;
        JS_NewClass(g_rt, *defs[i].id, &def);
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(ctx, proto, defs[i].proto,
                                   defs[i].nproto);
        JS_SetClassProto(ctx, *defs[i].id, proto);
    }
}

/* SW-S1: page Response constructor (FETCH surface the
   cache put path needs; record-backed like fetch
   responses). Body subset: string/null; init status/
   statusText/headers. */
static JSValue js_resp_ctor(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    char body[4096];
    int blen = 0, status = 200;
    static char hdrs[2048];
    int hlen = 0;
    (void)t;
    body[0] = 0;
    hdrs[0] = 0;
    if (argc >= 1 && !JS_IsNull(argv[0]) &&
        !JS_IsUndefined(argv[0])) {
        const char *bs = JS_ToCString(ctx, argv[0]);
        if (bs) {
            js_scopy(body, bs, (int)sizeof body);
            blen = (int)strlen(body);
            JS_FreeCString(ctx, bs);
        }
        js_scopy(hdrs, "content-type: text/plain;charset="
                       "UTF-8\r\n", (int)sizeof hdrs);
        hlen = (int)strlen(hdrs);
    }
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[1], "status");
        if (!JS_IsUndefined(v))
            JS_ToInt32(ctx, &status, v);
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "headers");
        if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
            struct js_headers *h = js_hdr_new();
            if (h && js_hdr_fill(ctx, h, v) == 0) {
                int had_ct = 0, i;
                for (i = 0; i < h->n; i++)
                    if (strcmp(h->name[i], "content-type") ==
                        0)
                        had_ct = 1;
                if (js_hdr_serialize(h, hdrs,
                                     (int)sizeof hdrs) >= 0) {
                    hlen = (int)strlen(hdrs);
                    if (!had_ct && blen > 0 &&
                        hlen + 48 < (int)sizeof hdrs) {
                        strcat(hdrs, "content-type: text/"
                                     "plain;charset=UTF-8"
                                     "\r\n");
                        hlen = (int)strlen(hdrs);
                    }
                }
            }
            if (h)
                js_hdr_free(h);
        }
        JS_FreeValue(ctx, v);
    }
    return js_sw_resp_from_parts(status, hdrs, hlen, body,
                                 blen, "");
}

/* called from js_install_globals: navigator.serviceWorker
   + window.caches */
static void js_sw_install_globals(JSContext *ctx,
                                  JSValue glob, JSValue nav)
{
    JSValue cont = JS_NewObjectClass(ctx, g_swcont_class_id);
    char origin[320];
    char *o;
    JSValue caches;
    if (!JS_IsException(cont)) {
        g_sw_container_obj = JS_DupValue(ctx, cont);
        g_sw_container_filled = 1;
        JS_SetPropertyStr(ctx, nav, "serviceWorker", cont);
    }
    JS_SetPropertyStr(
        ctx, glob, "Response",
        JS_NewCFunction2(ctx, js_resp_ctor, "Response", 2,
                         JS_CFUNC_constructor, 0));
    sw_origin_c(g_js_url, origin, 320);
    o = (char *)malloc(320);
    if (o) {
        js_scopy(o, origin, 320);
        caches = JS_NewObjectClass(ctx, g_swcaches_class_id);
        if (!JS_IsException(caches)) {
            JS_SetOpaque(caches, o);
            JS_SetPropertyStr(ctx, glob, "caches", caches);
        } else {
            free(o);
        }
    }
}
static void js_sw_end_page(void)
{
    int i;
    if (!g_ctx)
        return;
    for (i = 0; i < 4; i++)
        if (g_sw_reg_filled[i]) {
            JS_FreeValue(g_ctx, g_sw_reg_obj[i]);
            g_sw_reg_filled[i] = 0;
        }
    for (i = 0; i < 8; i++)
        if (g_sw_worker_filled[i]) {
            JS_FreeValue(g_ctx, g_sw_worker_obj[i]);
            g_sw_worker_filled[i] = 0;
        }
    if (g_sw_container_filled) {
        JS_FreeValue(g_ctx, g_sw_container_obj);
        g_sw_container_filled = 0;
    }
    if (g_sw_ready_pending) {
        JS_FreeValue(g_ctx, g_sw_ready_promise);
        JS_FreeValue(g_ctx, g_sw_ready_resolve);
        g_sw_ready_pending = 0;
    }
    g_sw_evq_n = 0;
}
/* ui.c jsf_pump head: deliver SW events, then offer
   queued fetch/XHR records to the controlling worker.
   CORS-S1: a held actual request (state 4, awaiting
   its preflight) is offered first - a respondWith
   answer settles it (still CORS-checked in
   js_net_deliver) and kills the preflight; a pass
   releases the preflight (state 5 -> 1) to the
   engine. With no controlling worker every waiting
   preflight is simply released. A preflight record
   itself is never offered. */
void js_sw_drain(void)
{
    int i;
    if (!g_ctx)
        return;
    js_sw_deliver_events();
    if (!sw_page_controlled_c(g_js_url)) {
        for (i = 0; i < JS_NET_MAXREQ; i++) {
            struct js_net_req *r = &g_net_reqs[i];
            if (r->used && r->kind == 2 &&
                r->state == 5)
                r->state = 1;
        }
        return;
    }
    for (i = 0; i < JS_NET_MAXREQ; i++) {
        struct js_net_req *r = &g_net_reqs[i];
        int status = 0, hlen = 0, blen = 0, rc;
        char *hdrs = 0, *body = 0;
        char mbuf[160];
        if (!r->used || r->abort_pending ||
            (r->state != 1 && r->state != 4) ||
            r->kind == 2)
            continue;
        r->state = 2;
        rc = sw_page_fetch_c(
            g_js_url, r->url, r->method, r->hdrtext,
            r->body, r->blen, r->ctype,
            r->mode == CORS_MODE_NOCORS
                ? "no-cors"
                : r->mode == CORS_MODE_SAMEORIGIN
                      ? "same-origin"
                      : "cors",
            r->fm_init, r->fm_pol, r->fm_no_ref,
            &status, &hdrs, &hlen, &body, &blen);
        if (rc == 0) {
            if (r->pre_idx >= 0) {
                /* pass: release the preflight, stay
                   held until it answers */
                struct js_net_req *pr =
                    &g_net_reqs[r->pre_idx];
                if (pr->used && pr->kind == 2 &&
                    pr->state == 5)
                    pr->state = 1;
                r->state = 6; /* offered once; the
                                 preflight owns it now */
            } else {
                r->state = 1; /* pass to the engine */
            }
            continue;
        }
        snprintf(mbuf, sizeof mbuf, "sw intercept %s status=%d",
                 r->kind ? "xhr" : "fetch",
                 rc > 0 ? status : -1);
        js_host_marker(mbuf);
        cors_kill_preflight(r);
        js_net_deliver(r->id, rc > 0 ? status : -1,
                       body, blen, hdrs, hlen);
        if (hdrs)
            free(hdrs);
        if (body)
            free(body);
        js_sw_deliver_events();
    }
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
            if (g_cx_filled[i]) {
                JS_FreeValue(g_ctx, g_cx_cache[i]);
                g_cx_filled[i] = 0;
            }
            if (g_cx_state[i]) {
                js_cx_free_all(g_ctx, g_cx_state[i]);
                free(g_cx_state[i]->pts);
                free(g_cx_state[i]);
                g_cx_state[i] = 0;
            }
        }
        for (i = 0; i < JS_MAX_TIMERS; i++) {
            if (g_timers[i].active) {
                JS_FreeValue(g_ctx, g_timers[i].fn);
                g_timers[i].active = 0;
            }
        }
        js_mse_end_page(g_ctx);
        webgl_end_page(g_ctx);
        wasm_end_page(g_ctx);
        js_sw_end_page(); /* SW-S1 */
        rtc_end_page(); /* RTC-S1 */
        h3_end_page(); /* H3-S1 */
        waudio_end_page(); /* WAUDIO-S1 */
        anim_end_page(); /* ANIMAPI-S1 */
        webgpu_end_page(g_ctx); /* WEBGPU-S1 */
        worker_end_page(); /* WORKER-S1 */
        houdini_end_page(); /* HOUDINI-S1 */
        codecs_end_page(); /* CODECS-S1 */
        xr_end_page(); /* XR-S1 */
        device_end_page(); /* DEVICE-S1 */
        pwa_end_page(); /* PWA-S1 */
        notif_end_page(); /* NOTIF-S1 */
        clip_end_page(); /* CLIP-S1 */
        cred_end_page(); /* CRED-S1 */
        pay_end_page(); /* PAY-S1 */
        webusb_end_page(); /* WEBUSB-S1 */
        msession_end_page(); /* MSESSION-S1 */
        speech_end_page(); /* SPEECH-S1 */
        fa_end_page(); /* FILEAPI-S1 */
        midi_end_page(); /* MIDI-S1 */
        serial_end_page(); /* SERIAL-S1 */
        record_end_page(); /* RECORD-S1 */
        bgsync_end_page(); /* BGSYNC-S1 */
        sensor_end_page(); /* SENSOR-S1 */
        nav_end_page(); /* NAV-S1 */
        shadow_end_page(); /* SHADOW-S1 */
        observer_end_page(); /* OBSERVER-S1 */
        perf_end_page(); /* PERF-S1 */
        a11y_end_page(); /* A11Y-S1 */
        input_end_page(); /* INPUT-S1 */
        sel_end_page(); /* SEL-S1 */
        iframe_end_page(); /* IFRAME-S1 */
        csp_end_page(); /* CSP-S1 */
        tt_end_page(); /* TT-S1 */
        coop_end_page(); /* COOPCOEP-S1 */
        pp_end_page(); /* PERMPOL-S1 */
        g_js_focus_node = -1;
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


/* ---------- TAB-S2: live-page slots ----------
   A background tab's script state stays alive: its
   JSRuntime/JSContext plus every per-page table in
   this file (timers, listeners, element/style/class/
   dataset/computed/canvas wrapper caches, canvas 2d
   states, fetch/XHR records, WebSocket records) are
   copied into a slot blob and the live globals are
   detached (zeroed - ownership moved to the slot, so
   a foreground js_end_page can never free a kept
   page). Restore copies back and shifts timer dues
   and XHR send stamps by the time spent in the slot:
   background timers are PAUSED, not throttled - a
   kept page's clock freezes and resumes without a
   catch-up burst (the stated TAB-S2 rule). The id
   sequences (timer/net/ws/clip) stay global and
   monotonic across pages, so engine ids never repeat
   while a kept page holds paused requests. Class ids
   are likewise global (JS_NewClassID is a no-op once
   assigned; each runtime registers the same ids).
   Discard runs the ordinary js_end_page teardown on
   the slot's context (which also frees that page's
   engine jobs through the host resets - ui.c points
   its live-page id at the discarded page first), then
   puts the foreground page back. */
#define JS_LIVE_SLOTS 2
#define JS_LIVE_BLOB (3072 * 1024) /* PERMPOL-S1: permpol table joins */
#define JS_LIVE_BLOB_OLD (2560 * 1024) /* IFRAME-S1: iframe table overflowed 2048K, tabs2 "live blob too small" (paused fetch never delivered); RECORD-S1: record table (embedded encoders) overflowed 1536K, tabs2 "live blob too small"; HOUDINI-S1: +houdini table overflowed 1280K (tabs2 "live blob too small"); ANIMAPI-S1: anim
                                      tables join */
struct js_live_ent {
    void *ptr;
    int size;
};
#define JS_LIVE_ENT(name) { &(name), (int)sizeof(name) }
static struct js_live_ent js_live_ents[] = {
    JS_LIVE_ENT(g_rt),
    JS_LIVE_ENT(g_ctx),
    JS_LIVE_ENT(g_js_url),
    JS_LIVE_ENT(g_js_title),
    JS_LIVE_ENT(g_js_nav),
    JS_LIVE_ENT(g_js_nav_set),
    JS_LIVE_ENT(g_timers),
    JS_LIVE_ENT(g_nlisteners),
    JS_LIVE_ENT(g_listeners),
    JS_LIVE_ENT(g_el_cache),
    JS_LIVE_ENT(g_el_filled),
    JS_LIVE_ENT(g_st_cache),
    JS_LIVE_ENT(g_st_filled),
    JS_LIVE_ENT(g_cl_cache),
    JS_LIVE_ENT(g_cl_filled),
    JS_LIVE_ENT(g_ds_cache),
    JS_LIVE_ENT(g_ds_filled),
    JS_LIVE_ENT(g_cs_cache),
    JS_LIVE_ENT(g_cs_filled),
    JS_LIVE_ENT(g_cx_cache),
    JS_LIVE_ENT(g_cx_filled),
    JS_LIVE_ENT(g_cx_state),
    JS_LIVE_ENT(g_net_reqs),
    JS_LIVE_ENT(g_ws_conns),
    JS_LIVE_ENT(g_mse_objs),
    JS_LIVE_ENT(g_mse_filled),
    JS_LIVE_ENT(g_mse_obj_ids),
    JS_LIVE_ENT(g_sb_objs),
    JS_LIVE_ENT(g_sb_filled),
    JS_LIVE_ENT(g_srcobj),
    JS_LIVE_ENT(g_srcobj_filled),
    { 0, 0 }, /* WEBGL-S1 table, filled at first save */
    { 0, 0 }, /* WASM-S1 table, filled at first save */
    { 0, 0 }, /* RTC-S1 table, filled at first save */
    { 0, 0 }, /* RTC-S1 event queue, filled at first save */
    { 0, 0 }, /* WEBGPU-S1 table, filled at first save */
    { 0, 0 }, /* WAUDIO-S1 table, filled at first save */
    { 0, 0 }, /* ANIMAPI-S1 table, filled at first save */
    { 0, 0 }, /* WORKER-S1 table, filled at first save */
    { 0, 0 }, /* HOUDINI-S1 table, filled at first save */
    { 0, 0 }, /* XR-S1 table, filled at first save */
    { 0, 0 }, /* DEVICE-S1 table, filled at first save */
    { 0, 0 }, /* PWA-S1 table, filled at first save */
    { 0, 0 }, /* NOTIF-S1 table, filled at first save */
    { 0, 0 }, /* CLIP-S1 table, filled at first save */
    { 0, 0 }, /* CRED-S1 table, filled at first save */
    { 0, 0 }, /* PAY-S1 table, filled at first save */
    { 0, 0 }, /* WEBUSB-S1 table, filled at first save */
    { 0, 0 }, /* MSESSION-S1 table, filled at first save */
    { 0, 0 }, /* SPEECH-S1 table, filled at first save */
    { 0, 0 }, /* MIDI-S1 table, filled at first save */
    { 0, 0 }, /* SERIAL-S1 table, filled at first save */
    JS_LIVE_ENT(g_fa_js), /* FILEAPI-S1 */
    { 0, 0 }, /* RECORD-S1 table, filled at first save */
    { 0, 0 }, /* BGSYNC-S1 table, filled at first save */
    { 0, 0 }, /* SENSOR-S1 table, filled at first save */
    { 0, 0 }, /* NAV-S1 table, filled at first save */
    { 0, 0 }, /* SHADOW-S1 table, filled at first save */
    { 0, 0 }, /* OBSERVER-S1 table, filled at first
                 save */
    { 0, 0 }, /* PERF-S1 table, filled at first save */
    { 0, 0 }, /* A11Y-S1 table, filled at first save */
    { 0, 0 }, /* INPUT-S1 table, filled at first save */
    { 0, 0 }, /* SEL-S1 table, filled at first save */
    { 0, 0 }, /* IFRAME-S1 table, filled at first save */
    { 0, 0 }, /* CSP-S1 table, filled at first save */
    { 0, 0 }, /* TT-S1 table, filled at first save */
    { 0, 0 }, /* COOPCOEP-S1 table, filled at first
                 save */
    { 0, 0 }, /* PERMPOL-S1 table, filled at first
                 save */
    { 0, 0 }, /* FETCHMETA-S1 table, filled at first
                 save */
};
#define JS_LIVE_NENT \
    (int)(sizeof(js_live_ents) / sizeof(js_live_ents[0]))
struct js_live_slot {
    int used;
    u64 saved_ms;
    unsigned char blob[JS_LIVE_BLOB];
};
static struct js_live_slot js_live_slots[JS_LIVE_SLOTS];
static unsigned char js_live_tmp[JS_LIVE_BLOB];

static int js_live_total(void)
{
    int i, off = 0;
    /* Fill offsets count from the end: -1 IFRAME-S1,
       -2 SEL-S1, -3 INPUT-S1,
       -2 A11Y-S1, -3 PERF-S1, -4 OBSERVER-S1,
       -5 SHADOW-S1,
       -5 NAV-S1,
       -5 SENSOR-S1,
       -5 BGSYNC-S1, -6 RECORD-S1, -7 is the
       FILEAPI-S1 static entry, -8 SERIAL-S1, and so
       on.  OBSERVER-S1 shifted all of them by one and
       re-verified each against the table above:
       shadow -2, nav -3, sensor -4, bgsync -5,
       record -6, serial -8, midi -9, speech -10,
       msession -11, webusb -12, pay -13, cred -14,
       clip -15, notif -16, pwa -17, device -18,
       xr -19, houdini -20, worker -21, anim -22,
       waudio -23, webgpu -24, rtc_evq -25, rtc -26,
       wasm -27, webgl -28.  (FILEAPI-S1
       once appended its entry without shifting these
       offsets, so every table landed one slot off and
       speech was never saved; appends shift every
       offset. SHADOW-S1 shifted all of them by one
       and re-verified each against the table above:
       nav -2, sensor -3, bgsync -4, record -5,
       serial -7, midi -8, speech -9, msession -10,
       webusb -11, pay -12, cred -13, clip -14,
       notif -15, pwa -16, device -17, xr -18,
       houdini -19, worker -20, anim -21, waudio -22,
       webgpu -23, rtc_evq -24, rtc -25, wasm -26,
       webgl -27.) */
    if (!js_live_ents[JS_LIVE_NENT - 1].ptr)
        js_live_ents[JS_LIVE_NENT - 1].ptr =
            fm_live_table(
                &js_live_ents[JS_LIVE_NENT - 1].size);
    if (!js_live_ents[JS_LIVE_NENT - 2].ptr)
        js_live_ents[JS_LIVE_NENT - 2].ptr =
            pp_live_table(
                &js_live_ents[JS_LIVE_NENT - 2].size);
    if (!js_live_ents[JS_LIVE_NENT - 3].ptr)
        js_live_ents[JS_LIVE_NENT - 3].ptr =
            coop_live_table(
                &js_live_ents[JS_LIVE_NENT - 3].size);
    if (!js_live_ents[JS_LIVE_NENT - 4].ptr)
        js_live_ents[JS_LIVE_NENT - 4].ptr =
            tt_live_table(
                &js_live_ents[JS_LIVE_NENT - 4].size);
    if (!js_live_ents[JS_LIVE_NENT - 5].ptr)
        js_live_ents[JS_LIVE_NENT - 5].ptr =
            csp_live_table(
                &js_live_ents[JS_LIVE_NENT - 5].size);
    if (!js_live_ents[JS_LIVE_NENT - 6].ptr)
        js_live_ents[JS_LIVE_NENT - 6].ptr =
            iframe_live_table(
                &js_live_ents[JS_LIVE_NENT - 6].size);
    if (!js_live_ents[JS_LIVE_NENT - 7].ptr)
        js_live_ents[JS_LIVE_NENT - 7].ptr =
            sel_live_table(
                &js_live_ents[JS_LIVE_NENT - 7].size);
    if (!js_live_ents[JS_LIVE_NENT - 8].ptr)
        js_live_ents[JS_LIVE_NENT - 8].ptr =
            input_live_table(
                &js_live_ents[JS_LIVE_NENT - 8].size);
    if (!js_live_ents[JS_LIVE_NENT - 9].ptr)
        js_live_ents[JS_LIVE_NENT - 9].ptr =
            a11y_live_table(
                &js_live_ents[JS_LIVE_NENT - 9].size);
    if (!js_live_ents[JS_LIVE_NENT - 10].ptr)
        js_live_ents[JS_LIVE_NENT - 10].ptr =
            perf_live_table(
                &js_live_ents[JS_LIVE_NENT - 10].size);
    if (!js_live_ents[JS_LIVE_NENT - 11].ptr)
        js_live_ents[JS_LIVE_NENT - 11].ptr =
            observer_live_table(
                &js_live_ents[JS_LIVE_NENT - 11].size);
    if (!js_live_ents[JS_LIVE_NENT - 12].ptr)
        js_live_ents[JS_LIVE_NENT - 12].ptr =
            shadow_live_table(
                &js_live_ents[JS_LIVE_NENT - 12].size);
    if (!js_live_ents[JS_LIVE_NENT - 13].ptr)
        js_live_ents[JS_LIVE_NENT - 13].ptr =
            nav_live_table(
                &js_live_ents[JS_LIVE_NENT - 13].size);
    if (!js_live_ents[JS_LIVE_NENT - 14].ptr)
        js_live_ents[JS_LIVE_NENT - 14].ptr =
            sensor_live_table(
                &js_live_ents[JS_LIVE_NENT - 14].size);
    if (!js_live_ents[JS_LIVE_NENT - 15].ptr)
        js_live_ents[JS_LIVE_NENT - 15].ptr =
            bgsync_live_table(
                &js_live_ents[JS_LIVE_NENT - 15].size);
    if (!js_live_ents[JS_LIVE_NENT - 16].ptr)
        js_live_ents[JS_LIVE_NENT - 16].ptr =
            record_live_table(
                &js_live_ents[JS_LIVE_NENT - 16].size);
    if (!js_live_ents[JS_LIVE_NENT - 18].ptr)
        js_live_ents[JS_LIVE_NENT - 18].ptr =
            serial_live_table(
                &js_live_ents[JS_LIVE_NENT - 18].size);
    if (!js_live_ents[JS_LIVE_NENT - 19].ptr)
        js_live_ents[JS_LIVE_NENT - 19].ptr =
            midi_live_table(
                &js_live_ents[JS_LIVE_NENT - 19].size);
    if (!js_live_ents[JS_LIVE_NENT - 20].ptr)
        js_live_ents[JS_LIVE_NENT - 20].ptr =
            speech_live_table(
                &js_live_ents[JS_LIVE_NENT - 20].size);
    if (!js_live_ents[JS_LIVE_NENT - 21].ptr)
        js_live_ents[JS_LIVE_NENT - 21].ptr =
            msession_live_table(
                &js_live_ents[JS_LIVE_NENT - 21].size);
    if (!js_live_ents[JS_LIVE_NENT - 22].ptr)
        js_live_ents[JS_LIVE_NENT - 22].ptr =
            webusb_live_table(
                &js_live_ents[JS_LIVE_NENT - 22].size);
    if (!js_live_ents[JS_LIVE_NENT - 23].ptr)
        js_live_ents[JS_LIVE_NENT - 23].ptr =
            pay_live_table(
                &js_live_ents[JS_LIVE_NENT - 23].size);
    if (!js_live_ents[JS_LIVE_NENT - 24].ptr)
        js_live_ents[JS_LIVE_NENT - 24].ptr =
            cred_live_table(
                &js_live_ents[JS_LIVE_NENT - 24].size);
    if (!js_live_ents[JS_LIVE_NENT - 25].ptr)
        js_live_ents[JS_LIVE_NENT - 25].ptr =
            clip_live_table(
                &js_live_ents[JS_LIVE_NENT - 25].size);
    if (!js_live_ents[JS_LIVE_NENT - 26].ptr)
        js_live_ents[JS_LIVE_NENT - 26].ptr =
            notif_live_table(
                &js_live_ents[JS_LIVE_NENT - 26].size);
    if (!js_live_ents[JS_LIVE_NENT - 27].ptr)
        js_live_ents[JS_LIVE_NENT - 27].ptr =
            pwa_live_table(
                &js_live_ents[JS_LIVE_NENT - 27].size);
    if (!js_live_ents[JS_LIVE_NENT - 28].ptr)
        js_live_ents[JS_LIVE_NENT - 28].ptr =
            device_live_table(
                &js_live_ents[JS_LIVE_NENT - 28].size);
    if (!js_live_ents[JS_LIVE_NENT - 29].ptr)
        js_live_ents[JS_LIVE_NENT - 29].ptr =
            xr_live_table(
                &js_live_ents[JS_LIVE_NENT - 29].size);
    if (!js_live_ents[JS_LIVE_NENT - 30].ptr)
        js_live_ents[JS_LIVE_NENT - 30].ptr =
            houdini_live_table(
                &js_live_ents[JS_LIVE_NENT - 30].size);
    if (!js_live_ents[JS_LIVE_NENT - 31].ptr)
        js_live_ents[JS_LIVE_NENT - 31].ptr =
            worker_live_table(
                &js_live_ents[JS_LIVE_NENT - 31].size);
    if (!js_live_ents[JS_LIVE_NENT - 32].ptr)
        js_live_ents[JS_LIVE_NENT - 32].ptr =
            anim_live_table(
                &js_live_ents[JS_LIVE_NENT - 32].size);
    if (!js_live_ents[JS_LIVE_NENT - 33].ptr)
        js_live_ents[JS_LIVE_NENT - 33].ptr =
            waudio_live_table(
                &js_live_ents[JS_LIVE_NENT - 33].size);
    if (!js_live_ents[JS_LIVE_NENT - 34].ptr)
        js_live_ents[JS_LIVE_NENT - 34].ptr =
            webgpu_live_table(
                &js_live_ents[JS_LIVE_NENT - 34].size);
    if (!js_live_ents[JS_LIVE_NENT - 35].ptr)
        js_live_ents[JS_LIVE_NENT - 35].ptr =
            rtc_evq_table(
                &js_live_ents[JS_LIVE_NENT - 35].size);
    if (!js_live_ents[JS_LIVE_NENT - 36].ptr)
        js_live_ents[JS_LIVE_NENT - 36].ptr =
            rtc_live_table(
                &js_live_ents[JS_LIVE_NENT - 36].size);
    if (!js_live_ents[JS_LIVE_NENT - 37].ptr)
        js_live_ents[JS_LIVE_NENT - 37].ptr =
            wasm_live_table(
                &js_live_ents[JS_LIVE_NENT - 37].size);
    if (!js_live_ents[JS_LIVE_NENT - 38].ptr)
        js_live_ents[JS_LIVE_NENT - 38].ptr =
            webgl_live_table(
                &js_live_ents[JS_LIVE_NENT - 38].size);
    for (i = 0; i < JS_LIVE_NENT; i++) {
        off = (off + 7) & ~7;
        off += js_live_ents[i].size;
    }
    return off;
}
static void js_live_copy(unsigned char *blob, int to_blob)
{
    int i, off = 0;
    for (i = 0; i < JS_LIVE_NENT; i++) {
        off = (off + 7) & ~7;
        if (to_blob)
            memcpy(blob + off, js_live_ents[i].ptr,
                   (size_t)js_live_ents[i].size);
        else
            memcpy(js_live_ents[i].ptr, blob + off,
                   (size_t)js_live_ents[i].size);
        off += js_live_ents[i].size;
    }
}
static void js_live_detach(void)
{
    int i;
    for (i = 0; i < JS_LIVE_NENT; i++)
        memset(js_live_ents[i].ptr, 0,
               (size_t)js_live_ents[i].size);
    g_js_deadline = 0;
    g_js_interrupted = 0;
}
/* move the live page into slot (must be free); the
   live globals are left detached (no context) */
void js_live_save(int slot)
{
    struct js_live_slot *S;
    if (slot < 0 || slot >= JS_LIVE_SLOTS)
        return;
    S = &js_live_slots[slot];
    if (js_live_total() > JS_LIVE_BLOB) {
        js_host_marker("live blob too small");
        return;
    }
    waudio_live_save(); /* WAUDIO-S1: stop TX ring */
    anim_live_pack(); /* ANIMAPI-S1 */
    js_live_copy(S->blob, 1);
    S->used = 1;
    S->saved_ms = js_host_millis();
    js_live_detach();
}
/* bring slot's page back to live; timers and XHR
   stamps shift by the slot stay (paused clock) */
void js_live_restore(int slot)
{
    struct js_live_slot *S;
    u64 elapsed;
    int i;
    if (slot < 0 || slot >= JS_LIVE_SLOTS)
        return;
    S = &js_live_slots[slot];
    if (!S->used)
        return;
    js_live_copy(S->blob, 0);
    anim_live_unpack(); /* ANIMAPI-S1 */
    waudio_live_restore(); /* WAUDIO-S1: realign ring */
    S->used = 0;
    elapsed = js_host_millis() - S->saved_ms;
    if (elapsed)
        anim_live_shift(elapsed); /* ANIMAPI-S1: paused
                                     clock */
    if (elapsed) {
        for (i = 0; i < JS_MAX_TIMERS; i++)
            if (g_timers[i].active)
                g_timers[i].due += elapsed;
        for (i = 0; i < JS_NET_MAXREQ; i++)
            if (g_net_reqs[i].used && g_net_reqs[i].xhr_t0)
                g_net_reqs[i].xhr_t0 += elapsed;
    }
    g_js_deadline = 0;
    g_js_interrupted = 0;
}
int js_live_used(int slot)
{
    if (slot < 0 || slot >= JS_LIVE_SLOTS)
        return 0;
    return js_live_slots[slot].used;
}
/* free slot's page for good (LRU discard / tab close):
   run the ordinary teardown on its context, then put
   the foreground page back untouched */
void js_live_discard(int slot)
{
    struct js_live_slot *S;
    if (slot < 0 || slot >= JS_LIVE_SLOTS)
        return;
    S = &js_live_slots[slot];
    if (!S->used)
        return;
    anim_live_pack(); /* ANIMAPI-S1 */
    js_live_copy(js_live_tmp, 1); /* foreground aside */
    js_live_copy(S->blob, 0);     /* victim live */
    anim_live_unpack();
    S->used = 0;
    js_end_page();                /* frees victim */
    js_live_copy(js_live_tmp, 0); /* foreground back */
    anim_live_unpack();
    g_js_deadline = 0;
    g_js_interrupted = 0;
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
    /* FETCH-S2: classes first - the Request and
       ReadableStream globals read their class
       prototypes for instanceof */
    js_dom_install_classes(g_ctx);
    js_net_install_classes(g_ctx);
    js_sw_install_classes(g_ctx); /* SW-S1 */
    js_install_globals(g_ctx);
    js_ws_install_class(g_ctx);
    js_storage_install_class(g_ctx);
    js_idb_install_class(g_ctx);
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
    js_reanchor_stack();
    struct js_eval_job *j = (struct js_eval_job *)arg;
    JSValue v;
    g_js_interrupted = 0;
    {
        u64 t0 = js_host_millis();
        g_js_deadline = t0 + JS_EVAL_BUDGET_MS;
        v = JS_Eval(g_ctx, j->src, (size_t)j->len, j->name,
                    JS_EVAL_TYPE_GLOBAL);
        g_js_deadline = 0;
        perf_longtask(t0, js_host_millis() - t0);
    }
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
    js_reanchor_stack();
    struct js_call_job *j = (struct js_call_job *)arg;
    JSValue r;
    g_js_interrupted = 0;
    {
        u64 t0 = js_host_millis();
        g_js_deadline = t0 + JS_TIMER_BUDGET_MS;
        r = JS_Call(g_ctx, j->fn, JS_UNDEFINED, 0, 0);
        g_js_deadline = 0;
        perf_longtask(t0, js_host_millis() - t0);
    }
    if (JS_IsException(r))
        js_report_exception(g_ctx);
    JS_FreeValue(g_ctx, r);
    js_drain_jobs();
    js_host_after_burst();
}

/* RTC-S1: run a host callback on the JS stack with the
   same burst discipline as a timer callback */
struct js_burst_job {
    void (*fn)(void *);
    void *arg;
};
static void js_burst_body(void *arg)
{
    js_reanchor_stack();
    struct js_burst_job *j = (struct js_burst_job *)arg;
    g_js_interrupted = 0;
    g_js_deadline = js_host_millis() + JS_TIMER_BUDGET_MS;
    j->fn(j->arg);
    g_js_deadline = 0;
    js_drain_jobs();
    js_host_after_burst();
}
/* HOUDINI-S1: paint() runs from render, which can be
   reached from inside a JS burst (console append ->
   draw) as well as from the host main loop.  A nested
   js_burst_call would restart the dedicated JS stack
   under the live burst frames, so callers that may
   already be on it check here and call directly. */
int js_on_js_stack(void)
{
    unsigned long sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    return sp >= (unsigned long)g_js_stack &&
           sp <= (unsigned long)g_js_stack + (1 << 20);
}
void js_burst_call(void (*fn)(void *), void *arg)
{
    struct js_burst_job job;
    if (!g_ctx)
        return;
    job.fn = fn;
    job.arg = arg;
    js_invoke((void *)js_burst_body, &job,
              (void *)(g_js_stack + (1 << 20)));
}

static void js_noop_burst(void *arg) { (void)arg; }

void js_tick(void)
{
    int fired = 0, i;
    if (!g_ctx)
        return;
    /* RTC-S1: advance peer connections (ICE/DTLS/SCTP),
       settle their promises, fire queued events */
    rtc_tick();
    /* H3-S1: advance WebTransport + loopback origin */
    h3_tick();
    /* WAUDIO-S1: render realtime contexts ahead of the
       virtio-snd ring */
    waudio_tick();
    /* ANIMAPI-S1: advance animations, fire finish /
       CSS events, repaint at ~30fps while running */
    if (anim_tick()) {
        /* a finished promise may have settled outside a
           JS burst; pump the microtask queue on the JS
           stack so .then callbacks run promptly */
        extern void js_burst_call(void (*fn)(void *),
                                  void *arg);
        js_burst_call(js_noop_burst, 0);
    }
    if (g_js_nav_set)
        return;
    /* FETCH-S1: settle requests abort() marked during
       earlier bursts (host context - see the abort
       section); runs before timers so a rejection is
       queued ahead of this pass's callbacks */
    js_net_abort_drain();
    js_net_cancel_drain();
    /* XHR-S1: settle XHRs whose timeout has elapsed */
    js_net_timeout_drain();
    /* WORKER-S1: cooperative worker tasks (init, message
       delivery, worker timers) */
    worker_tick();
    /* XR-S1: inline session animation frames (~60 Hz) */
    xr_tick();
    /* DEVICE-S1: geo/sensor/battery/online delivery */
    device_tick();
    /* PWA-S1: beforeinstallprompt/appinstalled/userChoice */
    pwa_tick();
    /* NOTIF-S1: permission settle + page click/close */
    notif_tick();
    /* CLIP-S1: read/share settle + clipboardchange */
    clip_tick();
    /* CRED-S1: consent dialog settle */
    cred_tick();
    /* PAY-S1: payment sheet events */
    pay_tick();
    /* WEBUSB-S1: picker settle + BT notify + NFC */
    webusb_tick();
    /* MSESSION-S1: media actions + DPIP close (also
       pumped from the ui.c main loop for shade/lock) */
    msession_tick();
    /* SPEECH-S1: utterance queue + recognition */
    speech_tick();
    /* FILEAPI-S1: picker / permission settle */
    fa_tick();
    /* MIDI-S1: sysex settle + scheduled sends +
       note generator + pad connect + vibration */
    midi_tick();
    /* SERIAL-S1: picker settle + sensor reply +
       HID inputreport echo */
    serial_tick();
    /* RECORD-S1: permission settle + recorder frames */
    record_tick();
    /* BGSYNC-S1: bgfetch progress delivery */
    bgsync_tick();
    /* SENSOR-S1: generic sensor readings */
    sensor_tick();
    /* NAV-S1: toolbar traverse + view transition pump */
    nav_tick();
    /* POP-S1: queued toggle/close events */
    pop_tick();
    /* SHADOW-S1: queued slotchange events */
    shadow_tick();
    /* OBSERVER-S1: IO/RO entries + host-side MO diff */
    observer_tick();
    /* PERF-S1: PerformanceObserver delivery */
    perf_tick();
    /* A11Y-S1: matchMedia change + live regions */
    a11y_tick();
    /* INPUT-S1: got/lostpointercapture delivery */
    input_tick();
    /* SEL-S1: selectionchange delivery */
    sel_tick();
    /* IFRAME-S1: frame scan/navigation, load events,
       postMessage delivery */
    iframe_tick();
    /* CSP-S1: violation events + report-uri POSTs,
       and CSP-blocked WebSocket error/close */
    csp_tick();
    coop_tick(); /* COOPCOEP-S1: report flush */
    {
        int wi;
        for (wi = 0; wi < JS_WS_MAXCONN; wi++) {
            struct js_ws_conn *w = &g_ws_conns[wi];
            if (w->used && w->csp_blocked) {
                int id = w->id;
                w->csp_blocked = 0;
                js_ws_event(id, 2, 0, 0, 0);
                js_ws_event(id, 3, 0, 0, 1006);
            }
        }
    }
    /* RTC-S3: push MediaStream frames to <video> */
    {
        static unsigned char rgba[640 * 480 * 4];
        static unsigned short f565[640 * 480];
        int i;
        for (i = 0; i < 8; i++) {
            int tidx, w = 0, h = 0, kind = 0, fps = 0;
            int en = 0, ended = 0, source = 0;
            long seq = -1;
            const unsigned short *fr;
            if (!g_srcobj_filled[i] ||
                g_srcobj[i].mse_id != -1 ||
                g_srcobj[i].stream_idx < 0)
                continue;
            tidx = record_stream_video_track(
                g_srcobj[i].stream_idx);
            if (tidx < 0)
                continue;
            fr = record_track_frame565(tidx, &w, &h, &seq);
            if (fr) {
                if (seq == g_srcobj[i].frame_seq)
                    continue;
                g_srcobj[i].frame_seq = seq;
                dom_media_stream_frame(g_srcobj[i].node,
                                       fr, w, h);
                continue;
            }
            /* local track preview: generate at track
               size, 10 fps cadence */
            if (record_track_info(tidx, &kind, &w, &h,
                                  &fps, &en, &ended,
                                  &source) != 0 ||
                kind != 1 || w <= 0 || h <= 0)
                continue;
            if (w > 640) w = 640;
            if (h > 480) h = 480;
            seq = (long)(js_host_millis() / 100);
            if (seq == g_srcobj[i].frame_seq)
                continue;
            g_srcobj[i].frame_seq = seq;
            if (record_track_frame_rgba(tidx, (int)seq,
                                        rgba, w, h) != 0)
                continue;
            {
                int x, y;
                for (y = 0; y < h; y++)
                    for (x = 0; x < w; x++) {
                        unsigned char *px =
                            rgba + ((size_t)y * w + x) * 4;
                        f565[y * w + x] =
                            (unsigned short)(
                                ((px[0] >> 3) << 11) |
                                ((px[1] >> 2) << 5) |
                                (px[2] >> 3));
                    }
            }
            dom_media_stream_frame(g_srcobj[i].node,
                                   f565, w, h);
        }
    }
    if (g_js_nav_set)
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
        {
            /* RESIDUAL-S2: the callback runs as its
               registering document */
            int saved_frame =
                iframe_set_cur_frame(t->frame);
            js_invoke((void *)js_call_body, &job,
                      (void *)(g_js_stack +
                               (1 << 20)));
            iframe_set_cur_frame(saved_frame);
        }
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
