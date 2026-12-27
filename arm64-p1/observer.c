/* observer.c - OBSERVER-S1: IntersectionObserver,
 * ResizeObserver and MutationObserver subsets.
 *
 * Compiled in the BUILD_UI float group (QuickJS cluster).
 *
 * Geometry comes from the ui.c line model through
 * dom_node_geom (union of the node's laid-out lines;
 * a content-line box approximation, stated in ui.c):
 * a block's specified width/height land in the line
 * width / line height, an inline element reports its
 * line's width, padding/border above the first line
 * are outside the rect.  The viewport is the layout
 * viewport (js_host_view_w/h, 1008x2032 CSS px);
 * boundingClientRect y is page y minus the page
 * scroll offset (fixed-subtree lines ignore scroll).
 *
 * IntersectionObserver: root (element or viewport),
 * rootMargin (px / %, 1-4 values, % of root size),
 * threshold (number or list, validated 0..1, sorted),
 * delay (ms throttle).  Entries fire from the tick
 * pump when the threshold index or isIntersecting
 * changes, plus one initial entry per target.
 * scrollMargin is not modelled (stated).
 *
 * ResizeObserver: observe(target, {box}) with
 * content-box (default; geom minus computed padding
 * and border), border-box and
 * device-pixel-content-box (= border-box at DPR 1,
 * stated).  Entries carry contentRect, borderBoxSize,
 * contentBoxSize, devicePixelContentBoxSize.  One
 * delivery per observer per tick; a callback that
 * keeps resizing is cut off after 8 consecutive
 * delivery ticks (loop protection, stated - no window
 * error event is dispatched).
 *
 * MutationObserver: snapshot-diff model (stated).
 * observe() snapshots the target subtree (node ids,
 * parents, siblings, attributes, text); delivery
 * diffs the snapshot against the live tree and
 * synthesises childList / attributes / characterData
 * records.  Script mutations deliver as a microtask
 * (js_drain_jobs calls observer_microtask after the
 * promise queue empties); host-side mutations (typing,
 * popover open, ...) deliver on the next tick.
 * Consequences of the diff model, stated: a mutation
 * undone before delivery leaves no record, record
 * order is removals/additions/attributes/characterData
 * rather than mutation order, oldValue is truncated
 * (attribute 39 chars, text 63), re-observe()
 * resnapshots and discards a pending diff, and
 * transient registered observers are not modelled.
 * Caps (stated): 16 observers of each kind, 32 targets
 * each, snapshot pool 512 nodes / 192 per registration,
 * 4 attributes captured per node (hash-checked, so a
 * change past the truncation still records).
 *
 * Page realm only (worker realm observers not
 * modelled, stated).  All per-page state lives in
 * g_obs, which joins the TAB-S2 live-page blob via
 * observer_live_table.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "quickjs.h"

typedef unsigned long long u64;
extern u64 js_host_millis(void);
extern void js_host_marker(const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);
extern int js_host_view_w(void);
extern int js_host_view_h(void);
extern JSValue js_el_wrap_node(int node);
extern int js_el_node_of(JSValueConst v);
extern void js_report_exc(JSContext *ctx);
extern void js_arm_deadline(int ms);
extern void js_clear_deadline(void);
/* ui.c host bridge */
extern int dom_node_geom(int n, int *x, int *y, int *w,
                         int *h, int *fx);
extern int dom_host_scroll_y(void);
extern int dom_parent(int n);
extern int dom_child0(int n);
extern int dom_next_sib(int n);
extern int dom_prev_sib(int n);
extern void dom_tag_name(int n, char *buf, int cap);
extern int dom_attr_names(int n, char names[][16],
                          int cap);
extern int dom_get_attr(int n, const char *name,
                        char *buf, int cap);
extern int dom_text_get(int n, char *buf, int cap);
extern int dom_computed(int n, const char *prop,
                        char *buf, int cap);
extern int dom_is_connected(int n);

#define OBS_MAX 16          /* observers per kind */
#define OBS_MAX_TARGETS 32
#define OBS_MAX_THRESH 16
#define MO_SNAP_POOL 384
#define MO_SNAP_PER_REG 192
#define MO_MAX_REGS 32
#define MO_MAX_FILTER 8

static void obs_marker(const char *what, long a, long b)
{
    char buf[96];
    snprintf(buf, sizeof buf, "OBSERVER %s %ld %ld",
             what, a, b);
    js_host_marker(buf);
}
static JSValue obs_dom_error(JSContext *ctx,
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
static JSValue obs_throw(JSContext *ctx, const char *name,
                         const char *msg)
{
    return JS_Throw(ctx, obs_dom_error(ctx, name, msg));
}

/* ---------- shared plain entry data ---------- */
struct obs_rect {
    double x, y, w, h;
};
static JSValue obs_rect_obj(JSContext *ctx,
                            const struct obs_rect *r)
{
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "x",
                      JS_NewFloat64(ctx, r->x));
    JS_SetPropertyStr(ctx, o, "y",
                      JS_NewFloat64(ctx, r->y));
    JS_SetPropertyStr(ctx, o, "width",
                      JS_NewFloat64(ctx, r->w));
    JS_SetPropertyStr(ctx, o, "height",
                      JS_NewFloat64(ctx, r->h));
    JS_SetPropertyStr(ctx, o, "top",
                      JS_NewFloat64(ctx, r->y));
    JS_SetPropertyStr(ctx, o, "left",
                      JS_NewFloat64(ctx, r->x));
    JS_SetPropertyStr(ctx, o, "right",
                      JS_NewFloat64(ctx, r->x + r->w));
    JS_SetPropertyStr(ctx, o, "bottom",
                      JS_NewFloat64(ctx, r->y + r->h));
    return o;
}
/* target rect in viewport coords; returns has-lines */
static int obs_target_rect(int node, struct obs_rect *r)
{
    int x, y, w, h, fx;
    int has = dom_node_geom(node, &x, &y, &w, &h, &fx);
    r->x = x;
    r->y = fx ? y : y - dom_host_scroll_y();
    r->w = w;
    r->h = h;
    return has;
}
static double obs_computed_px(int node, const char *prop)
{
    char buf[64];
    if (dom_computed(node, prop, buf, (int)sizeof buf) < 0)
        return 0;
    return strtod(buf, 0);
}

/* ================= IntersectionObserver ================= */
struct io_target {
    int node;
    int prev_index;    /* -1 = initial entry pending */
    int prev_isect;
};
struct io_obs {
    int used;
    JSValue obj;
    JSValue cb;
    int root;          /* node or -1 = viewport */
    double margin[4];  /* t r b l, px (after % resolve
                          at compute time: pct flags) */
    int margin_pct[4];
    char margin_str[64];
    double thresh[OBS_MAX_THRESH];
    int nthresh;
    double delay;
    u64 last_deliver;
    struct io_target tgt[OBS_MAX_TARGETS];
    int ntgt;
};
struct io_entry {
    int node;
    struct obs_rect bbox, irect, rootb;
    double ratio;
    int isect;
    double time;
};

/* ================= ResizeObserver ================= */
struct ro_target {
    int node;
    int box;           /* 0 content 1 border 2 device */
    double last_w, last_h; /* -1 = initial pending */
};
struct ro_obs {
    int used;
    JSValue obj;
    JSValue cb;
    struct ro_target tgt[OBS_MAX_TARGETS];
    int ntgt;
    int streak;        /* consecutive delivery ticks */
    int loop_cut;      /* loop protection latched */
};
struct ro_entry {
    int node;
    struct obs_rect content;
    double bw, bh, cw, ch;
};

