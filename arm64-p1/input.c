/* input.c - INPUT-S1: Pointer / Touch / Mouse / Wheel
 * events subset.
 *
 * Compiled in the BUILD_UI float group (QuickJS cluster).
 *
 * What lands here:
 *  - The pointer state machine the ui.c input channels
 *    feed: press / move / release / hover / wheel /
 *    long-press, for the single-contact virtio tablet
 *    (pointerType "touch") and, when the rig attaches
 *    one, a virtio mouse (pointerType "mouse", relative
 *    motion + wheel + right button). Hover moves from
 *    the tablet's absolute position channel report
 *    pointerType "mouse" (the QMP cursor emulation);
 *    a tablet press itself is a touch contact. Stated.
 *  - Event order (Chrome-shaped): touch press fires
 *    pointerover/pointerenter, pointerdown, touchstart;
 *    release fires pointerup, touchend, then the
 *    compatibility mouseover/mouseenter (when the hover
 *    target changed), mousedown, mouseup, and the tap
 *    click itself stays in web_hit (ui.c) with
 *    MouseEvent fields and click detail attached.
 *    Mouse press fires pointerover/pointerenter +
 *    mouseover/mouseenter, pointerdown, mousedown;
 *    moves fire pointermove + mousemove with
 *    over/out/enter/leave boundary events
 *    (relatedTarget set, enter/leave non-bubbling on
 *    each chain element entered/left).
 *  - Pointer capture: implicit capture for touch (the
 *    pointerdown target keeps move/up), explicit
 *    setPointerCapture / releasePointerCapture /
 *    hasPointerCapture with gotpointercapture /
 *    lostpointercapture queued to the tick (the task
 *    delivery browsers use), implicit release after
 *    pointerup / pointercancel.
 *  - Scroll takeover: a touch drag past the tap slop
 *    fires pointercancel + touchcancel and the page
 *    scrolls (the pre-existing drag behaviour), unless
 *    the effective touch-action (target-to-root
 *    intersection of the cascade values) forbids the
 *    pan, in which case move events keep flowing and
 *    the scroll is suppressed. touch-action values
 *    auto / none / pan-x / pan-y / pan-x pan-y /
 *    manipulation are parsed in the ui.c cascade and
 *    read back through getComputedStyle.
 *  - preventDefault rules: canceling pointerdown
 *    suppresses touchstart and the compatibility mouse
 *    events; canceling touchstart suppresses the
 *    compatibility mouse events and the click;
 *    canceling wheel suppresses the wheel scroll.
 *  - dblclick (second tap within 500 ms / 40 px on the
 *    same node, click detail 2), contextmenu (800 ms
 *    long press without drift, click suppressed; right
 *    mouse button when a mouse device is present).
 *  - Constructors: MouseEvent / PointerEvent /
 *    WheelEvent / Touch / TouchEvent (plain-object
 *    events, the house model; prototype chain to
 *    Event), navigator.maxTouchPoints = 1 (the rig's
 *    single-contact tablet, stated), window
 *    ontouch/onpointer null slots for feature
 *    detection.
 *  - Multi-touch is simulated only, stated: the
 *    non-standard __alexSimulateWheel(deltaY) hook
 *    (QEMU 8.2 cannot inject wheel into virtio-mouse:
 *    QMP/VNC routes verified dead) and the
 *    __alexSimulateTouch(type, clientX,
 *    clientY) hook adds a second contact (identifier
 *    2) to the TouchEvent lists so touches /
 *    targetTouches / changedTouches semantics are
 *    exercisable; it fires no PointerEvents.
 *
 * Stated limits: one real contact; pressure is 0.5
 * while down and 0 otherwise (no pressure sensor),
 * width/height 1 (no contact geometry), tilt/twist 0;
 * movementX/Y are the per-move deltas; offsetX/Y are
 * relative to the target's line-model border box
 * (OBSERVER-S1 geometry); modifier keys read the
 * keyboard channel's shift/ctrl only; element on*
 * handler properties are not modelled (addEventListener
 * only, the same rule click already had); events do
 * not reach window/document listeners (the chain ends
 * at the root element, the same boundary click had);
 * getCoalescedEvents returns [this], predicted events
 * are not modelled; worker realm has no input surface.
 * Per-page state joins the TAB-S2 live blob via
 * input_live_table.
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
extern JSValue js_el_wrap_node(int node);
/* ui.c host bridge */
extern int dom_parent(int n);
extern int dom_node_dead(int n);
extern int dom_node_geom(int n, int *x, int *y, int *w,
                         int *h, int *fx);
extern int dom_host_scroll_y(void);
extern int dom_computed(int n, const char *prop,
                        char *buf, int cap);
extern int dom_query_all(const char *sel, int scope,
                         int *out, int cap);
extern int dom_host_mods(void); /* 1 shift 2 ctrl */
extern void dom_host_scroll_by(int dy);

/* event type indices, shared with jsrun.c's
   js_event_names table (INPUT-S1 appended 41..64) */
enum {
    IN_CLICK = 0,
    IN_POINTERDOWN = 41,
    IN_POINTERUP,
    IN_POINTERMOVE,
    IN_POINTERCANCEL,
    IN_POINTEROVER,
    IN_POINTEROUT,
    IN_POINTERENTER,
    IN_POINTERLEAVE,
    IN_GOTCAPTURE,
    IN_LOSTCAPTURE,
    IN_MOUSEDOWN,
    IN_MOUSEUP,
    IN_MOUSEMOVE,
    IN_MOUSEOVER,
    IN_MOUSEOUT,
    IN_MOUSEENTER,
    IN_MOUSELEAVE,
    IN_DBLCLICK,
    IN_CONTEXTMENU,
    IN_WHEEL,
    IN_TOUCHSTART,
    IN_TOUCHMOVE,
    IN_TOUCHEND,
    IN_TOUCHCANCEL
};

/* the dispatch payload jsrun.c carries in its job;
   coordinates are screen pixels (1080x2400), the
   decorate step converts to CSS client coords
   (clientX = x - 36, clientY = y - 368: WEB_MARGIN /
   WEB_TOP in ui.c, viewport 1008x2032) */
