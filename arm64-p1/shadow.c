/* shadow.c - SHADOW-S1: Shadow DOM + Custom Elements
 * subset.
 *
 * Compiled in the BUILD_UI float group (QuickJS
 * cluster). The host engine (registry, flat tree,
 * serializer expansion, style rewriting) lives in
 * ui.c; this file is the JS surface.
 *
 * Scope (stated, honest boundaries):
 * - customElements.define/get/whenDefined with name
 *   validation (must contain a hyphen, reserved names
 *   rejected, duplicate name or constructor rejected
 *   NotSupportedError). Customized built-ins
 *   (options.extends) are rejected NotSupportedError.
 * - Upgrade: elements already in the document (light
 *   or shadow trees) upgrade synchronously inside
 *   define(); detached elements upgrade on insertion;
 *   createElement of a defined tag and `new MyEl()`
 *   construct directly. The constructor runs with
 *   `this` bound to the pre-created element wrapper
 *   (attachShadow inside the constructor works, the
 *   common pattern). Reaction timing is synchronous
 *   where the spec queues microtasks (stated).
 * - Lifecycle: connectedCallback /
 *   disconnectedCallback on insert/remove/move
 *   (appendChild/append/prepend/insertAdjacentHTML/
 *   innerHTML/textContent replacement, shadowRoot
 *   appendChild/append/innerHTML), and
 *   attributeChangedCallback for observedAttributes
 *   (setAttribute/removeAttribute, plus existing
 *   attributes at upgrade with oldValue null).
 *   Parser-created elements upgrade at define() time;
 *   a define() in <head> for elements parsed later
 *   upgrades them when the script next mutates or
 *   when define is called again - parser-time upgrade
 *   is not modelled (stated).
 * - attachShadow({mode:"open"|"closed"}) on custom
 *   elements and the spec's attachable tag list;
 *   second attach and bad mode throw. shadowRoot
 *   getter returns the root for open, null for
 *   closed (the attachShadow return value keeps
 *   access either way, as in the spec).
 * - ShadowRoot surface: host, mode, innerHTML,
 *   textContent, children, querySelector(All),
 *   getElementById, appendChild, append, removeChild,
 *   add/removeEventListener, dispatchEvent.
 * - Slots: default + named assignment, fallback
 *   content, assignedNodes/assignedElements
 *   ({flatten} honoured one level), assignedSlot,
 *   slotchange queued to the tick pump (assignment
 *   changes from light-child insert/remove, slot
 *   attribute changes, shadow content changes).
 * - :host / :host(sel) / ::slotted(sel) via the
 *   ui.c serializer rewrite; style isolation for
 *   <style> elements both ways. External <link>
 *   sheets are not rewritten (stated leak).
 * - Declarative shadow DOM: <template
 *   shadowrootmode="open|closed"> is consumed at
 *   realm install, before page scripts run.
 *   shadowrootdelegatesfocus and friends are not
 *   modelled (stated).
 * - Events: composed/bubbles honoured in the shared
 *   dispatch walk with retargeting and composedPath;
 *   arbitrary event names register and dispatch
 *   (Event/CustomEvent constructors provided).
 *   Capture phase is not modelled (stated, as
 *   before).
 * - HTMLElement/Element globals: HTMLElement is the
 *   custom-element base (its prototype is the shared
 *   element prototype); Element is present but not
 *   directly constructible.
 *
 * Caps (stated): 32 definitions, 8 observed
 * attributes each, 16 whenDefined waiters, 32 shadow
 * roots (ui.c). Page realm only - worker/SW realms
 * have no customElements (stated). Errors are plain
 * Error objects carrying the DOM name, the house
 * style (no DOMException class).
 *
 * All per-page state lives in g_sh, which joins the
 * TAB-S2 live-page blob via shadow_live_table.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "quickjs.h"

typedef unsigned long long u64;
extern void js_host_marker(const char *text);
/* jsrun.c bridges */
extern JSValue js_el_wrap_node(int node);
extern int js_el_node_of(JSValueConst v);
extern JSValue js_el_proto_value(JSContext *ctx);
extern int js_listener_add(int node, const char *type,
                           JSValue fn);
extern int js_listener_remove(int node,
                              const char *type,
                              JSValue fn);
extern void js_dom_event_named(int node,
                               const char *type);
extern JSValue js_dispatch_to(JSContext *ctx, int node,
                              JSValue ev);
extern void js_report_exc(JSContext *ctx);
/* ui.c DOM + shadow engine */
extern int dom_node_count(void);
extern void dom_tag_name(int n, char *buf, int cap);
extern int dom_parent(int n);
extern int dom_child0(int n);
extern int dom_next_sib(int n);
extern int dom_elem_child0(int n);
extern int dom_elem_next(int n);
extern int dom_get_attr(int n, const char *name,
                        char *buf, int cap);
extern int dom_create_elem(const char *tag);
extern int dom_create_text(const char *text);
extern int dom_append_child(int parent, int child);
extern int dom_attach_at(int parent, int child, int ref);
extern int dom_remove_child(int parent, int child);
extern int dom_html_get(int n, char *buf, int cap);
extern void dom_html_set(int n, const char *html);
extern int dom_text_get(int n, char *buf, int cap);
extern void dom_text_set(int n, const char *text);
extern int dom_query_all(const char *sel, int scope,
                         int *out, int cap);
extern int dom_root_of(int n);
extern int dom_is_connected(int n);
extern int dom_node_dead(int n);
extern int shadow_is_root(int n);
extern int shadow_host_root(int host);
extern int shadow_host_mode(int host);
extern int shadow_root_host(int root);
extern int shadow_host_attach(int host, int mode);
extern int shadow_assigned_slot(int node);
extern int shadow_slot_assigned(int slot, int *out,
                                int cap, int elems_only);
extern void dom_note_mutation(void);

#define CE_MAX 32
#define CE_OBS_MAX 8
#define CE_WAIT_MAX 16
#define SH_NODES 2048 /* mirrors DOM_MAXNODES */

struct ce_def {
    char name[24];
    JSValue ctor;
    int nobs;
    char obs[CE_OBS_MAX][24];
    int used;
};
struct ce_wait {
    char name[24];
    JSValue resolve;
    int used;
};
struct shadow_state {
    JSContext *ctx;
    struct ce_def defs[CE_MAX];
    int ndefs;
    struct ce_wait waits[CE_WAIT_MAX];
    JSValue ce_obj;       /* customElements */
    JSValue htmlel_ctor;  /* HTMLElement */
    JSValue element_ctor; /* Element */
    JSValue sr_proto;     /* ShadowRoot prototype */
    JSValue doc_obj;      /* document (getRootNode) */
    int pending_node;     /* constructor trick */
    unsigned char upgraded[SH_NODES]; /* def index + 1 */
    int slotchange_q[32];
    int nslotchange;
    int sr_cache_node[32];
    JSValue sr_cache_val[32];
    int walk_depth; /* lifecycle reentrancy guard */
};
static struct shadow_state g_sh;
static JSClassID shadow_root_class_id;

