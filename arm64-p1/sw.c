/* sw.c - SW-S1: Service Worker + Cache Storage subset.
 *
 * Compiled in the BUILD_UI float group (QuickJS cluster);
 * everything exposed to ui.c / jsrun.c is plain C.
 *
 * Stated subset (the honest boundary, mirrored in
 * CHECKPOINT SW-S1):
 *  - navigator.serviceWorker.register/getRegistration/
 *    getRegistrations/ready/controller/controllerchange;
 *    registration scope/installing/waiting/active/
 *    update/unregister/updatefound; worker scriptURL/
 *    state/statechange/postMessage.
 *  - Worker realm: self, addEventListener (install /
 *    activate / fetch / message), caches, fetch,
 *    skipWaiting, clients.claim + clients.matchAll
 *    (current page only), registration, location,
 *    navigator.userAgent, console, setTimeout/
 *    clearTimeout (timers advance only while an event
 *    is being processed - an idle worker runs nothing,
 *    as browsers kill idle workers anyway).
 *  - Cache Storage: caches.open/has/delete/keys/match,
 *    Cache match/matchAll/put/add/addAll/delete/keys,
 *    ignoreSearch option. Per-origin isolation.
 *  - Interception: GET navigations and page fetch/XHR
 *    from a controlled page. Subresources (img/css/
 *    script/media) are NOT intercepted in this step.
 *    WGATE-S6: respondWith(opaque) answers only a
 *    no-cors request, and the page then receives the
 *    opaque filtered shape (status 0, type opaque,
 *    empty headers, null body); cors/same-origin/
 *    navigate requests get a network error instead
 *    of the raw response. Opaque responses stored
 *    in Cache keep the flag (ser v2, v1 still loads)
 *    and match back opaque in both realms.
 *  - WGATE-S2/S4: importScripts in the SW realm -
 *    synchronous, arguments in order, resolved
 *    against the SW script URL, http(s) only
 *    (data:/blob:/other schemes throw NetworkError).
 *    WGATE-S4: cross-origin imports run, as classic
 *    no-cors scripts do - no ACAO requirement, the
 *    Sec-Fetch-Mode is "no-cors" cross-origin and
 *    "same-origin" same-origin, recomputed per
 *    redirect hop (WGATE-S10: the host builders
 *    re-derive it against the realm origin for
 *    every hop, so crossing the boundary flips
 *    the mode on the wire). Gated by the realm
 *    policy's script-src when the SW script carried
 *    one (else the creating page's set, the stated
 *    inheritance), COEP/CORP checked on the
 *    response, redirect targets re-checked http(s)
 *    + script-src, body cap 64 KiB, evaluated in
 *    the realm global scope with exceptions
 *    propagating to the caller. WGATE-S6: classic
 *    script credentials are same-origin per hop -
 *    a cross-origin hop sends no Cookie and its
 *    Set-Cookie is not harvested (ui.c armed rule),
 *    same-origin hops keep the jar. WGATE-S9:
 *    imported bytes persist per registration (KV
 *    "swi<reg>", tagged by main script URL+length,
 *    8176 B quota - over quota session-only); a
 *    recreated realm re-evaluates them from the
 *    store, never the network. An import-only
 *    change under an unchanged main script is not
 *    update-detected (stated).
 *  - Push, navigation preload,
 *    clients.get/openWindow: not implemented (absent,
 *    feature-detectable).  NOTIF-S1 adds
 *    registration.showNotification/getNotifications +
 *    notificationclick/close events and a pushManager
 *    whose subscribe() rejects NotSupportedError (no
 *    push service, stated).  BGSYNC-S1 adds
 *    registration.sync/periodicSync/backgroundFetch +
 *    sync/periodicsync/backgroundfetchsuccess/fail/
 *    abort/click events and worker
 *    navigator.setAppBadge/clearAppBadge (bgsync.c
 *    owns the JS surface, ui.c the host engine).
 *  - Secure context: https, plus http on localhost /
 *    127.0.0.1 / [::1] (the browser localhost rule).
 *  - Scope: default is the script's directory; an
 *    explicit scope must stay inside it (no
 *    Service-Worker-Allowed header support). Script
 *    must be same-origin with the page.
 *  - Everything is synchronous: register/update fetch
 *    the script on the serial path, install/activate
 *    waitUntil promises are pumped to settlement
 *    (10 s bound), a fetch event's respondWith is
 *    pumped the same way, worker fetch() and Cache
 *    add() block on the serial network path. Navigation
 *    in this browser is already blocking; the subset
 *    states the same for workers.
 *  - Update checks: register(), registration.update(),
 *    and after every in-scope navigation response is
 *    decided (dispatch first with the current active
 *    worker, then the check - the synchronous form of
 *    the browser's async check). Byte-compare decides;
 *    a changed script installs to waiting unless it
 *    calls skipWaiting (in install, or later via a
 *    message). No HTTP-cache revalidation headers -
 *    the guest has no HTTP cache to revalidate.
 *  - Persistence: registrations (scope + active/
 *    waiting/installing script bytes) under KV key
 *    "swreg", each cache under its own KV key
 *    "swc0".."swc3", each serialized <= 8176 B (the
 *    IDB/STORAGE quota precedent; KV payload cap
 *    8192). Over-quota mutations fail
 *    loudly (QuotaExceededError) and change nothing.
 *    Without a disk both stay session-only. A waiting
 *    worker with no active worker activates at load;
 *    realms are recreated lazily by re-evaluating the
 *    persisted script (install/activate do not refire
 *    on restart, as in browsers).
 *  - Caps: 4 registrations, 8 workers, 4 caches,
 *    64 cache entries total, script <= 6144 B.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "quickjs.h"
#include "fetchmeta.h" /* FETCHMETA-S1 */
#include "csp.h" /* CSP-S1 */
#include "wgate.h" /* WGATE-S1 */
#include "coopcoep.h" /* COOPCOEP-S1 */

extern void *malloc(size_t);
extern void *calloc(size_t, size_t);
extern void *realloc(void *, size_t);
extern void free(void *);

/* host services (ui.c) */
extern void sw_host_marker(const char *text);
extern int sw_host_kv_put(const char *key,
                          const unsigned char *data, int len);
extern int sw_host_kv_del(const char *key);
extern int sw_host_kv_get(const char *key,
                          unsigned char *buf, int cap);
extern int sw_host_resolve(const char *base, const char *ref,
                           char *out, int cap);
extern int sw_host_net_fetch(const char *url,
                             const char *method,
                             const char *hdrtext,
                             const char *body, int blen,
                             const char *ctype, int *status,
                             char *hdrs, int hdrcap,
                             int *hlen, char **out_body,
                             int *out_len, char *final_url,
                             int final_cap);
extern int sw_host_synth_response(int status,
                                  const char *hdrs, int hlen,
                                  const unsigned char *body,
                                  int blen);
/* WGATE-S6: arm credentials same-origin (per hop)
   around one importScripts host fetch; 0 disarms */
extern void ui_ck_same_origin_set(const char *realm_url);
typedef uint64_t u64;
extern u64 js_host_millis(void);
extern void js_invoke(void *fn, void *arg, void *stack_top);
/* page-side event queue (jsrun.c): kind 0 controllerchange,
   1 updatefound, 2 statechange */
extern void js_sw_event(int kind, int reg, int worker);
extern void js_sw_page_message(const char *json);
/* NOTIF-S1 (notif.c): registration notification surface
   + Notification object builder for click/close events */
extern void notif_reg_props(JSContext *ctx, JSRuntime *rt,
                            JSValue reg, int ri);
extern JSValue notif_wrap_snapshot(JSContext *ctx,
                                   JSRuntime *rt, int id,
                                   const char *title,
                                   const char *body,
                                   const char *tag,
                                   const char *icon,
                                   const char *badge,
                                   const char *data);
/* BGSYNC-S1 (bgsync.c): registration sync/periodicSync/
   backgroundFetch surface, worker navigator badging,
   BackgroundFetchRegistration builder for bgfetch
   events */
extern void bgsync_reg_props(JSContext *ctx, JSRuntime *rt,
                             JSValue reg, int ri);
extern void bgsync_sw_nav(JSContext *ctx, JSRuntime *rt,
                          JSValue nav, int ri);
extern JSValue bgsync_wrap_fetch(JSContext *ctx,
                                 JSRuntime *rt, int idx);

#define SW_URL_MAX 512
#define SW_MAX_REG 4
#define SW_MAX_WORKER 8
#define SW_MAX_CACHES 4
#define SW_MAX_ENTRIES 64
#define SW_SCRIPT_MAX 6144
#define SW_SER_MAX 8176
#define SW_PUMP_MS 10000

static unsigned char g_sw_stack[1 << 20]
    __attribute__((aligned(16)));

/* ---------- small utils ---------- */
static void sw_scopy(char *dst, const char *src, int cap)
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
static int sw_slen(const char *s)
{
    int n = 0;
    while (s && s[n])
        n++;
    return n;
}
static int sw_eq(const char *a, const char *b)
{
    int i = 0;
    while (a[i] && a[i] == b[i])
        i++;
    return a[i] == b[i];
}
static int sw_eq_ci(const char *a, const char *b)
{
    int i = 0;
    for (;;) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z')
            x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z')
            y = (char)(y + 32);
        if (x != y)
            return 0;
        if (!x)
            return 1;
        i++;
    }
}
/* case-insensitive prefix of exactly n chars */
static int sw_eq_ci_n(const char *a, const char *b, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z')
            x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z')
            y = (char)(y + 32);
        if (!x || x != y)
            return 0;
    }
    return 1;
}
static int sw_starts(const char *s, const char *pre)
{
    int i = 0;
    while (pre[i]) {
        if (s[i] != pre[i])
            return 0;
        i++;
    }
    return 1;
}
static void sw_marker2(const char *a, const char *b)
{
    char buf[640];
    snprintf(buf, sizeof buf, "%s%s", a, b ? b : "");
    sw_host_marker(buf);
}

/* split url into scheme / authority / path(+query).
   Returns 0 ok. Authority lowercased, userinfo stripped,
   default port stripped for origin purposes by caller
   via sw_origin_of. */
static int sw_parse_url(const char *url, char *scheme, int scap,
                        char *auth, int acap, char *path,
                        int pcap)
{
    int i = 0, j;
    const char *p = url;
    while (p[i] && p[i] != ':' && p[i] != '/' && p[i] != '?' &&
           p[i] != '#')
        i++;
    if (p[i] != ':' || p[i + 1] != '/' || p[i + 2] != '/')
        return -1;
    if (i >= scap)
        return -1;
    for (j = 0; j < i; j++) {
        char c = p[j];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c + 32);
        scheme[j] = c;
    }
    scheme[i] = 0;
    p += i + 3;
    /* authority ends at / ? # */
    i = 0;
    while (p[i] && p[i] != '/' && p[i] != '?' && p[i] != '#')
        i++;
    /* strip userinfo */
    {
        int at = -1, k;
        for (k = 0; k < i; k++)
            if (p[k] == '@')
                at = k;
        if (at >= 0) {
            p += at + 1;
            i -= at + 1;
        }
    }
    if (i >= acap)
        return -1;
    for (j = 0; j < i; j++) {
        char c = p[j];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c + 32);
        auth[j] = c;
    }
    auth[i] = 0;
    p += i;
    if (!*p || *p == '?' || *p == '#') {
        sw_scopy(path, "/", pcap);
        if (*p == '?') {
            int n = 1;
            while (p[n - 1] && p[n - 1] != '#' && n < pcap - 1) {
                path[n] = p[n - 1];
                n++;
            }
            path[n] = 0;
        }
        return 0;
    }
    {
        int n = 0;
        while (p[n] && p[n] != '#' && n < pcap - 1) {
            path[n] = p[n];
            n++;
        }
        path[n] = 0;
    }
    return 0;
}
/* origin = scheme://auth with default port stripped;
   "null" for non-http(s) (ORIGIN-S1) */
static void sw_origin_of(const char *url, char *out, int cap)
{
    char scheme[16], auth[320], path[SW_URL_MAX];
    int al, is_http, is_https;
    if (sw_parse_url(url, scheme, sizeof scheme, auth,
                     sizeof auth, path, sizeof path) != 0) {
        sw_scopy(out, "null", cap);
        return;
    }
    is_http = sw_eq(scheme, "http");
    is_https = sw_eq(scheme, "https");
    if (!is_http && !is_https) {
        sw_scopy(out, "null", cap);
        return;
    }
    al = sw_slen(auth);
    if (is_http && al > 3 && sw_eq(auth + al - 3, ":80"))
        auth[al - 3] = 0;
    if (is_https && al > 4 && sw_eq(auth + al - 4, ":443"))
        auth[al - 4] = 0;
    snprintf(out, (size_t)cap, "%s://%s", scheme, auth);
}
static int sw_secure_context(const char *url)
{
    char scheme[16], auth[320], path[SW_URL_MAX];
    char host[320];
    int i, hl;
    if (sw_parse_url(url, scheme, sizeof scheme, auth,
                     sizeof auth, path, sizeof path) != 0)
        return 0;
    if (sw_eq(scheme, "https"))
        return 1;
    if (!sw_eq(scheme, "http"))
        return 0;
    /* host without port (bracket-aware) */
    if (auth[0] == '[') {
        i = 1;
        while (auth[i] && auth[i] != ']' && i < 319) {
            host[i - 1] = auth[i];
            i++;
        }
        host[i - 1] = 0;
    } else {
        i = 0;
        while (auth[i] && auth[i] != ':' && i < 319) {
            host[i] = auth[i];
            i++;
        }
        host[i] = 0;
    }
    hl = sw_slen(host);
    (void)hl;
    return sw_eq(host, "localhost") ||
           sw_eq(host, "127.0.0.1") || sw_eq(host, "::1");
}
/* path component only (query cut), for scope matching */
static void sw_path_only(const char *url, char *out, int cap)
{
    char scheme[16], auth[320], path[SW_URL_MAX];
    int i;
    if (sw_parse_url(url, scheme, sizeof scheme, auth,
                     sizeof auth, path, sizeof path) != 0) {
        sw_scopy(out, "/", cap);
        return;
    }
    for (i = 0; path[i] && path[i] != '?'; i++)
        ;
    if (i >= cap)
        i = cap - 1;
    memcpy(out, path, (size_t)i);
    out[i] = 0;
}

/* ---------- registry + caches state ---------- */
enum {
    SW_W_INSTALLING = 0,
    SW_W_INSTALLED = 1,  /* waiting */
    SW_W_ACTIVATING = 2,
    SW_W_ACTIVATED = 3,
    SW_W_REDUNDANT = 4
};
static const char *sw_state_name(int st)
{
    switch (st) {
    case SW_W_INSTALLING: return "installing";
    case SW_W_INSTALLED: return "installed";
    case SW_W_ACTIVATING: return "activating";
    case SW_W_ACTIVATED: return "activated";
    default: return "redundant";
    }
}
struct sw_worker {
    int used;
    int reg;
    int state;
    char script_url[SW_URL_MAX];
    char *script;
    int script_len;
    JSRuntime *rt;
    JSContext *ctx;
    int skip_waiting;
    /* listeners per type: 0 install 1 activate 2 fetch
       3 message 4 notificationclick 5 notificationclose
       (NOTIF-S1) */
    /* 0 install 1 activate 2 fetch 3 message
       4 notificationclick 5 notificationclose
       6 sync 7 periodicsync
       8 backgroundfetchsuccess 9 backgroundfetchfail
       10 backgroundfetchabort 11 backgroundfetchclick */
    JSValue listeners[12][8];
    int nlisteners[12];
    /* timers (advance only during event pumps) */
    struct {
        int active;
        int id;
        u64 due;
        JSValue fn;
    } timers[16];
    int timer_seq;
    /* WGATE-S9: imported scripts are part of the
       worker resource - bytes recorded on fetch,
       persisted per registration (KV "swi<reg>"),
       re-evaluated from the store on realm recreate
       instead of the network */
    struct {
        char url[SW_URL_MAX];
        char final_url[SW_URL_MAX];
        char *body;
        int blen;
    } imports[8];
    int nimports;
};
struct sw_reg {
    int used;
    char scope[SW_URL_MAX];
    char origin[320];
    int active, waiting, installing; /* worker idx or -1 */
    int claimed;
};
static struct sw_reg g_regs[SW_MAX_REG];
static struct sw_worker g_workers[SW_MAX_WORKER];
static int g_page_controller = -1; /* worker idx */
static char g_page_url[SW_URL_MAX];

struct sw_cache {
    int used;
    char origin[320];
    char name[128];
    int seq;
};
struct sw_entry {
    int used;
    int cache;
    char url[SW_URL_MAX];
    int status;
    int opaque; /* WGATE-S6: stored opaque response;
                   status/hdrs/body stay raw, every
                   script-visible shape masks them */
    char *hdrs;
    int hlen;
    char *body;
    int blen;
    int seq;
};
static struct sw_cache g_caches[SW_MAX_CACHES];
static struct sw_entry g_entries[SW_MAX_ENTRIES];
static int g_cache_seq = 1, g_entry_seq = 1;
static int g_sw_loaded;

/* ---------- serialization ---------- */
struct sw_wtr {
    unsigned char *buf;
    int cap, n, err;
};
static void sw_w8(struct sw_wtr *w, int v)
{
    if (w->n + 1 > w->cap) {
        w->err = 1;
        return;
    }
    w->buf[w->n++] = (unsigned char)v;
}
static void sw_w16(struct sw_wtr *w, int v)
{
    sw_w8(w, v & 255);
    sw_w8(w, (v >> 8) & 255);
}
static void sw_w32(struct sw_wtr *w, int v)
{
    sw_w16(w, v & 65535);
    sw_w16(w, (v >> 16) & 65535);
}
static void sw_wbytes(struct sw_wtr *w, const void *p, int len)
{
    if (w->n + len > w->cap) {
        w->err = 1;
        return;
    }
    memcpy(w->buf + w->n, p, (size_t)len);
    w->n += len;
}
static void sw_wstr(struct sw_wtr *w, const char *s)
{
    int len = sw_slen(s);
    sw_w16(w, len);
    sw_wbytes(w, s, len);
}
struct sw_rdr {
    const unsigned char *buf;
    int len, pos, err;
};
static int sw_r8(struct sw_rdr *r)
{
    if (r->pos + 1 > r->len) {
        r->err = 1;
        return 0;
    }
    return r->buf[r->pos++];
}
static int sw_r16(struct sw_rdr *r)
{
    int a = sw_r8(r), b = sw_r8(r);
    return a | (b << 8);
}
static int sw_r32(struct sw_rdr *r)
{
    int a = sw_r16(r), b = sw_r16(r);
    return a | (b << 16);
}
static void sw_rstr(struct sw_rdr *r, char *out, int cap)
{
    int len = sw_r16(r), i;
    if (r->err || len < 0 || r->pos + len > r->len) {
        r->err = 1;
        out[0] = 0;
        return;
    }
    for (i = 0; i < len && i < cap - 1; i++)
        out[i] = (char)r->buf[r->pos + i];
    out[i] = 0;
    if (len >= cap)
        r->err = 1;
    r->pos += len;
}
static char *sw_rblob(struct sw_rdr *r, int *out_len)
{
    int len = sw_r32(r);
    char *b;
    if (r->err || len < 0 || len > 65536 ||
        r->pos + len > r->len) {
        r->err = 1;
        *out_len = 0;
        return 0;
    }
    b = (char *)malloc((size_t)len + 1);
    if (!b) {
        r->err = 1;
        *out_len = 0;
        return 0;
    }
    memcpy(b, r->buf + r->pos, (size_t)len);
    b[len] = 0;
    r->pos += len;
    *out_len = len;
    return b;
}

static int sw_ser_regs(unsigned char *buf, int cap)
{
    struct sw_wtr w = {buf, cap, 0, 0};
    int i, n = 0;
    for (i = 0; i < SW_MAX_REG; i++)
        if (g_regs[i].used)
            n++;
    sw_w8(&w, 1);
    sw_w8(&w, n);
    for (i = 0; i < SW_MAX_REG; i++) {
        struct sw_reg *g = &g_regs[i];
        int slot;
        if (!g->used)
            continue;
        sw_wstr(&w, g->scope);
        sw_wstr(&w, g->origin);
        sw_w8(&w, g->claimed);
        for (slot = 0; slot < 3; slot++) {
            int wi = slot == 0 ? g->active
                     : slot == 1 ? g->waiting
                                 : g->installing;
            if (wi < 0 || !g_workers[wi].used) {
                sw_w8(&w, 0);
                continue;
            }
            sw_w8(&w, 1);
            sw_w8(&w, g_workers[wi].state);
            sw_wstr(&w, g_workers[wi].script_url);
            sw_w32(&w, g_workers[wi].script_len);
            sw_wbytes(&w, g_workers[wi].script,
                      g_workers[wi].script_len);
        }
    }
    return w.err ? -1 : w.n;
}
/* one cache serialized (its own KV key, see header) */
static int sw_ser_one_cache(int ci, unsigned char *buf,
                            int cap)
{
    struct sw_wtr w = {buf, cap, 0, 0};
    struct sw_cache *c = &g_caches[ci];
    int eo[SW_MAX_ENTRIES], neo = 0, i, j;
    for (i = 0; i < SW_MAX_ENTRIES; i++)
        if (g_entries[i].used && g_entries[i].cache == ci)
            eo[neo++] = i;
    for (i = 0; i < neo; i++)
        for (j = i + 1; j < neo; j++)
            if (g_entries[eo[j]].seq < g_entries[eo[i]].seq) {
                int t = eo[i];
                eo[i] = eo[j];
                eo[j] = t;
            }
    sw_w8(&w, 2); /* WGATE-S6: v2 adds the opaque
                     flag byte per entry; the loader
                     still reads v1 (opaque = 0) */
    sw_wstr(&w, c->origin);
    sw_wstr(&w, c->name);
    sw_w16(&w, neo);
    for (i = 0; i < neo; i++) {
        struct sw_entry *e = &g_entries[eo[i]];
        sw_wstr(&w, e->url);
        sw_w16(&w, e->status);
        sw_w8(&w, e->opaque ? 1 : 0);
        sw_w32(&w, e->hlen);
        sw_wbytes(&w, e->hdrs ? e->hdrs : "", e->hlen);
        sw_w32(&w, e->blen);
        sw_wbytes(&w, e->body ? e->body : "", e->blen);
    }
    return w.err ? -1 : w.n;
}
static int sw_cache_ser_len(int ci)
{
    static unsigned char buf[SW_SER_MAX];
    return sw_ser_one_cache(ci, buf, SW_SER_MAX);
}
static void sw_persist_caches(void)
{
    static unsigned char buf[SW_SER_MAX];
    int i;
    for (i = 0; i < SW_MAX_CACHES; i++) {
        char key[8];
        snprintf(key, sizeof key, "swc%d", i);
        if (!g_caches[i].used) {
            sw_host_kv_del(key);
            continue;
        }
        {
            int n = sw_ser_one_cache(i, buf, SW_SER_MAX);
            if (n < 0) {
                sw_host_marker(
                    "persist cache over quota");
                continue;
            }
            sw_host_kv_put(key, buf, n);
        }
    }
}
static int sw_persist_regs(void)
{
    static unsigned char buf[SW_SER_MAX];
    int n = sw_ser_regs(buf, SW_SER_MAX);
    if (n < 0) {
        sw_host_marker("persist regs over quota");
        return -1;
    }
    sw_host_kv_put("swreg", buf, n);
    return 0;
}
static int sw_regs_ser_len(void)
{
    static unsigned char buf[SW_SER_MAX];
    return sw_ser_regs(buf, SW_SER_MAX);
}
/* WGATE-S9: persist one worker's imported scripts
   under KV "swi<reg>", tagged with the main script
   URL+length so a changed main script never rides
   a stale import set. Over the 8176 B quota the
   imports stay session-only (marker, stated). */