struct js_input_ev {
    int x, y;
    int buttons; /* bitmask: 1 left, 2 right, 4 middle */
    int button;  /* -1 none, 0 left, 1 middle, 2 right */
    int detail;
    int related; /* relatedTarget node, -1 = null */
    int dx, dy;  /* wheel deltas, px */
    int mvx, mvy; /* movement deltas, px */
    int ptype;   /* 0 touch, 1 mouse */
    int pts[4][4]; /* touch points: id, x, y, node */
    int npts;
    int changed; /* bitmask over pts */
    int active;  /* bitmask over pts still down */
};
extern int js_input_dispatch(int node, int type,
                             const struct js_input_ev *ev);

#define IN_TAP_SLOP 30
#define IN_LONG_MS 800
#define IN_DBL_MS 500
#define IN_DBL_PX 40

static struct {
    JSContext *ctx;
    JSValue glob;
    int hover_node;
    int down;
    int down_node;
    int down_x, down_y;
    int cur_x, cur_y;
    u64 down_ms;
    int ptype;
    int button; /* button that started the press */
    int cancelled; /* scroll takeover fired cancel */
    int capture_node; /* explicit capture, -1 none */
    int suppress_click;
    int ctx_fired;
    int last_click_node;
    u64 last_click_ms;
    int last_click_x, last_click_y;
    int click_detail;
    int pend_got_node, pend_lost_node;
    int pend_x, pend_y;
    int sim_touch;
    int sim_x, sim_y;
    int sim_node;
} g_input;

static void in_marker(const char *what)
{
    char buf[256];
    snprintf(buf, sizeof buf, "INPUT %s", what);
    js_host_marker(buf);
}
static int body_node(void)
{
    int out[1];
    if (dom_query_all("body", 0, out, 1) > 0)
        return out[0];
    return -1;
}

/* effective touch-action bits for a target: 1 = pan-x
   allowed, 2 = pan-y allowed; the values intersect
   from the target up to the root (the CSS rule, up to
   the scroll container - here the page) */
int input_touch_action_bits(int node)
{
    int bits = 3, n, hops = 0;
    for (n = node; n > 0 && hops++ < 64;
         n = dom_parent(n)) {
        char buf[48];
        if (dom_computed(n, "touch-action", buf,
                         (int)sizeof buf) != 0)
            continue;
        if (strcmp(buf, "none") == 0)
            bits = 0;
        else if (strcmp(buf, "pan-x") == 0)
            bits &= 1;
        else if (strcmp(buf, "pan-y") == 0)
            bits &= 2;
        /* auto / manipulation / pan-x pan-y keep both */
        if (!bits)
            break;
    }
    return bits;
}

static void ev_init(struct js_input_ev *ev, int x, int y)
{
    memset(ev, 0, sizeof *ev);
    ev->x = x;
    ev->y = y;
    ev->button = -1;
    ev->related = -1;
    ev->ptype = g_input.ptype;
}
static void fill_pts(struct js_input_ev *ev, int changed_id,
                     int active_real, int active_sim)
{
    int n = 0;
    if (g_input.down || active_real) {
        ev->pts[n][0] = 1;
        ev->pts[n][1] = g_input.cur_x;
        ev->pts[n][2] = g_input.cur_y;
        ev->pts[n][3] = g_input.down_node;
        if (changed_id == 1)
            ev->changed |= 1 << n;
        if (active_real)
            ev->active |= 1 << n;
        n++;
    }
    if (g_input.sim_touch || active_sim) {
        ev->pts[n][0] = 2;
        ev->pts[n][1] = g_input.sim_x;
        ev->pts[n][2] = g_input.sim_y;
        ev->pts[n][3] = g_input.sim_node;
        if (changed_id == 2)
            ev->changed |= 1 << n;
        if (active_sim)
            ev->active |= 1 << n;
        n++;
    }
    ev->npts = n;
}

/* boundary events between two hover targets: out/leave
   on the old chain up to the common ancestor, over/
   enter down the new chain. kind: 0 pointer, 1 mouse,
   2 both (mouse hover). */
static int chain_of(int node, int *out, int cap)
{
    int n = 0, cur = node;
    while (cur > 0 && n < cap) {
        out[n++] = cur;
        cur = dom_parent(cur);
    }
    return n;
}
static void fire_boundary(int oldn, int newn, int x, int y,
                          int kind, int buttons)
{
    int oc[32], nc[32], no, nn, i, j, common_o = -1,
        common_n = -1;
    struct js_input_ev ev;
    if (oldn == newn)
        return;
    no = chain_of(oldn, oc, 32);
    nn = chain_of(newn, nc, 32);
    for (i = 0; i < no && common_o < 0; i++)
        for (j = 0; j < nn; j++)
            if (oc[i] == nc[j]) {
                common_o = i;
                common_n = j;
                break;
            }
    if (common_o < 0) {
        common_o = no;
        common_n = nn;
    }
    ev_init(&ev, x, y);
    ev.buttons = buttons;
    /* Chrome order: the whole pointer boundary, then
       the whole mouse boundary */
    {
        int pass;
        for (pass = 0; pass < 2; pass++) {
            int out_t, leave_t, over_t, enter_t;
            if (pass == 0 && kind == 1)
                continue;
            if (pass == 1 && kind == 0)
                continue;
            out_t = pass ? IN_MOUSEOUT : IN_POINTEROUT;
            leave_t = pass ? IN_MOUSELEAVE
                           : IN_POINTERLEAVE;
            over_t = pass ? IN_MOUSEOVER : IN_POINTEROVER;
            enter_t = pass ? IN_MOUSEENTER
                           : IN_POINTERENTER;
            if (oldn > 0) {
                ev.related = newn;
                js_input_dispatch(oldn, out_t, &ev);
                for (i = 0; i < common_o; i++)
                    js_input_dispatch(oc[i], leave_t,
                                      &ev);
            }
            if (newn > 0) {
                ev.related = oldn;
                js_input_dispatch(newn, over_t, &ev);
                for (i = common_n - 1; i >= 0; i--)
                    js_input_dispatch(nc[i], enter_t,
                                      &ev);
            }
        }
    }
}

