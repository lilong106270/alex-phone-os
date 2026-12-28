/* pwa.c - PWA-S1: Web App Manifest + install subset,
 * page (JS) side.  The host engine (manifest fetch/parse,
 * installability, launcher registry, standalone chrome,
 * persistence) lives in ui.c; this file owns the JS
 * surface:
 *
 *  - beforeinstallprompt: fired from pwa_tick (js_tick
 *    host context) once ui.c has fetched+parsed the
 *    manifest and judged the page installable (secure
 *    context, name/short_name, >=192px icon, display
 *    standalone/minimal-ui/fullscreen, start_url inside
 *    scope, an ACTIVE service worker covering the scope,
 *    not already installed).  The event object carries
 *    platforms=["web"], preventDefault(), prompt() and
 *    userChoice.  prompt() shows the native install
 *    dialog (ui.c overlay); the user's tap resolves
 *    userChoice {outcome:"accepted"|"dismissed",
 *    platform:"web"} and, on accept, ui.c installs the
 *    app into the launcher and queues appinstalled.
 *    prompt() is single-use: a second call rejects
 *    InvalidStateError (stated).  If the page never
 *    calls prompt(), the browser menu still offers
 *    install (ui.c), same dialog.
 *  - appinstalled: fired after a successful install.
 *  - matchMedia: minimal MediaQueryList subset -
 *    (display-mode: browser|standalone|minimal-ui|
 *    fullscreen) answered from the real launch mode,
 *    plus (orientation: portrait|landscape),
 *    (width)/(min-width)/(max-width)/(height) against
 *    the 1008x2032 CSS viewport, comma lists, not/only,
 *    screen/all types.  Unknown features poison the
 *    query to false (CSS rule).  addEventListener/
 *    addListener/onchange accept registration; change
 *    events are not fired (display mode only changes
 *    across launches, stated).
 *  - BeforeInstallPromptEvent / MediaQueryList
 *    constructors: illegal-ctor surface.
 *  - navigator.getInstalledRelatedApps: absent (stated,
 *    not faked).
 *
 * Window addEventListener is wrapped (chained to the
 * DEVICE-S1 registry installed before us) so
 * beforeinstallprompt/appinstalled listeners land here
 * and everything else keeps its old home.
 *
 * Per-page state joins the TAB-S2 live blob via
 * pwa_live_table.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "quickjs.h"

typedef unsigned long long u64;
extern void js_host_marker(const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);

/* ui.c host bridge */
extern int pwa_host_bip_pending(void);   /* consume: 1 once */
extern int pwa_host_installed_pending(void);
extern int pwa_host_prompt_show(void);   /* 1 = dialog up */
extern int pwa_host_prompt_result(void); /* -1 pend 0 no 1 yes */
extern int pwa_host_display_mode(void);
extern int a11y_host_prefs(void); /* A11Y-S1 */  /* 0 browser 1 standalone
                                            2 minimal-ui 3 fullscreen */

#define PWA_MAX_LISTEN 16

struct pwa_listener {
    char type[24];
    JSValue fn;
};
struct pwa_state {
    JSContext *ctx;
    JSValue glob;
    JSValue prev_add;    /* chained window addEventListener */
    JSValue prev_remove;
    struct pwa_listener listen[PWA_MAX_LISTEN];
    int nlisten;
    JSValue bip_event;   /* the fired event object */
    JSValue uc_resolve;  /* userChoice resolver */
    int prompt_used;
    int uc_settled;
};
static struct pwa_state g_pwa;

static void pwa_marker(const char *what, long a)
{
    char buf[96];
    snprintf(buf, sizeof buf, "PWA %s %ld", what, a);
    js_host_marker(buf);
}