static void sh_marker(const char *what, long a)
{
    char buf[96];
    snprintf(buf, sizeof buf, "shadow %s %ld", what, a);
    js_host_marker(buf);
}
static JSValue sh_throw(JSContext *ctx, const char *name,
                        const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return JS_Throw(ctx, e);
}
static void sh_lower(char *dst, const char *src, int cap)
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
static int sh_def_by_name(const char *name)
{
    int i;
    for (i = 0; i < g_sh.ndefs; i++)
        if (g_sh.defs[i].used &&
            strcmp(g_sh.defs[i].name, name) == 0)
            return i;
    return -1;
}
static int sh_def_of_node(int node)
{
    if (node <= 0 || node >= SH_NODES)
        return -1;
    return g_sh.upgraded[node] ?
               (int)g_sh.upgraded[node] - 1 :
               -1;
}
/* call a lifecycle callback if present; exceptions
   are reported, never propagated (the reaction
   queue rule) */
static void sh_call_lifecycle(int node, const char *name,
                              int argc, JSValue *argv)
{
    JSContext *ctx = g_sh.ctx;
    JSValue el, fn, r;
    if (!ctx)
        return;
    el = js_el_wrap_node(node);
    if (JS_IsNull(el) || JS_IsException(el)) {
        JS_FreeValue(ctx, el);
        return;
    }
    fn = JS_GetPropertyStr(ctx, el, name);
    if (JS_IsFunction(ctx, fn)) {
        r = JS_Call(ctx, fn, el, argc, argv);
        if (JS_IsException(r))
            js_report_exc(ctx);
        JS_FreeValue(ctx, r);
    } else if (JS_IsException(fn)) {
        js_report_exc(ctx);
    }
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, el);
}
static void sh_fire_connected(int node)
{
    sh_call_lifecycle(node, "connectedCallback", 0, 0);
}
static void sh_fire_disconnected(int node)
{
    sh_call_lifecycle(node, "disconnectedCallback", 0, 0);
}
static void sh_fire_attr(int node, const char *name,
                         const char *oldv,
                         const char *newv)
{
    JSContext *ctx = g_sh.ctx;
    JSValue args[3];
    args[0] = JS_NewString(ctx, name);
    args[1] = oldv ? JS_NewString(ctx, oldv) : JS_NULL;
    args[2] = newv ? JS_NewString(ctx, newv) : JS_NULL;
    sh_call_lifecycle(node, "attributeChangedCallback", 3,
                      args);
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, args[1]);
    JS_FreeValue(ctx, args[2]);
}
/* queue slotchange for every slot in root's tree */
static void sh_queue_slotchange_root(int root)
{
    int out[64], n, i, k;
    if (root < 0)
        return;
    n = dom_query_all("slot", root, out, 64);
    for (i = 0; i < n; i++) {
        for (k = 0; k < g_sh.nslotchange; k++)
            if (g_sh.slotchange_q[k] == out[i])
                break;
        if (k == g_sh.nslotchange &&
            g_sh.nslotchange < 32)
            g_sh.slotchange_q[g_sh.nslotchange++] =
                out[i];
    }
}
static void sh_queue_slotchange_for_child(int node)
{
    int p = dom_parent(node), root;
    if (p <= 0)
        return;
    root = shadow_host_root(p);
    if (root >= 0)
        sh_queue_slotchange_root(root);
}
void shadow_tick(void)
{
    int q[32], n, i;
    if (!g_sh.ctx || !g_sh.nslotchange)
        return;
    n = g_sh.nslotchange;
    memcpy(q, g_sh.slotchange_q, sizeof(int) * (size_t)n);
    g_sh.nslotchange = 0;
    for (i = 0; i < n; i++)
        if (!dom_node_dead(q[i]))
            js_dom_event_named(q[i], "slotchange");
}
/* upgrade one element to its definition: prototype
   swap, constructor with this = the wrapper,
   attributeChanged for existing observed attributes,
   connected when connected. Returns 1 when the
   element is (now) upgraded. */
static int sh_upgrade(int node, int di)
{
    JSContext *ctx = g_sh.ctx;
    struct ce_def *d = &g_sh.defs[di];
    JSValue el, proto, r;
    int i, saved_pending;
    if (!ctx || node <= 0 || node >= SH_NODES)
        return 0;
    if (g_sh.upgraded[node])
        return 1;
    el = js_el_wrap_node(node);
    if (JS_IsNull(el) || JS_IsException(el)) {
        JS_FreeValue(ctx, el);
        return 0;
    }
    g_sh.upgraded[node] = (unsigned char)(di + 1);
    proto = JS_GetPropertyStr(ctx, d->ctor, "prototype");
    if (JS_IsObject(proto))
        JS_SetPrototype(ctx, el, proto);
    JS_FreeValue(ctx, proto);
    saved_pending = g_sh.pending_node;
    g_sh.pending_node = node;
    r = JS_CallConstructor(ctx, d->ctor, 0, 0);
    g_sh.pending_node = saved_pending;
    if (JS_IsException(r))
        js_report_exc(ctx);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, el);
    for (i = 0; i < d->nobs; i++) {
        char val[512];
        if (dom_get_attr(node, d->obs[i], val,
                         (int)sizeof val) >= 0)
            sh_fire_attr(node, d->obs[i], 0, val);
    }
    if (dom_is_connected(node))
        sh_fire_connected(node);
    sh_marker("upgrade", node);
    return 1;
}
static int sh_maybe_upgrade(int node)
{
    char tag[24];
    int di;
    if (node <= 0 || dom_node_dead(node))
        return 0;
    if (g_sh.upgraded[node])
        return 1;
    dom_tag_name(node, tag, (int)sizeof tag);
    if (!strchr(tag, '-'))
        return 0;
    di = sh_def_by_name(tag);
    if (di < 0)
        return 0;
    return sh_upgrade(node, di);
}
/* walk a subtree (light children + shadow content of
   hosts inside it). mode 1: inserted (upgrade +
   connected); mode 2: collect upgraded elements
   into out. */
