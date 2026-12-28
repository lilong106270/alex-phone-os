/* a11y.c - A11Y-S1: accessibility / ARIA subset.
 *
 * Compiled in the BUILD_UI float group (QuickJS cluster).
 *
 * What lands here:
 *  - ARIA reflection IDL on every element (role, ariaLabel
 *    and the aria* family, tabIndex, hidden) plus the
 *    computedRole / computedName getters, wired into the
 *    element prototype in jsrun.c through magic accessors
 *    (a11y_el_get / a11y_el_set below; the magic indices
 *    are the table order in a11y_reflect[]).
 *  - Implicit-role mapping (HTML-AAM subset) with explicit
 *    role tokens winning (first known token; unknown
 *    tokens are skipped, presentation folds to none).
 *  - Accessible name / description computation (accName
 *    subset): aria-labelledby (referenced hidden content
 *    counts), aria-label, host-language labelling (label
 *    element association, img alt, input value, legend /
 *    figcaption / caption / summary, svg title), name
 *    from content for the ARIA content-named roles,
 *    placeholder, title; description from
 *    aria-describedby / aria-description / unused title.
 *  - The accessibility tree snapshot the system panel
 *    (ui.c) renders: generic containers pruned, hidden
 *    and aria-hidden subtrees pruned, depth/role/name/
 *    focused flags per entry.
 *  - Sequential focus navigation order (tabindex rules:
 *    positive tabindex first in ascending order, then
 *    document order; tabindex=-1 is programmatic only;
 *    disabled / hidden / inert-by-aria-hidden skipped).
 *  - Focus announcements: when the system reader setting
 *    is on, a focus change speaks "<name>, <role>[,
 *    <state>]" through the SPEECH-S1 formant synth
 *    (speech_announce), and aria-live regions (polite /
 *    assertive, role=status/alert/log) speak text
 *    changes observed by polling.
 *  - matchMedia wrapping: the PWA-S1 MediaQueryList
 *    gains live matches, addEventListener('change') and
 *    onchange, fired from the tick when the system
 *    motion/contrast settings flip. The prefers-*
 *    features themselves are answered in ui.c (CSS) and
 *    pwa.c (JS) from the same settings bytes.
 *
 * Stated limits: name computation is the subset above
 * (no CSS generated content, no ::before/::after text,
 * embedded-control values only for the field types the
 * FORMS model carries, shadow content traversed in
 * place of light DOM without slot splicing;
 * display:none subtrees are absent from the guest DOM
 * entirely - a pre-existing parser boundary - so
 * referenced display:none content cannot contribute
 * to a name, while aria-hidden content is present and
 * follows the referenced rule); the tree
 * caps at 256 entries; live-region polling is 250 ms
 * and caps at 16 regions; announcements are English
 * role/state words after the element's own name (the
 * synth picks its voice from the name's script);
 * worker realm has no a11y surface. Per-page state
 * joins the TAB-S2 live blob via a11y_live_table.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "quickjs.h"

typedef unsigned long long u64;
extern u64 js_host_millis(void);
extern void js_host_marker(const char *text);
extern int js_el_node_of(JSValueConst v);
/* ui.c host bridge */
extern int dom_parent(int n);
extern int dom_child0(int n);
extern int dom_next_sib(int n);
extern int dom_elem_child0(int n);
extern int dom_elem_next(int n);
extern int dom_node_count(void);
extern void dom_tag_name(int n, char *buf, int cap);
extern int dom_get_attr(int n, const char *name,
                        char *buf, int cap);
extern int dom_has_attr(int n, const char *name);
extern void dom_set_attr(int n, const char *name,
                         const char *val);
extern void dom_del_attr(int n, const char *name);
extern int dom_text_get(int n, char *buf, int cap);
extern int dom_computed(int n, const char *prop,
                        char *buf, int cap);
extern int dom_by_id(const char *id);
extern int dom_is_connected(int n);
extern int dom_node_field(int n);
extern int dom_field_value(int fi, char *buf, int cap);
extern int dom_field_checked(int fi);
extern int shadow_is_root(int n);
extern int dom_mutation_count(void);
extern int shadow_host_root(int host);
/* ui.c settings: bit0 reader, bit1 reduce-motion,
   bit2 more-contrast; version bumps on every flip */
extern int a11y_host_prefs(void);
extern int a11y_host_prefs_version(void);
/* speech.c: system announcement into the synth queue */
extern int speech_announce(const char *text);
extern void speech_cancel_all(void);

#define A11Y_NAME_CAP 320
#define A11Y_TREE_MAX 256
#define A11Y_LIVE_MAX 16
#define A11Y_MQL_MAX 16

struct a11y_tree_ent {
    int node, depth, flags; /* 1 focused, 2 focusable */
    char role[24];
    char name[112];
};
struct a11y_live_ent {
    int node, assertive, seen;
    unsigned hash;
    char text[160];
};
struct a11y_mql {
    JSValue obj;
    JSValue onchange;
    JSValue listen[4];
    int nlisten, last;
    char query[128];
};
static struct {
    JSContext *ctx;
    JSValue glob;
    JSValue prev_mm; /* PWA-S1 matchMedia */
    int focus_node;
    int prefs_ver;
    u64 live_poll_ms;
    struct a11y_tree_ent tree[A11Y_TREE_MAX];
    int ntree;
    struct a11y_live_ent live[A11Y_LIVE_MAX];
    int nlive;
    struct a11y_mql mql[A11Y_MQL_MAX];
    int nmql;
} g_a11y;

static void scat(char *buf, const char *add, int cap)
{
    int n = (int)strlen(buf), i = 0;
    while (add[i] && n < cap - 1)
        buf[n++] = add[i++];
    buf[n] = 0;
}
static void a11y_marker(const char *what)
{
    char buf[384];
    snprintf(buf, sizeof buf, "A11Y %s", what);
    js_host_marker(buf);
}
static int s_eq(const char *a, const char *b)
{
    return strcmp(a, b) == 0;
}
static void scopy(char *dst, const char *src, int cap)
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
/* collapse ASCII whitespace runs to one space, trim */
static void flatten(char *s)
{
    int r = 0, w = 0, pending = 0;
    while (s[r]) {
        unsigned char c = (unsigned char)s[r];
        if (c == ' ' || c == '\t' || c == '\n' ||
            c == '\r' || c == '\f') {
            if (w > 0)
                pending = 1;
            r++;
            continue;
        }
        if (pending && w > 0)
            s[w++] = ' ';
        pending = 0;
        s[w++] = s[r++];
    }
    s[w] = 0;
}
static int attr_is(int n, const char *name,
                   const char *val)
{
    char buf[64];
    return dom_get_attr(n, name, buf, (int)sizeof buf) >= 0 &&
           s_eq(buf, val);
}
static void tag_of(int n, char *buf, int cap)
{
    dom_tag_name(n, buf, cap);
}
static int is_elem(int n)
{
    char tag[24];
    if (n <= 0)
        return 0;
    tag_of(n, tag, (int)sizeof tag);
    return tag[0] && tag[0] != '#';
}
/* the children a11y traversal sees: shadow content in
   place of light DOM (stated subset, no slot splicing) */
static int a11y_child0(int n)
{
    int root = shadow_host_root(n);
    if (root >= 0)
        return dom_child0(root);
    return dom_child0(n);
}
static int a11y_parent(int n)
{
    int p = dom_parent(n);
    if (p > 0 && shadow_is_root(p))
        return dom_parent(p); /* the host */
    return p;
}

