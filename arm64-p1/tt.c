/* tt.c - TT-S1: Trusted Types + Sanitizer subset.
 *
 * Compiled in the BUILD_UI float group (QuickJS cluster),
 * installed after csp_install so its eval/Function/
 * setTimeout wrappers chain over the CSP gate.
 *
 * Trusted Types surface:
 *  - trustedTypes.createPolicy(name, rules) with
 *    createHTML / createScript / createScriptURL rules
 *    (extra arguments are forwarded to the rule, a
 *    null/undefined rule result becomes the empty
 *    string, a missing rule throws TypeError).  Policy
 *    names follow the spec token grammar; a duplicate
 *    name throws TypeError unless the CSP trusted-types
 *    directive carries 'allow-duplicates'.  When an
 *    enforcing trusted-types directive is present only
 *    the listed names (plus 'none' = no policies) may
 *    be created, the "default" policy included.
 *  - TrustedHTML / TrustedScript / TrustedScriptURL
 *    opaque values (illegal constructor, toString /
 *    valueOf), trustedTypes.isHTML / isScript /
 *    isScriptURL, emptyHTML / emptyScript,
 *    defaultPolicy, getAttributeType / getPropertyType
 *    (the sink table below).
 *  - Sink gates, active only when a policy carries
 *    require-trusted-types-for 'script' (enforcing:
 *    a plain string throws TypeError after recording
 *    a CSP violation; report-only: the violation is
 *    recorded and the string passes).  A default
 *    policy, when present, converts strings through
 *    its matching rule instead of throwing.  Sinks:
 *    Element innerHTML / outerHTML setters,
 *    insertAdjacentHTML, setHTMLUnsafe,
 *    document.write / writeln, iframe srcdoc
 *    (property + setAttribute), script src
 *    (setAttribute + property), eval, Function,
 *    setTimeout / setInterval string form.  Without
 *    the directive strings pass untouched and trusted
 *    values are unwrapped.  A trusted value of the
 *    wrong kind always throws TypeError at a sink.
 *
 * Sanitizer surface (the Sanitizer API subset):
 *  - new Sanitizer(config?) / sanitizer.sanitize(input)
 *    returning a DocumentFragment,
 *    sanitizer.sanitizeFor(tag, input) returning an
 *    element, sanitizer.get() returning the config,
 *    Element.setHTML(input, {sanitizer}) and
 *    Element.setHTMLUnsafe(input) (TrustedHTML sink).
 *  - Config: elements / removeElements / attributes /
 *    removeAttributes name lists (strings, or {name}
 *    objects), comments, dataAttributes.  The default
 *    config drops script/iframe/object/embed/link/
 *    meta/base/title/frame/frameset/applet/style
 *    elements with their children, every on* event
 *    handler attribute, and javascript:/vbscript:/
 *    data:text/html URLs in URL attributes.  With an
 *    elements allowlist, unlisted elements are
 *    unwrapped (children kept) except the dangerous
 *    drop list above, which always drops whole.
 *    With an attributes allowlist only listed
 *    attributes survive (data-* when dataAttributes
 *    is not false); on* attributes never survive.
 *
 * Stated limits: caps 16 policies / 256 trusted
 * values / 32 sanitizers / 48 names per config list;
 * attribute names longer than 15 chars cannot be
 * enumerated for filtering (dom_attr_names cap, the
 * dataset precedent); comments are dropped by the
 * parser before the sanitizer sees them; setHTML
 * does not fire shadow-DOM lifecycle callbacks (the
 * innerHTML setter does); worker realm has no
 * trustedTypes surface; the eval wrapper is indirect
 * (the CSP-S1 precedent).  Per-page state joins the
 * TAB-S2 live blob via tt_live_table.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "quickjs.h"

typedef unsigned long long u64;
extern void js_host_marker(const char *text);
extern int js_el_node_of(JSValueConst v);
extern JSValue js_el_wrap_node(int node);
extern JSValue js_el_proto_value(JSContext *ctx);
/* csp.c TT hooks */
extern int csp_tt_mode(void);
extern int csp_tt_policy_allowed(const char *name,
                                 int *allow_dup);
extern void csp_tt_violation(const char *sink,
                             const char *sample);
/* ui.c host bridge */
extern int dom_parent(int n);
extern int dom_child0(int n);
extern int dom_next_sib(int n);
extern void dom_tag_name(int n, char *buf, int cap);
extern int dom_get_attr(int n, const char *name,
                        char *buf, int cap);
extern void dom_del_attr(int n, const char *name);
extern void dom_html_set(int n, const char *html);
extern int dom_create_elem(const char *tag);
extern int dom_create_frag(void);
extern int dom_detach_node(int n);
extern int dom_attach_at(int parent, int child, int ref);
extern int dom_attr_names(int n, char names[][16],
                          int cap);
extern void dom_note_mutation(void);

#define TT_HTML 0
#define TT_SCRIPT 1
#define TT_SCRIPT_URL 2
#define TT_MAX_POLICIES 16
#define TT_MAX_VALUES 256
#define TT_MAX_SANITIZERS 32
#define TT_MAX_NAMES 48

struct tt_policy {
    int used;
    char name[64];
    JSValue obj;
    JSValue rule[3];
};
struct tt_value {
    int used;
    int kind;
    JSValue str;
};
struct tt_sanitizer {
    int used;
    int has_elements, has_attributes;
    int comments, data_attrs;
    int n_elements, n_remove_elements;
    int n_attributes, n_remove_attributes;
    char elements[TT_MAX_NAMES][24];
    char remove_elements[TT_MAX_NAMES][24];
    char attributes[TT_MAX_NAMES][24];
    char remove_attributes[TT_MAX_NAMES][24];
};
static struct {
    JSContext *ctx;
    JSValue trusted_types;
    JSValue default_policy;
    JSValue orig_eval, orig_func;
    JSValue orig_set_timeout, orig_set_interval;
    int wrapped;
    struct tt_policy policies[TT_MAX_POLICIES];
    struct tt_value values[TT_MAX_VALUES];
    struct tt_sanitizer sanitizers[TT_MAX_SANITIZERS];
} g_tt;
static JSClassID g_tt_class_id[3];
static JSClassID g_san_class_id;
static const char *const tt_kind_names[3] = {
    "TrustedHTML", "TrustedScript", "TrustedScriptURL"
};