static JSValue pwa_dom_error(JSContext *ctx, const char *name,
                             const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name", JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return e;
}
static JSValue pwa_promise(JSContext *ctx, JSValue val,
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
static void pwa_set_str(JSContext *ctx, JSValue o,
                        const char *k, const char *v)
{
    JS_SetPropertyStr(ctx, o, k, JS_NewString(ctx, v));
}
static void pwa_set_bool(JSContext *ctx, JSValue o,
                         const char *k, int v)
{
    JS_SetPropertyStr(ctx, o, k, JS_NewBool(ctx, v));
}

/* ---------- event dispatch ---------- */
struct pwa_dispatch {
    char type[24];
    JSValue ev;
};
static void pwa_dispatch_body(void *arg)
{
    struct pwa_dispatch *d = arg;
    JSContext *ctx = g_pwa.ctx;
    int i;
    if (!ctx)
        return;
    for (i = 0; i < g_pwa.nlisten; i++) {
        JSValue r;
        if (strcmp(g_pwa.listen[i].type, d->type))
            continue;
        r = JS_Call(ctx, g_pwa.listen[i].fn, g_pwa.glob, 1,
                    &d->ev);
        JS_FreeValue(ctx, r);
    }
    /* on<type> handler property */
    {
        char prop[32];
        JSValue fn;
        snprintf(prop, sizeof prop, "on%s", d->type);
        fn = JS_GetPropertyStr(ctx, g_pwa.glob, prop);
        if (JS_IsFunction(ctx, fn)) {
            JSValue r = JS_Call(ctx, fn, g_pwa.glob, 1,
                                &d->ev);
            JS_FreeValue(ctx, r);
        }
        JS_FreeValue(ctx, fn);
    }
}
static void pwa_fire(const char *type, JSValue ev)
{
    struct pwa_dispatch d;
    snprintf(d.type, sizeof d.type, "%s", type);
    d.ev = ev;
    js_burst_call(pwa_dispatch_body, &d);
}

/* ---------- BeforeInstallPromptEvent ---------- */
static JSValue pwa_bip_prevent(JSContext *ctx,
                               JSValueConst this_val, int argc,
                               JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    pwa_marker("preventDefault", 0);
    return JS_UNDEFINED;
}
static JSValue pwa_bip_prompt(JSContext *ctx,
                              JSValueConst this_val, int argc,
                              JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    if (g_pwa.prompt_used)
        return pwa_promise(
            ctx,
            pwa_dom_error(ctx, "InvalidStateError",
                          "prompt() already used"),
            1);
    g_pwa.prompt_used = 1;
    if (!pwa_host_prompt_show())
        return pwa_promise(
            ctx,
            pwa_dom_error(ctx, "InvalidStateError",
                          "no installable app"),
            1);
    pwa_marker("prompt", 1);
    return pwa_promise(ctx, JS_UNDEFINED, 0);
}
static JSValue pwa_make_bip(JSContext *ctx)
{
    JSValue ev = JS_NewObject(ctx);
    JSValue plats = JS_NewArray(ctx);
    JSValue prom, ctor, exec;
    /* userChoice: a real promise settled by the tap */
    static const char *exec_src =
        "(function(res){window.__pwa_uc_resolve=res;})";
    pwa_set_str(ctx, ev, "type", "beforeinstallprompt");
    pwa_set_bool(ctx, ev, "bubbles", 0);
    pwa_set_bool(ctx, ev, "cancelable", 1);
    pwa_set_bool(ctx, ev, "isTrusted", 1);
    JS_SetPropertyUint32(ctx, plats, 0,
                         JS_NewString(ctx, "web"));
    JS_SetPropertyStr(ctx, ev, "platforms", plats);
    JS_SetPropertyStr(
        ctx, ev, "preventDefault",
        JS_NewCFunction(ctx, pwa_bip_prevent,
                        "preventDefault", 0));
    JS_SetPropertyStr(
        ctx, ev, "prompt",
        JS_NewCFunction(ctx, pwa_bip_prompt, "prompt", 0));
    ctor = JS_GetPropertyStr(ctx, g_pwa.glob, "Promise");
    exec = JS_Eval(ctx, exec_src, strlen(exec_src),
                   "pwa", JS_EVAL_TYPE_GLOBAL);
    prom = JS_CallConstructor(ctx, ctor, 1, &exec);
    JS_FreeValue(ctx, exec);
    JS_FreeValue(ctx, ctor);
    g_pwa.uc_resolve =
        JS_GetPropertyStr(ctx, g_pwa.glob,
                          "__pwa_uc_resolve");
    JS_SetPropertyStr(ctx, g_pwa.glob, "__pwa_uc_resolve",
                      JS_UNDEFINED);
    JS_SetPropertyStr(ctx, ev, "userChoice", prom);
    return ev;
}
static void pwa_settle_uc(int accepted)
{
    JSContext *ctx = g_pwa.ctx;
    JSValue choice, r;
    if (!ctx || g_pwa.uc_settled ||
        !JS_IsFunction(ctx, g_pwa.uc_resolve))
        return;
    g_pwa.uc_settled = 1;
    choice = JS_NewObject(ctx);
    pwa_set_str(ctx, choice, "outcome",
                accepted ? "accepted" : "dismissed");
    pwa_set_str(ctx, choice, "platform", "web");
    r = JS_Call(ctx, g_pwa.uc_resolve, JS_UNDEFINED, 1,
                &choice);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, choice);
    pwa_marker("userChoice", accepted);
}