/* ---------- hidden determination ---------- */
static int node_self_hidden_raw(int n)
{
    char tag[24], buf[64];
    tag_of(n, tag, (int)sizeof tag);
    if (attr_is(n, "aria-hidden", "true"))
        return 1;
    if (dom_has_attr(n, "hidden"))
        return 1;
    if (s_eq(tag, "input") &&
        attr_is(n, "type", "hidden"))
        return 1;
    if (s_eq(tag, "head") || s_eq(tag, "script") ||
        s_eq(tag, "style") || s_eq(tag, "meta") ||
        s_eq(tag, "link") || s_eq(tag, "title") ||
        s_eq(tag, "base") || s_eq(tag, "noscript") ||
        s_eq(tag, "template"))
        return 1;
    if (dom_computed(n, "display", buf,
                     (int)sizeof buf) >= 0 &&
        s_eq(buf, "none"))
        return 1;
    if (dom_computed(n, "visibility", buf,
                     (int)sizeof buf) >= 0 &&
        (s_eq(buf, "hidden") || s_eq(buf, "collapse")))
        return 1;
    return 0;
}
/* hidden memo: dom_computed re-runs the cascade, so a
   whole-tree scan (tab order, tree build, live poll)
   must not pay it per ancestor; the memo is keyed by
   the DOM mutation counter */
static signed char g_hidden_memo[2048];
static int g_hidden_stamp[2048];
static int node_self_hidden(int n)
{
    int stamp = dom_mutation_count() + 1;
    if (n > 0 && n < 2048 && g_hidden_stamp[n] == stamp)
        return g_hidden_memo[n];
    {
        int r = node_self_hidden_raw(n);
        if (n > 0 && n < 2048) {
            g_hidden_stamp[n] = stamp;
            g_hidden_memo[n] = (signed char)r;
        }
        return r;
    }
}
static int node_hidden(int n)
{
    int p, hops = 0;
    for (p = n; p > 0 && hops < 128;
         p = a11y_parent(p), hops++)
        if (is_elem(p) && node_self_hidden(p))
            return 1;
    return 0;
}

/* ---------- roles ---------- */
static const char *const a11y_known_roles[] = {
    "alert", "alertdialog", "application", "article",
    "banner", "blockquote", "button", "caption", "cell",
    "checkbox", "code", "columnheader", "combobox",
    "complementary", "contentinfo", "definition",
    "deletion", "dialog", "directory", "document",
    "emphasis", "feed", "figure", "form", "generic",
    "graphics-document", "graphics-object",
    "graphics-symbol", "grid", "gridcell", "group",
    "heading", "img", "insertion", "link", "list",
    "listbox", "listitem", "log", "main", "marquee",
    "math", "menu", "menubar", "menuitem",
    "menuitemcheckbox", "menuitemradio", "meter",
    "navigation", "none", "note", "option", "paragraph",
    "presentation", "progressbar", "radio", "radiogroup",
    "region", "row", "rowgroup", "rowheader",
    "scrollbar", "search", "searchbox", "separator",
    "slider", "spinbutton", "status", "strong", "subscript",
    "superscript", "switch", "tab", "table", "tablist",
    "tabpanel", "term", "textbox", "time", "timer",
    "toolbar", "tooltip", "tree", "treegrid", "treeitem",
    0
};
static int role_known(const char *r)
{
    int i;
    for (i = 0; a11y_known_roles[i]; i++)
        if (s_eq(r, a11y_known_roles[i]))
            return 1;
    return 0;
}
/* explicit role attribute: first known token wins;
   presentation folds to none; no known token = -1 */
static int explicit_role(int n, char *buf, int cap)
{
    char v[128];
    const char *p;
    if (dom_get_attr(n, "role", v, (int)sizeof v) < 0)
        return -1;
    p = v;
    while (*p) {
        char tok[32];
        int i = 0;
        while (*p == ' ' || *p == '\t' || *p == '\n')
            p++;
        while (*p && *p != ' ' && *p != '\t' &&
               *p != '\n') {
            if (i < 31) {
                char c = *p;
                if (c >= 'A' && c <= 'Z')
                    c = (char)(c + 32);
                tok[i++] = c;
            }
            p++;
        }
        tok[i] = 0;
        if (!tok[0])
            continue;
        if (s_eq(tok, "presentation")) {
            scopy(buf, "none", cap);
            return 0;
        }
        if (role_known(tok)) {
            scopy(buf, tok, cap);
            return 0;
        }
    }
    return -1;
}
static int has_name_source(int n); /* fwd: section/form */
static void implicit_role(int n, char *buf, int cap)
{
    char tag[24], ty[32];
    const char *r = "generic";
    tag_of(n, tag, (int)sizeof tag);
    ty[0] = 0;
    dom_get_attr(n, "type", ty, (int)sizeof ty);
    if (s_eq(tag, "a") || s_eq(tag, "area"))
        r = dom_has_attr(n, "href") ? "link" : "generic";
    else if (s_eq(tag, "button"))
        r = "button";
    else if (s_eq(tag, "input")) {
        if (s_eq(ty, "hidden"))
            r = "none";
        else if (s_eq(ty, "checkbox"))
            r = "checkbox";
        else if (s_eq(ty, "radio"))
            r = "radio";
        else if (s_eq(ty, "range"))
            r = "slider";
        else if (s_eq(ty, "number"))
            r = "spinbutton";
        else if (s_eq(ty, "submit") || s_eq(ty, "reset") ||
                 s_eq(ty, "button") || s_eq(ty, "image") ||
                 s_eq(ty, "file"))
            r = "button";
        else if (s_eq(ty, "search"))
            r = "searchbox";
        else
            r = "textbox";
    } else if (s_eq(tag, "select")) {
        char sz[16];
        int multi = dom_has_attr(n, "multiple");
        int size = 0;
        if (dom_get_attr(n, "size", sz,
                         (int)sizeof sz) >= 0)
            size = atoi(sz);
        r = (multi || size > 1) ? "listbox" : "combobox";
    } else if (s_eq(tag, "textarea"))
        r = "textbox";
    else if (s_eq(tag, "img")) {
        char alt[8];
        if (dom_get_attr(n, "alt", alt,
                         (int)sizeof alt) >= 0 &&
            !alt[0])
            r = "none"; /* decorative */
        else
            r = "img";
    } else if (tag[0] == 'h' && tag[1] >= '1' &&
               tag[1] <= '6' && !tag[2])
        r = "heading";
    else if (s_eq(tag, "ul") || s_eq(tag, "ol") ||
             s_eq(tag, "dl") || s_eq(tag, "menu"))
        r = "list";
    else if (s_eq(tag, "li"))
        r = "listitem";
    else if (s_eq(tag, "dt"))
        r = "term";
    else if (s_eq(tag, "dd"))
        r = "definition";
    else if (s_eq(tag, "nav"))
        r = "navigation";
    else if (s_eq(tag, "main"))
        r = "main";
    else if (s_eq(tag, "header"))
        r = "banner";
    else if (s_eq(tag, "footer"))
        r = "contentinfo";
    else if (s_eq(tag, "aside"))
        r = "complementary";
    else if (s_eq(tag, "article"))
        r = "article";
    else if (s_eq(tag, "section"))
        r = has_name_source(n) ? "region" : "generic";
    else if (s_eq(tag, "form"))
        r = has_name_source(n) ? "form" : "generic";
    else if (s_eq(tag, "search"))
        r = "search";
    else if (s_eq(tag, "table"))
        r = "table";
    else if (s_eq(tag, "tr"))
        r = "row";
    else if (s_eq(tag, "td"))
        r = "cell";
    else if (s_eq(tag, "th"))
        r = attr_is(n, "scope", "row") ? "rowheader"
                                        : "columnheader";
    else if (s_eq(tag, "thead") || s_eq(tag, "tbody") ||
             s_eq(tag, "tfoot"))
        r = "rowgroup";
    else if (s_eq(tag, "caption") || s_eq(tag, "figcaption"))
        r = "caption";
    else if (s_eq(tag, "figure"))
        r = "figure";
    else if (s_eq(tag, "blockquote"))
        r = "blockquote";
    else if (s_eq(tag, "p"))
        r = "paragraph";
    else if (s_eq(tag, "hr"))
        r = "separator";
    else if (s_eq(tag, "progress"))
        r = "progressbar";
    else if (s_eq(tag, "meter"))
        r = "meter";
    else if (s_eq(tag, "dialog"))
        r = "dialog";
    else if (s_eq(tag, "details") || s_eq(tag, "fieldset") ||
             s_eq(tag, "optgroup") || s_eq(tag, "address"))
        r = "group";
    else if (s_eq(tag, "summary"))
        r = "button";
    else if (s_eq(tag, "option"))
        r = "option";
    else if (s_eq(tag, "output"))
        r = "status";
    else if (s_eq(tag, "code"))
        r = "code";
    else if (s_eq(tag, "em"))
        r = "emphasis";
    else if (s_eq(tag, "strong"))
        r = "strong";
    else if (s_eq(tag, "time"))
        r = "time";
    else if (s_eq(tag, "svg"))
        r = has_name_source(n) ? "img" : "graphics-document";
    else if (s_eq(tag, "canvas"))
        r = has_name_source(n) ? "img" : "generic";
    else if (s_eq(tag, "body"))
        r = "document";
    scopy(buf, r, cap);
}
int a11y_role_of(int n, char *buf, int cap)
{
    if (!is_elem(n)) {
        scopy(buf, "", cap);
        return -1;
    }
    if (explicit_role(n, buf, cap) == 0)
        return 0;
    implicit_role(n, buf, cap);
    return 0;
}
static int role_is(int n, const char *r)
{
    char buf[24];
    a11y_role_of(n, buf, (int)sizeof buf);
    return s_eq(buf, r);
}

