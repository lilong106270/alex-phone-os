/* HTTP2-S1 host test: http2.h against RFC 7541
   appendix C examples and synthetic frame legs over
   a mock transport. Build:
     gcc -O1 -Wall -Wextra -o /tmp/http2_test \
         tools/http2_test.c && /tmp/http2_test
   Exit 0 = all checks pass; each check prints a
   line so a failure names its leg. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long u64;

#include "../arm64-p1/http2.h"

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

/* ---------- mock transport ---------- */
struct mock {
    u8 in[262144];
    int in_len, in_off;
    u8 out[262144];
    int out_len;
    int eof;
};
static int mock_write(void *io, const u8 *buf, int len)
{
    struct mock *m = io;
    memcpy(m->out + m->out_len, buf, len);
    m->out_len += len;
    return 0;
}
static int mock_read(void *io, u8 *buf, int cap)
{
    struct mock *m = io;
    int avail = m->in_len - m->in_off;
    if (avail <= 0)
        return m->eof ? -1 : 0;
    if (avail > cap)
        avail = cap;
    memcpy(buf, m->in + m->in_off, avail);
    m->in_off += avail;
    return avail;
}
static void mock_feed(struct mock *m, const u8 *p, int n)
{
    memcpy(m->in + m->in_len, p, n);
    m->in_len += n;
}
static void mock_frame(struct mock *m, int type, int flags,
                       u32 stream, const u8 *p, int plen)
{
    u8 hdr[9];
    hdr[0] = plen >> 16;
    hdr[1] = plen >> 8;
    hdr[2] = plen;
    hdr[3] = type;
    hdr[4] = flags;
    hdr[5] = (stream >> 24) & 0x7f;
    hdr[6] = stream >> 16;
    hdr[7] = stream >> 8;
    hdr[8] = stream;
    mock_feed(m, hdr, 9);
    if (plen)
        mock_feed(m, p, plen);
}

/* field collector for decoder checks */
struct collect {
    char buf[8192];
    int len;
};
static int collect_cb(void *ctx, const u8 *name, int nlen,
                      const u8 *val, int vlen)
{
    struct collect *c = ctx;
    c->len += snprintf(c->buf + c->len,
                       sizeof(c->buf) - c->len,
                       "%.*s=%.*s;", nlen, name, vlen, val);
    return 0;
}

static int hexbytes(const char *hex, u8 *out)
{
    int n = 0;
    while (hex[0] && hex[1]) {
        unsigned int v;
        if (hex[0] == ' ') {
            hex++;
            continue;
        }
        sscanf(hex, "%2x", &v);
        out[n++] = v;
        hex += 2;
    }
    return n;
}

/* RFC 7541 C.4: request examples with Huffman coding.
   Three sequential blocks on one decoder; the dynamic
   table grows 57 -> 110 -> 164 bytes. */
static void test_rfc_c4(void)
{
    static struct h2_sess s;
    static struct mock m;
    struct collect c;
    u8 blk[512];
    int n;
    memset(&m, 0, sizeof m);
    h2_init(&s, &m, mock_write, mock_read);

    n = hexbytes("8286 8441 8cf1 e3c2 e5f2 3a6b a0ab 90f4 "
                 "ff", blk);
    c.len = 0; c.buf[0] = 0;
    CHECK(h2_hpack_decode(&s, blk, n, collect_cb, &c) == 0,
          "rfc-c4.1 decode");
    CHECK(strcmp(c.buf,
                 ":method=GET;:scheme=http;:path=/;"
                 ":authority=www.example.com;") == 0,
          "rfc-c4.1 fields");
    CHECK(s.dec_dyn.size == 57, "rfc-c4.1 dyn size 57");

    n = hexbytes("8286 84be 5886 a8eb 1064 9cbf", blk);
    c.len = 0; c.buf[0] = 0;
    CHECK(h2_hpack_decode(&s, blk, n, collect_cb, &c) == 0,
          "rfc-c4.2 decode");
    CHECK(strcmp(c.buf,
                 ":method=GET;:scheme=http;:path=/;"
                 ":authority=www.example.com;"
                 "cache-control=no-cache;") == 0,
          "rfc-c4.2 fields");
    CHECK(s.dec_dyn.size == 110, "rfc-c4.2 dyn size 110");

    n = hexbytes("8287 85bf 4088 25a8 49e9 5ba9 7d7f 8925 "
                 "a849 e95b b8e8 b4bf", blk);
    c.len = 0; c.buf[0] = 0;
    CHECK(h2_hpack_decode(&s, blk, n, collect_cb, &c) == 0,
          "rfc-c4.3 decode");
    CHECK(strcmp(c.buf,
                 ":method=GET;:scheme=https;"
                 ":path=/index.html;"
                 ":authority=www.example.com;"
                 "custom-key=custom-value;") == 0,
          "rfc-c4.3 fields");
    CHECK(s.dec_dyn.size == 164, "rfc-c4.3 dyn size 164");
}