/* ---------- matchMedia subset ---------- */
static const char *pwa_mode_name(int m)
{
    return m == 1 ? "standalone" : m == 2 ? "minimal-ui"
           : m == 3 ? "fullscreen" : "browser";
}
static void mq_skip_ws(const char **p)
{
    while (**p == ' ' || **p == '\t' || **p == '\n')
        (*p)++;
}
static int mq_word(const char **p, char *out, int cap)
{
    int n = 0;
    mq_skip_ws(p);
    while ((**p >= 'a' && **p <= 'z') ||
           (**p >= 'A' && **p <= 'Z') ||
           (**p >= '0' && **p <= '9') || **p == '-') {
        if (n < cap - 1) {
            char c = **p;
            if (c >= 'A' && c <= 'Z')
                c = (char)(c + 32);
            out[n++] = c;
        }
        (*p)++;
    }
    out[n] = 0;
    return n > 0;
}
/* one parenthesised feature; *bad set on unknown/malformed */
static int mq_feature_js(const char **p, int *bad)
{
    char name[32], val[32];
    mq_skip_ws(p);
    if (**p != '(') {
        *bad = 1;
        return 0;
    }
    (*p)++;
    if (!mq_word(p, name, sizeof name)) {
        *bad = 1;
        return 0;
    }
    mq_skip_ws(p);
    val[0] = 0;
    if (**p == ':') {
        (*p)++;
        if (!mq_word(p, val, sizeof val)) {
            /* numeric value */
            int n = 0;
            mq_skip_ws(p);
            while ((**p >= '0' && **p <= '9') ||
                   **p == '.') {
                if (n < 30)
                    val[n++] = **p;
                (*p)++;
            }
            val[n] = 0;
            /* unit */
            {
                char unit[8];
                mq_word(p, unit, sizeof unit);
                if (unit[0] && strcmp(unit, "px"))
                    *bad = 1;
            }
        }
        mq_skip_ws(p);
    }
    if (**p != ')') {
        *bad = 1;
        return 0;
    }
    (*p)++;
    if (!strcmp(name, "display-mode")) {
        if (!val[0])
            return 1;
        return !strcmp(val,
                       pwa_mode_name(
                           pwa_host_display_mode()));
    }
    if (!strcmp(name, "orientation")) {
        if (!val[0])
            return 1;
        return !strcmp(val, "portrait");
    }
    if (!strcmp(name, "width") || !strcmp(name, "height") ||
        !strcmp(name, "min-width") ||
        !strcmp(name, "max-width") ||
        !strcmp(name, "min-height") ||
        !strcmp(name, "max-height")) {
        int isw = strstr(name, "width") != 0;
        int actual = isw ? 1008 : 2032;
        int v = atoi(val);
        if (!val[0])
            return 1;
        if (!strncmp(name, "min-", 4))
            return actual >= v;
        if (!strncmp(name, "max-", 4))
            return actual <= v;
        return actual == v;
    }
    /* A11Y-S1: user preference features, driven by
       the settings toggles through the ui.c bridge
       (bit1 reduced motion, bit2 contrast) */
    if (!strcmp(name, "prefers-reduced-motion")) {
        int on = (a11y_host_prefs() >> 1) & 1;
        if (!val[0])
            return on;
        if (!strcmp(val, "reduce"))
            return on;
        if (!strcmp(val, "no-preference"))
            return !on;
        *bad = 1;
        return 0;
    }
    if (!strcmp(name, "prefers-contrast")) {
        int on = (a11y_host_prefs() >> 2) & 1;
        if (!val[0])
            return on;
        if (!strcmp(val, "more"))
            return on;
        if (!strcmp(val, "no-preference"))
            return !on;
        if (!strcmp(val, "less") ||
            !strcmp(val, "custom"))
            return 0;
        *bad = 1;
        return 0;
    }
    *bad = 1; /* unknown feature poisons (CSS rule) */
    return 0;
}
static int mq_query_js(const char *s)
{
    /* comma list: any alternative true wins */
    const char *p = s;
    for (;;) {
        int negate = 0, bad = 0, result = 1, have = 0;
        char tok[32];
        const char *save;
        mq_skip_ws(&p);
        save = p;
        if (mq_word(&p, tok, sizeof tok)) {
            if (!strcmp(tok, "not"))
                negate = 1;
            else if (!strcmp(tok, "only"))
                ;
            else
                p = save;
        }
        save = p;
        if (mq_word(&p, tok, sizeof tok)) {
            if (!strcmp(tok, "all") ||
                !strcmp(tok, "screen"))
                have = 1;
            else if (!strcmp(tok, "print") ||
                     !strcmp(tok, "speech") ||
                     !strcmp(tok, "tv"))
                result = 0, have = 1;
            else
                p = save;
        }
        for (;;) {
            mq_skip_ws(&p);
            if (*p == 0 || *p == ',')
                break;
            if (have) {
                if (!mq_word(&p, tok, sizeof tok) ||
                    strcmp(tok, "and")) {
                    bad = 1;
                    break;
                }
            }
            if (!mq_feature_js(&p, &bad))
                result = 0;
            if (bad)
                break;
            have = 1;
        }
        if (!bad && (negate ? !result : result))
            return 1;
        mq_skip_ws(&p);
        if (*p != ',')
            return 0;
        p++;
    }
}
static JSValue pwa_mql_noop(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    return JS_UNDEFINED;
}
static JSValue pwa_match_media(JSContext *ctx,
                               JSValueConst this_val, int argc,
                               JSValueConst *argv)
{
    const char *q = "";
    JSValue mql;
    (void)this_val;
    if (argc >= 1)
        q = JS_ToCString(ctx, argv[0]);
    if (!q)
        q = "";
    mql = JS_NewObject(ctx);
    pwa_set_bool(ctx, mql, "matches", mq_query_js(q));
    pwa_set_str(ctx, mql, "media", q);
    JS_SetPropertyStr(ctx, mql, "onchange", JS_NULL);
    JS_SetPropertyStr(
        ctx, mql, "addEventListener",
        JS_NewCFunction(ctx, pwa_mql_noop,
                        "addEventListener", 2));
    JS_SetPropertyStr(
        ctx, mql, "removeEventListener",
        JS_NewCFunction(ctx, pwa_mql_noop,
                        "removeEventListener", 2));
    JS_SetPropertyStr(ctx, mql, "addListener",
                      JS_NewCFunction(ctx, pwa_mql_noop,
                                      "addListener", 1));
    JS_SetPropertyStr(ctx, mql, "removeListener",
                      JS_NewCFunction(ctx, pwa_mql_noop,
                                      "removeListener", 1));
    JS_SetPropertyStr(
        ctx, mql, "dispatchEvent",
        JS_NewCFunction(ctx, pwa_mql_noop, "dispatchEvent",
                        1));
    if (argc >= 1)
        JS_FreeCString(ctx, q);
    return mql;
}