/* ---------- host entry points (ui.c) ---------- */

/* a press landed on node (dyn hit; -1 = empty area) at
   screen x,y. ptype 0 touch / 1 mouse, button 0/2. */
void input_press(int node, int x, int y, int ptype,
                 int button)
{
    struct js_input_ev ev;
    int prevented;
    if (!g_input.ctx)
        return;
    if (node <= 0)
        node = body_node();
    if (node <= 0)
        return;
    g_input.down = 1;
    g_input.down_node = node;
    g_input.down_x = g_input.cur_x = x;
    g_input.down_y = g_input.cur_y = y;
    g_input.down_ms = js_host_millis();
    g_input.ptype = ptype;
    g_input.button = button;
    g_input.cancelled = 0;
    g_input.capture_node = -1;
    g_input.suppress_click = 0;
    g_input.ctx_fired = 0;
    g_input.click_detail = 0;
    if (ptype == 0) {
        /* touch: pointer boundary only; the mouse
           boundary is a compatibility event at release */
        fire_boundary(g_input.hover_node, node, x, y, 0, 0);
    } else {
        fire_boundary(g_input.hover_node, node, x, y, 2, 0);
    }
    g_input.hover_node = node;
    ev_init(&ev, x, y);
    ev.button = button;
    ev.buttons = button == 2 ? 2 : 1;
    ev.detail = 1;
    prevented = js_input_dispatch(node, IN_POINTERDOWN,
                                  &ev);
    if (button == 2) {
        /* right button: contextmenu follows pointerdown */
        js_input_dispatch(node, IN_CONTEXTMENU, &ev);
        g_input.ctx_fired = 1;
        g_input.suppress_click = 1;
    }
    if (ptype == 0) {
        if (!prevented) {
            fill_pts(&ev, 1, 1, g_input.sim_touch);
            if (js_input_dispatch(node, IN_TOUCHSTART,
                                  &ev)) {
                /* canceling touchstart suppresses the
                   compatibility mouse events + click */
                g_input.suppress_click = 1;
            }
        } else {
            g_input.suppress_click = 1;
        }
    } else if (!prevented) {
        js_input_dispatch(node, IN_MOUSEDOWN, &ev);
    } else {
        g_input.suppress_click = 1;
    }
    {
        char mm[128];
        snprintf(mm, sizeof mm,
                 "press node=%d x=%d y=%d type=%s btn=%d",
                 node, x, y, ptype ? "mouse" : "touch",
                 button);
        in_marker(mm);
    }
}

/* a drag move while pressed. Returns 1 when the page
   scroll must be suppressed (touch-action forbids the
   pan), 0 when the existing drag scroll may proceed. */
int input_move(int node, int x, int y)
{
    struct js_input_ev ev;
    int target, dx, dy, adx, ady, drift;
    if (!g_input.ctx || !g_input.down)
        return 0;
    dx = x - g_input.cur_x;
    dy = y - g_input.cur_y;
    g_input.cur_x = x;
    g_input.cur_y = y;
    if (g_input.cancelled)
        return 0;
    adx = x - g_input.down_x;
    if (adx < 0)
        adx = -adx;
    ady = y - g_input.down_y;
    if (ady < 0)
        ady = -ady;
    drift = adx > ady ? adx : ady;
    if (g_input.ptype == 0 && drift > IN_TAP_SLOP) {
        int bits = input_touch_action_bits(
            g_input.down_node);
        int vertical = ady >= adx;
        if ((vertical && (bits & 2)) ||
            (!vertical && (bits & 1))) {
            /* the browser takes the gesture for
               scrolling: cancel the pointer + touch */
            ev_init(&ev, x, y);
            ev.buttons = 0;
            target = g_input.capture_node > 0
                         ? g_input.capture_node
                         : g_input.down_node;
            js_input_dispatch(target, IN_POINTERCANCEL,
                              &ev);
            fill_pts(&ev, 1, 0, g_input.sim_touch);
            js_input_dispatch(g_input.down_node,
                              IN_TOUCHCANCEL, &ev);
            if (g_input.capture_node > 0) {
                g_input.pend_lost_node =
                    g_input.capture_node;
                g_input.pend_x = x;
                g_input.pend_y = y;
                g_input.capture_node = -1;
            }
            g_input.cancelled = 1;
            in_marker("cancel scroll-takeover");
            return 0;
        }
        /* touch-action forbids this pan: moves keep
           flowing, scroll suppressed (below) */
    }
    target = g_input.capture_node > 0
                 ? g_input.capture_node
                 : (g_input.ptype == 0
                        ? g_input.down_node
                        : (node > 0 ? node : body_node()));
    if (target <= 0)
        return 0;
    if (g_input.ptype == 1 && g_input.capture_node <= 0 &&
        target != g_input.hover_node) {
        fire_boundary(g_input.hover_node, target, x, y, 2,
                      1);
        g_input.hover_node = target;
    }
    ev_init(&ev, x, y);
    ev.buttons = g_input.button == 2 ? 2 : 1;
    ev.mvx = dx;
    ev.mvy = dy;
    js_input_dispatch(target, IN_POINTERMOVE, &ev);
    if (g_input.ptype == 0) {
        fill_pts(&ev, 1, 1, g_input.sim_touch);
        js_input_dispatch(g_input.down_node, IN_TOUCHMOVE,
                          &ev);
        /* suppress the page scroll when touch-action
           forbids the dominant pan */
        if (drift > IN_TAP_SLOP) {
            int bits = input_touch_action_bits(
                g_input.down_node);
            if (ady >= adx && !(bits & 2))
                return 1;
            if (adx > ady && !(bits & 1))
                return 1;
        }
        return 0;
    }
    js_input_dispatch(target, IN_MOUSEMOVE, &ev);
    return 0;
}

/* hover move with no button down (tablet abs channel /
   mouse relative motion) */