/* ================= MutationObserver ================= */
struct mo_snap {
    short node, parent, prev, next;
    unsigned char nattr, istext;
    unsigned thash;
    char text[64];
    struct {
        char name[16];
        char val[40];
        unsigned hash;
    } attr[4];
};
struct mo_reg {
    int used;
    int obs;           /* mo_obs index */
    int target;
    int child_list, attributes, character_data, subtree;
    int attr_old, char_old;
    char filter[MO_MAX_FILTER][24];
    int nfilter;
    int snap_off, snap_n;
};
struct mo_obs {
    int used;
    JSValue obj;
    JSValue cb;
};
struct mo_record {
    int type;          /* 0 childList 1 attributes
                          2 characterData */
    int target;
    int added[16], nadded;
    int removed[16], nremoved;
    int prev_sib, next_sib;
    char attr_name[24];
    int has_old;
    char old_value[64];
};
#define MO_MAX_RECORDS 64

struct obs_state {
    JSContext *ctx;
    struct io_obs io[OBS_MAX];
    struct ro_obs ro[OBS_MAX];
    struct mo_obs mo[OBS_MAX];
    struct mo_reg reg[MO_MAX_REGS];
    struct mo_snap snap[MO_SNAP_POOL];
    int snap_used;
    JSValue proto_io, proto_ro, proto_mo;
};
static struct obs_state g_obs;
/* pending plain entries for the tick burst: transient,
   kept out of the live-page blob (a tab switch drops
   an undelivered tick batch, stated) */
static struct io_entry pend_io[OBS_MAX][OBS_MAX_TARGETS];
static int pend_io_n[OBS_MAX];
static struct ro_entry pend_ro[OBS_MAX][OBS_MAX_TARGETS];
static int pend_ro_n[OBS_MAX];
static struct mo_record pend_mo[OBS_MAX][MO_MAX_RECORDS];
static int pend_mo_n[OBS_MAX];
static JSClassID obs_class_id;

static void *obs_of(JSValueConst v)
{
    return JS_GetOpaque(v, obs_class_id);
}
/* opaque encodes kind<<8 | (index+1): 0 io 1 ro 2 mo */
static void *obs_ptr(int kind, int idx)
{
    return (void *)(uintptr_t)((kind << 8) | (idx + 1));
}
static int obs_kind_of(JSValueConst v, int *idx)
{
    uintptr_t p = (uintptr_t)obs_of(v);
    if (!p)
        return -1;
    *idx = (int)(p & 0xff) - 1;
    return (int)(p >> 8);
}

/* ---------- IO compute ---------- */
static void io_root_rect(struct io_obs *o,
                         struct obs_rect *rootb)
{
    double vw = js_host_view_w(), vh = js_host_view_h();
    double m[4];
    int i;
    if (o->root >= 0) {
        struct obs_rect rr;
        obs_target_rect(o->root, &rr);
        /* clip root to the viewport (stated subset) */
        double x0 = rr.x > 0 ? rr.x : 0;
        double y0 = rr.y > 0 ? rr.y : 0;
        double x1 = rr.x + rr.w < vw ? rr.x + rr.w : vw;
        double y1 = rr.y + rr.h < vh ? rr.y + rr.h : vh;
        rootb->x = x0;
        rootb->y = y0;
        rootb->w = x1 > x0 ? x1 - x0 : 0;
        rootb->h = y1 > y0 ? y1 - y0 : 0;
    } else {
        rootb->x = 0;
        rootb->y = 0;
        rootb->w = vw;
        rootb->h = vh;
    }
    for (i = 0; i < 4; i++) {
        m[i] = o->margin[i];
        if (o->margin_pct[i])
            m[i] = m[i] / 100.0 *
                   ((i == 0 || i == 2) ? rootb->h
                                       : rootb->w);
    }
    rootb->x -= m[3];
    rootb->y -= m[0];
    rootb->w += m[3] + m[1];
    rootb->h += m[0] + m[2];
    if (rootb->w < 0) rootb->w = 0;
    if (rootb->h < 0) rootb->h = 0;
}
static int io_compute(struct io_obs *o, int ti,
                      struct io_entry *e, int force)
{
    struct io_target *t = &o->tgt[ti];
    struct obs_rect rootb, bbox;
    double x0, y0, x1, y1, iw, ih, ratio;
    int isect, index, i;
    io_root_rect(o, &rootb);
    obs_target_rect(t->node, &bbox);
    x0 = bbox.x > rootb.x ? bbox.x : rootb.x;
    y0 = bbox.y > rootb.y ? bbox.y : rootb.y;
    x1 = bbox.x + bbox.w < rootb.x + rootb.w
             ? bbox.x + bbox.w : rootb.x + rootb.w;
    y1 = bbox.y + bbox.h < rootb.y + rootb.h
             ? bbox.y + bbox.h : rootb.y + rootb.h;
    iw = x1 - x0;
    ih = y1 - y0;
    isect = (iw >= 0 && ih >= 0 &&
             dom_is_connected(t->node));
    if (bbox.w > 0 && bbox.h > 0)
        ratio = (iw > 0 && ih > 0)
                    ? (iw * ih) / (bbox.w * bbox.h)
                    : 0;
    else
        ratio = isect ? 1 : 0;
    if (!isect) {
        index = 0;
        ratio = 0;
    } else {
        index = o->nthresh;
        for (i = 0; i < o->nthresh; i++)
            if (o->thresh[i] > ratio) {
                index = i;
                break;
            }
    }
    if (!force && t->prev_index == index &&
        t->prev_isect == isect)
        return 0;
    t->prev_index = index;
    t->prev_isect = isect;
    e->node = t->node;
    e->bbox = bbox;
    e->rootb = rootb;
    e->irect.x = iw > 0 ? x0 : 0;
    e->irect.y = ih > 0 ? y0 : 0;
    e->irect.w = iw > 0 ? iw : 0;
    e->irect.h = ih > 0 ? ih : 0;
    e->ratio = ratio;
    e->isect = isect;
    e->time = (double)js_host_millis();
    return 1;
}
static JSValue io_entry_obj(JSContext *ctx,
                            const struct io_entry *e)
{
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "time",
                      JS_NewFloat64(ctx, e->time));
    JS_SetPropertyStr(ctx, o, "target",
                      js_el_wrap_node(e->node));
    JS_SetPropertyStr(ctx, o, "boundingClientRect",
                      obs_rect_obj(ctx, &e->bbox));
    JS_SetPropertyStr(ctx, o, "intersectionRect",
                      obs_rect_obj(ctx, &e->irect));
    JS_SetPropertyStr(ctx, o, "rootBounds",
                      obs_rect_obj(ctx, &e->rootb));
    JS_SetPropertyStr(ctx, o, "intersectionRatio",
                      JS_NewFloat64(ctx, e->ratio));
    JS_SetPropertyStr(ctx, o, "isIntersecting",
                      JS_NewBool(ctx, e->isect));
    return o;
}