static void sh_walk(int node, int mode, int *out, int cap,
                    int *cnt, int depth)
{
    int c, root;
    if (node <= 0 || depth > 128 ||
        dom_node_dead(node))
        return;
    if (mode == 1) {
        int was = g_sh.upgraded[node] != 0;
        sh_maybe_upgrade(node);
        if (was && g_sh.upgraded[node] &&
            dom_is_connected(node))
            sh_fire_connected(node);
    } else if (mode == 2) {
        if (g_sh.upgraded[node] && *cnt < cap)
            out[(*cnt)++] = node;
    }
    for (c = dom_child0(node); c >= 0; c = dom_next_sib(c))
        sh_walk(c, mode, out, cap, cnt, depth + 1);
    root = shadow_host_root(node);
    if (root >= 0)
        for (c = dom_child0(root); c >= 0;
             c = dom_next_sib(c))
            sh_walk(c, mode, out, cap, cnt, depth + 1);
}
/* jsrun hook: subtree rooted at node was just
   inserted (appendChild/append/prepend/
   insertAdjacentHTML/innerHTML/shadow append) */
void shadow_subtree_inserted(int node)
{
    int dummy = 0;
    if (!g_sh.ctx || node <= 0)
        return;
    if (g_sh.walk_depth > 32)
        return;
    g_sh.walk_depth++;
    sh_queue_slotchange_for_child(node);
    sh_walk(node, 1, 0, 0, &dummy, 0);
    g_sh.walk_depth--;
}
/* jsrun hook: collect upgraded elements in the
   subtree BEFORE removal (include_self for
   removeChild, descendants only for innerHTML /
   textContent replacement). Returns the count. */
int shadow_collect(int node, int include_self, int *out,
                   int cap)
{
    int cnt = 0, c, root;
    if (!g_sh.ctx || node <= 0)
        return 0;
    sh_queue_slotchange_for_child(node);
    if (include_self) {
        sh_walk(node, 2, out, cap, &cnt, 0);
    } else {
        for (c = dom_child0(node); c >= 0;
             c = dom_next_sib(c))
            sh_walk(c, 2, out, cap, &cnt, 0);
        root = shadow_host_root(node);
        if (root >= 0)
            for (c = dom_child0(root); c >= 0;
                 c = dom_next_sib(c))
                sh_walk(c, 2, out, cap, &cnt, 0);
    }
    return cnt;
}
void shadow_fire_disconnected(int *nodes, int n)
{
    int i;
    if (!g_sh.ctx)
        return;
    if (g_sh.walk_depth > 32)
        return;
    g_sh.walk_depth++;
    /* no is_connected guard: a move (appendChild to a
       new parent) fires disconnected then connected
       even though the node is connected again by the
       time this runs - the spec reaction order */
    for (i = 0; i < n; i++)
        sh_fire_disconnected(nodes[i]);
    g_sh.walk_depth--;
}
/* jsrun hook: setAttribute/removeAttribute landed */
void shadow_attr_changed(int node, const char *name,
                         const char *oldv,
                         const char *newv)
{
    int di, i;
    if (!g_sh.ctx || node <= 0)
        return;
    if (strcmp(name, "slot") == 0)
        sh_queue_slotchange_for_child(node);
    di = sh_def_of_node(node);
    if (di < 0)
        return;
    for (i = 0; i < g_sh.defs[di].nobs; i++)
        if (strcmp(g_sh.defs[di].obs[i], name) == 0) {
            sh_fire_attr(node, name, oldv, newv);
            return;
        }
}