static void sw_persist_imports(struct sw_worker *w)
{
    static unsigned char buf[SW_SER_MAX];
    struct sw_wtr wr = {buf, SW_SER_MAX, 0, 0};
    char key[8];
    int i;
    sw_w8(&wr, 1);
    sw_wstr(&wr, w->script_url);
    sw_w32(&wr, w->script_len);
    sw_w8(&wr, w->nimports);
    for (i = 0; i < w->nimports; i++) {
        sw_wstr(&wr, w->imports[i].url);
        sw_wstr(&wr, w->imports[i].final_url);
        sw_w32(&wr, w->imports[i].blen);
        sw_wbytes(&wr, w->imports[i].body ?
                  w->imports[i].body : "",
                  w->imports[i].blen);
    }
    if (wr.err) {
        sw_host_marker("persist imports over quota");
        return;
    }
    snprintf(key, sizeof key, "swi%d", w->reg);
    sw_host_kv_put(key, buf, wr.n);
}
static void sw_record_import(struct sw_worker *w,
                             const char *url,
                             const char *final_url,
                             const char *body, int blen)
{
    int i;
    for (i = 0; i < w->nimports; i++)
        if (sw_eq(w->imports[i].url, url))
            return;
    if (w->nimports >= 8)
        return;
    i = w->nimports++;
    sw_scopy(w->imports[i].url, url, SW_URL_MAX);
    sw_scopy(w->imports[i].final_url, final_url,
             SW_URL_MAX);
    w->imports[i].body = (char *)malloc((size_t)blen + 1);
    if (!w->imports[i].body) {
        w->nimports--;
        return;
    }
    memcpy(w->imports[i].body, body ? body : "",
           (size_t)blen);
    w->imports[i].body[blen] = 0;
    w->imports[i].blen = blen;
    sw_persist_imports(w);
}

/* ---------- headers (worker realm value type) ---------- */
#define SW_HDR_MAX 32
struct sw_headers {
    int n;
    char name[SW_HDR_MAX][64];
    char val[SW_HDR_MAX][512];
};
static struct sw_headers *sw_hdr_new(void)
{
    return (struct sw_headers *)calloc(1,
                                       sizeof(struct sw_headers));
}
static int sw_hdr_find(struct sw_headers *h, const char *name)
{
    int i;
    for (i = 0; i < h->n; i++)
        if (sw_eq_ci(h->name[i], name))
            return i;
    return -1;
}
static void sw_hdr_set(struct sw_headers *h, const char *name,
                       const char *val)
{
    int i = sw_hdr_find(h, name);
    if (i < 0) {
        if (h->n >= SW_HDR_MAX)
            return;
        i = h->n++;
        sw_scopy(h->name[i], name, 64);
    }
    sw_scopy(h->val[i], val, 512);
}
static void sw_hdr_append(struct sw_headers *h,
                          const char *name, const char *val)
{
    int i = sw_hdr_find(h, name);
    if (i < 0) {
        sw_hdr_set(h, name, val);
        return;
    }
    {
        int n = sw_slen(h->val[i]);
        if (n + 2 + sw_slen(val) < 512) {
            h->val[i][n] = ',';
            h->val[i][n + 1] = ' ';
            sw_scopy(h->val[i] + n + 2, val, 512 - n - 2);
        }
    }
}
static void sw_hdr_del(struct sw_headers *h, const char *name)
{
    int i = sw_hdr_find(h, name), j;
    if (i < 0)
        return;
    for (j = i; j + 1 < h->n; j++) {
        memcpy(h->name[j], h->name[j + 1], 64);
        memcpy(h->val[j], h->val[j + 1], 512);
    }
    h->n--;
}
/* parse "Name: value\r\n" block */
static void sw_hdr_parse(struct sw_headers *h, const char *text,
                         int len)
{
    int i = 0;
    while (i < len) {
        int ls = i, colon = -1, le;
        while (i < len && text[i] != '\n')
            i++;
        le = i;
        if (i < len)
            i++;
        while (le > ls &&
               (text[le - 1] == '\r' || text[le - 1] == '\n'))
            le--;
        {
            int k;
            for (k = ls; k < le; k++)
                if (text[k] == ':') {
                    colon = k;
                    break;
                }
        }
        if (colon <= ls)
            continue;
        {
            char name[64], val[512];
            int nl = colon - ls, vs = colon + 1, vl;
            if (nl > 63)
                nl = 63;
            memcpy(name, text + ls, (size_t)nl);
            name[nl] = 0;
            while (vs < le && (text[vs] == ' ' ||
                               text[vs] == '\t'))
                vs++;
            vl = le - vs;
            if (vl > 511)
                vl = 511;
            memcpy(val, text + vs, (size_t)vl);
            val[vl] = 0;
            sw_hdr_append(h, name, val);
        }
    }
}
/* serialize to CRLF block; returns len or -1 */
static int sw_hdr_serialize(struct sw_headers *h, char *out,
                            int cap)
{
    int n = 0, i;
    for (i = 0; i < h->n; i++) {
        int need = sw_slen(h->name[i]) + 2 +
                   sw_slen(h->val[i]) + 2;
        if (n + need >= cap)
            return -1;
        n += snprintf(out + n, (size_t)(cap - n), "%s: %s\r\n",
                      h->name[i], h->val[i]);
    }
    if (n < cap)
        out[n] = 0;
    return n;
}

/* ---------- worker-realm value classes ---------- */
struct sw_req_obj {
    char url[SW_URL_MAX];
    char method[16];
    char mode[16];
    char dest[16];
    /* FETCHMETA-S1: initiator/policy carried through
       dispatch so fetch(event.request) keeps the
       page's metadata; never exposed as headers */
    char fm_init[SW_URL_MAX];
    int fm_pol;
    int fm_no_ref;
    int redir; /* WGATE-S7: WG_REDIR_* (-1 invalid) */
    int cred; /* WGATE-S1: WG_CRED_* (0 = same-origin,
                 the calloc default) */
    struct sw_headers *hdrs;
    char *body;
    int blen;
    int disturbed;
};
struct sw_resp_obj {
    int status;
    char status_text[64];
    char url[SW_URL_MAX];
    struct sw_headers *hdrs;
    char *body;
    int blen;
    int disturbed;
    /* WGATE-S1: gate outcome for the script-visible
       shape; status/hdrs/body stay raw internally so
       respondWith serialization and Cache storage
       keep the wire truth */
    int wg_xo;
    int wg_cred;
    int wg_opaque;
    int wg_redirected; /* WGATE-S2 */
    int wg_opaqueredir; /* WGATE-S7 */
};
struct sw_cache_obj {
    int cache; /* g_caches index */
    char origin[320];
};
static JSClassID g_sw_hdr_class, g_sw_req_class,
    g_sw_resp_class, g_sw_cache_class, g_sw_caches_class;

static void sw_hdr_finalizer(JSRuntime *rt, JSValue val)
{
    struct sw_headers *h =
        (struct sw_headers *)JS_GetOpaque(val, g_sw_hdr_class);
    (void)rt;
    if (h)
        free(h);
}
static void sw_req_finalizer(JSRuntime *rt, JSValue val)
{
    struct sw_req_obj *q =
        (struct sw_req_obj *)JS_GetOpaque(val, g_sw_req_class);
    (void)rt;
    if (q) {
        if (q->hdrs)
            free(q->hdrs);
        if (q->body)
            free(q->body);
        free(q);
    }
}
static void sw_resp_finalizer(JSRuntime *rt, JSValue val)
{
    struct sw_resp_obj *r =
        (struct sw_resp_obj *)JS_GetOpaque(val, g_sw_resp_class);
    (void)rt;
    if (r) {
        if (r->hdrs)
            free(r->hdrs);
        if (r->body)
            free(r->body);
        free(r);
    }
}
static void sw_cache_finalizer(JSRuntime *rt, JSValue val)
{
    void *p = JS_GetOpaque(val, g_sw_cache_class);
    (void)rt;
    if (p)
        free(p);
}
static void sw_caches_finalizer(JSRuntime *rt, JSValue val)
{
    void *p = JS_GetOpaque(val, g_sw_caches_class);
    (void)rt;
    if (p)
        free(p);
}

static JSValue sw_promise_resolved(JSContext *ctx, JSValue val)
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
static JSValue sw_promise_rejected(JSContext *ctx, JSValue val)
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
static JSValue sw_type_error(JSContext *ctx, const char *msg)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, "TypeError"));
    JS_SetPropertyStr(ctx, e, "message",
                      JS_NewString(ctx, msg));
    return e;
}
static JSValue sw_dom_error(JSContext *ctx,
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
static JSValue sw_quota_error(JSContext *ctx)
{
    JSValue e = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, e, "name",
                      JS_NewString(ctx, "QuotaExceededError"));
    JS_SetPropertyStr(ctx, e, "code", JS_NewInt32(ctx, 22));
    JS_SetPropertyStr(
        ctx, e, "message",
        JS_NewString(ctx, "cache storage quota exceeded"));
    return e;
}

/* wrap headers struct (takes ownership) */
static JSValue sw_hdr_wrap(JSContext *ctx,
                           struct sw_headers *h)
{
    JSValue o = JS_NewObjectClass(ctx, g_sw_hdr_class);
    if (JS_IsException(o)) {
        free(h);
        return o;
    }
    JS_SetOpaque(o, h);
    return o;
}
static struct sw_headers *sw_hdr_self(JSValueConst v)
{
    return (struct sw_headers *)JS_GetOpaque(v, g_sw_hdr_class);
}
static JSValue sw_hdr_get(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    struct sw_headers *h = sw_hdr_self(t);
    const char *name;
    int i;
    if (!h || argc < 1)
        return JS_NULL;
    name = JS_ToCString(ctx, argv[0]);
    if (!name)
        return JS_EXCEPTION;
    i = sw_hdr_find(h, name);
    JS_FreeCString(ctx, name);
    if (i < 0)
        return JS_NULL;
    return JS_NewString(ctx, h->val[i]);
}
static JSValue sw_hdr_has(JSContext *ctx, JSValueConst t,
                          int argc, JSValueConst *argv)
{
    struct sw_headers *h = sw_hdr_self(t);
    const char *name;
    int i;
    if (!h || argc < 1)
        return JS_NewBool(ctx, 0);
    name = JS_ToCString(ctx, argv[0]);
    if (!name)
        return JS_EXCEPTION;
    i = sw_hdr_find(h, name);
    JS_FreeCString(ctx, name);
    return JS_NewBool(ctx, i >= 0);
}
static JSValue sw_hdr_set_fn(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv,
                             int magic)
{
    struct sw_headers *h = sw_hdr_self(t);
    const char *name, *val;
    if (!h || argc < 2)
        return JS_UNDEFINED;
    name = JS_ToCString(ctx, argv[0]);
    val = JS_ToCString(ctx, argv[1]);
    if (name && val) {
        if (magic)
            sw_hdr_append(h, name, val);
        else
            sw_hdr_set(h, name, val);
    }
    if (name)
        JS_FreeCString(ctx, name);
    if (val)
        JS_FreeCString(ctx, val);
    return JS_UNDEFINED;
}
static JSValue sw_hdr_del_fn(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct sw_headers *h = sw_hdr_self(t);
    const char *name;
    if (!h || argc < 1)
        return JS_UNDEFINED;
    name = JS_ToCString(ctx, argv[0]);
    if (name) {
        sw_hdr_del(h, name);
        JS_FreeCString(ctx, name);
    }
    return JS_UNDEFINED;
}
static JSValue sw_hdr_foreach(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv)
{
    struct sw_headers *h = sw_hdr_self(t);
    int i;
    if (!h || argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_UNDEFINED;
    for (i = 0; i < h->n; i++) {
        JSValue args[2], r;
        args[0] = JS_NewString(ctx, h->val[i]);
        args[1] = JS_NewString(ctx, h->name[i]);
        r = JS_Call(ctx, argv[0], JS_UNDEFINED, 2, args);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, args[1]);
        if (JS_IsException(r)) {
            JS_FreeValue(ctx, r);
            return JS_EXCEPTION;
        }
        JS_FreeValue(ctx, r);
    }
    return JS_UNDEFINED;
}
static JSValue sw_hdr_ctor(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv)
{
    struct sw_headers *h = sw_hdr_new();
    (void)t;
    if (!h)
        return JS_ThrowOutOfMemory(ctx);
    if (argc >= 1 && JS_IsObject(argv[0])) {
        struct sw_headers *src = sw_hdr_self(argv[0]);
        if (src) {
            int i;
            for (i = 0; i < src->n; i++)
                sw_hdr_append(h, src->name[i], src->val[i]);
        } else if (JS_IsArray(ctx, argv[0])) {
            JSValue lv = JS_GetPropertyStr(ctx, argv[0],
                                           "length");
            int len = 0, i;
            JS_ToInt32(ctx, &len, lv);
            JS_FreeValue(ctx, lv);
            for (i = 0; i < len; i++) {
                JSValue pair =
                    JS_GetPropertyUint32(ctx, argv[0],
                                         (uint32_t)i);
                if (JS_IsArray(ctx, pair)) {
                    JSValue a = JS_GetPropertyUint32(ctx, pair, 0);
                    JSValue b = JS_GetPropertyUint32(ctx, pair, 1);
                    const char *an = JS_ToCString(ctx, a);
                    const char *bn = JS_ToCString(ctx, b);
                    if (an && bn)
                        sw_hdr_append(h, an, bn);
                    if (an)
                        JS_FreeCString(ctx, an);
                    if (bn)
                        JS_FreeCString(ctx, bn);
                    JS_FreeValue(ctx, a);
                    JS_FreeValue(ctx, b);
                }
                JS_FreeValue(ctx, pair);
            }
        } else {
            /* plain object: own enumerable string props */
            JSPropertyEnum *tab = 0;
            uint32_t ntab = 0, i;
            if (JS_GetOwnPropertyNames(
                    ctx, &tab, &ntab, argv[0],
                    JS_GPN_STRING_MASK |
                        JS_GPN_ENUM_ONLY) == 0) {
                for (i = 0; i < ntab; i++) {
                    const char *name =
                        JS_AtomToCString(ctx, tab[i].atom);
                    JSValue v = JS_GetProperty(ctx, argv[0],
                                               tab[i].atom);
                    const char *val = JS_ToCString(ctx, v);
                    if (name && val)
                        sw_hdr_append(h, name, val);
                    if (name)
                        JS_FreeCString(ctx, name);
                    if (val)
                        JS_FreeCString(ctx, val);
                    JS_FreeValue(ctx, v);
                    JS_FreeAtom(ctx, tab[i].atom);
                }
                free(tab);
            }
        }
    }
    return sw_hdr_wrap(ctx, h);
}
static const JSCFunctionListEntry sw_hdr_proto[] = {
    JS_CFUNC_DEF("get", 1, sw_hdr_get),
    JS_CFUNC_DEF("has", 1, sw_hdr_has),
    JS_CFUNC_MAGIC_DEF("set", 2, sw_hdr_set_fn, 0),
    JS_CFUNC_MAGIC_DEF("append", 2, sw_hdr_set_fn, 1),
    JS_CFUNC_DEF("delete", 1, sw_hdr_del_fn),
    JS_CFUNC_DEF("forEach", 1, sw_hdr_foreach),
};

/* body consumer shared by Request/Response */
static JSValue sw_body_value(JSContext *ctx, int kind,
                             const char *data, int len)
{
    if (kind == 1) {
        JSValue v = JS_ParseJSON(ctx, data ? data : "",
                                 (size_t)len, "<json>");
        if (JS_IsException(v)) {
            JSValue e = JS_GetException(ctx);
            JS_FreeValue(ctx, e);
            return sw_promise_rejected(
                ctx, sw_type_error(ctx, "invalid JSON"));
        }
        return sw_promise_resolved(ctx, v);
    }
    if (kind == 2)
        return sw_promise_resolved(
            ctx, JS_NewArrayBufferCopy(
                     ctx, (const uint8_t *)(data ? data : ""),
                     (size_t)len));
    return sw_promise_resolved(
        ctx, JS_NewStringLen(ctx, data ? data : "",
                             (size_t)len));
}

/* ---- Request ---- */
static struct sw_req_obj *sw_req_self(JSValueConst v)
{
    return (struct sw_req_obj *)JS_GetOpaque(v, g_sw_req_class);
}
static JSValue sw_req_wrap(JSContext *ctx,
                           struct sw_req_obj *q)
{
    JSValue o = JS_NewObjectClass(ctx, g_sw_req_class);
    if (JS_IsException(o)) {
        if (q->hdrs)
            free(q->hdrs);
        if (q->body)
            free(q->body);
        free(q);
        return o;
    }
    JS_SetOpaque(o, q);
    return o;
}
static struct sw_req_obj *sw_req_clone_obj(
    struct sw_req_obj *q)
{
    struct sw_req_obj *n =
        (struct sw_req_obj *)calloc(1, sizeof *n);
    int i;
    if (!n)
        return 0;
    *n = *q;
    n->hdrs = sw_hdr_new();
    if (n->hdrs && q->hdrs)
        for (i = 0; i < q->hdrs->n; i++)
            sw_hdr_append(n->hdrs, q->hdrs->name[i],
                          q->hdrs->val[i]);
    n->body = 0;
    if (q->body) {
        n->body = (char *)malloc((size_t)q->blen + 1);
        if (n->body) {
            memcpy(n->body, q->body, (size_t)q->blen + 1);
        } else {
            n->blen = 0;
        }
    }
    n->disturbed = 0;
    return n;
}
/* parse init onto req obj; base_url resolves relative.
   Returns 0 ok, -1 error (exception set) */