/* RFC 7541 C.6: response examples with Huffman
   coding, table capped at 256 by the example. */
static void test_rfc_c6(void)
{
    static struct h2_sess s;
    static struct mock m;
    struct collect c;
    u8 blk[512];
    int n;
    memset(&m, 0, sizeof m);
    h2_init(&s, &m, mock_write, mock_read);
    h2_dyn_set_cap(&s.dec_dyn, 256);

    n = hexbytes("4882 6402 5885 aec3 771a 4b61 96d0 7abe "
                 "9410 54d4 44a8 2005 9504 0b81 66e0 82a6 "
                 "2d1b ff6e 919d 29ad 1718 63c7 8f0b 97c8 "
                 "e9ae 82ae 43d3", blk);
    c.len = 0; c.buf[0] = 0;
    CHECK(h2_hpack_decode(&s, blk, n, collect_cb, &c) == 0,
          "rfc-c6.1 decode");
    CHECK(strstr(c.buf, ":status=302;") &&
              strstr(c.buf, "cache-control=private;") &&
              strstr(c.buf,
                     "date=Mon, 21 Oct 2013 20:13:21 GMT;") &&
              strstr(c.buf,
                     "location=https://www.example.com;"),
          "rfc-c6.1 fields");
    CHECK(s.dec_dyn.size == 222, "rfc-c6.1 dyn size 222");

    n = hexbytes("4883 640e ffc1 c0bf", blk);
    c.len = 0; c.buf[0] = 0;
    CHECK(h2_hpack_decode(&s, blk, n, collect_cb, &c) == 0,
          "rfc-c6.2 decode");
    CHECK(strstr(c.buf, ":status=307;") &&
              strstr(c.buf, "cache-control=private;") &&
              strstr(c.buf,
                     "date=Mon, 21 Oct 2013 20:13:21 GMT;") &&
              strstr(c.buf,
                     "location=https://www.example.com;"),
          "rfc-c6.2 fields");
    CHECK(s.dec_dyn.size == 222, "rfc-c6.2 dyn size 222");

    n = hexbytes("88c1 6196 d07a be94 1054 d444 a820 0595 "
                 "040b 8166 e084 a62d 1bff c05a 839b d9ab "
                 "77ad 94e7 821d d7f2 e6c7 b335 dfdf cd5b "
                 "3960 d5af 2708 7f36 72c1 ab27 0fb5 291f "
                 "9587 3160 65c0 03ed 4ee5 b106 3d50 07",
                 blk);
    c.len = 0; c.buf[0] = 0;
    CHECK(h2_hpack_decode(&s, blk, n, collect_cb, &c) == 0,
          "rfc-c6.3 decode");
    CHECK(strstr(c.buf, ":status=200;") &&
              strstr(c.buf, "cache-control=private;") &&
              strstr(c.buf,
                     "date=Mon, 21 Oct 2013 20:13:22 GMT;") &&
              strstr(c.buf,
                     "location=https://www.example.com;") &&
              strstr(c.buf,
                     "content-encoding=gzip;") &&
              strstr(c.buf,
                     "set-cookie=foo=ASDJKHQKBZXOQWEOPIUAXQ"
                     "WEOIU; max-age=3600; version=1;"),
          "rfc-c6.3 fields");
    CHECK(s.dec_dyn.size == 215, "rfc-c6.3 dyn size 215");
}

