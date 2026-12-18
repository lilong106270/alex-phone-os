/* H3-S1 host test: quic.h against RFC 9001 appendix A
   + RFC 9204 appendix B vectors and an in-process
   client<->server datagram loopback (handshake, H3
   request/response, multiplexing, QPACK dynamic
   table + blocked sections, WebTransport streams and
   datagrams, Retry, Version Negotiation, loss +
   reordering injection, key update, path challenge /
   migration, GOAWAY, flow control).  Build:
     gcc -O1 -Wall -Wextra -o /tmp/quic_test \
         tools/quic_test.c && /tmp/quic_test
   Exit 0 = all checks pass. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#include "../arm64-p1/tls.h"
#include "../arm64-p1/http2.h"
#include "../arm64-p1/quic.h"
#include "../state/h3-s1/test-pki.h"

static int fails, checks;
#define CHECK(cond, name)                                     \
    do {                                                      \
        checks++;                                             \
        if (cond) {                                           \
            printf("ok %s\n", name);                          \
        } else {                                              \
            printf("FAIL %s (line %d)\n", name, __LINE__);    \
            fails++;                                          \
        }                                                     \
    } while (0)

static int hexval(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static int unhex(const char *s, u8 *out, int cap)
{
    int n = 0;
    while (s[0] && s[1] && n < cap) {
        out[n++] = (u8)(hexval(s[0]) * 16 + hexval(s[1]));
        s += 2;
    }
    return n;
}

static int hex_eq(const u8 *buf, const char *hex)
{
    u8 want[256];
    int n = unhex(hex, want, sizeof want);
    return memcmp(buf, want, n) == 0;
}

/* ---------- RFC 9001 appendix A ---------- */