static int sw_req_init(JSContext *ctx, struct sw_req_obj *q,
                       JSValueConst init, const char *base_url)
{
    JSValue v;
    (void)base_url;
    if (!JS_IsObject(init))
        return 0;
    v = JS_GetPropertyStr(ctx, init, "method");
    if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
        const char *ms = JS_ToCString(ctx, v);
        if (ms) {
            int i;
            sw_scopy(q->method, ms, (int)sizeof q->method);
            for (i = 0; q->method[i]; i++)
                if (q->method[i] >= 'a' &&
                    q->method[i] <= 'z')
                    q->method[i] =
                        (char)(q->method[i] - 32);
            JS_FreeCString(ctx, ms);
        }
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, init, "headers");
    if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
        JSValue hv = sw_hdr_ctor(ctx, JS_UNDEFINED, 1, &v);
        struct sw_headers *nh = sw_hdr_self(hv);
        if (nh) {
            if (q->hdrs)
                free(q->hdrs);
            q->hdrs = nh;
            JS_SetOpaque(hv, 0);
        }
        JS_FreeValue(ctx, hv);
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, init, "body");
    if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
        const char *bs = JS_ToCString(ctx, v);
        if (bs) {
            int len = sw_slen(bs);
            if (q->body)
                free(q->body);
            q->body = (char *)malloc((size_t)len + 1);
            if (q->body) {
                memcpy(q->body, bs, (size_t)len + 1);
                q->blen = len;
            }
            JS_FreeCString(ctx, bs);
            if (!sw_hdr_find(q->hdrs, "content-type") &&
                sw_hdr_find(q->hdrs, "content-type") < 0)
                sw_hdr_set(q->hdrs, "content-type",
                           "text/plain;charset=UTF-8");
        }
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, init, "mode");
    if (JS_IsString(v)) {
        const char *ms = JS_ToCString(ctx, v);
        if (ms) {
            sw_scopy(q->mode, ms, (int)sizeof q->mode);
            JS_FreeCString(ctx, ms);
        }
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, init, "credentials");
    if (JS_IsString(v)) {
        const char *ms = JS_ToCString(ctx, v);
        int c = ms ? wg_parse_cred(ms) : -1;
        if (c >= 0)
            q->cred = c;
        else
            q->cred = -1; /* invalid enum: fetch rejects */
        if (ms)
            JS_FreeCString(ctx, ms);
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, init, "redirect");
    if (JS_IsString(v)) {
        const char *ms = JS_ToCString(ctx, v);
        int c = ms ? wg_parse_redir(ms) : -1;
        q->redir = c; /* -1 invalid: fetch rejects */
        if (ms)
            JS_FreeCString(ctx, ms);
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, init, "referrerPolicy");
    if (JS_IsString(v)) {
        const char *ms = JS_ToCString(ctx, v);
        if (ms && ms[0]) {
            int pol = fm_policy_parse(ms);
            if (pol >= 0)
                q->fm_pol = pol;
        }
        if (ms)
            JS_FreeCString(ctx, ms);
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, init, "referrer");
    if (JS_IsString(v)) {
        const char *ms = JS_ToCString(ctx, v);
        if (ms && !ms[0])
            q->fm_no_ref = 1;
        else if (ms && strcmp(ms, "about:client")) {
            char base[SW_URL_MAX];
            JSValue glob = JS_GetGlobalObject(ctx);
            JSValue bv = JS_GetPropertyStr(ctx, glob,
                                          "__sw_base");
            const char *bs = JS_ToCString(ctx, bv);
            sw_scopy(base, bs ? bs : q->url,
                     (int)sizeof base);
            if (bs)
                JS_FreeCString(ctx, bs);
            JS_FreeValue(ctx, bv);
            JS_FreeValue(ctx, glob);
            sw_host_resolve(base, ms, q->fm_init,
                            SW_URL_MAX);
            q->fm_no_ref = 0;
        }
        if (ms)
            JS_FreeCString(ctx, ms);
    }
    JS_FreeValue(ctx, v);
    return 0;
}
static JSValue sw_req_ctor(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv)
{
    struct sw_req_obj *q, *src;
    (void)t;
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "Request requires URL");
    src = sw_req_self(argv[0]);
    if (src) {
        q = sw_req_clone_obj(src);
        if (!q)
            return JS_ThrowOutOfMemory(ctx);
    } else {
        const char *u = JS_ToCString(ctx, argv[0]);
        q = (struct sw_req_obj *)calloc(1, sizeof *q);
        if (!q) {
            if (u)
                JS_FreeCString(ctx, u);
            return JS_ThrowOutOfMemory(ctx);
        }
        q->hdrs = sw_hdr_new();
        sw_scopy(q->method, "GET", (int)sizeof q->method);
        sw_scopy(q->mode, "cors", (int)sizeof q->mode);
        q->fm_pol = FM_POL_DEFAULT;
        if (u) {
            /* resolve against worker script URL if the
               realm recorded one in a global */
            JSValue glob = JS_GetGlobalObject(ctx);
            JSValue bv = JS_GetPropertyStr(ctx, glob,
                                          "__sw_base");
            const char *base = JS_ToCString(ctx, bv);
            if (!base ||
                sw_host_resolve(base, u, q->url,
                                SW_URL_MAX) != 0)
                sw_scopy(q->url, u, SW_URL_MAX);
            if (base)
                JS_FreeCString(ctx, base);
            JS_FreeValue(ctx, bv);
            JS_FreeValue(ctx, glob);
            JS_FreeCString(ctx, u);
        }
    }
    if (argc >= 2)
        sw_req_init(ctx, q, argv[1], q->url);
    return sw_req_wrap(ctx, q);
}
static JSValue sw_req_url_get(JSContext *ctx, JSValueConst t)
{
    struct sw_req_obj *q = sw_req_self(t);
    return JS_NewString(ctx, q ? q->url : "");
}
static JSValue sw_req_method_get(JSContext *ctx,
                                 JSValueConst t)
{
    struct sw_req_obj *q = sw_req_self(t);
    return JS_NewString(ctx, q ? q->method : "GET");
}
static JSValue sw_req_mode_get(JSContext *ctx, JSValueConst t)
{
    struct sw_req_obj *q = sw_req_self(t);
    return JS_NewString(ctx, q ? q->mode : "cors");
}
static JSValue sw_req_cred_get(JSContext *ctx, JSValueConst t)
{
    struct sw_req_obj *q = sw_req_self(t);
    return JS_NewString(ctx, q && q->cred >= 0
                                 ? wg_cred_name(q->cred)
                                 : "same-origin");
}
static JSValue sw_req_redir_get(JSContext *ctx,
                                JSValueConst t)
{
    struct sw_req_obj *q = sw_req_self(t);
    return JS_NewString(ctx, q && q->redir >= 0
                                 ? wg_redir_name(q->redir)
                                 : "follow");
}
static JSValue sw_req_dest_get(JSContext *ctx, JSValueConst t)
{
    struct sw_req_obj *q = sw_req_self(t);
    return JS_NewString(ctx, q ? q->dest : "");
}
static JSValue sw_req_headers_get(JSContext *ctx,
                                  JSValueConst t)
{
    struct sw_req_obj *q = sw_req_self(t);
    struct sw_headers *h = sw_hdr_new();
    int i;
    if (h && q && q->hdrs)
        for (i = 0; i < q->hdrs->n; i++)
            sw_hdr_append(h, q->hdrs->name[i],
                          q->hdrs->val[i]);
    return sw_hdr_wrap(ctx, h);
}
static JSValue sw_req_bodyused_get(JSContext *ctx,
                                   JSValueConst t)
{
    struct sw_req_obj *q = sw_req_self(t);
    return JS_NewBool(ctx, q ? q->disturbed : 0);
}
static JSValue sw_req_consume(JSContext *ctx, JSValueConst t,
                              int argc, JSValueConst *argv,
                              int magic)
{
    struct sw_req_obj *q = sw_req_self(t);
    (void)argc;
    (void)argv;
    if (!q || q->disturbed)
        return sw_promise_rejected(
            ctx, sw_type_error(ctx, "body already used"));
    q->disturbed = 1;
    return sw_body_value(ctx, magic, q->body, q->blen);
}
static JSValue sw_req_clone(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    struct sw_req_obj *q = sw_req_self(t), *n;
    (void)argc;
    (void)argv;
    if (!q || q->disturbed)
        return JS_ThrowTypeError(ctx, "disturbed body");
    n = sw_req_clone_obj(q);
    if (!n)
        return JS_ThrowOutOfMemory(ctx);
    return sw_req_wrap(ctx, n);
}
static const JSCFunctionListEntry sw_req_proto[] = {
    JS_CGETSET_DEF("url", sw_req_url_get, 0),
    JS_CGETSET_DEF("method", sw_req_method_get, 0),
    JS_CGETSET_DEF("mode", sw_req_mode_get, 0),
    JS_CGETSET_DEF("credentials", sw_req_cred_get, 0),
    JS_CGETSET_DEF("redirect", sw_req_redir_get, 0),
    JS_CGETSET_DEF("destination", sw_req_dest_get, 0),
    JS_CGETSET_DEF("headers", sw_req_headers_get, 0),
    JS_CGETSET_DEF("bodyUsed", sw_req_bodyused_get, 0),
    JS_CFUNC_MAGIC_DEF("text", 0, sw_req_consume, 0),
    JS_CFUNC_MAGIC_DEF("json", 0, sw_req_consume, 1),
    JS_CFUNC_MAGIC_DEF("arrayBuffer", 0, sw_req_consume, 2),
    JS_CFUNC_DEF("clone", 0, sw_req_clone),
};

/* ---- Response ---- */
static struct sw_resp_obj *sw_resp_self(JSValueConst v)
{
    return (struct sw_resp_obj *)JS_GetOpaque(v,
                                             g_sw_resp_class);
}
static JSValue sw_resp_wrap(JSContext *ctx,
                            struct sw_resp_obj *r)
{
    JSValue o = JS_NewObjectClass(ctx, g_sw_resp_class);
    if (JS_IsException(o)) {
        if (r->hdrs)
            free(r->hdrs);
        if (r->body)
            free(r->body);
        free(r);
        return o;
    }
    JS_SetOpaque(o, r);
    return o;
}
static struct sw_resp_obj *sw_resp_clone_obj(
    struct sw_resp_obj *r)
{
    struct sw_resp_obj *n =
        (struct sw_resp_obj *)calloc(1, sizeof *n);
    int i;
    if (!n)
        return 0;
    *n = *r;
    n->hdrs = sw_hdr_new();
    if (n->hdrs && r->hdrs)
        for (i = 0; i < r->hdrs->n; i++)
            sw_hdr_append(n->hdrs, r->hdrs->name[i],
                          r->hdrs->val[i]);
    n->body = 0;
    if (r->body) {
        n->body = (char *)malloc((size_t)r->blen + 1);
        if (n->body)
            memcpy(n->body, r->body, (size_t)r->blen + 1);
        else
            n->blen = 0;
    }
    n->disturbed = 0;
    return n;
}
static JSValue sw_resp_ctor(JSContext *ctx, JSValueConst t,
                            int argc, JSValueConst *argv)
{
    struct sw_resp_obj *r =
        (struct sw_resp_obj *)calloc(1, sizeof *r);
    (void)t;
    if (!r)
        return JS_ThrowOutOfMemory(ctx);
    r->status = 200;
    r->hdrs = sw_hdr_new();
    if (argc >= 1 && !JS_IsNull(argv[0]) &&
        !JS_IsUndefined(argv[0])) {
        const char *bs = JS_ToCString(ctx, argv[0]);
        if (bs) {
            int len = sw_slen(bs);
            r->body = (char *)malloc((size_t)len + 1);
            if (r->body) {
                memcpy(r->body, bs, (size_t)len + 1);
                r->blen = len;
            }
            JS_FreeCString(ctx, bs);
            sw_hdr_set(r->hdrs, "content-type",
                       "text/plain;charset=UTF-8");
        }
    }
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[1], "status");
        if (!JS_IsUndefined(v)) {
            int st = 200;
            JS_ToInt32(ctx, &st, v);
            r->status = st;
        }
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "statusText");
        if (JS_IsString(v)) {
            const char *s = JS_ToCString(ctx, v);
            if (s) {
                sw_scopy(r->status_text, s,
                         (int)sizeof r->status_text);
                JS_FreeCString(ctx, s);
            }
        }
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "headers");
        if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
            JSValue hv = sw_hdr_ctor(ctx, JS_UNDEFINED, 1, &v);
            struct sw_headers *nh = sw_hdr_self(hv);
            if (nh) {
                /* init headers replace defaults, but keep
                   a body content-type when init has none */
                int had_ct =
                    sw_hdr_find(r->hdrs, "content-type") >= 0;
                if (r->hdrs)
                    free(r->hdrs);
                r->hdrs = nh;
                JS_SetOpaque(hv, 0);
                if (had_ct &&
                    sw_hdr_find(r->hdrs, "content-type") < 0)
                    sw_hdr_set(r->hdrs, "content-type",
                               "text/plain;charset=UTF-8");
            }
            JS_FreeValue(ctx, hv);
        }
        JS_FreeValue(ctx, v);
    }
    if ((r->status == 204 || r->status == 205 ||
         r->status == 304) &&
        r->blen > 0) {
        free(r->body);
        r->body = 0;
        r->blen = 0;
    }
    return sw_resp_wrap(ctx, r);
}
static JSValue sw_resp_status_get(JSContext *ctx,
                                  JSValueConst t)
{
    struct sw_resp_obj *r = sw_resp_self(t);
    /* WGATE-S1: opaque responses read status 0 */
    return JS_NewInt32(ctx,
                       r && !r->wg_opaque ? r->status : 0);
}
static JSValue sw_resp_ok_get(JSContext *ctx, JSValueConst t)
{
    struct sw_resp_obj *r = sw_resp_self(t);
    return JS_NewBool(ctx, r && !r->wg_opaque &&
                               r->status >= 200 &&
                               r->status < 300);
}
static JSValue sw_resp_url_get(JSContext *ctx, JSValueConst t)
{
    struct sw_resp_obj *r = sw_resp_self(t);
    return JS_NewString(ctx,
                        r && !r->wg_opaque ? r->url : "");
}
static JSValue sw_resp_type_get(JSContext *ctx, JSValueConst t)
{
    struct sw_resp_obj *r = sw_resp_self(t);
    return JS_NewString(ctx, !r ? "default"
                             : r->wg_opaqueredir
                                   ? "opaqueredirect"
                             : r->wg_opaque ? "opaque"
                             : r->wg_xo ? "cors"
                                        : "basic");
}
static JSValue sw_resp_redirected_get(JSContext *ctx,
                                      JSValueConst t)
{
    struct sw_resp_obj *r = sw_resp_self(t);
    /* WGATE-S6: an opaque filtered response has an
       empty URL list - redirected reads false */
    return JS_NewBool(ctx, r && !r->wg_opaque &&
                               r->wg_redirected);
}
static JSValue sw_resp_statustext_get(JSContext *ctx,
                                      JSValueConst t)
{
    struct sw_resp_obj *r = sw_resp_self(t);
    /* WGATE-S6: opaque status message is "" */
    return JS_NewString(ctx,
                        r && !r->wg_opaque
                            ? r->status_text
                            : "");
}
static JSValue sw_resp_headers_get(JSContext *ctx,
                                   JSValueConst t)
{
    struct sw_resp_obj *r = sw_resp_self(t);
    struct sw_headers *h = sw_hdr_new();
    int i;
    if (h && r && r->hdrs && (r->wg_xo || r->wg_opaque)) {
        /* WGATE-S1: script-visible set only
           (safelisted + Expose-Headers; opaque none).
           The raw block stays in r->hdrs for
           respondWith / Cache serialization. */
        static char raw[4096], vis[4096];
        int rl = sw_hdr_serialize(r->hdrs, raw,
                                  (int)sizeof raw);
        int vl;
        if (rl < 0)
            rl = 0;
        vl = wg_filter_headers(raw, rl, r->wg_xo,
                               r->wg_cred, r->wg_opaque,
                               vis, (int)sizeof vis);
        sw_hdr_parse(h, vis, vl);
        return sw_hdr_wrap(ctx, h);
    }
    if (h && r && r->hdrs)
        for (i = 0; i < r->hdrs->n; i++)
            sw_hdr_append(h, r->hdrs->name[i],
                          r->hdrs->val[i]);
    return sw_hdr_wrap(ctx, h);
}
static JSValue sw_resp_bodyused_get(JSContext *ctx,
                                    JSValueConst t)
{
    struct sw_resp_obj *r = sw_resp_self(t);
    return JS_NewBool(ctx, r ? r->disturbed : 0);
}
static JSValue sw_resp_consume(JSContext *ctx, JSValueConst t,
                               int argc, JSValueConst *argv,
                               int magic)
{
    struct sw_resp_obj *r = sw_resp_self(t);
    (void)argc;
    (void)argv;
    if (!r || r->disturbed)
        return sw_promise_rejected(
            ctx, sw_type_error(ctx, "body already used"));
    r->disturbed = 1;
    /* WGATE-S1: an opaque body reads empty */
    return sw_body_value(ctx, magic,
                         r->wg_opaque ? "" : r->body,
                         r->wg_opaque ? 0 : r->blen);
}
static JSValue sw_resp_clone(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv)
{
    struct sw_resp_obj *r = sw_resp_self(t), *n;
    (void)argc;
    (void)argv;
    if (!r || r->disturbed)
        return JS_ThrowTypeError(ctx, "disturbed body");
    n = sw_resp_clone_obj(r);
    if (!n)
        return JS_ThrowOutOfMemory(ctx);
    return sw_resp_wrap(ctx, n);
}
static const JSCFunctionListEntry sw_resp_proto[] = {
    JS_CGETSET_DEF("status", sw_resp_status_get, 0),
    JS_CGETSET_DEF("ok", sw_resp_ok_get, 0),
    JS_CGETSET_DEF("url", sw_resp_url_get, 0),
    JS_CGETSET_DEF("type", sw_resp_type_get, 0),
    JS_CGETSET_DEF("statusText", sw_resp_statustext_get, 0),
    JS_CGETSET_DEF("redirected", sw_resp_redirected_get, 0),
    JS_CGETSET_DEF("headers", sw_resp_headers_get, 0),
    JS_CGETSET_DEF("bodyUsed", sw_resp_bodyused_get, 0),
    JS_CFUNC_MAGIC_DEF("text", 0, sw_resp_consume, 0),
    JS_CFUNC_MAGIC_DEF("json", 0, sw_resp_consume, 1),
    JS_CFUNC_MAGIC_DEF("arrayBuffer", 0, sw_resp_consume, 2),
    JS_CFUNC_DEF("clone", 0, sw_resp_clone),
};

/* ---------- cache engine (C API, both realms) ---------- */
static void sw_url_no_frag(const char *url, char *out, int cap)
{
    int i = 0;
    while (url[i] && url[i] != '#' && i < cap - 1) {
        out[i] = url[i];
        i++;
    }
    out[i] = 0;
}
static int sw_url_eq_search(const char *a, const char *b,
                            int ignore_search)
{
    if (!ignore_search)
        return sw_eq(a, b);
    {
        int i = 0;
        while (a[i] && b[i] && a[i] != '?' && b[i] != '?') {
            if (a[i] != b[i])
                return 0;
            i++;
        }
        return (a[i] == 0 || a[i] == '?') &&
               (b[i] == 0 || b[i] == '?');
    }
}
static int sw_cache_find(const char *origin, const char *name)
{
    int i;
    for (i = 0; i < SW_MAX_CACHES; i++)
        if (g_caches[i].used &&
            sw_eq(g_caches[i].origin, origin) &&
            sw_eq(g_caches[i].name, name))
            return i;
    return -1;
}
int sw_cache_open_c(const char *origin, const char *name)
{
    int i = sw_cache_find(origin, name);
    if (i >= 0)
        return i;
    for (i = 0; i < SW_MAX_CACHES; i++)
        if (!g_caches[i].used)
            break;
    if (i >= SW_MAX_CACHES)
        return -1;
    g_caches[i].used = 1;
    sw_scopy(g_caches[i].origin, origin, 320);
    sw_scopy(g_caches[i].name, name, 128);
    g_caches[i].seq = g_cache_seq++;
    if (sw_cache_ser_len(i) < 0) {
        g_caches[i].used = 0;
        return -1;
    }
    sw_persist_caches();
    return i;
}
int sw_cache_has_c(const char *origin, const char *name)
{
    return sw_cache_find(origin, name) >= 0;
}
static void sw_entry_clear(int i)
{
    if (g_entries[i].hdrs)
        free(g_entries[i].hdrs);
    if (g_entries[i].body)
        free(g_entries[i].body);
    memset(&g_entries[i], 0, sizeof g_entries[i]);
}
int sw_cache_delete_c(const char *origin, const char *name)
{
    int ci = sw_cache_find(origin, name), i;
    if (ci < 0)
        return 0;
    for (i = 0; i < SW_MAX_ENTRIES; i++)
        if (g_entries[i].used && g_entries[i].cache == ci)
            sw_entry_clear(i);
    g_caches[ci].used = 0;
    sw_persist_caches();
    return 1;
}
int sw_cache_names_c(const char *origin, char names[][128],
                     int max)
{
    int order[SW_MAX_CACHES], no = 0, i, j, n = 0;
    for (i = 0; i < SW_MAX_CACHES; i++)
        if (g_caches[i].used &&
            sw_eq(g_caches[i].origin, origin))
            order[no++] = i;
    for (i = 0; i < no; i++)
        for (j = i + 1; j < no; j++)
            if (g_caches[order[j]].seq <
                g_caches[order[i]].seq) {
                int t = order[i];
                order[i] = order[j];
                order[j] = t;
            }
    for (i = 0; i < no && n < max; i++)
        sw_scopy(names[n++], g_caches[order[i]].name, 128);
    return n;
}
static int sw_entry_find(int ci, const char *url,
                         int ignore_search)
{
    int i, best = -1;
    for (i = 0; i < SW_MAX_ENTRIES; i++) {
        if (!g_entries[i].used || g_entries[i].cache != ci)
            continue;
        if (sw_url_eq_search(g_entries[i].url, url,
                             ignore_search)) {
            if (best < 0 ||
                g_entries[i].seq < g_entries[best].seq)
                best = i;
        }
    }
    return best;
}
/* match in one cache (ci>=0) or all origin caches in
   creation order (ci=-1). Outs are malloc copies. */
