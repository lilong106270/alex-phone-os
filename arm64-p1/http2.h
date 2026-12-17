/* HTTP2-S1: HTTP/2 client core (RFC 9113 + HPACK
   RFC 7541), header-only in the tls.h mould: no
   globals, all state in h2_sess, transport injected
   as callbacks so the same source runs in the guest
   (over tls_read_app / tls_write_app, BUILD_UI only)
   and in the host test (tools/http2_test.c, mock
   transport, RFC 7541 appendix C examples + synthetic
   frame legs).

   Shape: the caller hands over a whole HTTP/1.1
   request (request line + headers + body, exactly
   what the serial walk / TLS engine / JSF builders
   already produce) and a response buffer; the core
   translates the request to pseudo-headers + HPACK
   HEADERS (+ DATA), and synthesizes the response
   back into HTTP/1.1 shape in the caller's buffer
   (status line, headers, body - chunked-framed when
   the h2 response carries no Content-Length). Every
   downstream consumer (web_split_response, framing,
   cookies, redirects, downloads, JSF streaming)
   therefore sees byte shapes it already understands,
   and the three fetch paths share one translation.

   Multiplexing: up to H2_MAX_STREAMS concurrent
   streams per session, each with its own caller
   response buffer. h2_pump() reads whatever frames
   are available, distributes DATA/HEADERS to their
   streams, answers PING/SETTINGS, replenishes flow
   windows as DATA is consumed, and flushes queued
   request bodies as send windows open.

   Stated profile (the subset this client speaks,
   everything else is refused loudly, never guessed):
   - ALPN "h2" only (negotiated in tls.h); no h2c
     prior-knowledge, no Upgrade.
   - SETTINGS we send: HEADER_TABLE_SIZE 4096,
     ENABLE_PUSH 0, MAX_CONCURRENT_STREAMS 16,
     INITIAL_WINDOW_SIZE 1 MiB, MAX_FRAME_SIZE 16384.
     The connection receive window is raised to 1 MiB
     with an initial WINDOW_UPDATE.
   - Server push is disabled; a PUSH_PROMISE is a
     connection error PROTOCOL_ERROR (RFC 9113 6.6:
     an endpoint that set ENABLE_PUSH to 0 MUST treat
     receipt as a connection error), counted in
     stats.push_rejected before the GOAWAY goes out.
   - PRIORITY frames are parsed and ignored (the
     RFC 7540 priority tree is deprecated; we send no
     priorities). Unknown frame types are skipped.
   - Trailers are consumed (HPACK state stays in
     sync) and dropped: the synthesized response is
     already framed by then.
   - 1xx header blocks are consumed and dropped
     (101 is a protocol error here - no upgrade).
   - Header blocks up to H2_HDRBLOCK_CAP across
     HEADERS+CONTINUATION; a decoded header list
     over H2_HDRLIST_CAP is COMPRESSION_ERROR.
   - Response bodies truncate at the caller's buffer
     exactly like the HTTP/1.1 paths (RST_STREAM
     CANCEL, stream marked done-truncated); the
     session itself stays usable.
   - Flow control is honoured both ways: request
     DATA never exceeds min(stream, connection)
     window or the peer MAX_FRAME_SIZE; receive
     windows are replenished per consumed DATA frame.
     Window overflow is FLOW_CONTROL_ERROR.
   - GOAWAY: streams above last_stream_id are marked
     refused (retryable - the request was never
     processed); streams at or below it run to
     completion. No new streams after GOAWAY either
     way.
   - The first frame from the server must be
     SETTINGS (RFC 9113 3.4); anything else is
     PROTOCOL_ERROR. */
#ifndef HTTP2_H
#define HTTP2_H

#define H2_MAX_STREAMS 8
#define H2_HDRBLOCK_CAP 16384
#define H2_HDRLIST_CAP 65536
#define H2_FRAME_CAP 16384 /* our SETTINGS_MAX_FRAME_SIZE */
#define H2_RECV_WIN 1048576
#define H2_DYN_CAP 4096 /* our SETTINGS_HEADER_TABLE_SIZE */
#define H2_DYN_ENTRIES 96

/* frame types */
#define H2_F_DATA 0x0
#define H2_F_HEADERS 0x1
#define H2_F_PRIORITY 0x2
#define H2_F_RST 0x3
#define H2_F_SETTINGS 0x4
#define H2_F_PUSH 0x5
#define H2_F_PING 0x6
#define H2_F_GOAWAY 0x7
#define H2_F_WNDUPD 0x8
#define H2_F_CONT 0x9

/* error codes */
#define H2_E_NO_ERROR 0x0
#define H2_E_PROTOCOL 0x1
#define H2_E_INTERNAL 0x2
#define H2_E_FLOW 0x3
#define H2_E_SETTINGS 0x4
#define H2_E_FRAME_SIZE 0x6
#define H2_E_REFUSED 0x7
#define H2_E_CANCEL 0x8
#define H2_E_COMPRESSION 0x9

/* stream states (client view) */
#define H2_ST_IDLE 0
#define H2_ST_OPEN 1      /* request sent, response pending */
#define H2_ST_HALF_REMOTE 2 /* END_STREAM seen: complete */
#define H2_ST_CLOSED 3    /* RST / refused / truncated */

struct h2_stream {
    int used;
    u32 id;
    int state;
    int done;       /* response complete (or failed) */
    int err;        /* H2_E_* when failed, else 0 */
    int refused;    /* GOAWAY/RST REFUSED: never processed */
    int truncated;  /* response hit the caller cap */
    int status;     /* :status, 0 until final HEADERS */
    int hdr_done;   /* final header block synthesized */
    int chunked;    /* synthesized chunked framing */
    long long clen; /* declared Content-Length, -1 none */
    long long body_got;
    u8 *resp;       /* caller buffer (synthesized 1.1) */
    int resp_cap;
    int resp_len;
    int send_win;   /* peer-granted stream window */
    const u8 *pend; /* unsent request body (caller-owned) */
    int pend_len;
    int pend_off;
    int end_sent;   /* END_STREAM sent on HEADERS/DATA */
};

struct h2_dyn_ent {
    int name_off, name_len;
    int val_off, val_len;
    int size; /* name+value+32 */
};

/* one HPACK dynamic table: entries newest-first in
   ent[], strings packed in arena[] (compacted on
   evict; sizes are small by construction) */
struct h2_dyn {
    struct h2_dyn_ent ent[H2_DYN_ENTRIES];
    int n;
    int size;     /* sum of entry sizes */
    int cap;      /* current maximum (SETTINGS) */
    u8 arena[H2_DYN_CAP + 1024];
    int arena_len;
};

struct h2_sess {
    void *io;
    /* write everything; 0 ok, -1 failed */
    int (*write_all)(void *io, const u8 *buf, int len);
    /* >0 bytes, 0 = would block / timeout, -1 = EOF/err */
    int (*read_some)(void *io, u8 *buf, int cap);

    int started;     /* preface + our SETTINGS sent */
    int dead;        /* connection error / EOF: unusable */
    int dead_err;    /* H2_E_* that killed it */
    int got_settings;
    int goaway_sent;
    int goaway_recv;
    u32 goaway_last; /* peer last_stream_id */
    u32 next_id;     /* next client stream id (odd) */
    u32 max_peer_id; /* highest server-initiated id seen */

    /* peer SETTINGS (defaults until theirs arrive) */
    int peer_table_size;
    int peer_push;
    int peer_max_conc;
    int peer_init_win;
    int peer_max_frame;
    int enc_size_pending; /* dynamic table size update
                             owed at next header block */

    int conn_send_win;
    int conn_recv_win; /* remaining, for accounting */

    struct h2_dyn enc_dyn; /* our encoder table */
    struct h2_dyn dec_dyn; /* decoder table (peer's) */

    struct h2_stream streams[H2_MAX_STREAMS];

    /* frame reassembly: 9-byte header then payload */
    u8 fh[9];
    int fh_len;
    u8 payload[H2_FRAME_CAP];
    int pay_len;  /* expected payload length */
    int pay_got;
    int in_frame; /* header parsed, payload pending */

    /* header block accumulation (HEADERS+CONTINUATION) */
    u8 hblock[H2_HDRBLOCK_CAP];
    int hblock_len;
    u32 hblock_stream;
    int hblock_end;    /* END_STREAM on the HEADERS */
    int hblock_active; /* expecting CONTINUATION */

    /* stats for markers / fixture assertions */
    int st_frames_in;
    int st_streams_opened;
    int st_settings_ack;
    int st_ping_ack_sent;
    int st_ping_ack_recv;
    int st_push_rejected;
    int st_wndupd_sent;
    int st_rst_recv;
    int st_goaway_recv;
    long long st_data_in;
    long long st_data_out;
};

/* ---------------- small helpers ---------------- */

static int h2_slen(const char *s)
{
    int n = 0;
    while (s[n])
        n++;
    return n;
}

static int h2_memeq(const u8 *a, const char *b, int n)
{
    int i;
    for (i = 0; i < n; i++)
        if (a[i] != (u8)b[i])
            return 0;
    return b[n] == 0;
}