static void scopy(char *dst, const char *src, int cap)
{
    int i = 0;
    if (!src) src = "";
    while (src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}
static int ci_eq(const char *a, const char *b)
{
    while (*a && *b) {
        char x = *a++, y = *b++;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
    }
    return *a == *b;
}
static void lower_copy(char *dst, const char *src, int cap)
{
    int i = 0;
    if (!src) src = "";
    while (src[i] && i < cap - 1) {
        char c = src[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        dst[i++] = c;
    }
    dst[i] = 0;
}
static void tt_marker(const char *what, const char *arg)
{
    char buf[192];
    snprintf(buf, sizeof buf, "TT %s %s", what,
             arg ? arg : "");
    js_host_marker(buf);
}

/* ---------- trusted values ---------- */
static JSValue tt_make_value(JSContext *ctx, int kind,
                             JSValue str)
{
    int i;
    JSValue o;
    for (i = 0; i < TT_MAX_VALUES; i++)
        if (!g_tt.values[i].used) break;
    if (i >= TT_MAX_VALUES) {
        JS_FreeValue(ctx, str);
        return JS_ThrowTypeError(
            ctx, "trusted value pool exhausted");
    }
    g_tt.values[i].used = 1;
    g_tt.values[i].kind = kind;
    g_tt.values[i].str = str;
    o = JS_NewObjectClass(ctx, g_tt_class_id[kind]);
    if (JS_IsException(o)) {
        g_tt.values[i].used = 0;
        JS_FreeValue(ctx, str);
        g_tt.values[i].str = JS_UNDEFINED;
        return o;
    }
    JS_SetOpaque(o, (void *)(uintptr_t)(i + 1));
    return o;
}
/* slot index when v is a trusted value of any kind */
static int tt_value_slot(JSValueConst v)
{
    int k;
    for (k = 0; k < 3; k++) {
        void *op = JS_GetOpaque(v, g_tt_class_id[k]);
        if (op) {
            int i = (int)(uintptr_t)op - 1;
            if (i >= 0 && i < TT_MAX_VALUES &&
                g_tt.values[i].used)
                return i;
            return -1;
        }
    }
    return -1;
}
static JSValue tt_value_to_string(JSContext *ctx,
                                  JSValueConst t,
                                  int argc,
                                  JSValueConst *argv)
{
    int i = tt_value_slot(t);
    (void)argc; (void)argv;
    if (i < 0)
        return JS_ThrowTypeError(ctx, "not a trusted value");
    return JS_DupValue(ctx, g_tt.values[i].str);
}
static JSValue tt_illegal_ctor(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
static JSValue tt_is_kind(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv,
                          int magic)
{
    int i;
    (void)t;
    if (argc < 1)
        return JS_FALSE;
    i = tt_value_slot(argv[0]);
    return (i >= 0 && g_tt.values[i].kind == magic)
               ? JS_TRUE : JS_FALSE;
}

/* ---------- policies ---------- */
static int tt_name_valid(const char *name)
{
    /* spec token: [-a-zA-Z0-9#=_/@.%]+ */
    const char *p;
    if (!name || !name[0])
        return 0;
    for (p = name; *p; p++) {
        char c = *p;
        if ((c >= 'a' && c <= 'z') ||
            (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' ||
            c == '#' || c == '=' || c == '_' ||
            c == '/' || c == '@' || c == '.' ||
            c == '%')
            continue;
        return 0;
    }
    return 1;
}
static JSValue tt_policy_create(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv,
                                int magic)
{
    int idx = magic / 4, kind = magic % 4;
    struct tt_policy *pol;
    JSValue rule, res;
    (void)t;
    if (idx < 0 || idx >= TT_MAX_POLICIES ||
        !g_tt.policies[idx].used)
        return JS_ThrowTypeError(ctx, "no such policy");
    pol = &g_tt.policies[idx];
    rule = pol->rule[kind];
    if (!JS_IsFunction(ctx, rule))
        return JS_ThrowTypeError(
            ctx, "policy has no rule for this type");
    res = JS_Call(ctx, rule, JS_UNDEFINED, argc, argv);
    if (JS_IsException(res))
        return res;
    if (JS_IsNull(res) || JS_IsUndefined(res)) {
        JS_FreeValue(ctx, res);
        res = JS_NewString(ctx, "");
    } else if (!JS_IsString(res)) {
        JSValue s = JS_ToString(ctx, res);
        JS_FreeValue(ctx, res);
        if (JS_IsException(s))
            return s;
        res = s;
    }
    return tt_make_value(ctx, kind, res);
}
static JSValue tt_create_policy(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    const char *name;
    char nm[64];
    int i, idx, allow_dup = 0;
    JSValue rules, obj;
    static const char *const rule_names[3] = {
        "createHTML", "createScript", "createScriptURL"
    };
    (void)t;
    if (argc < 1)
        return JS_ThrowTypeError(
            ctx, "createPolicy: name required");
    name = JS_ToCString(ctx, argv[0]);
    if (!name)
        return JS_EXCEPTION;
    scopy(nm, name, (int)sizeof nm);
    JS_FreeCString(ctx, name);
    if (!tt_name_valid(nm) ||
        (int)strlen(nm) >= (int)sizeof nm)
        return JS_ThrowTypeError(
            ctx, "createPolicy: invalid policy name");
    if (!csp_tt_policy_allowed(nm, &allow_dup))
        return JS_ThrowTypeError(
            ctx, "createPolicy: name not allowed by "
                 "the trusted-types directive");
    for (i = 0; i < TT_MAX_POLICIES; i++)
        if (g_tt.policies[i].used &&
            strcmp(g_tt.policies[i].name, nm) == 0 &&
            !allow_dup)
            return JS_ThrowTypeError(
                ctx, "createPolicy: duplicate policy name");
    for (idx = 0; idx < TT_MAX_POLICIES; idx++)
        if (!g_tt.policies[idx].used) break;
    if (idx >= TT_MAX_POLICIES)
        return JS_ThrowTypeError(
            ctx, "createPolicy: policy pool exhausted");
    rules = argc > 1 ? argv[1] : JS_UNDEFINED;
    memset(&g_tt.policies[idx], 0,
           sizeof g_tt.policies[idx]);
    g_tt.policies[idx].used = 1;
    scopy(g_tt.policies[idx].name, nm,
          (int)sizeof g_tt.policies[idx].name);
    obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "name",
                      JS_NewString(ctx, nm));
    for (i = 0; i < 3; i++) {
        JSValue r = JS_UNDEFINED;
        if (JS_IsObject(rules)) {
            r = JS_GetPropertyStr(ctx, rules,
                                  rule_names[i]);
            if (JS_IsException(r)) {
                JS_FreeValue(ctx, obj);
                g_tt.policies[idx].used = 0;
                return r;
            }
            if (!JS_IsFunction(ctx, r)) {
                JS_FreeValue(ctx, r);
                r = JS_UNDEFINED;
            }
        }
        g_tt.policies[idx].rule[i] = r;
        JS_SetPropertyStr(
            ctx, obj, rule_names[i],
            JS_NewCFunctionMagic(ctx, tt_policy_create,
                                 rule_names[i], 1,
                                 JS_CFUNC_generic_magic,
                                 idx * 4 + i));
    }
    g_tt.policies[idx].obj = JS_DupValue(ctx, obj);
    if (strcmp(nm, "default") == 0 &&
        JS_IsNull(g_tt.default_policy)) {
        JS_FreeValue(ctx, g_tt.default_policy);
        g_tt.default_policy = JS_DupValue(ctx, obj);
    }
    tt_marker("policy", nm);
    return obj;
}
static JSValue tt_default_policy_get(JSContext *ctx,
                                     JSValueConst t)
{
    (void)t;
    return JS_DupValue(ctx, g_tt.default_policy);
}
/* sink table for getAttributeType/getPropertyType */
static const char *tt_attr_type(const char *tag,
                                const char *attr)
{
    if (attr[0] == 'o' && attr[1] == 'n' && attr[2])
        return "TrustedScript";
    if (ci_eq(tag, "script") && ci_eq(attr, "src"))
        return "TrustedScriptURL";
    if (ci_eq(tag, "iframe") && ci_eq(attr, "srcdoc"))
        return "TrustedHTML";
    return 0;
}
static JSValue tt_get_attr_type(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    const char *tag, *attr, *r;
    char tg[32], at[32];
    (void)t;
    if (argc < 2)
        return JS_NULL;
    tag = JS_ToCString(ctx, argv[0]);
    attr = JS_ToCString(ctx, argv[1]);
    lower_copy(tg, tag, (int)sizeof tg);
    lower_copy(at, attr, (int)sizeof at);
    JS_FreeCString(ctx, tag);
    JS_FreeCString(ctx, attr);
    r = tt_attr_type(tg, at);
    return r ? JS_NewString(ctx, r) : JS_NULL;
}
static JSValue tt_get_prop_type(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    const char *tag, *prop, *r;
    char tg[32], pr[32];
    (void)t;
    if (argc < 2)
        return JS_NULL;
    tag = JS_ToCString(ctx, argv[0]);
    prop = JS_ToCString(ctx, argv[1]);
    lower_copy(tg, tag, (int)sizeof tg);
    lower_copy(pr, prop, (int)sizeof pr);
    JS_FreeCString(ctx, tag);
    JS_FreeCString(ctx, prop);
    if (ci_eq(pr, "innerhtml") || ci_eq(pr, "outerhtml"))
        r = "TrustedHTML";
    else
        r = tt_attr_type(tg, pr);
    return r ? JS_NewString(ctx, r) : JS_NULL;
}

/* ---------- sink gate ---------- */
/* Convert a sink argument to a plain string value.
   Trusted value of the right kind unwraps; wrong kind
   throws.  A string passes unless require-trusted-
   types-for 'script' is enforcing, in which case the
   default policy converts it or a TypeError is thrown
   (report-only records and passes).  Returns a new
   JS string value or an exception. */
JSValue tt_unwrap(JSContext *ctx, JSValueConst arg,
                  int kind, const char *sink)
{
    int slot = tt_value_slot(arg);
    int mode;
    if (slot >= 0) {
        if (g_tt.values[slot].kind != kind)
            return JS_ThrowTypeError(
                ctx, "trusted value of the wrong type "
                     "at this sink");
        return JS_DupValue(ctx, g_tt.values[slot].str);
    }
    mode = csp_tt_mode();
    if (mode == 0)
        return JS_ToString(ctx, arg);
    /* a default policy converts plain strings; its
       rule also receives the sink name (spec) */
    if (!JS_IsNull(g_tt.default_policy)) {
        int i;
        for (i = 0; i < TT_MAX_POLICIES; i++)
            if (g_tt.policies[i].used &&
                strcmp(g_tt.policies[i].name,
                       "default") == 0)
                break;
        if (i < TT_MAX_POLICIES &&
            JS_IsFunction(ctx,
                          g_tt.policies[i].rule[kind])) {
            JSValue args[4];
            JSValue made;
            args[0] = JS_ToString(ctx, arg);
            if (JS_IsException(args[0]))
                return args[0];
            args[1] = JS_NewString(ctx, sink);
            args[2] = JS_NewString(ctx,
                                   tt_kind_names[kind]);
            args[3] = JS_NewString(ctx, sink);
            made = tt_policy_create(ctx, JS_UNDEFINED, 4,
                                    args, i * 4 + kind);
            JS_FreeValue(ctx, args[0]);
            JS_FreeValue(ctx, args[1]);
            JS_FreeValue(ctx, args[2]);
            JS_FreeValue(ctx, args[3]);
            if (JS_IsException(made))
                return made;
            slot = tt_value_slot(made);
            {
                JSValue s = JS_DupValue(
                    ctx, g_tt.values[slot].str);
                JS_FreeValue(ctx, made);
                return s;
            }
        }
    }
    {
        JSValue s = JS_ToString(ctx, arg);
        const char *cs;
        if (JS_IsException(s))
            return s;
        cs = JS_ToCString(ctx, s);
        csp_tt_violation(sink, cs ? cs : "");
        JS_FreeCString(ctx, cs);
        if (mode == 1) {
            JS_FreeValue(ctx, s);
            tt_marker("blocked", sink);
            {
                char msg[128];
                snprintf(msg, sizeof msg,
                         "This document requires "
                         "'%s' assignment at %s",
                         tt_kind_names[kind], sink);
                return JS_ThrowTypeError(ctx, "%s", msg);
            }
        }
        return s;
    }
}
JSValue tt_unwrap_html(JSContext *ctx, JSValueConst arg,
                       const char *sink)
{
    return tt_unwrap(ctx, arg, TT_HTML, sink);
}
JSValue tt_unwrap_script_url(JSContext *ctx,
                             JSValueConst arg,
                             const char *sink)
{
    return tt_unwrap(ctx, arg, TT_SCRIPT_URL, sink);
}

/* eval / Function / timer string gates: installed only
   when require-trusted-types-for is present (either
   disposition), chaining over the CSP wrapper. */
static JSValue tt_eval_fn(JSContext *ctx,
                          JSValueConst t, int argc,
                          JSValueConst *argv)
{
    JSValue s;
    JSValue r;
    if (argc < 1 || tt_value_slot(argv[0]) < 0) {
        if (argc >= 1 && JS_IsString(argv[0])) {
            s = tt_unwrap(ctx, argv[0], TT_SCRIPT,
                          "eval");
            if (JS_IsException(s))
                return s;
            r = JS_Call(ctx, g_tt.orig_eval, t, 1, &s);
            JS_FreeValue(ctx, s);
            return r;
        }
        return JS_Call(ctx, g_tt.orig_eval, t, argc,
                       argv);
    }
    s = tt_unwrap(ctx, argv[0], TT_SCRIPT, "eval");
    if (JS_IsException(s))
        return s;
    r = JS_Call(ctx, g_tt.orig_eval, t, 1, &s);
    JS_FreeValue(ctx, s);
    return r;
}
static JSValue tt_function_fn(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    JSValue *args;
    JSValue r;
    int i;
    (void)t;
    if (argc < 1)
        return JS_CallConstructor(ctx, g_tt.orig_func,
                                  argc, argv);
    args = (JSValue *)malloc(sizeof(JSValue) *
                             (size_t)argc);
    if (!args)
        return JS_ThrowTypeError(ctx, "out of memory");
    for (i = 0; i < argc; i++)
        args[i] = JS_DupValue(ctx, argv[i]);
    if (JS_IsString(argv[argc - 1]) ||
        tt_value_slot(argv[argc - 1]) >= 0) {
        JSValue s = tt_unwrap(ctx, argv[argc - 1],
                              TT_SCRIPT, "Function");
        if (JS_IsException(s)) {
            for (i = 0; i < argc; i++)
                JS_FreeValue(ctx, args[i]);
            free(args);
            return s;
        }
        JS_FreeValue(ctx, args[argc - 1]);
        args[argc - 1] = s;
    }
    /* orig_func is the CSP constructor wrapper (or the
       native Function): construct, do not call */
    r = JS_CallConstructor(ctx, g_tt.orig_func, argc,
                           args);
    for (i = 0; i < argc; i++)
        JS_FreeValue(ctx, args[i]);
    free(args);
    return r;
}
static JSValue tt_timer_fn(JSContext *ctx,
                           JSValueConst t, int argc,
                           JSValueConst *argv, int magic)
{
    JSValue orig = magic ? g_tt.orig_set_interval
                         : g_tt.orig_set_timeout;
    if (argc >= 1 &&
        (JS_IsString(argv[0]) ||
         tt_value_slot(argv[0]) >= 0)) {
        JSValue s = tt_unwrap(ctx, argv[0], TT_SCRIPT,
                              magic ? "setInterval"
                                    : "setTimeout");
        JSValue *args, r;
        int i;
        if (JS_IsException(s))
            return s;
        args = (JSValue *)malloc(sizeof(JSValue) *
                                 (size_t)argc);
        if (!args) {
            JS_FreeValue(ctx, s);
            return JS_ThrowTypeError(ctx,
                                     "out of memory");
        }
        /* the engine timer takes functions only: a
           trusted script string becomes a function
           body through the (CSP-gated) Function
           constructor */
        if (!JS_IsUndefined(g_tt.orig_func)) {
            JSValue fn = JS_CallConstructor(
                ctx, g_tt.orig_func, 1, &s);
            JS_FreeValue(ctx, s);
            if (JS_IsException(fn)) {
                free(args);
                return fn;
            }
            args[0] = fn;
        } else {
            args[0] = s;
        }
        for (i = 1; i < argc; i++)
            args[i] = JS_DupValue(ctx, argv[i]);
        r = JS_Call(ctx, orig, t, argc, args);
        for (i = 0; i < argc; i++)
            JS_FreeValue(ctx, args[i]);
        free(args);
        return r;
    }
    return JS_Call(ctx, orig, t, argc, argv);
}

/* ---------- Sanitizer ---------- */
static const char *const san_drop_always[] = {
    "script", "iframe", "object", "embed", "link",
    "meta", "base", "title", "frame", "frameset",
    "applet", "style", "noscript", "template",
    "slot", "portal", 0
};
static int name_in_list(char list[][24], int n,
                        const char *name)
{
    int i;
    for (i = 0; i < n; i++)
        if (ci_eq(list[i], name))
            return 1;
    return 0;
}
static int san_is_drop(const char *tag)
{
    int i;
    for (i = 0; san_drop_always[i]; i++)
        if (ci_eq(tag, san_drop_always[i]))
            return 1;
    return 0;
}
static int san_url_bad(const char *attr, const char *val)
{
    const char *p = val;
    char head[24];
    int i = 0;
    if (!ci_eq(attr, "href") && !ci_eq(attr, "src") &&
        !ci_eq(attr, "action") &&
        !ci_eq(attr, "formaction") &&
        !ci_eq(attr, "xlink:href") &&
        !ci_eq(attr, "poster") &&
        !ci_eq(attr, "background") &&
        !ci_eq(attr, "cite") && !ci_eq(attr, "data"))
        return 0;
    /* scheme, ignoring leading space and embedded
       tab/newline (the URL parser strips those) */
    while (*p == ' ' || *p == '\t' || *p == '\n' ||
           *p == '\r')
        p++;
    while (*p && *p != ':' && i < (int)sizeof head - 1) {
        char c = *p++;
        if (c == '\t' || c == '\n' || c == '\r')
            continue;
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        head[i++] = c;
    }
    head[i] = 0;
    if (*p != ':')
        return 0;
    if (strcmp(head, "javascript") == 0 ||
        strcmp(head, "vbscript") == 0 ||
        strcmp(head, "livescript") == 0)
        return 1;
    if (strcmp(head, "data") == 0) {
        /* data:image/ (not svg) in src/poster stays;
           any other data: URL goes */
        const char *rest = p + 1;
        if (ci_eq(attr, "src") ||
            ci_eq(attr, "poster")) {
            char mt[32];
            int j = 0;
            while (rest[j] && rest[j] != ';' &&
                   rest[j] != ',' &&
                   j < (int)sizeof mt - 1) {
                char c = rest[j];
                if (c >= 'A' && c <= 'Z')
                    c = (char)(c + 32);
                mt[j++] = c;
            }
            mt[j] = 0;
            if (strncmp(mt, "image/", 6) == 0 &&
                strcmp(mt, "image/svg+xml") != 0)
                return 0;
        }
        return 1;
    }
    return 0;
}
static void san_filter_attrs(struct tt_sanitizer *san,
                             int node, const char *tag)
{
    char names[32][16];
    int n, i;
    (void)tag;
    n = dom_attr_names(node, names, 32);
    for (i = 0; i < n; i++) {
        char val[512];
        const char *nm = names[i];
        int drop = 0;
        if (nm[0] == 'o' && nm[1] == 'n' && nm[2])
            drop = 1; /* event handlers never survive */
        else if (!san->data_attrs &&
                 nm[0] == 'd' && nm[1] == 'a' &&
                 nm[2] == 't' && nm[3] == 'a' &&
                 nm[4] == '-')
            drop = 1;
        else if (name_in_list(san->remove_attributes,
                              san->n_remove_attributes,
                              nm))
            drop = 1;
        else if (san->has_attributes &&
                 !name_in_list(san->attributes,
                               san->n_attributes, nm) &&
                 !(san->data_attrs &&
                   nm[0] == 'd' && nm[1] == 'a' &&
                   nm[2] == 't' && nm[3] == 'a' &&
                   nm[4] == '-'))
            drop = 1;
        if (!drop &&
            dom_get_attr(node, nm, val,
                         (int)sizeof val) >= 0 &&
            san_url_bad(nm, val))
            drop = 1;
        if (drop)
            dom_del_attr(node, nm);
    }
}
/* recursive walk; children collected before mutation */
static void san_walk(struct tt_sanitizer *san, int node);
/* one element: drop whole, unwrap (children promoted
   and themselves processed), or keep + filter + walk */
static void san_process(struct tt_sanitizer *san,
                        int node, const char *tag)
{
    int parent = dom_parent(node);
    if (parent < 0)
        return;
    if (san_is_drop(tag) ||
        name_in_list(san->remove_elements,
                     san->n_remove_elements, tag)) {
        dom_detach_node(node);
        return;
    }
    if (san->has_elements &&
        !name_in_list(san->elements, san->n_elements,
                      tag)) {
        int gc[512], ng = 0, g;
        for (g = dom_child0(node); g >= 0 && ng < 512;
             g = dom_next_sib(g))
            gc[ng++] = g;
        for (g = 0; g < ng; g++)
            dom_attach_at(parent, gc[g], node);
        dom_detach_node(node);
        for (g = 0; g < ng; g++) {
            char gt[24];
            dom_tag_name(gc[g], gt, (int)sizeof gt);
            if (gt[0] != '#')
                san_process(san, gc[g], gt);
        }
        return;
    }
    san_filter_attrs(san, node, tag);
    san_walk(san, node);
}
static void san_walk(struct tt_sanitizer *san, int node)
{
    int kids[512];
    int nk = 0, c, i;
    for (c = dom_child0(node); c >= 0 && nk < 512;
         c = dom_next_sib(c))
        kids[nk++] = c;
    for (i = 0; i < nk; i++) {
        char tag[24];
        dom_tag_name(kids[i], tag, (int)sizeof tag);
        if (tag[0] == '#')
            continue; /* text stays */
        san_process(san, kids[i], tag);
    }
}
static int san_parse_names(JSContext *ctx, JSValue arr,
                           char list[][24], int *count)
{
    JSValue lenv;
    int len, i;
    *count = 0;
    if (!JS_IsObject(arr))
        return 0;
    lenv = JS_GetPropertyStr(ctx, arr, "length");
    len = 0;
    JS_ToInt32(ctx, &len, lenv);
    JS_FreeValue(ctx, lenv);
    if (len < 0) len = 0;
    if (len > TT_MAX_NAMES) len = TT_MAX_NAMES;
    for (i = 0; i < len; i++) {
        JSValue it = JS_GetPropertyUint32(ctx, arr,
                                         (uint32_t)i);
        const char *s;
        if (JS_IsObject(it)) {
            JSValue nm = JS_GetPropertyStr(ctx, it,
                                          "name");
            s = JS_ToCString(ctx, nm);
            if (s) {
                lower_copy(list[*count], s, 24);
                (*count)++;
            }
            JS_FreeCString(ctx, s);
            JS_FreeValue(ctx, nm);
        } else {
            s = JS_ToCString(ctx, it);
            if (s) {
                lower_copy(list[*count], s, 24);
                (*count)++;
            }
            JS_FreeCString(ctx, s);
        }
        JS_FreeValue(ctx, it);
    }
    return 1;
}
static void san_config_init(struct tt_sanitizer *san,
                            JSContext *ctx,
                            JSValueConst cfg)
{
    memset(san, 0, sizeof *san);
    san->used = 1;
    san->data_attrs = 1;
    if (!JS_IsObject(cfg))
        return;
    {
        JSValue v;
        v = JS_GetPropertyStr(ctx, cfg, "elements");
        if (JS_IsObject(v)) {
            san->has_elements = 1;
            san_parse_names(ctx, v, san->elements,
                            &san->n_elements);
        }
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, cfg,
                              "removeElements");
        if (JS_IsObject(v))
            san_parse_names(ctx, v,
                            san->remove_elements,
                            &san->n_remove_elements);
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, cfg, "attributes");
        if (JS_IsObject(v)) {
            san->has_attributes = 1;
            san_parse_names(ctx, v, san->attributes,
                            &san->n_attributes);
        }
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, cfg,
                              "removeAttributes");
        if (JS_IsObject(v))
            san_parse_names(ctx, v,
                            san->remove_attributes,
                            &san->n_remove_attributes);
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, cfg, "comments");
        san->comments = JS_ToBool(ctx, v) == 1;
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, cfg,
                              "dataAttributes");
        if (!JS_IsUndefined(v))
            san->data_attrs = JS_ToBool(ctx, v) == 1;
        JS_FreeValue(ctx, v);
    }
}
static struct tt_sanitizer *san_of(JSValueConst v)
{
    void *op = JS_GetOpaque(v, g_san_class_id);
    int i;
    if (!op)
        return 0;
    i = (int)(uintptr_t)op - 1;
    if (i < 0 || i >= TT_MAX_SANITIZERS ||
        !g_tt.sanitizers[i].used)
        return 0;
    return &g_tt.sanitizers[i];
}
/* sanitize html text into a fresh fragment node */
static int san_fragment(struct tt_sanitizer *san,
                        const char *html)
{
    int frag = dom_create_frag();
    if (frag < 0)
        return -1;
    dom_html_set(frag, html ? html : "");
    san_walk(san, frag);
    dom_note_mutation();
    return frag;
}
static JSValue san_sanitize(JSContext *ctx,
                            JSValueConst t, int argc,
                            JSValueConst *argv)
{
    struct tt_sanitizer *san = san_of(t);
    JSValue s;
    const char *html;
    int frag;
    if (!san)
        return JS_ThrowTypeError(ctx, "not a Sanitizer");
    if (argc < 1)
        return JS_ThrowTypeError(
            ctx, "sanitize: input required");
    /* a TrustedHTML input is sanitized too (setHTML
       semantics; setHTMLUnsafe is the bypass) */
    if (tt_value_slot(argv[0]) >= 0) {
        int slot = tt_value_slot(argv[0]);
        if (g_tt.values[slot].kind != TT_HTML)
            return JS_ThrowTypeError(
                ctx, "sanitize: wrong trusted type");
        s = JS_DupValue(ctx, g_tt.values[slot].str);
    } else {
        s = JS_ToString(ctx, argv[0]);
        if (JS_IsException(s))
            return s;
    }
    html = JS_ToCString(ctx, s);
    frag = san_fragment(san, html ? html : "");
    JS_FreeCString(ctx, html);
    JS_FreeValue(ctx, s);
    if (frag < 0)
        return JS_ThrowTypeError(ctx, "sanitize failed");
    tt_marker("sanitize", "");
    return js_el_wrap_node(frag);
}
static JSValue san_sanitize_for(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    struct tt_sanitizer *san = san_of(t);
    const char *tag;
    char tg[24];
    JSValue sub[1];
    JSValue fragv;
    int frag, elem, c;
    if (!san)
        return JS_ThrowTypeError(ctx, "not a Sanitizer");
    if (argc < 2)
        return JS_ThrowTypeError(
            ctx, "sanitizeFor: tag and input required");
    tag = JS_ToCString(ctx, argv[0]);
    lower_copy(tg, tag, (int)sizeof tg);
    JS_FreeCString(ctx, tag);
    elem = dom_create_elem(tg);
    if (elem < 0)
        return JS_ThrowTypeError(
            ctx, "sanitizeFor: bad tag name");
    sub[0] = argv[1];
    fragv = san_sanitize(ctx, t, 1, sub);
    if (JS_IsException(fragv))
        return fragv;
    frag = js_el_node_of(fragv);
    while ((c = dom_child0(frag)) >= 0) {
        if (dom_attach_at(elem, c, -1) != 0) {
            dom_detach_node(c);
            break;
        }
    }
    JS_FreeValue(ctx, fragv);
    return js_el_wrap_node(elem);
}
static JSValue san_get_config(JSContext *ctx,
                              JSValueConst t, int argc,
                              JSValueConst *argv)
{
    struct tt_sanitizer *san = san_of(t);
    JSValue o, arr;
    int i;
    (void)argc; (void)argv;
    if (!san)
        return JS_ThrowTypeError(ctx, "not a Sanitizer");
    o = JS_NewObject(ctx);
    if (san->has_elements) {
        arr = JS_NewArray(ctx);
        for (i = 0; i < san->n_elements; i++)
            JS_SetPropertyUint32(
                ctx, arr, (uint32_t)i,
                JS_NewString(ctx, san->elements[i]));
        JS_SetPropertyStr(ctx, o, "elements", arr);
    }
    if (san->n_remove_elements) {
        arr = JS_NewArray(ctx);
        for (i = 0; i < san->n_remove_elements; i++)
            JS_SetPropertyUint32(
                ctx, arr, (uint32_t)i,
                JS_NewString(ctx,
                             san->remove_elements[i]));
        JS_SetPropertyStr(ctx, o, "removeElements", arr);
    }
    if (san->has_attributes) {
        arr = JS_NewArray(ctx);
        for (i = 0; i < san->n_attributes; i++)
            JS_SetPropertyUint32(
                ctx, arr, (uint32_t)i,
                JS_NewString(ctx, san->attributes[i]));
        JS_SetPropertyStr(ctx, o, "attributes", arr);
    }
    if (san->n_remove_attributes) {
        arr = JS_NewArray(ctx);
        for (i = 0; i < san->n_remove_attributes; i++)
            JS_SetPropertyUint32(
                ctx, arr, (uint32_t)i,
                JS_NewString(
                    ctx, san->remove_attributes[i]));
        JS_SetPropertyStr(ctx, o, "removeAttributes",
                          arr);
    }
    JS_SetPropertyStr(ctx, o, "comments",
                      san->comments ? JS_TRUE
                                    : JS_FALSE);
    JS_SetPropertyStr(ctx, o, "dataAttributes",
                      san->data_attrs ? JS_TRUE
                                      : JS_FALSE);
    return o;
}
static JSValue san_ctor(JSContext *ctx, JSValueConst t,
                        int argc, JSValueConst *argv)
{
    int i;
    JSValue o;
    (void)t;
    for (i = 0; i < TT_MAX_SANITIZERS; i++)
        if (!g_tt.sanitizers[i].used) break;
    if (i >= TT_MAX_SANITIZERS)
        return JS_ThrowTypeError(
            ctx, "Sanitizer pool exhausted");
    san_config_init(&g_tt.sanitizers[i], ctx,
                    argc > 0 ? argv[0] : JS_UNDEFINED);
    o = JS_NewObjectClass(ctx, g_san_class_id);
    if (JS_IsException(o)) {
        g_tt.sanitizers[i].used = 0;
        return o;
    }
    JS_SetOpaque(o, (void *)(uintptr_t)(i + 1));
    return o;
}
/* Element.setHTML / setHTMLUnsafe */
static JSValue el_set_html(JSContext *ctx,
                           JSValueConst t, int argc,
                           JSValueConst *argv, int magic)
{
    int node = js_el_node_of(t);
    if (node < 0 || argc < 1)
        return JS_UNDEFINED;
    if (magic == 1) {
        /* setHTMLUnsafe: TrustedHTML sink, no
           sanitizing */
        JSValue s = tt_unwrap(ctx, argv[0], TT_HTML,
                              "setHTMLUnsafe");
        const char *html;
        if (JS_IsException(s))
            return s;
        html = JS_ToCString(ctx, s);
        if (html)
            dom_html_set(node, html);
        JS_FreeCString(ctx, html);
        JS_FreeValue(ctx, s);
        tt_marker("setHTMLUnsafe", "");
        return JS_UNDEFINED;
    }
    {
        struct tt_sanitizer local;
        struct tt_sanitizer *san = &local;
        JSValue s;
        const char *html;
        int frag, c;
        san_config_init(&local, ctx, JS_UNDEFINED);
        if (argc > 1 && JS_IsObject(argv[1])) {
            JSValue sv = JS_GetPropertyStr(
                ctx, argv[1], "sanitizer");
            if (!JS_IsUndefined(sv) &&
                !JS_IsNull(sv)) {
                struct tt_sanitizer *given = san_of(sv);
                if (given)
                    san = given;
                else if (JS_IsObject(sv))
                    san_config_init(&local, ctx, sv);
            }
            JS_FreeValue(ctx, sv);
        }
        if (tt_value_slot(argv[0]) >= 0) {
            int slot = tt_value_slot(argv[0]);
            if (g_tt.values[slot].kind != TT_HTML)
                return JS_ThrowTypeError(
                    ctx, "setHTML: wrong trusted type");
            s = JS_DupValue(ctx, g_tt.values[slot].str);
        } else {
            s = JS_ToString(ctx, argv[0]);
            if (JS_IsException(s))
                return s;
        }
        html = JS_ToCString(ctx, s);
        frag = san_fragment(san, html ? html : "");
        JS_FreeCString(ctx, html);
        JS_FreeValue(ctx, s);
        if (frag < 0)
            return JS_ThrowTypeError(ctx,
                                     "setHTML failed");
        dom_html_set(node, "");
        while ((c = dom_child0(frag)) >= 0) {
            if (dom_attach_at(node, c, -1) != 0) {
                dom_detach_node(c);
                break;
            }
        }
        dom_note_mutation();
        tt_marker("setHTML", "");
        return JS_UNDEFINED;
    }
}