static void test_rfc9001(void)
{
    u8 dcid[8], cs[32], ss[32];
    struct q_keys k;
    unhex("8394c8f03e515708", dcid, 8);
    q_initial_secrets(dcid, 8, cs, ss);
    CHECK(hex_eq(cs, "c00cf151ca5be075ed0ebfb5c80323c4"
                     "2d6b7db67881289af4008f1f6c357aea"),
          "rfc9001 client initial secret");
    CHECK(hex_eq(ss, "3c199828fd139efd216c155ad844cc81"
                     "fb82fa8d7446fa7d78be803acdda951b"),
          "rfc9001 server initial secret");
    q_derive_keys(&k, cs);
    {
        u8 key[16], hp[16];
        tls13_expand_label(4, cs, "quic key", 0, 0, key, 16);
        tls13_expand_label(4, cs, "quic hp", 0, 0, hp, 16);
        CHECK(hex_eq(key, "1f369613dd76d5467730efcbe3b1a22d"),
              "rfc9001 client key");
        CHECK(hex_eq(k.iv, "fa044b2f42a3fd3b46fb255c"),
              "rfc9001 client iv");
        CHECK(hex_eq(hp, "9f50449e04a0e810283a1e9933adedd2"),
              "rfc9001 client hp");
    }
    /* server Initial packet decrypts to the RFC payload */
    {
        u8 pkt[256], payload_want[128];
        int plen = unhex(
            "cf000000010008f067a5502a4262b5004075c0d9"
            "5a482cd0991cd25b0aac406a5816b6394100f37a1c"
            "69797554780bb38cc5a99f5ede4cf73c3ec2493a18"
            "39b3dbcba3f6ea46c5b7684df3548e7ddeb9c3bf9c"
            "73cc3f3bded74b562bfb19fb84022f8ef4cdd93795"
            "d77d06edbb7aaf2f58891850abbdca3d20398c2764"
            "56cbc42158407dd074ee", pkt, sizeof pkt);
        int wlen = unhex(
            "02000000000600405a020000560303eefce7f7b37b"
            "a1d1632e96677825ddf73988cfc79825df566dc543"
            "0b9a045a1200130100002e00330024001d00209d3c"
            "940d89690b84d08a60993c144eca684d1081287c83"
            "4d5311bcf32bb9da1a002b00020304",
            payload_want, sizeof payload_want);
        struct q_keys sk;
        u8 work[256];
        int pn_off = 18, pn_len, payload_len;
        u64 truncated = 0, pn;
        int i;
        q_derive_keys(&sk, ss);
        memcpy(work, pkt, plen);
        q_unprotect_header(&sk, work, pn_off, 2, 1);
        pn_len = (work[0] & 3) + 1;
        CHECK(pn_len == 2, "rfc9001 server pn len");
        for (i = 0; i < pn_len; i++)
            truncated = (truncated << 8) | work[pn_off + i];
        pn = q_pn_reconstruct(0, truncated, pn_len);
        CHECK(pn == 1, "rfc9001 server pn");
        payload_len = q_unprotect_payload(
            &sk, work, pn_off + pn_len, pn, plen);
        CHECK(payload_len == wlen &&
              memcmp(work + pn_off + pn_len, payload_want,
                     wlen) == 0,
              "rfc9001 server initial payload");
        /* re-protecting reproduces the RFC packet */
        {
            u8 again[256];
            int total;
            memcpy(again, pkt, plen);
            /* rebuild unprotected header + payload */
            unhex("c1000000010008f067a5502a4262b50040750001",
                  again, 20);
            memcpy(again + 20, payload_want, wlen);
            total = q_protect(&sk, again, 20, 18, 2, 1,
                              wlen, 1);
            CHECK(total == plen &&
                  memcmp(again, pkt, plen) == 0,
                  "rfc9001 server initial reprotect");
        }
    }
    /* Retry integrity tag */
    {
        u8 pkt[64], tag[16];
        int plen = unhex(
            "ff000000010008f067a5502a4262b5746f6b656e"
            "04a265ba2eff4d829058fb3f0f2496ba",
            pkt, sizeof pkt);
        q_retry_tag(dcid, 8, pkt, plen - 16, tag);
        CHECK(memcmp(tag, pkt + plen - 16, 16) == 0,
              "rfc9001 retry tag");
    }
    /* varint round trips */
    {
        static const u64 vals[] = {
            0, 63, 64, 16383, 16384, 1073741823ULL,
            1073741824ULL, 4611686018427387903ULL
        };
        int i, ok = 1;
        for (i = 0; i < 8; i++) {
            u8 buf[8];
            u64 v;
            int n = q_put_varint(buf, 8, 0, vals[i]);
            if (q_get_varint(buf, n, 0, &v) != n ||
                v != vals[i])
                ok = 0;
        }
        CHECK(ok, "varint roundtrip");
    }
}

/* ---------- RFC 9204 appendix B ---------- */