void input_hover(int node, int x, int y)
{
    struct js_input_ev ev;
    int dx, dy;
    if (!g_input.ctx || g_input.down)
        return;
    if (node <= 0)
        node = body_node();
    if (node <= 0)
        return;
    dx = x - g_input.cur_x;
    dy = y - g_input.cur_y;
    g_input.cur_x = x;
    g_input.cur_y = y;
    g_input.ptype = 1; /* cursor emulation, stated */
    fire_boundary(g_input.hover_node, node, x, y, 2, 0);
    g_input.hover_node = node;
    ev_init(&ev, x, y);
    ev.ptype = 1;
    ev.mvx = dx;
    ev.mvy = dy;
    js_input_dispatch(node, IN_POINTERMOVE, &ev);
    js_input_dispatch(node, IN_MOUSEMOVE, &ev);
}

/* release at screen x,y; is_tap = the gesture stayed a
   tap (the click itself is dispatched by web_hit) */
void input_release(int x, int y, int is_tap)
{
    struct js_input_ev ev;
    int target;
    u64 now;
    if (!g_input.ctx || !g_input.down)
        return;
    g_input.cur_x = x;
    g_input.cur_y = y;
    now = js_host_millis();
    if (!g_input.cancelled) {
        target = g_input.capture_node > 0
                     ? g_input.capture_node
                     : g_input.down_node;
        ev_init(&ev, x, y);
        ev.button = g_input.button;
        ev.buttons = 0;
        ev.detail = 1;
        js_input_dispatch(target, IN_POINTERUP, &ev);
        if (g_input.ptype == 0) {
            fill_pts(&ev, 1, 0, g_input.sim_touch);
            js_input_dispatch(g_input.down_node,
                              IN_TOUCHEND, &ev);
            if (!g_input.suppress_click) {
                /* compatibility mouse events */
                fire_boundary(g_input.hover_node,
                              g_input.down_node, x, y, 1,
                              0);
                g_input.hover_node = g_input.down_node;
                ev_init(&ev, x, y);
                ev.button = 0;
                ev.buttons = 1;
                ev.detail = 1;
                js_input_dispatch(g_input.down_node,
                                  IN_MOUSEDOWN, &ev);
                ev.buttons = 0;
                js_input_dispatch(g_input.down_node,
                                  IN_MOUSEUP, &ev);
            }
        } else {
            js_input_dispatch(target, IN_MOUSEUP, &ev);
        }
        if (g_input.capture_node > 0) {
            g_input.pend_lost_node = g_input.capture_node;
            g_input.pend_x = x;
            g_input.pend_y = y;
            g_input.capture_node = -1;
        }
        /* click detail / dblclick bookkeeping */
        if (is_tap && !g_input.suppress_click &&
            g_input.button == 0) {
            int ddx = x - g_input.last_click_x;
            int ddy = y - g_input.last_click_y;
            if (ddx < 0)
                ddx = -ddx;
            if (ddy < 0)
                ddy = -ddy;
            if (g_input.last_click_node ==
                    g_input.down_node &&
                now - g_input.last_click_ms <= IN_DBL_MS &&
                ddx <= IN_DBL_PX && ddy <= IN_DBL_PX)
                g_input.click_detail = 2;
            else
                g_input.click_detail = 1;
            g_input.last_click_node = g_input.down_node;
            g_input.last_click_ms = now;
            g_input.last_click_x = x;
            g_input.last_click_y = y;
        }
    }
    {
        char mm[128];
        snprintf(mm, sizeof mm,
                 "release node=%d tap=%d cancelled=%d "
                 "detail=%d",
                 g_input.down_node, is_tap,
                 g_input.cancelled, g_input.click_detail);
        in_marker(mm);
    }
    g_input.down = 0;
    g_input.down_node = -1;
    g_input.cancelled = 0;
}

/* long-press contextmenu check, called from the ui.c
   main loop while a press is tracked */
void input_longpress(int drift)
{
    struct js_input_ev ev;
    int target;
    if (!g_input.ctx || !g_input.down ||
        g_input.cancelled || g_input.ctx_fired)
        return;
    if (drift > IN_TAP_SLOP)
        return;
    if (js_host_millis() - g_input.down_ms < IN_LONG_MS)
        return;
    target = g_input.capture_node > 0
                 ? g_input.capture_node
                 : g_input.down_node;
    ev_init(&ev, g_input.cur_x, g_input.cur_y);
    ev.button = 2;
    ev.buttons = 1;
    js_input_dispatch(target, IN_CONTEXTMENU, &ev);
    g_input.ctx_fired = 1;
    g_input.suppress_click = 1;
    in_marker("contextmenu longpress");
}

int input_suppress_click(void)
{
    return g_input.suppress_click;
}
/* the suppression covers exactly one tap: consuming
   it must not swallow a later chrome tap */
void input_clear_suppress(void)
{
    g_input.suppress_click = 0;
}
int input_click_detail(void)
{
    return g_input.click_detail ? g_input.click_detail
                                 : 1;
}
/* after web_hit dispatched the click: a second tap
   also fires dblclick on the click target */
void input_after_click(int node, int x, int y)
{
    struct js_input_ev ev;
    if (!g_input.ctx || node <= 0)
        return;
    if (g_input.click_detail == 2) {
        ev_init(&ev, x, y);
        ev.ptype = 0;
        ev.button = 0;
        ev.buttons = 0;
        ev.detail = 2;
        js_input_dispatch(node, IN_DBLCLICK, &ev);
        in_marker("dblclick");
        g_input.click_detail = 0;
        g_input.last_click_node = -1;
    }
}

/* wheel over node; returns 1 when preventDefaulted
   (the caller then skips the wheel scroll) */
int input_wheel(int node, int x, int y, int dx, int dy)
{
    struct js_input_ev ev;
    if (!g_input.ctx)
        return 0;
    if (node <= 0)
        node = g_input.hover_node;
    if (node <= 0)
        node = body_node();
    if (node <= 0)
        return 0;
    ev_init(&ev, x, y);
    ev.ptype = 1;
    ev.dx = dx;
    ev.dy = dy;
    return js_input_dispatch(node, IN_WHEEL, &ev);
}