/* Huffman: RFC examples + all-bytes round trip +
   padding/EOS rejection */
static void test_huffman(void)
{
    u8 enc[4096], dec[4096], all[512];
    int n, i;
    n = h2_huff_encode((const u8 *)"www.example.com", 15,
                       enc);
    CHECK(n == 12 && enc[0] == 0xf1 && enc[1] == 0xe3 &&
              enc[11] == 0xff,
          "huff www.example.com bytes");
    CHECK(h2_huff_decode(enc, n, dec, sizeof dec) == 15 &&
              memcmp(dec, "www.example.com", 15) == 0,
          "huff www.example.com roundtrip");
    for (i = 0; i < 256; i++) {
        all[i] = i;
        all[256 + i] = 255 - i;
    }
    n = h2_huff_encode(all, 512, enc);
    CHECK(h2_huff_decode(enc, n, dec, sizeof dec) == 512 &&
              memcmp(dec, all, 512) == 0,
          "huff all-bytes roundtrip");
    {
        u8 bad1[1] = {0x18}; /* 'a' + zero padding */
        u8 bad2[4] = {0xff, 0xff, 0xff, 0xff}; /* EOS */
        u8 bad3[1] = {0xfe}; /* non-ones partial */
        CHECK(h2_huff_decode(bad1, 1, dec, sizeof dec) < 0,
              "huff bad padding rejected");
        CHECK(h2_huff_decode(bad2, 4, dec, sizeof dec) < 0,
              "huff EOS rejected");
        CHECK(h2_huff_decode(bad3, 1, dec, sizeof dec) < 0,
              "huff partial code rejected");
    }
}

/* encoder <-> decoder round trip across two sessions,
   dynamic table reuse on the second request */
static void test_encode_roundtrip(void)
{
    static struct h2_sess enc_s, dec_s;
    static struct mock m1, m2;
    struct collect c;
    u8 block[4096];
    int at = 0, at2;
    memset(&m1, 0, sizeof m1);
    memset(&m2, 0, sizeof m2);
    h2_init(&enc_s, &m1, mock_write, mock_read);
    h2_init(&dec_s, &m2, mock_write, mock_read);
#define ENC(nm, vl)                                            \
    at = h2_hpack_encode_field(                                \
        &enc_s, block, sizeof block, at, (const u8 *)(nm),     \
        strlen(nm), (const u8 *)(vl), strlen(vl))
    ENC(":method", "GET");
    ENC(":scheme", "https");
    ENC(":authority", "example.com:8443");
    ENC(":path", "/a/b?x=1");
    ENC("user-agent", "AlexPhoneOS/0.1");
    ENC("cookie", "sid=abc; theme=dark");
    ENC("accept", "text/html");
    CHECK(at > 0, "encode block 1");
    c.len = 0; c.buf[0] = 0;
    CHECK(h2_hpack_decode(&dec_s, block, at, collect_cb,
                          &c) == 0,
          "decode block 1");
    CHECK(strcmp(c.buf,
                 ":method=GET;:scheme=https;"
                 ":authority=example.com:8443;"
                 ":path=/a/b?x=1;"
                 "user-agent=AlexPhoneOS/0.1;"
                 "cookie=sid=abc; theme=dark;"
                 "accept=text/html;") == 0,
          "roundtrip fields 1");
    CHECK(enc_s.enc_dyn.size == dec_s.dec_dyn.size &&
              enc_s.enc_dyn.n == dec_s.dec_dyn.n,
          "dyn tables in sync");
    /* second request: authority/path/ua/cookie repeat
       -> indexed references, block must shrink */
    at2 = 0;
    at = 0;
#define ENC2(nm, vl)                                           \
    at2 = h2_hpack_encode_field(                               \
        &enc_s, block, sizeof block, at2, (const u8 *)(nm),    \
        strlen(nm), (const u8 *)(vl), strlen(vl))
    ENC2(":method", "GET");
    ENC2(":scheme", "https");
    ENC2(":authority", "example.com:8443");
    ENC2(":path", "/a/b?x=1");
    ENC2("user-agent", "AlexPhoneOS/0.1");
    ENC2("cookie", "sid=abc; theme=dark");
    CHECK(at2 > 0 && at2 < 24, "encode block 2 indexed");
    c.len = 0; c.buf[0] = 0;
    CHECK(h2_hpack_decode(&dec_s, block, at2, collect_cb,
                          &c) == 0 &&
              strstr(c.buf, ":authority=example.com:8443;") &&
              strstr(c.buf, "cookie=sid=abc; theme=dark;"),
          "roundtrip fields 2");
}