/* ---------- accessible name / description ---------- */
struct name_acc {
    char *buf;
    int cap, len;
    int visited[64];
    int nvis;
};
static void acc_put(struct name_acc *a, const char *s)
{
    int i;
    if (!s || !s[0])
        return;
    if (a->len > 0 && a->len < a->cap - 1 &&
        a->buf[a->len - 1] != ' ')
        a->buf[a->len++] = ' ';
    for (i = 0; s[i] && a->len < a->cap - 1; i++)
        a->buf[a->len++] = s[i];
    a->buf[a->len] = 0;
}
static int acc_seen(struct name_acc *a, int n)
{
    int i;
    for (i = 0; i < a->nvis; i++)
        if (a->visited[i] == n)
            return 1;
    if (a->nvis < 64)
        a->visited[a->nvis++] = n;
    return 0;
}
static void text_alt(int n, struct name_acc *a,
                     int referenced, int depth);
static void children_alt(int n, struct name_acc *a,
                         int referenced, int depth)
{
    int c;
    for (c = a11y_child0(n); c >= 0; c = dom_next_sib(c))
        text_alt(c, a, referenced, depth + 1);
}
/* text alternative of a subtree (accName step 2F subset):
   aria-label on a descendant replaces its content, img
   contributes alt, embedded fields contribute value,
   hidden subtrees are skipped unless referenced */
static void text_alt(int n, struct name_acc *a,
                     int referenced, int depth)
{
    char tag[24], buf[A11Y_NAME_CAP];
    if (n <= 0 || depth > 64)
        return;
    tag_of(n, tag, (int)sizeof tag);
    if (s_eq(tag, "#text")) {
        if (dom_text_get(n, buf, (int)sizeof buf) > 0)
            acc_put(a, buf);
        return;
    }
    if (!is_elem(n))
        return;
    if (!referenced && node_self_hidden(n))
        return;
    if (acc_seen(a, n))
        return;
    if (dom_get_attr(n, "aria-label", buf,
                     (int)sizeof buf) >= 0) {
        flatten(buf);
        if (buf[0]) {
            acc_put(a, buf);
            return;
        }
    }
    if (s_eq(tag, "img")) {
        if (dom_get_attr(n, "alt", buf,
                         (int)sizeof buf) >= 0)
            acc_put(a, buf);
        return;
    }
    if (s_eq(tag, "input") || s_eq(tag, "textarea") ||
        s_eq(tag, "select")) {
        int fi = dom_node_field(n);
        if (fi >= 0 &&
            dom_field_value(fi, buf, (int)sizeof buf) > 0)
            acc_put(a, buf);
        else if (dom_get_attr(n, "value", buf,
                              (int)sizeof buf) >= 0)
            acc_put(a, buf);
        return;
    }
    if (s_eq(tag, "br")) {
        acc_put(a, " ");
        return;
    }
    children_alt(n, a, referenced, depth);
}
/* id-reference list (aria-labelledby/describedby):
   each referenced node's text alternative, hidden
   referenced content included */
static int refs_alt(int n, const char *attr, char *buf,
                    int cap)
{
    char v[256];
    const char *p;
    struct name_acc a;
    if (dom_get_attr(n, attr, v, (int)sizeof v) < 0)
        return -1;
    memset(&a, 0, sizeof a);
    a.buf = buf;
    a.cap = cap;
    buf[0] = 0;
    acc_seen(&a, n);
    p = v;
    while (*p) {
        char id[64];
        int i = 0, ref;
        while (*p == ' ' || *p == '\t' || *p == '\n')
            p++;
        while (*p && *p != ' ' && *p != '\t' &&
               *p != '\n') {
            if (i < 63)
                id[i++] = *p;
            p++;
        }
        id[i] = 0;
        if (!id[0])
            continue;
        ref = dom_by_id(id);
        if (ref > 0) {
            /* a referenced node with its own
               aria-labelledby chains one level through
               text_alt's aria-label rule only (stated) */
            char rb[A11Y_NAME_CAP];
            if (dom_get_attr(ref, "aria-label", rb,
                             (int)sizeof rb) >= 0 &&
                rb[0]) {
                flatten(rb);
                acc_put(&a, rb);
            } else
                text_alt(ref, &a, 1, 0);
        }
    }
    flatten(buf);
    return buf[0] ? 0 : -1;
}
static int has_name_source(int n)
{
    char buf[64];
    if (dom_get_attr(n, "aria-label", buf,
                     (int)sizeof buf) >= 0) {
        flatten(buf);
        if (buf[0])
            return 1;
    }
    return dom_has_attr(n, "aria-labelledby");
}
/* first element child with the given tag */
static int child_tag(int n, const char *tag)
{
    int c;
    char t[24];
    for (c = dom_child0(n); c >= 0; c = dom_next_sib(c)) {
        tag_of(c, t, (int)sizeof t);
        if (s_eq(t, tag))
            return c;
    }
    return -1;
}
static int labelable(int n)
{
    char tag[24], ty[32];
    tag_of(n, tag, (int)sizeof tag);
    if (s_eq(tag, "button") || s_eq(tag, "select") ||
        s_eq(tag, "textarea") || s_eq(tag, "meter") ||
        s_eq(tag, "output") || s_eq(tag, "progress"))
        return 1;
    if (!s_eq(tag, "input"))
        return 0;
    ty[0] = 0;
    dom_get_attr(n, "type", ty, (int)sizeof ty);
    return !s_eq(ty, "hidden");
}
/* label element text for a control: for=id association
   anywhere in the document, else a wrapping label */