/* ---------- decorate (called by jsrun.c) ---------- */
static void set_num(JSContext *ctx, JSValue ev,
                    const char *name, double v)
{
    JS_SetPropertyStr(ctx, ev, name,
                      JS_NewFloat64(ctx, v));
}
static void set_int(JSContext *ctx, JSValue ev,
                    const char *name, int v)
{
    JS_SetPropertyStr(ctx, ev, name, JS_NewInt32(ctx, v));
}
static void set_bool(JSContext *ctx, JSValue ev,
                     const char *name, int v)
{
    JS_SetPropertyStr(ctx, ev, name,
                      JS_NewBool(ctx, v != 0));
}

static JSValue make_touch(JSContext *ctx,
                          const int *pt)
{
    JSValue t = JS_NewObject(ctx);
    int cx = pt[1] - 36, cy = pt[2] - 368;
    set_int(ctx, t, "identifier", pt[0]);
    JS_SetPropertyStr(
        ctx, t, "target",
        pt[3] > 0 ? js_el_wrap_node(pt[3]) : JS_NULL);
    set_int(ctx, t, "clientX", cx);
    set_int(ctx, t, "clientY", cy);
    set_int(ctx, t, "pageX", cx);
    set_int(ctx, t, "pageY",
            cy + dom_host_scroll_y());
    set_int(ctx, t, "screenX", pt[1]);
    set_int(ctx, t, "screenY", pt[2]);
    set_int(ctx, t, "radiusX", 12);
    set_int(ctx, t, "radiusY", 12);
    set_num(ctx, t, "rotationAngle", 0);
    set_num(ctx, t, "force", 0.5);
    return t;
}
static JSValue make_touch_list(JSContext *ctx,
                               const struct js_input_ev *in,
                               int mask, int target_node,
                               int target_only)
{
    JSValue arr = JS_NewArray(ctx);
    JSValue fn;
    int i, n = 0;
    for (i = 0; i < in->npts; i++) {
        if (!(mask & (1 << i)))
            continue;
        if (target_only && in->pts[i][3] != target_node)
            continue;
        JS_SetPropertyUint32(
            ctx, arr, (uint32_t)n++,
            make_touch(ctx, in->pts[i]));
    }
    /* TouchList.item via the install-time helper */
    fn = JS_GetPropertyStr(ctx, g_input.glob,
                           "__input_touchlist");
    if (JS_IsFunction(ctx, fn)) {
        JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1,
                            &arr);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, fn);
    return arr;
}

void input_decorate(JSContext *ctx, JSValue ev, int type,
                    const struct js_input_ev *in,
                    int target_node)
{
    int cx = in->x - 36, cy = in->y - 368;
    int scroll = dom_host_scroll_y();
    int gx = 0, gy = 0, gw = 0, gh = 0, fx = 0, has_g;
    int mods = dom_host_mods();
    has_g = dom_node_geom(target_node, &gx, &gy, &gw,
                          &gh, &fx);
    set_int(ctx, ev, "clientX", cx);
    set_int(ctx, ev, "clientY", cy);
    set_int(ctx, ev, "screenX", in->x);
    set_int(ctx, ev, "screenY", in->y);
    set_int(ctx, ev, "pageX", cx);
    set_int(ctx, ev, "pageY", cy + scroll);
    set_int(ctx, ev, "offsetX", has_g ? cx - gx : cx);
    set_int(ctx, ev, "offsetY",
            has_g ? cy + scroll - gy : cy);
    set_int(ctx, ev, "movementX", in->mvx);
    set_int(ctx, ev, "movementY", in->mvy);
    set_int(ctx, ev, "button", in->button);
    set_int(ctx, ev, "buttons", in->buttons);
    set_int(ctx, ev, "detail", in->detail);
    set_bool(ctx, ev, "altKey", 0);
    set_bool(ctx, ev, "ctrlKey", mods & 2);
    set_bool(ctx, ev, "metaKey", 0);
    set_bool(ctx, ev, "shiftKey", mods & 1);
    JS_SetPropertyStr(
        ctx, ev, "relatedTarget",
        in->related > 0 ? js_el_wrap_node(in->related)
                        : JS_NULL);
    set_num(ctx, ev, "timeStamp",
            (double)js_host_millis());
    if (type >= IN_POINTERDOWN &&
        type <= IN_LOSTCAPTURE) {
        set_int(ctx, ev, "pointerId",
                in->ptype ? 1 : 2);
        JS_SetPropertyStr(
            ctx, ev, "pointerType",
            JS_NewString(ctx,
                         in->ptype ? "mouse" : "touch"));
        set_bool(ctx, ev, "isPrimary", 1);
        set_num(ctx, ev, "pressure",
                in->buttons ? 0.5 : 0);
        set_num(ctx, ev, "tangentialPressure", 0);
        set_int(ctx, ev, "width", 1);
        set_int(ctx, ev, "height", 1);
        set_int(ctx, ev, "tiltX", 0);
        set_int(ctx, ev, "tiltY", 0);
        set_int(ctx, ev, "twist", 0);
    }
    if (type == IN_WHEEL) {
        set_num(ctx, ev, "deltaX", in->dx);
        set_num(ctx, ev, "deltaY", in->dy);
        set_num(ctx, ev, "deltaZ", 0);
        set_int(ctx, ev, "deltaMode", 0);
    }
    if (type >= IN_TOUCHSTART && type <= IN_TOUCHCANCEL) {
        JS_SetPropertyStr(
            ctx, ev, "touches",
            make_touch_list(ctx, in, in->active,
                            target_node, 0));
        JS_SetPropertyStr(
            ctx, ev, "targetTouches",
            make_touch_list(ctx, in, in->active,
                            target_node, 1));
        JS_SetPropertyStr(
            ctx, ev, "changedTouches",
            make_touch_list(ctx, in, in->changed,
                            target_node, 0));
    }
}