/* ---------- RO compute ---------- */
static void ro_sizes(int node, double *bw, double *bh,
                     double *cw, double *ch,
                     struct obs_rect *content)
{
    struct obs_rect r;
    double pl, pr, pt, pb, bord;
    obs_target_rect(node, &r);
    pl = obs_computed_px(node, "padding-left");
    pr = obs_computed_px(node, "padding-right");
    pt = obs_computed_px(node, "padding-top");
    pb = obs_computed_px(node, "padding-bottom");
    bord = obs_computed_px(node, "border-width");
    *bw = r.w;
    *bh = r.h;
    *cw = r.w - pl - pr - 2 * bord;
    *ch = r.h - pt - pb - 2 * bord;
    if (*cw < 0) *cw = 0;
    if (*ch < 0) *ch = 0;
    content->x = pl + bord;
    content->y = pt + bord;
    content->w = *cw;
    content->h = *ch;
}
static int ro_compute(struct ro_obs *o, int ti,
                      struct ro_entry *e)
{
    struct ro_target *t = &o->tgt[ti];
    double bw, bh, cw, ch, w, h;
    struct obs_rect content;
    ro_sizes(t->node, &bw, &bh, &cw, &ch, &content);
    w = t->box == 0 ? cw : bw;
    h = t->box == 0 ? ch : bh;
    if (t->last_w == w && t->last_h == h)
        return 0;
    t->last_w = w;
    t->last_h = h;
    e->node = t->node;
    e->content = content;
    e->bw = bw; e->bh = bh; e->cw = cw; e->ch = ch;
    return 1;
}
static JSValue ro_size_obj(JSContext *ctx, double w,
                           double h)
{
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "inlineSize",
                      JS_NewFloat64(ctx, w));
    JS_SetPropertyStr(ctx, o, "blockSize",
                      JS_NewFloat64(ctx, h));
    return o;
}
static JSValue ro_entry_obj(JSContext *ctx,
                            const struct ro_entry *e)
{
    JSValue o = JS_NewObject(ctx);
    JSValue arr;
    JS_SetPropertyStr(ctx, o, "target",
                      js_el_wrap_node(e->node));
    JS_SetPropertyStr(ctx, o, "contentRect",
                      obs_rect_obj(ctx, &e->content));
    arr = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, arr, 0,
                         ro_size_obj(ctx, e->bw, e->bh));
    JS_SetPropertyStr(ctx, o, "borderBoxSize", arr);
    arr = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, arr, 0,
                         ro_size_obj(ctx, e->cw, e->ch));
    JS_SetPropertyStr(ctx, o, "contentBoxSize", arr);
    arr = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, arr, 0,
                         ro_size_obj(ctx, e->bw, e->bh));
    JS_SetPropertyStr(ctx, o,
                      "devicePixelContentBoxSize", arr);
    return o;
}

/* ---------- MO snapshot / diff ---------- */
static unsigned mo_hash(const char *s)
{
    unsigned h = 2166136261u;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 16777619u;
    }
    return h;
}
static void mo_snap_node(struct mo_reg *r,
                         struct mo_snap *s, int node)
{
    char tag[24];
    memset(s, 0, sizeof *s);
    s->node = (short)node;
    s->parent = (short)dom_parent(node);
    s->prev = (short)dom_prev_sib(node);
    s->next = (short)dom_next_sib(node);
    dom_tag_name(node, tag, (int)sizeof tag);
    s->istext = strcmp(tag, "#text") == 0;
    if (r->attributes && !s->istext) {
        char names[8][16];
        int n = dom_attr_names(node, names, 8), i;
        for (i = 0; i < n && s->nattr < 4; i++) {
            char val[512];
            struct mo_snap *ss = s;
            if (dom_get_attr(node, names[i], val,
                             (int)sizeof val) < 0)
                continue;
            snprintf(ss->attr[ss->nattr].name, 16, "%s",
                     names[i]);
            snprintf(ss->attr[ss->nattr].val, 40, "%s",
                     val);
            ss->attr[ss->nattr].hash = mo_hash(val);
            ss->nattr++;
        }
    }
    if (r->character_data && s->istext) {
        char buf[512];
        dom_text_get(node, buf, (int)sizeof buf);
        snprintf(s->text, sizeof s->text, "%s", buf);
        s->thash = mo_hash(buf);
    }
}
/* capture into a caller buffer; returns count */
static int mo_capture(struct mo_reg *r,
                      struct mo_snap *out, int cap)
{
    int stack[MO_SNAP_PER_REG], sp = 0, n = 0;
    int maxdepth = r->subtree ? 512 : 1;
    int depth[MO_SNAP_PER_REG];
    stack[sp] = r->target;
    depth[sp] = 0;
    sp++;
    while (sp > 0 && n < cap) {
        int node, d, c;
        sp--;
        node = stack[sp];
        d = depth[sp];
        mo_snap_node(r, &out[n++], node);
        if (d >= maxdepth)
            continue;
        /* children in order: push reversed */
        {
            int kids[64], nk = 0, i;
            for (c = dom_child0(node); c >= 0 && nk < 64;
                 c = dom_next_sib(c))
                kids[nk++] = c;
            for (i = nk - 1; i >= 0; i--)
                if (sp < MO_SNAP_PER_REG) {
                    stack[sp] = kids[i];
                    depth[sp] = d + 1;
                    sp++;
                }
        }
    }
    return n;
}
static void mo_pool_compact(void)
{
    static struct mo_snap tmp[MO_SNAP_POOL];
    int used = 0, i;
    for (i = 0; i < MO_MAX_REGS; i++) {
        struct mo_reg *r = &g_obs.reg[i];
        if (!r->used || r->snap_off < 0 || r->snap_n <= 0)
            continue;
        memcpy(&tmp[used], &g_obs.snap[r->snap_off],
               (size_t)r->snap_n * sizeof tmp[0]);
        r->snap_off = used;
        used += r->snap_n;
    }
    memcpy(g_obs.snap, tmp, (size_t)used * sizeof tmp[0]);
    g_obs.snap_used = used;
}
static void mo_resnapshot(struct mo_reg *r)
{
    /* compact the pool: drop this reg's old slice by
       rebuilding offsets is complex; instead capture
       into a temp and copy over the same slice when it
       fits, else append (pool exhaustion = stated cap,
       oldest regs keep stale snapshots). */
    static struct mo_snap tmp[MO_SNAP_PER_REG];
    int n = mo_capture(r, tmp, MO_SNAP_PER_REG);
    if (r->snap_off >= 0 && n <= r->snap_n) {
        memcpy(&g_obs.snap[r->snap_off], tmp,
               (size_t)n * sizeof tmp[0]);
        r->snap_n = n;
        return;
    }
    if (g_obs.snap_used + n > MO_SNAP_POOL) {
        mo_pool_compact();
        if (r->snap_off >= 0 && n <= r->snap_n) {
            memcpy(&g_obs.snap[r->snap_off], tmp,
                   (size_t)n * sizeof tmp[0]);
            r->snap_n = n;
            return;
        }
    }
    if (g_obs.snap_used + n > MO_SNAP_POOL) {
        /* pool genuinely full (stated cap): keep the
           old slice if any, else truncate */
        if (r->snap_off >= 0)
            return;
        n = MO_SNAP_POOL - g_obs.snap_used;
        if (n <= 0) {
            r->snap_off = -1;
            r->snap_n = 0;
            return;
        }
    }
    r->snap_off = g_obs.snap_used;
    memcpy(&g_obs.snap[r->snap_off], tmp,
           (size_t)n * sizeof tmp[0]);
    r->snap_n = n;
    g_obs.snap_used += n;
}
static struct mo_snap *mo_find(struct mo_snap *arr, int n,
                               int node)
{
    int i;
    for (i = 0; i < n; i++)
        if (arr[i].node == node)
            return &arr[i];
    return 0;
}
static int mo_filter_ok(struct mo_reg *r, const char *name)
{
    int i;
    if (!r->nfilter)
        return 1;
    for (i = 0; i < r->nfilter; i++)
        if (!strcmp(r->filter[i], name))
            return 1;
    return 0;
}
/* diff one registration; append records; resnapshot.
   Returns records appended. */
