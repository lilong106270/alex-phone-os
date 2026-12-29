/* H3-S1: QUIC + HTTP/3 + WebTransport subset (BUILD_UI
 * only), beside rtc.c in the float group.
 *
 * What is real here, end to end, in the guest:
 *   - The quic.h pure core: QUIC v1 client and server
 *     (Initial/Handshake/1-RTT, TLS 1.3 handshake over
 *     CRYPTO frames, stream multiplexing, flow control,
 *     ACK ranges, packet-threshold + PTO loss recovery,
 *     key update, path validation/migration, Retry,
 *     version negotiation parsing), HTTP/3 (control
 *     stream, SETTINGS, HEADERS/DATA, GOAWAY) and QPACK
 *     (static + dynamic table, blocked field sections,
 *     Huffman).  Host-verified against RFC 9001 appendix
 *     A and RFC 9204 appendix B (tools/quic_test.c).
 *   - WebTransport JS client subset: ready/closed,
 *     datagrams readable/writable, bidirectional and
 *     unidirectional streams, incoming streams, close.
 *     Hosts are IP literals or localhost in this subset
 *     (no DNS bridge is exposed to this unit; stated).
 *   - A loopback H3/WebTransport origin endpoint on
 *     127.0.0.1:4433 (test PKI certificate, SAN
 *     IP:127.0.0.1 + DNS:localhost) serving WT echo and
 *     H3 fixture resources.  This is a test origin for
 *     the guest-internal dual-endpoint loopback
 *     acceptance (the RTC-S1 shape), not a general
 *     server API; the sandbox host refuses UDP, so a
 *     host-side or public QUIC peer cannot be reached
 *     from the guest here -- that leg is
 *     environment-listed, never claimed.
 *   - The browser fetch path upgrades to HTTP/3 via
 *     Alt-Svc discovery in ui.c (same core, client
 *     role, response synthesized to HTTP/1.1 shape).
 *
 * Caps, stated: 2 WebTransport sessions/page, 8 WT
 * streams/session, datagram <= 1200 bytes, one origin
 * connection at a time.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include "quickjs.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
#include "tls.h"
#include "http2.h" /* Huffman codec for QPACK */
#include "quic.h"
#include "tls_root_ca.h"
#include "tls_roots_pub.h"

extern u64 js_host_millis(void);
extern u64 js_host_epoch_ms(void);
extern void js_host_marker(const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);
extern unsigned js_host_rtc_local_ip(void);
extern int js_host_rtc_udp_send(int sport, unsigned dst,
                                int dport,
                                const unsigned char *data,
                                int len);
extern int js_host_rtc_udp_poll(int lport, unsigned *src,
                                int *sport,
                                unsigned char *buf, int cap);
extern void js_host_rtc_rng(unsigned char *buf, int len);

static void h3_marker(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    js_host_marker(buf);
}

/* test material only: the TLS-S1 srv-ec certificate
   (SAN IP:127.0.0.1, DNS:localhost) and its P-256 key,
   for the loopback origin endpoint */
static const u8 H3_ORIGIN_CERT[636] = {
    0x30, 0x82, 0x02, 0x78, 0x30, 0x82, 0x01, 0x60, 0xa0, 0x03, 0x02, 0x01,
    0x02, 0x02, 0x02, 0x10, 0x02, 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48,
    0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b, 0x05, 0x00, 0x30, 0x20, 0x31, 0x1e,
    0x30, 0x1c, 0x06, 0x03, 0x55, 0x04, 0x03, 0x0c, 0x15, 0x41, 0x6c, 0x65,
    0x78, 0x20, 0x50, 0x68, 0x6f, 0x6e, 0x65, 0x20, 0x4f, 0x53, 0x20, 0x54,
    0x65, 0x73, 0x74, 0x20, 0x43, 0x41, 0x30, 0x1e, 0x17, 0x0d, 0x32, 0x35,
    0x30, 0x31, 0x30, 0x31, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x5a, 0x17,
    0x0d, 0x33, 0x35, 0x30, 0x31, 0x30, 0x31, 0x30, 0x30, 0x30, 0x30, 0x30,
    0x30, 0x5a, 0x30, 0x14, 0x31, 0x12, 0x30, 0x10, 0x06, 0x03, 0x55, 0x04,
    0x03, 0x0c, 0x09, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x68, 0x6f, 0x73, 0x74,
    0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02,
    0x01, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0x03,
    0x42, 0x00, 0x04, 0x4a, 0x95, 0x0a, 0xe2, 0xbd, 0xd3, 0xc0, 0x1c, 0xa5,
    0xfa, 0xd9, 0xf1, 0x25, 0x41, 0x7e, 0x14, 0x87, 0x31, 0x78, 0x54, 0x48,
    0x3e, 0xdb, 0x42, 0x6a, 0x4f, 0xb8, 0xab, 0xbd, 0x54, 0x86, 0xff, 0x3e,
    0xd2, 0x09, 0xe6, 0xc3, 0x3e, 0xee, 0x8c, 0x48, 0x9a, 0x83, 0x4d, 0xf6,
    0x5c, 0x25, 0x19, 0xb9, 0x79, 0xff, 0x25, 0x88, 0xdb, 0xf4, 0x97, 0x42,
    0x11, 0xc1, 0xac, 0x55, 0xb8, 0xe5, 0x37, 0xa3, 0x81, 0x92, 0x30, 0x81,
    0x8f, 0x30, 0x0c, 0x06, 0x03, 0x55, 0x1d, 0x13, 0x01, 0x01, 0xff, 0x04,
    0x02, 0x30, 0x00, 0x30, 0x0e, 0x06, 0x03, 0x55, 0x1d, 0x0f, 0x01, 0x01,
    0xff, 0x04, 0x04, 0x03, 0x02, 0x05, 0xa0, 0x30, 0x13, 0x06, 0x03, 0x55,
    0x1d, 0x25, 0x04, 0x0c, 0x30, 0x0a, 0x06, 0x08, 0x2b, 0x06, 0x01, 0x05,
    0x05, 0x07, 0x03, 0x01, 0x30, 0x1a, 0x06, 0x03, 0x55, 0x1d, 0x11, 0x04,
    0x13, 0x30, 0x11, 0x87, 0x04, 0x7f, 0x00, 0x00, 0x01, 0x82, 0x09, 0x6c,
    0x6f, 0x63, 0x61, 0x6c, 0x68, 0x6f, 0x73, 0x74, 0x30, 0x1d, 0x06, 0x03,
    0x55, 0x1d, 0x0e, 0x04, 0x16, 0x04, 0x14, 0x8e, 0x99, 0xc2, 0xd1, 0xda,
    0x08, 0xe7, 0xfd, 0x9f, 0x2d, 0xe6, 0x61, 0xa8, 0x1d, 0xa5, 0xfe, 0x33,
    0xae, 0x3a, 0x24, 0x30, 0x1f, 0x06, 0x03, 0x55, 0x1d, 0x23, 0x04, 0x18,
    0x30, 0x16, 0x80, 0x14, 0x67, 0x4b, 0x04, 0xd3, 0xc4, 0x61, 0xc6, 0x1c,
    0x27, 0xbe, 0x38, 0xa6, 0x6a, 0xfd, 0x36, 0x20, 0x12, 0xbe, 0xaf, 0x4b,
    0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01,
    0x0b, 0x05, 0x00, 0x03, 0x82, 0x01, 0x01, 0x00, 0xa4, 0x04, 0xe0, 0xf7,
    0x01, 0xb7, 0x73, 0x4a, 0xec, 0x0d, 0x70, 0xce, 0xae, 0xc0, 0xa5, 0x7a,
    0xcc, 0x37, 0xc0, 0xd3, 0x17, 0x41, 0x13, 0x00, 0x8a, 0x2c, 0x1f, 0xc2,
    0x5a, 0x93, 0x38, 0x58, 0xc5, 0xa0, 0xa6, 0xff, 0xb5, 0xab, 0x30, 0xd8,
    0x69, 0x7e, 0x19, 0xa9, 0xcd, 0x2c, 0xab, 0x98, 0xdb, 0x4b, 0xed, 0x31,
    0xfc, 0x24, 0xf9, 0x5b, 0xd7, 0x25, 0x45, 0x14, 0xd8, 0x33, 0xdf, 0x63,
    0xc1, 0xc0, 0xed, 0x15, 0xa2, 0xce, 0x55, 0x5d, 0x91, 0x6e, 0xc7, 0x05,
    0x0c, 0x8a, 0x7d, 0x02, 0x27, 0xcb, 0x39, 0x96, 0x07, 0x3c, 0xd6, 0xdf,
    0x66, 0xac, 0x57, 0x67, 0xca, 0xe6, 0x6e, 0x79, 0x79, 0xad, 0x92, 0x61,
    0x07, 0x72, 0x84, 0xf4, 0xee, 0x80, 0x64, 0x49, 0xbb, 0x75, 0xfd, 0x34,
    0x2d, 0x03, 0x46, 0x9b, 0x39, 0xe6, 0x9b, 0x7c, 0x60, 0x59, 0x06, 0x71,
    0x8e, 0x13, 0x92, 0x12, 0x40, 0xac, 0x19, 0x25, 0xad, 0x18, 0x41, 0xaf,
    0xd6, 0x28, 0x7e, 0x73, 0x83, 0x2a, 0x7a, 0x4d, 0xda, 0x69, 0xd9, 0x52,
    0xb3, 0xf8, 0x7c, 0xa2, 0xd5, 0x67, 0x50, 0x71, 0x19, 0x3f, 0x43, 0x75,
    0x1d, 0x94, 0x95, 0xb4, 0x90, 0x9a, 0xe8, 0xe2, 0x5f, 0xb2, 0x12, 0x0a,
    0xaa, 0x51, 0x47, 0x54, 0x1a, 0x9a, 0xf8, 0xb4, 0xc1, 0x99, 0x85, 0xa0,
    0xff, 0xad, 0x0f, 0x6b, 0x03, 0xb5, 0xa8, 0xf4, 0xc7, 0xbe, 0x88, 0x7c,
    0x04, 0x78, 0x31, 0x04, 0xaf, 0x95, 0xa9, 0x6b, 0x0a, 0xbc, 0x59, 0x08,
    0x0a, 0x9a, 0x06, 0xc7, 0x27, 0xe6, 0x34, 0x76, 0x21, 0x27, 0xa4, 0x0c,
    0x06, 0xfd, 0xb7, 0x20, 0x59, 0xb3, 0x50, 0xd2, 0x67, 0x09, 0x28, 0x5d,
    0x80, 0x45, 0x3e, 0x58, 0x15, 0xad, 0x26, 0x3f, 0xa7, 0x0a, 0x4f, 0xc8,
    0x82, 0xf8, 0x3f, 0x14, 0x04, 0x6c, 0x30, 0x2e, 0x7f, 0x45, 0x27, 0x17,
};
static const u8 H3_ORIGIN_PRIV[32] = {
    0x38, 0x5e, 0x94, 0x7a, 0xe3, 0x43, 0x0a, 0xc5, 0x9f, 0xd6, 0xd3, 0xe2,
    0xa9, 0x81, 0x31, 0xf8, 0xa4, 0x2f, 0x35, 0x5c, 0x42, 0x33, 0xee, 0x4c,
    0x3f, 0x87, 0xaf, 0xc0, 0x4b, 0xdc, 0xd2, 0x49,
};