/* ---------- pointer capture (element methods) ---------- */
static JSValue throw_notfound(JSContext *ctx,
                              const char *msg)
{
    JSValue e = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, "NotFoundError"));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return JS_Throw(ctx, e);
}
JSValue input_el_set_capture(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    int node = js_el_node_of(this_val);
    int id = 0;
    if (argc >= 1)
        JS_ToInt32(ctx, &id, argv[0]);
    if (node <= 0 || !g_input.down ||
        id != (g_input.ptype ? 1 : 2))
        return throw_notfound(
            ctx, "setPointerCapture: no active pointer "
                 "with that id");
    if (g_input.capture_node != node) {
        g_input.capture_node = node;
        g_input.pend_got_node = node;
        g_input.pend_x = g_input.cur_x;
        g_input.pend_y = g_input.cur_y;
    }
    return JS_UNDEFINED;
}
JSValue input_el_release_capture(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    int node = js_el_node_of(this_val);
    int id = 0;
    if (argc >= 1)
        JS_ToInt32(ctx, &id, argv[0]);
    if (node <= 0 || g_input.capture_node != node ||
        id != (g_input.ptype ? 1 : 2))
        return throw_notfound(
            ctx, "releasePointerCapture: element does "
                 "not hold capture for that id");
    g_input.capture_node = -1;
    g_input.pend_lost_node = node;
    g_input.pend_x = g_input.cur_x;
    g_input.pend_y = g_input.cur_y;
    return JS_UNDEFINED;
}
JSValue input_el_has_capture(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    int node = js_el_node_of(this_val);
    int id = 0;
    if (argc >= 1)
        JS_ToInt32(ctx, &id, argv[0]);
    return JS_NewBool(
        ctx, node > 0 && g_input.capture_node == node &&
                 id == (g_input.ptype ? 1 : 2));
}

/* ---------- constructors ---------- */
static double init_num(JSContext *ctx, JSValueConst init,
                       const char *name, double dflt)
{
    JSValue v;
    double d = dflt;
    if (!JS_IsObject(init))
        return dflt;
    v = JS_GetPropertyStr(ctx, init, name);
    if (!JS_IsUndefined(v))
        JS_ToFloat64(ctx, &d, v);
    JS_FreeValue(ctx, v);
    return d;
}
static int init_int(JSContext *ctx, JSValueConst init,
                    const char *name, int dflt)
{
    return (int)init_num(ctx, init, name, dflt);
}
static int init_bool(JSContext *ctx, JSValueConst init,
                     const char *name)
{
    JSValue v;
    int r = 0;
    if (!JS_IsObject(init))
        return 0;
    v = JS_GetPropertyStr(ctx, init, name);
    r = JS_ToBool(ctx, v) == 1;
    JS_FreeValue(ctx, v);
    return r;
}
/* magic: 0 MouseEvent, 1 PointerEvent, 2 WheelEvent,
   3 TouchEvent, 4 Touch */