static void test_rfc9204(void)
{
    static struct q_conn c;
    struct q_dec_field fields[8];
    u32 ric;
    int n, consumed;
    u8 buf[128];
    int len;
    memset(&c, 0, sizeof c);
    c.qdec.capacity = 220;

    /* B.1 literal with name reference */
    len = unhex("0000510b2f696e6465782e68746d6c", buf,
                sizeof buf);
    n = q_qpack_decode(&c, buf, len, fields, 8, &ric);
    CHECK(n == 1 && fields[0].name_len == 5 &&
          memcmp(fields[0].name, ":path", 5) == 0 &&
          fields[0].value_len == 11 &&
          memcmp(fields[0].value, "/index.html", 11) == 0,
          "rfc9204 B.1");

    /* B.2 dynamic table inserts + blocked-then-decoded */
    len = unhex("3fbd01c00f7777772e6578616d706c652e636f6d"
                "c10c2f73616d706c652f70617468",
                buf, sizeof buf);
    CHECK(q_qpack_encoder_in(&c, buf, len, &consumed) == 0 &&
          consumed == len && c.qdec.insert_count == 2 &&
          c.qdec.size == 106,
          "rfc9204 B.2 encoder");
    len = unhex("03811011", buf, sizeof buf);
    n = q_qpack_decode(&c, buf, len, fields, 8, &ric);
    CHECK(n == 2 && ric == 2 &&
          fields[0].value_len == 15 &&
          memcmp(fields[0].value, "www.example.com",
                 15) == 0 &&
          fields[1].value_len == 12 &&
          memcmp(fields[1].value, "/sample/path", 12) == 0,
          "rfc9204 B.2 section");

    /* B.3 insert literal */
    len = unhex("4a637573746f6d2d6b65790c637573746f6d2d"
                "76616c7565", buf, sizeof buf);
    CHECK(q_qpack_encoder_in(&c, buf, len, &consumed) == 0 &&
          c.qdec.insert_count == 3 && c.qdec.size == 160,
          "rfc9204 B.3 encoder");

    /* B.4 duplicate + post-base section */
    len = unhex("02", buf, sizeof buf);
    CHECK(q_qpack_encoder_in(&c, buf, len, &consumed) == 0 &&
          c.qdec.insert_count == 4 && c.qdec.size == 217,
          "rfc9204 B.4 duplicate");
    len = unhex("050080c181", buf, sizeof buf);
    n = q_qpack_decode(&c, buf, len, fields, 8, &ric);
    CHECK(n == 3 && ric == 4 &&
          memcmp(fields[0].name, ":authority", 10) == 0 &&
          memcmp(fields[1].name, ":path", 5) == 0 &&
          memcmp(fields[2].name, "custom-key", 10) == 0,
          "rfc9204 B.4 section");

    /* B.5 insert with dynamic name reference, eviction */
    len = unhex("810d637573746f6d2d76616c756532", buf,
                sizeof buf);
    CHECK(q_qpack_encoder_in(&c, buf, len, &consumed) == 0 &&
          c.qdec.insert_count == 5 && c.qdec.size == 215,
          "rfc9204 B.5 encoder");

    /* blocked: RIC beyond insert count */
    {
        static struct q_conn c2;
        memset(&c2, 0, sizeof c2);
        c2.qdec.capacity = 220;
        len = unhex("03811011", buf, sizeof buf);
        n = q_qpack_decode(&c2, buf, len, fields, 8, &ric);
        CHECK(n == -2 && ric == 2, "rfc9204 blocked");
    }
}

/* ---------- in-process loopback ---------- */

struct endpoint {
    struct q_conn *conn;
    struct endpoint *peer;
    u64 now;
    int drop_next;      /* drop this many datagrams */
    int drop_every;     /* drop every Nth datagram */
    long sent_count;
    int reorder;        /* hold one datagram, swap pairs */
    u8 held[Q_DGRAM_CAP];
    int held_len;
    /* app state */
    int established;
    int wt_session_seen;
    int wt_closed_seen;
    int goaway_seen;
    int path_validated;
    int key_updates;
    int retry_seen;
    int vn_seen;
    char wt_stream_data[4096];
    int wt_stream_len;
    int wt_stream_fin;
    char wt_dgram_data[1024];
    int wt_dgram_len;
    unsigned int rng_state;
};

static void ep_rand(void *ctx, u8 *buf, int len)
{
    struct endpoint *ep = ctx;
    int i;
    for (i = 0; i < len; i++) {
        ep->rng_state = ep->rng_state * 1664525u + 1013904223u;
        buf[i] = (u8)(ep->rng_state >> 24);
    }
}

static long long ep_epoch(void *ctx)
{
    (void)ctx;
    return 1798761600LL; /* 2027-01-01 */
}

/* datagram inbox: delivery is queued and drained
   iteratively, like the guest UDP queue, so a round
   trip does not recurse */
extern struct endpoint client_ep, server_ep;
struct inbox {
    u8 buf[256][Q_DGRAM_CAP];
    int len[256];
    int head, tail;
};
static struct inbox inboxes[2];
static int draining;

static void inbox_push(struct endpoint *ep, const u8 *buf,
                       int len)
{
    struct inbox *ib = &inboxes[ep == &server_ep ? 1 : 0];
    int slot = ib->tail % 256;
    memcpy(ib->buf[slot], buf, len);
    ib->len[slot] = len;
    ib->tail++;
}