/* ---------- window listener wrap ---------- */
static int pwa_is_ours(const char *t)
{
    return t && (!strcmp(t, "beforeinstallprompt") ||
                 !strcmp(t, "appinstalled"));
}
static JSValue pwa_win_add(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    const char *t = argc >= 1 ? JS_ToCString(ctx, argv[0])
                              : 0;
    if (pwa_is_ours(t) && argc >= 2 &&
        JS_IsFunction(ctx, argv[1])) {
        int i, dup = 0;
        for (i = 0; i < g_pwa.nlisten; i++)
            if (!strcmp(g_pwa.listen[i].type, t) &&
                JS_VALUE_GET_PTR(g_pwa.listen[i].fn) ==
                    JS_VALUE_GET_PTR(argv[1]))
                dup = 1;
        if (!dup && g_pwa.nlisten < PWA_MAX_LISTEN) {
            struct pwa_listener *l =
                &g_pwa.listen[g_pwa.nlisten++];
            snprintf(l->type, sizeof l->type, "%s", t);
            l->fn = JS_DupValue(ctx, argv[1]);
        }
        JS_FreeCString(ctx, t);
        return JS_UNDEFINED;
    }
    if (t)
        JS_FreeCString(ctx, t);
    if (JS_IsFunction(ctx, g_pwa.prev_add)) {
        JSValue r = JS_Call(ctx, g_pwa.prev_add, this_val,
                            argc, argv);
        JS_FreeValue(ctx, r);
    }
    return JS_UNDEFINED;
}
static JSValue pwa_win_remove(JSContext *ctx,
                              JSValueConst this_val, int argc,
                              JSValueConst *argv)
{
    const char *t = argc >= 1 ? JS_ToCString(ctx, argv[0])
                              : 0;
    if (pwa_is_ours(t) && argc >= 2) {
        int i;
        for (i = 0; i < g_pwa.nlisten; i++)
            if (!strcmp(g_pwa.listen[i].type, t) &&
                JS_VALUE_GET_PTR(g_pwa.listen[i].fn) ==
                    JS_VALUE_GET_PTR(argv[1])) {
                JS_FreeValue(ctx, g_pwa.listen[i].fn);
                g_pwa.nlisten--;
                g_pwa.listen[i] =
                    g_pwa.listen[g_pwa.nlisten];
                break;
            }
        JS_FreeCString(ctx, t);
        return JS_UNDEFINED;
    }
    if (t)
        JS_FreeCString(ctx, t);
    if (JS_IsFunction(ctx, g_pwa.prev_remove)) {
        JSValue r = JS_Call(ctx, g_pwa.prev_remove, this_val,
                            argc, argv);
        JS_FreeValue(ctx, r);
    }
    return JS_UNDEFINED;
}

