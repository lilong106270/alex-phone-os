/* sel.c - SEL-S1: Selection / Range + editing subset.
 *
 * Compiled in the BUILD_UI float group (QuickJS cluster).
 *
 * What lands here:
 *  - Range (document.createRange / new Range): boundary
 *    points over the ui.c DOM arena (text-node offsets in
 *    UTF-16 code units, element offsets child indices),
 *    setStart/setEnd/setStartBefore/After/setEndBefore/
 *    After, selectNode/selectNodeContents, collapse,
 *    cloneRange, cloneContents / extractContents /
 *    deleteContents (DocumentFragment results),
 *    surroundContents, insertNode, compareBoundaryPoints /
 *    comparePoint / isPointInRange / intersectsNode,
 *    commonAncestorContainer, getClientRects /
 *    getBoundingClientRect (one line-model box union,
 *    stated), createContextualFragment, toString.
 *  - Selection (window.getSelection /
 *    document.getSelection, one singleton): anchor/focus
 *    with direction, rangeCount, getRangeAt, addRange,
 *    removeRange/removeAllRanges/empty, collapse,
 *    setBaseAndExtent, extend, selectAllChildren,
 *    deleteFromDocument, containsNode, modify
 *    (move/extend x forward/backward/left/right x
 *    character/word subset), toString, type.
 *    selectionchange is queued to the tick and dispatched
 *    on the document (mapped to <html>, the house rule);
 *    document.onselectionchange is honoured.
 *  - contenteditable editing: isContentEditable /
 *    contentEditable reflection, caret seeded on tap /
 *    focus, keyboard insert / Backspace / Enter (<br>) /
 *    ArrowLeft/Right (Shift extends) / Home/End,
 *    Ctrl+A/B/I/U, IME-committed codepoints, cancelable
 *    beforeinput + input events (inputType/data subset).
 *  - document.execCommand extended over CLIP-S1's field
 *    subset: copy/cut/paste now also work on the document
 *    selection and in contenteditable (system clipboard
 *    via the CLIP host store), selectAll really selects,
 *    delete, insertText, insertHTML (fragment subset),
 *    bold/italic/underline/strikeThrough (wrap in
 *    b/i/u/s, toggle-off unwraps, collapsed inserts an
 *    empty element and puts the caret inside - the typing
 *    style state is not modelled, stated),
 *    queryCommandSupported/State/Indeterminate/Value.
 *    Field (input/textarea) selectionStart/End/
 *    setSelectionRange/setRangeText live in jsrun.c.
 *
 * Stated limits: one selection range (addRange replaces,
 * as in Chrome); the Range handed out by getRangeAt is a
 * synced copy - mutating it does not move the selection;
 * getClientRects returns a single union box, not per-line
 * rects; selection toString joins text nodes with <br> as
 * newline, block boundaries add nothing; tap caret lands
 * at the end of the tapped node (no glyph hit test);
 * ArrowUp/Down keep scrolling; undo/redo are unsupported
 * (execCommand returns false); worker realm has no
 * selection surface. Per-page state joins the TAB-S2 live
 * blob via sel_live_table.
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
extern int js_focus_node(void);
extern int js_sel_info(char *buf, int cap, int *sel0,
                       int *sel1);
extern int js_sel_replace(const char *text);
extern int js_sel_select_all(void);
extern int js_dispatch_input(int node, const char *type,
                             const char *input_type,
                             const char *data);
extern void js_dom_event_named(int node, const char *type);
/* ui.c host bridge */
extern int dom_parent(int n);
extern int dom_child0(int n);
extern int dom_next_sib(int n);
extern int dom_prev_sib(int n);
extern int dom_node_dead(int n);
extern int dom_node_count(void);
extern void dom_tag_name(int n, char *buf, int cap);
extern int dom_get_attr(int n, const char *name, char *buf,
                        int cap);
extern void dom_set_attr(int n, const char *name,
                         const char *val);
extern void dom_del_attr(int n, const char *name);
extern int dom_has_attr(int n, const char *name);
extern int dom_text_get(int n, char *buf, int cap);
extern int dom_text_node_set(int n, const char *text);
extern void dom_html_set(int n, const char *html);
extern int dom_create_elem(const char *tag);
extern int dom_create_text(const char *text);
extern int dom_attach_at(int parent, int child, int ref);
extern int dom_clone_node(int n, int deep);
extern int dom_create_frag(void);
extern int dom_detach_node(int n);
extern int dom_node_field(int n);
extern int dom_node_geom(int n, int *x, int *y, int *w,
                         int *h, int *fx);
extern int dom_host_scroll_y(void);
extern int dom_query_all(const char *sel, int scope,
                         int *out, int cap);
extern int clip_host_set_text(const char *text,
                              const char *origin);
extern int clip_host_get_text(char *buf, int cap);

#define SEL_RANGES 64
#define SEL_TEXT_CAP 32768

struct sel_range {
    int used;
    int sn, so, en, eo;
};
struct sel_state {
    JSContext *ctx;
    JSValue selection;
    JSValue document;
    char origin[320];
    struct sel_range ranges[SEL_RANGES];
    int sel_range_idx; /* pool slot synced for getRangeAt */
    int has;           /* selection present */
    int an, ao, fn, fo; /* anchor / focus */
    int change_pending;
    int in_tick;
};
static struct sel_state g_sel;
static JSClassID g_range_class_id;
static JSClassID g_selection_class_id;

static void sel_marker(const char *what, long a)
{
    char buf[96];
    snprintf(buf, sizeof buf, "SEL %s %ld", what, a);
    js_host_marker(buf);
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
static int seq(const char *a, const char *b)
{
    return strcmp(a, b) == 0;
}
static JSValue sel_dom_error(JSContext *ctx, const char *name,
                             const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, name));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return JS_Throw(ctx, e);
}

/* ---------- DOM helpers ---------- */
static void tag_of(int n, char *buf, int cap)
{
    if (n < 0) {
        if (cap > 0)
            buf[0] = 0;
        return;
    }
    dom_tag_name(n, buf, cap);
}
static int is_text(int n)
{
    char t[24];
    tag_of(n, t, (int)sizeof t);
    return seq(t, "#text");
}
static int is_elem(int n)
{
    char t[24];
    if (n <= 0)
        return 0;
    tag_of(n, t, (int)sizeof t);
    return t[0] && t[0] != '#';
}
static int child_count(int n)
{
    int c, k = 0;
    for (c = dom_child0(n); c >= 0; c = dom_next_sib(c))
        if (!dom_node_dead(c))
            k++;
    return k;
}
static int child_at(int n, int idx)
{
    int c, k = 0;
    for (c = dom_child0(n); c >= 0; c = dom_next_sib(c)) {
        if (dom_node_dead(c))
            continue;
        if (k == idx)
            return c;
        k++;
    }
    return -1;
}
static int index_in_parent(int n)
{
    int p = dom_parent(n), c, k = 0;
    if (p < 0)
        return 0;
    for (c = dom_child0(p); c >= 0; c = dom_next_sib(c)) {
        if (dom_node_dead(c))
            continue;
        if (c == n)
            return k;
        k++;
    }
    return k;
}
static int is_ancestor(int a, int n)
{
    int x = n, guard = 0;
    while (x > 0 && guard++ < 512) {
        if (x == a)
            return 1;
        x = dom_parent(x);
    }
    return 0;
}
static int common_ancestor(int a, int b)
{
    int x = a, guard = 0;
    if (a < 0)
        return b;
    if (b < 0)
        return a;
    while (x >= 0 && guard++ < 512) {
        if (is_ancestor(x, b))
            return x;
        x = dom_parent(x);
    }
    return 0;
}
/* UTF-8 helpers: offsets at the JS surface are UTF-16
   code units */