int sw_cache_match_c(int ci, const char *origin,
                     const char *url, int ignore_search,
                     int *status, char **hdrs, int *hlen,
                     char **body, int *blen,
                     char *matched_url, int mcap,
                     int *opaque_out)
{
    char clean[SW_URL_MAX];
    int ei = -1;
    sw_url_no_frag(url, clean, SW_URL_MAX);
    if (ci >= 0) {
        ei = sw_entry_find(ci, clean, ignore_search);
    } else {
        int order[SW_MAX_CACHES], no = 0, i, j;
        for (i = 0; i < SW_MAX_CACHES; i++)
            if (g_caches[i].used &&
                sw_eq(g_caches[i].origin, origin))
                order[no++] = i;
        for (i = 0; i < no; i++)
            for (j = i + 1; j < no; j++)
                if (g_caches[order[j]].seq <
                    g_caches[order[i]].seq) {
                    int t = order[i];
                    order[i] = order[j];
                    order[j] = t;
                }
        for (i = 0; i < no && ei < 0; i++)
            ei = sw_entry_find(order[i], clean, ignore_search);
    }
    if (ei < 0)
        return 0;
    {
        struct sw_entry *e = &g_entries[ei];
        *status = e->status;
        if (opaque_out)
            *opaque_out = e->opaque;
        *hlen = e->hlen;
        *blen = e->blen;
        *hdrs = (char *)malloc((size_t)e->hlen + 1);
        *body = (char *)malloc((size_t)e->blen + 1);
        if (!*hdrs || !*body) {
            if (*hdrs)
                free(*hdrs);
            if (*body)
                free(*body);
            *hdrs = 0;
            *body = 0;
            return 0;
        }
        memcpy(*hdrs, e->hdrs ? e->hdrs : "",
               (size_t)e->hlen + 1);
        memcpy(*body, e->body ? e->body : "",
               (size_t)e->blen + 1);
        if (matched_url && mcap > 0)
            sw_scopy(matched_url, e->url, mcap);
    }
    return 1;
}
int sw_cache_put_c(int ci, const char *url, int status,
                   const char *hdrs, int hlen,
                   const char *body, int blen, int opaque)
{
    char clean[SW_URL_MAX];
    int ei, is_new = 0;
    struct sw_entry saved;
    sw_url_no_frag(url, clean, SW_URL_MAX);
    ei = sw_entry_find(ci, clean, 0);
    if (ei < 0) {
        int i;
        for (i = 0; i < SW_MAX_ENTRIES; i++)
            if (!g_entries[i].used)
                break;
        if (i >= SW_MAX_ENTRIES)
            return -2;
        ei = i;
        is_new = 1;
        memset(&g_entries[ei], 0, sizeof g_entries[ei]);
        g_entries[ei].seq = g_entry_seq++;
    }
    saved = g_entries[ei];
    g_entries[ei].used = 1;
    g_entries[ei].cache = ci;
    sw_scopy(g_entries[ei].url, clean, SW_URL_MAX);
    g_entries[ei].status = status;
    g_entries[ei].opaque = opaque ? 1 : 0;
    g_entries[ei].hdrs = (char *)malloc((size_t)hlen + 1);
    g_entries[ei].body = (char *)malloc((size_t)blen + 1);
    if (!g_entries[ei].hdrs || !g_entries[ei].body) {
        if (g_entries[ei].hdrs)
            free(g_entries[ei].hdrs);
        if (g_entries[ei].body)
            free(g_entries[ei].body);
        g_entries[ei] = saved;
        return -2;
    }
    memcpy(g_entries[ei].hdrs, hdrs ? hdrs : "",
           (size_t)hlen);
    g_entries[ei].hdrs[hlen] = 0;
    g_entries[ei].hlen = hlen;
    memcpy(g_entries[ei].body, body ? body : "",
           (size_t)blen);
    g_entries[ei].body[blen] = 0;
    g_entries[ei].blen = blen;
    if (sw_cache_ser_len(ci) < 0) {
        /* over quota: roll back, change nothing */
        free(g_entries[ei].hdrs);
        free(g_entries[ei].body);
        g_entries[ei] = saved;
        if (is_new)
            g_entries[ei].used = 0;
        sw_host_marker("cache put over quota");
        return -1;
    }
    if (!is_new) {
        if (saved.hdrs)
            free(saved.hdrs);
        if (saved.body)
            free(saved.body);
    }
    sw_persist_caches();
    return 0;
}
int sw_cache_add_c(int ci, const char *url,
                   const char *csp_realm_url,
                   int mode, int cred, int redir,
                   const char *hdrtext,
                   const char *req_body, int req_blen,
                   const char *ctype)
{
    int status = -1, hlen = 0, blen = 0, rc;
    int opaque = 0, opaqueredir = 0;
    static char hdrs[4096];
    static char wire_hdrs[2048];
    char ctype_buf[160];
    char *body = 0;
    char final_url[SW_URL_MAX];
    char worker_url[SW_URL_MAX];
    /* WGATE-S1/S8/S10: Cache add/addAll fetch
       through the gate (CSP connect-src + CORS +
       PNA + Origin) with the Request's own mode /
       credentials / redirect / headers / body
       (string args keep the cors / same-origin /
       follow defaults and no headers/body), so a
       no-cors Request stores an opaque response
       like put() can and a custom header owes its
       preflight like fetch() would. The cache
       origin is the realm origin for page and SW
       callers. Method stays GET-only at the
       callers (the Cache spec rule: a non-GET
       Request rejects before any fetch), so a
       body rides only when the realm's Request
       carries one on a GET. */
    /* WGATE-S11: Cache storage is http(s)-only
       (the Cache spec put rule): a data:/blob:/
       other-scheme add rejects before any fetch,
       even though fetch() itself can read data:/
       blob: behind connect-src */
    if (!wg_is_http_url(url))
        return -2;
    snprintf(worker_url, sizeof worker_url, "%s/",
             ci >= 0 && ci < SW_MAX_CACHES &&
                     g_caches[ci].used
                 ? g_caches[ci].origin
                 : "");
    /* Normalize the author block: a Content-Type
       line moves into ctype (an explicit ctype
       argument wins) so the builder never emits
       it twice; a body with no Content-Type at
       all defaults to text/plain (the string-body
       fetch rule). Forbidden names are stripped
       downstream in wg_fetch. */
    wire_hdrs[0] = 0;
    ctype_buf[0] = 0;
    if (ctype && ctype[0])
        sw_scopy(ctype_buf, ctype,
                 (int)sizeof ctype_buf);
    if (hdrtext) {
        const char *p = hdrtext;
        int o = 0;
        while (*p) {
            const char *eol = strchr(p, '\n');
            int ll = eol ? (int)(eol - p) : sw_slen(p);
            int tl = ll;
            while (tl > 0 && p[tl - 1] == '\r')
                tl--;
            if (tl > 13 &&
                sw_eq_ci_n(p, "content-type:", 13)) {
                if (!ctype_buf[0]) {
                    int vs = 13, vn;
                    while (vs < tl &&
                           (p[vs] == ' ' ||
                            p[vs] == '\t'))
                        vs++;
                    vn = tl - vs;
                    if (vn >= (int)sizeof ctype_buf)
                        vn = (int)sizeof ctype_buf - 1;
                    memcpy(ctype_buf, p + vs,
                           (size_t)vn);
                    ctype_buf[vn] = 0;
                }
            } else if (o + ll + 2 <
                       (int)sizeof wire_hdrs) {
                memcpy(wire_hdrs + o, p, (size_t)tl);
                o += tl;
                wire_hdrs[o++] = '\r';
                wire_hdrs[o++] = '\n';
                wire_hdrs[o] = 0;
            }
            if (!eol)
                break;
            p = eol + 1;
        }
    }
    if (req_body && req_blen > 0 && !ctype_buf[0])
        sw_scopy(ctype_buf, "text/plain;charset=UTF-8",
                 (int)sizeof ctype_buf);
    {
        struct wg_req rq;
        struct wg_out gout;
        memset(&rq, 0, sizeof rq);
        rq.worker_url = worker_url;
        rq.csp_realm_url = csp_realm_url;
        rq.url = url;
        rq.method = "GET";
        rq.hdrtext = wire_hdrs[0] ? wire_hdrs : 0;
        rq.body = req_body;
        rq.blen = req_blen;
        rq.ctype = ctype_buf[0] ? ctype_buf : 0;
        rq.mode = mode;
        rq.cred = cred;
        rq.redir = redir;
        rq.fm_init = g_page_url[0] ? g_page_url : 0;
        rq.fm_pol = FM_POL_DEFAULT;
        rq.fm_mode = wg_mode_name(mode);
        rq.fm_dest = "empty";
        rc = wg_fetch(&rq, hdrs, (int)sizeof hdrs, &gout);
        if (rc == 0) {
            status = gout.status;
            hlen = gout.hlen;
            body = gout.body;
            blen = gout.blen;
            opaque = gout.opaque && !gout.opaqueredir;
            opaqueredir = gout.opaqueredir;
            sw_scopy(final_url, gout.final_url,
                     SW_URL_MAX);
        }
    }
    /* WGATE-S8: an opaqueredirect is never cacheable
       (the put() rule); an opaque response is stored
       whatever its raw status (masked on read);
       anything else must be 2xx */
    if (rc != 0 || opaqueredir ||
        (!opaque && (status < 200 || status >= 300))) {
        if (body)
            free(body);
        return -2;
    }
    rc = sw_cache_put_c(ci, url, status, hdrs, hlen,
                        body ? body : "", blen, opaque);
    if (body)
        free(body);
    return rc;
}
int sw_cache_delete_entry_c(int ci, const char *url,
                            int ignore_search)
{
    char clean[SW_URL_MAX];
    int ei;
    sw_url_no_frag(url, clean, SW_URL_MAX);
    ei = sw_entry_find(ci, clean, ignore_search);
    if (ei < 0)
        return 0;
    sw_entry_clear(ei);
    sw_persist_caches();
    return 1;
}
int sw_cache_keys_c(int ci, char urls[][SW_URL_MAX], int max)
{
    int order[SW_MAX_ENTRIES], no = 0, i, j, n = 0;
    for (i = 0; i < SW_MAX_ENTRIES; i++)
        if (g_entries[i].used && g_entries[i].cache == ci)
            order[no++] = i;
    for (i = 0; i < no; i++)
        for (j = i + 1; j < no; j++)
            if (g_entries[order[j]].seq <
                g_entries[order[i]].seq) {
                int t = order[i];
                order[i] = order[j];
                order[j] = t;
            }
    for (i = 0; i < no && n < max; i++)
        sw_scopy(urls[n++], g_entries[order[i]].url,
                 SW_URL_MAX);
    return n;
}

/* ---------- worker realm: caches JS surface ---------- */
static struct sw_cache_obj *sw_cache_self(JSValueConst v)
{
    return (struct sw_cache_obj *)JS_GetOpaque(
        v, g_sw_cache_class);
}
static char *sw_caches_origin(JSValueConst v)
{
    return (char *)JS_GetOpaque(v, g_sw_caches_class);
}
static JSValue sw_cache_wrap(JSContext *ctx, int ci,
                             const char *origin)
{
    struct sw_cache_obj *o =
        (struct sw_cache_obj *)calloc(1, sizeof *o);
    JSValue v;
    if (!o)
        return JS_ThrowOutOfMemory(ctx);
    o->cache = ci;
    sw_scopy(o->origin, origin, 320);
    v = JS_NewObjectClass(ctx, g_sw_cache_class);
    if (JS_IsException(v)) {
        free(o);
        return v;
    }
    JS_SetOpaque(v, o);
    return v;
}
static JSValue sw_caches_wrap(JSContext *ctx,
                              const char *origin)
{
    char *o = (char *)malloc(320);
    JSValue v;
    if (!o)
        return JS_ThrowOutOfMemory(ctx);
    sw_scopy(o, origin, 320);
    v = JS_NewObjectClass(ctx, g_sw_caches_class);
    if (JS_IsException(v)) {
        free(o);
        return v;
    }
    JS_SetOpaque(v, o);
    return v;
}
/* request arg (string | Request) -> url + method.
   Resolves strings against the realm base. */
static int sw_arg_url(JSContext *ctx, JSValueConst arg,
                      char *url, int cap, char *method,
                      int mcap)
{
    struct sw_req_obj *q = sw_req_self(arg);
    if (q) {
        sw_scopy(url, q->url, cap);
        if (method)
            sw_scopy(method, q->method, mcap);
        return 0;
    }
    {
        const char *u = JS_ToCString(ctx, arg);
        JSValue glob, bv;
        const char *base;
        int rc = -1;
        if (!u)
            return -1;
        glob = JS_GetGlobalObject(ctx);
        bv = JS_GetPropertyStr(ctx, glob, "__sw_base");
        base = JS_ToCString(ctx, bv);
        if (base &&
            sw_host_resolve(base, u, url, cap) == 0)
            rc = 0;
        else if (sw_starts(u, "http://") ||
                 sw_starts(u, "https://")) {
            sw_scopy(url, u, cap);
            rc = 0;
        }
        if (base)
            JS_FreeCString(ctx, base);
        JS_FreeValue(ctx, bv);
        JS_FreeValue(ctx, glob);
        JS_FreeCString(ctx, u);
        if (method)
            sw_scopy(method, "GET", mcap);
        return rc;
    }
}
/* WGATE-S8/S10: fetch options carried by a Cache
   add/addAll argument - a Request contributes its
   mode/credentials/redirect/method/headers/body,
   a string the fetch defaults. hdrtext receives
   the serialized author headers (the Request's
   own Headers object is not mutated); body/blen
   point into the Request, valid for the call.
   Returns 0 ok, -1 invalid enum, headers too
   large, or a disturbed body. */
static int sw_arg_fetch_opts(JSContext *ctx,
                             JSValueConst arg,
                             int *mode, int *cred,
                             int *redir, char *method,
                             int mcap, char *hdrtext,
                             int hcap, const char **body,
                             int *blen)
{
    struct sw_req_obj *q = sw_req_self(arg);
    (void)ctx;
    *mode = WG_MODE_CORS;
    *cred = WG_CRED_SAMEORIGIN;
    *redir = WG_REDIR_FOLLOW;
    if (method)
        sw_scopy(method, "GET", mcap);
    if (hdrtext && hcap > 0)
        hdrtext[0] = 0;
    *body = 0;
    *blen = 0;
    if (!q)
        return 0;
    *mode = wg_parse_mode(q->mode);
    *cred = q->cred;
    *redir = q->redir;
    if (method)
        sw_scopy(method, q->method, mcap);
    if (*mode < 0 || *cred < 0 || *redir < 0)
        return -1;
    if (q->disturbed && q->body)
        return -1;
    if (q->hdrs && hdrtext &&
        sw_hdr_serialize(q->hdrs, hdrtext, hcap) < 0)
        return -1;
    if (q->body && q->blen > 0) {
        *body = q->body;
        *blen = q->blen;
        /* the caller marks disturbed once the GET
           rule passes and the fetch actually runs */
    }
    return 0;
}
static int sw_arg_ignore_search(JSContext *ctx, int argc,
                                JSValueConst *argv, int idx)
{
    JSValue v;
    int r = 0;
    if (idx >= argc || !JS_IsObject(argv[idx]))
        return 0;
    v = JS_GetPropertyStr(ctx, argv[idx], "ignoreSearch");
    r = JS_ToBool(ctx, v) == 1;
    JS_FreeValue(ctx, v);
    return r;
}
static JSValue sw_resp_from_parts(JSContext *ctx, int status,
                                  const char *hdrs, int hlen,
                                  const char *body, int blen,
                                  const char *url)
{
    struct sw_resp_obj *r =
        (struct sw_resp_obj *)calloc(1, sizeof *r);
    if (!r)
        return JS_ThrowOutOfMemory(ctx);
    r->status = status;
    r->hdrs = sw_hdr_new();
    if (r->hdrs)
        sw_hdr_parse(r->hdrs, hdrs ? hdrs : "", hlen);
    r->body = (char *)malloc((size_t)blen + 1);
    if (r->body) {
        memcpy(r->body, body ? body : "", (size_t)blen);
        r->body[blen] = 0;
        r->blen = blen;
    }
    sw_scopy(r->url, url ? url : "", SW_URL_MAX);
    return sw_resp_wrap(ctx, r);
}
static JSValue sw_cache_match_fn(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    struct sw_cache_obj *o = sw_cache_self(t);
    char url[SW_URL_MAX], murl[SW_URL_MAX];
    int status, hlen, blen, opaque = 0;
    char *hdrs = 0, *body = 0;
    if (!o || argc < 1 ||
        sw_arg_url(ctx, argv[0], url, SW_URL_MAX, 0, 0) != 0)
        return sw_promise_rejected(
            ctx, sw_type_error(ctx, "bad request"));
    if (!sw_cache_match_c(o->cache, o->origin, url,
                          sw_arg_ignore_search(ctx, argc,
                                               argv, 1),
                          &status, &hdrs, &hlen, &body,
                          &blen, murl, SW_URL_MAX, &opaque))
        return sw_promise_resolved(ctx, JS_UNDEFINED);
    {
        JSValue r = sw_resp_from_parts(ctx, status, hdrs,
                                       hlen, body, blen,
                                       murl);
        struct sw_resp_obj *ro = sw_resp_self(r);
        if (ro)
            ro->wg_opaque = opaque;
        free(hdrs);
        free(body);
        return sw_promise_resolved(ctx, r);
    }
}
static JSValue sw_cache_matchall_fn(JSContext *ctx,
                                    JSValueConst t, int argc,
                                    JSValueConst *argv)
{
    struct sw_cache_obj *o = sw_cache_self(t);
    JSValue arr = JS_NewArray(ctx);
    static char urls[SW_MAX_ENTRIES][SW_URL_MAX];
    int n, i, out = 0;
    char want[SW_URL_MAX];
    int have_want = 0, ignore = 0;
    if (!o)
        return sw_promise_resolved(ctx, arr);
    if (argc >= 1 && !JS_IsUndefined(argv[0])) {
        if (sw_arg_url(ctx, argv[0], want, SW_URL_MAX, 0,
                       0) == 0)
            have_want = 1;
        ignore = sw_arg_ignore_search(ctx, argc, argv, 1);
    }
    n = sw_cache_keys_c(o->cache, urls, SW_MAX_ENTRIES);
    for (i = 0; i < n; i++) {
        int status, hlen, blen, opaque = 0;
        char *hdrs = 0, *body = 0;
        char murl[SW_URL_MAX];
        JSValue rv;
        struct sw_resp_obj *ro;
        if (have_want &&
            !sw_url_eq_search(urls[i], want, ignore))
            continue;
        if (!sw_cache_match_c(o->cache, o->origin, urls[i],
                              0, &status, &hdrs, &hlen,
                              &body, &blen, murl,
                              SW_URL_MAX, &opaque))
            continue;
        rv = sw_resp_from_parts(ctx, status, hdrs, hlen,
                                body, blen, murl);
        ro = sw_resp_self(rv);
        if (ro)
            ro->wg_opaque = opaque;
        JS_SetPropertyUint32(ctx, arr, (uint32_t)out++,
                             rv);
        free(hdrs);
        free(body);
    }
    return sw_promise_resolved(ctx, arr);
}
static JSValue sw_cache_put_fn(JSContext *ctx, JSValueConst t,
                               int argc, JSValueConst *argv)
{
    struct sw_cache_obj *o = sw_cache_self(t);
    char url[SW_URL_MAX], method[16];
    struct sw_resp_obj *r;
    static char hdrs[4096];
    int hlen, rc;
    if (!o || argc < 2 ||
        sw_arg_url(ctx, argv[0], url, SW_URL_MAX, method,
                   (int)sizeof method) != 0)
        return sw_promise_rejected(
            ctx, sw_type_error(ctx, "bad request"));
    if (!sw_eq(method, "GET"))
        return sw_promise_rejected(
            ctx, sw_type_error(
                     ctx, "Cache.put: method not GET"));
    r = sw_resp_self(argv[1]);
    if (!r)
        return sw_promise_rejected(
            ctx, sw_type_error(ctx, "not a Response"));
    if (r->wg_opaqueredir)
        return sw_promise_rejected(
            ctx, sw_type_error(
                     ctx, "opaqueredirect not cacheable"));
    if (r->status == 206)
        return sw_promise_rejected(
            ctx, sw_type_error(ctx, "206 not cacheable"));
    if (r->disturbed)
        return sw_promise_rejected(
            ctx, sw_type_error(ctx, "body already used"));
    r->disturbed = 1;
    hlen = sw_hdr_serialize(r->hdrs, hdrs, (int)sizeof hdrs);
    if (hlen < 0)
        hlen = 0;
    rc = sw_cache_put_c(o->cache, url, r->status, hdrs, hlen,
                        r->body ? r->body : "", r->blen,
                        r->wg_opaque);
    if (rc == -1)
        return sw_promise_rejected(ctx, sw_quota_error(ctx));
    if (rc != 0)
        return sw_promise_rejected(
            ctx, sw_type_error(ctx, "cache full"));
    return sw_promise_resolved(ctx, JS_UNDEFINED);
}
static JSValue sw_cache_add_fn(JSContext *ctx, JSValueConst t,
                               int argc, JSValueConst *argv,
                               int magic)
{
    struct sw_cache_obj *o = sw_cache_self(t);
    char realm_url[SW_URL_MAX];
    if (!o || argc < 1)
        return sw_promise_rejected(
            ctx, sw_type_error(ctx, "bad request"));
    /* CSP-S2: Cache add/addAll in the SW realm ride
       the script response policy */
    {
        JSValue glob = JS_GetGlobalObject(ctx);
        JSValue bv = JS_GetPropertyStr(ctx, glob,
                                      "__sw_base");
        const char *bs = JS_ToCString(ctx, bv);
        sw_scopy(realm_url, bs ? bs : "",
                 (int)sizeof realm_url);
        if (bs)
            JS_FreeCString(ctx, bs);
        JS_FreeValue(ctx, bv);
        JS_FreeValue(ctx, glob);
    }
    if (!magic) {
        char url[SW_URL_MAX], method[16];
        static char hdrtext[2048];
        const char *req_body;
        int rc, mode, cred, redir, req_blen;
        struct sw_req_obj *q;
        if (sw_arg_url(ctx, argv[0], url, SW_URL_MAX, 0,
                       0) != 0 ||
            sw_arg_fetch_opts(ctx, argv[0], &mode, &cred,
                              &redir, method,
                              (int)sizeof method, hdrtext,
                              (int)sizeof hdrtext,
                              &req_body, &req_blen) != 0 ||
            !sw_eq(method, "GET"))
            return sw_promise_rejected(
                ctx, sw_type_error(ctx, "bad request"));
        q = sw_req_self(argv[0]);
        if (q && req_body)
            q->disturbed = 1;
        rc = sw_cache_add_c(o->cache, url,
                            realm_url[0] ? realm_url : 0,
                            mode, cred, redir,
                            hdrtext[0] ? hdrtext : 0,
                            req_body, req_blen, 0);
        if (rc == -1)
            return sw_promise_rejected(ctx,
                                       sw_quota_error(ctx));
        if (rc != 0)
            return sw_promise_rejected(
                ctx, sw_type_error(ctx, "add fetch failed"));
        return sw_promise_resolved(ctx, JS_UNDEFINED);
    }
    /* addAll */
    {
        JSValue lv;
        int len = 0, i;
        if (!JS_IsArray(ctx, argv[0]))
            return sw_promise_rejected(
                ctx, sw_type_error(ctx, "addAll needs array"));
        lv = JS_GetPropertyStr(ctx, argv[0], "length");
        JS_ToInt32(ctx, &len, lv);
        JS_FreeValue(ctx, lv);
        for (i = 0; i < len; i++) {
            JSValue item =
                JS_GetPropertyUint32(ctx, argv[0],
                                     (uint32_t)i);
            char url[SW_URL_MAX], method[16];
            static char hdrtext[2048];
            const char *req_body;
            int rc, mode, cred, redir, req_blen;
            struct sw_req_obj *q;
            if (sw_arg_url(ctx, item, url, SW_URL_MAX, 0,
                           0) != 0 ||
                sw_arg_fetch_opts(ctx, item, &mode,
                                  &cred, &redir, method,
                                  (int)sizeof method,
                                  hdrtext,
                                  (int)sizeof hdrtext,
                                  &req_body,
                                  &req_blen) != 0 ||
                !sw_eq(method, "GET")) {
                JS_FreeValue(ctx, item);
                return sw_promise_rejected(
                    ctx, sw_type_error(ctx, "bad request"));
            }
            q = sw_req_self(item);
            if (q && req_body)
                q->disturbed = 1;
            /* item stays alive across the fetch: the
               body pointer borrows from its Request */
            rc = sw_cache_add_c(
                o->cache, url,
                realm_url[0] ? realm_url : 0, mode, cred,
                redir, hdrtext[0] ? hdrtext : 0,
                req_body, req_blen, 0);
            JS_FreeValue(ctx, item);
            if (rc == -1)
                return sw_promise_rejected(
                    ctx, sw_quota_error(ctx));
            if (rc != 0)
                return sw_promise_rejected(
                    ctx,
                    sw_type_error(ctx, "addAll fetch failed"));
        }
        return sw_promise_resolved(ctx, JS_UNDEFINED);
    }
}
static JSValue sw_cache_delete_fn(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    struct sw_cache_obj *o = sw_cache_self(t);
    char url[SW_URL_MAX];
    if (!o || argc < 1 ||
        sw_arg_url(ctx, argv[0], url, SW_URL_MAX, 0, 0) != 0)
        return sw_promise_resolved(ctx, JS_NewBool(ctx, 0));
    return sw_promise_resolved(
        ctx, JS_NewBool(ctx, sw_cache_delete_entry_c(
                                 o->cache, url,
                                 sw_arg_ignore_search(
                                     ctx, argc, argv, 1))));
}
static JSValue sw_cache_keys_fn(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv)
{
    struct sw_cache_obj *o = sw_cache_self(t);
    JSValue arr = JS_NewArray(ctx);
    static char urls[SW_MAX_ENTRIES][SW_URL_MAX];
    int n, i;
    (void)argc;
    (void)argv;
    if (!o)
        return sw_promise_resolved(ctx, arr);
    n = sw_cache_keys_c(o->cache, urls, SW_MAX_ENTRIES);
    for (i = 0; i < n; i++) {
        struct sw_req_obj *q =
            (struct sw_req_obj *)calloc(1, sizeof *q);
        if (!q)
            break;
        q->hdrs = sw_hdr_new();
        sw_scopy(q->url, urls[i], SW_URL_MAX);
        sw_scopy(q->method, "GET", (int)sizeof q->method);
        sw_scopy(q->mode, "cors", (int)sizeof q->mode);
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i,
                             sw_req_wrap(ctx, q));
    }
    return sw_promise_resolved(ctx, arr);
}
static const JSCFunctionListEntry sw_cache_proto[] = {
    JS_CFUNC_DEF("match", 1, sw_cache_match_fn),
    JS_CFUNC_DEF("matchAll", 0, sw_cache_matchall_fn),
    JS_CFUNC_DEF("put", 2, sw_cache_put_fn),
    JS_CFUNC_MAGIC_DEF("add", 1, sw_cache_add_fn, 0),
    JS_CFUNC_MAGIC_DEF("addAll", 1, sw_cache_add_fn, 1),
    JS_CFUNC_DEF("delete", 1, sw_cache_delete_fn),
    JS_CFUNC_DEF("keys", 0, sw_cache_keys_fn),
};
static JSValue sw_caches_open_fn(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    char *origin = sw_caches_origin(t);
    const char *name;
    int ci;
    if (!origin || argc < 1)
        return sw_promise_rejected(
            ctx, sw_type_error(ctx, "bad name"));
    name = JS_ToCString(ctx, argv[0]);
    if (!name)
        return JS_EXCEPTION;
    ci = sw_cache_open_c(origin, name);
    JS_FreeCString(ctx, name);
    if (ci < 0)
        return sw_promise_rejected(ctx, sw_quota_error(ctx));
    return sw_promise_resolved(ctx,
                               sw_cache_wrap(ctx, ci, origin));
}
static JSValue sw_caches_has_fn(JSContext *ctx, JSValueConst t,
                                int argc, JSValueConst *argv)
{
    char *origin = sw_caches_origin(t);
    const char *name;
    int r = 0;
    if (origin && argc >= 1) {
        name = JS_ToCString(ctx, argv[0]);
        if (name) {
            r = sw_cache_has_c(origin, name);
            JS_FreeCString(ctx, name);
        }
    }
    return sw_promise_resolved(ctx, JS_NewBool(ctx, r));
}
static JSValue sw_caches_delete_fn(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv)
{
    char *origin = sw_caches_origin(t);
    const char *name;
    int r = 0;
    if (origin && argc >= 1) {
        name = JS_ToCString(ctx, argv[0]);
        if (name) {
            r = sw_cache_delete_c(origin, name);
            JS_FreeCString(ctx, name);
        }
    }
    return sw_promise_resolved(ctx, JS_NewBool(ctx, r));
}
static JSValue sw_caches_keys_fn(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    char *origin = sw_caches_origin(t);
    JSValue arr = JS_NewArray(ctx);
    static char names[SW_MAX_CACHES][128];
    int n, i;
    (void)argc;
    (void)argv;
    if (!origin)
        return sw_promise_resolved(ctx, arr);
    n = sw_cache_names_c(origin, names, SW_MAX_CACHES);
    for (i = 0; i < n; i++)
        JS_SetPropertyUint32(ctx, arr, (uint32_t)i,
                             JS_NewString(ctx, names[i]));
    return sw_promise_resolved(ctx, arr);
}
static JSValue sw_caches_match_fn(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv)
{
    char *origin = sw_caches_origin(t);
    char url[SW_URL_MAX], murl[SW_URL_MAX];
    int status, hlen, blen, opaque = 0;
    char *hdrs = 0, *body = 0;
    if (!origin || argc < 1 ||
        sw_arg_url(ctx, argv[0], url, SW_URL_MAX, 0, 0) != 0)
        return sw_promise_rejected(
            ctx, sw_type_error(ctx, "bad request"));
    if (!sw_cache_match_c(-1, origin, url,
                          sw_arg_ignore_search(ctx, argc,
                                               argv, 1),
                          &status, &hdrs, &hlen, &body,
                          &blen, murl, SW_URL_MAX, &opaque))
        return sw_promise_resolved(ctx, JS_UNDEFINED);
    {
        JSValue r = sw_resp_from_parts(ctx, status, hdrs,
                                       hlen, body, blen,
                                       murl);
        struct sw_resp_obj *ro = sw_resp_self(r);
        if (ro)
            ro->wg_opaque = opaque;
        free(hdrs);
        free(body);
        return sw_promise_resolved(ctx, r);
    }
}
static const JSCFunctionListEntry sw_caches_proto[] = {
    JS_CFUNC_DEF("open", 1, sw_caches_open_fn),
    JS_CFUNC_DEF("has", 1, sw_caches_has_fn),
    JS_CFUNC_DEF("delete", 1, sw_caches_delete_fn),
    JS_CFUNC_DEF("keys", 0, sw_caches_keys_fn),
    JS_CFUNC_DEF("match", 1, sw_caches_match_fn),
};