/* ---------- synthetic frame legs ---------- */

/* server-side header block builder using a second
   session's encoder (its enc_dyn is the mirror of
   the client's dec_dyn) */
static int srv_headers(struct h2_sess *srv, u8 *block,
                       int cap, const char *status,
                       const char *clen, const char *ctype)
{
    int at = 0;
    at = h2_hpack_encode_field(srv, block, cap, at,
                               (const u8 *)":status", 7,
                               (const u8 *)status,
                               strlen(status));
    if (clen)
        at = h2_hpack_encode_field(
            srv, block, cap, at,
            (const u8 *)"content-length", 14,
            (const u8 *)clen, strlen(clen));
    if (ctype)
        at = h2_hpack_encode_field(
            srv, block, cap, at,
            (const u8 *)"content-type", 12,
            (const u8 *)ctype, strlen(ctype));
    return at;
}

static const char *REQ_GET =
    "GET /index.html HTTP/1.1\r\n"
    "Host: example.com:8443\r\n"
    "User-Agent: AlexPhoneOS/0.1\r\n"
    "Connection: keep-alive\r\n\r\n";

static void test_basic_exchange(void)
{
    static struct h2_sess s, srv;
    static struct mock m, ms;
    static u8 resp[65536];
    u8 block[4096];
    int si, bl;
    memset(&m, 0, sizeof m);
    memset(&ms, 0, sizeof ms);
    h2_init(&s, &m, mock_write, mock_read);
    h2_init(&srv, &ms, mock_write, mock_read);
    CHECK(h2_client_start(&s) == 0, "client start");
    CHECK(m.out_len == 24 + 9 + 30 + 9 + 4 &&
              memcmp(m.out, "PRI * HTTP/2.0", 14) == 0,
          "preface+settings+wndupd bytes");
    /* server SETTINGS (empty) then response */
    mock_frame(&m, H2_F_SETTINGS, 0, 0, 0, 0);
    si = h2_open_stream(&s, (const u8 *)REQ_GET,
                        strlen(REQ_GET), resp, sizeof resp);
    CHECK(si >= 0, "open stream");
    CHECK(h2_pump(&s) == 0 && s.got_settings &&
              s.st_settings_ack == 0,
          "server settings consumed");
    bl = srv_headers(&srv, block, sizeof block, "200",
                     "5", "text/plain");
    mock_frame(&m, H2_F_HEADERS, 0x4, 1, block, bl);
    mock_frame(&m, H2_F_DATA, 0x1, 1,
               (const u8 *)"hello", 5);
    CHECK(h2_pump(&s) == 0, "pump response");
    CHECK(s.streams[si].done && s.streams[si].status == 200,
          "stream done 200");
    resp[s.streams[si].resp_len] = 0;
    CHECK(strstr((char *)resp, "HTTP/1.1 200 \r\n") &&
              strstr((char *)resp, "content-length: 5\r\n") &&
              strstr((char *)resp, "\r\n\r\nhello"),
          "synthesized response shape");
    CHECK(h2_parkable(&s), "parkable after clean exchange");
    /* second stream reuses session + HPACK dynamic */
    si = h2_open_stream(&s, (const u8 *)REQ_GET,
                        strlen(REQ_GET), resp, sizeof resp);
    CHECK(si >= 0 && s.streams[si].id == 3,
          "second stream id 3");
    bl = srv_headers(&srv, block, sizeof block, "404",
                     "0", 0);
    mock_frame(&m, H2_F_HEADERS, 0x4 | 0x1, 3, block, bl);
    CHECK(h2_pump(&s) == 0 && s.streams[si].done &&
              s.streams[si].status == 404,
          "second stream 404 end-on-headers");
}