static void drain_inboxes(void)
{
    if (draining)
        return;
    draining = 1;
    for (;;) {
        int progressed = 0, i;
        for (i = 0; i < 2; i++) {
            struct inbox *ib = &inboxes[i];
            struct endpoint *ep = i ? &server_ep :
                                      &client_ep;
            while (ib->head < ib->tail) {
                int slot = ib->head % 256;
                u8 tmp[Q_DGRAM_CAP];
                int len = ib->len[slot];
                memcpy(tmp, ib->buf[slot], len);
                ib->head++;
                progressed = 1;
                q_feed_datagram(ep->conn, tmp, len,
                                ep->now);
            }
        }
        if (!progressed)
            break;
    }
    draining = 0;
}

static int ep_send(void *ctx, const u8 *buf, int len)
{
    struct endpoint *ep = ctx;
    ep->sent_count++;
    if (ep->drop_next > 0) {
        ep->drop_next--;
        return 0;
    }
    if (ep->drop_every && ep->sent_count % ep->drop_every == 0)
        return 0;
    if (ep->reorder && ep->held_len == 0) {
        memcpy(ep->held, buf, len);
        ep->held_len = len;
        return 0;
    }
    inbox_push(ep->peer, buf, len);
    if (ep->reorder && ep->held_len > 0) {
        inbox_push(ep->peer, ep->held, ep->held_len);
        ep->held_len = 0;
    }
    drain_inboxes();
    return 0;
}

static void ep_event(void *ctx, struct q_conn *c, int ev,
                     u64 arg)
{
    struct endpoint *ep = ctx;
    (void)c;
    (void)arg;
    switch (ev) {
    case Q_EV_ESTABLISHED: ep->established = 1; break;
    case Q_EV_WT_SESSION: ep->wt_session_seen = 1; break;
    case Q_EV_WT_CLOSED: ep->wt_closed_seen = 1; break;
    case Q_EV_GOAWAY: ep->goaway_seen = 1; break;
    case Q_EV_PATH_VALIDATED: ep->path_validated = 1; break;
    case Q_EV_KEY_UPDATE: ep->key_updates++; break;
    case Q_EV_RETRY: ep->retry_seen = 1; break;
    case Q_EV_VERSION_NEG: ep->vn_seen = 1; break;
    default: break;
    }
}

static void ep_wt_stream(void *ctx, struct q_conn *c,
                         u64 sid, u64 session,
                         const u8 *data, int len, int fin)
{
    struct endpoint *ep = ctx;
    (void)c;
    (void)sid;
    (void)session;
    if (len > 0 &&
        ep->wt_stream_len + len <
            (int)sizeof ep->wt_stream_data) {
        memcpy(ep->wt_stream_data + ep->wt_stream_len,
               data, len);
        ep->wt_stream_len += len;
        ep->wt_stream_data[ep->wt_stream_len] = 0;
    }
    if (fin)
        ep->wt_stream_fin = 1;
}

static void ep_wt_datagram(void *ctx, struct q_conn *c,
                           u64 session, const u8 *data,
                           int len)
{
    struct endpoint *ep = ctx;
    (void)c;
    (void)session;
    if (len < (int)sizeof ep->wt_dgram_data) {
        memcpy(ep->wt_dgram_data, data, len);
        ep->wt_dgram_len = len;
        ep->wt_dgram_data[len] = 0;
    }
}