static int label_text(int n, char *buf, int cap)
{
    char id[64], tag[24];
    int i, total = dom_node_count();
    buf[0] = 0;
    if (dom_get_attr(n, "id", id, (int)sizeof id) >= 0 &&
        id[0]) {
        for (i = 1; i < total; i++) {
            char fv[64];
            tag_of(i, tag, (int)sizeof tag);
            if (!s_eq(tag, "label"))
                continue;
            if (dom_get_attr(i, "for", fv,
                             (int)sizeof fv) >= 0 &&
                s_eq(fv, id)) {
                struct name_acc a;
                memset(&a, 0, sizeof a);
                a.buf = buf;
                a.cap = cap;
                acc_seen(&a, i);
                /* label content minus the control itself */
                {
                    int c;
                    for (c = dom_child0(i); c >= 0;
                         c = dom_next_sib(c))
                        if (c != n)
                            text_alt(c, &a, 0, 0);
                }
                flatten(buf);
                if (buf[0])
                    return 0;
            }
        }
    }
    {
        int p, hops = 0;
        for (p = dom_parent(n); p > 0 && hops < 32;
             p = dom_parent(p), hops++) {
            tag_of(p, tag, (int)sizeof tag);
            if (s_eq(tag, "label")) {
                struct name_acc a;
                int c;
                memset(&a, 0, sizeof a);
                a.buf = buf;
                a.cap = cap;
                acc_seen(&a, p);
                for (c = dom_child0(p); c >= 0;
                     c = dom_next_sib(c))
                    if (c != n)
                        text_alt(c, &a, 0, 0);
                flatten(buf);
                return buf[0] ? 0 : -1;
            }
        }
    }
    return -1;
}
static int name_from_content_role(const char *r)
{
    static const char *const roles[] = {
        "button", "cell", "checkbox", "columnheader",
        "gridcell", "heading", "link", "menuitem",
        "menuitemcheckbox", "menuitemradio", "option",
        "radio", "rowheader", "switch", "tab", "tooltip",
        "treeitem", 0
    };
    int i;
    for (i = 0; roles[i]; i++)
        if (s_eq(r, roles[i]))
            return 1;
    return 0;
}
/* which source produced the name (for description
   title-fallback): 0 none 1 labelledby 2 label
   3 host 4 content 5 placeholder 6 title */
static int name_of_src(int n, char *buf, int cap)
{
    char tag[24], role[24], tmp[A11Y_NAME_CAP];
    buf[0] = 0;
    if (!is_elem(n))
        return 0;
    tag_of(n, tag, (int)sizeof tag);
    a11y_role_of(n, role, (int)sizeof role);
    if (s_eq(role, "none") || s_eq(role, "presentation"))
        return 0;
    if (refs_alt(n, "aria-labelledby", buf, cap) == 0)
        return 1;
    if (dom_get_attr(n, "aria-label", tmp,
                     (int)sizeof tmp) >= 0) {
        flatten(tmp);
        if (tmp[0]) {
            scopy(buf, tmp, cap);
            return 2;
        }
    }
    /* host-language labelling */
    if (s_eq(tag, "img") || s_eq(tag, "area")) {
        if (dom_get_attr(n, "alt", tmp,
                         (int)sizeof tmp) >= 0) {
            flatten(tmp);
            scopy(buf, tmp, cap);
            return buf[0] ? 3 : 0;
        }
    }
    if (s_eq(tag, "input")) {
        char ty[32];
        ty[0] = 0;
        dom_get_attr(n, "type", ty, (int)sizeof ty);
        if (s_eq(ty, "submit") || s_eq(ty, "reset") ||
            s_eq(ty, "button") || s_eq(ty, "image")) {
            if (s_eq(ty, "image") &&
                dom_get_attr(n, "alt", tmp,
                             (int)sizeof tmp) >= 0 &&
                tmp[0]) {
                flatten(tmp);
                scopy(buf, tmp, cap);
                return 3;
            }
            if (dom_get_attr(n, "value", tmp,
                             (int)sizeof tmp) >= 0 &&
                tmp[0]) {
                flatten(tmp);
                scopy(buf, tmp, cap);
                return 3;
            }
            if (s_eq(ty, "submit"))
                scopy(buf, "Submit", cap);
            else if (s_eq(ty, "reset"))
                scopy(buf, "Reset", cap);
            return buf[0] ? 3 : 0;
        }
    }
    if (labelable(n) &&
        label_text(n, buf, cap) == 0)
        return 3;
    if (s_eq(tag, "fieldset")) {
        int leg = child_tag(n, "legend");
        if (leg > 0) {
            struct name_acc a;
            memset(&a, 0, sizeof a);
            a.buf = buf;
            a.cap = cap;
            children_alt(leg, &a, 0, 0);
            flatten(buf);
            if (buf[0])
                return 3;
        }
    }
    if (s_eq(tag, "figure")) {
        int cap_el = child_tag(n, "figcaption");
        if (cap_el > 0) {
            struct name_acc a;
            memset(&a, 0, sizeof a);
            a.buf = buf;
            a.cap = cap;
            children_alt(cap_el, &a, 0, 0);
            flatten(buf);
            if (buf[0])
                return 3;
        }
    }
    if (s_eq(tag, "table")) {
        int cap_el = child_tag(n, "caption");
        if (cap_el > 0) {
            struct name_acc a;
            memset(&a, 0, sizeof a);
            a.buf = buf;
            a.cap = cap;
            children_alt(cap_el, &a, 0, 0);
            flatten(buf);
            if (buf[0])
                return 3;
        }
    }
    if (s_eq(tag, "svg")) {
        int t = child_tag(n, "title");
        if (t > 0 && dom_text_get(t, tmp,
                                  (int)sizeof tmp) > 0) {
            flatten(tmp);
            scopy(buf, tmp, cap);
            if (buf[0])
                return 3;
        }
    }
    if (name_from_content_role(role)) {
        struct name_acc a;
        memset(&a, 0, sizeof a);
        a.buf = buf;
        a.cap = cap;
        acc_seen(&a, n);
        children_alt(n, &a, 0, 0);
        flatten(buf);
        if (buf[0])
            return 4;
    }
    if ((s_eq(tag, "input") || s_eq(tag, "textarea")) &&
        dom_get_attr(n, "placeholder", tmp,
                     (int)sizeof tmp) >= 0) {
        flatten(tmp);
        if (tmp[0]) {
            scopy(buf, tmp, cap);
            return 5;
        }
    }
    if (dom_get_attr(n, "title", tmp,
                     (int)sizeof tmp) >= 0) {
        flatten(tmp);
        if (tmp[0]) {
            scopy(buf, tmp, cap);
            return 6;
        }
    }
    buf[0] = 0;
    return 0;
}
int a11y_name_of(int n, char *buf, int cap)
{
    return name_of_src(n, buf, cap);
}
int a11y_desc_of(int n, char *buf, int cap)
{
    char tmp[A11Y_NAME_CAP], name[A11Y_NAME_CAP];
    int src;
    buf[0] = 0;
    if (!is_elem(n))
        return 0;
    if (refs_alt(n, "aria-describedby", buf, cap) == 0)
        return 1;
    if (dom_get_attr(n, "aria-description", tmp,
                     (int)sizeof tmp) >= 0) {
        flatten(tmp);
        if (tmp[0]) {
            scopy(buf, tmp, cap);
            return 1;
        }
    }
    src = name_of_src(n, name, (int)sizeof name);
    if (src != 6 &&
        dom_get_attr(n, "title", tmp,
                     (int)sizeof tmp) >= 0) {
        flatten(tmp);
        if (tmp[0] && !s_eq(tmp, name)) {
            scopy(buf, tmp, cap);
            return 1;
        }
    }
    return 0;
}