static void test_chunked_synthesis(void)
{
    static struct h2_sess s, srv;
    static struct mock m, ms;
    static u8 resp[65536];
    u8 block[4096];
    int si, bl;
    memset(&m, 0, sizeof m);
    memset(&ms, 0, sizeof ms);
    h2_init(&s, &m, mock_write, mock_read);
    h2_init(&srv, &ms, mock_write, mock_read);
    h2_client_start(&s);
    mock_frame(&m, H2_F_SETTINGS, 0, 0, 0, 0);
    si = h2_open_stream(&s, (const u8 *)REQ_GET,
                        strlen(REQ_GET), resp, sizeof resp);
    bl = srv_headers(&srv, block, sizeof block, "200", 0,
                     "text/html");
    mock_frame(&m, H2_F_HEADERS, 0x4, 1, block, bl);
    mock_frame(&m, H2_F_DATA, 0, 1, (const u8 *)"abc", 3);
    mock_frame(&m, H2_F_DATA, 0x1, 1, (const u8 *)"de", 2);
    h2_pump(&s);
    resp[s.streams[si].resp_len] = 0;
    CHECK(s.streams[si].done &&
              strstr((char *)resp,
                     "Transfer-Encoding: chunked\r\n") &&
              strstr((char *)resp,
                     "\r\n\r\n3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n"),
          "chunked synthesis");
    CHECK(s.st_wndupd_sent >= 3,
          "window updates sent (conn raise + data)");
}