static JSValue in_event_ctor(JSContext *ctx,
                             JSValueConst new_target,
                             int argc, JSValueConst *argv,
                             int magic)
{
    JSValue ev, proto, init;
    const char *type;
    int scroll = dom_host_scroll_y();
    (void)new_target;
    if (magic == 4) { /* Touch(init) */
        int pt[4];
        JSValue tgt;
        if (argc < 1 || !JS_IsObject(argv[0]))
            return JS_ThrowTypeError(
                ctx, "Touch constructor requires an init "
                     "object");
        init = argv[0];
        pt[0] = init_int(ctx, init, "identifier", 0);
        pt[1] = init_int(ctx, init, "clientX", 0) + 36;
        pt[2] = init_int(ctx, init, "clientY", 0) + 368;
        pt[3] = -1;
        tgt = JS_GetPropertyStr(ctx, init, "target");
        if (JS_IsObject(tgt))
            pt[3] = js_el_node_of(tgt);
        JS_FreeValue(ctx, tgt);
        ev = make_touch(ctx, pt);
        proto = JS_GetPropertyStr(ctx, new_target,
                                  "prototype");
        if (JS_IsObject(proto))
            JS_SetPrototype(ctx, ev, proto);
        JS_FreeValue(ctx, proto);
        return ev;
    }
    if (argc < 1)
        return JS_ThrowTypeError(
            ctx, "event constructor requires a type");
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    init = argc >= 2 ? argv[1] : JS_UNDEFINED;
    ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type",
                      JS_NewString(ctx, type));
    JS_FreeCString(ctx, type);
    set_bool(ctx, ev, "bubbles",
             init_bool(ctx, init, "bubbles"));
    set_bool(ctx, ev, "cancelable",
             init_bool(ctx, init, "cancelable"));
    set_bool(ctx, ev, "composed",
             init_bool(ctx, init, "composed"));
    set_bool(ctx, ev, "defaultPrevented", 0);
    JS_SetPropertyStr(ctx, ev, "target", JS_NULL);
    JS_SetPropertyStr(ctx, ev, "currentTarget", JS_NULL);
    set_num(ctx, ev, "timeStamp",
            (double)js_host_millis());
    if (magic == 3) { /* TouchEvent */
        static const char *lists[3] = {
            "touches", "targetTouches", "changedTouches"
        };
        int i;
        for (i = 0; i < 3; i++) {
            JSValue v = JS_IsObject(init)
                            ? JS_GetPropertyStr(
                                  ctx, init, lists[i])
                            : JS_UNDEFINED;
            if (JS_IsUndefined(v)) {
                JS_FreeValue(ctx, v);
                v = JS_NewArray(ctx);
            }
            JS_SetPropertyStr(ctx, ev, lists[i], v);
        }
    } else {
        int cx = init_int(ctx, init, "clientX", 0);
        int cy = init_int(ctx, init, "clientY", 0);
        JSValue rel;
        set_int(ctx, ev, "clientX", cx);
        set_int(ctx, ev, "clientY", cy);
        set_int(ctx, ev, "screenX",
                init_int(ctx, init, "screenX", cx + 36));
        set_int(ctx, ev, "screenY",
                init_int(ctx, init, "screenY", cy + 368));
        set_int(ctx, ev, "pageX",
                init_int(ctx, init, "pageX", cx));
        set_int(ctx, ev, "pageY",
                init_int(ctx, init, "pageY",
                         cy + scroll));
        set_int(ctx, ev, "offsetX",
                init_int(ctx, init, "offsetX", cx));
        set_int(ctx, ev, "offsetY",
                init_int(ctx, init, "offsetY", cy));
        set_int(ctx, ev, "movementX",
                init_int(ctx, init, "movementX", 0));
        set_int(ctx, ev, "movementY",
                init_int(ctx, init, "movementY", 0));
        set_int(ctx, ev, "button",
                init_int(ctx, init, "button", 0));
        set_int(ctx, ev, "buttons",
                init_int(ctx, init, "buttons", 0));
        set_int(ctx, ev, "detail",
                init_int(ctx, init, "detail", 0));
        set_bool(ctx, ev, "altKey",
                 init_bool(ctx, init, "altKey"));
        set_bool(ctx, ev, "ctrlKey",
                 init_bool(ctx, init, "ctrlKey"));
        set_bool(ctx, ev, "metaKey",
                 init_bool(ctx, init, "metaKey"));
        set_bool(ctx, ev, "shiftKey",
                 init_bool(ctx, init, "shiftKey"));
        rel = JS_IsObject(init)
                  ? JS_GetPropertyStr(ctx, init,
                                      "relatedTarget")
                  : JS_UNDEFINED;
        if (JS_IsUndefined(rel)) {
            JS_FreeValue(ctx, rel);
            rel = JS_NULL;
        }
        JS_SetPropertyStr(ctx, ev, "relatedTarget", rel);
    }
    if (magic == 1) { /* PointerEvent */
        const char *pt = "touch";
        JSValue v = JS_IsObject(init)
                        ? JS_GetPropertyStr(
                              ctx, init, "pointerType")
                        : JS_UNDEFINED;
        if (JS_IsString(v)) {
            const char *s = JS_ToCString(ctx, v);
            if (s) {
                JS_SetPropertyStr(
                    ctx, ev, "pointerType",
                    JS_NewString(ctx, s));
                JS_FreeCString(ctx, s);
                pt = 0;
            }
        }
        JS_FreeValue(ctx, v);
        if (pt)
            JS_SetPropertyStr(ctx, ev, "pointerType",
                              JS_NewString(ctx, pt));
        set_int(ctx, ev, "pointerId",
                init_int(ctx, init, "pointerId", 0));
        set_bool(ctx, ev, "isPrimary",
                 init_bool(ctx, init, "isPrimary"));
        set_num(ctx, ev, "pressure",
                init_num(ctx, init, "pressure", 0));
        set_num(ctx, ev, "tangentialPressure",
                init_num(ctx, init,
                         "tangentialPressure", 0));
        set_num(ctx, ev, "width",
                init_num(ctx, init, "width", 1));
        set_num(ctx, ev, "height",
                init_num(ctx, init, "height", 1));
        set_int(ctx, ev, "tiltX",
                init_int(ctx, init, "tiltX", 0));
        set_int(ctx, ev, "tiltY",
                init_int(ctx, init, "tiltY", 0));
        set_int(ctx, ev, "twist",
                init_int(ctx, init, "twist", 0));
    }
    if (magic == 2) { /* WheelEvent */
        set_num(ctx, ev, "deltaX",
                init_num(ctx, init, "deltaX", 0));
        set_num(ctx, ev, "deltaY",
                init_num(ctx, init, "deltaY", 0));
        set_num(ctx, ev, "deltaZ",
                init_num(ctx, init, "deltaZ", 0));
        set_int(ctx, ev, "deltaMode",
                init_int(ctx, init, "deltaMode", 0));
    }
    proto = JS_GetPropertyStr(ctx, new_target,
                              "prototype");
    if (JS_IsObject(proto))
        JS_SetPrototype(ctx, ev, proto);
    JS_FreeValue(ctx, proto);
    return ev;
}

/* non-standard simulated second contact (stated):
   __alexSimulateTouch("start"|"move"|"end", clientX,
   clientY) */
static JSValue in_sim_touch(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    const char *what;
    int cx = 0, cy = 0, node;
    struct js_input_ev ev;
    (void)this_val;
    if (argc < 3)
        return JS_FALSE;
    what = JS_ToCString(ctx, argv[0]);
    if (!what)
        return JS_EXCEPTION;
    JS_ToInt32(ctx, &cx, argv[1]);
    JS_ToInt32(ctx, &cy, argv[2]);
    node = g_input.down_node > 0 ? g_input.down_node
                                 : g_input.hover_node;
    if (node <= 0)
        node = body_node();
    g_input.sim_x = cx + 36;
    g_input.sim_y = cy + 368;
    g_input.sim_node = node;
    ev_init(&ev, g_input.sim_x, g_input.sim_y);
    ev.ptype = 0;
    if (strcmp(what, "start") == 0) {
        g_input.sim_touch = 1;
        fill_pts(&ev, 2, g_input.down && !g_input.cancelled,
                 1);
        js_input_dispatch(node, IN_TOUCHSTART, &ev);
    } else if (strcmp(what, "move") == 0 &&
               g_input.sim_touch) {
        fill_pts(&ev, 2, g_input.down && !g_input.cancelled,
                 1);
        js_input_dispatch(node, IN_TOUCHMOVE, &ev);
    } else if (strcmp(what, "end") == 0 &&
               g_input.sim_touch) {
        fill_pts(&ev, 2, g_input.down && !g_input.cancelled,
                 0);
        js_input_dispatch(node, IN_TOUCHEND, &ev);
        g_input.sim_touch = 0;
    } else {
        JS_FreeCString(ctx, what);
        return JS_FALSE;
    }
    JS_FreeCString(ctx, what);
    in_marker("sim-touch");
    return JS_TRUE;
}

/* non-standard simulated wheel (stated): the QEMU
   8.2 rig cannot inject wheel into the virtio mouse
   (QMP rel axis has no wheel value, the wheel button
   is not delivered, device-targeted send aborts QEMU,
   VNC wheel mask bits produce no guest event - all
   verified); the guest REL_WHEEL path stays for real
   hardware. __alexSimulateWheel(deltaY) fires the
   same input_wheel dispatch + scroll decision. */