static int mo_diff(struct mo_reg *r,
                   struct mo_record *out, int cap)
{
    static struct mo_snap cur[MO_SNAP_PER_REG];
    struct mo_snap *old;
    int ncur, nold, nrec = 0, i, j;
    if (r->snap_off < 0)
        return 0;
    old = &g_obs.snap[r->snap_off];
    nold = r->snap_n;
    ncur = mo_capture(r, cur, MO_SNAP_PER_REG);
    /* removals + moves (parent changed) */
    if (r->child_list) {
        for (i = 0; i < nold && nrec < cap; i++) {
            struct mo_snap *c =
                mo_find(cur, ncur, old[i].node);
            int gone = !c || c->parent != old[i].parent;
            struct mo_record *rec;
            if (!gone || old[i].node == r->target)
                continue;
            /* topmost only: parent still present with
               same parent chain (parent not removed) */
            if (mo_find(cur, ncur, old[i].parent) == 0 &&
                old[i].parent != r->target)
                continue;
            if (!r->subtree && old[i].parent != r->target)
                continue;
            /* group into an existing record for the
               same parent */
            rec = 0;
            for (j = 0; j < nrec; j++)
                if (out[j].type == 0 &&
                    out[j].target == old[i].parent &&
                    out[j].nremoved > 0 &&
                    out[j].nadded == 0)
                    rec = &out[j];
            if (!rec) {
                rec = &out[nrec++];
                memset(rec, 0, sizeof *rec);
                rec->type = 0;
                rec->target = old[i].parent;
                rec->prev_sib = old[i].prev;
                rec->next_sib = old[i].next;
            }
            if (rec->nremoved < 16)
                rec->removed[rec->nremoved++] =
                    old[i].node;
        }
        /* additions + moves */
        for (i = 0; i < ncur && nrec < cap; i++) {
            struct mo_snap *o =
                mo_find(old, nold, cur[i].node);
            int added = !o || o->parent != cur[i].parent;
            struct mo_record *rec;
            if (!added || cur[i].node == r->target)
                continue;
            if (mo_find(old, nold, cur[i].parent) == 0 &&
                cur[i].parent != r->target)
                continue;
            if (!r->subtree && cur[i].parent != r->target)
                continue;
            rec = 0;
            for (j = 0; j < nrec; j++)
                if (out[j].type == 0 &&
                    out[j].target == cur[i].parent &&
                    out[j].nadded > 0 &&
                    out[j].nremoved == 0)
                    rec = &out[j];
            if (!rec) {
                rec = &out[nrec++];
                memset(rec, 0, sizeof *rec);
                rec->type = 0;
                rec->target = cur[i].parent;
                rec->prev_sib = cur[i].prev;
                rec->next_sib = cur[i].next;
            }
            if (rec->nadded < 16)
                rec->added[rec->nadded++] = cur[i].node;
        }
    }
    /* attributes */
    if (r->attributes) {
        for (i = 0; i < ncur && nrec < cap; i++) {
            struct mo_snap *o =
                mo_find(old, nold, cur[i].node);
            if (!o || cur[i].istext)
                continue;
            if (!r->subtree && cur[i].node != r->target)
                continue;
            for (j = 0; j < cur[i].nattr && nrec < cap;
                 j++) {
                int k, found = -1;
                for (k = 0; k < o->nattr; k++)
                    if (!strcmp(o->attr[k].name,
                                cur[i].attr[j].name))
                        found = k;
                if (found >= 0 &&
                    o->attr[found].hash ==
                        cur[i].attr[j].hash)
                    continue;
                if (!mo_filter_ok(r, cur[i].attr[j].name))
                    continue;
                {
                    struct mo_record *rec = &out[nrec++];
                    memset(rec, 0, sizeof *rec);
                    rec->type = 1;
                    rec->target = cur[i].node;
                    rec->prev_sib = rec->next_sib = -1;
                    snprintf(rec->attr_name, 24, "%s",
                             cur[i].attr[j].name);
                    if (r->attr_old && found >= 0) {
                        rec->has_old = 1;
                        snprintf(rec->old_value, 64, "%s",
                                 o->attr[found].val);
                    }
                }
            }
            for (j = 0; j < o->nattr && nrec < cap; j++) {
                int k, found = 0;
                for (k = 0; k < cur[i].nattr; k++)
                    if (!strcmp(cur[i].attr[k].name,
                                o->attr[j].name))
                        found = 1;
                if (found ||
                    !mo_filter_ok(r, o->attr[j].name))
                    continue;
                {
                    struct mo_record *rec = &out[nrec++];
                    memset(rec, 0, sizeof *rec);
                    rec->type = 1;
                    rec->target = cur[i].node;
                    rec->prev_sib = rec->next_sib = -1;
                    snprintf(rec->attr_name, 24, "%s",
                             o->attr[j].name);
                    if (r->attr_old) {
                        rec->has_old = 1;
                        snprintf(rec->old_value, 64, "%s",
                                 o->attr[j].val);
                    }
                }
            }
        }
    }
    /* characterData */
    if (r->character_data) {
        for (i = 0; i < ncur && nrec < cap; i++) {
            struct mo_snap *o =
                mo_find(old, nold, cur[i].node);
            struct mo_record *rec;
            if (!o || !cur[i].istext ||
                o->thash == cur[i].thash)
                continue;
            if (!r->subtree && cur[i].node != r->target &&
                cur[i].parent != r->target)
                continue;
            rec = &out[nrec++];
            memset(rec, 0, sizeof *rec);
            rec->type = 2;
            rec->target = cur[i].node;
            rec->prev_sib = rec->next_sib = -1;
            if (r->char_old) {
                rec->has_old = 1;
                snprintf(rec->old_value, 64, "%s",
                         o->text);
            }
        }
    }
    mo_resnapshot(r);
    return nrec;
}
static JSValue mo_record_obj(JSContext *ctx,
                             const struct mo_record *r)
{
    static const char *types[3] = {
        "childList", "attributes", "characterData"
    };
    JSValue o = JS_NewObject(ctx);
    JSValue arr;
    int i;
    JS_SetPropertyStr(ctx, o, "type",
                      JS_NewString(ctx, types[r->type]));
    JS_SetPropertyStr(ctx, o, "target",
                      js_el_wrap_node(r->target));
    arr = JS_NewArray(ctx);
    for (i = 0; i < r->nadded; i++)
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i,
                             js_el_wrap_node(r->added[i]));
    JS_SetPropertyStr(ctx, o, "addedNodes", arr);
    arr = JS_NewArray(ctx);
    for (i = 0; i < r->nremoved; i++)
        JS_SetPropertyUint32(
            ctx, arr, (uint32_t)i,
            js_el_wrap_node(r->removed[i]));
    JS_SetPropertyStr(ctx, o, "removedNodes", arr);
    JS_SetPropertyStr(
        ctx, o, "previousSibling",
        r->prev_sib >= 0 ? js_el_wrap_node(r->prev_sib)
                         : JS_NULL);
    JS_SetPropertyStr(
        ctx, o, "nextSibling",
        r->next_sib >= 0 ? js_el_wrap_node(r->next_sib)
                         : JS_NULL);
    JS_SetPropertyStr(
        ctx, o, "attributeName",
        r->type == 1 ? JS_NewString(ctx, r->attr_name)
                     : JS_NULL);
    JS_SetPropertyStr(ctx, o, "attributeNamespace",
                      JS_NULL);
    JS_SetPropertyStr(
        ctx, o, "oldValue",
        r->has_old ? JS_NewString(ctx, r->old_value)
                   : JS_NULL);
    return o;
}
/* collect records for one MO observer (diff all regs) */
static int mo_collect(int oi, struct mo_record *out,
                      int cap)
{
    int n = 0, i;
    for (i = 0; i < MO_MAX_REGS && n < cap; i++) {
        struct mo_reg *r = &g_obs.reg[i];
        if (r->used && r->obs == oi)
            n += mo_diff(r, out + n, cap - n);
    }
    return n;
}

/* ---------- delivery ---------- */
static void obs_call_cb(JSValue cb, JSValue obj,
                        JSValue entries)
{
    JSContext *ctx = g_obs.ctx;
    JSValue args[2], r;
    args[0] = entries;
    args[1] = JS_DupValue(ctx, obj);
    r = JS_Call(ctx, cb, obj, 2, args);
    if (JS_IsException(r))
        js_report_exc(ctx);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, args[1]);
    JS_FreeValue(ctx, entries);
}
/* microtask delivery (on the JS stack, from
   js_drain_jobs): MutationObserver only */