/* ---------- customElements registry ---------- */
static int sh_valid_name(const char *name)
{
    static const char *reserved[] = {
        "annotation-xml", "color-profile", "font-face",
        "font-face-src", "font-face-uri",
        "font-face-format", "font-face-name",
        "missing-glyph", 0
    };
    int i, hyphen = 0;
    if (!name[0] || name[0] < 'a' || name[0] > 'z')
        return 0;
    for (i = 0; name[i]; i++) {
        char c = name[i];
        if (c == '-')
            hyphen = 1;
        else if (!((c >= 'a' && c <= 'z') ||
                   (c >= '0' && c <= '9') || c == '.' ||
                   c == '_'))
            return 0;
    }
    if (!hyphen || i >= 24)
        return 0;
    for (i = 0; reserved[i]; i++)
        if (strcmp(name, reserved[i]) == 0)
            return 0;
    return 1;
}
static JSValue sh_ce_define(JSContext *ctx,
                            JSValueConst this_val,
                            int argc,
                            JSValueConst *argv)
{
    const char *nm;
    char name[24];
    struct ce_def *d;
    JSValue obs, len_v;
    int i, di, guard;
    (void)this_val;
    if (argc < 2)
        return JS_ThrowTypeError(
            ctx, "define requires a name and constructor");
    nm = JS_ToCString(ctx, argv[0]);
    if (!nm)
        return JS_EXCEPTION;
    sh_lower(name, nm, (int)sizeof name);
    JS_FreeCString(ctx, nm);
    if (!sh_valid_name(name))
        return sh_throw(ctx, "SyntaxError",
                        "invalid custom element name");
    if (!JS_IsFunction(ctx, argv[1]))
        return JS_ThrowTypeError(
            ctx, "constructor must be a function");
    if (argc >= 3 && JS_IsObject(argv[2])) {
        JSValue ext =
            JS_GetPropertyStr(ctx, argv[2], "extends");
        int has = !JS_IsUndefined(ext) && !JS_IsNull(ext);
        JS_FreeValue(ctx, ext);
        if (has)
            return sh_throw(
                ctx, "NotSupportedError",
                "customized built-in elements are not "
                "supported");
    }
    if (sh_def_by_name(name) >= 0)
        return sh_throw(ctx, "NotSupportedError",
                        "name already defined");
    for (i = 0; i < g_sh.ndefs; i++)
        if (g_sh.defs[i].used &&
            JS_VALUE_GET_OBJ(g_sh.defs[i].ctor) ==
                JS_VALUE_GET_OBJ(argv[1]))
            return sh_throw(ctx, "NotSupportedError",
                            "constructor already used");
    if (g_sh.ndefs >= CE_MAX)
        return sh_throw(ctx, "NotSupportedError",
                        "too many definitions (cap 32)");
    di = g_sh.ndefs++;
    d = &g_sh.defs[di];
    memset(d, 0, sizeof *d);
    strcpy(d->name, name);
    d->ctor = JS_DupValue(ctx, argv[1]);
    d->used = 1;
    obs = JS_GetPropertyStr(ctx, argv[1],
                            "observedAttributes");
    if (JS_IsObject(obs)) {
        len_v = JS_GetPropertyStr(ctx, obs, "length");
        {
            int len = 0;
            JS_ToInt32(ctx, &len, len_v);
            for (i = 0; i < len && d->nobs < CE_OBS_MAX;
                 i++) {
                JSValue item = JS_GetPropertyUint32(
                    ctx, obs, (uint32_t)i);
                const char *s = JS_ToCString(ctx, item);
                if (s) {
                    sh_lower(d->obs[d->nobs], s, 24);
                    if (d->obs[d->nobs][0])
                        d->nobs++;
                    JS_FreeCString(ctx, s);
                }
                JS_FreeValue(ctx, item);
            }
        }
        JS_FreeValue(ctx, len_v);
    } else if (JS_IsException(obs)) {
        js_report_exc(ctx);
    }
    JS_FreeValue(ctx, obs);
    sh_marker("define", di);
    /* resolve whenDefined waiters */
    for (i = 0; i < CE_WAIT_MAX; i++) {
        if (g_sh.waits[i].used &&
            strcmp(g_sh.waits[i].name, name) == 0) {
            JSValue r = JS_Call(ctx, g_sh.waits[i].resolve,
                                JS_UNDEFINED, 1, &d->ctor);
            JS_FreeValue(ctx, r);
            JS_FreeValue(ctx, g_sh.waits[i].resolve);
            g_sh.waits[i].used = 0;
        }
    }
    /* upgrade connected elements of this tag (light
       and shadow trees); constructors may add more,
       so rescan until quiet */
    for (guard = 0; guard < 8; guard++) {
        int progressed = 0, n, total = dom_node_count();
        for (n = 1; n < total; n++) {
            char tag[24];
            if (dom_node_dead(n) || g_sh.upgraded[n])
                continue;
            dom_tag_name(n, tag, (int)sizeof tag);
            if (strcmp(tag, name) != 0)
                continue;
            if (!dom_is_connected(n))
                continue;
            sh_upgrade(n, di);
            progressed = 1;
        }
        if (!progressed)
            break;
    }
    return JS_UNDEFINED;
}
static JSValue sh_ce_get(JSContext *ctx,
                         JSValueConst this_val, int argc,
                         JSValueConst *argv)
{
    const char *nm;
    char name[24];
    int di;
    (void)this_val;
    if (argc < 1)
        return JS_UNDEFINED;
    nm = JS_ToCString(ctx, argv[0]);
    if (!nm)
        return JS_EXCEPTION;
    sh_lower(name, nm, (int)sizeof name);
    JS_FreeCString(ctx, nm);
    di = sh_def_by_name(name);
    if (di < 0)
        return JS_UNDEFINED;
    return JS_DupValue(ctx, g_sh.defs[di].ctor);
}
static JSValue sh_ce_when_defined(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    const char *nm;
    char name[24];
    int di, i;
    JSValue resolving[2], prom;
    (void)this_val;
    if (argc < 1)
        return JS_ThrowTypeError(
            ctx, "whenDefined requires a name");
    nm = JS_ToCString(ctx, argv[0]);
    if (!nm)
        return JS_EXCEPTION;
    sh_lower(name, nm, (int)sizeof name);
    JS_FreeCString(ctx, nm);
    prom = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(prom))
        return prom;
    if (!sh_valid_name(name)) {
        JSValue e = JS_NewError(ctx), r;
        JS_SetPropertyStr(ctx, e, "name",
                          JS_NewString(ctx, "SyntaxError"));
        r = JS_Call(ctx, resolving[1], JS_UNDEFINED, 1,
                    &e);
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, e);
        JS_FreeValue(ctx, resolving[0]);
        JS_FreeValue(ctx, resolving[1]);
        return prom;
    }
    di = sh_def_by_name(name);
    if (di >= 0) {
        JSValue r = JS_Call(ctx, resolving[0],
                            JS_UNDEFINED, 1,
                            &g_sh.defs[di].ctor);
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, resolving[0]);
        JS_FreeValue(ctx, resolving[1]);
        return prom;
    }
    for (i = 0; i < CE_WAIT_MAX; i++)
        if (!g_sh.waits[i].used) {
            strcpy(g_sh.waits[i].name, name);
            g_sh.waits[i].resolve = resolving[0];
            g_sh.waits[i].used = 1;
            JS_FreeValue(ctx, resolving[1]);
            return prom;
        }
    JS_FreeValue(ctx, resolving[0]);
    JS_FreeValue(ctx, resolving[1]);
    return prom; /* waiter cap: never settles (stated) */
}
/* ---------- HTMLElement / Element ---------- */
static JSValue sh_htmlel_ctor(JSContext *ctx,
                              JSValueConst new_target,
                              int argc,
                              JSValueConst *argv)
{
    int i, node;
    JSValue el, proto;
    (void)argc;
    (void)argv;
    if (g_sh.pending_node > 0) {
        node = g_sh.pending_node;
        g_sh.pending_node = -1;
        return js_el_wrap_node(node);
    }
    /* new MyEl(): the definition whose constructor is
       the new target */
    for (i = 0; i < g_sh.ndefs; i++) {
        if (!g_sh.defs[i].used)
            continue;
        if (JS_VALUE_GET_OBJ(g_sh.defs[i].ctor) !=
            JS_VALUE_GET_OBJ(new_target))
            continue;
        node = dom_create_elem(g_sh.defs[i].name);
        if (node < 0)
            return JS_ThrowOutOfMemory(ctx);
        el = js_el_wrap_node(node);
        proto = JS_GetPropertyStr(ctx, new_target,
                                  "prototype");
        if (JS_IsObject(proto))
            JS_SetPrototype(ctx, el, proto);
        JS_FreeValue(ctx, proto);
        if (node < SH_NODES)
            g_sh.upgraded[node] = (unsigned char)(i + 1);
        return el;
    }
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
static JSValue sh_element_ctor(JSContext *ctx,
                               JSValueConst new_target,
                               int argc,
                               JSValueConst *argv)
{
    (void)new_target;
    (void)argc;
    (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
/* document.createElement hook: defined tags
   construct through their constructor */
JSValue shadow_create_element(JSContext *ctx,
                              const char *tag,
                              int *handled)
{
    char name[24];
    int di, node;
    *handled = 0;
    sh_lower(name, tag, (int)sizeof name);
    di = sh_def_by_name(name);
    if (di < 0)
        return JS_UNDEFINED;
    *handled = 1;
    node = dom_create_elem(name);
    if (node < 0)
        return JS_NULL;
    sh_upgrade(node, di);
    return js_el_wrap_node(node);
}
/* ---------- attachShadow / shadowRoot ---------- */
static int sh_attachable(const char *tag)
{
    static const char *ok[] = {
        "article", "aside", "blockquote", "body", "div",
        "footer", "h1", "h2", "h3", "h4", "h5", "h6",
        "header", "main", "nav", "p", "section", "span",
        0
    };
    int i;
    if (strchr(tag, '-'))
        return 1;
    for (i = 0; ok[i]; i++)
        if (strcmp(tag, ok[i]) == 0)
            return 1;
    return 0;
}
JSValue shadow_root_wrap(int root);
JSValue shadow_attach_el(JSContext *ctx, int node,
                         JSValueConst opts)
{
    char tag[24];
    JSValue mv;
    const char *ms;
    int mode, root;
    if (!JS_IsObject(opts))
        return JS_ThrowTypeError(
            ctx, "attachShadow requires an options "
                 "object");
    mv = JS_GetPropertyStr(ctx, opts, "mode");
    ms = JS_ToCString(ctx, mv);
    mode = 0;
    if (ms && strcmp(ms, "open") == 0)
        mode = 1;
    else if (ms && strcmp(ms, "closed") == 0)
        mode = 2;
    JS_FreeCString(ctx, ms);
    JS_FreeValue(ctx, mv);
    if (!mode)
        return JS_ThrowTypeError(
            ctx, "attachShadow mode must be \"open\" or "
                 "\"closed\"");
    dom_tag_name(node, tag, (int)sizeof tag);
    if (!sh_attachable(tag))
        return sh_throw(ctx, "NotSupportedError",
                        "element cannot have a shadow "
                        "root");
    if (shadow_host_root(node) >= 0)
        return sh_throw(ctx, "NotSupportedError",
                        "shadow root already attached");
    root = shadow_host_attach(node, mode);
    if (root < 0)
        return sh_throw(ctx, "NotSupportedError",
                        "shadow root cap reached (32)");
    return shadow_root_wrap(root);
}
JSValue shadow_root_get_el(JSContext *ctx, int node)
{
    int root = shadow_host_root(node);
    (void)ctx;
    if (root < 0 || shadow_host_mode(node) != 1)
        return JS_NULL; /* none, or closed */
    return shadow_root_wrap(root);
}
/* getRootNode(): shadow root, document, or the
   topmost detached ancestor element */
JSValue shadow_get_root_node_el(JSContext *ctx, int node)
{
    int r = dom_root_of(node);
    (void)ctx;
    if (r > 0 && shadow_is_root(r))
        return shadow_root_wrap(r);
    if (r == 0)
        return JS_DupValue(ctx, g_sh.doc_obj);
    if (r > 0)
        return js_el_wrap_node(r);
    return JS_NULL;
}
JSValue shadow_assigned_slot_el(JSContext *ctx, int node)
{
    int slot = shadow_assigned_slot(node);
    (void)ctx;
    if (slot < 0)
        return JS_NULL;
    return js_el_wrap_node(slot);
}
/* assignedNodes/assignedElements on a slot element;
   flatten replaces assigned slots by their assigned
   nodes (one level stated, applied recursively) */
static void sh_assigned_flat(JSContext *ctx, JSValue arr,
                             int *idx, int slot,
                             int elems_only, int flatten,
                             int depth)
{
    static int nodes[512];
    int n, i;
    if (depth > 8)
        return;
    n = shadow_slot_assigned(slot, nodes, 512,
                             elems_only);
    if (n == 0) {
        /* flatten with nothing assigned: the slot's
           fallback children, themselves flattened */
        int c;
        for (c = dom_child0(slot); c >= 0;
             c = dom_next_sib(c)) {
            char ct[24];
            dom_tag_name(c, ct, (int)sizeof ct);
            if (elems_only && ct[0] == '#')
                continue;
            if (flatten && strcmp(ct, "slot") == 0) {
                sh_assigned_flat(ctx, arr, idx, c,
                                 elems_only, flatten,
                                 depth + 1);
                continue;
            }
            JS_SetPropertyUint32(
                ctx, arr, (uint32_t)(*idx)++,
                js_el_wrap_node(c));
        }
        return;
    }
    for (i = 0; i < n; i++) {
        char tag[24];
        dom_tag_name(nodes[i], tag, (int)sizeof tag);
        if (flatten && strcmp(tag, "slot") == 0 &&
            dom_root_of(nodes[i]) > 0) {
            int before = *idx;
            sh_assigned_flat(ctx, arr, idx, nodes[i],
                             elems_only, flatten,
                             depth + 1);
            if (*idx > before)
                continue;
            /* no assigned content: fall through to the
               slot's fallback children */
            {
                int c;
                for (c = dom_child0(nodes[i]); c >= 0;
                     c = dom_next_sib(c)) {
                    char ct[24];
                    dom_tag_name(c, ct, (int)sizeof ct);
                    if (elems_only && ct[0] == '#')
                        continue;
                    JS_SetPropertyUint32(
                        ctx, arr, (uint32_t)(*idx)++,
                        js_el_wrap_node(c));
                }
            }
            continue;
        }
        JS_SetPropertyUint32(ctx, arr,
                             (uint32_t)(*idx)++,
                             js_el_wrap_node(nodes[i]));
    }
}
JSValue shadow_assigned_nodes_el(JSContext *ctx, int node,
                                 JSValueConst opts,
                                 int elems_only)
{
    char tag[24];
    JSValue arr;
    int idx = 0, flatten = 0;
    dom_tag_name(node, tag, (int)sizeof tag);
    if (strcmp(tag, "slot") != 0)
        return JS_UNDEFINED; /* not a slot element */
    if (JS_IsObject(opts)) {
        JSValue fv = JS_GetPropertyStr(ctx, opts,
                                       "flatten");
        flatten = JS_ToBool(ctx, fv) == 1;
        JS_FreeValue(ctx, fv);
    }
    arr = JS_NewArray(ctx);
    if (flatten) {
        sh_assigned_flat(ctx, arr, &idx, node,
                         elems_only, 1, 0);
    } else {
        static int nodes[512];
        int n = shadow_slot_assigned(node, nodes, 512,
                                     elems_only);
        int i;
        for (i = 0; i < n; i++)
            JS_SetPropertyUint32(
                ctx, arr, (uint32_t)idx++,
                js_el_wrap_node(nodes[i]));
    }
    return arr;
}

/* ---------- ShadowRoot object ---------- */
static int sh_root_node(JSContext *ctx,
                        JSValueConst this_val)
{
    void *op = JS_GetOpaque(this_val,
                            shadow_root_class_id);
    (void)ctx;
    if (!op)
        return -1;
    return (int)(uintptr_t)op - 1;
}
JSValue shadow_root_wrap(int root)
{
    JSContext *ctx = g_sh.ctx;
    JSValue o;
    int i, slot = -1;
    if (!ctx || root < 0)
        return JS_NULL;
    for (i = 0; i < 32; i++) {
        if (g_sh.sr_cache_node[i] == root)
            return JS_DupValue(ctx,
                               g_sh.sr_cache_val[i]);
        if (slot < 0 && g_sh.sr_cache_node[i] == 0)
            slot = i;
    }
    o = JS_NewObjectClass(ctx, shadow_root_class_id);
    if (JS_IsException(o))
        return o;
    JS_SetOpaque(o, (void *)(uintptr_t)(root + 1));
    if (slot >= 0) {
        g_sh.sr_cache_node[slot] = root;
        g_sh.sr_cache_val[slot] = JS_DupValue(ctx, o);
    }
    return o;
}
static JSValue sh_sr_host_get(JSContext *ctx,
                              JSValueConst this_val)
{
    int root = sh_root_node(ctx, this_val);
    int host = root >= 0 ? shadow_root_host(root) : -1;
    if (host < 0)
        return JS_NULL;
    return js_el_wrap_node(host);
}
static JSValue sh_sr_mode_get(JSContext *ctx,
                              JSValueConst this_val)
{
    int root = sh_root_node(ctx, this_val);
    int host = root >= 0 ? shadow_root_host(root) : -1;
    return JS_NewString(
        ctx, host >= 0 && shadow_host_mode(host) == 2
                 ? "closed"
                 : "open");
}
static JSValue sh_sr_html_get(JSContext *ctx,
                              JSValueConst this_val)
{
    int root = sh_root_node(ctx, this_val);
    static char buf[96 * 1024];
    if (root < 0)
        return JS_NewString(ctx, "");
    if (dom_html_get(root, buf, (int)sizeof buf) < 0)
        buf[0] = 0;
    return JS_NewString(ctx, buf);
}
static JSValue sh_sr_html_set(JSContext *ctx,
                              JSValueConst this_val,
                              JSValueConst arg)
{
    int root = sh_root_node(ctx, this_val);
    const char *html;
    int before, n, total;
    static int gone[256];
    int ngone;
    if (root < 0)
        return JS_UNDEFINED;
    html = JS_ToCString(ctx, arg);
    if (!html)
        return JS_EXCEPTION;
    ngone = shadow_collect(root, 0, gone, 256);
    before = dom_node_count();
    dom_html_set(root, html);
    JS_FreeCString(ctx, html);
    shadow_fire_disconnected(gone, ngone);
    total = dom_node_count();
    for (n = before; n < total; n++) {
        char tag[24];
        dom_tag_name(n, tag, (int)sizeof tag);
        if (tag[0] != '#' && dom_parent(n) == root)
            shadow_subtree_inserted(n);
    }
    sh_queue_slotchange_root(root);
    return JS_UNDEFINED;
}
static JSValue sh_sr_text_get(JSContext *ctx,
                              JSValueConst this_val)
{
    int root = sh_root_node(ctx, this_val);
    static char buf[16384];
    if (root < 0)
        return JS_NewString(ctx, "");
    if (dom_text_get(root, buf, (int)sizeof buf) < 0)
        buf[0] = 0;
    return JS_NewString(ctx, buf);
}
static JSValue sh_sr_text_set(JSContext *ctx,
                              JSValueConst this_val,
                              JSValueConst arg)
{
    int root = sh_root_node(ctx, this_val);
    const char *text;
    static int gone[256];
    int ngone;
    if (root < 0)
        return JS_UNDEFINED;
    text = JS_ToCString(ctx, arg);
    if (!text)
        return JS_EXCEPTION;
    ngone = shadow_collect(root, 0, gone, 256);
    dom_text_set(root, text);
    JS_FreeCString(ctx, text);
    shadow_fire_disconnected(gone, ngone);
    sh_queue_slotchange_root(root);
    return JS_UNDEFINED;
}
static JSValue sh_sr_children_get(JSContext *ctx,
                                  JSValueConst this_val)
{
    int root = sh_root_node(ctx, this_val), c, i = 0;
    JSValue arr = JS_NewArray(ctx);
    if (root < 0)
        return arr;
    for (c = dom_elem_child0(root); c >= 0;
         c = dom_elem_next(c))
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i++,
                             js_el_wrap_node(c));
    return arr;
}
static JSValue sh_sr_qs(JSContext *ctx,
                        JSValueConst this_val, int argc,
                        JSValueConst *argv)
{
    int root = sh_root_node(ctx, this_val);
    const char *sel;
    int out[1];
    JSValue r = JS_NULL;
    if (root < 0 || argc < 1)
        return JS_NULL;
    sel = JS_ToCString(ctx, argv[0]);
    if (!sel)
        return JS_EXCEPTION;
    if (dom_query_all(sel, root, out, 1) > 0)
        r = js_el_wrap_node(out[0]);
    JS_FreeCString(ctx, sel);
    return r;
}
static JSValue sh_sr_qsa(JSContext *ctx,
                         JSValueConst this_val, int argc,
                         JSValueConst *argv)
{
    int root = sh_root_node(ctx, this_val);
    const char *sel;
    static int out[256];
    int n, i;
    JSValue arr = JS_NewArray(ctx);
    if (root < 0 || argc < 1)
        return arr;
    sel = JS_ToCString(ctx, argv[0]);
    if (!sel)
        return JS_EXCEPTION;
    n = dom_query_all(sel, root, out, 256);
    JS_FreeCString(ctx, sel);
    for (i = 0; i < n; i++)
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i,
                             js_el_wrap_node(out[i]));
    return arr;
}
static JSValue sh_sr_byid(JSContext *ctx,
                          JSValueConst this_val, int argc,
                          JSValueConst *argv)
{
    int root = sh_root_node(ctx, this_val);
    const char *id;
    char sel[80];
    int out[1];
    JSValue r = JS_NULL;
    if (root < 0 || argc < 1)
        return JS_NULL;
    id = JS_ToCString(ctx, argv[0]);
    if (!id)
        return JS_EXCEPTION;
    sel[0] = '#';
    sh_lower(sel + 1, id, (int)sizeof sel - 1);
    /* id values are case-sensitive; sh_lower would
       break mixed-case ids, so copy verbatim */
    {
        int i;
        for (i = 0; id[i] && i < 78; i++)
            sel[1 + i] = id[i];
        sel[1 + i] = 0;
    }
    JS_FreeCString(ctx, id);
    if (dom_query_all(sel, root, out, 1) > 0)
        r = js_el_wrap_node(out[0]);
    return r;
}
/* shared insert path for root appendChild/append */
static int sh_sr_insert(int root, int child, int ref)
{
    int was = dom_is_connected(child);
    static int gone[256];
    int ngone = 0;
    if (was)
        ngone = shadow_collect(child, 1, gone, 256);
    if (dom_attach_at(root, child, ref) != 0)
        return -1;
    if (was)
        shadow_fire_disconnected(gone, ngone);
    shadow_subtree_inserted(child);
    sh_queue_slotchange_root(root);
    return 0;
}
static JSValue sh_sr_append_child(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    int root = sh_root_node(ctx, this_val), child;
    if (root < 0 || argc < 1)
        return JS_NULL;
    child = js_el_node_of(argv[0]);
    if (child < 0)
        return JS_ThrowTypeError(
            ctx, "appendChild: node required");
    if (sh_sr_insert(root, child, -1) != 0)
        return JS_ThrowTypeError(
            ctx, "appendChild: cannot insert");
    return JS_DupValue(ctx, argv[0]);
}
static JSValue sh_sr_append(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    int root = sh_root_node(ctx, this_val), i;
    if (root < 0)
        return JS_UNDEFINED;
    for (i = 0; i < argc && i < 16; i++) {
        int child = js_el_node_of(argv[i]);
        if (child < 0) {
            const char *s = JS_ToCString(ctx, argv[i]);
            if (!s)
                continue;
            child = dom_create_text(s);
            JS_FreeCString(ctx, s);
        }
        if (child >= 0)
            sh_sr_insert(root, child, -1);
    }
    return JS_UNDEFINED;
}
static JSValue sh_sr_remove_child(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    int root = sh_root_node(ctx, this_val), child;
    static int gone[256];
    int ngone;
    if (root < 0 || argc < 1)
        return JS_NULL;
    child = js_el_node_of(argv[0]);
    if (child < 0 || dom_parent(child) != root)
        return JS_ThrowTypeError(
            ctx, "removeChild: not a child of this node");
    ngone = shadow_collect(child, 1, gone, 256);
    if (dom_remove_child(root, child) != 0)
        return JS_ThrowTypeError(
            ctx, "removeChild: not a child of this node");
    shadow_fire_disconnected(gone, ngone);
    sh_queue_slotchange_root(root);
    return JS_DupValue(ctx, argv[0]);
}
static JSValue sh_sr_add_listener(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc,
                                  JSValueConst *argv)
{
    int root = sh_root_node(ctx, this_val);
    const char *ty;
    if (root < 0 || argc < 2 ||
        !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    ty = JS_ToCString(ctx, argv[0]);
    if (ty) {
        js_listener_add(root, ty, argv[1]);
        JS_FreeCString(ctx, ty);
    }
    return JS_UNDEFINED;
}
static JSValue sh_sr_remove_listener(JSContext *ctx,
                                     JSValueConst this_val,
                                     int argc,
                                     JSValueConst *argv)
{
    int root = sh_root_node(ctx, this_val);
    const char *ty;
    if (root < 0 || argc < 2)
        return JS_UNDEFINED;
    ty = JS_ToCString(ctx, argv[0]);
    if (ty) {
        js_listener_remove(root, ty, argv[1]);
        JS_FreeCString(ctx, ty);
    }
    return JS_UNDEFINED;
}
static JSValue sh_sr_dispatch(JSContext *ctx,
                              JSValueConst this_val,
                              int argc,
                              JSValueConst *argv)
{
    int root = sh_root_node(ctx, this_val);
    if (root < 0 || argc < 1 || !JS_IsObject(argv[0]))
        return JS_ThrowTypeError(
            ctx, "dispatchEvent: event object required");
    return js_dispatch_to(ctx, root, argv[0]);
}
static const JSCFunctionListEntry sh_sr_proto_funcs[] = {
    JS_CGETSET_DEF("host", sh_sr_host_get, 0),
    JS_CGETSET_DEF("mode", sh_sr_mode_get, 0),
    JS_CGETSET_DEF("innerHTML", sh_sr_html_get,
                   sh_sr_html_set),
    JS_CGETSET_DEF("textContent", sh_sr_text_get,
                   sh_sr_text_set),
    JS_CGETSET_DEF("children", sh_sr_children_get, 0),
    JS_CFUNC_DEF("querySelector", 1, sh_sr_qs),
    JS_CFUNC_DEF("querySelectorAll", 1, sh_sr_qsa),
    JS_CFUNC_DEF("getElementById", 1, sh_sr_byid),
    JS_CFUNC_DEF("appendChild", 1, sh_sr_append_child),
    JS_CFUNC_DEF("append", 1, sh_sr_append),
    JS_CFUNC_DEF("removeChild", 1, sh_sr_remove_child),
    JS_CFUNC_DEF("addEventListener", 2,
                 sh_sr_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2,
                 sh_sr_remove_listener),
    JS_CFUNC_DEF("dispatchEvent", 1, sh_sr_dispatch),
};
/* ---------- Event / CustomEvent ---------- */
static JSValue sh_event_ctor(JSContext *ctx,
                             JSValueConst new_target,
                             int argc,
                             JSValueConst *argv, int magic)
{
    JSValue ev;
    const char *type;
    int bubbles = 0, cancelable = 0, composed = 0;
    (void)new_target;
    if (argc < 1)
        return JS_ThrowTypeError(
            ctx, "Event constructor requires a type");
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue v;
        v = JS_GetPropertyStr(ctx, argv[1], "bubbles");
        bubbles = JS_ToBool(ctx, v) == 1;
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "cancelable");
        cancelable = JS_ToBool(ctx, v) == 1;
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "composed");
        composed = JS_ToBool(ctx, v) == 1;
        JS_FreeValue(ctx, v);
    }
    ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type",
                      JS_NewString(ctx, type));
    JS_FreeCString(ctx, type);
    JS_SetPropertyStr(ctx, ev, "bubbles",
                      JS_NewBool(ctx, bubbles));
    JS_SetPropertyStr(ctx, ev, "cancelable",
                      JS_NewBool(ctx, cancelable));
    JS_SetPropertyStr(ctx, ev, "composed",
                      JS_NewBool(ctx, composed));
    JS_SetPropertyStr(ctx, ev, "defaultPrevented",
                      JS_FALSE);
    JS_SetPropertyStr(ctx, ev, "target", JS_NULL);
    JS_SetPropertyStr(ctx, ev, "currentTarget", JS_NULL);
    if (magic) { /* CustomEvent */
        JSValue detail = JS_NULL;
        if (argc >= 2 && JS_IsObject(argv[1])) {
            detail = JS_GetPropertyStr(ctx, argv[1],
                                       "detail");
            if (JS_IsUndefined(detail)) {
                JS_FreeValue(ctx, detail);
                detail = JS_NULL;
            }
        }
        JS_SetPropertyStr(ctx, ev, "detail", detail);
    }
    return ev;
}
/* ---------- declarative shadow DOM ---------- */
static void sh_declarative_scan(void)
{
    static int out[64];
    int n, i;
    n = dom_query_all("template[shadowrootmode]", 0, out,
                      64);
    for (i = 0; i < n; i++) {
        int tpl = out[i], parent, mode, root, c;
        char mv[16];
        if (dom_node_dead(tpl))
            continue;
        parent = dom_parent(tpl);
        if (parent <= 0 ||
            shadow_host_root(parent) >= 0)
            continue; /* spec: leave the template */
        if (dom_get_attr(tpl, "shadowrootmode", mv,
                         (int)sizeof mv) < 0)
            continue;
        mode = strcmp(mv, "closed") == 0 ? 2 :
               strcmp(mv, "open") == 0   ? 1 :
                                           0;
        if (!mode)
            continue;
        root = shadow_host_attach(parent, mode);
        if (root < 0)
            continue;
        while ((c = dom_child0(tpl)) >= 0) {
            if (dom_attach_at(root, c, -1) != 0)
                break;
        }
        dom_remove_child(parent, tpl);
        sh_queue_slotchange_root(root);
        sh_marker("declarative", parent);
    }
    if (n > 0)
        dom_note_mutation();
}
/* ---------- install / teardown / live ---------- */
void shadow_install(JSContext *ctx, JSRuntime *rt,
                    JSValue glob)
{
    JSValue el_proto, ctor;
    int i;
    static const JSCFunctionListEntry ce_funcs[] = {
        JS_CFUNC_DEF("define", 2, sh_ce_define),
        JS_CFUNC_DEF("get", 1, sh_ce_get),
        JS_CFUNC_DEF("whenDefined", 1,
                     sh_ce_when_defined),
    };
    memset(&g_sh, 0, sizeof g_sh);
    g_sh.ctx = ctx;
    g_sh.pending_node = -1;
    g_sh.ce_obj = JS_UNDEFINED;
    g_sh.htmlel_ctor = JS_UNDEFINED;
    g_sh.element_ctor = JS_UNDEFINED;
    g_sh.sr_proto = JS_UNDEFINED;
    g_sh.doc_obj = JS_GetPropertyStr(ctx, glob,
                                     "document");
    for (i = 0; i < 32; i++)
        g_sh.sr_cache_val[i] = JS_UNDEFINED;
    /* ShadowRoot class + proto */
    {
        JSClassDef def;
        JS_NewClassID(&shadow_root_class_id);
        memset(&def, 0, sizeof def);
        def.class_name = "ShadowRoot";
        JS_NewClass(rt, shadow_root_class_id, &def);
    }
    g_sh.sr_proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, g_sh.sr_proto, sh_sr_proto_funcs,
        (int)(sizeof sh_sr_proto_funcs /
              sizeof sh_sr_proto_funcs[0]));
    JS_SetClassProto(ctx, shadow_root_class_id,
                     JS_DupValue(ctx, g_sh.sr_proto));
    /* customElements */
    g_sh.ce_obj = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, g_sh.ce_obj, ce_funcs,
        (int)(sizeof ce_funcs / sizeof ce_funcs[0]));
    JS_SetPropertyStr(ctx, glob, "customElements",
                      JS_DupValue(ctx, g_sh.ce_obj));
    /* HTMLElement: prototype is the shared element
       prototype, so plain elements are instanceof
       HTMLElement and class extends works */
    el_proto = js_el_proto_value(ctx);
    ctor = JS_NewCFunction2(ctx, sh_htmlel_ctor,
                            "HTMLElement", 0,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, el_proto));
    g_sh.htmlel_ctor = ctor;
    JS_SetPropertyStr(ctx, glob, "HTMLElement",
                      JS_DupValue(ctx, ctor));
    ctor = JS_NewCFunction2(ctx, sh_element_ctor,
                            "Element", 0,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, el_proto));
    g_sh.element_ctor = ctor;
    JS_SetPropertyStr(ctx, glob, "Element",
                      JS_DupValue(ctx, ctor));
    JS_FreeValue(ctx, el_proto);
    /* Event / CustomEvent (plain-object events, the
       house model) */
    ctor = JS_NewCFunctionMagic(
        ctx, sh_event_ctor, "Event", 1,
        JS_CFUNC_constructor_magic, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_NewObject(ctx));
    JS_SetPropertyStr(ctx, glob, "Event", ctor);
    ctor = JS_NewCFunctionMagic(
        ctx, sh_event_ctor, "CustomEvent", 1,
        JS_CFUNC_constructor_magic, 1);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_NewObject(ctx));
    JS_SetPropertyStr(ctx, glob, "CustomEvent", ctor);
    sh_declarative_scan();
    sh_marker("install", 0);
}
void shadow_end_page(void)
{
    int i;
    if (g_sh.ctx) {
        JSContext *ctx = g_sh.ctx;
        for (i = 0; i < g_sh.ndefs; i++)
            if (g_sh.defs[i].used)
                JS_FreeValue(ctx, g_sh.defs[i].ctor);
        for (i = 0; i < CE_WAIT_MAX; i++)
            if (g_sh.waits[i].used)
                JS_FreeValue(ctx, g_sh.waits[i].resolve);
        for (i = 0; i < 32; i++)
            if (g_sh.sr_cache_node[i])
                JS_FreeValue(ctx, g_sh.sr_cache_val[i]);
        if (!JS_IsUndefined(g_sh.ce_obj))
            JS_FreeValue(ctx, g_sh.ce_obj);
        if (!JS_IsUndefined(g_sh.htmlel_ctor))
            JS_FreeValue(ctx, g_sh.htmlel_ctor);
        if (!JS_IsUndefined(g_sh.element_ctor))
            JS_FreeValue(ctx, g_sh.element_ctor);
        if (!JS_IsUndefined(g_sh.sr_proto))
            JS_FreeValue(ctx, g_sh.sr_proto);
        if (!JS_IsUndefined(g_sh.doc_obj))
            JS_FreeValue(ctx, g_sh.doc_obj);
    }
    memset(&g_sh, 0, sizeof g_sh);
    g_sh.pending_node = -1;
    g_sh.ce_obj = JS_UNDEFINED;
    g_sh.htmlel_ctor = JS_UNDEFINED;
    g_sh.element_ctor = JS_UNDEFINED;
    g_sh.sr_proto = JS_UNDEFINED;
    g_sh.doc_obj = JS_UNDEFINED;
    for (i = 0; i < 32; i++)
        g_sh.sr_cache_val[i] = JS_UNDEFINED;
}
void *shadow_live_table(int *size)
{
    *size = (int)sizeof g_sh;
    return &g_sh;
}