/* ---------- focusability / sequential order ---------- */
static int tabindex_of(int n, int *has)
{
    char v[32];
    *has = 0;
    if (dom_get_attr(n, "tabindex", v,
                     (int)sizeof v) < 0)
        return 0;
    *has = 1;
    return atoi(v);
}
static int naturally_focusable(int n)
{
    char tag[24], ty[32];
    tag_of(n, tag, (int)sizeof tag);
    if ((s_eq(tag, "a") || s_eq(tag, "area")) &&
        dom_has_attr(n, "href"))
        return 1;
    if (s_eq(tag, "button") || s_eq(tag, "select") ||
        s_eq(tag, "textarea") || s_eq(tag, "summary") ||
        s_eq(tag, "iframe"))
        return 1;
    if (s_eq(tag, "input")) {
        ty[0] = 0;
        dom_get_attr(n, "type", ty, (int)sizeof ty);
        return !s_eq(ty, "hidden");
    }
    if ((s_eq(tag, "audio") || s_eq(tag, "video")) &&
        dom_has_attr(n, "controls"))
        return 1;
    if (dom_has_attr(n, "contenteditable") &&
        !attr_is(n, "contenteditable", "false"))
        return 1;
    return 0;
}
static int node_disabled(int n)
{
    char tag[24];
    if (attr_is(n, "aria-disabled", "true"))
        return 1;
    tag_of(n, tag, (int)sizeof tag);
    if (s_eq(tag, "button") || s_eq(tag, "input") ||
        s_eq(tag, "select") || s_eq(tag, "textarea") ||
        s_eq(tag, "option") || s_eq(tag, "optgroup") ||
        s_eq(tag, "fieldset"))
        return dom_has_attr(n, "disabled");
    return 0;
}
/* sequential=1: in the Tab order; sequential=0: any
   programmatic focus target */
int a11y_focusable(int n, int sequential)
{
    int has, ti;
    if (!is_elem(n) || node_hidden(n) ||
        node_disabled(n))
        return 0;
    ti = tabindex_of(n, &has);
    if (has) {
        if (sequential)
            return ti >= 0;
        return 1;
    }
    return naturally_focusable(n);
}
int a11y_tab_index_value(int n)
{
    int has, ti = tabindex_of(n, &has);
    char tag[24];
    if (has)
        return ti;
    tag_of(n, tag, (int)sizeof tag);
    if (s_eq(tag, "body"))
        return 0;
    return naturally_focusable(n) && !node_disabled(n)
               ? 0
               : -1;
}
/* document-order walk collecting sequential focusables;
   positive tabindex sorts first (ascending, then
   document order), the rest in document order */
#define A11Y_TAB_MAX 512
static int tab_collect(int *out, int cap)
{
    static int nodes[A11Y_TAB_MAX];
    static int tis[A11Y_TAB_MAX];
    int nn = 0, i, j, total = dom_node_count();
    /* preorder over the light+shadow tree: node ids are
       assigned in parse preorder, which is document
       order for parsed content (script-inserted nodes
       append at the end - stated approximation) */
    for (i = 1; i < total && nn < A11Y_TAB_MAX; i++) {
        int has, ti;
        if (!a11y_focusable(i, 1))
            continue;
        ti = tabindex_of(i, &has);
        nodes[nn] = i;
        tis[nn] = has ? ti : 0;
        nn++;
    }
    /* stable sort: positive tabindex ascending first */
    for (i = 1; i < nn; i++) {
        int node = nodes[i], ti = tis[i];
        int key = ti > 0 ? ti : 0x7fffffff;
        j = i - 1;
        while (j >= 0) {
            int k2 = tis[j] > 0 ? tis[j] : 0x7fffffff;
            if (k2 <= key)
                break;
            nodes[j + 1] = nodes[j];
            tis[j + 1] = tis[j];
            j--;
        }
        nodes[j + 1] = node;
        tis[j + 1] = ti;
    }
    if (nn > cap)
        nn = cap;
    for (i = 0; i < nn; i++)
        out[i] = nodes[i];
    return nn;
}
int a11y_tab_next(int cur, int dir)
{
    static int order[A11Y_TAB_MAX];
    int nn = tab_collect(order, A11Y_TAB_MAX), i;
    if (!nn)
        return -1;
    for (i = 0; i < nn; i++)
        if (order[i] == cur) {
            int nx = i + (dir < 0 ? -1 : 1);
            if (nx < 0)
                nx = nn - 1;
            if (nx >= nn)
                nx = 0;
            return order[nx];
        }
    return dir < 0 ? order[nn - 1] : order[0];
}
int a11y_focus_node(void)
{
    return g_a11y.focus_node;
}

/* ---------- accessibility tree snapshot ---------- */
static int tree_worthy(int n, const char *role)
{
    if (s_eq(role, "none") || s_eq(role, "presentation"))
        return 0;
    if (a11y_focusable(n, 0))
        return 1;
    if (!s_eq(role, "generic"))
        return 1;
    return has_name_source(n);
}
static void tree_walk(int n, int depth)
{
    int c;
    for (c = a11y_child0(n); c >= 0;
         c = dom_next_sib(c)) {
        char role[24];
        int worthy;
        if (!is_elem(c))
            continue;
        if (node_self_hidden(c))
            continue;
        a11y_role_of(c, role, (int)sizeof role);
        worthy = tree_worthy(c, role);
        if (worthy && g_a11y.ntree < A11Y_TREE_MAX) {
            struct a11y_tree_ent *e =
                &g_a11y.tree[g_a11y.ntree++];
            char name[A11Y_NAME_CAP];
            e->node = c;
            e->depth = depth;
            e->flags = (c == g_a11y.focus_node ? 1 : 0) |
                       (a11y_focusable(c, 1) ? 2 : 0);
            scopy(e->role, role, (int)sizeof e->role);
            name_of_src(c, name, (int)sizeof name);
            scopy(e->name, name, (int)sizeof e->name);
        }
        tree_walk(c, depth + (worthy ? 1 : 0));
    }
}
int a11y_tree_rebuild(void)
{
    int i, total = dom_node_count(), body = -1;
    char tag[24];
    g_a11y.ntree = 0;
    for (i = 1; i < total; i++) {
        tag_of(i, tag, (int)sizeof tag);
        if (s_eq(tag, "body")) {
            body = i;
            break;
        }
    }
    if (body > 0)
        tree_walk(body, 0);
    {
        char m[64];
        snprintf(m, sizeof m, "tree n=%d focus=%d",
                 g_a11y.ntree, g_a11y.focus_node);
        a11y_marker(m);
    }
    return g_a11y.ntree;
}
int a11y_tree_count(void)
{
    return g_a11y.ntree;
}
int a11y_tree_entry(int i, int *node, int *depth,
                    char *role, int rcap, char *name,
                    int ncap, int *flags)
{
    struct a11y_tree_ent *e;
    if (i < 0 || i >= g_a11y.ntree)
        return -1;
    e = &g_a11y.tree[i];
    *node = e->node;
    *depth = e->depth;
    *flags = (e->node == g_a11y.focus_node ? 1 : 0) |
             (e->flags & 2);
    scopy(role, e->role, rcap);
    scopy(name, e->name, ncap);
    return 0;
}