/* ---------- install / teardown ---------- */
static const JSCFunctionListEntry tt_value_proto[] = {
    JS_CFUNC_DEF("toString", 0, tt_value_to_string),
    JS_CFUNC_DEF("valueOf", 0, tt_value_to_string),
};
static const JSCFunctionListEntry san_proto[] = {
    JS_CFUNC_DEF("sanitize", 1, san_sanitize),
    JS_CFUNC_DEF("sanitizeFor", 2, san_sanitize_for),
    JS_CFUNC_DEF("get", 0, san_get_config),
};
void tt_install(JSContext *ctx, JSRuntime *rt,
                JSValue glob, const char *url)
{
    int k;
    JSValue tt, ctor, proto;
    (void)url;
    memset(&g_tt, 0, sizeof g_tt);
    g_tt.ctx = ctx;
    g_tt.trusted_types = JS_UNDEFINED;
    g_tt.default_policy = JS_NULL;
    g_tt.orig_eval = JS_UNDEFINED;
    g_tt.orig_func = JS_UNDEFINED;
    g_tt.orig_set_timeout = JS_UNDEFINED;
    g_tt.orig_set_interval = JS_UNDEFINED;
    for (k = 0; k < 3; k++) {
        if (!g_tt_class_id[k])
            JS_NewClassID(&g_tt_class_id[k]);
        {
            JSClassDef def;
            memset(&def, 0, sizeof def);
            def.class_name = tt_kind_names[k];
            JS_NewClass(rt, g_tt_class_id[k], &def);
        }
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(
            ctx, proto, tt_value_proto,
            (int)(sizeof tt_value_proto /
                  sizeof tt_value_proto[0]));
        JS_SetClassProto(ctx, g_tt_class_id[k], proto);
        ctor = JS_NewCFunction2(ctx, tt_illegal_ctor,
                                tt_kind_names[k], 0,
                                JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        JS_SetPropertyStr(ctx, proto, "constructor",
                          JS_DupValue(ctx, ctor));
        JS_SetPropertyStr(ctx, glob, tt_kind_names[k],
                          ctor);
    }
    if (!g_san_class_id)
        JS_NewClassID(&g_san_class_id);
    {
        JSClassDef def;
        memset(&def, 0, sizeof def);
        def.class_name = "Sanitizer";
        JS_NewClass(rt, g_san_class_id, &def);
    }
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, san_proto,
        (int)(sizeof san_proto / sizeof san_proto[0]));
    JS_SetClassProto(ctx, g_san_class_id, proto);
    ctor = JS_NewCFunction2(ctx, san_ctor, "Sanitizer",
                            1, JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, proto));
    JS_SetPropertyStr(ctx, proto, "constructor",
                      JS_DupValue(ctx, ctor));
    JS_SetPropertyStr(ctx, glob, "Sanitizer", ctor);

    tt = JS_NewObject(ctx);
    JS_SetPropertyStr(
        ctx, tt, "createPolicy",
        JS_NewCFunction(ctx, tt_create_policy,
                        "createPolicy", 2));
    JS_SetPropertyStr(
        ctx, tt, "isHTML",
        JS_NewCFunctionMagic(ctx, tt_is_kind, "isHTML",
                             1, JS_CFUNC_generic_magic,
                             TT_HTML));
    JS_SetPropertyStr(
        ctx, tt, "isScript",
        JS_NewCFunctionMagic(ctx, tt_is_kind, "isScript",
                             1, JS_CFUNC_generic_magic,
                             TT_SCRIPT));
    JS_SetPropertyStr(
        ctx, tt, "isScriptURL",
        JS_NewCFunctionMagic(ctx, tt_is_kind,
                             "isScriptURL", 1,
                             JS_CFUNC_generic_magic,
                             TT_SCRIPT_URL));
    JS_SetPropertyStr(
        ctx, tt, "getAttributeType",
        JS_NewCFunction(ctx, tt_get_attr_type,
                        "getAttributeType", 2));
    JS_SetPropertyStr(
        ctx, tt, "getPropertyType",
        JS_NewCFunction(ctx, tt_get_prop_type,
                        "getPropertyType", 2));
    {
        JSAtom at = JS_NewAtom(ctx, "defaultPolicy");
        JS_DefinePropertyGetSet(
            ctx, tt, at,
            JS_NewCFunction2(
                ctx, (JSCFunction *)tt_default_policy_get,
                "get defaultPolicy", 0,
                JS_CFUNC_getter, 0),
            JS_UNDEFINED, JS_PROP_CONFIGURABLE);
        JS_FreeAtom(ctx, at);
    }
    JS_SetPropertyStr(
        ctx, tt, "emptyHTML",
        tt_make_value(ctx, TT_HTML,
                      JS_NewString(ctx, "")));
    JS_SetPropertyStr(
        ctx, tt, "emptyScript",
        tt_make_value(ctx, TT_SCRIPT,
                      JS_NewString(ctx, "")));
    g_tt.trusted_types = JS_DupValue(ctx, tt);
    JS_SetPropertyStr(ctx, glob, "trustedTypes", tt);

    /* Element.setHTML / setHTMLUnsafe */
    {
        JSValue elproto = js_el_proto_value(ctx);
        if (JS_IsObject(elproto)) {
            JS_SetPropertyStr(
                ctx, elproto, "setHTML",
                JS_NewCFunctionMagic(
                    ctx, el_set_html, "setHTML", 1,
                    JS_CFUNC_generic_magic, 0));
            JS_SetPropertyStr(
                ctx, elproto, "setHTMLUnsafe",
                JS_NewCFunctionMagic(
                    ctx, el_set_html, "setHTMLUnsafe", 1,
                    JS_CFUNC_generic_magic, 1));
        }
        JS_FreeValue(ctx, elproto);
    }
    /* eval/Function/timer gates only when the page
       requires trusted types (either disposition);
       chain over whatever csp_install left in place */
    if (csp_tt_mode() != 0) {
        JSValue ev = JS_GetPropertyStr(ctx, glob, "eval");
        JSValue fn = JS_GetPropertyStr(ctx, glob,
                                       "Function");
        JSValue st = JS_GetPropertyStr(ctx, glob,
                                       "setTimeout");
        JSValue si = JS_GetPropertyStr(ctx, glob,
                                       "setInterval");
        if (JS_IsFunction(ctx, ev) &&
            JS_IsFunction(ctx, fn)) {
            g_tt.orig_eval = ev;
            g_tt.orig_func = fn;
            JS_SetPropertyStr(
                ctx, glob, "eval",
                JS_NewCFunction(ctx, tt_eval_fn, "eval",
                                1));
            JS_SetPropertyStr(
                ctx, glob, "Function",
                JS_NewCFunction2(ctx, tt_function_fn,
                                 "Function", 1,
                                 JS_CFUNC_constructor,
                                 0));
            g_tt.wrapped = 1;
        } else {
            JS_FreeValue(ctx, ev);
            JS_FreeValue(ctx, fn);
        }
        if (JS_IsFunction(ctx, st)) {
            g_tt.orig_set_timeout = st;
            JS_SetPropertyStr(
                ctx, glob, "setTimeout",
                JS_NewCFunctionMagic(
                    ctx, tt_timer_fn, "setTimeout", 1,
                    JS_CFUNC_generic_magic, 0));
        } else {
            JS_FreeValue(ctx, st);
        }
        if (JS_IsFunction(ctx, si)) {
            g_tt.orig_set_interval = si;
            JS_SetPropertyStr(
                ctx, glob, "setInterval",
                JS_NewCFunctionMagic(
                    ctx, tt_timer_fn, "setInterval", 1,
                    JS_CFUNC_generic_magic, 1));
        } else {
            JS_FreeValue(ctx, si);
        }
    }
    tt_marker("install",
              csp_tt_mode() == 1 ? "enforce"
              : csp_tt_mode() == 2 ? "report-only"
                                   : "off");
}
void tt_end_page(void)
{
    JSContext *ctx = g_tt.ctx;
    int i, k;
    if (ctx) {
        for (i = 0; i < TT_MAX_POLICIES; i++) {
            if (!g_tt.policies[i].used)
                continue;
            JS_FreeValue(ctx, g_tt.policies[i].obj);
            for (k = 0; k < 3; k++)
                if (!JS_IsUndefined(
                        g_tt.policies[i].rule[k]))
                    JS_FreeValue(
                        ctx, g_tt.policies[i].rule[k]);
        }
        for (i = 0; i < TT_MAX_VALUES; i++)
            if (g_tt.values[i].used)
                JS_FreeValue(ctx, g_tt.values[i].str);
        if (!JS_IsUndefined(g_tt.trusted_types))
            JS_FreeValue(ctx, g_tt.trusted_types);
        if (!JS_IsUndefined(g_tt.default_policy))
            JS_FreeValue(ctx, g_tt.default_policy);
        if (!JS_IsUndefined(g_tt.orig_eval))
            JS_FreeValue(ctx, g_tt.orig_eval);
        if (!JS_IsUndefined(g_tt.orig_func))
            JS_FreeValue(ctx, g_tt.orig_func);
        if (!JS_IsUndefined(g_tt.orig_set_timeout))
            JS_FreeValue(ctx, g_tt.orig_set_timeout);
        if (!JS_IsUndefined(g_tt.orig_set_interval))
            JS_FreeValue(ctx, g_tt.orig_set_interval);
    }
    memset(&g_tt, 0, sizeof g_tt);
    g_tt.trusted_types = JS_UNDEFINED;
    g_tt.default_policy = JS_NULL;
    g_tt.orig_eval = JS_UNDEFINED;
    g_tt.orig_func = JS_UNDEFINED;
    g_tt.orig_set_timeout = JS_UNDEFINED;
    g_tt.orig_set_interval = JS_UNDEFINED;
}
void *tt_live_table(int *size)
{
    *size = (int)sizeof g_tt;
    return &g_tt;
}