static void test_ping_goaway_push(void)
{
    static struct h2_sess s;
    static struct mock m;
    static u8 resp[4096];
    int si, out_before;
    memset(&m, 0, sizeof m);
    h2_init(&s, &m, mock_write, mock_read);
    h2_client_start(&s);
    mock_frame(&m, H2_F_SETTINGS, 0, 0, 0, 0);
    si = h2_open_stream(&s, (const u8 *)REQ_GET,
                        strlen(REQ_GET), resp, sizeof resp);
    /* PING -> ACK with same payload */
    mock_frame(&m, H2_F_PING, 0, 0,
               (const u8 *)"12345678", 8);
    out_before = m.out_len;
    h2_pump(&s);
    /* out also carries the SETTINGS ACK (9 bytes)
       ahead of the PING ACK (17 bytes) */
    CHECK(s.st_ping_ack_sent == 1 &&
              m.out_len == out_before + 9 + 17 &&
              m.out[out_before + 9 + 3] == H2_F_PING &&
              m.out[out_before + 9 + 4] == 0x1 &&
              memcmp(m.out + out_before + 9 + 9,
                     "12345678", 8) == 0,
          "ping ack");
    /* GOAWAY last=0: stream 1 refused/retryable */
    {
        u8 g[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        mock_frame(&m, H2_F_GOAWAY, 0, 0, g, 8);
    }
    h2_pump(&s);
    CHECK(s.streams[si].done && s.streams[si].refused &&
              s.goaway_recv,
          "goaway refuses unprocessed stream");
    CHECK(h2_open_stream(&s, (const u8 *)REQ_GET,
                         strlen(REQ_GET), resp,
                         sizeof resp) < 0,
          "no new streams after goaway");
    CHECK(!h2_parkable(&s), "not parkable after goaway");

    /* PUSH_PROMISE -> connection error */
    memset(&m, 0, sizeof m);
    h2_init(&s, &m, mock_write, mock_read);
    h2_client_start(&s);
    mock_frame(&m, H2_F_SETTINGS, 0, 0, 0, 0);
    si = h2_open_stream(&s, (const u8 *)REQ_GET,
                        strlen(REQ_GET), resp, sizeof resp);
    {
        u8 pp[4] = {0, 0, 0, 2};
        mock_frame(&m, H2_F_PUSH, 0x4, 1, pp, 4);
    }
    CHECK(h2_pump(&s) < 0 && s.dead &&
              s.st_push_rejected == 1 &&
              s.dead_err == H2_E_PROTOCOL,
          "push promise = conn error");
}

static void test_flow_control_send(void)
{
    static struct h2_sess s;
    static struct mock m;
    static u8 resp[4096];
    static char req[8192];
    int si, body = 3000, n;
    memset(&m, 0, sizeof m);
    h2_init(&s, &m, mock_write, mock_read);
    h2_client_start(&s);
    /* peer SETTINGS: INITIAL_WINDOW_SIZE=1000 */
    {
        u8 set[6] = {0, 4, 0, 0, 0x03, 0xe8};
        mock_frame(&m, H2_F_SETTINGS, 0, 0, set, 6);
    }
    h2_pump(&s);
    CHECK(s.peer_init_win == 1000, "peer init win 1000");
    n = snprintf(req, sizeof req,
                 "POST /up HTTP/1.1\r\n"
                 "Host: example.com\r\n"
                 "Content-Type: text/plain\r\n"
                 "Content-Length: %d\r\n\r\n",
                 body);
    memset(req + n, 'x', body);
    si = h2_open_stream(&s, (const u8 *)req, n + body,
                        resp, sizeof resp);
    CHECK(si >= 0, "post stream open");
    /* only 1000 of 3000 body bytes may leave */
    CHECK(s.st_data_out == 1000 &&
              s.streams[si].pend_off == 1000 &&
              !s.streams[si].end_sent,
          "send window respected");
    /* WINDOW_UPDATE stream +2000, conn window is
       65535 so stream window is the binding one */
    {
        u8 w[4] = {0, 0, 0x07, 0xd0};
        mock_frame(&m, H2_F_WNDUPD, 0, 1, w, 4);
    }
    h2_pump(&s);
    CHECK(s.st_data_out == 3000 && s.streams[si].end_sent,
          "window update flushes rest");
    /* window overflow -> FLOW_CONTROL_ERROR */
    {
        u8 w[4] = {0x7f, 0xff, 0xff, 0xff};
        mock_frame(&m, H2_F_WNDUPD, 0, 0, w, 4);
    }
    CHECK(h2_pump(&s) < 0 && s.dead_err == H2_E_FLOW,
          "conn window overflow = flow error");
}

static void test_multiplex(void)
{
    static struct h2_sess s, srv;
    static struct mock m, ms;
    static u8 resp[4][65536];
    u8 block[4096];
    int si[4], i, bl;
    memset(&m, 0, sizeof m);
    memset(&ms, 0, sizeof ms);
    h2_init(&s, &m, mock_write, mock_read);
    h2_init(&srv, &ms, mock_write, mock_read);
    h2_client_start(&s);
    mock_frame(&m, H2_F_SETTINGS, 0, 0, 0, 0);
    for (i = 0; i < 4; i++) {
        si[i] = h2_open_stream(&s, (const u8 *)REQ_GET,
                               strlen(REQ_GET), resp[i],
                               sizeof resp[i]);
        CHECK(si[i] >= 0, "mux open");
    }
    CHECK(h2_active_streams(&s) == 4, "4 streams active");
    /* interleaved responses, reverse order */
    for (i = 3; i >= 0; i--) {
        char body[16];
        int blen = snprintf(body, sizeof body, "body-%d", i);
        char cl[8];
        snprintf(cl, sizeof cl, "%d", blen);
        bl = srv_headers(&srv, block, sizeof block, "200",
                         cl, "text/plain");
        mock_frame(&m, H2_F_HEADERS, 0x4,
                   s.streams[si[i]].id, block, bl);
        mock_frame(&m, H2_F_DATA, 0x1, s.streams[si[i]].id,
                   (const u8 *)body, blen);
    }
    h2_pump(&s);
    for (i = 0; i < 4; i++) {
        char want[16];
        snprintf(want, sizeof want, "body-%d", i);
        resp[i][s.streams[si[i]].resp_len] = 0;
        CHECK(s.streams[si[i]].done &&
                  strstr((char *)resp[i], want),
              "mux stream body isolated");
    }
    CHECK(h2_parkable(&s), "parkable after mux");
}

static void test_continuation_trailers_1xx(void)
{
    static struct h2_sess s, srv;
    static struct mock m, ms;
    static u8 resp[65536];
    u8 block[4096];
    int si, bl;
    memset(&m, 0, sizeof m);
    memset(&ms, 0, sizeof ms);
    h2_init(&s, &m, mock_write, mock_read);
    h2_init(&srv, &ms, mock_write, mock_read);
    h2_client_start(&s);
    mock_frame(&m, H2_F_SETTINGS, 0, 0, 0, 0);
    si = h2_open_stream(&s, (const u8 *)REQ_GET,
                        strlen(REQ_GET), resp, sizeof resp);
    /* 103 Early Hints, then final 200 split across
       HEADERS + CONTINUATION, DATA, trailers */
    bl = srv_headers(&srv, block, sizeof block, "103", 0,
                     0);
    mock_frame(&m, H2_F_HEADERS, 0x4, 1, block, bl);
    bl = srv_headers(&srv, block, sizeof block, "200", 0,
                     "text/plain");
    mock_frame(&m, H2_F_HEADERS, 0, 1, block, bl / 2);
    mock_frame(&m, H2_F_CONT, 0x4, 1, block + bl / 2,
               bl - bl / 2);
    mock_frame(&m, H2_F_DATA, 0, 1, (const u8 *)"hi", 2);
    {
        int at = 0;
        at = h2_hpack_encode_field(
            &srv, block, sizeof block, at,
            (const u8 *)"x-trailer", 9,
            (const u8 *)"done", 4);
        mock_frame(&m, H2_F_HEADERS, 0x4 | 0x1, 1, block,
                   at);
    }
    h2_pump(&s);
    resp[s.streams[si].resp_len] = 0;
    CHECK(s.streams[si].done &&
              s.streams[si].status == 200 &&
              strstr((char *)resp, "2\r\nhi\r\n0\r\n\r\n") &&
              !strstr((char *)resp, "x-trailer"),
          "1xx + continuation + trailers");
}

static void test_protocol_violations(void)
{
    static struct h2_sess s;
    static struct mock m;
    static u8 resp[4096];
    /* first frame not SETTINGS */
    memset(&m, 0, sizeof m);
    h2_init(&s, &m, mock_write, mock_read);
    h2_client_start(&s);
    mock_frame(&m, H2_F_PING, 0, 0,
               (const u8 *)"12345678", 8);
    CHECK(h2_pump(&s) < 0 && s.dead_err == H2_E_PROTOCOL,
          "first frame must be settings");
    /* DATA on idle stream */
    memset(&m, 0, sizeof m);
    h2_init(&s, &m, mock_write, mock_read);
    h2_client_start(&s);
    mock_frame(&m, H2_F_SETTINGS, 0, 0, 0, 0);
    mock_frame(&m, H2_F_DATA, 0x1, 5, (const u8 *)"x", 1);
    CHECK(h2_pump(&s) < 0 && s.dead_err == H2_E_PROTOCOL,
          "data on idle stream = protocol error");
    /* oversized frame */
    memset(&m, 0, sizeof m);
    h2_init(&s, &m, mock_write, mock_read);
    h2_client_start(&s);
    mock_frame(&m, H2_F_SETTINGS, 0, 0, 0, 0);
    {
        u8 hdr[9] = {0x01, 0x00, 0x01, H2_F_DATA, 0,
                     0, 0, 0, 1};
        mock_feed(&m, hdr, 9);
    }
    CHECK(h2_pump(&s) < 0 &&
              s.dead_err == H2_E_FRAME_SIZE,
          "oversized frame = frame size error");
    (void)resp;
}

int main(void)
{
    test_huffman();
    test_rfc_c4();
    test_rfc_c6();
    test_encode_roundtrip();
    test_basic_exchange();
    test_chunked_synthesis();
    test_ping_goaway_push();
    test_flow_control_send();
    test_multiplex();
    test_continuation_trailers_1xx();
    test_protocol_violations();
    printf("HTTP2 HOST TEST %s checks=%d fails=%d\n",
           fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