static int u8_len(const unsigned char *s, int i, int n)
{
    unsigned char c = s[i];
    if (c < 0x80)
        return 1;
    if ((c & 0xE0) == 0xC0 && i + 1 < n)
        return 2;
    if ((c & 0xF0) == 0xE0 && i + 2 < n)
        return 3;
    if ((c & 0xF8) == 0xF0 && i + 3 < n)
        return 4;
    return 1;
}
static int u16_of_bytes(const char *s, int bytes)
{
    int i = 0, u = 0;
    while (i < bytes) {
        int l = u8_len((const unsigned char *)s, i, bytes);
        u += l == 4 ? 2 : 1;
        i += l;
    }
    return u;
}
static int bytes_of_u16(const char *s, int total, int u16)
{
    int i = 0, u = 0;
    while (i < total && u < u16) {
        int l = u8_len((const unsigned char *)s, i, total);
        u += l == 4 ? 2 : 1;
        i += l;
    }
    return i;
}
static char g_textbuf[SEL_TEXT_CAP];
static int text_bytes(int n, char *buf, int cap)
{
    int r = dom_text_get(n, buf, cap);
    return r < 0 ? 0 : r;
}
static int node_len(int n)
{
    if (n < 0)
        return 0;
    if (is_text(n)) {
        int b = text_bytes(n, g_textbuf, SEL_TEXT_CAP);
        return u16_of_bytes(g_textbuf, b);
    }
    return child_count(n);
}
static int clamp_off(int n, int off)
{
    int len = node_len(n);
    if (off < 0)
        return 0;
    if (off > len)
        return len;
    return off;
}
/* compare boundary points: -1 / 0 / 1 */
static int bp_cmp(int an, int ao, int bn, int bo)
{
    int ca, x, guard;
    if (an == bn)
        return ao < bo ? -1 : ao > bo ? 1 : 0;
    ca = common_ancestor(an, bn);
    if (ca == an) {
        /* a is an ancestor of b */
        x = bn;
        guard = 0;
        while (dom_parent(x) != an && dom_parent(x) > 0 &&
               guard++ < 512)
            x = dom_parent(x);
        return ao <= index_in_parent(x) ? -1 : 1;
    }
    if (ca == bn) {
        x = an;
        guard = 0;
        while (dom_parent(x) != bn && dom_parent(x) > 0 &&
               guard++ < 512)
            x = dom_parent(x);
        return bo <= index_in_parent(x) ? 1 : -1;
    }
    if (ca < 0)
        return an < bn ? -1 : 1;
    {
        int xa = an, xb = bn;
        guard = 0;
        while (dom_parent(xa) != ca && dom_parent(xa) > 0 &&
               guard++ < 512)
            xa = dom_parent(xa);
        guard = 0;
        while (dom_parent(xb) != ca && dom_parent(xb) > 0 &&
               guard++ < 512)
            xb = dom_parent(xb);
        return index_in_parent(xa) < index_in_parent(xb)
                   ? -1
                   : 1;
    }
}
static void range_normalize(struct sel_range *r)
{
    r->so = clamp_off(r->sn, r->so);
    r->eo = clamp_off(r->en, r->eo);
    if (bp_cmp(r->sn, r->so, r->en, r->eo) > 0) {
        r->en = r->sn;
        r->eo = r->so;
    }
}
/* document-order next node (preorder, light tree) */
static int preorder_next(int n, int scope)
{
    int c = dom_child0(n);
    while (c >= 0 && dom_node_dead(c))
        c = dom_next_sib(c);
    if (c >= 0)
        return c;
    while (n > 0 && n != scope) {
        c = dom_next_sib(n);
        while (c >= 0 && dom_node_dead(c))
            c = dom_next_sib(c);
        if (c >= 0)
            return c;
        n = dom_parent(n);
    }
    return -1;
}
/* text of a range into buf (br -> newline) */
static int range_text(struct sel_range *r, char *buf, int cap)
{
    int len = 0, ca, n, guard = 0;
    if (cap <= 0)
        return 0;
    buf[0] = 0;
    if (bp_cmp(r->sn, r->so, r->en, r->eo) >= 0)
        return 0;
    ca = common_ancestor(r->sn, r->en);
    n = ca;
    while (n >= 0 && guard++ < 8192) {
        char t[24];
        tag_of(n, t, (int)sizeof t);
        if (seq(t, "#text") && !dom_node_dead(n)) {
            int b = text_bytes(n, g_textbuf, SEL_TEXT_CAP);
            int from = 0, to = b;
            if (n == r->sn)
                from = bytes_of_u16(g_textbuf, b, r->so);
            if (n == r->en)
                to = bytes_of_u16(g_textbuf, b, r->eo);
            if (n != r->sn && n != r->en) {
                int idx = index_in_parent(n);
                int p = dom_parent(n);
                if (bp_cmp(p, idx + 1, r->sn, r->so) <= 0 ||
                    bp_cmp(p, idx, r->en, r->eo) >= 0)
                    from = to = 0;
            }
            if (to > from && len < cap - 1) {
                int k = to - from;
                if (len + k > cap - 1)
                    k = cap - 1 - len;
                memcpy(buf + len, g_textbuf + from,
                       (size_t)k);
                len += k;
                buf[len] = 0;
            }
        } else if (seq(t, "br") && !dom_node_dead(n)) {
            int idx = index_in_parent(n);
            int p = dom_parent(n);
            if (bp_cmp(p, idx, r->sn, r->so) >= 0 &&
                bp_cmp(p, idx + 1, r->en, r->eo) <= 0 &&
                len < cap - 1) {
                buf[len++] = '\n';
                buf[len] = 0;
            }
        }
        if (n == r->en && is_text(n))
            break;
        n = preorder_next(n, ca);
        if (n >= 0 && bp_cmp(n, 0, r->en, r->eo) > 0 &&
            !is_ancestor(n, r->en))
            break;
    }
    return len;
}

/* ---------- range contents clone / delete ---------- */
static int node_fully_in(struct sel_range *r, int n)
{
    int p = dom_parent(n), idx;
    if (p < 0)
        return 0;
    idx = index_in_parent(n);
    return bp_cmp(p, idx, r->sn, r->so) >= 0 &&
           bp_cmp(p, idx + 1, r->en, r->eo) <= 0;
}
static int node_intersects(struct sel_range *r, int n)
{
    int p = dom_parent(n), idx;
    if (p < 0)
        return is_ancestor(n, r->sn);
    idx = index_in_parent(n);
    return bp_cmp(p, idx + 1, r->sn, r->so) > 0 &&
           bp_cmp(p, idx, r->en, r->eo) < 0;
}
static int clone_partial(struct sel_range *r, int n, int depth)
{
    char t[24];
    int c, cl;
    if (depth > 64 || dom_node_dead(n))
        return -1;
    if (node_fully_in(r, n))
        return dom_clone_node(n, 1);
    tag_of(n, t, (int)sizeof t);
    if (seq(t, "#text")) {
        int b = text_bytes(n, g_textbuf, SEL_TEXT_CAP);
        int from = 0, to = b;
        static char sub[SEL_TEXT_CAP];
        if (n == r->sn)
            from = bytes_of_u16(g_textbuf, b, r->so);
        if (n == r->en)
            to = bytes_of_u16(g_textbuf, b, r->eo);
        if (to < from)
            to = from;
        memcpy(sub, g_textbuf + from, (size_t)(to - from));
        sub[to - from] = 0;
        return dom_create_text(sub);
    }
    if (!is_elem(n))
        return -1;
    cl = dom_clone_node(n, 0);
    if (cl < 0)
        return -1;
    for (c = dom_child0(n); c >= 0; c = dom_next_sib(c)) {
        int cc;
        if (dom_node_dead(c) || !node_intersects(r, c))
            continue;
        cc = clone_partial(r, c, depth + 1);
        if (cc >= 0)
            dom_attach_at(cl, cc, -1);
    }
    return cl;
}
static int range_clone_frag(struct sel_range *r)
{
    int frag = dom_create_frag(), ca, c;
    if (frag < 0)
        return -1;
    if (bp_cmp(r->sn, r->so, r->en, r->eo) >= 0)
        return frag;
    if (r->sn == r->en && is_text(r->sn)) {
        int cc = clone_partial(r, r->sn, 0);
        if (cc >= 0)
            dom_attach_at(frag, cc, -1);
        return frag;
    }
    ca = common_ancestor(r->sn, r->en);
    for (c = dom_child0(ca); c >= 0; c = dom_next_sib(c)) {
        int cc;
        if (dom_node_dead(c) || !node_intersects(r, c))
            continue;
        cc = clone_partial(r, c, 0);
        if (cc >= 0)
            dom_attach_at(frag, cc, -1);
    }
    return frag;
}
static void text_splice(int n, int from_u16, int to_u16,
                        const char *ins)
{
    static char buf[SEL_TEXT_CAP];
    static char out[SEL_TEXT_CAP];
    int b = text_bytes(n, buf, SEL_TEXT_CAP);
    int from = bytes_of_u16(buf, b, from_u16);
    int to = bytes_of_u16(buf, b, to_u16);
    int il = ins ? (int)strlen(ins) : 0;
    int o = 0;
    if (from + il + (b - to) >= SEL_TEXT_CAP)
        return;
    memcpy(out, buf, (size_t)from);
    o = from;
    if (il) {
        memcpy(out + o, ins, (size_t)il);
        o += il;
    }
    memcpy(out + o, buf + to, (size_t)(b - to));
    o += b - to;
    out[o] = 0;
    dom_text_node_set(n, out);
}
static void range_delete(struct sel_range *r)
{
    int ca, c;
    if (bp_cmp(r->sn, r->so, r->en, r->eo) >= 0)
        return;
    if (r->sn == r->en && is_text(r->sn)) {
        text_splice(r->sn, r->so, r->eo, "");
        r->eo = r->so;
        return;
    }
    if (is_text(r->sn))
        text_splice(r->sn, r->so, node_len(r->sn), "");
    if (is_text(r->en))
        text_splice(r->en, 0, r->eo, "");
    ca = common_ancestor(r->sn, r->en);
    c = dom_child0(ca);
    while (c >= 0) {
        int nx = dom_next_sib(c);
        if (!dom_node_dead(c) && node_fully_in(r, c))
            dom_detach_node(c);
        else if (!dom_node_dead(c) && is_elem(c) &&
                 node_intersects(r, c) &&
                 !is_ancestor(c, r->sn) &&
                 !is_ancestor(c, r->en)) {
            /* partially overlapped element that holds
               neither boundary: delete its insides */
            struct sel_range sub = *r;
            int cc = dom_child0(c);
            while (cc >= 0) {
                int nnx = dom_next_sib(cc);
                if (!dom_node_dead(cc) &&
                    node_fully_in(&sub, cc))
                    dom_detach_node(cc);
                cc = nnx;
            }
        }
        c = nx;
    }
    /* collapse to start */
    r->en = r->sn;
    r->eo = r->so;
}
/* split a text node at a UTF-16 offset; returns the new
   right-hand node (inserted after), or -1 */