#define WT_MAX 2
#define WT_STREAMS 8
#define WT_RX_CAP 8192
#define H3_ORIGIN_PORT 4433

struct wt_stream {
    int used;
    u64 sid;
    int bidi;
    int incoming;
    u8 rx[WT_RX_CAP];
    int rx_len;      /* buffered, unread */
    int rx_fin;
    int read_pending;
    JSValue read_resolve, read_reject;
    JSValue self;    /* stream object (bidi) */
};

struct wt_sess {
    int used;
    int id;
    struct q_conn conn;
    struct q_cfg cfg;
    u64 start_ms;
    int sport;
    u32 dst;
    int dport;
    char host[128];
    char path[256];
    int state; /* 0 connecting 1 ready 2 closed 3 failed */
    u64 session_id;
    JSValue self;
    JSValue ready_resolve, ready_reject;
    JSValue closed_resolve, closed_reject;
    int ready_pending, closed_pending;
    /* datagram rx queue */
    u8 dgram[8][1200];
    int dgram_len[8];
    int dgram_head, dgram_count;
    int dgram_read_pending;
    JSValue dgram_resolve, dgram_reject;
    struct wt_stream streams[WT_STREAMS];
    /* incoming stream queues (sids) */
    u64 in_bidi[8];
    int in_bidi_head, in_bidi_count;
    int in_bidi_pending;
    JSValue in_bidi_resolve, in_bidi_reject;
    u64 in_uni[8];
    int in_uni_head, in_uni_count;
    int in_uni_pending;
    JSValue in_uni_resolve, in_uni_reject;
    /* create-stream promise awaiting sid assignment */
    int create_pending; /* 1 bidi 2 uni */
    JSValue create_resolve, create_reject;
    char fail_reason[96];
};

static struct {
    JSContext *ctx;
    struct wt_sess sess[WT_MAX];
    /* loopback origin */
    struct q_conn origin;
    struct q_cfg origin_cfg;
    int origin_used;
    u32 origin_peer;
    int origin_peer_port;
    u64 origin_session;
    int origin_wt;
    long origin_uni_bytes;
} H;

/* ---------- transport glue ---------- */

static int wt_send_dgram(void *ctx, const u8 *data, int len)
{
    struct wt_sess *s = ctx;
    return js_host_rtc_udp_send(s->sport, s->dst, s->dport,
                                data, len) < 0 ? -1 : 0;
}
static int origin_send_dgram(void *ctx, const u8 *data,
                             int len)
{
    (void)ctx;
    return js_host_rtc_udp_send(H3_ORIGIN_PORT,
                                H.origin_peer,
                                H.origin_peer_port,
                                data, len) < 0 ? -1 : 0;
}
static void h3_rand(void *ctx, u8 *buf, int len)
{
    (void)ctx;
    js_host_rtc_rng(buf, len);
}
static long long h3_now_epoch(void *ctx)
{
    (void)ctx;
    return (long long)(js_host_epoch_ms() / 1000);
}

/* ---------- promise settlement (burst) ---------- */

struct settle_job {
    JSValue resolve, reject;
    int is_reject;
    int kind; /* 0 undefined 1 bytes 2 stream-obj 3 text */
    u8 *data;
    int dlen;
    int sess, stream; /* for kind 2 */
    int done;         /* reader result done flag */
    char text[128];
};
#define SETTLE_Q 32
static struct settle_job settle_q[SETTLE_Q];
static int settle_head, settle_count;