/* ---------- event dispatch + promise pump ---------- */
struct sw_dispatch {
    int worker;
    int type; /* 0 install 1 activate 2 fetch 3 message */
    JSValue wait_promises[8];
    int nwait;
    int responded;
    JSValue response_promise;
};
static struct sw_dispatch *g_cur_dispatch;
static u64 g_sw_deadline;

static int sw_interrupt(JSRuntime *rt, void *opaque)
{
    (void)rt;
    (void)opaque;
    return g_sw_deadline && js_host_millis() > g_sw_deadline;
}
static void sw_report_exc(JSContext *ctx, const char *where)
{
    JSValue ex = JS_GetException(ctx);
    const char *msg = JS_ToCString(ctx, ex);
    char buf[600];
    snprintf(buf, sizeof buf, "exc %s %s", where,
             msg ? msg : "?");
    sw_host_marker(buf);
    if (msg)
        JS_FreeCString(ctx, msg);
    JS_FreeValue(ctx, ex);
}
/* pump jobs + worker timers until promise settles.
   Returns 0 settled (*out = result, *rejected flag),
   -1 timeout. promise may be JS_UNDEFINED to just drain
   jobs/timers briefly (not used for waits). */
static int sw_pump(JSContext *ctx, struct sw_worker *w,
                   JSValue promise, JSValue *out,
                   int *rejected)
{
    u64 deadline = js_host_millis() + SW_PUMP_MS;
    g_sw_deadline = deadline;
    for (;;) {
        JSContext *pctx = 0;
        int guard = 0;
        while (JS_ExecutePendingJob(w->rt, &pctx) > 0 &&
               guard++ < 10000)
            ;
        if (!JS_IsUndefined(promise)) {
            JSPromiseStateEnum st =
                JS_PromiseState(ctx, promise);
            if (st == JS_PROMISE_FULFILLED ||
                st == JS_PROMISE_REJECTED) {
                *out = JS_PromiseResult(ctx, promise);
                *rejected = st == JS_PROMISE_REJECTED;
                g_sw_deadline = 0;
                return 0;
            }
        }
        /* fire due timers */
        {
            int i, fired = 0;
            u64 now = js_host_millis();
            for (i = 0; i < 16; i++) {
                if (w->timers[i].active &&
                    w->timers[i].due <= now) {
                    JSValue fn = w->timers[i].fn;
                    JSValue r;
                    w->timers[i].active = 0;
                    r = JS_Call(ctx, fn, JS_UNDEFINED, 0, 0);
                    if (JS_IsException(r))
                        sw_report_exc(ctx, "timer");
                    JS_FreeValue(ctx, r);
                    JS_FreeValue(ctx, fn);
                    fired = 1;
                }
            }
            if (fired)
                continue;
        }
        if (js_host_millis() > deadline) {
            g_sw_deadline = 0;
            return -1;
        }
        if (JS_IsUndefined(promise)) {
            g_sw_deadline = 0;
            return 0;
        }
        /* pending with nothing runnable: spin until the
           next timer or the deadline (the main loop is
           blocked in this dispatch either way - stated
           synchronous subset) */
        {
            u64 now = js_host_millis();
            u64 wake = deadline;
            int i;
            for (i = 0; i < 16; i++)
                if (w->timers[i].active &&
                    w->timers[i].due < wake)
                    wake = w->timers[i].due;
            if (wake <= now)
                continue;
            /* no runnable work and no timer can settle
               it: only a synchronous host fetch could,
               and those complete inline - so a pending
               promise here never settles; fail fast
               instead of spinning the full bound when
               there is no timer at all */
            {
                int any_timer = 0;
                for (i = 0; i < 16; i++)
                    if (w->timers[i].active)
                        any_timer = 1;
                if (!any_timer) {
                    g_sw_deadline = 0;
                    return -1;
                }
            }
            while (js_host_millis() < wake)
                ;
        }
    }
}
static JSValue sw_waituntil_fn(JSContext *ctx,
                               JSValueConst t, int argc,
                               JSValueConst *argv)
{
    (void)t;
    if (g_cur_dispatch && argc >= 1 &&
        g_cur_dispatch->nwait < 8) {
        g_cur_dispatch->wait_promises
            [g_cur_dispatch->nwait++] =
            sw_promise_resolved(ctx, JS_DupValue(ctx, argv[0]));
    }
    return JS_UNDEFINED;
}
static JSValue sw_respondwith_fn(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv)
{
    (void)t;
    if (!g_cur_dispatch || g_cur_dispatch->type != 2)
        return JS_ThrowTypeError(ctx, "not a fetch event");
    if (g_cur_dispatch->responded)
        return JS_ThrowTypeError(
            ctx, "respondWith already called");
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "respondWith arg");
    g_cur_dispatch->responded = 1;
    g_cur_dispatch->response_promise =
        sw_promise_resolved(ctx, JS_DupValue(ctx, argv[0]));
    return JS_UNDEFINED;
}
/* fire listeners of type; then pump waitUntil promises.
   Returns 0 ok, -1 listener/wait failure. For fetch,
   the caller pumps response_promise itself. */
static int sw_fire(int wi, int type, JSValue event,
                   struct sw_dispatch *d)
{
    struct sw_worker *w = &g_workers[wi];
    JSContext *ctx = w->ctx;
    struct sw_dispatch *saved = g_cur_dispatch;
    int i, rc = 0;
    static const char *names[12] = {
        "install", "activate", "fetch", "message",
        "notificationclick", "notificationclose",
        "sync", "periodicsync", "backgroundfetchsuccess",
        "backgroundfetchfail", "backgroundfetchabort",
        "backgroundfetchclick"};
    memset(d, 0, sizeof *d);
    d->worker = wi;
    d->type = type;
    d->response_promise = JS_UNDEFINED;
    g_cur_dispatch = d;
    {
        char buf[128];
        snprintf(buf, sizeof buf, "event %s scope=%s",
                 names[type],
                 g_regs[w->reg].scope);
        sw_host_marker(buf);
    }
    for (i = 0; i < w->nlisteners[type]; i++) {
        JSValue r = JS_Call(ctx, w->listeners[type][i],
                            JS_UNDEFINED, 1, &event);
        if (JS_IsException(r)) {
            sw_report_exc(ctx, names[type]);
            rc = -1;
        }
        JS_FreeValue(ctx, r);
    }
    /* drain microtasks so waitUntil calls queued from
       promise callbacks register before we pump */
    {
        JSContext *pctx = 0;
        int guard = 0;
        g_sw_deadline = js_host_millis() + SW_PUMP_MS;
        while (JS_ExecutePendingJob(w->rt, &pctx) > 0 &&
               guard++ < 10000)
            ;
        g_sw_deadline = 0;
    }
    for (i = 0; i < d->nwait; i++) {
        JSValue out;
        int rejected = 0;
        if (sw_pump(ctx, w, d->wait_promises[i], &out,
                    &rejected) != 0) {
            sw_marker2("waitUntil timeout ", names[type]);
            rc = -1;
        } else {
            if (rejected) {
                const char *msg = JS_ToCString(ctx, out);
                char buf[600];
                snprintf(buf, sizeof buf,
                         "waitUntil rejected %s %s",
                         names[type], msg ? msg : "?");
                sw_host_marker(buf);
                if (msg)
                    JS_FreeCString(ctx, msg);
                rc = -1;
            }
            JS_FreeValue(ctx, out);
        }
        JS_FreeValue(ctx, d->wait_promises[i]);
    }
    g_cur_dispatch = saved;
    return rc;
}
static JSValue sw_make_event(JSContext *ctx, const char *type)
{
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type",
                      JS_NewString(ctx, type));
    JS_SetPropertyStr(
        ctx, ev, "waitUntil",
        JS_NewCFunction(ctx, sw_waituntil_fn, "waitUntil", 1));
    return ev;
}

/* ---------- realm globals ---------- */
static int sw_activate(int ri, int wi);
static void sw_free_realm(int wi);
static int sw_ensure_realm(int wi);

static JSValue sw_add_listener_fn(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv,
                                  int magic)
{
    struct sw_worker *w = &g_workers[magic];
    const char *type;
    int ti = -1, i;
    (void)t;
    if (argc < 2 || !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    if (sw_eq(type, "install"))
        ti = 0;
    else if (sw_eq(type, "activate"))
        ti = 1;
    else if (sw_eq(type, "fetch"))
        ti = 2;
    else if (sw_eq(type, "message"))
        ti = 3;
    else if (sw_eq(type, "notificationclick"))
        ti = 4;
    else if (sw_eq(type, "notificationclose"))
        ti = 5;
    else if (sw_eq(type, "sync"))
        ti = 6;
    else if (sw_eq(type, "periodicsync"))
        ti = 7;
    else if (sw_eq(type, "backgroundfetchsuccess"))
        ti = 8;
    else if (sw_eq(type, "backgroundfetchfail"))
        ti = 9;
    else if (sw_eq(type, "backgroundfetchabort"))
        ti = 10;
    else if (sw_eq(type, "backgroundfetchclick"))
        ti = 11;
    JS_FreeCString(ctx, type);
    if (ti < 0)
        return JS_UNDEFINED; /* unknown types never fire */
    for (i = 0; i < w->nlisteners[ti]; i++)
        if (JS_VALUE_GET_PTR(w->listeners[ti][i]) ==
            JS_VALUE_GET_PTR(argv[1]))
            return JS_UNDEFINED;
    if (w->nlisteners[ti] < 8)
        w->listeners[ti][w->nlisteners[ti]++] =
            JS_DupValue(ctx, argv[1]);
    return JS_UNDEFINED;
}
static JSValue sw_remove_listener_fn(JSContext *ctx,
                                     JSValueConst t, int argc,
                                     JSValueConst *argv,
                                     int magic)
{
    struct sw_worker *w = &g_workers[magic];
    const char *type;
    int ti = -1, i;
    (void)t;
    if (argc < 2)
        return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type)
        return JS_EXCEPTION;
    if (sw_eq(type, "install"))
        ti = 0;
    else if (sw_eq(type, "activate"))
        ti = 1;
    else if (sw_eq(type, "fetch"))
        ti = 2;
    else if (sw_eq(type, "message"))
        ti = 3;
    else if (sw_eq(type, "notificationclick"))
        ti = 4;
    else if (sw_eq(type, "notificationclose"))
        ti = 5;
    else if (sw_eq(type, "sync"))
        ti = 6;
    else if (sw_eq(type, "periodicsync"))
        ti = 7;
    else if (sw_eq(type, "backgroundfetchsuccess"))
        ti = 8;
    else if (sw_eq(type, "backgroundfetchfail"))
        ti = 9;
    else if (sw_eq(type, "backgroundfetchabort"))
        ti = 10;
    else if (sw_eq(type, "backgroundfetchclick"))
        ti = 11;
    JS_FreeCString(ctx, type);
    if (ti < 0)
        return JS_UNDEFINED;
    for (i = 0; i < w->nlisteners[ti]; i++) {
        if (JS_VALUE_GET_PTR(w->listeners[ti][i]) ==
            JS_VALUE_GET_PTR(argv[1])) {
            int j;
            JS_FreeValue(ctx, w->listeners[ti][i]);
            for (j = i; j + 1 < w->nlisteners[ti]; j++)
                w->listeners[ti][j] = w->listeners[ti][j + 1];
            w->nlisteners[ti]--;
            break;
        }
    }
    return JS_UNDEFINED;
}
static JSValue sw_skipwaiting_fn(JSContext *ctx,
                                 JSValueConst t, int argc,
                                 JSValueConst *argv, int magic)
{
    struct sw_worker *w = &g_workers[magic];
    (void)t;
    (void)argc;
    (void)argv;
    w->skip_waiting = 1;
    sw_host_marker("skipWaiting");
    if (w->state == SW_W_INSTALLED &&
        g_regs[w->reg].waiting == magic)
        sw_activate(w->reg, magic);
    return sw_promise_resolved(ctx, JS_UNDEFINED);
}
static JSValue sw_clients_claim_fn(JSContext *ctx,
                                   JSValueConst t, int argc,
                                   JSValueConst *argv,
                                   int magic)
{
    struct sw_worker *w = &g_workers[magic];
    struct sw_reg *g = &g_regs[w->reg];
    (void)t;
    (void)argc;
    (void)argv;
    g->claimed = 1;
    sw_host_marker("clients.claim");
    /* claim during the activate event runs before
       reg.active is assigned; sw_activate re-checks
       after assignment, this covers later calls */
    if ((g->active == magic ||
         w->state == SW_W_ACTIVATING) &&
        g_page_url[0]) {
        char origin[320], spath[SW_URL_MAX], ppath[SW_URL_MAX];
        sw_origin_of(g_page_url, origin, 320);
        sw_path_only(g->scope, spath, SW_URL_MAX);
        sw_path_only(g_page_url, ppath, SW_URL_MAX);
        if (sw_eq(origin, g->origin) &&
            sw_starts(ppath, spath) &&
            g_page_controller != magic) {
            g_page_controller = magic;
            js_sw_event(0, w->reg, magic);
        }
    }
    sw_persist_regs();
    return sw_promise_resolved(ctx, JS_UNDEFINED);
}
/* ORIGIN-S1: a Client face for the one tracked page;
   postMessage queues a message event on the page's
   serviceWorker container (jsrun.c delivers). Used by
   clients.matchAll and as the message event source,
   which was null before (no SW -> page channel). */
static JSValue sw_client_postmessage_fn(JSContext *ctx,
                                        JSValueConst t,
                                        int argc,
                                        JSValueConst *argv,
                                        int magic)
{
    JSValue json;
    const char *s;
    (void)t; (void)magic;
    if (argc < 1)
        return JS_UNDEFINED;
    json = JS_JSONStringify(ctx, argv[0], JS_UNDEFINED,
                            JS_UNDEFINED);
    s = JS_ToCString(ctx, json);
    if (s) {
        js_sw_page_message(s);
        JS_FreeCString(ctx, s);
    }
    JS_FreeValue(ctx, json);
    return JS_UNDEFINED;
}
static JSValue sw_client_wrap(JSContext *ctx, int wi)
{
    JSValue c = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, c, "url",
                      JS_NewString(ctx, g_page_url));
    JS_SetPropertyStr(ctx, c, "type",
                      JS_NewString(ctx, "window"));
    JS_SetPropertyStr(ctx, c, "id",
                      JS_NewString(ctx, "1"));
    JS_SetPropertyStr(ctx, c, "focused",
                      JS_NewBool(ctx, 1));
    JS_SetPropertyStr(
        ctx, c, "postMessage",
        JS_NewCFunctionMagic(ctx,
                             sw_client_postmessage_fn,
                             "postMessage", 1,
                             JS_CFUNC_generic_magic, wi));
    return c;
}
static JSValue sw_clients_matchall_fn(JSContext *ctx,
                                      JSValueConst t, int argc,
                                      JSValueConst *argv,
                                      int magic)
{
    struct sw_worker *w = &g_workers[magic];
    struct sw_reg *g = &g_regs[w->reg];
    JSValue arr = JS_NewArray(ctx);
    (void)t;
    (void)argc;
    (void)argv;
    /* subset: the current page is the only tracked
       client */
    if (g_page_url[0]) {
        char origin[320], spath[SW_URL_MAX],
            ppath[SW_URL_MAX];
        sw_origin_of(g_page_url, origin, 320);
        sw_path_only(g->scope, spath, SW_URL_MAX);
        sw_path_only(g_page_url, ppath, SW_URL_MAX);
        if (sw_eq(origin, g->origin) &&
            sw_starts(ppath, spath)) {
            JS_SetPropertyUint32(
                ctx, arr, 0,
                sw_client_wrap(ctx, magic));
        }
    }
    return sw_promise_resolved(ctx, arr);
}
static JSValue sw_worker_snapshot(JSContext *ctx, int wi)
{
    JSValue o;
    if (wi < 0 || !g_workers[wi].used)
        return JS_NULL;
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(
        ctx, o, "scriptURL",
        JS_NewString(ctx, g_workers[wi].script_url));
    JS_SetPropertyStr(
        ctx, o, "state",
        JS_NewString(ctx, sw_state_name(g_workers[wi].state)));
    return o;
}
static JSValue sw_reg_worker_get(JSContext *ctx,
                                 JSValueConst t, int magic)
{
    int wi = magic / 4, slot = magic % 4;
    struct sw_reg *g = &g_regs[g_workers[wi].reg];
    (void)t;
    return sw_worker_snapshot(
        ctx, slot == 0 ? g->active
             : slot == 1 ? g->waiting
                         : g->installing);
}
static int sw_update_reg(int ri, char *err, int errcap);
static JSValue sw_reg_update_fn(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv, int magic)
{
    char err[256];
    (void)t;
    (void)argc;
    (void)argv;
    if (sw_update_reg(g_workers[magic].reg, err,
                      (int)sizeof err) != 0)
        return sw_promise_rejected(
            ctx, sw_type_error(ctx, err));
    return sw_promise_resolved(ctx, JS_UNDEFINED);
}
static JSValue sw_console_fn(JSContext *ctx, JSValueConst t,
                             int argc, JSValueConst *argv,
                             int magic)
{
    char buf[600];
    int n = 0, i;
    (void)t;
    (void)magic;
    n += snprintf(buf + n, sizeof buf - (size_t)n, "log ");
    for (i = 0; i < argc && n < 560; i++) {
        const char *s = JS_ToCString(ctx, argv[i]);
        if (s) {
            n += snprintf(buf + n, sizeof buf - (size_t)n,
                          "%s%s", i ? " " : "", s);
            JS_FreeCString(ctx, s);
        }
    }
    sw_host_marker(buf);
    return JS_UNDEFINED;
}
static JSValue sw_settimeout_fn(JSContext *ctx,
                                JSValueConst t, int argc,
                                JSValueConst *argv, int magic)
{
    struct sw_worker *w = &g_workers[magic];
    int delay = 0, i;
    (void)t;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
        return JS_NewInt32(ctx, 0);
    if (argc >= 2)
        JS_ToInt32(ctx, &delay, argv[1]);
    if (delay < 0)
        delay = 0;
    for (i = 0; i < 16; i++) {
        if (!w->timers[i].active) {
            w->timers[i].active = 1;
            w->timers[i].id = ++w->timer_seq;
            w->timers[i].due =
                js_host_millis() + (u64)delay;
            w->timers[i].fn = JS_DupValue(ctx, argv[0]);
            return JS_NewInt32(ctx, w->timers[i].id);
        }
    }
    return JS_NewInt32(ctx, 0);
}
static JSValue sw_cleartimeout_fn(JSContext *ctx,
                                  JSValueConst t, int argc,
                                  JSValueConst *argv,
                                  int magic)
{
    struct sw_worker *w = &g_workers[magic];
    int id = 0, i;
    (void)t;
    if (argc >= 1)
        JS_ToInt32(ctx, &id, argv[0]);
    for (i = 0; i < 16; i++) {
        if (w->timers[i].active && w->timers[i].id == id) {
            w->timers[i].active = 0;
            JS_FreeValue(ctx, w->timers[i].fn);
        }
    }
    return JS_UNDEFINED;
}
/* WGATE-S2/S4: SW realm importScripts -
   synchronous, in argument order, http(s) only,
   cross-origin as a classic no-cors script (no
   ACAO requirement), realm script-src gate (see
   the file-header subset) */