static int split_text(int n, int off_u16)
{
    static char buf[SEL_TEXT_CAP];
    int b = text_bytes(n, buf, SEL_TEXT_CAP);
    int at = bytes_of_u16(buf, b, off_u16);
    int right;
    if (at <= 0 || at >= b)
        return -1;
    right = dom_create_text(buf + at);
    buf[at] = 0;
    dom_text_node_set(n, buf);
    if (right >= 0 && dom_parent(n) > 0)
        dom_attach_at(dom_parent(n), right,
                      dom_next_sib(n));
    return right;
}
/* insert node at a boundary point; returns 0 ok */
static int insert_at_bp(int node, int bn, int bo)
{
    if (is_text(bn)) {
        int p = dom_parent(bn);
        int right;
        if (p <= 0)
            return -1;
        if (bo <= 0)
            return dom_attach_at(p, node, bn);
        if (bo >= node_len(bn))
            return dom_attach_at(p, node, dom_next_sib(bn));
        right = split_text(bn, bo);
        return dom_attach_at(p, node, right);
    }
    if (bn <= 0)
        return -1;
    return dom_attach_at(bn, node, child_at(bn, bo));
}

/* ---------- selection core ---------- */
static void sel_queue_change(void)
{
    g_sel.change_pending = 1;
}
static void sel_set(int an, int ao, int fn, int fo)
{
    g_sel.has = 1;
    g_sel.an = an;
    g_sel.ao = clamp_off(an, ao);
    g_sel.fn = fn;
    g_sel.fo = clamp_off(fn, fo);
    sel_queue_change();
}
static void sel_clear(void)
{
    if (g_sel.has)
        sel_queue_change();
    g_sel.has = 0;
}
static int sel_is_backward(void)
{
    return g_sel.has &&
           bp_cmp(g_sel.an, g_sel.ao, g_sel.fn, g_sel.fo) > 0;
}
static void sel_ordered(struct sel_range *r)
{
    if (sel_is_backward()) {
        r->sn = g_sel.fn;
        r->so = g_sel.fo;
        r->en = g_sel.an;
        r->eo = g_sel.ao;
    } else {
        r->sn = g_sel.an;
        r->so = g_sel.ao;
        r->en = g_sel.fn;
        r->eo = g_sel.fo;
    }
    r->used = 1;
}
static int editable_root(int n)
{
    int x = n, guard = 0;
    while (x > 0 && guard++ < 512) {
        if (is_elem(x) && dom_has_attr(x, "contenteditable")) {
            char v[32];
            dom_get_attr(x, "contenteditable", v,
                         (int)sizeof v);
            if (seq(v, "false"))
                return -1;
            return x;
        }
        x = dom_parent(x);
    }
    return -1;
}
int sel_is_content_editable(int n)
{
    return editable_root(n) > 0;
}