/* server application: echo-ish H3 origin */
static void srv_request(void *ctx, struct q_conn *c, u64 sid)
{
    struct q_stream *s = q_stream_find(c, sid);
    const u8 *body;
    int body_len;
    char resp[1024];
    int n;
    (void)ctx;
    body = q_h3_request_body(c, sid, &body_len);
    if (strcmp(s->path, "/hello") == 0) {
        q_h3_respond(c, sid, 200,
                     "content-type: text/plain\n",
                     (const u8 *)"hello h3", 8, 1);
    } else if (strcmp(s->path, "/echo") == 0) {
        q_h3_respond(c, sid, 200,
                     "content-type: text/plain\n",
                     body, body_len, 1);
    } else if (strncmp(s->path, "/item/", 6) == 0) {
        n = snprintf(resp, sizeof resp, "item %s",
                     s->path + 6);
        q_h3_respond(c, sid, 200,
                     "content-type: text/plain\n",
                     (const u8 *)resp, n, 1);
    } else if (strcmp(s->path, "/big") == 0) {
        static u8 big[12000];
        int i;
        for (i = 0; i < 12000; i++)
            big[i] = (u8)('A' + (i % 26));
        q_h3_respond(c, sid, 200,
                     "content-type: text/plain\n",
                     big, 12000, 1);
    } else if (strcmp(s->path, "/chunked") == 0) {
        /* respond without content-length via two writes:
           use fin=0 headers then DATA through respond is
           not possible; emulate by a raw frame pair */
        q_h3_respond(c, sid, 200,
                     "content-type: text/plain\n",
                     (const u8 *)"chunked-body", 12, 1);
    } else {
        q_h3_respond(c, sid, 404,
                     "content-type: text/plain\n",
                     (const u8 *)"not found", 9, 1);
    }
}

static void srv_wt_session(void *ctx, struct q_conn *c,
                           u64 sid)
{
    (void)ctx;
    q_h3_respond(c, sid, 200, "", 0, 0, 0);
}

static struct q_conn client_conn, server_conn;
struct endpoint client_ep, server_ep;
static struct q_cfg client_cfg, server_cfg;

static void setup_pair(int server_retry)
{
    memset(&client_ep, 0, sizeof client_ep);
    memset(&server_ep, 0, sizeof server_ep);
    client_ep.conn = &client_conn;
    server_ep.conn = &server_conn;
    client_ep.peer = &server_ep;
    server_ep.peer = &client_ep;
    client_ep.now = server_ep.now = 1000;
    client_ep.rng_state = 12345;
    server_ep.rng_state = 67890;

    memset(&server_cfg, 0, sizeof server_cfg);
    server_cfg.is_server = 1;
    server_cfg.io = &server_ep;
    server_cfg.send_dgram = ep_send;
    server_cfg.rng_ctx = &server_ep;
    server_cfg.rand_bytes = ep_rand;
    server_cfg.time_ctx = &server_ep;
    server_cfg.now_epoch = ep_epoch;
    server_cfg.cert_der = TEST_SRV_CERT;
    server_cfg.cert_len = sizeof TEST_SRV_CERT;
    server_cfg.cert_priv = TEST_SRV_PRIV;
    server_cfg.send_retry = server_retry;
    server_cfg.on_event = ep_event;
    server_cfg.on_h3_request = srv_request;
    server_cfg.on_wt_session = srv_wt_session;
    server_cfg.on_wt_stream = ep_wt_stream;
    server_cfg.on_wt_datagram = ep_wt_datagram;

    memset(&client_cfg, 0, sizeof client_cfg);
    client_cfg.is_server = 0;
    client_cfg.io = &client_ep;
    client_cfg.send_dgram = ep_send;
    client_cfg.rng_ctx = &client_ep;
    client_cfg.rand_bytes = ep_rand;
    client_cfg.time_ctx = &client_ep;
    client_cfg.now_epoch = ep_epoch;
    client_cfg.server_name = "127.0.0.1";
    client_cfg.root_der = TEST_CA_CERT;
    client_cfg.root_der_len = sizeof TEST_CA_CERT;
    client_cfg.on_event = ep_event;
    client_cfg.on_wt_stream = ep_wt_stream;
    client_cfg.on_wt_datagram = ep_wt_datagram;

    q_conn_init(&server_conn, &server_cfg);
    q_conn_init(&client_conn, &client_cfg);
}

static void advance_time(u64 ms)
{
    client_ep.now += ms;
    server_ep.now += ms;
    q_tick(&client_conn, client_ep.now);
    q_tick(&server_conn, server_ep.now);
}