int observer_microtask(void)
{
    int delivered = 0, oi;
    if (!g_obs.ctx)
        return 0;
    for (oi = 0; oi < OBS_MAX; oi++) {
        struct mo_obs *o = &g_obs.mo[oi];
        static struct mo_record recs[MO_MAX_RECORDS];
        int n, i;
        JSValue arr;
        if (!o->used)
            continue;
        n = mo_collect(oi, recs, MO_MAX_RECORDS);
        if (!n)
            continue;
        arr = JS_NewArray(g_obs.ctx);
        for (i = 0; i < n; i++)
            JS_SetPropertyUint32(
                g_obs.ctx, arr, (uint32_t)i,
                mo_record_obj(g_obs.ctx, &recs[i]));
        js_arm_deadline(3000);
        obs_call_cb(o->cb, o->obj, arr);
        js_clear_deadline();
        delivered++;
    }
    return delivered;
}
static void obs_tick_body(void *arg)
{
    int oi, i;
    (void)arg;
    if (!g_obs.ctx)
        return;
    for (oi = 0; oi < OBS_MAX; oi++) {
        if (g_obs.io[oi].used && pend_io_n[oi]) {
            JSValue arr = JS_NewArray(g_obs.ctx);
            for (i = 0; i < pend_io_n[oi]; i++)
                JS_SetPropertyUint32(
                    g_obs.ctx, arr, (uint32_t)i,
                    io_entry_obj(g_obs.ctx,
                                 &pend_io[oi][i]));
            pend_io_n[oi] = 0;
            obs_call_cb(g_obs.io[oi].cb,
                        g_obs.io[oi].obj, arr);
        }
        if (g_obs.ro[oi].used && pend_ro_n[oi]) {
            JSValue arr = JS_NewArray(g_obs.ctx);
            for (i = 0; i < pend_ro_n[oi]; i++)
                JS_SetPropertyUint32(
                    g_obs.ctx, arr, (uint32_t)i,
                    ro_entry_obj(g_obs.ctx,
                                 &pend_ro[oi][i]));
            pend_ro_n[oi] = 0;
            obs_call_cb(g_obs.ro[oi].cb,
                        g_obs.ro[oi].obj, arr);
        }
        if (g_obs.mo[oi].used && pend_mo_n[oi]) {
            JSValue arr = JS_NewArray(g_obs.ctx);
            for (i = 0; i < pend_mo_n[oi]; i++)
                JS_SetPropertyUint32(
                    g_obs.ctx, arr, (uint32_t)i,
                    mo_record_obj(g_obs.ctx,
                                  &pend_mo[oi][i]));
            pend_mo_n[oi] = 0;
            obs_call_cb(g_obs.mo[oi].cb,
                        g_obs.mo[oi].obj, arr);
        }
    }
}
void observer_tick(void)
{
    int oi, ti, any = 0;
    u64 now;
    if (!g_obs.ctx)
        return;
    now = js_host_millis();
    for (oi = 0; oi < OBS_MAX; oi++) {
        struct io_obs *io = &g_obs.io[oi];
        struct ro_obs *ro = &g_obs.ro[oi];
        if (io->used && io->ntgt &&
            (io->delay <= 0 ||
             now - io->last_deliver >= (u64)io->delay)) {
            int n = 0;
            for (ti = 0; ti < io->ntgt; ti++)
                if (io_compute(io, ti,
                               &pend_io[oi][n], 0))
                    n++;
            if (n) {
                pend_io_n[oi] = n;
                io->last_deliver = now;
                any = 1;
            }
        }
        if (ro->used && ro->ntgt && !ro->loop_cut) {
            int n = 0;
            for (ti = 0; ti < ro->ntgt; ti++)
                if (ro_compute(ro, ti,
                               &pend_ro[oi][n]))
                    n++;
            if (n) {
                pend_ro_n[oi] = n;
                ro->streak++;
                if (ro->streak >= 8) {
                    /* loop protection: a callback that
                       resizes on every delivery */
                    ro->loop_cut = 1;
                    obs_marker("ro-loop", oi, ro->streak);
                }
                any = 1;
            } else {
                ro->streak = 0;
            }
        } else if (ro->used && ro->loop_cut) {
            /* unlatch once sizes are stable for a tick */
            int changed = 0;
            for (ti = 0; ti < ro->ntgt; ti++) {
                struct ro_entry e;
                if (ro_compute(ro, ti, &e))
                    changed = 1;
            }
            if (!changed) {
                ro->loop_cut = 0;
                ro->streak = 0;
            }
        }
        if (g_obs.mo[oi].used) {
            int n = mo_collect(oi, pend_mo[oi],
                               MO_MAX_RECORDS);
            if (n) {
                pend_mo_n[oi] = n;
                any = 1;
            }
        }
    }
    if (any)
        js_burst_call(obs_tick_body, 0);
}