/* ---------- announcements ---------- */
static void state_words(int n, const char *role,
                        char *buf, int cap)
{
    char v[64], tag[24];
    buf[0] = 0;
    tag_of(n, tag, (int)sizeof tag);
    if (s_eq(role, "checkbox") || s_eq(role, "radio") ||
        s_eq(role, "switch") ||
        s_eq(role, "menuitemcheckbox") ||
        s_eq(role, "menuitemradio")) {
        int fi = dom_node_field(n);
        int on = fi >= 0 ? dom_field_checked(fi)
                         : dom_has_attr(n, "checked");
        if (attr_is(n, "aria-checked", "mixed"))
            scopy(buf, "mixed", cap);
        else if (attr_is(n, "aria-checked", "true") || on)
            scopy(buf, "checked", cap);
        else
            scopy(buf, "not checked", cap);
    }
    if (dom_get_attr(n, "aria-expanded", v,
                     (int)sizeof v) >= 0) {
        if (buf[0])
            scat(buf, ", ", cap);
        scat(buf, s_eq(v, "true") ? "expanded" : "collapsed", cap);
    } else if (s_eq(tag, "details")) {
        if (buf[0])
            scat(buf, ", ", cap);
        scat(buf, dom_has_attr(n, "open") ? "expanded"
                                        : "collapsed", cap);
    }
    if (attr_is(n, "aria-pressed", "true")) {
        if (buf[0])
            scat(buf, ", ", cap);
        scat(buf, "pressed", cap);
    }
    if (attr_is(n, "aria-selected", "true") ||
        (s_eq(tag, "option") &&
         dom_has_attr(n, "selected"))) {
        if (buf[0])
            scat(buf, ", ", cap);
        scat(buf, "selected", cap);
    }
    if (node_disabled(n)) {
        if (buf[0])
            scat(buf, ", ", cap);
        scat(buf, "disabled", cap);
    }
    if (s_eq(role, "heading")) {
        int level = 0;
        if (dom_get_attr(n, "aria-level", v,
                         (int)sizeof v) >= 0)
            level = atoi(v);
        else if (tag[0] == 'h' && tag[1] >= '1' &&
                 tag[1] <= '6')
            level = tag[1] - '0';
        if (level > 0) {
            char lv[24];
            snprintf(lv, sizeof lv, "level %d", level);
            if (buf[0])
                scat(buf, ", ", cap);
            scat(buf, lv, cap);
        }
    }
    if (s_eq(role, "slider") || s_eq(role, "spinbutton") ||
        s_eq(role, "progressbar") || s_eq(role, "meter")) {
        if (dom_get_attr(n, "aria-valuetext", v,
                         (int)sizeof v) >= 0 && v[0]) {
            if (buf[0])
                scat(buf, ", ", cap);
            scat(buf, v, cap);
        } else if (dom_get_attr(n, "aria-valuenow", v,
                                (int)sizeof v) >= 0 ||
                   dom_get_attr(n, "value", v,
                                (int)sizeof v) >= 0) {
            if (buf[0])
                scat(buf, ", ", cap);
            scat(buf, v, cap);
        }
    }
}
void a11y_announce_node(int n)
{
    char name[A11Y_NAME_CAP], role[24], states[128];
    char text[512], m[560];
    if (n <= 0 || !is_elem(n))
        return;
    name_of_src(n, name, (int)sizeof name);
    a11y_role_of(n, role, (int)sizeof role);
    state_words(n, role, states, (int)sizeof states);
    if (name[0])
        snprintf(text, sizeof text, "%s, %s%s%s", name,
                 role, states[0] ? ", " : "", states);
    else
        snprintf(text, sizeof text, "%s%s%s", role,
                 states[0] ? ", " : "", states);
    snprintf(m, sizeof m, "announce node=%d text=%s", n,
             text);
    a11y_marker(m);
    speech_announce(text);
}
void a11y_focus_changed(int n, int via)
{
    char m[96];
    g_a11y.focus_node = n;
    snprintf(m, sizeof m, "focus node=%d via=%d", n, via);
    a11y_marker(m);
    if (n > 0 && (a11y_host_prefs() & 1))
        a11y_announce_node(n);
}

/* ---------- live regions ---------- */
static unsigned text_hash(const char *s)
{
    unsigned h = 2166136261u;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 16777619u;
    }
    return h;
}
static void live_poll(void)
{
    int i, total = dom_node_count();
    /* rescan the region set each poll (nodes come and
       go with the DOM; the set is small) */
    struct a11y_live_ent fresh[A11Y_LIVE_MAX];
    int nfresh = 0;
    for (i = 1; i < total && nfresh < A11Y_LIVE_MAX; i++) {
        char v[32], role[24];
        int assertive = -1;
        if (!is_elem(i))
            continue;
        if (dom_get_attr(i, "aria-live", v,
                         (int)sizeof v) >= 0) {
            if (s_eq(v, "polite"))
                assertive = 0;
            else if (s_eq(v, "assertive"))
                assertive = 1;
        }
        if (assertive < 0) {
            a11y_role_of(i, role, (int)sizeof role);
            if (s_eq(role, "status") || s_eq(role, "log"))
                assertive = 0;
            else if (s_eq(role, "alert"))
                assertive = 1;
        }
        if (assertive < 0 || node_hidden(i))
            continue;
        fresh[nfresh].node = i;
        fresh[nfresh].assertive = assertive;
        fresh[nfresh].seen = 0;
        fresh[nfresh].hash = 0;
        fresh[nfresh].text[0] = 0;
        nfresh++;
    }
    for (i = 0; i < nfresh; i++) {
        char text[A11Y_NAME_CAP];
        struct name_acc a;
        unsigned h;
        int j, old = -1;
        memset(&a, 0, sizeof a);
        a.buf = text;
        a.cap = (int)sizeof text;
        text[0] = 0;
        children_alt(fresh[i].node, &a, 0, 0);
        flatten(text);
        h = text_hash(text);
        for (j = 0; j < g_a11y.nlive; j++)
            if (g_a11y.live[j].node == fresh[i].node)
                old = j;
        fresh[i].hash = h;
        fresh[i].seen = 1;
        scopy(fresh[i].text, text,
              (int)sizeof fresh[i].text);
        if (old >= 0 && g_a11y.live[old].seen &&
            g_a11y.live[old].hash != h && text[0] &&
            (a11y_host_prefs() & 1)) {
            char m[400];
            snprintf(m, sizeof m, "live node=%d %s text=%s",
                     fresh[i].node,
                     fresh[i].assertive ? "assertive"
                                        : "polite",
                     text);
            a11y_marker(m);
            if (fresh[i].assertive)
                speech_cancel_all();
            speech_announce(text);
        }
    }
    memcpy(g_a11y.live, fresh, sizeof fresh);
    g_a11y.nlive = nfresh;
}