static void queue_settle(struct settle_job *j)
{
    if (settle_count >= SETTLE_Q) {
        JS_FreeValue(H.ctx, j->resolve);
        JS_FreeValue(H.ctx, j->reject);
        free(j->data);
        h3_marker("h3 settle queue full");
        return;
    }
    settle_q[(settle_head + settle_count) % SETTLE_Q] = *j;
    settle_count++;
}

static JSValue wt_stream_obj(JSContext *ctx, int sess,
                             int stream);
static JSValue wt_reader_result(JSContext *ctx,
                                const u8 *data, int len,
                                int done)
{
    JSValue o = JS_NewObject(ctx);
    if (done) {
        JS_SetPropertyStr(ctx, o, "value", JS_UNDEFINED);
    } else {
        JSValue ab = JS_NewArrayBufferCopy(ctx, data, len);
        JSValue u8a;
        /* wrap as Uint8Array via the global constructor */
        JSValue glob = JS_GetGlobalObject(ctx);
        JSValue ctor = JS_GetPropertyStr(ctx, glob,
                                         "Uint8Array");
        u8a = JS_CallConstructor(ctx, ctor, 1, &ab);
        JS_FreeValue(ctx, ab);
        JS_FreeValue(ctx, ctor);
        JS_FreeValue(ctx, glob);
        JS_SetPropertyStr(ctx, o, "value", u8a);
    }
    JS_SetPropertyStr(ctx, o, "done",
                      JS_NewBool(ctx, done));
    return o;
}

static void settle_body(void *arg)
{
    (void)arg;
    while (settle_count > 0) {
        struct settle_job j = settle_q[settle_head];
        JSValue val, r;
        settle_head = (settle_head + 1) % SETTLE_Q;
        settle_count--;
        switch (j.kind) {
        case 1:
            val = wt_reader_result(H.ctx, j.data, j.dlen,
                                   j.done);
            break;
        case 2:
            if (j.done < 0) {
                val = wt_stream_obj(H.ctx, j.sess,
                                    j.stream);
            } else {
                JSValue o = JS_NewObject(H.ctx);
                JS_SetPropertyStr(H.ctx, o, "value",
                    wt_stream_obj(H.ctx, j.sess, j.stream));
                JS_SetPropertyStr(H.ctx, o, "done",
                                  JS_NewBool(H.ctx, 0));
                val = o;
            }
            break;
        case 3:
            val = JS_NewString(H.ctx, j.text);
            break;
        default:
            val = JS_UNDEFINED;
            break;
        }
        r = JS_Call(H.ctx,
                    j.is_reject ? j.reject : j.resolve,
                    JS_UNDEFINED, 1, &val);
        JS_FreeValue(H.ctx, r);
        JS_FreeValue(H.ctx, val);
        JS_FreeValue(H.ctx, j.resolve);
        JS_FreeValue(H.ctx, j.reject);
        free(j.data);
    }
}

static void settle_undefined(JSValue res, JSValue rej,
                             int is_reject, const char *text)
{
    struct settle_job j;
    memset(&j, 0, sizeof j);
    j.resolve = res;
    j.reject = rej;
    j.is_reject = is_reject;
    if (text) {
        j.kind = 3;
        snprintf(j.text, sizeof j.text, "%s", text);
    }
    queue_settle(&j);
}

/* ---------- WT session callbacks (quic.h) ---------- */

static struct wt_stream *wt_stream_slot(struct wt_sess *s,
                                        u64 sid, int bidi,
                                        int incoming)
{
    int i;
    for (i = 0; i < WT_STREAMS; i++)
        if (s->streams[i].used &&
            s->streams[i].sid == sid)
            return &s->streams[i];
    for (i = 0; i < WT_STREAMS; i++) {
        if (!s->streams[i].used) {
            struct wt_stream *st = &s->streams[i];
            memset(st, 0, sizeof *st);
            st->used = 1;
            st->sid = sid;
            st->bidi = bidi;
            st->incoming = incoming;
            st->self = JS_UNDEFINED;
            return st;
        }
    }
    return 0;
}

static void wt_deliver_read(struct wt_sess *s,
                            struct wt_stream *st)
{
    if (!st->read_pending)
        return;
    if (st->rx_len > 0) {
        struct settle_job j;
        memset(&j, 0, sizeof j);
        j.resolve = st->read_resolve;
        j.reject = st->read_reject;
        j.kind = 1;
        j.dlen = st->rx_len;
        j.data = malloc(st->rx_len);
        memcpy(j.data, st->rx, st->rx_len);
        st->rx_len = 0;
        st->read_pending = 0;
        queue_settle(&j);
    } else if (st->rx_fin || s->state >= 2) {
        struct settle_job j;
        memset(&j, 0, sizeof j);
        j.resolve = st->read_resolve;
        j.reject = st->read_reject;
        j.kind = 1;
        j.done = 1;
        st->read_pending = 0;
        queue_settle(&j);
    }
}

static void wt_on_event(void *ctx, struct q_conn *c,
                        int ev, u64 arg)
{
    struct wt_sess *s = ctx;
    (void)c;
    if (ev == Q_EV_ESTABLISHED && s->state == 0) {
        char authority[160];
        snprintf(authority, sizeof authority, "%s:%d",
                 s->host, s->dport);
        if (q_wt_connect(&s->conn, authority,
                         s->path) < 0) {
            s->state = 3;
            snprintf(s->fail_reason,
                     sizeof s->fail_reason,
                     "wt connect failed");
            if (s->ready_pending) {
                s->ready_pending = 0;
                settle_undefined(s->ready_resolve,
                                 s->ready_reject, 1,
                                 s->fail_reason);
            }
        }
    } else if (ev == Q_EV_WT_SESSION && s->state == 0) {
        s->session_id = arg;
        s->state = 1;
        h3_marker("UI H3 wt ready host=%s", s->host);
        if (s->ready_pending) {
            s->ready_pending = 0;
            settle_undefined(s->ready_resolve,
                             s->ready_reject, 0, 0);
        }
    } else if (ev == Q_EV_CLOSED || ev == Q_EV_WT_CLOSED) {
        if (s->state == 0) {
            s->state = 3;
            snprintf(s->fail_reason,
                     sizeof s->fail_reason,
                     "connection closed");
            if (s->ready_pending) {
                s->ready_pending = 0;
                settle_undefined(s->ready_resolve,
                                 s->ready_reject, 1,
                                 s->fail_reason);
            }
        } else if (s->state == 1) {
            s->state = 2;
        }
        if (s->closed_pending) {
            s->closed_pending = 0;
            settle_undefined(s->closed_resolve,
                             s->closed_reject, 0, 0);
        }
        h3_marker("UI H3 wt closed host=%s", s->host);
    }
}

static void wt_on_datagram(void *ctx, struct q_conn *c,
                           u64 session_id,
                           const u8 *data, int len)
{
    struct wt_sess *s = ctx;
    (void)c;
    (void)session_id;
    if (s->dgram_read_pending) {
        struct settle_job j;
        memset(&j, 0, sizeof j);
        j.resolve = s->dgram_resolve;
        j.reject = s->dgram_reject;
        j.kind = 1;
        j.dlen = len;
        j.data = malloc(len > 0 ? len : 1);
        memcpy(j.data, data, len);
        s->dgram_read_pending = 0;
        queue_settle(&j);
        return;
    }
    if (s->dgram_count < 8 && len <= 1200) {
        int idx = (s->dgram_head + s->dgram_count) % 8;
        memcpy(s->dgram[idx], data, len);
        s->dgram_len[idx] = len;
        s->dgram_count++;
    }
}