static JSValue sw_import_scripts_fn(JSContext *ctx,
                                    JSValueConst t,
                                    int argc,
                                    JSValueConst *argv,
                                    int magic)
{
    struct sw_worker *w = &g_workers[magic];
    int i;
    (void)t;
    for (i = 0; i < argc; i++) {
        const char *s = JS_ToCString(ctx, argv[i]);
        char ref[SW_URL_MAX], url[SW_URL_MAX];
        char origin[320], final_url[SW_URL_MAX];
        static char hdrs[4096];
        char *body = 0;
        int status = -1, hlen = 0, blen = 0, rc, xo;
        JSValue v;
        if (!s)
            return JS_EXCEPTION;
        sw_scopy(ref, s, (int)sizeof ref);
        JS_FreeCString(ctx, s);
        if (sw_host_resolve(w->script_url, ref, url,
                            (int)sizeof url) != 0)
            return JS_Throw(ctx, sw_dom_error(
                                     ctx, "NetworkError",
                                     "invalid import URL"));
        sw_origin_of(url, origin, (int)sizeof origin);
        if (sw_eq(origin, "null")) {
            /* data:/blob:/other non-http(s) schemes:
               resolve already refuses them, this is
               the stated gate if that ever changes */
            sw_marker2("importScripts blocked origin ",
                       url);
            return JS_Throw(
                ctx, sw_dom_error(
                         ctx, "NetworkError",
                         "importScripts must be "
                         "http(s)"));
        }
        xo = !sw_eq(origin, g_regs[w->reg].origin);
        {
            int realm = csp_realm_allow_url(
                w->script_url, CSPD_SCRIPT, url);
            if (realm == 0 ||
                (realm < 0 &&
                 !csp_allow_url(CSPD_SCRIPT, url))) {
                sw_marker2("importScripts blocked csp ",
                           url);
                return JS_Throw(
                    ctx, sw_dom_error(
                             ctx, "NetworkError",
                             "importScripts blocked "
                             "by CSP"));
            }
        }
        /* WGATE-S9: a recorded import re-evaluates
           from the store (realm recreate after
           restart never re-fetches it); the CSP gate
           above still ran on the requested URL */
        {
            int ii;
            for (ii = 0; ii < w->nimports; ii++) {
                if (!sw_eq(w->imports[ii].url, url))
                    continue;
                sw_marker2("importScripts stored ",
                           w->imports[ii].final_url);
                v = JS_Eval(ctx,
                            w->imports[ii].body ?
                            w->imports[ii].body : "",
                            (size_t)w->imports[ii].blen,
                            w->imports[ii].final_url,
                            JS_EVAL_TYPE_GLOBAL);
                if (JS_IsException(v))
                    return v;
                JS_FreeValue(ctx, v);
                goto next_import;
            }
        }
        {
            struct fm_ctx fctx;
            fm_ctx_init(&fctx, w->script_url,
                        FM_POL_DEFAULT,
                        xo ? "no-cors" : "same-origin",
                        "script", 0);
            /* WGATE-S10: per-hop Sec-Fetch-Mode */
            fctx.mode_hop = 1;
            fm_arm(&fctx);
        }
        /* WGATE-S6: credentials same-origin per hop
           (classic no-cors script): cross-origin hops
           send no cookie, harvest no Set-Cookie */
        ui_ck_same_origin_set(w->script_url);
        rc = sw_host_net_fetch(url, "GET", 0, 0, 0, 0,
                               &status, hdrs,
                               (int)sizeof hdrs, &hlen,
                               &body, &blen, final_url,
                               SW_URL_MAX);
        ui_ck_same_origin_set(0);
        fm_disarm();
        if (rc != 0 || status < 200 || status >= 300 ||
            blen > 64 * 1024) {
            free(body);
            sw_marker2("importScripts load failed ", url);
            return JS_Throw(
                ctx, sw_dom_error(
                         ctx, "NetworkError",
                         "importScripts load failed"));
        }
        /* a redirect target is re-checked: still
           http(s) and still script-src allowed; a
           cross-origin landing runs no-cors like a
           cross-origin start (WGATE-S4) */
        sw_origin_of(final_url, origin,
                     (int)sizeof origin);
        if (sw_eq(origin, "null")) {
            free(body);
            sw_marker2("importScripts blocked origin ",
                       final_url);
            return JS_Throw(
                ctx, sw_dom_error(
                         ctx, "NetworkError",
                         "importScripts must be "
                         "http(s)"));
        }
        {
            int realm = csp_realm_allow_url(
                w->script_url, CSPD_SCRIPT, final_url);
            if (realm == 0 ||
                (realm < 0 &&
                 !csp_allow_url(CSPD_SCRIPT, final_url))) {
                free(body);
                sw_marker2("importScripts blocked csp ",
                           final_url);
                return JS_Throw(
                    ctx, sw_dom_error(
                             ctx, "NetworkError",
                             "importScripts blocked "
                             "by CSP"));
            }
        }
        if (!coop_subresource_allow("script", final_url,
                                    hdrs, hlen)) {
            free(body);
            sw_marker2("importScripts blocked coop ",
                       final_url);
            return JS_Throw(
                ctx, sw_dom_error(
                         ctx, "NetworkError",
                         "importScripts blocked "
                         "by COEP/CORP"));
        }
        sw_marker2("importScripts ", final_url);
        sw_record_import(w, url, final_url, body, blen);
        v = JS_Eval(ctx, body ? body : "", (size_t)blen,
                    final_url, JS_EVAL_TYPE_GLOBAL);
        free(body);
        if (JS_IsException(v))
            return v;
        JS_FreeValue(ctx, v);
    next_import:
        ;
    }
    return JS_UNDEFINED;
}
/* worker fetch(): synchronous serial network, stated */
static JSValue sw_fetch_fn(JSContext *ctx, JSValueConst t,
                           int argc, JSValueConst *argv,
                           int magic)
{
    struct sw_req_obj *q;
    char url[SW_URL_MAX], method[16];
    static char hdrtext[2048], hdrs[4096];
    int hlen = 0, status = -1, blen = 0, rc;
    char *body = 0;
    char final_url[SW_URL_MAX];
    const char *ctype = 0;
    char ctype_buf[160];
    int wg_mode_v = WG_MODE_CORS, wg_xo_v = 0,
        wg_opaque_v = 0, wg_redir_v = 0,
        wg_opaqueredir_v = 0;
    (void)t;
    (void)magic;
    if (argc < 1)
        return sw_promise_rejected(
            ctx, sw_type_error(ctx, "fetch needs URL"));
    q = sw_req_self(argv[0]);
    if (q) {
        q = sw_req_clone_obj(q);
        if (!q)
            return sw_promise_rejected(
                ctx, sw_type_error(ctx, "oom"));
    } else {
        JSValue rv = sw_req_ctor(ctx, JS_UNDEFINED, 1, argv);
        q = sw_req_self(rv);
        if (q) {
            q = sw_req_clone_obj(q);
            JS_FreeValue(ctx, rv);
        }
        if (!q)
            return sw_promise_rejected(
                ctx, sw_type_error(ctx, "bad URL"));
    }
    if (argc >= 2 && JS_IsObject(argv[1]))
        sw_req_init(ctx, q, argv[1], q->url);
    sw_scopy(url, q->url, SW_URL_MAX);
    sw_scopy(method, q->method, (int)sizeof method);
    /* WGATE-S1: any method token rides the host verb
       channel now (the GET/POST subset is gone);
       mode/credentials enums validate here. A
       navigation request re-fetched by the worker
       (fetch(event.request)) keeps working: its
       navigate mode gates as cors, its Sec-Fetch
       metadata still says navigate. */
    {
        int wg_mode = wg_parse_mode(q->mode);
        if (sw_eq(q->mode, "navigate"))
            wg_mode = WG_MODE_CORS;
        if (wg_mode < 0 || q->cred < 0 ||
            q->redir < 0) {
            if (q->hdrs)
                free(q->hdrs);
            if (q->body)
                free(q->body);
            free(q);
            return sw_promise_rejected(
                ctx, sw_type_error(
                         ctx,
                         "invalid mode/credentials"));
        }
        wg_mode_v = wg_mode;
    }
    hdrtext[0] = 0;
    if (q->hdrs) {
        /* FETCHMETA-S1: author-forged metadata never
           reaches the wire */
        static const char *forbid[] = {
            "referer", "origin", "host",
            "sec-fetch-site", "sec-fetch-mode",
            "sec-fetch-dest", "sec-fetch-user", 0};
        int fi;
        for (fi = 0; forbid[fi]; fi++)
            while (sw_hdr_find(q->hdrs, forbid[fi]) >= 0)
                sw_hdr_del(q->hdrs, forbid[fi]);
        int hi = sw_hdr_find(q->hdrs, "content-type");
        if (hi >= 0) {
            sw_scopy(ctype_buf, q->hdrs->val[hi],
                     (int)sizeof ctype_buf);
            ctype = ctype_buf;
            sw_hdr_del(q->hdrs, "content-type");
        }
        if (sw_hdr_serialize(q->hdrs, hdrtext,
                             (int)sizeof hdrtext) < 0)
            hdrtext[0] = 0;
    }
    {
        /* WGATE-S1/CSP-S2: CSP connect-src (the SW
           script response policy when installed, else
           the creating page's - stated inheritance)
           + CORS/PNA/Permissions-Policy gate + Origin
           injection.  The realm origin is the script
           URL. */
        char base[SW_URL_MAX];
        struct wg_req rq;
        struct wg_out gout;
        JSValue glob = JS_GetGlobalObject(ctx);
        JSValue bv = JS_GetPropertyStr(ctx, glob,
                                      "__sw_base");
        const char *bs = JS_ToCString(ctx, bv);
        sw_scopy(base, bs ? bs : g_page_url,
                 (int)sizeof base);
        if (bs)
            JS_FreeCString(ctx, bs);
        JS_FreeValue(ctx, bv);
        JS_FreeValue(ctx, glob);
        memset(&rq, 0, sizeof rq);
        rq.worker_url = base;
        rq.csp_realm_url = base;
        rq.url = url;
        rq.method = method;
        rq.hdrtext = hdrtext[0] ? hdrtext : 0;
        rq.body = q->body;
        rq.blen = q->blen;
        rq.ctype = ctype;
        rq.mode = wg_mode_v;
        rq.cred = q->cred;
        rq.redir = q->redir;
        rq.fm_init = q->fm_init[0] ? q->fm_init : base;
        rq.fm_pol = q->fm_pol;
        rq.fm_mode = q->mode[0] ? q->mode : "cors";
        rq.fm_dest = q->dest[0] ? q->dest : "empty";
        rq.fm_no_ref = q->fm_no_ref;
        rc = wg_fetch(&rq, hdrs, (int)sizeof hdrs, &gout);
        if (rc == 0) {
            status = gout.status;
            hlen = gout.hlen;
            body = gout.body;
            blen = gout.blen;
            sw_scopy(final_url, gout.final_url,
                     SW_URL_MAX);
            wg_xo_v = gout.xo;
            wg_opaque_v = gout.opaque;
            wg_redir_v = gout.redirected;
            wg_opaqueredir_v = gout.opaqueredir;
        }
    }
    if (q->hdrs)
        free(q->hdrs);
    if (q->body)
        free(q->body);
    {
        int cred = q->cred;
        free(q);
        if (rc != 0) {
            if (body)
                free(body);
            return sw_promise_rejected(
                ctx, sw_type_error(ctx, "network error"));
        }
        {
            JSValue r = sw_resp_from_parts(
                ctx, status, hdrs, hlen, body ? body : "",
                blen, final_url);
            struct sw_resp_obj *ro = sw_resp_self(r);
            if (ro) {
                ro->wg_xo = wg_xo_v;
                ro->wg_opaque = wg_opaque_v;
                ro->wg_redirected = wg_redir_v;
                ro->wg_opaqueredir = wg_opaqueredir_v;
                ro->wg_cred = cred;
            }
            if (body)
                free(body);
            return sw_promise_resolved(ctx, r);
        }
    }
}