static int h2_bytes_eq(const u8 *a, const u8 *b, int n)
{
    int i;
    for (i = 0; i < n; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

static int h2_ci_eq(const u8 *a, int alen, const char *b)
{
    int i;
    for (i = 0; i < alen; i++) {
        int ca = a[i], cb = (u8)b[i];
        if (ca >= 'A' && ca <= 'Z')
            ca += 32;
        if (cb >= 'A' && cb <= 'Z')
            cb += 32;
        if (ca != cb)
            return 0;
    }
    return b[alen] == 0;
}

static void h2_memcpy(u8 *d, const u8 *s, int n)
{
    int i;
    for (i = 0; i < n; i++)
        d[i] = s[i];
}

/* ---------------- HPACK static table (RFC 7541 A) -- */

struct h2_static_ent {
    const char *name;
    const char *value;
};
static const struct h2_static_ent H2_STATIC[61] = {
    {":authority", ""},          {":method", "GET"},
    {":method", "POST"},         {":path", "/"},
    {":path", "/index.html"},    {":scheme", "http"},
    {":scheme", "https"},        {":status", "200"},
    {":status", "204"},          {":status", "206"},
    {":status", "304"},          {":status", "400"},
    {":status", "404"},          {":status", "500"},
    {"accept-charset", ""},      {"accept-encoding", "gzip, deflate"},
    {"accept-language", ""},     {"accept-ranges", ""},
    {"accept", ""},              {"access-control-allow-origin", ""},
    {"age", ""},                 {"allow", ""},
    {"authorization", ""},       {"cache-control", ""},
    {"content-disposition", ""}, {"content-encoding", ""},
    {"content-language", ""},    {"content-length", ""},
    {"content-location", ""},    {"content-range", ""},
    {"content-type", ""},        {"cookie", ""},
    {"date", ""},                {"etag", ""},
    {"expect", ""},              {"expires", ""},
    {"from", ""},                {"host", ""},
    {"if-match", ""},            {"if-modified-since", ""},
    {"if-none-match", ""},       {"if-range", ""},
    {"if-unmodified-since", ""}, {"last-modified", ""},
    {"link", ""},                {"location", ""},
    {"max-forwards", ""},        {"proxy-authenticate", ""},
    {"proxy-authorization", ""}, {"range", ""},
    {"referer", ""},             {"refresh", ""},
    {"retry-after", ""},         {"server", ""},
    {"set-cookie", ""},          {"strict-transport-security", ""},
    {"transfer-encoding", ""},   {"user-agent", ""},
    {"vary", ""},                {"via", ""},
    {"www-authenticate", ""},
};

/* ---------------- HPACK Huffman (RFC 7541 B) -------
   Code/length pairs for symbols 0..256 (256 = EOS),
   transcribed from the RFC appendix (normative
   constants only; the codec below is ours). The raw
   fixture (tools/http2-raw-fixture.py) parses this
   table back out of this file so host, guest and
   fixture can never disagree about the constants. */
static const unsigned int H2_HUFF_CODE[257] = {
    0x1ff8, 0x7fffd8, 0xfffffe2, 0xfffffe3, 0xfffffe4,
    0xfffffe5, 0xfffffe6, 0xfffffe7, 0xfffffe8, 0xffffea,
    0x3ffffffc, 0xfffffe9, 0xfffffea, 0x3ffffffd, 0xfffffeb,
    0xfffffec, 0xfffffed, 0xfffffee, 0xfffffef, 0xffffff0,
    0xffffff1, 0xffffff2, 0x3ffffffe, 0xffffff3, 0xffffff4,
    0xffffff5, 0xffffff6, 0xffffff7, 0xffffff8, 0xffffff9,
    0xffffffa, 0xffffffb, 0x14, 0x3f8, 0x3f9, 0xffa,
    0x1ff9, 0x15, 0xf8, 0x7fa, 0x3fa, 0x3fb, 0xf9, 0x7fb,
    0xfa, 0x16, 0x17, 0x18, 0x0, 0x1, 0x2, 0x19, 0x1a,
    0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x5c, 0xfb, 0x7ffc,
    0x20, 0xffb, 0x3fc, 0x1ffa, 0x21, 0x5d, 0x5e, 0x5f,
    0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x6b, 0x6c, 0x6d, 0x6e, 0x6f, 0x70, 0x71,
    0x72, 0xfc, 0x73, 0xfd, 0x1ffb, 0x7fff0, 0x1ffc,
    0x3ffc, 0x22, 0x7ffd, 0x3, 0x23, 0x4, 0x24, 0x5, 0x25,
    0x26, 0x27, 0x6, 0x74, 0x75, 0x28, 0x29, 0x2a, 0x7,
    0x2b, 0x76, 0x2c, 0x8, 0x9, 0x2d, 0x77, 0x78, 0x79,
    0x7a, 0x7b, 0x7ffe, 0x7fc, 0x3ffd, 0x1ffd, 0xffffffc,
    0xfffe6, 0x3fffd2, 0xfffe7, 0xfffe8, 0x3fffd3,
    0x3fffd4, 0x3fffd5, 0x7fffd9, 0x3fffd6, 0x7fffda,
    0x7fffdb, 0x7fffdc, 0x7fffdd, 0x7fffde, 0xffffeb,
    0x7fffdf, 0xffffec, 0xffffed, 0x3fffd7, 0x7fffe0,
    0xffffee, 0x7fffe1, 0x7fffe2, 0x7fffe3, 0x7fffe4,
    0x1fffdc, 0x3fffd8, 0x7fffe5, 0x3fffd9, 0x7fffe6,
    0x7fffe7, 0xffffef, 0x3fffda, 0x1fffdd, 0xfffe9,
    0x3fffdb, 0x3fffdc, 0x7fffe8, 0x7fffe9, 0x1fffde,
    0x7fffea, 0x3fffdd, 0x3fffde, 0xfffff0, 0x1fffdf,
    0x3fffdf, 0x7fffeb, 0x7fffec, 0x1fffe0, 0x1fffe1,
    0x3fffe0, 0x1fffe2, 0x7fffed, 0x3fffe1, 0x7fffee,
    0x7fffef, 0xfffea, 0x3fffe2, 0x3fffe3, 0x3fffe4,
    0x7ffff0, 0x3fffe5, 0x3fffe6, 0x7ffff1, 0x3ffffe0,
    0x3ffffe1, 0xfffeb, 0x7fff1, 0x3fffe7, 0x7ffff2,
    0x3fffe8, 0x1ffffec, 0x3ffffe2, 0x3ffffe3, 0x3ffffe4,
    0x7ffffde, 0x7ffffdf, 0x3ffffe5, 0xfffff1, 0x1ffffed,
    0x7fff2, 0x1fffe3, 0x3ffffe6, 0x7ffffe0, 0x7ffffe1,
    0x3ffffe7, 0x7ffffe2, 0xfffff2, 0x1fffe4, 0x1fffe5,
    0x3ffffe8, 0x3ffffe9, 0xffffffd, 0x7ffffe3, 0x7ffffe4,
    0x7ffffe5, 0xfffec, 0xfffff3, 0xfffed, 0x1fffe6,
    0x3fffe9, 0x1fffe7, 0x1fffe8, 0x7ffff3, 0x3fffea,
    0x3fffeb, 0x1ffffee, 0x1ffffef, 0xfffff4, 0xfffff5,
    0x3ffffea, 0x7ffff4, 0x3ffffeb, 0x7ffffe6, 0x3ffffec,
    0x3ffffed, 0x7ffffe7, 0x7ffffe8, 0x7ffffe9, 0x7ffffea,
    0x7ffffeb, 0xffffffe, 0x7ffffec, 0x7ffffed, 0x7ffffee,
    0x7ffffef, 0x7fffff0, 0x3ffffee, 0x3fffffff,
};
static const u8 H2_HUFF_LEN[257] = {
    13, 23, 28, 28, 28, 28, 28, 28, 28, 24, 30, 28, 28,
    30, 28, 28, 28, 28, 28, 28, 28, 28, 30, 28, 28, 28,
    28, 28, 28, 28, 28, 28, 6, 10, 10, 12, 13, 6, 8,
    11, 10, 10, 8, 11, 8, 6, 6, 6, 5, 5, 5, 6,
    6, 6, 6, 6, 6, 6, 7, 8, 15, 6, 12, 10, 13,
    6, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
    7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 8, 7, 8,
    13, 19, 13, 14, 6, 15, 5, 6, 5, 6, 5, 6, 6,
    6, 5, 7, 7, 6, 6, 6, 5, 6, 7, 6, 5, 5,
    6, 7, 7, 7, 7, 7, 15, 11, 14, 13, 28, 20, 22,
    20, 20, 22, 22, 22, 23, 22, 23, 23, 23, 23, 23, 24,
    23, 24, 24, 22, 23, 24, 23, 23, 23, 23, 21, 22, 23,
    22, 23, 23, 24, 22, 21, 20, 22, 22, 23, 23, 21, 23,
    22, 22, 24, 21, 22, 23, 23, 21, 21, 22, 21, 23, 22,
    23, 23, 20, 22, 22, 22, 23, 22, 22, 23, 26, 26, 20,
    19, 22, 23, 22, 25, 26, 26, 26, 27, 27, 26, 24, 25,
    19, 21, 26, 27, 27, 26, 27, 24, 21, 21, 26, 26, 28,
    27, 27, 27, 20, 24, 20, 21, 22, 21, 21, 23, 22, 22,
    25, 25, 24, 24, 26, 23, 26, 27, 26, 26, 27, 27, 27,
    27, 27, 28, 27, 27, 27, 27, 27, 26, 30,
};

/* Huffman-decode src[0..len) into dst (cap bytes).
   Returns decoded length or -1 (EOS symbol, padding
   longer than 7 bits, or padding not all ones, or
   dst overflow). Bit-walk over the code table: the
   codes are canonical-prefix, so accumulating bits
   and matching (code,len) is exact; header strings
   are short, the linear scan is never hot. */
static int h2_huff_decode(const u8 *src, int len,
                          u8 *dst, int cap)
{
    unsigned int acc = 0;
    int nbits = 0, out = 0, i, b;
    for (i = 0; i < len; i++) {
        for (b = 7; b >= 0; b--) {
            int sym;
            acc = (acc << 1) | ((src[i] >> b) & 1);
            nbits++;
            if (nbits > 30)
                return -1;
            for (sym = 0; sym < 257; sym++) {
                if (H2_HUFF_LEN[sym] == nbits &&
                    H2_HUFF_CODE[sym] == acc)
                    break;
            }
            if (sym < 257) {
                if (sym == 256)
                    return -1; /* EOS in string */
                if (out >= cap)
                    return -1;
                dst[out++] = (u8)sym;
                acc = 0;
                nbits = 0;
            }
        }
    }
    /* padding: fewer than 8 bits, all ones (EOS
       prefix), and not a complete symbol (handled
       above: a full match would have reset nbits) */
    if (nbits >= 8)
        return -1;
    if (nbits > 0 && acc != ((1u << nbits) - 1))
        return -1;
    return out;
}

static int h2_huff_encoded_len(const u8 *src, int len)
{
    int bits = 0, i;
    for (i = 0; i < len; i++)
        bits += H2_HUFF_LEN[src[i]];
    return (bits + 7) / 8;
}

/* Huffman-encode; dst must hold h2_huff_encoded_len.
   Returns bytes written. */
static int h2_huff_encode(const u8 *src, int len, u8 *dst)
{
    unsigned long long acc = 0;
    int nbits = 0, out = 0, i;
    for (i = 0; i < len; i++) {
        acc = (acc << H2_HUFF_LEN[src[i]]) |
              H2_HUFF_CODE[src[i]];
        nbits += H2_HUFF_LEN[src[i]];
        while (nbits >= 8) {
            nbits -= 8;
            dst[out++] = (u8)(acc >> nbits);
        }
        acc &= nbits ? ((1ull << nbits) - 1) : 0;
    }
    if (nbits > 0) {
        int pad = 8 - nbits;
        dst[out++] = (u8)((acc << pad) | ((1u << pad) - 1));
    }
    return out;
}

/* ---------------- HPACK dynamic table --------------
   Entry size = name + value + 32 (RFC 7541 4.1).
   Index 62 is the newest entry. Eviction drops from
   the oldest end until the table fits its cap; an
   entry larger than the cap empties the table and
   is itself not stored. */

static void h2_dyn_init(struct h2_dyn *d, int cap)
{
    d->n = 0;
    d->size = 0;
    d->cap = cap;
    d->arena_len = 0;
}

/* rebuild the arena from live entries (oldest-first
   order in ent[] is newest-first; compaction walks
   newest to oldest and rewrites offsets) */
static void h2_dyn_compact(struct h2_dyn *d)
{
    static u8 tmp[H2_DYN_CAP + 1024];
    int i, at = 0;
    for (i = 0; i < d->n; i++) {
        struct h2_dyn_ent *e = &d->ent[i];
        h2_memcpy(tmp + at, d->arena + e->name_off,
                  e->name_len);
        e->name_off = at;
        at += e->name_len;
        h2_memcpy(tmp + at, d->arena + e->val_off,
                  e->val_len);
        e->val_off = at;
        at += e->val_len;
    }
    h2_memcpy(d->arena, tmp, at);
    d->arena_len = at;
}

static void h2_dyn_evict(struct h2_dyn *d)
{
    while (d->n > 0 && d->size > d->cap) {
        d->n--;
        d->size -= d->ent[d->n].size;
    }
    if (d->arena_len > H2_DYN_CAP)
        h2_dyn_compact(d);
}

static void h2_dyn_set_cap(struct h2_dyn *d, int cap)
{
    d->cap = cap;
    h2_dyn_evict(d);
}

/* insert at the front; caller guarantees name/value
   lengths are sane (each < H2_DYN_CAP) */
static void h2_dyn_insert(struct h2_dyn *d,
                          const u8 *name, int nlen,
                          const u8 *val, int vlen)
{
    int esize = nlen + vlen + 32, i;
    struct h2_dyn_ent *e;
    if (esize > d->cap) {
        /* too big to ever store: table empties */
        d->n = 0;
        d->size = 0;
        d->arena_len = 0;
        return;
    }
    while (d->size + esize > d->cap && d->n > 0) {
        d->n--;
        d->size -= d->ent[d->n].size;
    }
    if (d->n >= H2_DYN_ENTRIES) {
        d->n--;
        d->size -= d->ent[d->n].size;
    }
    if (d->arena_len + nlen + vlen >
        (int)sizeof(d->arena))
        h2_dyn_compact(d);
    for (i = d->n; i > 0; i--)
        d->ent[i] = d->ent[i - 1];
    e = &d->ent[0];
    e->name_off = d->arena_len;
    e->name_len = nlen;
    h2_memcpy(d->arena + d->arena_len, name, nlen);
    d->arena_len += nlen;
    e->val_off = d->arena_len;
    e->val_len = vlen;
    h2_memcpy(d->arena + d->arena_len, val, vlen);
    d->arena_len += vlen;
    e->size = esize;
    d->n++;
    d->size += esize;
}

/* resolve an index (1-based across static+dynamic)
   to name/value slices. Returns 0 ok, -1 bad index.
   Slices point into static strings or the dyn arena;
   the caller copies before mutating the table. */
static int h2_hpack_lookup(struct h2_dyn *d, int idx,
                           const u8 **name, int *nlen,
                           const u8 **val, int *vlen)
{
    if (idx >= 1 && idx <= 61) {
        *name = (const u8 *)H2_STATIC[idx - 1].name;
        *nlen = h2_slen(H2_STATIC[idx - 1].name);
        *val = (const u8 *)H2_STATIC[idx - 1].value;
        *vlen = h2_slen(H2_STATIC[idx - 1].value);
        return 0;
    }
    idx -= 62;
    if (idx < 0 || idx >= d->n)
        return -1;
    *name = d->arena + d->ent[idx].name_off;
    *nlen = d->ent[idx].name_len;
    *val = d->arena + d->ent[idx].val_off;
    *vlen = d->ent[idx].val_len;
    return 0;
}

/* ---------------- HPACK primitives ----------------- */

/* prefix integer (RFC 7541 5.1): first byte already
   consumed by caller pattern - here buf[0] carries
   the prefix bits. Returns bytes consumed or -1. */
static int h2_hpack_int(const u8 *buf, int len,
                        int prefix, int *out)
{
    int mask = (1 << prefix) - 1;
    int v, i = 1, shift = 0;
    if (len < 1)
        return -1;
    v = buf[0] & mask;
    if (v < mask) {
        *out = v;
        return 1;
    }
    for (;;) {
        int b;
        if (i >= len || i > 5)
            return -1;
        b = buf[i++];
        if (shift > 28)
            return -1;
        v += (b & 0x7f) << shift;
        shift += 7;
        if (!(b & 0x80))
            break;
        if (v > 0x3fffffff)
            return -1;
    }
    *out = v;
    return i;
}

static int h2_hpack_put_int(u8 *buf, int cap, int at,
                            int prefix, int flags, int v)
{
    int mask = (1 << prefix) - 1;
    if (at >= cap)
        return -1;
    if (v < mask) {
        buf[at++] = (u8)(flags | v);
        return at;
    }
    buf[at++] = (u8)(flags | mask);
    v -= mask;
    while (v >= 128) {
        if (at >= cap)
            return -1;
        buf[at++] = (u8)((v & 0x7f) | 0x80);
        v >>= 7;
    }
    if (at >= cap)
        return -1;
    buf[at++] = (u8)v;
    return at;
}

/* string literal: Huffman when it is strictly
   shorter, raw otherwise (RFC 7541 5.2) */
static int h2_hpack_put_str(u8 *buf, int cap, int at,
                            const u8 *s, int slen)
{
    int hlen = h2_huff_encoded_len(s, slen);
    if (hlen < slen) {
        at = h2_hpack_put_int(buf, cap, at, 7, 0x80,
                              hlen);
        if (at < 0 || at + hlen > cap)
            return -1;
        h2_huff_encode(s, slen, buf + at);
        return at + hlen;
    }
    at = h2_hpack_put_int(buf, cap, at, 7, 0, slen);
    if (at < 0 || at + slen > cap)
        return -1;
    h2_memcpy(buf + at, s, slen);
    return at + slen;
}

/* decode one string literal at buf[0..len) into dst.
   Returns bytes consumed or -1; *out_len set. */
static int h2_hpack_get_str(const u8 *buf, int len,
                            u8 *dst, int cap,
                            int *out_len)
{
    int slen, used, huff;
    if (len < 1)
        return -1;
    huff = buf[0] & 0x80;
    used = h2_hpack_int(buf, len, 7, &slen);
    if (used < 0 || used + slen > len)
        return -1;
    if (huff) {
        int d = h2_huff_decode(buf + used, slen, dst,
                               cap);
        if (d < 0)
            return -1;
        *out_len = d;
    } else {
        if (slen > cap)
            return -1;
        h2_memcpy(dst, buf + used, slen);
        *out_len = slen;
    }
    return used + slen;
}

/* ---------------- HPACK encoder --------------------
   Policy: exact (name,value) match anywhere in
   static+dynamic -> indexed. Name match in static
   (or dynamic) -> literal with incremental indexing
   for :authority/:path/cookie/user-agent (the
   repeat-heavy request fields; this is what makes
   the dynamic table earn its keep on subresource
   batches), literal without indexing for the rest.
   No match -> literal with incremental indexing
   when the name is one of the repeat set, else
   without. Never-indexed is never emitted (we have
   no field that needs the signal; cookie rides
   incremental like browsers' HPACK does). */

static int h2_enc_repeat_name(const u8 *name, int nlen)
{
    return h2_memeq(name, ":authority", nlen) ||
           h2_memeq(name, ":path", nlen) ||
           h2_ci_eq(name, nlen, "cookie") ||
           h2_ci_eq(name, nlen, "user-agent") ||
           h2_ci_eq(name, nlen, "accept") ||
           h2_ci_eq(name, nlen, "referer");
}

/* find exact match / name match. Returns index of
   exact match, else 0; *name_idx gets a name-match
   index or 0. Dynamic entries are searched newest
   first so repeats hit the freshest copy. */
static int h2_enc_find(struct h2_dyn *d,
                       const u8 *name, int nlen,
                       const u8 *val, int vlen,
                       int *name_idx)
{
    int i;
    *name_idx = 0;
    for (i = 0; i < d->n; i++) {
        struct h2_dyn_ent *e = &d->ent[i];
        if (e->name_len == nlen &&
            h2_bytes_eq(d->arena + e->name_off, name,
                        nlen)) {
            if (!*name_idx)
                *name_idx = 62 + i;
            if (e->val_len == vlen) {
                int k, same = 1;
                for (k = 0; k < vlen; k++)
                    if (d->arena[e->val_off + k] !=
                        val[k])
                        same = 0;
                if (same)
                    return 62 + i;
            }
        }
    }
    for (i = 0; i < 61; i++) {
        const char *sn = H2_STATIC[i].name;
        const char *sv = H2_STATIC[i].value;
        if (h2_slen(sn) == nlen &&
            h2_memeq(name, sn, nlen)) {
            if (!*name_idx)
                *name_idx = i + 1;
            if (h2_slen(sv) == vlen &&
                h2_memeq(val, sv, vlen))
                return i + 1;
        }
    }
    return 0;
}

/* encode one field into buf at offset at. Returns
   new offset or -1. Name must be lowercase already
   (the request translator lowercases; pseudo-headers
   are lowercase by construction). */
static int h2_hpack_encode_field(struct h2_sess *s,
                                 u8 *buf, int cap, int at,
                                 const u8 *name, int nlen,
                                 const u8 *val, int vlen)
{
    int name_idx = 0;
    int exact = h2_enc_find(&s->enc_dyn, name, nlen,
                            val, vlen, &name_idx);
    if (exact)
        return h2_hpack_put_int(buf, cap, at, 7, 0x80,
                                exact);
    if (h2_enc_repeat_name(name, nlen)) {
        /* literal with incremental indexing */
        at = h2_hpack_put_int(buf, cap, at, 6, 0x40,
                              name_idx);
        if (at < 0)
            return -1;
        if (!name_idx) {
            at = h2_hpack_put_str(buf, cap, at, name,
                                  nlen);
            if (at < 0)
                return -1;
        }
        at = h2_hpack_put_str(buf, cap, at, val, vlen);
        if (at < 0)
            return -1;
        h2_dyn_insert(&s->enc_dyn, name, nlen, val,
                      vlen);
        return at;
    }
    /* literal without indexing */
    at = h2_hpack_put_int(buf, cap, at, 4, 0x00,
                          name_idx);
    if (at < 0)
        return -1;
    if (!name_idx) {
        at = h2_hpack_put_str(buf, cap, at, name, nlen);
        if (at < 0)
            return -1;
    }
    return h2_hpack_put_str(buf, cap, at, val, vlen);
}

/* ---------------- HPACK decoder --------------------
   Decodes one header block, invoking cb per field
   (name/value slices valid only during the call).
   Dynamic table updates happen in wire order.
   Returns 0 ok, -1 compression error. A dynamic
   table size update is legal only at the head of
   the block and never above our advertised cap
   (RFC 7541 6.3); the decoded list size (sum of
   name+value+32) is capped at H2_HDRLIST_CAP. */
typedef int (*h2_field_cb)(void *ctx, const u8 *name,
                           int nlen, const u8 *val,
                           int vlen);

static int h2_hpack_decode(struct h2_sess *s,
                           const u8 *buf, int len,
                           h2_field_cb cb, void *ctx)
{
    static u8 namebuf[2048], valbuf[8192];
    int at = 0, list_size = 0, seen_field = 0;
    while (at < len) {
        u8 b = buf[at];
        int idx, used, nlen, vlen;
        const u8 *name, *val;
        if (b & 0x80) {
            /* indexed */
            used = h2_hpack_int(buf + at, len - at, 7,
                                &idx);
            if (used < 0 || idx == 0)
                return -1;
            at += used;
            if (h2_hpack_lookup(&s->dec_dyn, idx, &name,
                                &nlen, &val, &vlen) != 0)
                return -1;
            /* copy out: cb may not hold slices, and a
               later insert could compact the arena */
            if (nlen > (int)sizeof(namebuf) ||
                vlen > (int)sizeof(valbuf))
                return -1;
            h2_memcpy(namebuf, name, nlen);
            h2_memcpy(valbuf, val, vlen);
            name = namebuf;
            val = valbuf;
        } else if ((b & 0xe0) == 0x20) {
            /* dynamic table size update */
            int newcap;
            if (seen_field)
                return -1;
            used = h2_hpack_int(buf + at, len - at, 5,
                                &newcap);
            if (used < 0 || newcap > H2_DYN_CAP)
                return -1;
            at += used;
            h2_dyn_set_cap(&s->dec_dyn, newcap);
            continue;
        } else {
            int incremental = (b & 0xc0) == 0x40;
            int prefix = incremental ? 6 : 4;
            used = h2_hpack_int(buf + at, len - at,
                                prefix, &idx);
            if (used < 0)
                return -1;
            at += used;
            if (idx == 0) {
                used = h2_hpack_get_str(
                    buf + at, len - at, namebuf,
                    (int)sizeof(namebuf), &nlen);
                if (used < 0)
                    return -1;
                at += used;
                name = namebuf;
            } else {
                const u8 *dv;
                int dvl;
                if (h2_hpack_lookup(&s->dec_dyn, idx,
                                    &name, &nlen, &dv,
                                    &dvl) != 0)
                    return -1;
                if (nlen > (int)sizeof(namebuf))
                    return -1;
                h2_memcpy(namebuf, name, nlen);
                name = namebuf;
            }
            used = h2_hpack_get_str(buf + at, len - at,
                                    valbuf,
                                    (int)sizeof(valbuf),
                                    &vlen);
            if (used < 0)
                return -1;
            at += used;
            val = valbuf;
            if (incremental)
                h2_dyn_insert(&s->dec_dyn, name, nlen,
                              val, vlen);
        }
        seen_field = 1;
        list_size += nlen + vlen + 32;
        if (list_size > H2_HDRLIST_CAP)
            return -1;
        if (cb(ctx, name, nlen, val, vlen) != 0)
            return -1;
    }
    return at == len ? 0 : -1;
}

/* ---------------- frame layer ---------------------- */

static int h2_write_frame(struct h2_sess *s, int type,
                          int flags, u32 stream,
                          const u8 *payload, int plen)
{
    u8 hdr[9];
    hdr[0] = (u8)(plen >> 16);
    hdr[1] = (u8)(plen >> 8);
    hdr[2] = (u8)plen;
    hdr[3] = (u8)type;
    hdr[4] = (u8)flags;
    hdr[5] = (u8)(stream >> 24) & 0x7f;
    hdr[6] = (u8)(stream >> 16);
    hdr[7] = (u8)(stream >> 8);
    hdr[8] = (u8)stream;
    if (s->write_all(s->io, hdr, 9) != 0)
        return -1;
    if (plen > 0 &&
        s->write_all(s->io, payload, plen) != 0)
        return -1;
    return 0;
}

static int h2_send_goaway(struct h2_sess *s, int err)
{
    u8 p[8];
    u32 last = s->next_id >= 3 ? s->next_id - 2 : 0;
    if (s->goaway_sent)
        return 0;
    s->goaway_sent = 1;
    p[0] = (u8)(last >> 24) & 0x7f;
    p[1] = (u8)(last >> 16);
    p[2] = (u8)(last >> 8);
    p[3] = (u8)last;
    p[4] = (u8)(err >> 24);
    p[5] = (u8)(err >> 16);
    p[6] = (u8)(err >> 8);
    p[7] = (u8)err;
    return h2_write_frame(s, H2_F_GOAWAY, 0, 0, p, 8);
}

/* connection error: GOAWAY out, session dead, every
   open stream failed (refused only when the peer
   said so - a local protocol error fails them all) */
static int h2_conn_error(struct h2_sess *s, int err)
{
    int i;
    if (!s->dead) {
        h2_send_goaway(s, err);
        s->dead = 1;
        s->dead_err = err;
        for (i = 0; i < H2_MAX_STREAMS; i++) {
            struct h2_stream *st = &s->streams[i];
            if (st->used && !st->done) {
                st->done = 1;
                st->err = err;
                st->state = H2_ST_CLOSED;
            }
        }
    }
    return -1;
}

static struct h2_stream *h2_find_stream(struct h2_sess *s,
                                        u32 id)
{
    int i;
    for (i = 0; i < H2_MAX_STREAMS; i++)
        if (s->streams[i].used && s->streams[i].id == id)
            return &s->streams[i];
    return 0;
}

static int h2_send_wndupd(struct h2_sess *s, u32 stream,
                          int inc)
{
    u8 p[4];
    if (inc <= 0)
        return 0;
    p[0] = (u8)(inc >> 24) & 0x7f;
    p[1] = (u8)(inc >> 16);
    p[2] = (u8)(inc >> 8);
    p[3] = (u8)inc;
    if (h2_write_frame(s, H2_F_WNDUPD, 0, stream, p,
                       4) != 0)
        return -1;
    s->st_wndupd_sent++;
    return 0;
}

static int h2_send_rst(struct h2_sess *s, u32 stream,
                       int err)
{
    u8 p[4];
    p[0] = (u8)(err >> 24);
    p[1] = (u8)(err >> 16);
    p[2] = (u8)(err >> 8);
    p[3] = (u8)err;
    return h2_write_frame(s, H2_F_RST, 0, stream, p, 4);
}

/* flush queued request DATA for one stream as far
   as windows allow; END_STREAM on the last frame */
static int h2_flush_stream(struct h2_sess *s,
                           struct h2_stream *st)
{
    while (st->pend_off < st->pend_len) {
        int left = st->pend_len - st->pend_off;
        int take = left;
        int flags = 0;
        if (take > st->send_win)
            take = st->send_win;
        if (take > s->conn_send_win)
            take = s->conn_send_win;
        if (take > s->peer_max_frame)
            take = s->peer_max_frame;
        if (take <= 0)
            return 0; /* window-blocked: pump retries */
        if (st->pend_off + take >= st->pend_len)
            flags = 0x1; /* END_STREAM */
        if (h2_write_frame(s, H2_F_DATA, flags, st->id,
                           st->pend + st->pend_off,
                           take) != 0)
            return h2_conn_error(s, H2_E_INTERNAL);
        st->pend_off += take;
        st->send_win -= take;
        s->conn_send_win -= take;
        s->st_data_out += take;
        if (flags)
            st->end_sent = 1;
    }
    return 0;
}

static int h2_flush_all(struct h2_sess *s)
{
    int i;
    for (i = 0; i < H2_MAX_STREAMS; i++) {
        struct h2_stream *st = &s->streams[i];
        if (st->used && !st->done &&
            st->pend_off < st->pend_len)
            if (h2_flush_stream(s, st) != 0)
                return -1;
    }
    return 0;
}

/* ---------------- response synthesis ---------------
   The synthesized HTTP/1.1 head is built in two
   passes over the decoded fields because the
   framing decision (Content-Length vs synthesized
   chunked) needs the whole list first. Pass 1
   collects :status / content-length / connection
   tokens; pass 2 writes. The decoder runs twice
   over the same block - but HPACK dynamic-table
   inserts must happen exactly once, so pass 1 runs
   the real decoder into a field store, and pass 2
   walks the store. Field store: bounded, fields
   beyond it are dropped from synthesis (the HPACK
   state still advanced - that is what matters). */
#define H2_FIELD_MAX 64
struct h2_field_store {
    int n;
    int name_off[H2_FIELD_MAX], name_len[H2_FIELD_MAX];
    int val_off[H2_FIELD_MAX], val_len[H2_FIELD_MAX];
    u8 arena[16384];
    int arena_len;
    int overflow;
};

static int h2_store_cb(void *ctx, const u8 *name,
                       int nlen, const u8 *val, int vlen)
{
    struct h2_field_store *fs = ctx;
    if (fs->n >= H2_FIELD_MAX ||
        fs->arena_len + nlen + vlen >
            (int)sizeof(fs->arena)) {
        fs->overflow = 1;
        return 0; /* drop from synthesis, keep decoding */
    }
    fs->name_off[fs->n] = fs->arena_len;
    fs->name_len[fs->n] = nlen;
    h2_memcpy(fs->arena + fs->arena_len, name, nlen);
    fs->arena_len += nlen;
    fs->val_off[fs->n] = fs->arena_len;
    fs->val_len[fs->n] = vlen;
    h2_memcpy(fs->arena + fs->arena_len, val, vlen);
    fs->arena_len += vlen;
    fs->n++;
    return 0;
}

static int h2_resp_put(struct h2_stream *st,
                       const u8 *p, int n)
{
    int room = st->resp_cap - st->resp_len;
    if (n > room) {
        if (room > 0)
            h2_memcpy(st->resp + st->resp_len, p, room);
        st->resp_len = st->resp_cap;
        st->truncated = 1;
        return -1;
    }
    h2_memcpy(st->resp + st->resp_len, p, n);
    st->resp_len += n;
    return 0;
}

static int h2_resp_puts(struct h2_stream *st,
                        const char *s)
{
    return h2_resp_put(st, (const u8 *)s, h2_slen(s));
}

static int h2_resp_putdec(struct h2_stream *st,
                          long long v)
{
    char tmp[24];
    int n = 0, i;
    if (v == 0)
        tmp[n++] = '0';
    else {
        char rev[24];
        int r = 0;
        while (v > 0) {
            rev[r++] = (char)('0' + (v % 10));
            v /= 10;
        }
        while (r > 0)
            tmp[n++] = rev[--r];
    }
    for (i = 0; i < n; i++)
        if (h2_resp_put(st, (const u8 *)tmp + i, 1) != 0)
            return -1;
    return 0;
}

static int h2_resp_puthex(struct h2_stream *st, int v)
{
    char tmp[12];
    int n = 0;
    if (v == 0)
        tmp[n++] = '0';
    else {
        char rev[12];
        int r = 0;
        while (v > 0) {
            int d = v & 0xf;
            rev[r++] = (char)(d < 10 ? '0' + d
                                     : 'a' + d - 10);
            v >>= 4;
        }
        while (r > 0)
            tmp[n++] = rev[--r];
    }
    tmp[n] = 0;
    return h2_resp_puts(st, tmp);
}

/* connection-specific fields that must not cross
   into the synthesized head (RFC 9113 8.2.2: a
   sender must not generate them in h2 at all; if
   one arrives we drop it rather than poison the
   1.1 framing - except TE, legal only as
   "trailers", also dropped) */
static int h2_is_conn_field(const u8 *name, int nlen)
{
    return h2_ci_eq(name, nlen, "connection") ||
           h2_ci_eq(name, nlen, "keep-alive") ||
           h2_ci_eq(name, nlen, "proxy-connection") ||
           h2_ci_eq(name, nlen, "transfer-encoding") ||
           h2_ci_eq(name, nlen, "upgrade") ||
           h2_ci_eq(name, nlen, "te");
}

/* process one complete header block for a stream.
   Returns 0 ok, -1 connection error (already sent). */
static int h2_on_headers(struct h2_sess *s,
                         struct h2_stream *st,
                         const u8 *block, int blen,
                         int end_stream)
{
    static struct h2_field_store fs;
    int i, status = 0;
    long long clen = -1;
    fs.n = 0;
    fs.arena_len = 0;
    fs.overflow = 0;
    if (h2_hpack_decode(s, block, blen, h2_store_cb,
                        &fs) != 0)
        return h2_conn_error(s, H2_E_COMPRESSION);
    if (st->hdr_done) {
        /* trailers: consumed above, dropped here */
        if (end_stream) {
            st->done = 1;
            st->state = H2_ST_HALF_REMOTE;
            if (st->chunked)
                h2_resp_puts(st, "0\r\n\r\n");
        }
        return 0;
    }
    for (i = 0; i < fs.n; i++) {
        const u8 *name = fs.arena + fs.name_off[i];
        const u8 *val = fs.arena + fs.val_off[i];
        int nlen = fs.name_len[i], vlen = fs.val_len[i];
        if (h2_memeq(name, ":status", nlen)) {
            int k, v = 0;
            for (k = 0; k < vlen; k++) {
                if (val[k] < '0' || val[k] > '9') {
                    v = -1;
                    break;
                }
                v = v * 10 + (val[k] - '0');
            }
            status = v;
        } else if (h2_ci_eq(name, nlen,
                             "content-length")) {
            int k;
            long long v = 0;
            for (k = 0; k < vlen; k++) {
                if (val[k] < '0' || val[k] > '9') {
                    v = -1;
                    break;
                }
                v = v * 10 + (val[k] - '0');
            }
            if (clen >= 0 && v >= 0 && v != clen)
                return h2_conn_error(s, H2_E_PROTOCOL);
            clen = v;
        }
    }
    if (status >= 100 && status < 200) {
        if (status == 101)
            return h2_conn_error(s, H2_E_PROTOCOL);
        return 0; /* informational: final block follows */
    }
    if (status < 200 || status > 999)
        return h2_conn_error(s, H2_E_PROTOCOL);
    st->status = status;
    st->clen = clen;
    st->hdr_done = 1;
    /* 204/304 carry no body regardless of any
       Content-Length the sender declared (RFC 9110);
       synthesize CL 0 so the 1.1 framing completes */
    if (status == 204 || status == 304)
        clen = 0;
    st->chunked = clen < 0;
    h2_resp_puts(st, "HTTP/1.1 ");
    h2_resp_putdec(st, status);
    h2_resp_puts(st, " \r\n");
    for (i = 0; i < fs.n; i++) {
        const u8 *name = fs.arena + fs.name_off[i];
        const u8 *val = fs.arena + fs.val_off[i];
        int nlen = fs.name_len[i], vlen = fs.val_len[i];
        if (nlen > 0 && name[0] == ':')
            continue;
        if (h2_is_conn_field(name, nlen))
            continue;
        if ((status == 204 || status == 304) &&
            h2_ci_eq(name, nlen, "content-length"))
            continue;
        h2_resp_put(st, name, nlen);
        h2_resp_puts(st, ": ");
        h2_resp_put(st, val, vlen);
        h2_resp_puts(st, "\r\n");
    }
    if (st->chunked)
        h2_resp_puts(st, "Transfer-Encoding: chunked\r\n");
    else if (status == 204 || status == 304)
        h2_resp_puts(st, "Content-Length: 0\r\n");
    h2_resp_puts(st, "\r\n");
    if (end_stream) {
        st->done = 1;
        st->state = H2_ST_HALF_REMOTE;
        if (st->chunked)
            h2_resp_puts(st, "0\r\n\r\n");
    }
    return 0;
}

/* DATA payload for a stream: append to the
   synthesized body (chunk-framed when needed),
   replenish windows, complete on END_STREAM */
static int h2_on_data(struct h2_sess *s,
                      struct h2_stream *st,
                      const u8 *p, int plen,
                      int end_stream, int flow_len)
{
    if (!st->hdr_done)
        return h2_conn_error(s, H2_E_PROTOCOL);
    if (plen > 0 && !st->truncated) {
        if (st->chunked) {
            h2_resp_puthex(st, plen);
            h2_resp_puts(st, "\r\n");
            h2_resp_put(st, p, plen);
            h2_resp_puts(st, "\r\n");
        } else {
            h2_resp_put(st, p, plen);
        }
        st->body_got += plen;
        if (st->truncated) {
            /* caller cap hit: cancel the stream, the
               session stays usable; the response is
               complete-by-truncation like the 1.1
               paths' full-buffer completion */
            h2_send_rst(s, st->id, H2_E_CANCEL);
            st->done = 1;
            st->state = H2_ST_CLOSED;
        }
    }
    s->st_data_in += plen;
    /* replenish what we consumed (flow_len includes
       padding, which counts against the window) */
    if (flow_len > 0 && !st->done) {
        if (h2_send_wndupd(s, st->id, flow_len) != 0 ||
            h2_send_wndupd(s, 0, flow_len) != 0)
            return h2_conn_error(s, H2_E_INTERNAL);
        s->conn_recv_win += flow_len;
    } else if (flow_len > 0) {
        /* stream done: still owe the connection
           window back */
        if (h2_send_wndupd(s, 0, flow_len) != 0)
            return h2_conn_error(s, H2_E_INTERNAL);
        s->conn_recv_win += flow_len;
    }
    if (end_stream && !st->done) {
        st->done = 1;
        st->state = H2_ST_HALF_REMOTE;
        if (st->chunked)
            h2_resp_puts(st, "0\r\n\r\n");
    }
    return 0;
}

/* ---------------- frame dispatch -------------------
   One complete frame. Returns 0 ok, -1 connection
   error (GOAWAY already sent, session dead). */
static int h2_on_frame(struct h2_sess *s, int type,
                       int flags, u32 stream,
                       const u8 *p, int plen)
{
    s->st_frames_in++;
    if (!s->got_settings && type != H2_F_SETTINGS)
        return h2_conn_error(s, H2_E_PROTOCOL);
    if (s->hblock_active && type != H2_F_CONT)
        return h2_conn_error(s, H2_E_PROTOCOL);

    switch (type) {
    case H2_F_SETTINGS: {
        int i;
        if (stream != 0)
            return h2_conn_error(s, H2_E_PROTOCOL);
        if (flags & 0x1) { /* ACK */
            if (plen != 0)
                return h2_conn_error(s,
                                     H2_E_FRAME_SIZE);
            s->st_settings_ack++;
            return 0;
        }
        if (plen % 6 != 0)
            return h2_conn_error(s, H2_E_FRAME_SIZE);
        for (i = 0; i + 6 <= plen; i += 6) {
            int id = (p[i] << 8) | p[i + 1];
            unsigned int v = ((unsigned int)p[i + 2]
                              << 24) |
                             ((unsigned int)p[i + 3]
                              << 16) |
                             ((unsigned int)p[i + 4] << 8) |
                             p[i + 5];
            switch (id) {
            case 0x1: /* HEADER_TABLE_SIZE */
                if ((int)v < s->enc_dyn.cap)
                    s->enc_size_pending = 1;
                h2_dyn_set_cap(&s->enc_dyn, (int)v);
                s->peer_table_size = (int)v;
                break;
            case 0x2: /* ENABLE_PUSH */
                if (v > 1)
                    return h2_conn_error(
                        s, H2_E_PROTOCOL);
                s->peer_push = (int)v;
                break;
            case 0x3: /* MAX_CONCURRENT_STREAMS */
                s->peer_max_conc = (int)v;
                break;
            case 0x4: { /* INITIAL_WINDOW_SIZE */
                int delta, k;
                if (v > 0x7fffffffu)
                    return h2_conn_error(s, H2_E_FLOW);
                delta = (int)v - s->peer_init_win;
                s->peer_init_win = (int)v;
                for (k = 0; k < H2_MAX_STREAMS; k++) {
                    struct h2_stream *st =
                        &s->streams[k];
                    if (st->used && !st->done) {
                        st->send_win += delta;
                        if (st->send_win > 0x7fffffff)
                            return h2_conn_error(
                                s, H2_E_FLOW);
                    }
                }
                break;
            }
            case 0x5: /* MAX_FRAME_SIZE */
                if (v < 16384 || v > 16777215u)
                    return h2_conn_error(
                        s, H2_E_PROTOCOL);
                s->peer_max_frame = (int)v;
                break;
            case 0x6: /* MAX_HEADER_LIST_SIZE: peer's
                         cap on what we send; our
                         requests are far below any
                         sane value - recorded only */
                break;
            default:
                break; /* unknown setting: ignore */
            }
        }
        s->got_settings = 1;
        if (h2_write_frame(s, H2_F_SETTINGS, 0x1, 0, 0,
                           0) != 0)
            return h2_conn_error(s, H2_E_INTERNAL);
        return h2_flush_all(s);
    }
    case H2_F_PING: {
        if (stream != 0)
            return h2_conn_error(s, H2_E_PROTOCOL);
        if (plen != 8)
            return h2_conn_error(s, H2_E_FRAME_SIZE);
        if (flags & 0x1) {
            s->st_ping_ack_recv++;
            return 0;
        }
        if (h2_write_frame(s, H2_F_PING, 0x1, 0, p,
                           8) != 0)
            return h2_conn_error(s, H2_E_INTERNAL);
        s->st_ping_ack_sent++;
        return 0;
    }
    case H2_F_GOAWAY: {
        u32 last;
        int i;
        if (stream != 0 || plen < 8)
            return h2_conn_error(s, H2_E_PROTOCOL);
        last = (((u32)p[0] & 0x7f) << 24) |
               ((u32)p[1] << 16) | ((u32)p[2] << 8) |
               p[3];
        s->goaway_recv = 1;
        s->goaway_last = last;
        s->st_goaway_recv++;
        for (i = 0; i < H2_MAX_STREAMS; i++) {
            struct h2_stream *st = &s->streams[i];
            if (st->used && !st->done &&
                st->id > last) {
                /* never processed: retryable */
                st->done = 1;
                st->refused = 1;
                st->err = H2_E_REFUSED;
                st->state = H2_ST_CLOSED;
            }
        }
        return 0;
    }
    case H2_F_WNDUPD: {
        unsigned int inc;
        if (plen != 4)
            return h2_conn_error(s, H2_E_FRAME_SIZE);
        inc = (((unsigned int)p[0] & 0x7f) << 24) |
              ((unsigned int)p[1] << 16) |
              ((unsigned int)p[2] << 8) | p[3];
        if (inc == 0) {
            if (stream == 0)
                return h2_conn_error(s, H2_E_PROTOCOL);
            h2_send_rst(s, stream, H2_E_PROTOCOL);
            return 0;
        }
        if (stream == 0) {
            if (s->conn_send_win + (int)inc < 0 ||
                s->conn_send_win + (int)inc >
                    0x7fffffff)
                return h2_conn_error(s, H2_E_FLOW);
            s->conn_send_win += (int)inc;
        } else {
            struct h2_stream *st =
                h2_find_stream(s, stream);
            if (st && !st->done) {
                if (st->send_win + (int)inc < 0 ||
                    st->send_win + (int)inc >
                        0x7fffffff) {
                    h2_send_rst(s, stream, H2_E_FLOW);
                    st->done = 1;
                    st->err = H2_E_FLOW;
                    st->state = H2_ST_CLOSED;
                    return 0;
                }
                st->send_win += (int)inc;
            }
            /* WINDOW_UPDATE for a closed/unknown
               stream is explicitly tolerated */
        }
        return h2_flush_all(s);
    }
    case H2_F_RST: {
        struct h2_stream *st;
        if (stream == 0)
            return h2_conn_error(s, H2_E_PROTOCOL);
        if (plen != 4)
            return h2_conn_error(s, H2_E_FRAME_SIZE);
        s->st_rst_recv++;
        st = h2_find_stream(s, stream);
        if (st && !st->done) {
            unsigned int code =
                ((unsigned int)p[0] << 24) |
                ((unsigned int)p[1] << 16) |
                ((unsigned int)p[2] << 8) | p[3];
            st->done = 1;
            st->err = (int)code;
            st->refused = code == H2_E_REFUSED;
            st->state = H2_ST_CLOSED;
        }
        return 0;
    }
    case H2_F_PUSH: {
        /* ENABLE_PUSH=0 was advertised: receipt is a
           connection error PROTOCOL_ERROR (RFC 9113
           6.6). Counted first so the marker shows the
           refusal even though the session dies. */
        s->st_push_rejected++;
        return h2_conn_error(s, H2_E_PROTOCOL);
    }
    case H2_F_PRIORITY:
        if (stream == 0)
            return h2_conn_error(s, H2_E_PROTOCOL);
        if (plen != 5)
            return h2_conn_error(s, H2_E_FRAME_SIZE);
        return 0; /* parsed and ignored */
    case H2_F_HEADERS: {
        struct h2_stream *st;
        int at = 0, pad = 0, end_stream = flags & 0x1;
        int end_headers = flags & 0x4;
        if (stream == 0 || !(stream & 1))
            return h2_conn_error(s, H2_E_PROTOCOL);
        st = h2_find_stream(s, stream);
        if (!st || st->done)
            return h2_conn_error(s, H2_E_PROTOCOL);
        if (flags & 0x8) { /* PADDED */
            if (plen < 1)
                return h2_conn_error(s,
                                     H2_E_FRAME_SIZE);
            pad = p[at++];
        }
        if (flags & 0x20) /* PRIORITY fields present */
            at += 5;
        if (at + pad > plen)
            return h2_conn_error(s, H2_E_PROTOCOL);
        if (s->hblock_len + (plen - at - pad) >
            H2_HDRBLOCK_CAP)
            return h2_conn_error(s, H2_E_COMPRESSION);
        h2_memcpy(s->hblock + s->hblock_len, p + at,
                  plen - at - pad);
        s->hblock_len += plen - at - pad;
        s->hblock_stream = stream;
        s->hblock_end = end_stream;
        if (!end_headers) {
            s->hblock_active = 1;
            return 0;
        }
        {
            int r = h2_on_headers(s, st, s->hblock,
                                  s->hblock_len,
                                  end_stream);
            s->hblock_len = 0;
            return r;
        }
    }
    case H2_F_CONT: {
        struct h2_stream *st;
        if (!s->hblock_active ||
            stream != s->hblock_stream)
            return h2_conn_error(s, H2_E_PROTOCOL);
        if (s->hblock_len + plen > H2_HDRBLOCK_CAP)
            return h2_conn_error(s, H2_E_COMPRESSION);
        h2_memcpy(s->hblock + s->hblock_len, p, plen);
        s->hblock_len += plen;
        if (!(flags & 0x4))
            return 0;
        s->hblock_active = 0;
        st = h2_find_stream(s, stream);
        if (!st || st->done) {
            s->hblock_len = 0;
            return h2_conn_error(s, H2_E_PROTOCOL);
        }
        {
            int r = h2_on_headers(s, st, s->hblock,
                                  s->hblock_len,
                                  s->hblock_end);
            s->hblock_len = 0;
            return r;
        }
    }
    case H2_F_DATA: {
        struct h2_stream *st;
        int at = 0, pad = 0, flow_len = plen;
        if (stream == 0 || !(stream & 1))
            return h2_conn_error(s, H2_E_PROTOCOL);
        st = h2_find_stream(s, stream);
        if (!st) {
            /* DATA on an idle stream */
            return h2_conn_error(s, H2_E_PROTOCOL);
        }
        if (flags & 0x8) { /* PADDED */
            if (plen < 1)
                return h2_conn_error(s,
                                     H2_E_FRAME_SIZE);
            pad = p[at++];
            if (at + pad > plen)
                return h2_conn_error(s, H2_E_PROTOCOL);
        }
        s->conn_recv_win -= flow_len;
        if (st->done) {
            /* late DATA for a stream we cancelled:
               keep the connection window whole */
            if (flow_len > 0) {
                if (h2_send_wndupd(s, 0, flow_len) != 0)
                    return h2_conn_error(
                        s, H2_E_INTERNAL);
                s->conn_recv_win += flow_len;
            }
            return 0;
        }
        return h2_on_data(s, st, p + at,
                          plen - at - pad, flags & 0x1,
                          flow_len);
    }
    default:
        /* unknown frame type: skip (RFC 9113 4.1) */
        return 0;
    }
}

/* read and dispatch every complete frame currently
   available. Returns 0 when the transport would
   block (or EOF after all streams done), -1 when
   the session is dead. EOF with streams pending
   fails those streams (err=INTERNAL, refused=0 -
   the caller decides retry by its own rules). */
static int h2_pump(struct h2_sess *s)
{
    int guard;
    if (s->dead)
        return -1;
    for (guard = 0; guard < 256; guard++) {
        if (!s->in_frame) {
            int rd = s->read_some(s->io, s->fh + s->fh_len,
                                  9 - s->fh_len);
            if (rd == 0)
                return h2_flush_all(s);
            if (rd < 0)
                goto eof;
            s->fh_len += rd;
            if (s->fh_len < 9)
                continue;
            s->pay_len = (s->fh[0] << 16) |
                         (s->fh[1] << 8) | s->fh[2];
            if (s->pay_len > H2_FRAME_CAP)
                return h2_conn_error(s,
                                     H2_E_FRAME_SIZE);
            s->pay_got = 0;
            s->in_frame = 1;
            s->fh_len = 0;
        }
        while (s->pay_got < s->pay_len) {
            int rd = s->read_some(
                s->io, s->payload + s->pay_got,
                s->pay_len - s->pay_got);
            if (rd == 0)
                return h2_flush_all(s);
            if (rd < 0)
                goto eof;
            s->pay_got += rd;
        }
        {
            int type = s->fh[3], flags = s->fh[4];
            u32 stream = (((u32)s->fh[5] & 0x7f) << 24) |
                         ((u32)s->fh[6] << 16) |
                         ((u32)s->fh[7] << 8) | s->fh[8];
            int plen = s->pay_len;
            s->in_frame = 0;
            s->pay_len = 0;
            s->pay_got = 0;
            if (h2_on_frame(s, type, flags, stream,
                            s->payload, plen) != 0)
                return -1;
        }
    }
    return h2_flush_all(s);
eof: {
        int i, pending = 0;
        for (i = 0; i < H2_MAX_STREAMS; i++) {
            struct h2_stream *st = &s->streams[i];
            if (st->used && !st->done) {
                st->done = 1;
                st->err = H2_E_INTERNAL;
                st->state = H2_ST_CLOSED;
                pending = 1;
            }
        }
        s->dead = 1;
        s->dead_err = H2_E_INTERNAL;
        return pending ? -1 : 0;
    }
}

/* ---------------- session start / streams ---------- */

static void h2_init(struct h2_sess *s, void *io,
                    int (*write_all)(void *, const u8 *,
                                     int),
                    int (*read_some)(void *, u8 *, int))
{
    int i;
    s->io = io;
    s->write_all = write_all;
    s->read_some = read_some;
    s->started = 0;
    s->dead = 0;
    s->dead_err = 0;
    s->got_settings = 0;
    s->goaway_sent = 0;
    s->goaway_recv = 0;
    s->goaway_last = 0;
    s->next_id = 1;
    s->max_peer_id = 0;
    s->peer_table_size = 4096;
    s->peer_push = 1;
    s->peer_max_conc = 0x7fffffff;
    s->peer_init_win = 65535;
    s->peer_max_frame = 16384;
    s->enc_size_pending = 0;
    s->conn_send_win = 65535;
    s->conn_recv_win = 65535;
    h2_dyn_init(&s->enc_dyn, 4096);
    h2_dyn_init(&s->dec_dyn, H2_DYN_CAP);
    for (i = 0; i < H2_MAX_STREAMS; i++)
        s->streams[i].used = 0;
    s->fh_len = 0;
    s->pay_len = 0;
    s->pay_got = 0;
    s->in_frame = 0;
    s->hblock_len = 0;
    s->hblock_active = 0;
    s->st_frames_in = 0;
    s->st_streams_opened = 0;
    s->st_settings_ack = 0;
    s->st_ping_ack_sent = 0;
    s->st_ping_ack_recv = 0;
    s->st_push_rejected = 0;
    s->st_wndupd_sent = 0;
    s->st_rst_recv = 0;
    s->st_goaway_recv = 0;
    s->st_data_in = 0;
    s->st_data_out = 0;
}

/* client connection preface + our SETTINGS + the
   connection-window raise. 0 ok, -1 dead. */
static int h2_client_start(struct h2_sess *s)
{
    static const char preface[] =
        "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    /* SETTINGS: HEADER_TABLE_SIZE=4096, ENABLE_PUSH=0,
       MAX_CONCURRENT_STREAMS=16,
       INITIAL_WINDOW_SIZE=1MiB, MAX_FRAME_SIZE=16384 */
    static const u8 settings[] = {
        0x00, 0x01, 0x00, 0x00, 0x10, 0x00,
        0x00, 0x02, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x03, 0x00, 0x00, 0x00, 0x10,
        0x00, 0x04, 0x00, 0x10, 0x00, 0x00,
        0x00, 0x05, 0x00, 0x00, 0x40, 0x00,
    };
    if (s->started)
        return s->dead ? -1 : 0;
    if (s->write_all(s->io, (const u8 *)preface, 24) != 0)
        return h2_conn_error(s, H2_E_INTERNAL);
    if (h2_write_frame(s, H2_F_SETTINGS, 0, 0, settings,
                       (int)sizeof(settings)) != 0)
        return h2_conn_error(s, H2_E_INTERNAL);
    if (h2_send_wndupd(s, 0, H2_RECV_WIN - 65535) != 0)
        return h2_conn_error(s, H2_E_INTERNAL);
    s->conn_recv_win = H2_RECV_WIN;
    s->started = 1;
    return 0;
}

static int h2_active_streams(struct h2_sess *s)
{
    int i, n = 0;
    for (i = 0; i < H2_MAX_STREAMS; i++)
        if (s->streams[i].used && !s->streams[i].done)
            n++;
    return n;
}

/* session healthy enough to park for reuse: started,
   not dead, no GOAWAY either way, no partial frame
   or header block in flight, no stream pending */
static int h2_parkable(struct h2_sess *s)
{
    return s->started && !s->dead && !s->goaway_recv &&
           !s->goaway_sent && !s->in_frame &&
           s->fh_len == 0 && !s->hblock_active &&
           s->hblock_len == 0 &&
           h2_active_streams(s) == 0;
}

/* translate one HTTP/1.1 request (req[0..req_len):
   "METHOD path HTTP/1.1\r\n" + headers + blank line
   + body) into a HEADERS frame (+ queued DATA) on a
   fresh stream. scheme is "https" (ALPN h2) - the
   caller owns that fact. resp/resp_cap receive the
   synthesized response. Returns the stream index
   (>= 0) or -1 (session dead / no slot / GOAWAY /
   malformed request). The request buffer must stay
   alive until the stream's body is fully sent
   (pend points into it). */
static int h2_open_stream(struct h2_sess *s,
                          const u8 *req, int req_len,
                          u8 *resp, int resp_cap)
{
    static u8 block[H2_HDRBLOCK_CAP];
    static u8 lower[2048];
    struct h2_stream *st = 0;
    int i, at = 0, line_end, sp1, sp2, hdr_end;
    int body_at, body_len;
    const u8 *host = 0;
    int host_len = 0;

    if (s->dead || !s->started || s->goaway_recv ||
        s->goaway_sent)
        return -1;
    if (h2_active_streams(s) >= s->peer_max_conc)
        return -1;
    for (i = 0; i < H2_MAX_STREAMS; i++)
        if (!s->streams[i].used || s->streams[i].done) {
            st = &s->streams[i];
            break;
        }
    if (!st)
        return -1;

    /* request line */
    line_end = -1;
    for (i = 0; i + 1 < req_len; i++)
        if (req[i] == '\r' && req[i + 1] == '\n') {
            line_end = i;
            break;
        }
    if (line_end < 0)
        return -1;
    sp1 = sp2 = -1;
    for (i = 0; i < line_end; i++) {
        if (req[i] == ' ' && sp1 < 0)
            sp1 = i;
        else if (req[i] == ' ' && sp2 < 0)
            sp2 = i;
    }
    if (sp1 <= 0 || sp2 <= sp1 + 1)
        return -1;
    hdr_end = -1;
    for (i = line_end; i + 3 < req_len; i++)
        if (req[i] == '\r' && req[i + 1] == '\n' &&
            req[i + 2] == '\r' && req[i + 3] == '\n') {
            hdr_end = i + 4;
            break;
        }
    if (hdr_end < 0)
        return -1;
    body_at = hdr_end;
    body_len = req_len - hdr_end;

    /* first pass: find Host (becomes :authority) */
    {
        int p = line_end + 2;
        while (p < hdr_end - 2) {
            int eol = p, colon = -1, k;
            while (eol + 1 < hdr_end &&
                   !(req[eol] == '\r' &&
                     req[eol + 1] == '\n'))
                eol++;
            for (k = p; k < eol; k++)
                if (req[k] == ':') {
                    colon = k;
                    break;
                }
            if (colon > p &&
                h2_ci_eq(req + p, colon - p, "host")) {
                int v = colon + 1;
                while (v < eol && req[v] == ' ')
                    v++;
                host = req + v;
                host_len = eol - v;
            }
            p = eol + 2;
        }
    }
    if (!host || host_len == 0)
        return -1;

    if (s->enc_size_pending) {
        at = h2_hpack_put_int(block, (int)sizeof(block),
                              at, 5, 0x20,
                              s->enc_dyn.cap);
        if (at < 0)
            return -1;
        s->enc_size_pending = 0;
    }
    at = h2_hpack_encode_field(s, block, (int)sizeof(block),
                               at, (const u8 *)":method", 7,
                               req, sp1);
    if (at < 0)
        return -1;
    at = h2_hpack_encode_field(
        s, block, (int)sizeof(block), at,
        (const u8 *)":scheme", 7, (const u8 *)"https", 5);
    if (at < 0)
        return -1;
    at = h2_hpack_encode_field(
        s, block, (int)sizeof(block), at,
        (const u8 *)":authority", 10, host, host_len);
    if (at < 0)
        return -1;
    at = h2_hpack_encode_field(
        s, block, (int)sizeof(block), at,
        (const u8 *)":path", 5, req + sp1 + 1,
        sp2 - sp1 - 1);
    if (at < 0)
        return -1;

    /* remaining headers, lowercased names, connection
       fields dropped (RFC 9113 8.2.2) */
    {
        int p = line_end + 2;
        while (p < hdr_end - 2) {
            int eol = p, colon = -1, k, v, vlen, nlen;
            while (eol + 1 < hdr_end &&
                   !(req[eol] == '\r' &&
                     req[eol + 1] == '\n'))
                eol++;
            for (k = p; k < eol; k++)
                if (req[k] == ':') {
                    colon = k;
                    break;
                }
            if (colon > p) {
                nlen = colon - p;
                v = colon + 1;
                while (v < eol && req[v] == ' ')
                    v++;
                vlen = eol - v;
                while (vlen > 0 && req[v + vlen - 1] == ' ')
                    vlen--;
                if (!h2_ci_eq(req + p, nlen, "host") &&
                    !h2_is_conn_field(req + p, nlen) &&
                    nlen < (int)sizeof(lower)) {
                    for (k = 0; k < nlen; k++) {
                        int c = req[p + k];
                        if (c >= 'A' && c <= 'Z')
                            c += 32;
                        lower[k] = (u8)c;
                    }
                    at = h2_hpack_encode_field(
                        s, block, (int)sizeof(block), at,
                        lower, nlen, req + v, vlen);
                    if (at < 0)
                        return -1;
                }
            }
            p = eol + 2;
        }
    }

    /* claim the stream slot only now that encoding
       succeeded */
    st->used = 1;
    st->id = s->next_id;
    s->next_id += 2;
    st->state = H2_ST_OPEN;
    st->done = 0;
    st->err = 0;
    st->refused = 0;
    st->truncated = 0;
    st->status = 0;
    st->hdr_done = 0;
    st->chunked = 0;
    st->clen = -1;
    st->body_got = 0;
    st->resp = resp;
    st->resp_cap = resp_cap;
    st->resp_len = 0;
    st->send_win = s->peer_init_win;
    st->pend = req + body_at;
    st->pend_len = body_len;
    st->pend_off = 0;
    st->end_sent = body_len == 0;

    {
        int flags = 0x4; /* END_HEADERS */
        int sent = 0;
        if (body_len == 0)
            flags |= 0x1; /* END_STREAM */
        /* HEADERS may exceed peer MAX_FRAME_SIZE only
           via CONTINUATION; our blocks are small, but
           split correctly anyway */
        while (sent < at) {
            int take = at - sent;
            int f = flags;
            if (take > s->peer_max_frame) {
                take = s->peer_max_frame;
                f = (sent == 0) ? (flags & ~0x4) : 0;
            } else if (sent > 0) {
                f = 0x4;
            }
            if (h2_write_frame(
                    s, sent == 0 ? H2_F_HEADERS
                                 : H2_F_CONT,
                    f, st->id, block + sent, take) != 0) {
                h2_conn_error(s, H2_E_INTERNAL);
                return -1;
            }
            sent += take;
        }
    }
    s->st_streams_opened++;
    if (body_len > 0 && h2_flush_stream(s, st) != 0)
        return -1;
    return (int)(st - s->streams);
}

/* send a PING (fixture / keepalive probe) */
static int h2_send_ping(struct h2_sess *s)
{
    static const u8 payload[8] = {'A', 'l', 'e', 'x',
                                  'P', 'h', 'o', 'n'};
    if (s->dead || !s->started)
        return -1;
    if (h2_write_frame(s, H2_F_PING, 0, 0, payload,
                       8) != 0)
        return h2_conn_error(s, H2_E_INTERNAL);
    return 0;
}

#endif /* HTTP2_H */