static JSValue in_sim_wheel(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv)
{
    int dy = 0, node;
    (void)this_val;
    if (argc >= 1)
        JS_ToInt32(ctx, &dy, argv[0]);
    node = g_input.hover_node > 0 ? g_input.hover_node
                                  : body_node();
    if (node <= 0)
        return JS_FALSE;
    if (!input_wheel(node, g_input.cur_x, g_input.cur_y,
                     0, dy))
        dom_host_scroll_by(dy);
    in_marker("sim-wheel");
    return JS_TRUE;
}

/* ---------- lifecycle ---------- */
static JSValue make_ctor(JSContext *ctx, JSValue glob,
                         const char *name, int magic,
                         JSValue parent_proto)
{
    JSValue ctor = JS_NewCFunctionMagic(
        ctx, in_event_ctor, name, 2,
        JS_CFUNC_constructor_magic, magic);
    JSValue proto = JS_NewObject(ctx);
    if (JS_IsObject(parent_proto))
        JS_SetPrototype(ctx, proto, parent_proto);
    JS_SetPropertyStr(ctx, ctor, "prototype", proto);
    JS_SetPropertyStr(ctx, glob, name,
                      JS_DupValue(ctx, ctor));
    return ctor;
}
void input_install(JSContext *ctx, JSValue glob,
                   JSValue nav)
{
    JSValue ev_ctor, ev_proto, mouse_ctor, mouse_proto;
    JSValue r;
    static const char *on_slots[] = {
        "ontouchstart", "ontouchmove", "ontouchend",
        "ontouchcancel", "onpointerdown", "onpointerup",
        "onpointermove", "onpointercancel", 0
    };
    int i;
    memset(&g_input, 0, sizeof g_input);
    g_input.ctx = ctx;
    g_input.glob = JS_DupValue(ctx, glob);
    g_input.hover_node = -1;
    g_input.down_node = -1;
    g_input.capture_node = -1;
    g_input.last_click_node = -1;
    g_input.pend_got_node = -1;
    g_input.pend_lost_node = -1;
    g_input.sim_node = -1;
    /* prototype chain to Event (SHADOW-S1) when present */
    ev_ctor = JS_GetPropertyStr(ctx, glob, "Event");
    ev_proto = JS_IsObject(ev_ctor)
                   ? JS_GetPropertyStr(ctx, ev_ctor,
                                       "prototype")
                   : JS_UNDEFINED;
    mouse_ctor = make_ctor(ctx, glob, "MouseEvent", 0,
                           ev_proto);
    mouse_proto = JS_GetPropertyStr(ctx, mouse_ctor,
                                    "prototype");
    JS_FreeValue(ctx, make_ctor(ctx, glob, "PointerEvent",
                                1, mouse_proto));
    JS_FreeValue(ctx, make_ctor(ctx, glob, "WheelEvent",
                                2, mouse_proto));
    JS_FreeValue(ctx, make_ctor(ctx, glob, "TouchEvent",
                                3, ev_proto));
    JS_FreeValue(ctx, make_ctor(ctx, glob, "Touch", 4,
                                JS_UNDEFINED));
    JS_FreeValue(ctx, mouse_proto);
    JS_FreeValue(ctx, mouse_ctor);
    JS_FreeValue(ctx, ev_proto);
    JS_FreeValue(ctx, ev_ctor);
    /* small JS helpers: TouchList.item +
       getCoalescedEvents (returns [this], stated) */
    {
        static const char helper_js[] =
            "globalThis.__input_touchlist=function(a)"
            "{a.item=function(i){return this[i]||null}"
            ";return a};"
            "PointerEvent.prototype.getCoalescedEvents"
            "=function(){return[this]};";
        r = JS_Eval(ctx, helper_js, strlen(helper_js),
                    "<input>", JS_EVAL_TYPE_GLOBAL);
    }
    JS_FreeValue(ctx, r);
    if (JS_IsObject(nav))
        JS_SetPropertyStr(ctx, nav, "maxTouchPoints",
                          JS_NewInt32(ctx, 1));
    for (i = 0; on_slots[i]; i++)
        JS_SetPropertyStr(ctx, glob, on_slots[i],
                          JS_NULL);
    JS_SetPropertyStr(
        ctx, glob, "__alexSimulateWheel",
        JS_NewCFunction(ctx, in_sim_wheel,
                        "__alexSimulateWheel", 1));
    JS_SetPropertyStr(
        ctx, glob, "__alexSimulateTouch",
        JS_NewCFunction(ctx, in_sim_touch,
                        "__alexSimulateTouch", 3));
    in_marker("install");
}
void input_tick(void)
{
    struct js_input_ev ev;
    if (!g_input.ctx)
        return;
    if (g_input.pend_got_node > 0) {
        int node = g_input.pend_got_node;
        g_input.pend_got_node = -1;
        ev_init(&ev, g_input.pend_x, g_input.pend_y);
        ev.buttons = 1;
        js_input_dispatch(node, IN_GOTCAPTURE, &ev);
    }
    if (g_input.pend_lost_node > 0) {
        int node = g_input.pend_lost_node;
        g_input.pend_lost_node = -1;
        ev_init(&ev, g_input.pend_x, g_input.pend_y);
        ev.buttons = 0;
        js_input_dispatch(node, IN_LOSTCAPTURE, &ev);
    }
}
void input_end_page(void)
{
    if (g_input.ctx && !JS_IsUndefined(g_input.glob))
        JS_FreeValue(g_input.ctx, g_input.glob);
    memset(&g_input, 0, sizeof g_input);
    g_input.glob = JS_UNDEFINED;
    g_input.hover_node = -1;
    g_input.down_node = -1;
    g_input.capture_node = -1;
    g_input.last_click_node = -1;
    g_input.pend_got_node = -1;
    g_input.pend_lost_node = -1;
    g_input.sim_node = -1;
}
void *input_live_table(int *size)
{
    *size = (int)sizeof g_input;
    return &g_input;
}