static void sw_install_classes(JSContext *ctx, JSRuntime *rt)
{
    static int ids_done;
    struct {
        JSClassID *id;
        const char *name;
        JSClassFinalizer *fin;
        const JSCFunctionListEntry *proto;
        int nproto;
    } defs[5] = {
        {&g_sw_hdr_class, "Headers", sw_hdr_finalizer,
         sw_hdr_proto, 6},
        {&g_sw_req_class, "Request", sw_req_finalizer,
         sw_req_proto, 12},
        {&g_sw_resp_class, "Response", sw_resp_finalizer,
         sw_resp_proto, 12},
        {&g_sw_cache_class, "Cache", sw_cache_finalizer,
         sw_cache_proto, 7},
        {&g_sw_caches_class, "CacheStorage",
         sw_caches_finalizer, sw_caches_proto, 5},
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
        JS_NewClass(rt, *defs[i].id, &def);
        proto = JS_NewObject(ctx);
        JS_SetPropertyFunctionList(ctx, proto, defs[i].proto,
                                   defs[i].nproto);
        JS_SetClassProto(ctx, *defs[i].id, proto);
    }
}
static int sw_ensure_realm(int wi)
{
    struct sw_worker *w = &g_workers[wi];
    JSValue glob, v;
    if (w->ctx)
        return 0;
    w->rt = JS_NewRuntime();
    if (!w->rt)
        return -1;
    JS_SetMemoryLimit(w->rt, 16u << 20);
    JS_SetMaxStackSize(w->rt, 512u << 10);
    JS_SetInterruptHandler(w->rt, sw_interrupt, 0);
    JS_UpdateStackTop(w->rt);
    w->ctx = JS_NewContext(w->rt);
    if (!w->ctx) {
        JS_FreeRuntime(w->rt);
        w->rt = 0;
        return -1;
    }
    sw_install_classes(w->ctx, w->rt);
    { extern void intl_install(JSContext *); /* INTL-S1 */
      intl_install(w->ctx); }
    { extern void crypto_install(JSContext *,
                                 const char *);
      crypto_install(w->ctx, w->script_url); } /* CRYPTO-S1 */
    { extern void temporal_install(JSContext *);
      temporal_install(w->ctx); } /* TEMPORAL-S1 */
    { extern void urlpat_install(JSContext *);
      urlpat_install(w->ctx); } /* URLPAT-S1 */
    { extern void stream_install(JSContext *);
      stream_install(w->ctx); } /* STREAM-S1 */
    glob = JS_GetGlobalObject(w->ctx);
    JS_SetPropertyStr(w->ctx, glob, "self",
                      JS_DupValue(w->ctx, glob));
    JS_SetPropertyStr(w->ctx, glob, "__sw_base",
                      JS_NewString(w->ctx, w->script_url));
    JS_SetPropertyStr(
        w->ctx, glob, "addEventListener",
        JS_NewCFunctionMagic(w->ctx, sw_add_listener_fn,
                             "addEventListener", 2,
                             JS_CFUNC_generic_magic, wi));
    JS_SetPropertyStr(
        w->ctx, glob, "removeEventListener",
        JS_NewCFunctionMagic(w->ctx, sw_remove_listener_fn,
                             "removeEventListener", 2,
                             JS_CFUNC_generic_magic, wi));
    JS_SetPropertyStr(
        w->ctx, glob, "skipWaiting",
        JS_NewCFunctionMagic(w->ctx, sw_skipwaiting_fn,
                             "skipWaiting", 0,
                             JS_CFUNC_generic_magic, wi));
    JS_SetPropertyStr(
        w->ctx, glob, "fetch",
        JS_NewCFunctionMagic(w->ctx, sw_fetch_fn, "fetch", 1,
                             JS_CFUNC_generic_magic, wi));
    JS_SetPropertyStr(
        w->ctx, glob, "importScripts",
        JS_NewCFunctionMagic(w->ctx,
                             sw_import_scripts_fn,
                             "importScripts", 1,
                             JS_CFUNC_generic_magic, wi));
    JS_SetPropertyStr(
        w->ctx, glob, "setTimeout",
        JS_NewCFunctionMagic(w->ctx, sw_settimeout_fn,
                             "setTimeout", 2,
                             JS_CFUNC_generic_magic, wi));
    JS_SetPropertyStr(
        w->ctx, glob, "clearTimeout",
        JS_NewCFunctionMagic(w->ctx, sw_cleartimeout_fn,
                             "clearTimeout", 1,
                             JS_CFUNC_generic_magic, wi));
    /* caches (origin = registration origin) */
    JS_SetPropertyStr(
        w->ctx, glob, "caches",
        sw_caches_wrap(w->ctx, g_regs[w->reg].origin));
    /* clients */
    v = JS_NewObject(w->ctx);
    JS_SetPropertyStr(
        w->ctx, v, "claim",
        JS_NewCFunctionMagic(w->ctx, sw_clients_claim_fn,
                             "claim", 0,
                             JS_CFUNC_generic_magic, wi));
    JS_SetPropertyStr(
        w->ctx, v, "matchAll",
        JS_NewCFunctionMagic(w->ctx, sw_clients_matchall_fn,
                             "matchAll", 0,
                             JS_CFUNC_generic_magic, wi));
    JS_SetPropertyStr(w->ctx, glob, "clients", v);
    /* registration */
    v = JS_NewObject(w->ctx);
    JS_SetPropertyStr(w->ctx, v, "scope",
                      JS_NewString(w->ctx,
                                   g_regs[w->reg].scope));
    {
        static const char *slots[3] = {"active", "waiting",
                                       "installing"};
        int s;
        for (s = 0; s < 3; s++) {
            JSAtom at = JS_NewAtom(w->ctx, slots[s]);
            JS_DefinePropertyGetSet(
                w->ctx, v, at,
                JS_NewCFunctionMagic(
                    w->ctx,
                    (JSCFunction *)sw_reg_worker_get,
                    "get", 0, JS_CFUNC_getter_magic,
                    wi * 4 + s),
                JS_UNDEFINED,
                JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
            JS_FreeAtom(w->ctx, at);
        }
    }
    JS_SetPropertyStr(
        w->ctx, v, "update",
        JS_NewCFunctionMagic(w->ctx, sw_reg_update_fn,
                             "update", 0,
                             JS_CFUNC_generic_magic, wi));
    /* NOTIF-S1: showNotification/getNotifications/
       pushManager (push rejects: no push service) */
    notif_reg_props(w->ctx, w->rt, v, w->reg);
    /* BGSYNC-S1: sync/periodicSync/backgroundFetch */
    bgsync_reg_props(w->ctx, w->rt, v, w->reg);
    JS_SetPropertyStr(w->ctx, glob, "registration", v);
    /* location */
    v = JS_NewObject(w->ctx);
    JS_SetPropertyStr(w->ctx, v, "href",
                      JS_NewString(w->ctx, w->script_url));
    JS_SetPropertyStr(
        w->ctx, v, "origin",
        JS_NewString(w->ctx, g_regs[w->reg].origin));
    JS_SetPropertyStr(w->ctx, glob, "location", v);
    /* ORIGIN-S1: self.origin === location.origin
       (the registration origin; scope is checked
       same-origin at register time) */
    JS_SetPropertyStr(
        w->ctx, glob, "origin",
        JS_NewString(w->ctx, g_regs[w->reg].origin));
    /* navigator */
    v = JS_NewObject(w->ctx);
    JS_SetPropertyStr(
        w->ctx, v, "userAgent",
        JS_NewString(w->ctx,
                     "Mozilla/5.0 (compatible; "
                     "AlexPhoneOS/1.0; ARM64) "
                     "AlexBrowser/1.0"));
    /* BGSYNC-S1: worker badging (scope's app icon) */
    bgsync_sw_nav(w->ctx, w->rt, v, w->reg);
    {
        /* SRI-S1: navigator.userAgentData */
        extern void sri_install_uadata(JSContext *,
                                       JSValue,
                                       const char *);
        sri_install_uadata(w->ctx, v, w->script_url);
    }
    JS_SetPropertyStr(w->ctx, glob, "navigator", v);
    /* console */
    v = JS_NewObject(w->ctx);
    JS_SetPropertyStr(
        w->ctx, v, "log",
        JS_NewCFunctionMagic(w->ctx, sw_console_fn, "log", 1,
                             JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(
        w->ctx, v, "warn",
        JS_NewCFunctionMagic(w->ctx, sw_console_fn, "warn", 1,
                             JS_CFUNC_generic_magic, 1));
    JS_SetPropertyStr(
        w->ctx, v, "error",
        JS_NewCFunctionMagic(w->ctx, sw_console_fn, "error",
                             1, JS_CFUNC_generic_magic, 2));
    JS_SetPropertyStr(w->ctx, glob, "console", v);
    /* Request/Response/Headers constructors */
    JS_SetPropertyStr(
        w->ctx, glob, "Request",
        JS_NewCFunction2(w->ctx, sw_req_ctor, "Request", 1,
                         JS_CFUNC_constructor, 0));
    JS_SetPropertyStr(
        w->ctx, glob, "Response",
        JS_NewCFunction2(w->ctx, sw_resp_ctor, "Response", 2,
                         JS_CFUNC_constructor, 0));
    JS_SetPropertyStr(
        w->ctx, glob, "Headers",
        JS_NewCFunction2(w->ctx, sw_hdr_ctor, "Headers", 1,
                         JS_CFUNC_constructor, 0));
    JS_FreeValue(w->ctx, glob);
    /* evaluate the worker script */
    {
        JSValue r;
        char *copy = (char *)malloc((size_t)w->script_len + 1);
        if (!copy) {
            sw_free_realm(wi);
            return -1;
        }
        memcpy(copy, w->script, (size_t)w->script_len);
        copy[w->script_len] = 0;
        g_sw_deadline = js_host_millis() + SW_PUMP_MS;
        r = JS_Eval(w->ctx, copy, (size_t)w->script_len,
                    w->script_url, JS_EVAL_TYPE_GLOBAL);
        g_sw_deadline = 0;
        free(copy);
        if (JS_IsException(r)) {
            sw_report_exc(w->ctx, "script eval");
            JS_FreeValue(w->ctx, r);
            sw_free_realm(wi);
            return -1;
        }
        JS_FreeValue(w->ctx, r);
        /* drain top-level microtasks */
        {
            JSContext *pctx = 0;
            int guard = 0;
            g_sw_deadline = js_host_millis() + SW_PUMP_MS;
            while (JS_ExecutePendingJob(w->rt, &pctx) > 0 &&
                   guard++ < 10000)
                ;
            g_sw_deadline = 0;
        }
    }
    sw_marker2("worker start ", w->script_url);
    return 0;
}
static void sw_free_realm(int wi)
{
    struct sw_worker *w = &g_workers[wi];
    int t, i;
    if (!w->ctx)
        return;
    for (t = 0; t < 12; t++) {
        for (i = 0; i < w->nlisteners[t]; i++)
            JS_FreeValue(w->ctx, w->listeners[t][i]);
        w->nlisteners[t] = 0;
    }
    for (i = 0; i < 16; i++)
        if (w->timers[i].active) {
            w->timers[i].active = 0;
            JS_FreeValue(w->ctx, w->timers[i].fn);
        }
    JS_FreeContext(w->ctx);
    w->ctx = 0;
    JS_FreeRuntime(w->rt);
    w->rt = 0;
}

/* ---------- lifecycle ---------- */
static void sw_worker_redundant(int wi)
{
    struct sw_worker *w = &g_workers[wi];
    struct sw_reg *g;
    if (!w->used || w->state == SW_W_REDUNDANT)
        return;
    w->state = SW_W_REDUNDANT;
    g = &g_regs[w->reg];
    if (g->active == wi)
        g->active = -1;
    if (g->waiting == wi)
        g->waiting = -1;
    if (g->installing == wi)
        g->installing = -1;
    if (g_page_controller == wi)
        g_page_controller = -1;
    sw_marker2("worker redundant ", w->script_url);
    js_sw_event(2, w->reg, wi);
    sw_free_realm(wi);
}
static int sw_alloc_worker(void)
{
    int i;
    for (i = 0; i < SW_MAX_WORKER; i++)
        if (!g_workers[i].used)
            return i;
    /* reuse a redundant slot no registration points at */
    for (i = 0; i < SW_MAX_WORKER; i++) {
        struct sw_reg *g;
        if (g_workers[i].state != SW_W_REDUNDANT)
            continue;
        g = &g_regs[g_workers[i].reg];
        if (g->active != i && g->waiting != i &&
            g->installing != i) {
            if (g_workers[i].script)
                free(g_workers[i].script);
            {
                int j;
                for (j = 0; j < g_workers[i].nimports;
                     j++)
                    free(g_workers[i].imports[j].body);
            }
            memset(&g_workers[i], 0, sizeof g_workers[i]);
            return i;
        }
    }
    return -1;
}
static int sw_activate(int ri, int wi)
{
    struct sw_reg *g = &g_regs[ri];
    struct sw_worker *w = &g_workers[wi];
    struct sw_dispatch d;
    JSValue ev;
    int old;
    if (sw_ensure_realm(wi) != 0) {
        sw_worker_redundant(wi);
        return -1;
    }
    w->state = SW_W_ACTIVATING;
    js_sw_event(2, ri, wi);
    ev = sw_make_event(w->ctx, "activate");
    if (sw_fire(wi, 1, ev, &d) != 0) {
        JS_FreeValue(w->ctx, ev);
        sw_worker_redundant(wi);
        sw_persist_regs();
        return -1;
    }
    JS_FreeValue(w->ctx, ev);
    old = g->active;
    if (g->waiting == wi)
        g->waiting = -1;
    if (g->installing == wi)
        g->installing = -1;
    g->active = wi;
    w->state = SW_W_ACTIVATED;
    sw_marker2("worker activated scope=", g->scope);
    if (g->claimed && g_page_url[0] &&
        g_page_controller != wi) {
        char origin[320], spath[SW_URL_MAX],
            ppath[SW_URL_MAX];
        sw_origin_of(g_page_url, origin, 320);
        sw_path_only(g->scope, spath, SW_URL_MAX);
        sw_path_only(g_page_url, ppath, SW_URL_MAX);
        if (sw_eq(origin, g->origin) &&
            sw_starts(ppath, spath)) {
            g_page_controller = wi;
            js_sw_event(0, ri, wi);
        }
    }
    js_sw_event(2, ri, wi);
    if (old >= 0 && old != wi)
        sw_worker_redundant(old);
    sw_persist_regs();
    return 0;
}
/* install a fetched script into reg ri. Takes ownership
   of script. Returns worker idx or -1 (err filled). */
static int sw_install(int ri, const char *script_url,
                      char *script, int script_len, char *err,
                      int errcap)
{
    struct sw_reg *g = &g_regs[ri];
    int wi = sw_alloc_worker();
    struct sw_worker *w;
    struct sw_dispatch d;
    JSValue ev;
    if (wi < 0) {
        free(script);
        sw_scopy(err, "too many workers", errcap);
        return -1;
    }
    w = &g_workers[wi];
    memset(w, 0, sizeof *w);
    w->used = 1;
    w->reg = ri;
    w->state = SW_W_INSTALLING;
    sw_scopy(w->script_url, script_url, SW_URL_MAX);
    w->script = script;
    w->script_len = script_len;
    g->installing = wi;
    sw_marker2("worker installing ", script_url);
    js_sw_event(1, ri, wi); /* updatefound */
    js_sw_event(2, ri, wi); /* statechange */
    if (sw_ensure_realm(wi) != 0) {
        sw_scopy(err, "script evaluation failed", errcap);
        sw_worker_redundant(wi);
        sw_persist_regs();
        return -1;
    }
    ev = sw_make_event(w->ctx, "install");
    if (sw_fire(wi, 0, ev, &d) != 0) {
        JS_FreeValue(w->ctx, ev);
        sw_scopy(err, "install event failed", errcap);
        sw_worker_redundant(wi);
        sw_persist_regs();
        return -1;
    }
    JS_FreeValue(w->ctx, ev);
    w->state = SW_W_INSTALLED;
    if (g->installing == wi)
        g->installing = -1;
    js_sw_event(2, ri, wi);
    if (g->active < 0 || w->skip_waiting) {
        if (sw_activate(ri, wi) != 0) {
            sw_scopy(err, "activate event failed", errcap);
            return -1;
        }
    } else {
        if (g->waiting >= 0 && g->waiting != wi)
            sw_worker_redundant(g->waiting);
        g->waiting = wi;
        sw_marker2("worker waiting scope=", g->scope);
        sw_persist_regs();
    }
    return wi;
}
static int sw_find_reg_scope(const char *scope)
{
    int i;
    for (i = 0; i < SW_MAX_REG; i++)
        if (g_regs[i].used && sw_eq(g_regs[i].scope, scope))
            return i;
    return -1;
}
static int sw_find_reg_for_url(const char *url)
{
    char origin[320], ppath[SW_URL_MAX];
    int i, best = -1, bestlen = -1;
    sw_origin_of(url, origin, 320);
    sw_path_only(url, ppath, SW_URL_MAX);
    for (i = 0; i < SW_MAX_REG; i++) {
        char spath[SW_URL_MAX];
        int sl;
        if (!g_regs[i].used ||
            !sw_eq(g_regs[i].origin, origin))
            continue;
        sw_path_only(g_regs[i].scope, spath, SW_URL_MAX);
        if (!sw_starts(ppath, spath))
            continue;
        sl = sw_slen(spath);
        if (sl > bestlen) {
            bestlen = sl;
            best = i;
        }
    }
    return best;
}
/* fetch + byte-compare + install if changed.
   Returns 0 ok (incl. no change), -1 error. */
static int sw_fetch_and_install(int ri, const char *script_url,
                                char *err, int errcap)
{
    struct sw_reg *g = &g_regs[ri];
    int status = -1, hlen = 0, blen = 0, rc, slot;
    static char hdrs[4096];
    char *body = 0;
    char final_url[SW_URL_MAX];
    /* WGATE-S1: the script fetch / update check rides
       the current page's CSP worker-src (register
       already gated in jsrun.c; update checks and
       navigation-triggered checks now gate too -
       stated inheritance) */
    if (!csp_allow_url(CSPD_WORKER, script_url)) {
        sw_scopy(err, "script blocked by CSP", errcap);
        sw_marker2("update csp-blocked ", script_url);
        return -1;
    }
    {
        struct fm_ctx fctx;
        fm_ctx_init(&fctx, g_page_url, fm_page_policy(),
                    "same-origin", "serviceworker", 0);
        fm_arm(&fctx);
    }
    rc = sw_host_net_fetch(script_url, "GET", 0, 0, 0, 0,
                           &status, hdrs, (int)sizeof hdrs,
                           &hlen, &body, &blen, final_url,
                           SW_URL_MAX);
    fm_disarm();
    if (rc != 0 || status != 200) {
        if (body)
            free(body);
        snprintf(err, (size_t)errcap,
                 "script fetch failed status=%d", status);
        sw_marker2("update fetch fail ", script_url);
        return -1;
    }
    /* RESIDUAL-S2: the SW script response rides the
       COEP/CORP gate like a worker script. Scripts
       are same-origin by registration rule, so this
       passes in the common case; a cross-origin
       redirect target is gated on its own headers
       before the redirect refusal below. */
    if (!coop_subresource_allow(
            "serviceworker",
            final_url[0] ? final_url : script_url,
            hdrs, hlen)) {
        free(body);
        sw_scopy(err, "script blocked by COEP/CORP",
                 errcap);
        sw_marker2("update coop-blocked ", script_url);
        return -1;
    }
    sw_marker2("coop-gate ok ", script_url);
    if (!sw_eq(final_url, script_url)) {
        /* spec: a redirect on the script fetch fails
           registration (subset stated) */
        if (body)
            free(body);
        sw_scopy(err, "script fetch redirected", errcap);
        return -1;
    }
    {
        struct sw_headers *h = sw_hdr_new();
        int ci = -1;
        if (h) {
            sw_hdr_parse(h, hdrs, hlen);
            ci = sw_hdr_find(h, "content-type");
            if (ci >= 0 &&
                !strstr(h->val[ci], "javascript") &&
                !strstr(h->val[ci], "ecmascript")) {
                free(h);
                if (body)
                    free(body);
                sw_scopy(err, "script MIME not javascript",
                         errcap);
                return -1;
            }
            free(h);
        }
    }
    if (blen > SW_SCRIPT_MAX) {
        if (body)
            free(body);
        sw_scopy(err, "script too large", errcap);
        return -1;
    }
    /* CSP-S2: the SW script response policy installs
       as this realm's set, refreshed on every update
       check even when the script bytes are unchanged
       (a response without CSP clears the slot) */
    csp_realm_install(script_url, hdrs, hlen);
    /* byte-compare against installing/waiting/active */
    for (slot = 0; slot < 3; slot++) {
        int wi = slot == 0 ? g->installing
                 : slot == 1 ? g->waiting
                             : g->active;
        if (wi >= 0 && g_workers[wi].used &&
            sw_eq(g_workers[wi].script_url, script_url) &&
            g_workers[wi].script_len == blen &&
            memcmp(g_workers[wi].script, body ? body : "",
                   (size_t)blen) == 0) {
            if (body)
                free(body);
            sw_marker2("script unchanged ", script_url);
            return 0;
        }
    }
    /* quota pre-check: current size + new script +
       overhead must fit, or nothing changes */
    {
        int cur = sw_regs_ser_len();
        if (cur < 0 || cur + blen + 600 > SW_SER_MAX) {
            if (body)
                free(body);
            sw_scopy(err, "registration quota exceeded",
                     errcap);
            return -1;
        }
    }
    if (!body) {
        body = (char *)malloc(1);
        if (body)
            body[0] = 0;
    }
    return sw_install(ri, script_url, body, blen, err,
                      errcap) < 0
               ? -1
               : 0;
}
static int sw_update_reg(int ri, char *err, int errcap)
{
    struct sw_reg *g = &g_regs[ri];
    int wi = g->waiting >= 0 ? g->waiting
             : g->active >= 0 ? g->active
                              : g->installing;
    if (wi < 0) {
        sw_scopy(err, "no worker", errcap);
        return -1;
    }
    return sw_fetch_and_install(ri, g_workers[wi].script_url,
                                err, errcap);
}

/* ---------- fetch dispatch core ---------- */
/* Returns 1 responded (outs malloc'd), 0 pass through,
   -1 respondWith rejected / worker error. */
static int sw_dispatch_fetch(int wi, const char *url,
                             const char *method,
                             const char *hdrtext,
                             const char *body, int blen,
                             const char *ctype,
                             const char *mode, int cred,
                             int redir, const char *dest,
                             const char *fm_init, int fm_pol,
                             int fm_no_ref, int *status,
                             char **hdrs_out, int *hlen_out,
                             char **body_out, int *blen_out,
                             int *opaque_out)
{
    struct sw_worker *w = &g_workers[wi];
    struct sw_dispatch d;
    JSValue ev, reqv;
    struct sw_req_obj *q;
    int rc;
    *hdrs_out = 0;
    *body_out = 0;
    *hlen_out = 0;
    *blen_out = 0;
    if (opaque_out)
        *opaque_out = 0;
    if (sw_ensure_realm(wi) != 0)
        return -1;
    q = (struct sw_req_obj *)calloc(1, sizeof *q);
    if (!q)
        return -1;
    q->hdrs = sw_hdr_new();
    if (q->hdrs && hdrtext)
        sw_hdr_parse(q->hdrs, hdrtext, sw_slen(hdrtext));
    if (ctype && q->hdrs)
        sw_hdr_set(q->hdrs, "content-type", ctype);
    sw_scopy(q->url, url, SW_URL_MAX);
    sw_scopy(q->method, method, (int)sizeof q->method);
    sw_scopy(q->mode, mode, (int)sizeof q->mode);
    sw_scopy(q->dest, dest, (int)sizeof q->dest);
    sw_scopy(q->fm_init, fm_init ? fm_init : "",
             SW_URL_MAX);
    q->fm_pol = fm_pol;
    q->fm_no_ref = fm_no_ref;
    q->redir = redir; /* WGATE-S8: the page
                         request's redirect mode, so
                         event.request.redirect reads
                         true and fetch(event.request)
                         follows/manual/errors like
                         the page asked (navigation =
                         follow) */
    q->cred = cred; /* WGATE-S3: the page request's
                       credentials, so
                       fetch(event.request) gates
                       with them (navigation =
                       include) */
    if (body && blen > 0) {
        q->body = (char *)malloc((size_t)blen + 1);
        if (q->body) {
            memcpy(q->body, body, (size_t)blen);
            q->body[blen] = 0;
            q->blen = blen;
        }
    }
    reqv = sw_req_wrap(w->ctx, q);
    ev = sw_make_event(w->ctx, "fetch");
    JS_SetPropertyStr(w->ctx, ev, "request", reqv);
    JS_SetPropertyStr(w->ctx, ev, "clientId",
                      JS_NewString(w->ctx, "1"));
    JS_SetPropertyStr(
        w->ctx, ev, "respondWith",
        JS_NewCFunction(w->ctx, sw_respondwith_fn,
                        "respondWith", 1));
    rc = sw_fire(wi, 2, ev, &d);
    if (!d.responded) {
        JS_FreeValue(w->ctx, ev);
        return rc != 0 ? -1 : 0;
    }
    {
        JSValue out;
        int rejected = 0;
        struct sw_resp_obj *r;
        static char hdrs[4096];
        int hlen;
        if (sw_pump(w->ctx, w, d.response_promise, &out,
                    &rejected) != 0) {
            sw_host_marker("respondWith timeout");
            JS_FreeValue(w->ctx, d.response_promise);
            JS_FreeValue(w->ctx, ev);
            return -1;
        }
        JS_FreeValue(w->ctx, d.response_promise);
        if (rejected) {
            const char *msg = JS_ToCString(w->ctx, out);
            char buf[600];
            snprintf(buf, sizeof buf,
                     "respondWith rejected %s",
                     msg ? msg : "?");
            sw_host_marker(buf);
            if (msg)
                JS_FreeCString(w->ctx, msg);
            JS_FreeValue(w->ctx, out);
            JS_FreeValue(w->ctx, ev);
            return -1;
        }
        r = sw_resp_self(out);
        if (!r) {
            JS_FreeValue(w->ctx, out);
            JS_FreeValue(w->ctx, ev);
            return -1;
        }
        if (r->wg_opaqueredir &&
            redir != WG_REDIR_MANUAL) {
            /* WGATE-S8: an opaqueredirect may only
               answer a manual-redirect request;
               follow/error/navigate get a network
               error (navigation hard-fails, S7) */
            char buf[640];
            snprintf(buf, sizeof buf,
                     "respondWith opaqueredirect "
                     "blocked mode=%s url=%s",
                     mode, url);
            sw_host_marker(buf);
            JS_FreeValue(w->ctx, out);
            JS_FreeValue(w->ctx, ev);
            return sw_eq(mode, "navigate") ? -2 : -1;
        }
        if (r->wg_opaque &&
            !r->wg_opaqueredir &&
            !sw_eq(mode, "no-cors")) {
            /* WGATE-S6: an opaque response may only
               answer a no-cors request; cors /
               same-origin / navigate get a network
               error (the raw status/body never leak
               to the page) */
            char buf[640];
            snprintf(buf, sizeof buf,
                     "respondWith opaque blocked "
                     "mode=%s url=%s", mode, url);
            sw_host_marker(buf);
            JS_FreeValue(w->ctx, out);
            JS_FreeValue(w->ctx, ev);
            /* WGATE-S7: a navigation answered opaque
               is a hard failure (-2), never a network
               fallback; page fetch stays -1 (the
               record settles as a network error) */
            return sw_eq(mode, "navigate") ? -2 : -1;
        }
        if (r->wg_opaque) {
            /* WGATE-S6: the page receives the opaque
               filtered shape - status 0, no headers,
               no body; the caller marks its record
               opaque so type/url/ok/body mask too */
            *status = 0;
            *hdrs_out = (char *)malloc(1);
            *body_out = (char *)malloc(1);
            if (!*hdrs_out || !*body_out) {
                if (*hdrs_out)
                    free(*hdrs_out);
                if (*body_out)
                    free(*body_out);
                *hdrs_out = 0;
                *body_out = 0;
                JS_FreeValue(w->ctx, out);
                JS_FreeValue(w->ctx, ev);
                return -1;
            }
            (*hdrs_out)[0] = 0;
            (*body_out)[0] = 0;
            *hlen_out = 0;
            *blen_out = 0;
            if (opaque_out)
                *opaque_out = r->wg_opaqueredir
                                  ? 2 /* opaqueredirect */
                                  : 1;
            sw_host_marker(r->wg_opaqueredir
                               ? "respondWith "
                                 "opaqueredirect"
                               : "respondWith opaque");
            JS_FreeValue(w->ctx, out);
            JS_FreeValue(w->ctx, ev);
            return 1;
        }
        *status = r->status;
        hlen = sw_hdr_serialize(r->hdrs, hdrs,
                                (int)sizeof hdrs);
        if (hlen < 0)
            hlen = 0;
        *hdrs_out = (char *)malloc((size_t)hlen + 1);
        *body_out = (char *)malloc((size_t)r->blen + 1);
        if (!*hdrs_out || !*body_out) {
            if (*hdrs_out)
                free(*hdrs_out);
            if (*body_out)
                free(*body_out);
            *hdrs_out = 0;
            *body_out = 0;
            JS_FreeValue(w->ctx, out);
            JS_FreeValue(w->ctx, ev);
            return -1;
        }
        memcpy(*hdrs_out, hdrs, (size_t)hlen + 1);
        *hlen_out = hlen;
        memcpy(*body_out, r->body ? r->body : "",
               (size_t)r->blen);
        (*body_out)[r->blen] = 0;
        *blen_out = r->blen;
        JS_FreeValue(w->ctx, out);
        JS_FreeValue(w->ctx, ev);
        return 1;
    }
}

/* ---------- invoke wrappers (own stack) ---------- */
struct sw_call {
    int (*fn)(void *);
    void *arg;
    int rc;
};
static void sw_call_body(void *arg)
{
    struct sw_call *c = (struct sw_call *)arg;
    c->rc = c->fn(c->arg);
}
static int sw_call(int (*fn)(void *), void *arg)
{
    struct sw_call c;
    c.fn = fn;
    c.arg = arg;
    c.rc = -1;
    js_invoke((void *)sw_call_body, &c,
              (void *)(g_sw_stack + (1 << 20)));
    return c.rc;
}

/* ---------- navigation intercept (ui.c) ---------- */
struct sw_nav_args {
    const char *url;
};
static int sw_nav_inner(void *arg)
{
    const char *url = ((struct sw_nav_args *)arg)->url;
    int ri, wi, status = 0, hlen = 0, blen = 0, rc;
    char *hdrs = 0, *body = 0;
    char err[256];
    sw_scopy(g_page_url, url, SW_URL_MAX);
    g_page_controller = -1;
    if (!sw_secure_context(url))
        return -1;
    ri = sw_find_reg_for_url(url);
    if (ri < 0 || g_regs[ri].active < 0)
        return -1;
    wi = g_regs[ri].active;
    g_page_controller = wi;
    rc = sw_dispatch_fetch(wi, url, "GET", 0, 0, 0, 0,
                           "navigate", WG_CRED_INCLUDE,
                           WG_REDIR_FOLLOW, "document",
                           g_page_url, fm_page_policy(), 0,
                           &status,
                           &hdrs, &hlen, &body, &blen, 0);
    /* update check after the response is decided (the
       synchronous form of the async browser check); a
       failed check (offline) is ignored */
    sw_update_reg(ri, err, (int)sizeof err);
    if (rc != 1) {
        if (hdrs)
            free(hdrs);
        if (body)
            free(body);
        if (rc == -2) {
            sw_host_marker(
                "nav respondWith opaque hard fail");
            return -2; /* WGATE-S7: no fallback */
        }
        if (rc < 0)
            sw_host_marker(
                "nav respondWith failed, network fallback");
        return -1;
    }
    {
        int st = sw_host_synth_response(
            status, hdrs, hlen,
            (const unsigned char *)(body ? body : ""), blen);
        char buf[600];
        snprintf(buf, sizeof buf,
                 "nav intercepted status=%d url=%s", st, url);
        sw_host_marker(buf);
        free(hdrs);
        free(body);
        return st;
    }
}
int sw_nav_intercept(const char *url)
{
    struct sw_nav_args a;
    a.url = url;
    return sw_call(sw_nav_inner, &a);
}

/* PWA-S1: installability needs an ACTIVE worker covering
 * the manifest scope (ui.c asks; the registry lives here).
 * Load-on-demand so a boot-restored registration counts
 * even before any navigation this session. */
int sw_has_active_for(const char *url)
{
    int ri;
    sw_load_all();
    ri = sw_find_reg_for_url(url);
    return ri >= 0 && g_regs[ri].active >= 0;
}

/* ---------- page fetch/XHR intercept (jsrun.c) ---------- */
struct sw_page_fetch_args {
    const char *page_url, *url, *method, *hdrtext, *body;
    int blen;
    const char *ctype;
    const char *mode;
    int cred;
    int redir;
    const char *fm_init;
    int fm_pol;
    int fm_no_ref;
    int *status, *hlen, *blen_out;
    char **hdrs, **body_out;
    int *opaque_out;
};
static int sw_page_fetch_inner(void *arg)
{
    struct sw_page_fetch_args *a =
        (struct sw_page_fetch_args *)arg;
    int wi = -1;
    if (sw_eq(a->page_url, g_page_url))
        wi = g_page_controller;
    if (wi < 0) {
        /* tab restore / unknown page: derive from scope
           (stated approximation) */
        int ri = sw_find_reg_for_url(a->page_url);
        if (ri >= 0)
            wi = g_regs[ri].active;
    }
    if (wi < 0 || !g_workers[wi].used ||
        g_workers[wi].state != SW_W_ACTIVATED)
        return 0;
    return sw_dispatch_fetch(wi, a->url, a->method,
                             a->hdrtext, a->body, a->blen,
                             a->ctype,
                             a->mode ? a->mode : "cors",
                             a->cred, a->redir,
                             "", a->fm_init, a->fm_pol,
                             a->fm_no_ref,
                             a->status, a->hdrs, a->hlen,
                             a->body_out, a->blen_out,
                             a->opaque_out);
}
int sw_page_fetch_c(const char *page_url, const char *url,
                    const char *method, const char *hdrtext,
                    const char *body, int blen,
                    const char *ctype, const char *mode,
                    int cred, int redir,
                    const char *fm_init, int fm_pol,
                    int fm_no_ref, int *status,
                    char **hdrs, int *hlen, char **body_out,
                    int *blen_out, int *opaque_out)
{
    struct sw_page_fetch_args a;
    a.page_url = page_url;
    a.url = url;
    a.method = method;
    a.hdrtext = hdrtext;
    a.body = body;
    a.blen = blen;
    a.ctype = ctype;
    a.mode = mode;
    a.cred = cred;
    a.redir = redir;
    a.fm_init = fm_init;
    a.fm_pol = fm_pol;
    a.fm_no_ref = fm_no_ref;
    a.status = status;
    a.hdrs = hdrs;
    a.hlen = hlen;
    a.body_out = body_out;
    a.blen_out = blen_out;
    a.opaque_out = opaque_out;
    return sw_call(sw_page_fetch_inner, &a);
}
int sw_page_controlled_c(const char *page_url)
{
    if (sw_eq(page_url, g_page_url))
        return g_page_controller >= 0;
    {
        int ri = sw_find_reg_for_url(page_url);
        return ri >= 0 && g_regs[ri].active >= 0;
    }
}

/* ---------- register / update / unregister ---------- */
struct sw_register_args {
    const char *page_url, *script_in, *scope_in;
    int *out_reg;
    char *err;
    int errcap;
};
static int sw_register_inner(void *arg)
{
    struct sw_register_args *a =
        (struct sw_register_args *)arg;
    char script_url[SW_URL_MAX], scope[SW_URL_MAX];
    char page_origin[320], script_origin[320];
    char spath[SW_URL_MAX], defscope_path[SW_URL_MAX];
    int ri, i, last_slash;
    if (!sw_secure_context(a->page_url)) {
        sw_scopy(a->err, "not a secure context", a->errcap);
        return -1;
    }
    if (sw_host_resolve(a->page_url, a->script_in,
                        script_url, SW_URL_MAX) != 0) {
        sw_scopy(a->err, "bad script URL", a->errcap);
        return -1;
    }
    sw_origin_of(a->page_url, page_origin, 320);
    sw_origin_of(script_url, script_origin, 320);
    if (!sw_eq(page_origin, script_origin)) {
        sw_scopy(a->err, "script not same-origin",
                 a->errcap);
        return -1;
    }
    /* default scope = script directory */
    sw_path_only(script_url, spath, SW_URL_MAX);
    last_slash = -1;
    for (i = 0; spath[i]; i++)
        if (spath[i] == '/')
            last_slash = i;
    if (last_slash < 0)
        last_slash = 0;
    memcpy(defscope_path, spath, (size_t)last_slash + 1);
    defscope_path[last_slash + 1] = 0;
    if (a->scope_in && a->scope_in[0]) {
        char scope_origin[320], scope_path[SW_URL_MAX];
        if (sw_host_resolve(a->page_url, a->scope_in, scope,
                            SW_URL_MAX) != 0) {
            sw_scopy(a->err, "bad scope URL", a->errcap);
            return -1;
        }
        sw_origin_of(scope, scope_origin, 320);
        sw_path_only(scope, scope_path, SW_URL_MAX);
        if (!sw_eq(scope_origin, page_origin)) {
            sw_scopy(a->err, "scope not same-origin",
                     a->errcap);
            return -1;
        }
        if (!sw_starts(scope_path, defscope_path)) {
            sw_scopy(a->err,
                     "scope outside script directory",
                     a->errcap);
            return -1;
        }
        /* normalize scope to origin+path */
        snprintf(scope, SW_URL_MAX, "%s%s", scope_origin,
                 scope_path);
    } else {
        snprintf(scope, SW_URL_MAX, "%s%s", script_origin,
                 defscope_path);
    }
    ri = sw_find_reg_scope(scope);
    if (ri < 0) {
        for (i = 0; i < SW_MAX_REG; i++)
            if (!g_regs[i].used)
                break;
        if (i >= SW_MAX_REG) {
            sw_scopy(a->err, "too many registrations",
                     a->errcap);
            return -1;
        }
        ri = i;
        memset(&g_regs[ri], 0, sizeof g_regs[ri]);
        g_regs[ri].used = 1;
        sw_scopy(g_regs[ri].scope, scope, SW_URL_MAX);
        sw_scopy(g_regs[ri].origin, page_origin, 320);
        g_regs[ri].active = -1;
        g_regs[ri].waiting = -1;
        g_regs[ri].installing = -1;
    }
    *a->out_reg = ri;
    {
        char buf[700];
        snprintf(buf, sizeof buf, "register scope=%s script=%s",
                 scope, script_url);
        sw_host_marker(buf);
    }
    if (sw_fetch_and_install(ri, script_url, a->err,
                             a->errcap) != 0) {
        /* a brand-new registration that never got a
           worker is removed again (browser behavior) */
        if (g_regs[ri].active < 0 &&
            g_regs[ri].waiting < 0 &&
            g_regs[ri].installing < 0) {
            g_regs[ri].used = 0;
            sw_persist_regs();
        }
        return -1;
    }
    sw_persist_regs();
    return 0;
}
int sw_register_c(const char *page_url, const char *script_in,
                  const char *scope_in, int *out_reg,
                  char *err, int errcap)
{
    struct sw_register_args a;
    a.page_url = page_url;
    a.script_in = script_in;
    a.scope_in = scope_in;
    a.out_reg = out_reg;
    a.err = err;
    a.errcap = errcap;
    return sw_call(sw_register_inner, &a);
}
struct sw_update_args {
    int ri;
    char *err;
    int errcap;
};
static int sw_update_inner(void *arg)
{
    struct sw_update_args *a = (struct sw_update_args *)arg;
    return sw_update_reg(a->ri, a->err, a->errcap);
}
int sw_update_c(int ri, char *err, int errcap)
{
    struct sw_update_args a;
    a.ri = ri;
    a.err = err;
    a.errcap = errcap;
    return sw_call(sw_update_inner, &a);
}
struct sw_unreg_args {
    int ri;
};
static int sw_unreg_inner(void *arg)
{
    int ri = ((struct sw_unreg_args *)arg)->ri;
    int i;
    if (!g_regs[ri].used)
        return 0;
    for (i = 0; i < SW_MAX_WORKER; i++)
        if (g_workers[i].used && g_workers[i].reg == ri) {
            int j;
            sw_free_realm(i);
            if (g_workers[i].script)
                free(g_workers[i].script);
            for (j = 0; j < g_workers[i].nimports; j++)
                free(g_workers[i].imports[j].body);
            memset(&g_workers[i], 0, sizeof g_workers[i]);
        }
    {
        char key[8];
        snprintf(key, sizeof key, "swi%d", ri);
        sw_host_kv_del(key);
    }
    if (g_page_controller >= 0 &&
        !g_workers[g_page_controller].used)
        g_page_controller = -1;
    g_regs[ri].used = 0;
    sw_host_marker("unregister");
    sw_persist_regs();
    return 1;
}
int sw_unregister_c(int ri)
{
    struct sw_unreg_args a;
    a.ri = ri;
    return sw_call(sw_unreg_inner, &a);
}
struct sw_msg_args {
    int wi;
    const char *json;
};
static int sw_msg_inner(void *arg)
{
    struct sw_msg_args *a = (struct sw_msg_args *)arg;
    struct sw_worker *w = &g_workers[a->wi];
    struct sw_dispatch d;
    JSValue ev, data;
    if (!w->used || sw_ensure_realm(a->wi) != 0)
        return -1;
    ev = sw_make_event(w->ctx, "message");
    data = JS_ParseJSON(w->ctx, a->json, strlen(a->json),
                        "<msg>");
    if (JS_IsException(data)) {
        JSValue e = JS_GetException(w->ctx);
        JS_FreeValue(w->ctx, e);
        data = JS_NULL;
    }
    JS_SetPropertyStr(w->ctx, ev, "data", data);
    JS_SetPropertyStr(w->ctx, ev, "source",
                      sw_client_wrap(w->ctx, a->wi));
    JS_SetPropertyStr(w->ctx, ev, "ports",
                      JS_NewArray(w->ctx));
    sw_fire(a->wi, 3, ev, &d);
    JS_FreeValue(w->ctx, ev);
    return 0;
}
int sw_post_message_c(int wi, const char *json)
{
    struct sw_msg_args a;
    a.wi = wi;
    a.json = json;
    return sw_call(sw_msg_inner, &a);
}

/* NOTIF-S1: notificationclick/notificationclose dispatch
   (called from notif.c main-loop pump).  kind 0 click
   1 close.  The event carries a Notification object
   (notif.c builder) + action; waitUntil pumps as usual.
   No active worker for the scope: dropped, stated. */
struct sw_notif_args {
    char scope[SW_URL_MAX];
    char action[64];
    char title[160];
    char body[320];
    char tag[96];
    char icon[512];
    char badge[512];
    char data[1024];
    int kind, id;
};
static int sw_notif_inner(void *arg)
{
    struct sw_notif_args *a = (struct sw_notif_args *)arg;
    int ri = -1, wi, i;
    struct sw_dispatch d;
    JSValue ev;
    for (i = 0; i < SW_MAX_REG; i++)
        if (g_regs[i].used &&
            sw_eq(g_regs[i].scope, a->scope)) {
            ri = i;
            break;
        }
    if (ri < 0 || g_regs[ri].active < 0) {
        sw_host_marker("notif event dropped (no active "
                       "worker)");
        return -1;
    }
    wi = g_regs[ri].active;
    if (sw_ensure_realm(wi) != 0)
        return -1;
    ev = sw_make_event(g_workers[wi].ctx,
                       a->kind ? "notificationclose"
                               : "notificationclick");
    JS_SetPropertyStr(
        g_workers[wi].ctx, ev, "notification",
        notif_wrap_snapshot(g_workers[wi].ctx,
                            g_workers[wi].rt, a->id,
                            a->title, a->body, a->tag,
                            a->icon, a->badge, a->data));
    JS_SetPropertyStr(g_workers[wi].ctx, ev, "action",
                      JS_NewString(g_workers[wi].ctx,
                                   a->action));
    sw_fire(wi, a->kind ? 5 : 4, ev, &d);
    JS_FreeValue(g_workers[wi].ctx, ev);
    return 0;
}
int sw_notif_event_c(const char *scope, int kind, int id,
                     const char *action, const char *title,
                     const char *body, const char *tag,
                     const char *icon, const char *badge,
                     const char *data)
{
    struct sw_notif_args a;
    sw_scopy(a.scope, scope, SW_URL_MAX);
    sw_scopy(a.action, action ? action : "", 64);
    sw_scopy(a.title, title ? title : "", 160);
    sw_scopy(a.body, body ? body : "", 320);
    sw_scopy(a.tag, tag ? tag : "", 96);
    sw_scopy(a.icon, icon ? icon : "", 512);
    sw_scopy(a.badge, badge ? badge : "", 512);
    sw_scopy(a.data, data ? data : "null", 1024);
    a.kind = kind;
    a.id = id;
    return sw_call(sw_notif_inner, &a);
}

/* BGSYNC-S1: sync/periodicsync/backgroundfetch*
   dispatch (called from the ui.c host pump).  kind:
   0 sync (tag + lastChance), 1 periodicsync (tag),
   2 backgroundfetchsuccess, 3 backgroundfetchfail,
   4 backgroundfetchabort, 5 backgroundfetchclick
   (fetch_idx -> event.registration).  Returns 0 ok,
   1 listener/waitUntil failure, -1 no active worker
   for the scope (host keeps the tag queued). */
struct sw_bgsync_args {
    char scope[SW_URL_MAX];
    char tag[96];
    int kind, last_chance, fetch_idx;
};
static int sw_bgsync_inner(void *arg)
{
    struct sw_bgsync_args *a = (struct sw_bgsync_args *)arg;
    static const char *evnames[6] = {
        "sync", "periodicsync", "backgroundfetchsuccess",
        "backgroundfetchfail", "backgroundfetchabort",
        "backgroundfetchclick"};
    int ri = -1, wi, i, rc;
    struct sw_dispatch d;
    JSValue ev;
    for (i = 0; i < SW_MAX_REG; i++)
        if (g_regs[i].used &&
            sw_eq(g_regs[i].scope, a->scope)) {
            ri = i;
            break;
        }
    if (ri < 0 || g_regs[ri].active < 0) {
        sw_host_marker("bgsync event deferred (no active "
                       "worker)");
        return -1;
    }
    wi = g_regs[ri].active;
    if (sw_ensure_realm(wi) != 0)
        return -1;
    ev = sw_make_event(g_workers[wi].ctx, evnames[a->kind]);
    if (a->kind <= 1)
        JS_SetPropertyStr(g_workers[wi].ctx, ev, "tag",
                          JS_NewString(g_workers[wi].ctx,
                                       a->tag));
    if (a->kind == 0)
        JS_SetPropertyStr(g_workers[wi].ctx, ev,
                          "lastChance",
                          JS_NewBool(g_workers[wi].ctx,
                                     a->last_chance));
    if (a->kind >= 2)
        JS_SetPropertyStr(
            g_workers[wi].ctx, ev, "registration",
            bgsync_wrap_fetch(g_workers[wi].ctx,
                              g_workers[wi].rt,
                              a->fetch_idx));
    rc = sw_fire(wi, 6 + a->kind, ev, &d);
    JS_FreeValue(g_workers[wi].ctx, ev);
    return rc == 0 ? 0 : 1;
}
int sw_bgsync_event_c(const char *scope, int kind,
                      const char *tag, int last_chance,
                      int fetch_idx)
{
    struct sw_bgsync_args a;
    sw_scopy(a.scope, scope, SW_URL_MAX);
    sw_scopy(a.tag, tag ? tag : "", 96);
    a.kind = kind;
    a.last_chance = last_chance;
    a.fetch_idx = fetch_idx;
    return sw_call(sw_bgsync_inner, &a);
}

/* ---------- info API (jsrun.c) ---------- */
int sw_reg_nth_c(int nth)
{
    int i;
    for (i = 0; i < SW_MAX_REG; i++)
        if (g_regs[i].used && nth-- == 0)
            return i;
    return -1;
}
int sw_reg_info_c(int ri, char *scope, int scap, int *active,
                  int *waiting, int *installing)
{
    if (ri < 0 || ri >= SW_MAX_REG || !g_regs[ri].used)
        return -1;
    sw_scopy(scope, g_regs[ri].scope, scap);
    *active = g_regs[ri].active;
    *waiting = g_regs[ri].waiting;
    *installing = g_regs[ri].installing;
    return 0;
}
int sw_worker_info_c(int wi, char *script_url, int cap,
                     char *state, int scap)
{
    if (wi < 0 || wi >= SW_MAX_WORKER ||
        !g_workers[wi].used)
        return -1;
    sw_scopy(script_url, g_workers[wi].script_url, cap);
    sw_scopy(state, sw_state_name(g_workers[wi].state), scap);
    return 0;
}
int sw_find_reg_for_url_c(const char *url)
{
    return sw_find_reg_for_url(url);
}
int sw_controller_c(const char *page_url, char *script_url,
                    int cap)
{
    int wi = -1;
    if (sw_eq(page_url, g_page_url))
        wi = g_page_controller;
    if (wi < 0) {
        int ri = sw_find_reg_for_url(page_url);
        if (ri >= 0)
            wi = g_regs[ri].active;
    }
    if (wi < 0 || !g_workers[wi].used)
        return -1;
    if (script_url && cap > 0)
        sw_scopy(script_url, g_workers[wi].script_url, cap);
    return wi;
}
void sw_origin_c(const char *url, char *out, int cap)
{
    sw_origin_of(url, out, cap);
}

/* ---------- load (ui.c boot) ---------- */
struct sw_load_args {
    int dummy;
};
static int sw_load_inner(void *arg)
{
    static unsigned char buf[SW_SER_MAX];
    int len, i, nreg = 0, ncache = 0, nentry = 0;
    (void)arg;
    if (g_sw_loaded)
        return 0;
    g_sw_loaded = 1;
    for (i = 0; i < SW_MAX_REG; i++) {
        g_regs[i].active = -1;
        g_regs[i].waiting = -1;
        g_regs[i].installing = -1;
    }
    len = sw_host_kv_get("swreg", buf, SW_SER_MAX);
    if (len > 0) {
        struct sw_rdr r = {buf, len, 0, 0};
        int ver = sw_r8(&r), n = sw_r8(&r), k;
        if (ver == 1 && n <= SW_MAX_REG) {
            for (k = 0; k < n && !r.err; k++) {
                struct sw_reg *g = &g_regs[k];
                int slot;
                memset(g, 0, sizeof *g);
                g->active = -1;
                g->waiting = -1;
                g->installing = -1;
                sw_rstr(&r, g->scope, SW_URL_MAX);
                sw_rstr(&r, g->origin, 320);
                g->claimed = sw_r8(&r);
                for (slot = 0; slot < 3 && !r.err; slot++) {
                    int present = sw_r8(&r);
                    int wi;
                    struct sw_worker *w;
                    if (!present)
                        continue;
                    wi = sw_alloc_worker();
                    if (wi < 0) {
                        r.err = 1;
                        break;
                    }
                    w = &g_workers[wi];
                    memset(w, 0, sizeof *w);
                    w->used = 1;
                    w->reg = k;
                    w->state = sw_r8(&r);
                    sw_rstr(&r, w->script_url, SW_URL_MAX);
                    w->script = sw_rblob(&r, &w->script_len);
                    if (slot == 0)
                        g->active = wi;
                    else if (slot == 1)
                        g->waiting = wi;
                    else
                        g->installing = wi;
                }
                if (!r.err) {
                    g->used = 1;
                    nreg++;
                    /* an installing worker at shutdown is
                       redundant after restart */
                    if (g->installing >= 0) {
                        int wi = g->installing;
                        g->installing = -1;
                        g_workers[wi].state = SW_W_REDUNDANT;
                    }
                }
            }
        }
        if (r.err)
            sw_host_marker("load regs bad");
    }
    /* WGATE-S9: reattach persisted imports to the
       active worker whose main script they were
       recorded under (URL+length tag) */
    for (i = 0; i < SW_MAX_REG; i++) {
        char key[8];
        struct sw_rdr r;
        struct sw_worker *w;
        char surl[SW_URL_MAX];
        int slen, ni, j;
        if (!g_regs[i].used || g_regs[i].active < 0)
            continue;
        w = &g_workers[g_regs[i].active];
        snprintf(key, sizeof key, "swi%d", i);
        len = sw_host_kv_get(key, buf, SW_SER_MAX);
        if (len <= 0)
            continue;
        r.buf = buf; r.len = len; r.pos = 0; r.err = 0;
        if (sw_r8(&r) != 1)
            continue;
        sw_rstr(&r, surl, SW_URL_MAX);
        slen = sw_r32(&r);
        ni = sw_r8(&r);
        if (r.err || !sw_eq(surl, w->script_url) ||
            slen != w->script_len || ni > 8)
            continue;
        for (j = 0; j < ni && !r.err; j++) {
            int k = w->nimports;
            if (k >= 8)
                break;
            sw_rstr(&r, w->imports[k].url, SW_URL_MAX);
            sw_rstr(&r, w->imports[k].final_url,
                    SW_URL_MAX);
            w->imports[k].body =
                sw_rblob(&r, &w->imports[k].blen);
            if (!r.err)
                w->nimports++;
        }
        if (w->nimports)
            sw_host_marker("load imports ok");
    }
    {
        int slot;
        for (slot = 0; slot < SW_MAX_CACHES; slot++) {
            char key[8];
            struct sw_rdr r;
            int ver, ne, j;
            struct sw_cache *c;
            snprintf(key, sizeof key, "swc%d", slot);
            len = sw_host_kv_get(key, buf, SW_SER_MAX);
            if (len <= 0)
                continue;
            r.buf = buf;
            r.len = len;
            r.pos = 0;
            r.err = 0;
            ver = sw_r8(&r);
            c = &g_caches[slot];
            memset(c, 0, sizeof *c);
            sw_rstr(&r, c->origin, 320);
            sw_rstr(&r, c->name, 128);
            c->seq = g_cache_seq++;
            ne = sw_r16(&r);
            for (j = 0; j < ne && !r.err; j++) {
                int ei;
                struct sw_entry *e;
                for (ei = 0; ei < SW_MAX_ENTRIES; ei++)
                    if (!g_entries[ei].used)
                        break;
                if (ei >= SW_MAX_ENTRIES) {
                    r.err = 1;
                    break;
                }
                e = &g_entries[ei];
                memset(e, 0, sizeof *e);
                sw_rstr(&r, e->url, SW_URL_MAX);
                e->status = sw_r16(&r);
                if (ver == 2)
                    e->opaque = sw_r8(&r) ? 1 : 0;
                e->hdrs = sw_rblob(&r, &e->hlen);
                e->body = sw_rblob(&r, &e->blen);
                if (!r.err) {
                    e->used = 1;
                    e->cache = slot;
                    e->seq = g_entry_seq++;
                    nentry++;
                }
            }
            if ((ver == 1 || ver == 2) && !r.err) {
                c->used = 1;
                ncache++;
            } else {
                sw_host_marker("load cache bad");
            }
        }
    }
    {
        char mbuf[128];
        snprintf(mbuf, sizeof mbuf,
                 "load regs=%d caches=%d entries=%d", nreg,
                 ncache, nentry);
        sw_host_marker(mbuf);
    }
    /* waiting with no active activates at load */
    for (i = 0; i < SW_MAX_REG; i++) {
        if (g_regs[i].used && g_regs[i].active < 0 &&
            g_regs[i].waiting >= 0)
            sw_activate(i, g_regs[i].waiting);
    }
    return 0;
}
void sw_load_all(void)
{
    struct sw_load_args a;
    a.dummy = 0;
    sw_call(sw_load_inner, &a);
}