/* ---------- ARIA reflection IDL ----------
   Magic index = row in this table; jsrun.c installs the
   matching prototype accessors in the same order.
   kind: 0 string-or-null, 1 number-or-null,
   2 computedRole, 3 computedName, 4 tabIndex,
   5 hidden boolean */
static const struct {
    const char *attr;
    int kind;
} a11y_reflect[] = {
    { "role", 0 },              /* 0 */
    { "aria-label", 0 },        /* 1 ariaLabel */
    { "aria-labelledby", 0 },   /* 2 */
    { "aria-describedby", 0 },  /* 3 */
    { "aria-description", 0 },  /* 4 */
    { "aria-hidden", 0 },       /* 5 */
    { "aria-checked", 0 },      /* 6 */
    { "aria-disabled", 0 },     /* 7 */
    { "aria-expanded", 0 },     /* 8 */
    { "aria-selected", 0 },     /* 9 */
    { "aria-pressed", 0 },      /* 10 */
    { "aria-current", 0 },      /* 11 */
    { "aria-level", 0 },        /* 12 */
    { "aria-valuenow", 1 },     /* 13 */
    { "aria-valuemin", 1 },     /* 14 */
    { "aria-valuemax", 1 },     /* 15 */
    { "aria-valuetext", 0 },    /* 16 */
    { "aria-required", 0 },     /* 17 */
    { "aria-invalid", 0 },      /* 18 */
    { "aria-readonly", 0 },     /* 19 */
    { "aria-multiline", 0 },    /* 20 */
    { "aria-orientation", 0 },  /* 21 */
    { "aria-live", 0 },         /* 22 */
    { "aria-atomic", 0 },       /* 23 */
    { "aria-busy", 0 },         /* 24 */
    { "aria-controls", 0 },     /* 25 */
    { "aria-owns", 0 },         /* 26 */
    { "aria-flowto", 0 },       /* 27 */
    { "aria-activedescendant", 0 }, /* 28 */
    { "aria-colcount", 0 },     /* 29 */
    { "aria-colindex", 0 },     /* 30 */
    { "aria-colspan", 0 },      /* 31 */
    { "aria-rowcount", 0 },     /* 32 */
    { "aria-rowindex", 0 },     /* 33 */
    { "aria-rowspan", 0 },      /* 34 */
    { "aria-posinset", 0 },     /* 35 */
    { "aria-setsize", 0 },      /* 36 */
    { "aria-sort", 0 },         /* 37 */
    { "aria-autocomplete", 0 }, /* 38 */
    { "aria-haspopup", 0 },     /* 39 */
    { "aria-keyshortcuts", 0 }, /* 40 */
    { "aria-modal", 0 },        /* 41 */
    { "aria-multiselectable", 0 }, /* 42 */
    { "aria-placeholder", 0 },  /* 43 */
    { "aria-relevant", 0 },     /* 44 */
    { "aria-roledescription", 0 }, /* 45 */
    { 0, 2 },                   /* 46 computedRole */
    { 0, 3 },                   /* 47 computedName */
    { "tabindex", 4 },          /* 48 tabIndex */
    { "hidden", 5 },            /* 49 hidden */
    { "aria-details", 0 },      /* 50 */
    { "aria-errormessage", 0 }, /* 51 */
};
#define A11Y_NREFLECT \
    (int)(sizeof(a11y_reflect) / sizeof(a11y_reflect[0]))

JSValue a11y_el_get(JSContext *ctx, JSValueConst this_val,
                    int magic)
{
    int n = js_el_node_of(this_val);
    char buf[A11Y_NAME_CAP];
    if (n <= 0 || magic < 0 || magic >= A11Y_NREFLECT)
        return JS_UNDEFINED;
    switch (a11y_reflect[magic].kind) {
    case 2:
        a11y_role_of(n, buf, (int)sizeof buf);
        return JS_NewString(ctx, buf);
    case 3:
        name_of_src(n, buf, (int)sizeof buf);
        return JS_NewString(ctx, buf);
    case 4:
        return JS_NewInt32(ctx, a11y_tab_index_value(n));
    case 5:
        return JS_NewBool(ctx, dom_has_attr(n, "hidden"));
    case 1:
        if (dom_get_attr(n, a11y_reflect[magic].attr, buf,
                         (int)sizeof buf) < 0)
            return JS_NULL;
        return JS_NewFloat64(ctx, strtod(buf, 0));
    default:
        if (dom_get_attr(n, a11y_reflect[magic].attr, buf,
                         (int)sizeof buf) < 0)
            return JS_NULL;
        return JS_NewString(ctx, buf);
    }
}
JSValue a11y_el_set(JSContext *ctx, JSValueConst this_val,
                    JSValueConst val, int magic)
{
    int n = js_el_node_of(this_val);
    const char *s;
    if (n <= 0 || magic < 0 || magic >= A11Y_NREFLECT)
        return JS_UNDEFINED;
    if (a11y_reflect[magic].kind == 2 ||
        a11y_reflect[magic].kind == 3)
        return JS_UNDEFINED; /* read-only computed */
    if (a11y_reflect[magic].kind == 5) {
        if (JS_ToBool(ctx, val) == 1)
            dom_set_attr(n, "hidden", "");
        else
            dom_del_attr(n, "hidden");
        return JS_UNDEFINED;
    }
    if (JS_IsNull(val) || JS_IsUndefined(val)) {
        dom_del_attr(n, a11y_reflect[magic].attr);
        return JS_UNDEFINED;
    }
    s = JS_ToCString(ctx, val);
    if (s) {
        dom_set_attr(n, a11y_reflect[magic].attr, s);
        JS_FreeCString(ctx, s);
    }
    return JS_UNDEFINED;
}