static JSValue pwa_illegal_ctor(JSContext *ctx,
                                JSValueConst new_target,
                                int argc, JSValueConst *argv)
{
    (void)new_target; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}

/* ---------- tick / lifecycle ---------- */
void pwa_tick(void)
{
    if (!g_pwa.ctx)
        return;
    if (pwa_host_bip_pending()) {
        g_pwa.bip_event = pwa_make_bip(g_pwa.ctx);
        pwa_marker("bip", pwa_host_display_mode());
        pwa_fire("beforeinstallprompt", g_pwa.bip_event);
    }
    {
        int r = pwa_host_prompt_result();
        if (r >= 0)
            pwa_settle_uc(r);
    }
    if (pwa_host_installed_pending()) {
        JSValue ev = JS_NewObject(g_pwa.ctx);
        pwa_set_str(g_pwa.ctx, ev, "type", "appinstalled");
        pwa_set_bool(g_pwa.ctx, ev, "bubbles", 0);
        pwa_set_bool(g_pwa.ctx, ev, "cancelable", 0);
        pwa_set_bool(g_pwa.ctx, ev, "isTrusted", 1);
        pwa_marker("appinstalled", 1);
        pwa_fire("appinstalled", ev);
        JS_FreeValue(g_pwa.ctx, ev);
    }
}
void pwa_end_page(void)
{
    int i;
    if (g_pwa.ctx) {
        for (i = 0; i < g_pwa.nlisten; i++)
            JS_FreeValue(g_pwa.ctx, g_pwa.listen[i].fn);
        if (!JS_IsUndefined(g_pwa.glob))
            JS_FreeValue(g_pwa.ctx, g_pwa.glob);
        if (!JS_IsUndefined(g_pwa.prev_add))
            JS_FreeValue(g_pwa.ctx, g_pwa.prev_add);
        if (!JS_IsUndefined(g_pwa.prev_remove))
            JS_FreeValue(g_pwa.ctx, g_pwa.prev_remove);
        if (!JS_IsUndefined(g_pwa.bip_event))
            JS_FreeValue(g_pwa.ctx, g_pwa.bip_event);
        if (!JS_IsUndefined(g_pwa.uc_resolve))
            JS_FreeValue(g_pwa.ctx, g_pwa.uc_resolve);
    }
    memset(&g_pwa, 0, sizeof g_pwa);
    g_pwa.glob = JS_UNDEFINED;
    g_pwa.prev_add = JS_UNDEFINED;
    g_pwa.prev_remove = JS_UNDEFINED;
    g_pwa.bip_event = JS_UNDEFINED;
    g_pwa.uc_resolve = JS_UNDEFINED;
}
void *pwa_live_table(int *size)
{
    *size = (int)sizeof g_pwa;
    return &g_pwa;
}
void pwa_install(JSContext *ctx, JSValue glob)
{
    JSValue ctor;
    memset(&g_pwa, 0, sizeof g_pwa);
    g_pwa.ctx = ctx;
    g_pwa.glob = JS_DupValue(ctx, glob);
    g_pwa.bip_event = JS_UNDEFINED;
    g_pwa.uc_resolve = JS_UNDEFINED;
    g_pwa.prev_add =
        JS_GetPropertyStr(ctx, glob, "addEventListener");
    g_pwa.prev_remove =
        JS_GetPropertyStr(ctx, glob, "removeEventListener");
    JS_SetPropertyStr(ctx, glob, "addEventListener",
                      JS_NewCFunction(ctx, pwa_win_add,
                                      "addEventListener",
                                      2));
    JS_SetPropertyStr(ctx, glob, "removeEventListener",
                      JS_NewCFunction(ctx, pwa_win_remove,
                                      "removeEventListener",
                                      2));
    JS_SetPropertyStr(ctx, glob, "onbeforeinstallprompt",
                      JS_NULL);
    JS_SetPropertyStr(ctx, glob, "onappinstalled", JS_NULL);
    JS_SetPropertyStr(ctx, glob, "matchMedia",
                      JS_NewCFunction(ctx, pwa_match_media,
                                      "matchMedia", 1));
    ctor = JS_NewCFunction2(ctx, pwa_illegal_ctor,
                            "BeforeInstallPromptEvent", 0,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_NewObject(ctx));
    JS_SetPropertyStr(ctx, glob, "BeforeInstallPromptEvent",
                      ctor);
    ctor = JS_NewCFunction2(ctx, pwa_illegal_ctor,
                            "MediaQueryList", 0,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_NewObject(ctx));
    JS_SetPropertyStr(ctx, glob, "MediaQueryList", ctor);
    pwa_marker("install", pwa_host_display_mode());
}