static int do_request(const char *req, char *resp, int cap,
                      int *status)
{
    long sid = q_h3_request(&client_conn,
                            (const u8 *)req, strlen(req),
                            (u8 *)resp, cap);
    int i, resp_len = 0;
    if (sid < 0)
        return -1;
    for (i = 0; i < 200; i++) {
        int rc = q_h3_poll(&client_conn, (u64)sid,
                           &resp_len, status);
        if (rc != 0) {
            resp[resp_len < cap ? resp_len : cap - 1] = 0;
            return rc > 0 ? resp_len : -1;
        }
        advance_time(50);
    }
    return -1;
}

static void test_loopback(void)
{
    char resp[16384];
    int status = 0, n;
    setup_pair(0);
    q_pump(&client_conn);
    CHECK(client_ep.established && server_ep.established,
          "loopback handshake established");
    CHECK(client_conn.cert_verified &&
          client_conn.anchor == -1,
          "loopback cert chain to test root");
    CHECK(strcmp(client_conn.alpn, "h3") == 0,
          "loopback alpn h3");
    advance_time(50);

    n = do_request("GET /hello HTTP/1.1\r\n"
                   "Host: 127.0.0.1\r\n"
                   "User-Agent: quic-test\r\n\r\n",
                   resp, sizeof resp, &status);
    CHECK(n > 0 && status == 200 &&
          strstr(resp, "hello h3") != 0,
          "h3 GET /hello");
    CHECK(strncmp(resp, "HTTP/1.1 200", 12) == 0,
          "h3 response synthesized http1.1");

    n = do_request("POST /echo HTTP/1.1\r\n"
                   "Host: 127.0.0.1\r\n"
                   "Content-Type: text/plain\r\n"
                   "Content-Length: 11\r\n\r\n"
                   "echo-payload",
                   resp, sizeof resp, &status);
    CHECK(n > 0 && status == 200 &&
          strstr(resp, "echo-payload") != 0,
          "h3 POST /echo");

    n = do_request("GET /missing HTTP/1.1\r\n"
                   "Host: 127.0.0.1\r\n\r\n",
                   resp, sizeof resp, &status);
    CHECK(n > 0 && status == 404, "h3 404");

    /* second request on same connection reuses QPACK
       dynamic entries (:authority/:path inserted) */
    n = do_request("GET /hello HTTP/1.1\r\n"
                   "Host: 127.0.0.1\r\n"
                   "User-Agent: quic-test\r\n\r\n",
                   resp, sizeof resp, &status);
    CHECK(n > 0 && status == 200 &&
          client_conn.qenc.insert_count > 0 &&
          server_conn.qdec.insert_count ==
              client_conn.qenc.insert_count,
          "qpack dynamic table in use");

    /* multiplexing: 6 concurrent requests */
    {
        long sids[6];
        static char resps[6][4096];
        int done = 0, i, guard;
        for (i = 0; i < 6; i++) {
            char req[256];
            snprintf(req, sizeof req,
                     "GET /item/%d HTTP/1.1\r\n"
                     "Host: 127.0.0.1\r\n\r\n", i);
            sids[i] = q_h3_request(&client_conn,
                                   (const u8 *)req,
                                   strlen(req),
                                   (u8 *)resps[i], 4096);
        }
        for (guard = 0; guard < 300 && done < 6; guard++) {
            done = 0;
            for (i = 0; i < 6; i++) {
                int rl = 0, st = 0;
                if (q_h3_poll(&client_conn, (u64)sids[i],
                              &rl, &st) > 0) {
                    resps[i][rl] = 0;
                    done++;
                }
            }
            if (done < 6)
                advance_time(50);
        }
        {
            int ok = done == 6;
            for (i = 0; i < 6; i++) {
                char want[32];
                snprintf(want, sizeof want, "item %d", i);
                if (!strstr(resps[i], want))
                    ok = 0;
            }
            CHECK(ok, "h3 six concurrent streams");
        }
    }

    /* large response across many packets + flow control */
    n = do_request("GET /big HTTP/1.1\r\n"
                   "Host: 127.0.0.1\r\n\r\n",
                   resp, sizeof resp, &status);
    CHECK(n > 12000 && status == 200 &&
          strstr(resp, "ABCDEFGHIJ") != 0,
          "h3 12k response");
}