/* ---------- matchMedia live wrapper ---------- */
static int mql_matches_now(const char *query)
{
    JSValue q, mql, mv;
    int r = 0;
    if (!g_a11y.ctx ||
        !JS_IsFunction(g_a11y.ctx, g_a11y.prev_mm))
        return 0;
    q = JS_NewString(g_a11y.ctx, query);
    mql = JS_Call(g_a11y.ctx, g_a11y.prev_mm,
                  g_a11y.glob, 1, &q);
    JS_FreeValue(g_a11y.ctx, q);
    if (JS_IsException(mql)) {
        JS_FreeValue(g_a11y.ctx, mql);
        return 0;
    }
    mv = JS_GetPropertyStr(g_a11y.ctx, mql, "matches");
    r = JS_ToBool(g_a11y.ctx, mv) == 1;
    JS_FreeValue(g_a11y.ctx, mv);
    JS_FreeValue(g_a11y.ctx, mql);
    return r;
}
static struct a11y_mql *mql_find(JSValueConst obj)
{
    int i;
    for (i = 0; i < g_a11y.nmql; i++)
        if (JS_VALUE_GET_PTR(g_a11y.mql[i].obj) ==
            JS_VALUE_GET_PTR(obj))
            return &g_a11y.mql[i];
    return 0;
}
static JSValue mql_matches_get(JSContext *ctx,
                               JSValueConst this_val)
{
    struct a11y_mql *m = mql_find(this_val);
    if (!m)
        return JS_FALSE;
    return JS_NewBool(ctx, mql_matches_now(m->query));
}
static JSValue mql_add_listener(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    struct a11y_mql *m = mql_find(this_val);
    const char *t;
    int fn_i = -1;
    if (!m || argc < 1)
        return JS_UNDEFINED;
    /* addEventListener('change', fn) or addListener(fn) */
    if (JS_IsFunction(ctx, argv[0]))
        fn_i = 0;
    else if (argc >= 2 && JS_IsFunction(ctx, argv[1])) {
        t = JS_ToCString(ctx, argv[0]);
        if (t && s_eq(t, "change"))
            fn_i = 1;
        if (t)
            JS_FreeCString(ctx, t);
    }
    if (fn_i >= 0 && m->nlisten < 4)
        m->listen[m->nlisten++] =
            JS_DupValue(ctx, argv[fn_i]);
    return JS_UNDEFINED;
}
static JSValue mql_remove_listener(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    struct a11y_mql *m = mql_find(this_val);
    int i, fn_i = -1;
    if (!m || argc < 1)
        return JS_UNDEFINED;
    if (JS_IsFunction(ctx, argv[0]))
        fn_i = 0;
    else if (argc >= 2)
        fn_i = 1;
    if (fn_i < 0)
        return JS_UNDEFINED;
    for (i = 0; i < m->nlisten; i++)
        if (JS_VALUE_GET_PTR(m->listen[i]) ==
            JS_VALUE_GET_PTR(argv[fn_i])) {
            JS_FreeValue(ctx, m->listen[i]);
            m->nlisten--;
            m->listen[i] = m->listen[m->nlisten];
            break;
        }
    return JS_UNDEFINED;
}
static JSValue a11y_match_media(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    JSValue mql;
    const char *q = "";
    struct a11y_mql *m;
    JSAtom at;
    (void)this_val;
    if (!JS_IsFunction(ctx, g_a11y.prev_mm))
        return JS_NewObject(ctx);
    mql = JS_Call(ctx, g_a11y.prev_mm, g_a11y.glob, argc,
                  argv);
    if (JS_IsException(mql) || g_a11y.nmql >= A11Y_MQL_MAX)
        return mql;
    if (argc >= 1)
        q = JS_ToCString(ctx, argv[0]);
    m = &g_a11y.mql[g_a11y.nmql++];
    memset(m, 0, sizeof *m);
    m->obj = JS_DupValue(ctx, mql);
    m->onchange = JS_UNDEFINED;
    scopy(m->query, q ? q : "", (int)sizeof m->query);
    m->last = mql_matches_now(m->query);
    if (q)
        JS_FreeCString(ctx, q);
    /* live matches + real change listeners over the
       PWA-S1 snapshot object */
    at = JS_NewAtom(ctx, "matches");
    JS_DefinePropertyGetSet(
        ctx, mql, at,
        JS_NewCFunction2(ctx,
                         (JSCFunction *)mql_matches_get,
                         "get matches", 0,
                         JS_CFUNC_getter, 0),
        JS_UNDEFINED,
        JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, at);
    JS_SetPropertyStr(ctx, mql, "addEventListener",
                      JS_NewCFunction(ctx,
                                      mql_add_listener,
                                      "addEventListener",
                                      2));
    JS_SetPropertyStr(ctx, mql, "removeEventListener",
                      JS_NewCFunction(ctx,
                                      mql_remove_listener,
                                      "removeEventListener",
                                      2));
    JS_SetPropertyStr(ctx, mql, "addListener",
                      JS_NewCFunction(ctx,
                                      mql_add_listener,
                                      "addListener", 1));
    JS_SetPropertyStr(ctx, mql, "removeListener",
                      JS_NewCFunction(ctx,
                                      mql_remove_listener,
                                      "removeListener", 1));
    return mql;
}
static void mql_fire_changes(void)
{
    int i, j;
    for (i = 0; i < g_a11y.nmql; i++) {
        struct a11y_mql *m = &g_a11y.mql[i];
        int now = mql_matches_now(m->query);
        JSValue ev, oc;
        if (now == m->last)
            continue;
        m->last = now;
        ev = JS_NewObject(g_a11y.ctx);
        JS_SetPropertyStr(g_a11y.ctx, ev, "type",
                          JS_NewString(g_a11y.ctx,
                                       "change"));
        JS_SetPropertyStr(g_a11y.ctx, ev, "matches",
                          JS_NewBool(g_a11y.ctx, now));
        JS_SetPropertyStr(g_a11y.ctx, ev, "media",
                          JS_NewString(g_a11y.ctx,
                                       m->query));
        JS_SetPropertyStr(g_a11y.ctx, ev, "target",
                          JS_DupValue(g_a11y.ctx, m->obj));
        oc = JS_GetPropertyStr(g_a11y.ctx, m->obj,
                               "onchange");
        if (JS_IsFunction(g_a11y.ctx, oc)) {
            JSValue r = JS_Call(g_a11y.ctx, oc, m->obj, 1,
                                &ev);
            JS_FreeValue(g_a11y.ctx, r);
        }
        JS_FreeValue(g_a11y.ctx, oc);
        for (j = 0; j < m->nlisten; j++) {
            JSValue r = JS_Call(g_a11y.ctx, m->listen[j],
                                m->obj, 1, &ev);
            JS_FreeValue(g_a11y.ctx, r);
        }
        JS_FreeValue(g_a11y.ctx, ev);
        {
            char mm[192];
            snprintf(mm, sizeof mm,
                     "mq-change matches=%d query=%s", now,
                     m->query);
            a11y_marker(mm);
        }
    }
}

/* ---------- lifecycle ---------- */
void a11y_install(JSContext *ctx, JSValue glob)
{
    memset(&g_a11y, 0, sizeof g_a11y);
    g_a11y.ctx = ctx;
    g_a11y.glob = JS_DupValue(ctx, glob);
    g_a11y.prev_mm =
        JS_GetPropertyStr(ctx, glob, "matchMedia");
    g_a11y.focus_node = -1;
    g_a11y.prefs_ver = a11y_host_prefs_version();
    if (JS_IsFunction(ctx, g_a11y.prev_mm))
        JS_SetPropertyStr(ctx, glob, "matchMedia",
                          JS_NewCFunction(
                              ctx, a11y_match_media,
                              "matchMedia", 1));
    a11y_marker("install");
}
void a11y_tick(void)
{
    int ver;
    u64 now;
    if (!g_a11y.ctx)
        return;
    ver = a11y_host_prefs_version();
    if (ver != g_a11y.prefs_ver) {
        g_a11y.prefs_ver = ver;
        mql_fire_changes();
    }
    now = js_host_millis();
    if (now - g_a11y.live_poll_ms >= 250) {
        g_a11y.live_poll_ms = now;
        live_poll();
    }
}
void a11y_end_page(void)
{
    int i, j;
    if (g_a11y.ctx) {
        for (i = 0; i < g_a11y.nmql; i++) {
            JS_FreeValue(g_a11y.ctx, g_a11y.mql[i].obj);
            for (j = 0; j < g_a11y.mql[i].nlisten; j++)
                JS_FreeValue(g_a11y.ctx,
                             g_a11y.mql[i].listen[j]);
        }
        if (!JS_IsUndefined(g_a11y.glob))
            JS_FreeValue(g_a11y.ctx, g_a11y.glob);
        if (!JS_IsUndefined(g_a11y.prev_mm))
            JS_FreeValue(g_a11y.ctx, g_a11y.prev_mm);
    }
    memset(&g_a11y, 0, sizeof g_a11y);
    g_a11y.glob = JS_UNDEFINED;
    g_a11y.prev_mm = JS_UNDEFINED;
    g_a11y.focus_node = -1;
}
void *a11y_live_table(int *size)
{
    *size = (int)sizeof g_a11y;
    return &g_a11y;
}