/* ---------- constructors ---------- */
static JSValue obs_illegal_ctor(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    (void)this_val; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}
static int obs_parse_margin(const char *s, double m[4],
                            int pct[4])
{
    double v[4];
    int p[4], n = 0;
    const char *c = s;
    while (*c && n < 4) {
        char *end;
        while (*c == ' ' || *c == '\t')
            c++;
        if (!*c)
            break;
        v[n] = strtod(c, &end);
        if (end == c)
            return -1;
        c = end;
        if (c[0] == 'p' && c[1] == 'x') {
            p[n] = 0;
            c += 2;
        } else if (c[0] == '%') {
            p[n] = 1;
            c++;
        } else if (v[n] == 0) {
            p[n] = 0;
        } else {
            return -1;
        }
        n++;
    }
    while (*c == ' ')
        c++;
    if (*c || n == 0)
        return -1;
    /* CSS shorthand expansion t r b l */
    m[0] = v[0]; pct[0] = p[0];
    m[1] = v[n > 1 ? 1 : 0]; pct[1] = p[n > 1 ? 1 : 0];
    m[2] = v[n > 2 ? 2 : 0]; pct[2] = p[n > 2 ? 2 : 0];
    m[3] = v[n > 3 ? 3 : (n > 1 ? 1 : 0)];
    pct[3] = p[n > 3 ? 3 : (n > 1 ? 1 : 0)];
    return 0;
}
static JSValue io_ctor(JSContext *ctx,
                       JSValueConst new_target,
                       int argc, JSValueConst *argv)
{
    struct io_obs *o = 0;
    int i;
    (void)new_target;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_ThrowTypeError(
            ctx, "IntersectionObserver callback "
                 "required");
    for (i = 0; i < OBS_MAX; i++)
        if (!g_obs.io[i].used) {
            o = &g_obs.io[i];
            break;
        }
    if (!o)
        return JS_ThrowTypeError(
            ctx, "too many IntersectionObservers "
                 "(cap 16, stated)");
    memset(o, 0, sizeof *o);
    o->used = 1;
    o->root = -1;
    o->thresh[0] = 0;
    o->nthresh = 1;
    snprintf(o->margin_str, sizeof o->margin_str,
             "0px 0px 0px 0px");
    o->cb = JS_DupValue(ctx, argv[0]);
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue v;
        v = JS_GetPropertyStr(ctx, argv[1], "root");
        if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
            int node = js_el_node_of(v);
            if (node < 0) {
                JS_FreeValue(ctx, v);
                JS_FreeValue(ctx, o->cb);
                o->used = 0;
                return JS_ThrowTypeError(
                    ctx, "root must be an element "
                         "or null");
            }
            o->root = node;
        }
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "rootMargin");
        if (!JS_IsUndefined(v)) {
            const char *s = JS_ToCString(ctx, v);
            int bad = !s ||
                obs_parse_margin(s, o->margin,
                                 o->margin_pct) < 0;
            if (!bad)
                snprintf(o->margin_str,
                         sizeof o->margin_str, "%s", s);
            if (s)
                JS_FreeCString(ctx, s);
            JS_FreeValue(ctx, v);
            if (bad) {
                JS_FreeValue(ctx, o->cb);
                o->used = 0;
                return obs_throw(
                    ctx, "SyntaxError",
                    "rootMargin must be px/% lengths");
            }
        } else {
            JS_FreeValue(ctx, v);
        }
        v = JS_GetPropertyStr(ctx, argv[1], "threshold");
        if (!JS_IsUndefined(v)) {
            double vals[OBS_MAX_THRESH];
            int nv = 0, bad = 0;
            if (JS_IsArray(ctx, v)) {
                JSValue lv = JS_GetPropertyStr(ctx, v,
                                               "length");
                double len = 0;
                JS_ToFloat64(ctx, &len, lv);
                JS_FreeValue(ctx, lv);
                for (i = 0; i < (int)len &&
                            nv < OBS_MAX_THRESH; i++) {
                    JSValue e = JS_GetPropertyUint32(
                        ctx, v, (uint32_t)i);
                    if (JS_ToFloat64(ctx, &vals[nv], e))
                        bad = 1;
                    JS_FreeValue(ctx, e);
                    nv++;
                }
                if ((int)len > OBS_MAX_THRESH)
                    bad = 1;
            } else {
                if (JS_ToFloat64(ctx, &vals[0], v))
                    bad = 1;
                nv = 1;
            }
            for (i = 0; i < nv; i++)
                if (!(vals[i] >= 0 && vals[i] <= 1))
                    bad = 1;
            JS_FreeValue(ctx, v);
            if (bad) {
                JS_FreeValue(ctx, o->cb);
                o->used = 0;
                return obs_throw(
                    ctx, "RangeError",
                    "threshold values must be in "
                    "[0, 1]");
            }
            if (nv == 0) {
                vals[0] = 0;
                nv = 1;
            }
            /* sort ascending */
            for (i = 0; i < nv; i++) {
                int j;
                for (j = i + 1; j < nv; j++)
                    if (vals[j] < vals[i]) {
                        double t = vals[i];
                        vals[i] = vals[j];
                        vals[j] = t;
                    }
            }
            memcpy(o->thresh, vals,
                   (size_t)nv * sizeof(double));
            o->nthresh = nv;
        } else {
            JS_FreeValue(ctx, v);
        }
        v = JS_GetPropertyStr(ctx, argv[1], "delay");
        if (!JS_IsUndefined(v)) {
            double d = 0;
            JS_ToFloat64(ctx, &d, v);
            o->delay = d > 0 ? d : 0;
        }
        JS_FreeValue(ctx, v);
    }
    o->obj = JS_NewObjectClass(ctx, obs_class_id);
    JS_SetOpaque(o->obj, obs_ptr(0, (int)(o - g_obs.io)));
    JS_SetPrototype(ctx, o->obj, g_obs.proto_io);
    obs_marker("io-new", o->root, o->nthresh);
    return JS_DupValue(ctx, o->obj);
}
static JSValue ro_ctor(JSContext *ctx,
                       JSValueConst new_target,
                       int argc, JSValueConst *argv)
{
    struct ro_obs *o = 0;
    int i;
    (void)new_target;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_ThrowTypeError(
            ctx, "ResizeObserver callback required");
    for (i = 0; i < OBS_MAX; i++)
        if (!g_obs.ro[i].used) {
            o = &g_obs.ro[i];
            break;
        }
    if (!o)
        return JS_ThrowTypeError(
            ctx, "too many ResizeObservers (cap 16, "
                 "stated)");
    memset(o, 0, sizeof *o);
    o->used = 1;
    o->cb = JS_DupValue(ctx, argv[0]);
    o->obj = JS_NewObjectClass(ctx, obs_class_id);
    JS_SetOpaque(o->obj, obs_ptr(1, (int)(o - g_obs.ro)));
    JS_SetPrototype(ctx, o->obj, g_obs.proto_ro);
    obs_marker("ro-new", 0, 0);
    return JS_DupValue(ctx, o->obj);
}
static JSValue mo_ctor(JSContext *ctx,
                       JSValueConst new_target,
                       int argc, JSValueConst *argv)
{
    struct mo_obs *o = 0;
    int i;
    (void)new_target;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_ThrowTypeError(
            ctx, "MutationObserver callback required");
    for (i = 0; i < OBS_MAX; i++)
        if (!g_obs.mo[i].used) {
            o = &g_obs.mo[i];
            break;
        }
    if (!o)
        return JS_ThrowTypeError(
            ctx, "too many MutationObservers (cap 16, "
                 "stated)");
    memset(o, 0, sizeof *o);
    o->used = 1;
    o->cb = JS_DupValue(ctx, argv[0]);
    o->obj = JS_NewObjectClass(ctx, obs_class_id);
    JS_SetOpaque(o->obj, obs_ptr(2, (int)(o - g_obs.mo)));
    JS_SetPrototype(ctx, o->obj, g_obs.proto_mo);
    obs_marker("mo-new", 0, 0);
    return JS_DupValue(ctx, o->obj);
}

/* ---------- IO methods ---------- */
static JSValue io_observe(JSContext *ctx,
                          JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    int idx, node, i;
    struct io_obs *o;
    if (obs_kind_of(this_val, &idx) != 0 || argc < 1)
        return JS_ThrowTypeError(
            ctx, "not an IntersectionObserver");
    o = &g_obs.io[idx];
    node = js_el_node_of(argv[0]);
    if (node < 0)
        return JS_ThrowTypeError(
            ctx, "observe target must be an element");
    for (i = 0; i < o->ntgt; i++)
        if (o->tgt[i].node == node)
            return JS_UNDEFINED;
    if (o->ntgt >= OBS_MAX_TARGETS)
        return JS_ThrowTypeError(
            ctx, "too many targets (cap 32, stated)");
    o->tgt[o->ntgt].node = node;
    o->tgt[o->ntgt].prev_index = -1;
    o->tgt[o->ntgt].prev_isect = 0;
    o->ntgt++;
    return JS_UNDEFINED;
}
static JSValue io_unobserve(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    int idx, node, i;
    struct io_obs *o;
    if (obs_kind_of(this_val, &idx) != 0 || argc < 1)
        return JS_ThrowTypeError(
            ctx, "not an IntersectionObserver");
    o = &g_obs.io[idx];
    node = js_el_node_of(argv[0]);
    for (i = 0; i < o->ntgt; i++)
        if (o->tgt[i].node == node) {
            o->ntgt--;
            o->tgt[i] = o->tgt[o->ntgt];
            break;
        }
    return JS_UNDEFINED;
}
static JSValue io_disconnect(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    int idx;
    (void)argc; (void)argv;
    if (obs_kind_of(this_val, &idx) != 0)
        return JS_ThrowTypeError(
            ctx, "not an IntersectionObserver");
    g_obs.io[idx].ntgt = 0;
    pend_io_n[idx] = 0;
    return JS_UNDEFINED;
}
static JSValue io_take_records(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    int idx, ti, n = 0;
    struct io_obs *o;
    JSValue arr;
    (void)argc; (void)argv;
    if (obs_kind_of(this_val, &idx) != 0)
        return JS_ThrowTypeError(
            ctx, "not an IntersectionObserver");
    o = &g_obs.io[idx];
    arr = JS_NewArray(ctx);
    for (ti = 0; ti < o->ntgt; ti++) {
        struct io_entry e;
        if (io_compute(o, ti, &e, 0))
            JS_SetPropertyUint32(ctx, arr, (uint32_t)n++,
                                 io_entry_obj(ctx, &e));
    }
    pend_io_n[idx] = 0;
    return arr;
}
static JSValue io_get(JSContext *ctx,
                      JSValueConst this_val, int magic)
{
    int idx, i;
    struct io_obs *o;
    if (obs_kind_of(this_val, &idx) != 0)
        return JS_UNDEFINED;
    o = &g_obs.io[idx];
    switch (magic) {
    case 0:
        return o->root >= 0 ? js_el_wrap_node(o->root)
                            : JS_NULL;
    case 1:
        return JS_NewString(ctx, o->margin_str);
    case 2: {
        JSValue arr = JS_NewArray(ctx);
        for (i = 0; i < o->nthresh; i++)
            JS_SetPropertyUint32(
                ctx, arr, (uint32_t)i,
                JS_NewFloat64(ctx, o->thresh[i]));
        return arr;
    }
    default:
        return JS_NewFloat64(ctx, o->delay);
    }
}