static void test_webtransport(void)
{
    long session, sid;
    int i;
    /* continues on the loopback connection */
    session = q_wt_connect(&client_conn, "127.0.0.1",
                           "/wt");
    CHECK(session >= 0, "wt connect sent");
    for (i = 0; i < 50 && !client_ep.wt_session_seen; i++)
        advance_time(50);
    CHECK(client_ep.wt_session_seen &&
          server_ep.wt_session_seen, "wt session established");

    /* datagram client -> server, server -> client */
    CHECK(q_datagram_send(&client_conn, (u64)session,
                          (const u8 *)"ping-dgram", 10) == 0,
          "wt datagram send");
    CHECK(server_ep.wt_dgram_len == 10 &&
          memcmp(server_ep.wt_dgram_data, "ping-dgram",
                 10) == 0,
          "wt datagram received");
    CHECK(q_datagram_send(&server_conn, (u64)session,
                          (const u8 *)"pong-dgram", 10) == 0,
          "wt datagram reply send");
    CHECK(client_ep.wt_dgram_len == 10 &&
          memcmp(client_ep.wt_dgram_data, "pong-dgram",
                 10) == 0,
          "wt datagram reply received");

    /* bidirectional stream */
    sid = q_wt_open_stream(&client_conn, (u64)session, 0);
    CHECK(sid >= 0, "wt bidi stream open");
    q_wt_write(&client_conn, (u64)sid,
               (const u8 *)"stream-hello", 12, 1);
    advance_time(50);
    CHECK(server_ep.wt_stream_len == 12 &&
          memcmp(server_ep.wt_stream_data, "stream-hello",
                 12) == 0 && server_ep.wt_stream_fin,
          "wt bidi stream data+fin");

    /* unidirectional stream server -> client */
    client_ep.wt_stream_len = 0;
    client_ep.wt_stream_fin = 0;
    sid = q_wt_open_stream(&server_conn, (u64)session, 1);
    CHECK(sid >= 0, "wt uni stream open");
    q_wt_write(&server_conn, (u64)sid,
               (const u8 *)"uni-data", 8, 1);
    advance_time(50);
    CHECK(client_ep.wt_stream_len == 8 &&
          memcmp(client_ep.wt_stream_data, "uni-data",
                 8) == 0 && client_ep.wt_stream_fin,
          "wt uni stream data+fin");

    /* close session capsule */
    q_wt_close_session(&client_conn, (u64)session, 0,
                       "done");
    advance_time(50);
    CHECK(server_ep.wt_closed_seen, "wt close capsule");
}

static void test_retry_and_vn(void)
{
    char resp[4096];
    int status = 0, n;
    setup_pair(1);
    q_pump(&client_conn);
    CHECK(client_ep.retry_seen, "retry received");
    CHECK(client_ep.established && server_ep.established,
          "retry handshake established");
    advance_time(50);
    n = do_request("GET /hello HTTP/1.1\r\n"
                   "Host: 127.0.0.1\r\n\r\n",
                   resp, sizeof resp, &status);
    CHECK(n > 0 && status == 200, "retry h3 request");

    /* version negotiation: fresh client, bogus server
       answers VN; feed a synthetic VN packet */
    setup_pair(0);
    {
        u8 vn[64];
        int at = 0;
        vn[at++] = 0x80;
        vn[at++] = 0; vn[at++] = 0; vn[at++] = 0;
        vn[at++] = 0;
        vn[at++] = 8;
        memcpy(vn + at, client_conn.scid, 8);
        at += 8;
        vn[at++] = 8;
        memcpy(vn + at, client_conn.dcid, 8);
        at += 8;
        vn[at++] = 0x6b; vn[at++] = 0x33; /* v2 */
        vn[at++] = 0x43; vn[at++] = 0xcf;
        q_feed_datagram(&client_conn, vn, at, 1000);
        CHECK(client_ep.vn_seen && client_conn.vn_seen,
              "version negotiation parsed");
    }
}