static void wt_on_stream(void *ctx, struct q_conn *c,
                         u64 sid, u64 session_id,
                         const u8 *data, int len, int fin)
{
    struct wt_sess *s = ctx;
    struct wt_stream *st;
    int is_new;
    int bidi = !(sid & 2);
    (void)c;
    (void)session_id;
    st = wt_stream_slot(s, sid, bidi, 1);
    if (!st)
        return;
    is_new = (st->rx_len == 0 && !st->rx_fin &&
              JS_IsUndefined(st->self));
    if (len > 0) {
        int room = WT_RX_CAP - st->rx_len;
        if (len > room)
            len = room;
        memcpy(st->rx + st->rx_len, data, len);
        st->rx_len += len;
    }
    if (fin)
        st->rx_fin = 1;
    if (is_new && (len > 0 || fin)) {
        /* announce on the incoming queue once */
        if (bidi) {
            if (s->in_bidi_pending) {
                struct settle_job j;
                memset(&j, 0, sizeof j);
                j.resolve = s->in_bidi_resolve;
                j.reject = s->in_bidi_reject;
                j.kind = 2;
                j.sess = s->id;
                j.stream = (int)(st - s->streams);
                s->in_bidi_pending = 0;
                queue_settle(&j);
            } else if (s->in_bidi_count < 8) {
                int idx = (s->in_bidi_head +
                           s->in_bidi_count) % 8;
                s->in_bidi[idx] = sid;
                s->in_bidi_count++;
            }
        } else {
            if (s->in_uni_pending) {
                struct settle_job j;
                memset(&j, 0, sizeof j);
                j.resolve = s->in_uni_resolve;
                j.reject = s->in_uni_reject;
                j.kind = 2;
                j.sess = s->id;
                j.stream = (int)(st - s->streams);
                s->in_uni_pending = 0;
                queue_settle(&j);
            } else if (s->in_uni_count < 8) {
                int idx = (s->in_uni_head +
                           s->in_uni_count) % 8;
                s->in_uni[idx] = sid;
                s->in_uni_count++;
            }
        }
    }
    wt_deliver_read(s, st);
}

/* ---------- loopback origin ---------- */

static void origin_on_event(void *ctx, struct q_conn *c,
                            int ev, u64 arg)
{
    (void)ctx;
    (void)c;
    (void)arg;
    if (ev == Q_EV_ESTABLISHED)
        h3_marker("UI H3 origin established");
    else if (ev == Q_EV_CLOSED)
        h3_marker("UI H3 origin closed");
    else if (ev == Q_EV_WT_CLOSED)
        h3_marker("UI H3 origin wt closed");
}

static void origin_on_request(void *ctx, struct q_conn *c,
                              u64 sid)
{
    struct q_stream *st = q_stream_find(c, sid);
    const char *method = st ? st->method : "?";
    const char *path = st ? st->path : "?";
    (void)ctx;
    h3_marker("UI H3 origin request %s %s", method, path);
    if (!strcmp(path, "/hello")) {
        static const char body[] = "hello h3\n";
        q_h3_respond(&H.origin, sid, 200,
                     "content-type: text/plain\n"
                     "access-control-allow-origin: *\n",
                     (const u8 *)body, sizeof(body) - 1, 1);
    } else if (!strcmp(path, "/echo")) {
        int blen = 0;
        const u8 *body = q_h3_request_body(&H.origin, sid,
                                           &blen);
        q_h3_respond(&H.origin, sid, 200,
                     "content-type: application/octet-stream\n"
                     "access-control-allow-origin: *\n",
                     body, blen, 1);
    } else if (!strcmp(path, "/big")) {
        static u8 big[12000];
        memset(big, 'x', sizeof big);
        q_h3_respond(&H.origin, sid, 200,
                     "content-type: text/plain\n"
                     "access-control-allow-origin: *\n",
                     big, (int)sizeof big, 1);
    } else if (!strcmp(path, "/multi")) {
        static const char body[] = "multi h3\n";
        q_h3_respond(&H.origin, sid, 200,
                     "content-type: text/plain\n"
                     "access-control-allow-origin: *\n",
                     (const u8 *)body, sizeof(body) - 1, 1);
    } else {
        static const char body[] = "not found\n";
        q_h3_respond(&H.origin, sid, 404,
                     "content-type: text/plain\n"
                     "access-control-allow-origin: *\n",
                     (const u8 *)body, sizeof(body) - 1, 1);
    }
}

static void origin_on_wt_session(void *ctx,
                                 struct q_conn *c, u64 sid)
{
    (void)ctx;
    H.origin_wt = 1;
    H.origin_session = sid;
    h3_marker("UI H3 origin wt session");
    q_h3_respond(c, sid, 200, "", 0, 0, 0);
}

static void origin_on_datagram(void *ctx, struct q_conn *c,
                               u64 session_id,
                               const u8 *data, int len)
{
    (void)ctx;
    q_datagram_send(c, session_id, data, len);
}

static void origin_on_wt_stream(void *ctx,
                                struct q_conn *c, u64 sid,
                                u64 session_id,
                                const u8 *data, int len,
                                int fin)
{
    int bidi = !(sid & 2);
    (void)ctx;
    (void)c;
    (void)session_id;
    if (bidi) {
        if (len > 0)
            q_wt_write(&H.origin, sid, data, len, fin);
        else if (fin)
            q_wt_write(&H.origin, sid, data, 0, 1);
    } else {
        H.origin_uni_bytes += len;
        if (fin)
            h3_marker("UI H3 origin uni bytes=%ld",
                      H.origin_uni_bytes);
    }
}

static void origin_start(void)
{
    struct q_cfg *cfg = &H.origin_cfg;
    memset(cfg, 0, sizeof *cfg);
    cfg->is_server = 1;
    cfg->io = 0;
    cfg->send_dgram = origin_send_dgram;
    cfg->rand_bytes = h3_rand;
    cfg->now_epoch = h3_now_epoch;
    cfg->on_event = origin_on_event;
    cfg->on_h3_request = origin_on_request;
    cfg->on_wt_session = origin_on_wt_session;
    cfg->on_wt_datagram = origin_on_datagram;
    cfg->on_wt_stream = origin_on_wt_stream;
    cfg->cert_der = H3_ORIGIN_CERT;
    cfg->cert_len = (int)sizeof H3_ORIGIN_CERT;
    cfg->cert_priv = H3_ORIGIN_PRIV;
    q_conn_init(&H.origin, cfg);
    H.origin.now_ms = js_host_millis();
    H.origin_used = 1;
    H.origin_wt = 0;
    H.origin_uni_bytes = 0;
}

/* ---------- WebTransport JS API ---------- */

static struct wt_sess *wt_sess_from(JSValueConst this_val)
{
    int id;
    JSValue v = JS_GetPropertyStr(H.ctx, this_val, "__wt_id");
    if (JS_ToInt32(H.ctx, &id, v) != 0)
        id = -1;
    JS_FreeValue(H.ctx, v);
    if (id < 0 || id >= WT_MAX || !H.sess[id].used)
        return 0;
    return &H.sess[id];
}