/* ---------- Range JS surface ---------- */
static struct sel_range *range_of(JSContext *ctx,
                                  JSValueConst v)
{
    void *op = JS_GetOpaque(v, g_range_class_id);
    int idx;
    if (!op)
        return 0;
    idx = (int)(uintptr_t)op - 1;
    if (idx < 0 || idx >= SEL_RANGES)
        return 0;
    (void)ctx;
    return &g_sel.ranges[idx];
}
static JSValue range_wrap(JSContext *ctx, int idx)
{
    JSValue o = JS_NewObjectClass(ctx, g_range_class_id);
    if (JS_IsException(o))
        return o;
    JS_SetOpaque(o, (void *)(uintptr_t)(idx + 1));
    return o;
}
static int range_alloc(int sn, int so, int en, int eo)
{
    int i;
    for (i = 0; i < SEL_RANGES; i++) {
        if (!g_sel.ranges[i].used) {
            g_sel.ranges[i].used = 1;
            g_sel.ranges[i].sn = sn;
            g_sel.ranges[i].so = so;
            g_sel.ranges[i].en = en;
            g_sel.ranges[i].eo = eo;
            range_normalize(&g_sel.ranges[i]);
            return i;
        }
    }
    /* pool full: reuse the oldest non-selection slot */
    for (i = 0; i < SEL_RANGES; i++) {
        if (i != g_sel.sel_range_idx) {
            g_sel.ranges[i].sn = sn;
            g_sel.ranges[i].so = so;
            g_sel.ranges[i].en = en;
            g_sel.ranges[i].eo = eo;
            range_normalize(&g_sel.ranges[i]);
            return i;
        }
    }
    return 0;
}
static JSValue range_new(JSContext *ctx, int sn, int so,
                         int en, int eo)
{
    return range_wrap(ctx, range_alloc(sn, so, en, eo));
}
static int body_node(void)
{
    int out[1];
    if (dom_query_all("body", 0, out, 1) > 0)
        return out[0];
    if (dom_query_all("html", 0, out, 1) > 0)
        return out[0];
    return 0;
}
static JSValue range_ctor(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    int b = body_node();
    (void)t; (void)argc; (void)argv;
    return range_new(ctx, b, 0, b, 0);
}
enum {
    RG_START_CONTAINER, RG_START_OFFSET, RG_END_CONTAINER,
    RG_END_OFFSET, RG_COLLAPSED, RG_COMMON
};
static JSValue range_get(JSContext *ctx, JSValueConst t,
                         int magic)
{
    struct sel_range *r = range_of(ctx, t);
    if (!r)
        return JS_UNDEFINED;
    switch (magic) {
    case RG_START_CONTAINER:
        return js_el_wrap_node(r->sn);
    case RG_START_OFFSET:
        return JS_NewInt32(ctx, r->so);
    case RG_END_CONTAINER:
        return js_el_wrap_node(r->en);
    case RG_END_OFFSET:
        return JS_NewInt32(ctx, r->eo);
    case RG_COLLAPSED:
        return JS_NewBool(
            ctx, bp_cmp(r->sn, r->so, r->en, r->eo) == 0);
    default:
        return js_el_wrap_node(
            common_ancestor(r->sn, r->en));
    }
}
static int arg_node_off(JSContext *ctx, int argc,
                        JSValueConst *argv, int *node,
                        int *off)
{
    int32_t o = 0;
    if (argc < 2)
        return 0;
    *node = js_el_node_of(argv[0]);
    if (*node < 0)
        return 0;
    JS_ToInt32(ctx, &o, argv[1]);
    *off = o;
    return 1;
}
static JSValue range_set_start(JSContext *ctx, JSValueConst t,
                               int argc, JSValueConst *argv)
{
    struct sel_range *r = range_of(ctx, t);
    int n, o;
    if (!r || !arg_node_off(ctx, argc, argv, &n, &o))
        return JS_UNDEFINED;
    if (o < 0 || o > node_len(n))
        return sel_dom_error(ctx, "IndexSizeError",
                             "offset out of range");
    r->sn = n;
    r->so = o;
    if (bp_cmp(r->sn, r->so, r->en, r->eo) > 0 ||
        common_ancestor(r->sn, r->en) < 0) {
        r->en = n;
        r->eo = o;
    }
    return JS_UNDEFINED;
}
static JSValue range_set_end(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct sel_range *r = range_of(ctx, t);
    int n, o;
    if (!r || !arg_node_off(ctx, argc, argv, &n, &o))
        return JS_UNDEFINED;
    if (o < 0 || o > node_len(n))
        return sel_dom_error(ctx, "IndexSizeError",
                             "offset out of range");
    r->en = n;
    r->eo = o;
    if (bp_cmp(r->sn, r->so, r->en, r->eo) > 0) {
        r->sn = n;
        r->so = o;
    }
    return JS_UNDEFINED;
}
static JSValue range_set_before_after(JSContext *ctx,
                                      JSValueConst t, int argc,
                                      JSValueConst *argv,
                                      int magic)
{
    /* magic: 0 startBefore 1 startAfter 2 endBefore
       3 endAfter */
    struct sel_range *r = range_of(ctx, t);
    int n, p, idx;
    JSValueConst args[2];
    JSValue offv;
    if (!r || argc < 1)
        return JS_UNDEFINED;
    n = js_el_node_of(argv[0]);
    p = n > 0 ? dom_parent(n) : -1;
    if (p < 0)
        return sel_dom_error(ctx, "InvalidNodeTypeError",
                             "node has no parent");
    idx = index_in_parent(n) + (magic & 1 ? 1 : 0);
    args[0] = js_el_wrap_node(p);
    offv = JS_NewInt32(ctx, idx);
    args[1] = offv;
    if (magic < 2)
        range_set_start(ctx, t, 2, args);
    else
        range_set_end(ctx, t, 2, args);
    JS_FreeValue(ctx, args[0]);
    JS_FreeValue(ctx, offv);
    return JS_UNDEFINED;
}
static JSValue range_select_node(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv,
                                 int magic)
{
    struct sel_range *r = range_of(ctx, t);
    int n, p;
    if (!r || argc < 1)
        return JS_UNDEFINED;
    n = js_el_node_of(argv[0]);
    if (n < 0)
        return JS_UNDEFINED;
    if (magic == 0) { /* selectNode */
        p = dom_parent(n);
        if (p < 0)
            return sel_dom_error(
                ctx, "InvalidNodeTypeError",
                "node has no parent");
        r->sn = p;
        r->so = index_in_parent(n);
        r->en = p;
        r->eo = r->so + 1;
    } else { /* selectNodeContents */
        r->sn = n;
        r->so = 0;
        r->en = n;
        r->eo = node_len(n);
    }
    return JS_UNDEFINED;
}
static JSValue range_collapse(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    struct sel_range *r = range_of(ctx, t);
    int to_start = argc > 0 && JS_ToBool(ctx, argv[0]);
    if (!r)
        return JS_UNDEFINED;
    if (to_start) {
        r->en = r->sn;
        r->eo = r->so;
    } else {
        r->sn = r->en;
        r->so = r->eo;
    }
    return JS_UNDEFINED;
}
static JSValue range_clone_range(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    struct sel_range *r = range_of(ctx, t);
    (void)argc; (void)argv;
    if (!r)
        return JS_UNDEFINED;
    return range_new(ctx, r->sn, r->so, r->en, r->eo);
}
static JSValue range_clone_contents(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    struct sel_range *r = range_of(ctx, t);
    (void)argc; (void)argv;
    if (!r)
        return JS_UNDEFINED;
    return js_el_wrap_node(range_clone_frag(r));
}
static JSValue range_extract_contents(JSContext *ctx,
                                      JSValueConst t, int argc,
                                      JSValueConst *argv)
{
    struct sel_range *r = range_of(ctx, t);
    int frag;
    (void)argc; (void)argv;
    if (!r)
        return JS_UNDEFINED;
    frag = range_clone_frag(r);
    range_delete(r);
    sel_queue_change();
    return js_el_wrap_node(frag);
}
static JSValue range_delete_contents(JSContext *ctx,
                                     JSValueConst t, int argc,
                                     JSValueConst *argv)
{
    struct sel_range *r = range_of(ctx, t);
    (void)argc; (void)argv;
    if (r) {
        range_delete(r);
        sel_queue_change();
    }
    return JS_UNDEFINED;
}
static JSValue range_insert_node(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    struct sel_range *r = range_of(ctx, t);
    int n;
    if (!r || argc < 1)
        return JS_UNDEFINED;
    n = js_el_node_of(argv[0]);
    if (n <= 0)
        return JS_UNDEFINED;
    if (insert_at_bp(n, r->sn, r->so) != 0)
        return sel_dom_error(ctx, "HierarchyRequestError",
                             "cannot insert here");
    sel_queue_change();
    return JS_UNDEFINED;
}
static JSValue range_surround(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    struct sel_range *r = range_of(ctx, t);
    int n, frag, c;
    if (!r || argc < 1)
        return JS_UNDEFINED;
    n = js_el_node_of(argv[0]);
    if (n <= 0 || !is_elem(n))
        return sel_dom_error(ctx, "InvalidNodeTypeError",
                             "newParent must be an element");
    if (child_count(n) > 0)
        return sel_dom_error(ctx, "InvalidStateError",
                             "newParent has children");
    /* partially-selected non-text node check (subset):
       boundaries in different subtrees of the common
       ancestor with element ancestors between */
    if (r->sn != r->en) {
        int ca = common_ancestor(r->sn, r->en);
        if ((dom_parent(r->sn) != ca && !is_text(r->sn)) ||
            (dom_parent(r->en) != ca && !is_text(r->en)) ||
            (is_text(r->sn) && dom_parent(r->sn) != ca &&
             dom_parent(r->en) != ca &&
             dom_parent(r->sn) != dom_parent(r->en)))
            return sel_dom_error(
                ctx, "InvalidStateError",
                "range partially selects a node");
    }
    frag = range_clone_frag(r);
    range_delete(r);
    if (insert_at_bp(n, r->sn, r->so) != 0)
        return sel_dom_error(ctx, "HierarchyRequestError",
                             "cannot insert here");
    c = dom_child0(frag);
    while (c >= 0) {
        int nx = dom_next_sib(c);
        dom_attach_at(n, c, -1);
        c = nx;
    }
    r->sn = n;
    r->so = 0;
    r->en = n;
    r->eo = child_count(n);
    sel_queue_change();
    return JS_UNDEFINED;
}
static JSValue range_compare_bp(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    struct sel_range *r = range_of(ctx, t);
    struct sel_range *o;
    int32_t how = 0;
    int an, ao, bn, bo;
    if (!r || argc < 2)
        return JS_NewInt32(ctx, 0);
    JS_ToInt32(ctx, &how, argv[0]);
    o = range_of(ctx, argv[1]);
    if (!o)
        return JS_ThrowTypeError(ctx, "Range expected");
    /* how: 0 START_TO_START 1 START_TO_END
       2 END_TO_END 3 END_TO_START */
    /* this point: start for START_TO_*, end for END_TO_*;
       other point: start for *_TO_START, end for *_TO_END */
    an = (how == 0 || how == 1) ? r->sn : r->en;
    ao = (how == 0 || how == 1) ? r->so : r->eo;
    bn = (how == 0 || how == 3) ? o->sn : o->en;
    bo = (how == 0 || how == 3) ? o->so : o->eo;
    return JS_NewInt32(ctx, bp_cmp(an, ao, bn, bo));
}
static JSValue range_compare_point(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    struct sel_range *r = range_of(ctx, t);
    int n, o;
    if (!r || !arg_node_off(ctx, argc, argv, &n, &o))
        return JS_NewInt32(ctx, 0);
    if (bp_cmp(n, o, r->sn, r->so) < 0)
        return JS_NewInt32(ctx, -1);
    if (bp_cmp(n, o, r->en, r->eo) > 0)
        return JS_NewInt32(ctx, 1);
    return JS_NewInt32(ctx, 0);
}
static JSValue range_is_point_in(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    struct sel_range *r = range_of(ctx, t);
    int n, o;
    if (!r || !arg_node_off(ctx, argc, argv, &n, &o))
        return JS_FALSE;
    return JS_NewBool(
        ctx, bp_cmp(n, o, r->sn, r->so) >= 0 &&
                 bp_cmp(n, o, r->en, r->eo) <= 0);
}
static JSValue range_intersects_node(JSContext *ctx,
                                     JSValueConst t, int argc,
                                     JSValueConst *argv)
{
    struct sel_range *r = range_of(ctx, t);
    int n, p, idx;
    if (!r || argc < 1)
        return JS_FALSE;
    n = js_el_node_of(argv[0]);
    p = n > 0 ? dom_parent(n) : -1;
    if (p < 0)
        return JS_FALSE;
    idx = index_in_parent(n);
    return JS_NewBool(
        ctx, bp_cmp(p, idx, r->en, r->eo) < 0 &&
                 bp_cmp(p, idx + 1, r->sn, r->so) > 0);
}
static JSValue rect_obj(JSContext *ctx, int x, int y, int w,
                        int h)
{
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "x", JS_NewInt32(ctx, x));
    JS_SetPropertyStr(ctx, o, "y", JS_NewInt32(ctx, y));
    JS_SetPropertyStr(ctx, o, "width", JS_NewInt32(ctx, w));
    JS_SetPropertyStr(ctx, o, "height",
                      JS_NewInt32(ctx, h));
    JS_SetPropertyStr(ctx, o, "top", JS_NewInt32(ctx, y));
    JS_SetPropertyStr(ctx, o, "left", JS_NewInt32(ctx, x));
    JS_SetPropertyStr(ctx, o, "right",
                      JS_NewInt32(ctx, x + w));
    JS_SetPropertyStr(ctx, o, "bottom",
                      JS_NewInt32(ctx, y + h));
    return o;
}
static void range_rect(struct sel_range *r, int *x, int *y,
                       int *w, int *h)
{
    int nodes[2], i, x0 = 1 << 30, y0 = 1 << 30;
    int x1 = -(1 << 30), y1 = -(1 << 30), found = 0;
    nodes[0] = r->sn;
    nodes[1] = r->en;
    for (i = 0; i < 2; i++) {
        int n = nodes[i], guard = 0;
        while (n > 0 && !is_elem(n) && guard++ < 64)
            n = dom_parent(n);
        if (n > 0) {
            int gx, gy, gw, gh, fx;
            if (dom_node_geom(n, &gx, &gy, &gw, &gh, &fx)) {
                if (!fx)
                    gy -= dom_host_scroll_y();
                if (gx < x0) x0 = gx;
                if (gy < y0) y0 = gy;
                if (gx + gw > x1) x1 = gx + gw;
                if (gy + gh > y1) y1 = gy + gh;
                found = 1;
            }
        }
    }
    if (!found) {
        *x = *y = *w = *h = 0;
        return;
    }
    *x = x0;
    *y = y0;
    *w = x1 - x0;
    *h = y1 - y0;
}
static JSValue range_get_rects(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    struct sel_range *r = range_of(ctx, t);
    JSValue arr;
    int x, y, w, h;
    (void)argc; (void)argv;
    arr = JS_NewArray(ctx);
    if (!r)
        return arr;
    range_rect(r, &x, &y, &w, &h);
    JS_SetPropertyUint32(ctx, arr, 0,
                         rect_obj(ctx, x, y, w, h));
    return arr;
}
static JSValue range_get_bcr(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct sel_range *r = range_of(ctx, t);
    int x = 0, y = 0, w = 0, h = 0;
    (void)argc; (void)argv;
    if (r)
        range_rect(r, &x, &y, &w, &h);
    return rect_obj(ctx, x, y, w, h);
}
static JSValue range_to_string(JSContext *ctx, JSValueConst t,
                               int argc, JSValueConst *argv)
{
    struct sel_range *r = range_of(ctx, t);
    static char buf[SEL_TEXT_CAP];
    (void)argc; (void)argv;
    if (!r)
        return JS_NewString(ctx, "");
    range_text(r, buf, SEL_TEXT_CAP);
    return JS_NewString(ctx, buf);
}
static JSValue range_create_frag(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    const char *html;
    int frag;
    (void)t;
    frag = dom_create_frag();
    if (argc > 0) {
        html = JS_ToCString(ctx, argv[0]);
        if (html) {
            dom_html_set(frag, html);
            JS_FreeCString(ctx, html);
        }
    }
    return js_el_wrap_node(frag);
}
static JSValue range_detach(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    (void)ctx; (void)t; (void)argc; (void)argv;
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry range_proto[] = {
    JS_CGETSET_MAGIC_DEF("startContainer", range_get,
                         range_detach, RG_START_CONTAINER),
    JS_CGETSET_MAGIC_DEF("startOffset", range_get,
                         range_detach, RG_START_OFFSET),
    JS_CGETSET_MAGIC_DEF("endContainer", range_get,
                         range_detach, RG_END_CONTAINER),
    JS_CGETSET_MAGIC_DEF("endOffset", range_get,
                         range_detach, RG_END_OFFSET),
    JS_CGETSET_MAGIC_DEF("collapsed", range_get,
                         range_detach, RG_COLLAPSED),
    JS_CGETSET_MAGIC_DEF("commonAncestorContainer",
                         range_get, range_detach, RG_COMMON),
    JS_CFUNC_DEF("setStart", 2, range_set_start),
    JS_CFUNC_DEF("setEnd", 2, range_set_end),
    JS_CFUNC_MAGIC_DEF("setStartBefore", 1,
                       range_set_before_after, 0),
    JS_CFUNC_MAGIC_DEF("setStartAfter", 1,
                       range_set_before_after, 1),
    JS_CFUNC_MAGIC_DEF("setEndBefore", 1,
                       range_set_before_after, 2),
    JS_CFUNC_MAGIC_DEF("setEndAfter", 1,
                       range_set_before_after, 3),
    JS_CFUNC_MAGIC_DEF("selectNode", 1, range_select_node, 0),
    JS_CFUNC_MAGIC_DEF("selectNodeContents", 1,
                       range_select_node, 1),
    JS_CFUNC_DEF("collapse", 1, range_collapse),
    JS_CFUNC_DEF("cloneRange", 0, range_clone_range),
    JS_CFUNC_DEF("cloneContents", 0, range_clone_contents),
    JS_CFUNC_DEF("extractContents", 0,
                 range_extract_contents),
    JS_CFUNC_DEF("deleteContents", 0, range_delete_contents),
    JS_CFUNC_DEF("insertNode", 1, range_insert_node),
    JS_CFUNC_DEF("surroundContents", 1, range_surround),
    JS_CFUNC_DEF("compareBoundaryPoints", 2,
                 range_compare_bp),
    JS_CFUNC_DEF("comparePoint", 2, range_compare_point),
    JS_CFUNC_DEF("isPointInRange", 2, range_is_point_in),
    JS_CFUNC_DEF("intersectsNode", 1, range_intersects_node),
    JS_CFUNC_DEF("getClientRects", 0, range_get_rects),
    JS_CFUNC_DEF("getBoundingClientRect", 0, range_get_bcr),
    JS_CFUNC_DEF("createContextualFragment", 1,
                 range_create_frag),
    JS_CFUNC_DEF("detach", 0, range_detach),
    JS_CFUNC_DEF("toString", 0, range_to_string),
};

/* ---------- Selection JS surface ---------- */
enum {
    SL_ANCHOR_NODE, SL_ANCHOR_OFF, SL_FOCUS_NODE,
    SL_FOCUS_OFF, SL_COLLAPSED, SL_RANGE_COUNT, SL_TYPE,
    SL_DIRECTION
};
static JSValue selection_get(JSContext *ctx, JSValueConst t,
                             int magic)
{
    (void)t;
    switch (magic) {
    case SL_ANCHOR_NODE:
        return g_sel.has ? js_el_wrap_node(g_sel.an)
                         : JS_NULL;
    case SL_ANCHOR_OFF:
        return JS_NewInt32(ctx, g_sel.has ? g_sel.ao : 0);
    case SL_FOCUS_NODE:
        return g_sel.has ? js_el_wrap_node(g_sel.fn)
                         : JS_NULL;
    case SL_FOCUS_OFF:
        return JS_NewInt32(ctx, g_sel.has ? g_sel.fo : 0);
    case SL_COLLAPSED:
        return JS_NewBool(
            ctx, g_sel.has &&
                     bp_cmp(g_sel.an, g_sel.ao, g_sel.fn,
                            g_sel.fo) == 0);
    case SL_RANGE_COUNT:
        return JS_NewInt32(ctx, g_sel.has ? 1 : 0);
    case SL_TYPE:
        if (!g_sel.has)
            return JS_NewString(ctx, "None");
        return JS_NewString(
            ctx, bp_cmp(g_sel.an, g_sel.ao, g_sel.fn,
                        g_sel.fo) == 0
                     ? "Caret"
                     : "Range");
    default:
        if (!g_sel.has ||
            bp_cmp(g_sel.an, g_sel.ao, g_sel.fn, g_sel.fo) ==
                0)
            return JS_NewString(ctx, "none");
        return JS_NewString(ctx, sel_is_backward()
                                     ? "backward"
                                     : "forward");
    }
}
static JSValue selection_get_range_at(JSContext *ctx,
                                      JSValueConst t,
                                      int argc,
                                      JSValueConst *argv)
{
    int32_t idx = 0;
    struct sel_range r;
    (void)t;
    if (argc > 0)
        JS_ToInt32(ctx, &idx, argv[0]);
    if (!g_sel.has || idx != 0)
        return sel_dom_error(ctx, "IndexSizeError",
                             "no range at index");
    sel_ordered(&r);
    if (g_sel.sel_range_idx < 0)
        g_sel.sel_range_idx =
            range_alloc(r.sn, r.so, r.en, r.eo);
    else {
        g_sel.ranges[g_sel.sel_range_idx].used = 1;
        g_sel.ranges[g_sel.sel_range_idx].sn = r.sn;
        g_sel.ranges[g_sel.sel_range_idx].so = r.so;
        g_sel.ranges[g_sel.sel_range_idx].en = r.en;
        g_sel.ranges[g_sel.sel_range_idx].eo = r.eo;
    }
    return range_wrap(ctx, g_sel.sel_range_idx);
}
static JSValue selection_add_range(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    struct sel_range *r;
    (void)t;
    if (argc < 1)
        return JS_UNDEFINED;
    r = range_of(ctx, argv[0]);
    if (r)
        sel_set(r->sn, r->so, r->en, r->eo);
    return JS_UNDEFINED;
}
static JSValue selection_remove_range(JSContext *ctx,
                                      JSValueConst t, int argc,
                                      JSValueConst *argv)
{
    (void)ctx; (void)t; (void)argc; (void)argv;
    sel_clear();
    return JS_UNDEFINED;
}
static JSValue selection_remove_all(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    (void)ctx; (void)t; (void)argc; (void)argv;
    sel_clear();
    return JS_UNDEFINED;
}
static JSValue selection_collapse(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    int n, o = 0;
    int32_t oo = 0;
    (void)t;
    if (argc < 1 || JS_IsNull(argv[0]) ||
        JS_IsUndefined(argv[0])) {
        sel_clear();
        return JS_UNDEFINED;
    }
    n = js_el_node_of(argv[0]);
    if (argc > 1) {
        JS_ToInt32(ctx, &oo, argv[1]);
        o = oo;
    }
    if (n >= 0)
        sel_set(n, o, n, o);
    return JS_UNDEFINED;
}
static JSValue selection_set_base_extent(JSContext *ctx,
                                         JSValueConst t,
                                         int argc,
                                         JSValueConst *argv)
{
    int an, ao, fn, fo;
    JSValueConst a2[2];
    (void)t;
    if (argc < 4)
        return JS_UNDEFINED;
    a2[0] = argv[0];
    a2[1] = argv[1];
    if (!arg_node_off(ctx, 2, a2, &an, &ao))
        return JS_UNDEFINED;
    a2[0] = argv[2];
    a2[1] = argv[3];
    if (!arg_node_off(ctx, 2, a2, &fn, &fo))
        return JS_UNDEFINED;
    sel_set(an, ao, fn, fo);
    return JS_UNDEFINED;
}
static JSValue selection_extend(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    int n, o;
    (void)t;
    if (!g_sel.has)
        return sel_dom_error(ctx, "InvalidStateError",
                             "no selection to extend");
    if (!arg_node_off(ctx, argc, argv, &n, &o))
        return JS_UNDEFINED;
    sel_set(g_sel.an, g_sel.ao, n, o);
    return JS_UNDEFINED;
}
static JSValue selection_select_all_children(
    JSContext *ctx, JSValueConst t, int argc,
    JSValueConst *argv)
{
    int n;
    (void)t;
    if (argc < 1)
        return JS_UNDEFINED;
    n = js_el_node_of(argv[0]);
    if (n >= 0)
        sel_set(n, 0, n, node_len(n));
    return JS_UNDEFINED;
}
static JSValue selection_delete_from_doc(JSContext *ctx,
                                         JSValueConst t,
                                         int argc,
                                         JSValueConst *argv)
{
    struct sel_range r;
    (void)ctx; (void)t; (void)argc; (void)argv;
    if (!g_sel.has)
        return JS_UNDEFINED;
    sel_ordered(&r);
    range_delete(&r);
    sel_set(r.sn, r.so, r.sn, r.so);
    return JS_UNDEFINED;
}
static JSValue selection_contains_node(JSContext *ctx,
                                       JSValueConst t,
                                       int argc,
                                       JSValueConst *argv)
{
    int n, partial = 0, p, idx;
    struct sel_range r;
    (void)t;
    if (!g_sel.has || argc < 1)
        return JS_FALSE;
    n = js_el_node_of(argv[0]);
    if (argc > 1)
        partial = JS_ToBool(ctx, argv[1]);
    p = n > 0 ? dom_parent(n) : -1;
    if (p < 0)
        return JS_FALSE;
    idx = index_in_parent(n);
    sel_ordered(&r);
    if (partial)
        return JS_NewBool(
            ctx, bp_cmp(p, idx, r.en, r.eo) < 0 &&
                     bp_cmp(p, idx + 1, r.sn, r.so) > 0);
    return JS_NewBool(
        ctx, bp_cmp(p, idx, r.sn, r.so) >= 0 &&
                 bp_cmp(p, idx + 1, r.en, r.eo) <= 0);
}
static JSValue selection_to_string(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    struct sel_range r;
    static char buf[SEL_TEXT_CAP];
    (void)t; (void)argc; (void)argv;
    if (!g_sel.has)
        return JS_NewString(ctx, "");
    sel_ordered(&r);
    range_text(&r, buf, SEL_TEXT_CAP);
    return JS_NewString(ctx, buf);
}
/* move a boundary point by one character / word within
   its text node, crossing to neighbouring text nodes in
   the same editable root (subset) */
static int bp_step(int *node, int *off, int dir, int word)
{
    int n = *node, o = *off, guard = 0;
    while (guard++ < 64) {
        if (is_text(n)) {
            int len = node_len(n);
            if (dir > 0 && o < len) {
                if (word) {
                    static char buf[SEL_TEXT_CAP];
                    int b = text_bytes(n, buf, SEL_TEXT_CAP);
                    int at = bytes_of_u16(buf, b, o);
                    while (at < b && buf[at] == ' ')
                        at++;
                    while (at < b && buf[at] != ' ')
                        at++;
                    o = u16_of_bytes(buf, at);
                } else {
                    o++;
                }
                *node = n;
                *off = o;
                return 1;
            }
            if (dir < 0 && o > 0) {
                if (word) {
                    static char buf[SEL_TEXT_CAP];
                    int b = text_bytes(n, buf, SEL_TEXT_CAP);
                    int at = bytes_of_u16(buf, b, o);
                    while (at > 0 && buf[at - 1] == ' ')
                        at--;
                    while (at > 0 && buf[at - 1] != ' ')
                        at--;
                    o = u16_of_bytes(buf, at);
                } else {
                    o--;
                }
                *node = n;
                *off = o;
                return 1;
            }
        }
        /* cross to the next/prev text node in document
           order under the same root */
        {
            int root = editable_root(n);
            int scope = root > 0 ? root : body_node();
            int x = n, found = -1, g2 = 0;
            if (dir > 0) {
                while (g2++ < 4096) {
                    x = preorder_next(x, scope);
                    if (x < 0)
                        break;
                    if (is_text(x) && node_len(x) > 0) {
                        found = x;
                        break;
                    }
                }
                if (found < 0)
                    return 0;
                n = found;
                o = 0;
            } else {
                /* walk from scope collecting the last text
                   node before n */
                int y = scope;
                g2 = 0;
                while (y >= 0 && y != n && g2++ < 4096) {
                    if (is_text(y) && node_len(y) > 0)
                        found = y;
                    y = preorder_next(y, scope);
                }
                if (found < 0)
                    return 0;
                n = found;
                o = node_len(n);
            }
        }
    }
    return 0;
}
static JSValue selection_modify(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    const char *alter = "move", *dir = "forward",
               *gran = "character";
    int extend, fwd, word, n, o;
    (void)t;
    if (!g_sel.has)
        return JS_UNDEFINED;
    if (argc > 0)
        alter = JS_ToCString(ctx, argv[0]);
    if (argc > 1)
        dir = JS_ToCString(ctx, argv[1]);
    if (argc > 2)
        gran = JS_ToCString(ctx, argv[2]);
    extend = alter && seq(alter, "extend");
    fwd = !(dir && (seq(dir, "backward") ||
                    seq(dir, "left")));
    word = gran && seq(gran, "word");
    n = g_sel.fn;
    o = g_sel.fo;
    if (!extend && bp_cmp(g_sel.an, g_sel.ao, g_sel.fn,
                          g_sel.fo) != 0) {
        /* collapse to the edge in the move direction */
        struct sel_range r;
        sel_ordered(&r);
        if (fwd) {
            n = r.en;
            o = r.eo;
        } else {
            n = r.sn;
            o = r.so;
        }
        sel_set(n, o, n, o);
    } else if (bp_step(&n, &o, fwd ? 1 : -1, word)) {
        if (extend)
            sel_set(g_sel.an, g_sel.ao, n, o);
        else
            sel_set(n, o, n, o);
    }
    if (argc > 0 && alter)
        JS_FreeCString(ctx, alter);
    if (argc > 1 && dir)
        JS_FreeCString(ctx, dir);
    if (argc > 2 && gran)
        JS_FreeCString(ctx, gran);
    return JS_UNDEFINED;
}
static const JSCFunctionListEntry selection_proto[] = {
    JS_CGETSET_MAGIC_DEF("anchorNode", selection_get,
                         range_detach, SL_ANCHOR_NODE),
    JS_CGETSET_MAGIC_DEF("anchorOffset", selection_get,
                         range_detach, SL_ANCHOR_OFF),
    JS_CGETSET_MAGIC_DEF("focusNode", selection_get,
                         range_detach, SL_FOCUS_NODE),
    JS_CGETSET_MAGIC_DEF("focusOffset", selection_get,
                         range_detach, SL_FOCUS_OFF),
    JS_CGETSET_MAGIC_DEF("isCollapsed", selection_get,
                         range_detach, SL_COLLAPSED),
    JS_CGETSET_MAGIC_DEF("rangeCount", selection_get,
                         range_detach, SL_RANGE_COUNT),
    JS_CGETSET_MAGIC_DEF("type", selection_get,
                         range_detach, SL_TYPE),
    JS_CGETSET_MAGIC_DEF("direction", selection_get,
                         range_detach, SL_DIRECTION),
    JS_CFUNC_DEF("getRangeAt", 1, selection_get_range_at),
    JS_CFUNC_DEF("addRange", 1, selection_add_range),
    JS_CFUNC_DEF("removeRange", 1, selection_remove_range),
    JS_CFUNC_DEF("removeAllRanges", 0, selection_remove_all),
    JS_CFUNC_DEF("empty", 0, selection_remove_all),
    JS_CFUNC_DEF("collapse", 2, selection_collapse),
    JS_CFUNC_DEF("setPosition", 2, selection_collapse),
    JS_CFUNC_DEF("setBaseAndExtent", 4,
                 selection_set_base_extent),
    JS_CFUNC_DEF("extend", 2, selection_extend),
    JS_CFUNC_DEF("selectAllChildren", 1,
                 selection_select_all_children),
    JS_CFUNC_DEF("deleteFromDocument", 0,
                 selection_delete_from_doc),
    JS_CFUNC_DEF("containsNode", 2,
                 selection_contains_node),
    JS_CFUNC_DEF("modify", 3, selection_modify),
    JS_CFUNC_DEF("toString", 0, selection_to_string),
};

/* ---------- editing ---------- */
static int sel_in_editable(void)
{
    return g_sel.has && editable_root(g_sel.an) > 0;
}
static void caret_to_end_of(int root)
{
    /* last text node in the editable, else the root */
    int n = root, last = -1, guard = 0;
    while (n >= 0 && guard++ < 4096) {
        if (is_text(n))
            last = n;
        n = preorder_next(n, root);
    }
    if (last >= 0)
        sel_set(last, node_len(last), last,
                node_len(last));
    else
        sel_set(root, child_count(root), root,
                child_count(root));
}
static int edit_insert(const char *text,
                       const char *input_type)
{
    struct sel_range r;
    int root, tn;
    if (!sel_in_editable()) {
        int f = js_focus_node();
        root = f > 0 ? editable_root(f) : -1;
        if (root < 0)
            return 0;
        caret_to_end_of(root);
    }
    root = editable_root(g_sel.an);
    if (js_dispatch_input(root, "beforeinput", input_type,
                          text))
        return 0; /* canceled */
    sel_ordered(&r);
    range_delete(&r);
    tn = dom_create_text(text);
    if (tn < 0)
        return 0;
    if (insert_at_bp(tn, r.sn, r.so) != 0)
        return 0;
    sel_set(tn, node_len(tn), tn, node_len(tn));
    js_dispatch_input(root, "input", input_type, text);
    sel_marker("edit-insert", (long)strlen(text));
    return 1;
}
static int edit_delete(int forward)
{
    struct sel_range r;
    int root;
    const char *itype = forward ? "deleteContentForward"
                                : "deleteContentBackward";
    if (!sel_in_editable())
        return 0;
    root = editable_root(g_sel.an);
    if (js_dispatch_input(root, "beforeinput", itype, ""))
        return 0;
    sel_ordered(&r);
    if (bp_cmp(r.sn, r.so, r.en, r.eo) == 0) {
        int n = r.sn, o = r.so;
        if (!bp_step(&n, &o, forward ? 1 : -1, 0))
            return 0;
        if (forward) {
            r.en = n;
            r.eo = o;
        } else {
            r.sn = n;
            r.so = o;
        }
    }
    range_delete(&r);
    sel_set(r.sn, r.so, r.sn, r.so);
    js_dispatch_input(root, "input", itype, "");
    sel_marker("edit-delete", forward);
    return 1;
}
static int edit_insert_br(void)
{
    struct sel_range r;
    int root, br;
    if (!sel_in_editable()) {
        int f = js_focus_node();
        root = f > 0 ? editable_root(f) : -1;
        if (root < 0)
            return 0;
        caret_to_end_of(root);
    }
    root = editable_root(g_sel.an);
    if (js_dispatch_input(root, "beforeinput",
                          "insertParagraph", ""))
        return 0;
    sel_ordered(&r);
    range_delete(&r);
    br = dom_create_elem("br");
    if (br < 0 || insert_at_bp(br, r.sn, r.so) != 0)
        return 0;
    {
        int p = dom_parent(br);
        int idx = index_in_parent(br) + 1;
        sel_set(p, idx, p, idx);
    }
    js_dispatch_input(root, "input", "insertParagraph", "");
    sel_marker("edit-br", 1);
    return 1;
}
static int wrap_selection(const char *tag)
{
    struct sel_range r;
    int el, frag, c, root;
    if (!sel_in_editable())
        return 0;
    root = editable_root(g_sel.an);
    sel_ordered(&r);
    /* toggle off: selection wholly inside one such
       element -> unwrap it */
    {
        int x = r.sn, guard = 0;
        while (x > 0 && x != root && guard++ < 64) {
            char t[24];
            tag_of(x, t, (int)sizeof t);
            if (seq(t, tag) && is_ancestor(x, r.en)) {
                int p = dom_parent(x);
                int first = dom_child0(x);
                int last = first;
                c = first;
                while (c >= 0) {
                    int nx = dom_next_sib(c);
                    last = c;
                    dom_attach_at(p, c, x);
                    c = nx;
                }
                dom_detach_node(x);
                if (first >= 0 && is_text(first) &&
                    first == last)
                    sel_set(first, 0, first,
                            node_len(first));
                else if (first >= 0)
                    sel_set(p, index_in_parent(first), p,
                            index_in_parent(last) + 1);
                js_dispatch_input(root, "input",
                                  "formatRemove", "");
                sel_marker("edit-unwrap", 1);
                return 1;
            }
            x = dom_parent(x);
        }
    }
    el = dom_create_elem(tag);
    if (el < 0)
        return 0;
    if (bp_cmp(r.sn, r.so, r.en, r.eo) == 0) {
        /* collapsed: empty element, caret inside */
        if (insert_at_bp(el, r.sn, r.so) != 0)
            return 0;
        sel_set(el, 0, el, 0);
        js_dispatch_input(root, "input", "formatBold", "");
        sel_marker("edit-wrap-empty", 1);
        return 1;
    }
    frag = range_clone_frag(&r);
    range_delete(&r);
    if (insert_at_bp(el, r.sn, r.so) != 0)
        return 0;
    c = dom_child0(frag);
    while (c >= 0) {
        int nx = dom_next_sib(c);
        dom_attach_at(el, c, -1);
        c = nx;
    }
    {
        int first = dom_child0(el);
        int last = first;
        while (last >= 0 && dom_next_sib(last) >= 0)
            last = dom_next_sib(last);
        if (first >= 0 && is_text(first) && first == last)
            sel_set(first, 0, first, node_len(first));
        else
            sel_set(el, 0, el, child_count(el));
    }
    js_dispatch_input(root, "input", "formatBold", "");
    sel_marker("edit-wrap", 1);
    return 1;
}
static int query_state_tag(const char *tag)
{
    int x, guard = 0;
    if (!g_sel.has)
        return 0;
    x = g_sel.an;
    while (x > 0 && guard++ < 64) {
        char t[24];
        tag_of(x, t, (int)sizeof t);
        if (seq(t, tag))
            return 1;
        x = dom_parent(x);
    }
    return 0;
}

/* ---------- execCommand (extends CLIP-S1) ---------- */
static const char *cmd_tag(const char *cmd)
{
    if (seq(cmd, "bold"))
        return "b";
    if (seq(cmd, "italic"))
        return "i";
    if (seq(cmd, "underline"))
        return "u";
    if (seq(cmd, "strikeThrough"))
        return "s";
    return 0;
}
static int cmd_supported(const char *cmd)
{
    return seq(cmd, "copy") || seq(cmd, "cut") ||
           seq(cmd, "paste") || seq(cmd, "selectAll") ||
           seq(cmd, "delete") || seq(cmd, "insertText") ||
           seq(cmd, "insertHTML") || cmd_tag(cmd) != 0;
}
static JSValue sel_exec_command(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    static char buf[8192];
    const char *cmd, *val = "";
    int ok = 0, sel0 = 0, sel1 = 0;
    (void)t;
    if (argc < 1)
        return JS_FALSE;
    cmd = JS_ToCString(ctx, argv[0]);
    if (!cmd)
        return JS_EXCEPTION;
    if (argc > 2 && !JS_IsNull(argv[2]) &&
        !JS_IsUndefined(argv[2]))
        val = JS_ToCString(ctx, argv[2]);
    if (seq(cmd, "copy") || seq(cmd, "cut")) {
        if (js_sel_info(buf, (int)sizeof buf, &sel0,
                        &sel1) &&
            sel1 > sel0) {
            static char sel[8192];
            int n = sel1 - sel0;
            if (n > 8191)
                n = 8191;
            memcpy(sel, buf + sel0, (size_t)n);
            sel[n] = 0;
            clip_host_set_text(sel, g_sel.origin);
            if (seq(cmd, "cut"))
                js_sel_replace("");
            ok = 1;
        } else if (g_sel.has) {
            struct sel_range r;
            static char sel[8192];
            sel_ordered(&r);
            if (range_text(&r, sel, (int)sizeof sel) > 0) {
                clip_host_set_text(sel, g_sel.origin);
                if (seq(cmd, "cut") && sel_in_editable())
                    edit_delete(0);
                ok = 1;
            }
        }
    } else if (seq(cmd, "paste")) {
        int n = clip_host_get_text(buf, (int)sizeof buf);
        if (n > 0) {
            if (sel_in_editable())
                ok = edit_insert(buf, "insertFromPaste");
            else
                ok = js_sel_replace(buf);
        }
    } else if (seq(cmd, "selectAll")) {
        int f = js_focus_node();
        int root = f > 0 ? editable_root(f) : -1;
        if (root > 0) {
            sel_set(root, 0, root, node_len(root));
            ok = 1;
        } else if (js_sel_info(buf, (int)sizeof buf,
                               &sel0, &sel1)) {
            ok = js_sel_select_all();
        } else {
            int b = body_node();
            if (b > 0) {
                sel_set(b, 0, b, node_len(b));
                ok = 1;
            }
        }
    } else if (seq(cmd, "delete")) {
        if (sel_in_editable())
            ok = edit_delete(0);
        else
            ok = js_sel_replace("");
    } else if (seq(cmd, "insertText")) {
        if (sel_in_editable() || js_focus_node() > 0)
            ok = edit_insert(val, "insertText");
        if (!ok)
            ok = js_sel_replace(val);
    } else if (seq(cmd, "insertHTML")) {
        if (sel_in_editable()) {
            struct sel_range r;
            int frag, c, root = editable_root(g_sel.an);
            sel_ordered(&r);
            range_delete(&r);
            frag = dom_create_frag();
            dom_html_set(frag, val);
            c = dom_child0(frag);
            ok = 1;
            while (c >= 0) {
                int nx = dom_next_sib(c);
                if (insert_at_bp(c, r.sn, r.so) != 0)
                    ok = 0;
                /* advance the insertion point past c */
                r.sn = dom_parent(c);
                r.so = index_in_parent(c) + 1;
                c = nx;
            }
            sel_set(r.sn, r.so, r.sn, r.so);
            js_dispatch_input(root, "input", "insertHTML",
                              "");
        }
    } else if (cmd_tag(cmd)) {
        ok = wrap_selection(cmd_tag(cmd));
    }
    sel_marker(cmd, ok);
    if (val && val[0])
        JS_FreeCString(ctx, val);
    JS_FreeCString(ctx, cmd);
    return JS_NewBool(ctx, ok);
}
static JSValue sel_query_supported(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    const char *cmd;
    int ok = 0;
    (void)t;
    if (argc < 1)
        return JS_FALSE;
    cmd = JS_ToCString(ctx, argv[0]);
    if (cmd) {
        ok = cmd_supported(cmd);
        JS_FreeCString(ctx, cmd);
    }
    return JS_NewBool(ctx, ok);
}
static JSValue sel_query_state(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    const char *cmd;
    int ok = 0;
    (void)t;
    if (argc < 1)
        return JS_FALSE;
    cmd = JS_ToCString(ctx, argv[0]);
    if (cmd) {
        if (cmd_tag(cmd))
            ok = query_state_tag(cmd_tag(cmd));
        JS_FreeCString(ctx, cmd);
    }
    return JS_NewBool(ctx, ok);
}
static JSValue sel_query_value(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    return JS_NewString(ctx, "");
}

/* ---------- host hooks (ui.c) ---------- */
/* tap landed on node inside an editable: caret to the end
   of the tapped node (no glyph hit test, stated) */
void sel_tap_caret(int node)
{
    int root = node > 0 ? editable_root(node) : -1;
    if (root < 0)
        return;
    if (is_text(node))
        sel_set(node, node_len(node), node, node_len(node));
    else
        caret_to_end_of(root);
    sel_marker("tap-caret", node);
}
int sel_host_key(int ch, int mods)
{
    int f = js_focus_node();
    int root = f > 0 ? editable_root(f) : -1;
    if (root < 0)
        return 0;
    if (!sel_in_editable())
        caret_to_end_of(root);
    if (mods & 2) { /* ctrl */
        if (ch == 'a' || ch == 'A') {
            sel_set(root, 0, root, node_len(root));
            return 1;
        }
        if (ch == 'b' || ch == 'B')
            return wrap_selection("b");
        if (ch == 'i' || ch == 'I')
            return wrap_selection("i");
        if (ch == 'u' || ch == 'U')
            return wrap_selection("u");
        return 0;
    }
    if (ch == 0x08)
        return edit_delete(0);
    if (ch == 0x0A)
        return edit_insert_br();
    if (ch == 0x112 || ch == 0x113) { /* left/right */
        int n = g_sel.fn, o = g_sel.fo;
        int dir = ch == 0x112 ? -1 : 1;
        if (!(mods & 1) &&
            bp_cmp(g_sel.an, g_sel.ao, g_sel.fn,
                   g_sel.fo) != 0) {
            struct sel_range r;
            sel_ordered(&r);
            if (dir < 0)
                sel_set(r.sn, r.so, r.sn, r.so);
            else
                sel_set(r.en, r.eo, r.en, r.eo);
            return 1;
        }
        if (bp_step(&n, &o, dir, 0)) {
            if (mods & 1)
                sel_set(g_sel.an, g_sel.ao, n, o);
            else
                sel_set(n, o, n, o);
        }
        return 1;
    }
    if (ch == 0x114) { /* Home: start of editable */
        int first = -1, n = root, guard = 0;
        while (n >= 0 && guard++ < 4096) {
            if (is_text(n)) {
                first = n;
                break;
            }
            n = preorder_next(n, root);
        }
        if (first >= 0) {
            if (mods & 1)
                sel_set(g_sel.an, g_sel.ao, first, 0);
            else
                sel_set(first, 0, first, 0);
        }
        return 1;
    }
    if (ch == 0x115) { /* End */
        if (mods & 1) {
            int an = g_sel.an, ao = g_sel.ao;
            caret_to_end_of(root);
            sel_set(an, ao, g_sel.fn, g_sel.fo);
        } else {
            caret_to_end_of(root);
        }
        return 1;
    }
    if (ch >= 0x20 && ch < 0x7F) {
        char s[2];
        s[0] = (char)ch;
        s[1] = 0;
        return edit_insert(s, "insertText");
    }
    return 0;
}
int sel_host_codepoint(int cp)
{
    char s[8];
    int n = 0;
    int f = js_focus_node();
    if (f <= 0 || editable_root(f) < 0)
        return 0;
    if (cp < 0x80) {
        s[n++] = (char)cp;
    } else if (cp < 0x800) {
        s[n++] = (char)(0xC0 | (cp >> 6));
        s[n++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        s[n++] = (char)(0xE0 | (cp >> 12));
        s[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        s[n++] = (char)(0x80 | (cp & 0x3F));
    } else {
        s[n++] = (char)(0xF0 | (cp >> 18));
        s[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        s[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        s[n++] = (char)(0x80 | (cp & 0x3F));
    }
    s[n] = 0;
    return edit_insert(s, "insertText");
}

/* ---------- install / tick / lifecycle ---------- */
static JSValue sel_get_selection(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    return JS_DupValue(ctx, g_sel.selection);
}
static JSValue sel_create_range(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    (void)t; (void)argc; (void)argv;
    return range_ctor(ctx, t, 0, 0);
}
void sel_tick(void)
{
    int b;
    JSValue h;
    if (!g_sel.ctx || !g_sel.change_pending || g_sel.in_tick)
        return;
    g_sel.change_pending = 0;
    g_sel.in_tick = 1;
    b = body_node();
    if (b > 0)
        js_dom_event_named(b, "selectionchange");
    h = JS_GetPropertyStr(g_sel.ctx, g_sel.document,
                          "onselectionchange");
    if (JS_IsFunction(g_sel.ctx, h)) {
        JSValue ev = JS_NewObject(g_sel.ctx);
        JSValue r;
        JS_SetPropertyStr(g_sel.ctx, ev, "type",
                          JS_NewString(g_sel.ctx,
                                       "selectionchange"));
        JS_SetPropertyStr(g_sel.ctx, ev, "target",
                          JS_DupValue(g_sel.ctx,
                                      g_sel.document));
        r = JS_Call(g_sel.ctx, h, g_sel.document, 1, &ev);
        JS_FreeValue(g_sel.ctx, r);
        JS_FreeValue(g_sel.ctx, ev);
    }
    JS_FreeValue(g_sel.ctx, h);
    g_sel.in_tick = 0;
    sel_marker("selectionchange", g_sel.has);
}
void sel_end_page(void)
{
    if (g_sel.ctx) {
        JS_FreeValue(g_sel.ctx, g_sel.selection);
        JS_FreeValue(g_sel.ctx, g_sel.document);
    }
    memset(&g_sel, 0, sizeof g_sel);
    g_sel.selection = JS_UNDEFINED;
    g_sel.document = JS_UNDEFINED;
    g_sel.sel_range_idx = -1;
}
void *sel_live_table(int *size)
{
    *size = (int)sizeof g_sel;
    return &g_sel;
}
static void origin_of(const char *url, char *out, int cap)
{
    const char *p = strstr(url, "://");
    int i = 0;
    if (!p) {
        scopy(out, url, cap);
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
/* document.createTextNode / createDocumentFragment were
   missing from the DOM surface entirely (SEL-S1 found it:
   Range.insertNode takes text nodes); add both here. */
static JSValue doc_create_text_node(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    const char *t = argc > 0
        ? JS_ToCString(ctx, argv[0]) : NULL;
    int n = dom_create_text(t ? t : "");
    if (t)
        JS_FreeCString(ctx, t);
    (void)this_val;
    return js_el_wrap_node(n);
}

static JSValue doc_create_fragment(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return js_el_wrap_node(dom_create_frag());
}

void sel_install(JSContext *ctx, JSRuntime *rt, JSValue glob,
                 const char *url)
{
    JSValue ctor, proto, doc, selobj;
    static const struct {
        const char *name;
        int val;
    } consts[] = {
        { "START_TO_START", 0 }, { "START_TO_END", 1 },
        { "END_TO_END", 2 },     { "END_TO_START", 3 },
    };
    int i;
    memset(&g_sel, 0, sizeof g_sel);
    g_sel.ctx = ctx;
    g_sel.selection = JS_UNDEFINED;
    g_sel.document = JS_UNDEFINED;
    g_sel.sel_range_idx = -1;
    origin_of(url ? url : "", g_sel.origin,
              (int)sizeof g_sel.origin);
    if (!g_range_class_id)
        JS_NewClassID(&g_range_class_id);
    if (!g_selection_class_id)
        JS_NewClassID(&g_selection_class_id);
    {
        JSClassDef def;
        memset(&def, 0, sizeof def);
        def.class_name = "Range";
        JS_NewClass(rt, g_range_class_id, &def);
        memset(&def, 0, sizeof def);
        def.class_name = "Selection";
        JS_NewClass(rt, g_selection_class_id, &def);
    }
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, range_proto,
        (int)(sizeof range_proto / sizeof range_proto[0]));
    JS_SetClassProto(ctx, g_range_class_id, proto);
    ctor = JS_NewCFunction2(ctx, range_ctor, "Range", 0,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, proto));
    for (i = 0; i < 4; i++) {
        JS_SetPropertyStr(ctx, ctor, consts[i].name,
                          JS_NewInt32(ctx, consts[i].val));
        JS_SetPropertyStr(ctx, proto, consts[i].name,
                          JS_NewInt32(ctx, consts[i].val));
    }
    JS_SetPropertyStr(ctx, glob, "Range", ctor);
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(
        ctx, proto, selection_proto,
        (int)(sizeof selection_proto /
              sizeof selection_proto[0]));
    JS_SetClassProto(ctx, g_selection_class_id, proto);
    ctor = JS_NewCFunction2(ctx, range_ctor, "Selection", 0,
                            JS_CFUNC_constructor, 0);
    JS_SetPropertyStr(ctx, ctor, "prototype",
                      JS_DupValue(ctx, proto));
    JS_SetPropertyStr(ctx, glob, "Selection", ctor);
    selobj = JS_NewObjectClass(ctx, g_selection_class_id);
    g_sel.selection = JS_DupValue(ctx, selobj);
    JS_SetPropertyStr(ctx, glob, "getSelection",
                      JS_NewCFunction(ctx, sel_get_selection,
                                      "getSelection", 0));
    doc = JS_GetPropertyStr(ctx, glob, "document");
    if (JS_IsObject(doc)) {
        JS_SetPropertyStr(ctx, doc, "getSelection",
                          JS_NewCFunction(
                              ctx, sel_get_selection,
                              "getSelection", 0));
        JS_SetPropertyStr(ctx, doc, "createTextNode",
                          JS_NewCFunction(
                              ctx, doc_create_text_node,
                              "createTextNode", 1));
        JS_SetPropertyStr(
            ctx, doc, "createDocumentFragment",
            JS_NewCFunction(ctx, doc_create_fragment,
                            "createDocumentFragment", 0));
        JS_SetPropertyStr(ctx, doc, "createRange",
                          JS_NewCFunction(
                              ctx, sel_create_range,
                              "createRange", 0));
        /* extend CLIP-S1's execCommand subset */
        JS_SetPropertyStr(ctx, doc, "execCommand",
                          JS_NewCFunction(
                              ctx, sel_exec_command,
                              "execCommand", 1));
        JS_SetPropertyStr(
            ctx, doc, "queryCommandSupported",
            JS_NewCFunction(ctx, sel_query_supported,
                            "queryCommandSupported", 1));
        JS_SetPropertyStr(
            ctx, doc, "queryCommandState",
            JS_NewCFunction(ctx, sel_query_state,
                            "queryCommandState", 1));
        JS_SetPropertyStr(
            ctx, doc, "queryCommandIndeterminate",
            JS_NewCFunction(ctx, sel_query_state,
                            "queryCommandIndeterminate", 1));
        JS_SetPropertyStr(
            ctx, doc, "queryCommandValue",
            JS_NewCFunction(ctx, sel_query_value,
                            "queryCommandValue", 1));
        JS_SetPropertyStr(ctx, doc, "onselectionchange",
                          JS_NULL);
        g_sel.document = JS_DupValue(ctx, doc);
    }
    JS_FreeValue(ctx, doc);
    JS_FreeValue(ctx, selobj);
    sel_marker("install", 1);
}