/* ---------- RO methods ---------- */
static JSValue ro_observe(JSContext *ctx,
                          JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    int idx, node, i, box = 0;
    struct ro_obs *o;
    if (obs_kind_of(this_val, &idx) != 1 || argc < 1)
        return JS_ThrowTypeError(
            ctx, "not a ResizeObserver");
    o = &g_obs.ro[idx];
    node = js_el_node_of(argv[0]);
    if (node < 0)
        return JS_ThrowTypeError(
            ctx, "observe target must be an element");
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[1], "box");
        if (!JS_IsUndefined(v)) {
            const char *s = JS_ToCString(ctx, v);
            if (s && !strcmp(s, "border-box"))
                box = 1;
            else if (s && !strcmp(s,
                                  "device-pixel-"
                                  "content-box"))
                box = 2;
            else if (s && !strcmp(s, "content-box"))
                box = 0;
            else {
                if (s)
                    JS_FreeCString(ctx, s);
                JS_FreeValue(ctx, v);
                return JS_ThrowTypeError(
                    ctx, "box must be content-box, "
                         "border-box or device-pixel-"
                         "content-box");
            }
            JS_FreeCString(ctx, s);
        }
        JS_FreeValue(ctx, v);
    }
    for (i = 0; i < o->ntgt; i++)
        if (o->tgt[i].node == node) {
            o->tgt[i].box = box;
            o->tgt[i].last_w = o->tgt[i].last_h = -1;
            return JS_UNDEFINED;
        }
    if (o->ntgt >= OBS_MAX_TARGETS)
        return JS_ThrowTypeError(
            ctx, "too many targets (cap 32, stated)");
    o->tgt[o->ntgt].node = node;
    o->tgt[o->ntgt].box = box;
    o->tgt[o->ntgt].last_w = o->tgt[o->ntgt].last_h = -1;
    o->ntgt++;
    o->loop_cut = 0;
    o->streak = 0;
    return JS_UNDEFINED;
}
static JSValue ro_unobserve(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    int idx, node, i;
    struct ro_obs *o;
    if (obs_kind_of(this_val, &idx) != 1 || argc < 1)
        return JS_ThrowTypeError(
            ctx, "not a ResizeObserver");
    o = &g_obs.ro[idx];
    node = js_el_node_of(argv[0]);
    for (i = 0; i < o->ntgt; i++)
        if (o->tgt[i].node == node) {
            o->ntgt--;
            o->tgt[i] = o->tgt[o->ntgt];
            break;
        }
    return JS_UNDEFINED;
}
static JSValue ro_disconnect(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    int idx;
    (void)argc; (void)argv;
    if (obs_kind_of(this_val, &idx) != 1)
        return JS_ThrowTypeError(
            ctx, "not a ResizeObserver");
    g_obs.ro[idx].ntgt = 0;
    pend_ro_n[idx] = 0;
    return JS_UNDEFINED;
}

/* ---------- MO methods ---------- */
static int mo_opt_bool(JSContext *ctx, JSValueConst opts,
                       const char *name, int *present)
{
    JSValue v = JS_GetPropertyStr(ctx, opts, name);
    int r = 0;
    *present = !JS_IsUndefined(v);
    if (*present)
        r = JS_ToBool(ctx, v);
    JS_FreeValue(ctx, v);
    return r;
}
static JSValue mo_observe(JSContext *ctx,
                          JSValueConst this_val,
                          int argc, JSValueConst *argv)
{
    int idx, node, i, present;
    struct mo_reg *r = 0;
    if (obs_kind_of(this_val, &idx) != 2 || argc < 2)
        return JS_ThrowTypeError(
            ctx, "not a MutationObserver");
    node = js_el_node_of(argv[0]);
    if (node < 0)
        return JS_ThrowTypeError(
            ctx, "observe target must be a node");
    if (!JS_IsObject(argv[1]))
        return JS_ThrowTypeError(
            ctx, "observe options required");
    for (i = 0; i < MO_MAX_REGS; i++)
        if (g_obs.reg[i].used &&
            g_obs.reg[i].obs == idx &&
            g_obs.reg[i].target == node) {
            r = &g_obs.reg[i];
            break;
        }
    if (!r)
        for (i = 0; i < MO_MAX_REGS; i++)
            if (!g_obs.reg[i].used) {
                r = &g_obs.reg[i];
                break;
            }
    if (!r)
        return JS_ThrowTypeError(
            ctx, "too many MutationObserver "
                 "registrations (cap 32, stated)");
    {
        int keep_off = r->used ? r->snap_off : -1;
        int keep_n = r->used ? r->snap_n : 0;
        memset(r, 0, sizeof *r);
        r->snap_off = keep_off;
        r->snap_n = keep_n;
    }
    r->used = 1;
    r->obs = idx;
    r->target = node;
    r->child_list = mo_opt_bool(ctx, argv[1], "childList",
                                &present);
    r->attributes = mo_opt_bool(ctx, argv[1],
                                "attributes", &present);
    r->character_data = mo_opt_bool(ctx, argv[1],
                                    "characterData",
                                    &present);
    r->subtree = mo_opt_bool(ctx, argv[1], "subtree",
                             &present);
    r->attr_old = mo_opt_bool(ctx, argv[1],
                              "attributeOldValue",
                              &present);
    if (present && r->attr_old)
        r->attributes = 1;
    r->char_old = mo_opt_bool(ctx, argv[1],
                              "characterDataOldValue",
                              &present);
    if (present && r->char_old)
        r->character_data = 1;
    {
        JSValue v = JS_GetPropertyStr(ctx, argv[1],
                                      "attributeFilter");
        if (!JS_IsUndefined(v)) {
            r->attributes = 1;
            if (JS_IsArray(ctx, v)) {
                JSValue lv = JS_GetPropertyStr(ctx, v,
                                               "length");
                double len = 0;
                JS_ToFloat64(ctx, &len, lv);
                JS_FreeValue(ctx, lv);
                for (i = 0; i < (int)len &&
                            r->nfilter < MO_MAX_FILTER;
                     i++) {
                    JSValue e = JS_GetPropertyUint32(
                        ctx, v, (uint32_t)i);
                    const char *s = JS_ToCString(ctx, e);
                    if (s) {
                        snprintf(r->filter[r->nfilter],
                                 24, "%s", s);
                        r->nfilter++;
                        JS_FreeCString(ctx, s);
                    }
                    JS_FreeValue(ctx, e);
                }
            }
        }
        JS_FreeValue(ctx, v);
    }
    if (!r->child_list && !r->attributes &&
        !r->character_data) {
        r->used = 0;
        return JS_ThrowTypeError(
            ctx, "observe options must set childList, "
                 "attributes or characterData");
    }
    mo_resnapshot(r);
    obs_marker("mo-observe", node, r->snap_n);
    return JS_UNDEFINED;
}
static JSValue mo_disconnect(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    int idx, i;
    (void)argc; (void)argv;
    if (obs_kind_of(this_val, &idx) != 2)
        return JS_ThrowTypeError(
            ctx, "not a MutationObserver");
    for (i = 0; i < MO_MAX_REGS; i++)
        if (g_obs.reg[i].used && g_obs.reg[i].obs == idx)
            g_obs.reg[i].used = 0;
    pend_mo_n[idx] = 0;
    return JS_UNDEFINED;
}
static JSValue mo_take_records(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    int idx, n, i;
    static struct mo_record recs[MO_MAX_RECORDS];
    JSValue arr;
    (void)argc; (void)argv;
    if (obs_kind_of(this_val, &idx) != 2)
        return JS_ThrowTypeError(
            ctx, "not a MutationObserver");
    n = mo_collect(idx, recs, MO_MAX_RECORDS);
    arr = JS_NewArray(ctx);
    for (i = 0; i < n; i++)
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i,
                             mo_record_obj(ctx, &recs[i]));
    return arr;
}