static int wt_parse_url(const char *url, struct wt_sess *s)
{
    const char *p = url;
    int i = 0;
    if (strncmp(p, "https://", 8) != 0)
        return -1;
    p += 8;
    while (*p && *p != ':' && *p != '/' &&
           i < (int)sizeof(s->host) - 1)
        s->host[i++] = *p++;
    s->host[i] = 0;
    s->dport = 443;
    if (*p == ':') {
        int port = 0;
        p++;
        while (*p >= '0' && *p <= '9')
            port = port * 10 + (*p++ - '0');
        if (port > 0)
            s->dport = port;
    }
    if (*p == '/')
        snprintf(s->path, sizeof s->path, "%s", p);
    else
        snprintf(s->path, sizeof s->path, "/");
    if (!strcmp(s->host, "localhost") ||
        !strcmp(s->host, "127.0.0.1")) {
        s->dst = 0x7f000001u;
        return 0;
    }
    {
        const char *q = s->host;
        u32 v = 0;
        int part, ok = 1;
        for (part = 0; part < 4 && ok; part++) {
            int num = 0, digits = 0;
            while (*q >= '0' && *q <= '9') {
                num = num * 10 + (*q++ - '0');
                digits++;
            }
            if (!digits || num > 255)
                ok = 0;
            v = (v << 8) | (u32)num;
            if (part < 3) {
                if (*q != '.')
                    ok = 0;
                q++;
            }
        }
        if (ok && !*q) {
            s->dst = v;
            return 0;
        }
    }
    return -1; /* subset: IP literal / localhost only */
}

static JSValue wt_ctor(JSContext *ctx, JSValueConst new_target,
                       int argc, JSValueConst *argv)
{
    struct wt_sess *s = 0;
    JSValue obj, resolving[2];
    const char *url;
    int i;
    (void)new_target;
    for (i = 0; i < WT_MAX; i++)
        if (!H.sess[i].used) {
            s = &H.sess[i];
            break;
        }
    if (!s)
        return JS_ThrowTypeError(ctx,
                                 "too many WebTransports");
    memset(s, 0, sizeof *s);
    s->used = 1;
    s->id = i;
    s->sport = 49200 + i * 2;
    url = argc > 0 ? JS_ToCString(ctx, argv[0]) : 0;
    if (!url || wt_parse_url(url, s) != 0) {
        if (url)
            JS_FreeCString(ctx, url);
        s->used = 0;
        return JS_ThrowTypeError(ctx,
            "WebTransport subset: https IP-literal or "
            "localhost URL only");
    }
    JS_FreeCString(ctx, url);
    {
        struct q_cfg *cfg = &s->cfg;
        memset(cfg, 0, sizeof *cfg);
        cfg->is_server = 0;
        cfg->io = s;
        cfg->send_dgram = wt_send_dgram;
        cfg->rand_bytes = h3_rand;
        cfg->now_epoch = h3_now_epoch;
        cfg->on_event = wt_on_event;
        cfg->on_wt_datagram = wt_on_datagram;
        cfg->on_wt_stream = wt_on_stream;
        cfg->server_name = s->host;
        cfg->root_der = TLS_ROOT_CA_DER;
        cfg->root_der_len = TLS_ROOT_CA_LEN;
        cfg->roots_blob = TLS_PUB_ROOTS_BLOB;
        cfg->roots_off = TLS_PUB_ROOTS_OFF;
        cfg->roots_len = TLS_PUB_ROOTS_LEN;
        cfg->roots_count = TLS_PUB_ROOTS_COUNT;
        s->start_ms = js_host_millis();
        q_conn_init(&s->conn, cfg);
    }
    s->conn.now_ms = js_host_millis();
    obj = JS_NewObject(ctx);
    s->self = JS_DupValue(ctx, obj);
    JS_SetPropertyStr(ctx, obj, "__wt_id",
                      JS_NewInt32(ctx, s->id));
    {
        JSValue ready = JS_NewPromiseCapability(ctx,
                                                resolving);
        s->ready_resolve = resolving[0];
        s->ready_reject = resolving[1];
        s->ready_pending = 1;
        JS_SetPropertyStr(ctx, obj, "ready", ready);
    }
    {
        JSValue closed = JS_NewPromiseCapability(ctx,
                                                 resolving);
        s->closed_resolve = resolving[0];
        s->closed_reject = resolving[1];
        s->closed_pending = 1;
        JS_SetPropertyStr(ctx, obj, "closed", closed);
    }
    /* datagrams { readable, writable, maxDatagramSize } */
    {
        JSValue dg = JS_NewObject(ctx);
        JSValue rd = JS_NewObject(ctx);
        JSValue wr = JS_NewObject(ctx);
        JSValue rdg = JS_NewObject(ctx);
        JSValue wdg = JS_NewObject(ctx);
        extern JSValue wt_dgram_get_reader(JSContext *,
                                           JSValueConst, int,
                                           JSValueConst *);
        extern JSValue wt_dgram_get_writer(JSContext *,
                                           JSValueConst, int,
                                           JSValueConst *);
        JS_SetPropertyStr(ctx, rdg, "__wt_id",
                          JS_NewInt32(ctx, s->id));
        JS_SetPropertyStr(ctx, rd, "__wt_id",
                          JS_NewInt32(ctx, s->id));
        JS_SetPropertyStr(ctx, wr, "__wt_id",
                          JS_NewInt32(ctx, s->id));
        JS_SetPropertyStr(ctx, rd, "getReader",
            JS_NewCFunction(ctx, wt_dgram_get_reader,
                            "getReader", 0));
        JS_SetPropertyStr(ctx, wr, "getWriter",
            JS_NewCFunction(ctx, wt_dgram_get_writer,
                            "getWriter", 0));
        JS_SetPropertyStr(ctx, dg, "readable", rd);
        JS_SetPropertyStr(ctx, dg, "writable", wr);
        JS_SetPropertyStr(ctx, dg, "maxDatagramSize",
                          JS_NewInt32(ctx, 1200));
        JS_SetPropertyStr(ctx, obj, "datagrams", dg);
        JS_FreeValue(ctx, rdg);
        JS_FreeValue(ctx, wdg);
    }
    /* incoming stream readables */
    {
        extern JSValue wt_incoming_get_reader(JSContext *,
                                              JSValueConst,
                                              int, JSValueConst *,
                                              int);
        JSValue ib = JS_NewObject(ctx);
        JSValue iu = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ib, "__wt_id",
                          JS_NewInt32(ctx, s->id));
        JS_SetPropertyStr(ctx, iu, "__wt_id",
                          JS_NewInt32(ctx, s->id));
        JS_SetPropertyStr(ctx, ib, "getReader",
            JS_NewCFunctionMagic(ctx, wt_incoming_get_reader,
                                 "getReader", 0, 0, 1));
        JS_SetPropertyStr(ctx, iu, "getReader",
            JS_NewCFunctionMagic(ctx, wt_incoming_get_reader,
                                 "getReader", 0, 0, 0));
        JS_SetPropertyStr(ctx, obj,
                          "incomingBidirectionalStreams",
                          ib);
        JS_SetPropertyStr(ctx, obj,
                          "incomingUnidirectionalStreams",
                          iu);
    }
    {
        extern JSValue wt_create_bidi(JSContext *,
                                      JSValueConst, int,
                                      JSValueConst *);
        extern JSValue wt_create_uni(JSContext *,
                                     JSValueConst, int,
                                     JSValueConst *);
        extern JSValue wt_close(JSContext *, JSValueConst,
                                int, JSValueConst *);
        JS_SetPropertyStr(ctx, obj,
                          "createBidirectionalStream",
            JS_NewCFunction(ctx, wt_create_bidi,
                            "createBidirectionalStream", 0));
        JS_SetPropertyStr(ctx, obj,
                          "createUnidirectionalStream",
            JS_NewCFunction(ctx, wt_create_uni,
                            "createUnidirectionalStream", 0));
        JS_SetPropertyStr(ctx, obj, "close",
            JS_NewCFunction(ctx, wt_close, "close", 0));
    }
    h3_marker("UI H3 wt connect host=%s port=%d path=%s",
              s->host, s->dport, s->path);
    return obj;
}