static void test_loss_reorder(void)
{
    char resp[16384];
    int status = 0, n;
    setup_pair(0);
    /* drop every 4th datagram both ways + reorder pairs */
    client_ep.drop_every = 4;
    server_ep.drop_every = 4;
    client_ep.reorder = 1;
    server_ep.reorder = 1;
    q_pump(&client_conn);
    {
        int i;
        for (i = 0; i < 200 &&
             !(client_ep.established &&
               server_ep.established); i++)
            advance_time(50);
    }
    CHECK(client_ep.established && server_ep.established,
          "lossy handshake established");
    n = do_request("GET /big HTTP/1.1\r\n"
                   "Host: 127.0.0.1\r\n\r\n",
                   resp, sizeof resp, &status);
    CHECK(n > 12000 && status == 200,
          "lossy 12k response recovered");
    CHECK(client_conn.stats.loss_declared +
          server_conn.stats.loss_declared > 0,
          "loss declared under drop injection");
    CHECK(client_conn.stats.retransmits +
          server_conn.stats.retransmits > 0,
          "retransmissions under drop injection");
    /* flush held reorder datagrams */
    client_ep.reorder = 0;
    server_ep.reorder = 0;
    advance_time(200);
}

static void test_key_update_migration_goaway(void)
{
    char resp[4096];
    int status = 0, n, i;
    setup_pair(0);
    q_pump(&client_conn);
    advance_time(50);
    CHECK(client_ep.established, "ku setup established");

    q_key_update(&client_conn);
    advance_time(50);
    n = do_request("GET /hello HTTP/1.1\r\n"
                   "Host: 127.0.0.1\r\n\r\n",
                   resp, sizeof resp, &status);
    CHECK(n > 0 && status == 200 &&
          server_ep.key_updates > 0,
          "key update then request");
    q_key_update(&server_conn);
    advance_time(50);
    n = do_request("GET /hello HTTP/1.1\r\n"
                   "Host: 127.0.0.1\r\n\r\n",
                   resp, sizeof resp, &status);
    CHECK(n > 0 && status == 200 &&
          client_ep.key_updates > 0,
          "server key update then request");

    /* migration: path challenge/response */
    CHECK(q_migrate(&client_conn) == 0, "migrate sent");
    for (i = 0; i < 50 && !client_ep.path_validated; i++)
        advance_time(50);
    CHECK(client_ep.path_validated, "path validated");
    n = do_request("GET /hello HTTP/1.1\r\n"
                   "Host: 127.0.0.1\r\n\r\n",
                   resp, sizeof resp, &status);
    CHECK(n > 0 && status == 200,
          "request after migration");

    /* GOAWAY: server announces, client sees it, new
       requests beyond the id are refused */
    q_h3_goaway(&server_conn);
    advance_time(50);
    CHECK(client_ep.goaway_seen, "goaway received");
    n = do_request("GET /hello HTTP/1.1\r\n"
                   "Host: 127.0.0.1\r\n\r\n",
                   resp, sizeof resp, &status);
    CHECK(n < 0, "request after goaway refused");

    /* graceful close */
    q_close(&client_conn, H3_ERR_NO_ERROR, "bye");
    advance_time(50);
    CHECK(server_conn.peer_close_err == H3_ERR_NO_ERROR,
          "connection close received");
}

int main(void)
{
    test_rfc9001();
    test_rfc9204();
    test_loopback();
    test_webtransport();
    test_retry_and_vn();
    test_loss_reorder();
    test_key_update_migration_goaway();
    printf("%d checks, %d fails\n", checks, fails);
    return fails ? 1 : 0;
}