/* ---------- DOMRect ---------- */
static JSValue obs_domrect_ctor(JSContext *ctx,
                                JSValueConst new_target,
                                int argc,
                                JSValueConst *argv)
{
    struct obs_rect r;
    int i;
    double v[4] = { 0, 0, 0, 0 };
    (void)new_target;
    for (i = 0; i < argc && i < 4; i++)
        JS_ToFloat64(ctx, &v[i], argv[i]);
    r.x = v[0]; r.y = v[1]; r.w = v[2]; r.h = v[3];
    return obs_rect_obj(ctx, &r);
}

/* ---------- lifecycle ---------- */
void observer_end_page(void)
{
    int i;
    if (g_obs.ctx) {
        for (i = 0; i < OBS_MAX; i++) {
            if (g_obs.io[i].used) {
                JS_FreeValue(g_obs.ctx, g_obs.io[i].cb);
                JS_FreeValue(g_obs.ctx, g_obs.io[i].obj);
            }
            if (g_obs.ro[i].used) {
                JS_FreeValue(g_obs.ctx, g_obs.ro[i].cb);
                JS_FreeValue(g_obs.ctx, g_obs.ro[i].obj);
            }
            if (g_obs.mo[i].used) {
                JS_FreeValue(g_obs.ctx, g_obs.mo[i].cb);
                JS_FreeValue(g_obs.ctx, g_obs.mo[i].obj);
            }
        }
        if (!JS_IsUndefined(g_obs.proto_io))
            JS_FreeValue(g_obs.ctx, g_obs.proto_io);
        if (!JS_IsUndefined(g_obs.proto_ro))
            JS_FreeValue(g_obs.ctx, g_obs.proto_ro);
        if (!JS_IsUndefined(g_obs.proto_mo))
            JS_FreeValue(g_obs.ctx, g_obs.proto_mo);
    }
    memset(&g_obs, 0, sizeof g_obs);
    memset(pend_io_n, 0, sizeof pend_io_n);
    memset(pend_ro_n, 0, sizeof pend_ro_n);
    memset(pend_mo_n, 0, sizeof pend_mo_n);
    g_obs.proto_io = JS_UNDEFINED;
    g_obs.proto_ro = JS_UNDEFINED;
    g_obs.proto_mo = JS_UNDEFINED;
}
void *observer_live_table(int *size)
{
    *size = (int)sizeof g_obs;
    return &g_obs;
}
static void obs_finalizer(JSRuntime *rt, JSValue val)
{
    /* the registry owns the object until end_page */
    (void)rt; (void)val;
}

void observer_install(JSContext *ctx, JSRuntime *rt,
                      JSValue glob)
{
    static const JSCFunctionListEntry io_funcs[] = {
        JS_CFUNC_DEF("observe", 1, io_observe),
        JS_CFUNC_DEF("unobserve", 1, io_unobserve),
        JS_CFUNC_DEF("disconnect", 0, io_disconnect),
        JS_CFUNC_DEF("takeRecords", 0, io_take_records),
        JS_CGETSET_MAGIC_DEF("root", io_get, 0, 0),
        JS_CGETSET_MAGIC_DEF("rootMargin", io_get, 0, 1),
        JS_CGETSET_MAGIC_DEF("thresholds", io_get, 0, 2),
        JS_CGETSET_MAGIC_DEF("delay", io_get, 0, 3),
    };
    static const JSCFunctionListEntry ro_funcs[] = {
        JS_CFUNC_DEF("observe", 1, ro_observe),
        JS_CFUNC_DEF("unobserve", 1, ro_unobserve),
        JS_CFUNC_DEF("disconnect", 0, ro_disconnect),
    };
    static const JSCFunctionListEntry mo_funcs[] = {
        JS_CFUNC_DEF("observe", 2, mo_observe),
        JS_CFUNC_DEF("disconnect", 0, mo_disconnect),
        JS_CFUNC_DEF("takeRecords", 0, mo_take_records),
    };
    struct {
        const char *name;
        JSCFunction *ctor;
        const JSCFunctionListEntry *funcs;
        int nfuncs;
        JSValue *proto;
    } defs[3];
    int i;
    memset(&g_obs, 0, sizeof g_obs);
    memset(pend_io_n, 0, sizeof pend_io_n);
    memset(pend_ro_n, 0, sizeof pend_ro_n);
    memset(pend_mo_n, 0, sizeof pend_mo_n);
    g_obs.ctx = ctx;
    g_obs.proto_io = JS_UNDEFINED;
    g_obs.proto_ro = JS_UNDEFINED;
    g_obs.proto_mo = JS_UNDEFINED;
    {
        JSClassDef def;
        JS_NewClassID(&obs_class_id);
        memset(&def, 0, sizeof def);
        def.class_name = "Observer";
        def.finalizer = obs_finalizer;
        JS_NewClass(rt, obs_class_id, &def);
    }
    defs[0].name = "IntersectionObserver";
    defs[0].ctor = io_ctor;
    defs[0].funcs = io_funcs;
    defs[0].nfuncs = (int)(sizeof io_funcs /
                           sizeof io_funcs[0]);
    defs[0].proto = &g_obs.proto_io;
    defs[1].name = "ResizeObserver";
    defs[1].ctor = ro_ctor;
    defs[1].funcs = ro_funcs;
    defs[1].nfuncs = (int)(sizeof ro_funcs /
                           sizeof ro_funcs[0]);
    defs[1].proto = &g_obs.proto_ro;
    defs[2].name = "MutationObserver";
    defs[2].ctor = mo_ctor;
    defs[2].funcs = mo_funcs;
    defs[2].nfuncs = (int)(sizeof mo_funcs /
                           sizeof mo_funcs[0]);
    defs[2].proto = &g_obs.proto_mo;
    for (i = 0; i < 3; i++) {
        JSValue proto = JS_NewObject(ctx);
        JSValue ctor;
        JS_SetPropertyFunctionList(ctx, proto,
                                   defs[i].funcs,
                                   defs[i].nfuncs);
        *defs[i].proto = proto;
        ctor = JS_NewCFunction2(ctx, defs[i].ctor,
                                defs[i].name, 1,
                                JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_DupValue(ctx, proto));
        JS_SetPropertyStr(ctx, proto, "constructor",
                          JS_DupValue(ctx, ctor));
        JS_SetPropertyStr(ctx, glob, defs[i].name, ctor);
    }
    /* entry/record constructors: illegal to construct,
       present for instanceof-free feature checks */
    {
        static const char *names[4] = {
            "IntersectionObserverEntry",
            "ResizeObserverEntry",
            "ResizeObserverSize",
            "MutationRecord"
        };
        for (i = 0; i < 4; i++) {
            JSValue ctor = JS_NewCFunction2(
                ctx, obs_illegal_ctor, names[i], 0,
                JS_CFUNC_constructor, 0);
            JS_SetPropertyStr(ctx, ctor, "prototype",
                              JS_NewObject(ctx));
            JS_SetPropertyStr(ctx, glob, names[i], ctor);
        }
    }
    {
        JSValue ctor = JS_NewCFunction2(
            ctx, obs_domrect_ctor, "DOMRect", 0,
            JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(ctx, ctor, "prototype",
                          JS_NewObject(ctx));
        JS_SetPropertyStr(ctx, glob, "DOMRect",
                          JS_DupValue(ctx, ctor));
        JS_SetPropertyStr(ctx, glob, "DOMRectReadOnly",
                          ctor);
    }
    obs_marker("install", 0, 0);
}