static JSValue wt_bytes_arg(JSContext *ctx, JSValueConst v,
                            const u8 **data, int *len,
                            JSValue *holder)
{
    size_t n = 0;
    u8 *p;
    *holder = JS_UNDEFINED;
    if (JS_IsString(v)) {
        const char *str = JS_ToCStringLen(ctx, &n, v);
        if (!str)
            return JS_EXCEPTION;
        *data = (const u8 *)str;
        *len = (int)n;
        return JS_UNDEFINED; /* caller frees via holder tag */
    }
    p = JS_GetArrayBuffer(ctx, &n, v);
    if (!p) {
        size_t off = 0, blen = 0;
        JSValue ab = JS_GetTypedArrayBuffer(ctx, v, &off,
                                            &blen, 0);
        if (JS_IsException(ab))
            return ab;
        p = JS_GetArrayBuffer(ctx, &n, ab);
        *holder = ab;
        if (!p)
            return JS_ThrowTypeError(ctx, "expected bytes");
        *data = p + off;
        *len = (int)blen;
        return JS_UNDEFINED;
    }
    *data = p;
    *len = (int)n;
    return JS_UNDEFINED;
}

/* datagram reader/writer */
static JSValue wt_dgram_read(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv)
{
    struct wt_sess *s = wt_sess_from(this_val);
    JSValue resolving[2], promise;
    (void)argc; (void)argv;
    if (!s)
        return JS_ThrowTypeError(ctx, "bad reader");
    promise = JS_NewPromiseCapability(ctx, resolving);
    if (s->dgram_count > 0) {
        struct settle_job j;
        int idx = s->dgram_head;
        memset(&j, 0, sizeof j);
        j.resolve = resolving[0];
        j.reject = resolving[1];
        j.kind = 1;
        j.dlen = s->dgram_len[idx];
        j.data = malloc(j.dlen > 0 ? j.dlen : 1);
        memcpy(j.data, s->dgram[idx], j.dlen);
        s->dgram_head = (s->dgram_head + 1) % 8;
        s->dgram_count--;
        queue_settle(&j);
    } else if (s->state >= 2) {
        struct settle_job j;
        memset(&j, 0, sizeof j);
        j.resolve = resolving[0];
        j.reject = resolving[1];
        j.kind = 1;
        j.done = 1;
        queue_settle(&j);
    } else {
        s->dgram_resolve = resolving[0];
        s->dgram_reject = resolving[1];
        s->dgram_read_pending = 1;
    }
    return promise;
}

JSValue wt_dgram_get_reader(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    struct wt_sess *s = wt_sess_from(this_val);
    JSValue o;
    (void)argc; (void)argv;
    if (!s)
        return JS_ThrowTypeError(ctx, "bad datagrams");
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "__wt_id",
                      JS_NewInt32(ctx, s->id));
    JS_SetPropertyStr(ctx, o, "read",
        JS_NewCFunction(ctx, wt_dgram_read, "read", 0));
    return o;
}

static JSValue wt_dgram_write(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    struct wt_sess *s = wt_sess_from(this_val);
    JSValue resolving[2], promise, holder;
    const u8 *data;
    int len, rc;
    if (!s || argc < 1)
        return JS_ThrowTypeError(ctx, "bad writer");
    if (JS_IsException(wt_bytes_arg(ctx, argv[0], &data,
                                    &len, &holder)))
        return JS_EXCEPTION;
    rc = q_datagram_send(&s->conn, s->session_id,
                         data, len);
    if (JS_IsString(argv[0]))
        JS_FreeCString(ctx, (const char *)data);
    else
        JS_FreeValue(ctx, holder);
    promise = JS_NewPromiseCapability(ctx, resolving);
    settle_undefined(resolving[0], resolving[1], rc < 0,
                     rc < 0 ? "datagram send failed" : 0);
    return promise;
}

JSValue wt_dgram_get_writer(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    struct wt_sess *s = wt_sess_from(this_val);
    JSValue o;
    (void)argc; (void)argv;
    if (!s)
        return JS_ThrowTypeError(ctx, "bad datagrams");
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "__wt_id",
                      JS_NewInt32(ctx, s->id));
    JS_SetPropertyStr(ctx, o, "write",
        JS_NewCFunction(ctx, wt_dgram_write, "write", 1));
    return o;
}

/* stream readable/writable objects */
static struct wt_stream *wt_stream_from(JSValueConst this_val,
                                        struct wt_sess **sp)
{
    int id, idx;
    JSValue v;
    v = JS_GetPropertyStr(H.ctx, this_val, "__wt_id");
    if (JS_ToInt32(H.ctx, &id, v) != 0)
        id = -1;
    JS_FreeValue(H.ctx, v);
    v = JS_GetPropertyStr(H.ctx, this_val, "__wt_stream");
    if (JS_ToInt32(H.ctx, &idx, v) != 0)
        idx = -1;
    JS_FreeValue(H.ctx, v);
    if (id < 0 || id >= WT_MAX || idx < 0 ||
        idx >= WT_STREAMS || !H.sess[id].used ||
        !H.sess[id].streams[idx].used)
        return 0;
    *sp = &H.sess[id];
    return &H.sess[id].streams[idx];
}

static JSValue wt_stream_read(JSContext *ctx,
                              JSValueConst this_val,
                              int argc, JSValueConst *argv)
{
    struct wt_sess *s;
    struct wt_stream *st = wt_stream_from(this_val, &s);
    JSValue resolving[2], promise;
    (void)argc; (void)argv;
    if (!st)
        return JS_ThrowTypeError(ctx, "bad reader");
    promise = JS_NewPromiseCapability(ctx, resolving);
    st->read_resolve = resolving[0];
    st->read_reject = resolving[1];
    st->read_pending = 1;
    wt_deliver_read(s, st);
    return promise;
}

static JSValue wt_stream_write(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    struct wt_sess *s;
    struct wt_stream *st = wt_stream_from(this_val, &s);
    JSValue resolving[2], promise, holder;
    const u8 *data;
    int len, rc;
    if (!st || argc < 1)
        return JS_ThrowTypeError(ctx, "bad writer");
    if (JS_IsException(wt_bytes_arg(ctx, argv[0], &data,
                                    &len, &holder)))
        return JS_EXCEPTION;
    rc = q_wt_write(&s->conn, st->sid, data, len, 0);
    if (JS_IsString(argv[0]))
        JS_FreeCString(ctx, (const char *)data);
    else
        JS_FreeValue(ctx, holder);
    promise = JS_NewPromiseCapability(ctx, resolving);
    settle_undefined(resolving[0], resolving[1], rc < 0,
                     rc < 0 ? "stream write failed" : 0);
    return promise;
}

static JSValue wt_stream_close(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    struct wt_sess *s;
    struct wt_stream *st = wt_stream_from(this_val, &s);
    JSValue resolving[2], promise;
    (void)argc; (void)argv;
    if (!st)
        return JS_ThrowTypeError(ctx, "bad writer");
    q_wt_write(&s->conn, st->sid, (const u8 *)"", 0, 1);
    promise = JS_NewPromiseCapability(ctx, resolving);
    settle_undefined(resolving[0], resolving[1], 0, 0);
    return promise;
}

static JSValue wt_stream_get_reader(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    struct wt_sess *s;
    struct wt_stream *st = wt_stream_from(this_val, &s);
    JSValue o;
    (void)argc; (void)argv;
    if (!st)
        return JS_ThrowTypeError(ctx, "bad stream");
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "__wt_id",
                      JS_NewInt32(ctx, s->id));
    JS_SetPropertyStr(ctx, o, "__wt_stream",
                      JS_NewInt32(ctx,
                                  (int)(st - s->streams)));
    JS_SetPropertyStr(ctx, o, "read",
        JS_NewCFunction(ctx, wt_stream_read, "read", 0));
    return o;
}

static JSValue wt_stream_get_writer(JSContext *ctx,
                                    JSValueConst this_val,
                                    int argc,
                                    JSValueConst *argv)
{
    struct wt_sess *s;
    struct wt_stream *st = wt_stream_from(this_val, &s);
    JSValue o;
    (void)argc; (void)argv;
    if (!st)
        return JS_ThrowTypeError(ctx, "bad stream");
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "__wt_id",
                      JS_NewInt32(ctx, s->id));
    JS_SetPropertyStr(ctx, o, "__wt_stream",
                      JS_NewInt32(ctx,
                                  (int)(st - s->streams)));
    JS_SetPropertyStr(ctx, o, "write",
        JS_NewCFunction(ctx, wt_stream_write, "write", 1));
    JS_SetPropertyStr(ctx, o, "close",
        JS_NewCFunction(ctx, wt_stream_close, "close", 0));
    return o;
}

static JSValue wt_stream_obj(JSContext *ctx, int sess,
                             int stream)
{
    struct wt_sess *s = &H.sess[sess];
    struct wt_stream *st = &s->streams[stream];
    JSValue o;
    if (!JS_IsUndefined(st->self))
        return JS_DupValue(ctx, st->self);
    o = JS_NewObject(ctx);
    st->self = JS_DupValue(ctx, o);
    JS_SetPropertyStr(ctx, o, "__wt_id",
                      JS_NewInt32(ctx, sess));
    JS_SetPropertyStr(ctx, o, "__wt_stream",
                      JS_NewInt32(ctx, stream));
    if (st->bidi || st->incoming) {
        JSValue rd = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, rd, "__wt_id",
                          JS_NewInt32(ctx, sess));
        JS_SetPropertyStr(ctx, rd, "__wt_stream",
                          JS_NewInt32(ctx, stream));
        JS_SetPropertyStr(ctx, rd, "getReader",
            JS_NewCFunction(ctx, wt_stream_get_reader,
                            "getReader", 0));
        if (st->bidi)
            JS_SetPropertyStr(ctx, o, "readable", rd);
        else
            JS_FreeValue(ctx, rd), o = rd;
    }
    if (st->bidi || !st->incoming) {
        JSValue wr = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, wr, "__wt_id",
                          JS_NewInt32(ctx, sess));
        JS_SetPropertyStr(ctx, wr, "__wt_stream",
                          JS_NewInt32(ctx, stream));
        JS_SetPropertyStr(ctx, wr, "getWriter",
            JS_NewCFunction(ctx, wt_stream_get_writer,
                            "getWriter", 0));
        if (st->bidi)
            JS_SetPropertyStr(ctx, o, "writable", wr);
        else
            JS_FreeValue(ctx, o), o = wr;
    }
    return o;
}

JSValue wt_create_bidi(JSContext *ctx, JSValueConst this_val,
                       int argc, JSValueConst *argv)
{
    struct wt_sess *s = wt_sess_from(this_val);
    JSValue resolving[2], promise;
    u64 sid;
    (void)argc; (void)argv;
    if (!s)
        return JS_ThrowTypeError(ctx, "bad WebTransport");
    promise = JS_NewPromiseCapability(ctx, resolving);
    sid = q_wt_open_stream(&s->conn, s->session_id, 0);
    if ((long long)sid < 0) {
        settle_undefined(resolving[0], resolving[1], 1,
                         "open stream failed");
        return promise;
    }
    {
        struct wt_stream *st = wt_stream_slot(s, sid, 1, 0);
        struct settle_job j;
        memset(&j, 0, sizeof j);
        j.resolve = resolving[0];
        j.reject = resolving[1];
        j.kind = 2;
        j.done = -1; /* plain value, not reader result */
        j.sess = s->id;
        j.stream = (int)(st - s->streams);
        queue_settle(&j);
    }
    return promise;
}

JSValue wt_create_uni(JSContext *ctx, JSValueConst this_val,
                      int argc, JSValueConst *argv)
{
    struct wt_sess *s = wt_sess_from(this_val);
    JSValue resolving[2], promise;
    u64 sid;
    (void)argc; (void)argv;
    if (!s)
        return JS_ThrowTypeError(ctx, "bad WebTransport");
    promise = JS_NewPromiseCapability(ctx, resolving);
    sid = q_wt_open_stream(&s->conn, s->session_id, 1);
    if ((long long)sid < 0) {
        settle_undefined(resolving[0], resolving[1], 1,
                         "open stream failed");
        return promise;
    }
    {
        struct wt_stream *st = wt_stream_slot(s, sid, 0, 0);
        struct settle_job j;
        memset(&j, 0, sizeof j);
        j.resolve = resolving[0];
        j.reject = resolving[1];
        j.kind = 2;
        j.done = -1;
        j.sess = s->id;
        j.stream = (int)(st - s->streams);
        queue_settle(&j);
    }
    return promise;
}

static JSValue wt_incoming_read(JSContext *ctx,
                                JSValueConst this_val,
                                int argc, JSValueConst *argv,
                                int magic)
{
    struct wt_sess *s = wt_sess_from(this_val);
    JSValue resolving[2], promise;
    (void)argc; (void)argv;
    if (!s)
        return JS_ThrowTypeError(ctx, "bad reader");
    promise = JS_NewPromiseCapability(ctx, resolving);
    if (magic == 1 && s->in_bidi_count > 0) {
        u64 sid = s->in_bidi[s->in_bidi_head];
        struct wt_stream *st = wt_stream_slot(s, sid, 1, 1);
        struct settle_job j;
        s->in_bidi_head = (s->in_bidi_head + 1) % 8;
        s->in_bidi_count--;
        memset(&j, 0, sizeof j);
        j.resolve = resolving[0];
        j.reject = resolving[1];
        j.kind = 2;
        j.sess = s->id;
        j.stream = (int)(st - s->streams);
        queue_settle(&j);
    } else if (magic == 0 && s->in_uni_count > 0) {
        u64 sid = s->in_uni[s->in_uni_head];
        struct wt_stream *st = wt_stream_slot(s, sid, 0, 1);
        struct settle_job j;
        s->in_uni_head = (s->in_uni_head + 1) % 8;
        s->in_uni_count--;
        memset(&j, 0, sizeof j);
        j.resolve = resolving[0];
        j.reject = resolving[1];
        j.kind = 2;
        j.sess = s->id;
        j.stream = (int)(st - s->streams);
        queue_settle(&j);
    } else if (s->state >= 2) {
        struct settle_job j;
        memset(&j, 0, sizeof j);
        j.resolve = resolving[0];
        j.reject = resolving[1];
        j.kind = 1;
        j.done = 1;
        queue_settle(&j);
    } else if (magic == 1) {
        s->in_bidi_resolve = resolving[0];
        s->in_bidi_reject = resolving[1];
        s->in_bidi_pending = 1;
    } else {
        s->in_uni_resolve = resolving[0];
        s->in_uni_reject = resolving[1];
        s->in_uni_pending = 1;
    }
    return promise;
}

JSValue wt_incoming_get_reader(JSContext *ctx,
                               JSValueConst this_val,
                               int argc, JSValueConst *argv,
                               int magic)
{
    struct wt_sess *s = wt_sess_from(this_val);
    JSValue o;
    (void)argc; (void)argv;
    if (!s)
        return JS_ThrowTypeError(ctx, "bad stream");
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "__wt_id",
                      JS_NewInt32(ctx, s->id));
    JS_SetPropertyStr(ctx, o, "read",
        JS_NewCFunctionMagic(ctx, wt_incoming_read,
                             "read", 0, 0, magic));
    return o;
}

JSValue wt_close(JSContext *ctx, JSValueConst this_val,
                 int argc, JSValueConst *argv)
{
    struct wt_sess *s = wt_sess_from(this_val);
    (void)argc; (void)argv;
    if (!s)
        return JS_ThrowTypeError(ctx, "bad WebTransport");
    if (s->state == 1)
        q_wt_close_session(&s->conn,
                           s->session_id, 0, "");
    q_close(&s->conn, 0, "wt close");
    if (s->state < 2)
        s->state = 2;
    if (s->closed_pending) {
        s->closed_pending = 0;
        settle_undefined(s->closed_resolve,
                         s->closed_reject, 0, 0);
    }
    return JS_UNDEFINED;
}

/* ---------- tick / install / end page ---------- */

/* loopback origin tick: called from ui.c net_pump so
   the origin answers during blocking fetch waits too,
   not only while page JS ticks.  Guarded against the
   udp_poll -> net_pump re-entry. */
void h3_origin_tick(void)
{
    static int in_origin;
    u8 buf[1600];
    unsigned src;
    int sport, n;
    u64 now;
    if (in_origin)
        return;
    in_origin = 1;
    now = js_host_millis();
    while ((n = js_host_rtc_udp_poll(H3_ORIGIN_PORT,
                &src, &sport, buf, sizeof buf)) > 0) {
        int is_initial = n > 0 && (buf[0] & 0xc0) == 0xc0;
        if (!H.origin_used || H.origin.state >= 3 ||
            (is_initial && H.origin.state != 2 &&
             (src != H.origin_peer ||
              sport != H.origin_peer_port))) {
            /* one connection at a time: a fresh Initial
               from a new peer replaces a closed or
               never-established origin conn (a stray
               retransmit from the previous peer must
               not wedge the listener) */
            if (!is_initial && H.origin_used &&
                H.origin.state < 3)
                continue;
            origin_start();
            H.origin_peer = src;
            H.origin_peer_port = sport;
            h3_marker("UI H3 origin accept");
        }
        if (src == H.origin_peer &&
            sport == H.origin_peer_port)
            q_feed_datagram(&H.origin, buf, n, now);
    }
    if (H.origin_used)
        q_tick(&H.origin, now);
    in_origin = 0;
}

void h3_tick(void)
{
    int i;
    u64 now;
    if (!H.ctx)
        return;
    now = js_host_millis();
    h3_origin_tick();
    for (i = 0; i < WT_MAX; i++) {
        struct wt_sess *s = &H.sess[i];
        u8 buf[1600];
        unsigned src;
        int sport, n;
        if (!s->used)
            continue;
        while ((n = js_host_rtc_udp_poll(s->sport, &src,
                    &sport, buf, sizeof buf)) > 0)
            q_feed_datagram(&s->conn, buf, n, now);
        q_tick(&s->conn, now);
        /* connect timeout: 10 s without ready */
        if (s->state == 0 &&
            now - s->start_ms > 10000) {
            s->state = 3;
            snprintf(s->fail_reason,
                     sizeof s->fail_reason, "timeout");
            if (s->ready_pending) {
                s->ready_pending = 0;
                settle_undefined(s->ready_resolve,
                                 s->ready_reject, 1,
                                 s->fail_reason);
            }
            if (s->closed_pending) {
                s->closed_pending = 0;
                settle_undefined(s->closed_resolve,
                                 s->closed_reject, 0, 0);
            }
            h3_marker("UI H3 wt timeout host=%s", s->host);
        }
    }
    if (settle_count > 0)
        js_burst_call(settle_body, 0);
}

int h3_any(void)
{
    int i;
    for (i = 0; i < WT_MAX; i++)
        if (H.sess[i].used && H.sess[i].state < 2)
            return 1;
    return 0;
}

void h3_install(JSContext *ctx, JSValue glob)
{
    memset(&H, 0, sizeof H);
    H.ctx = ctx;
    settle_head = settle_count = 0;
    JS_SetPropertyStr(ctx, glob, "WebTransport",
        JS_NewCFunction2(ctx, wt_ctor, "WebTransport", 1,
                         JS_CFUNC_constructor, 0));
}

void h3_end_page(void)
{
    int i, j;
    for (i = 0; i < WT_MAX; i++) {
        struct wt_sess *s = &H.sess[i];
        if (!s->used)
            continue;
        if (s->ready_pending) {
            JS_FreeValue(H.ctx, s->ready_resolve);
            JS_FreeValue(H.ctx, s->ready_reject);
        }
        if (s->closed_pending) {
            JS_FreeValue(H.ctx, s->closed_resolve);
            JS_FreeValue(H.ctx, s->closed_reject);
        }
        if (s->dgram_read_pending) {
            JS_FreeValue(H.ctx, s->dgram_resolve);
            JS_FreeValue(H.ctx, s->dgram_reject);
        }
        if (s->in_bidi_pending) {
            JS_FreeValue(H.ctx, s->in_bidi_resolve);
            JS_FreeValue(H.ctx, s->in_bidi_reject);
        }
        if (s->in_uni_pending) {
            JS_FreeValue(H.ctx, s->in_uni_resolve);
            JS_FreeValue(H.ctx, s->in_uni_reject);
        }
        for (j = 0; j < WT_STREAMS; j++) {
            struct wt_stream *st = &s->streams[j];
            if (!st->used)
                continue;
            if (st->read_pending) {
                JS_FreeValue(H.ctx, st->read_resolve);
                JS_FreeValue(H.ctx, st->read_reject);
            }
            if (!JS_IsUndefined(st->self))
                JS_FreeValue(H.ctx, st->self);
        }
        JS_FreeValue(H.ctx, s->self);
    }
    while (settle_count > 0) {
        struct settle_job *j = &settle_q[settle_head];
        JS_FreeValue(H.ctx, j->resolve);
        JS_FreeValue(H.ctx, j->reject);
        free(j->data);
        settle_head = (settle_head + 1) % SETTLE_Q;
        settle_count--;
    }
    memset(&H, 0, sizeof H);
}
