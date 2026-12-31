/* quic.h - QUIC v1 (RFC 9000/9001/9002 subset) +
   HTTP/3 (RFC 9114 subset) + QPACK (RFC 9204) +
   WebTransport-over-H3 helpers, header-only in the
   tls.h / http2.h mould: no globals, all state in
   q_conn, transport injected as callbacks so the same
   source runs in the guest (BUILD_UI only, over the
   ui.c UDP bridge) and in the host test
   (tools/quic_test.c, in-process datagram loopback,
   RFC 9001 appendix A + RFC 9204 appendix B vectors).

   Includer must typedef u8/u16/u32/u64 and include
   tls.h then http2.h before this header (crypto
   primitives and the HPACK Huffman table are reused,
   not copied).  Integer-only; no allocation: the
   caller owns q_conn (it is large - put it in static
   storage, not on a stack).

   Shape, following http2.h: the HTTP/3 client side
   takes a whole HTTP/1.1 request text and a response
   buffer and synthesizes the response back into
   HTTP/1.1 shape; the server side reports parsed
   requests through a callback and takes responses
   as status + header text + body.  WebTransport
   sessions ride extended CONNECT; WT streams and
   datagrams are reported through callbacks.

   Stated profile (the subset this speaks; everything
   else is refused loudly, never guessed):
   - QUIC version 1 only.  Version Negotiation is
     parsed and reported (no v2 retry).  Retry is
     sent by the server when cfg.send_retry and
     handled by the client (token + integrity tag
     verified, RFC 9001 5.8).
   - TLS 1.3 in CRYPTO frames, one cipher suite
     (TLS_AES_128_GCM_SHA256), one key-exchange group
     (X25519), ALPN "h3" required, signature scheme
     ecdsa_secp256r1_sha256 for CertificateVerify
     (RSA leaf certificates verify in the chain but
     cannot sign CertificateVerify here - refused).
     No PSK / 0-RTT / client certificates / session
     tickets (NewSessionTicket is parsed and dropped).
     Certificate chain verification reuses tls.h
     (test root and/or public bundle, SAN, validity).
   - Packet spaces Initial / Handshake / 1-RTT, header
     protection AES-ECB, key update both directions
     (phase bit, "quic ku"), coalesced packets on
     send and receive, PADDING to 1200 on client
     Initials, anti-amplification limit on the server
     before address validation (3x received).
   - Frames: PADDING/PING/ACK(+ECN counts parsed)/
     RESET_STREAM/STOP_SENDING/CRYPTO/NEW_TOKEN
     (stored, unused)/STREAM/MAX_DATA/MAX_STREAM_DATA/
     MAX_STREAMS/DATA_BLOCKED family/NEW_CONNECTION_ID
     (stored, no rotation)/RETIRE_CONNECTION_ID/
     PATH_CHALLENGE/PATH_RESPONSE/CONNECTION_CLOSE
     (both forms)/HANDSHAKE_DONE/DATAGRAM (RFC 9221).
   - Loss recovery subset (RFC 9002): ACK ranges,
     RTT estimation, packet-threshold (3) and PTO
     loss declaration, CRYPTO/STREAM retransmission
     from per-chunk state, probe PING on PTO, simple
     congestion window (initial 10x1200, ACK clocked
     growth, halving on loss; no pacing, no ECN
     response, no persistent-congestion declaration -
     stated, not implied).
   - Flow control both ways: connection + per-stream
     windows from transport parameters, MAX_DATA /
     MAX_STREAM_DATA replenishment as the application
     consumes, MAX_STREAMS replenishment as streams
     close.
   - Connection migration subset: PATH_CHALLENGE is
     answered, a client may rebind (q_migrate sends
     PATH_CHALLENGE on the new path and keeps using
     the connection; the caller moves the datagram
     socket), preferred_address is parsed and stored
     but not migrated to, disable_active_migration
     is honoured by refusing q_migrate.
   - HTTP/3: control stream + SETTINGS, QPACK
     encoder/decoder streams, GOAWAY both ways,
     server push refused (no MAX_PUSH_ID is sent; a
     PUSH_PROMISE or push stream is a connection
     error), PRIORITY frames parsed and ignored,
     trailers consumed and dropped, 1xx consumed
     (103 kept as headers only on the server side).
   - QPACK: static table (RFC 9204 appendix A),
     dynamic table with encoder instructions (set
     capacity / insert name-ref / insert literal /
     duplicate) and decoder instructions (section
     ack / stream cancellation / insert count
     increment), blocked field sections buffered and
     retried when inserts land (advertised blocked
     streams Q_QPACK_BLOCKED), Huffman strings via
     the http2.h table.  The encoder inserts
     :authority/:path/cookie/user-agent/content-type
     style fields opportunistically and references
     dynamic entries, so blocked sections really
     occur on a cold connection.
   - WebTransport: extended CONNECT with
     :protocol=webtransport, SETTINGS
     ENABLE_CONNECT_PROTOCOL + H3_DATAGRAM, WT
     unidirectional (0x54) and bidirectional (0x41)
     stream signals, datagrams by quarter stream id,
     WT_CLOSE_SESSION / WT_DRAIN_SESSION capsules on
     the CONNECT stream.  No WT over HTTP/2, no
     datagram flow-control capsules beyond parsing.
   - Caps: Q_MAX_STREAMS stream slots, per-stream
     send/recv buffers Q_STREAM_BUF (a response or
     request body larger than that truncates loudly
     with RST_STREAM, session stays usable), CRYPTO
     buffer Q_CRYPTO_BUF per level, datagrams
     Q_DGRAM_CAP, header blocks Q_HDRBLOCK_CAP. */
#ifndef QUIC_H
#define QUIC_H

#define Q_MAX_STREAMS 12
#define Q_STREAM_BUF 16384
#define Q_CRYPTO_BUF 8192
#define Q_DGRAM_CAP 1350
#define Q_HDRBLOCK_CAP 4096
#define Q_QPACK_CAP 4096
#define Q_QPACK_BLOCKED 4
#define Q_CHUNK 256

/* connection events (cfg.on_event) */
#define Q_EV_HANDSHAKE_DONE 1
#define Q_EV_ESTABLISHED 2
#define Q_EV_CLOSED 3
#define Q_EV_GOAWAY 4
#define Q_EV_PATH_VALIDATED 5
#define Q_EV_KEY_UPDATE 6
#define Q_EV_RETRY 7
#define Q_EV_VERSION_NEG 8
#define Q_EV_WT_SESSION 9
#define Q_EV_WT_CLOSED 10

/* QUIC transport error codes used here */
#define Q_ERR_NO_ERROR 0x00
#define Q_ERR_INTERNAL 0x01
#define Q_ERR_FLOW_CONTROL 0x03
#define Q_ERR_STREAM_LIMIT 0x04
#define Q_ERR_STREAM_STATE 0x05
#define Q_ERR_FINAL_SIZE 0x06
#define Q_ERR_FRAME_ENCODING 0x07
#define Q_ERR_TRANSPORT_PARAM 0x08
#define Q_ERR_PROTOCOL 0x0a
#define Q_ERR_CRYPTO_BASE 0x0100
/* HTTP/3 error codes */
#define H3_ERR_NO_ERROR 0x0100
#define H3_ERR_GENERAL 0x0101
#define H3_ERR_INTERNAL 0x0102
#define H3_ERR_STREAM_CREATION 0x0103
#define H3_ERR_CLOSED_CRITICAL 0x0104
#define H3_ERR_FRAME_UNEXPECTED 0x0105
#define H3_ERR_FRAME 0x0106
#define H3_ERR_EXCESSIVE_LOAD 0x0107
#define H3_ERR_ID 0x0108
#define H3_ERR_SETTINGS 0x0109
#define H3_ERR_MISSING_SETTINGS 0x010a
#define H3_ERR_REQUEST_REJECTED 0x010b
#define H3_ERR_REQUEST_CANCELLED 0x010c
#define H3_ERR_REQUEST_INCOMPLETE 0x010d
#define H3_ERR_MESSAGE 0x010e
#define H3_ERR_CONNECT 0x010f
#define H3_ERR_VERSION_FALLBACK 0x0110
#define H3_ERR_QPACK_DECOMPRESSION 0x0200
#define H3_ERR_QPACK_ENCODER 0x0201
#define H3_ERR_QPACK_DECODER 0x0202

struct q_conn;
struct q_cfg {
    int is_server;
    void *io;
    /* send one UDP datagram; 0 ok, -1 failed */
    int (*send_dgram)(void *io, const u8 *buf, int len);
    void *rng_ctx;
    void (*rand_bytes)(void *ctx, u8 *buf, int len);
    void *time_ctx;
    long long (*now_epoch)(void *ctx); /* seconds */
    const char *server_name; /* client: SNI + SAN target */
    /* client trust anchors, tls.h shape: either set
       may anchor the chain; both NULL = accept any
       chain whose leaf SAN matches (stated; the
       guest always passes anchors) */
    const u8 *root_der;
    int root_der_len;
    const u8 *roots_blob;
    const unsigned int *roots_off;
    const unsigned int *roots_len;
    int roots_count;
    /* server identity: DER leaf + P-256 private scalar */
    const u8 *cert_der;
    int cert_len;
    const u8 *cert_priv;
    int send_retry; /* server: Retry first Initial */
    /* callbacks (all optional except as noted) */
    void (*on_event)(void *io, struct q_conn *c, int ev,
                     u64 arg);
    void (*marker)(void *io, const char *text);
    /* server: a complete H3 request (headers parsed,
       body whole).  Respond with q_h3_respond(). */
    void (*on_h3_request)(void *io, struct q_conn *c,
                          u64 sid);
    /* server: WebTransport CONNECT arrived; accept
       with q_h3_respond(c, sid, 200, "", 0, 0) or
       refuse with an error status. */
    void (*on_wt_session)(void *io, struct q_conn *c,
                          u64 sid);
    /* WT stream data (also plain uni/bidi app streams
       the peer opened outside H3 kinds) */
    void (*on_wt_stream)(void *io, struct q_conn *c,
                         u64 sid, u64 session,
                         const u8 *data, int len, int fin);
    void (*on_wt_datagram)(void *io, struct q_conn *c,
                           u64 session, const u8 *data,
                           int len);
};

struct q_tp {
    u64 max_data;
    u64 max_stream_data_bidi_local;
    u64 max_stream_data_bidi_remote;
    u64 max_stream_data_uni;
    u64 max_streams_bidi;
    u64 max_streams_uni;
    u64 idle_timeout_ms;
    u64 max_udp_payload;
    u64 ack_delay_exp;
    u64 max_ack_delay_ms;
    u64 max_datagram;
    int disable_migration;
    u8 iscid[20];
    int iscid_len;
    u8 odcid[20];
    int odcid_len;
    u8 rscid[20];
    int rscid_len;
};

struct q_keys {
    tls_gcm_ctx gcm;
    u8 iv[12];
    tls_aes_ctx hp;
    u8 secret[32];
    int valid;
};

struct q_sent_range {
    u64 sid;
    u64 off;
    int len;
    int fin;
    int crypto; /* level in sid when set */
};

struct q_sent {
    u64 pn;
    u64 time;
    int size;
    int ack_eliciting;
    int in_flight;
    int acked;
    int lost;
    struct q_sent_range ranges[8];
    int nranges;
    int ping;
};

struct q_space {
    u64 next_pn;
    u64 largest_recv;
    u64 largest_recv_time;
    int have_recv;
    u64 recv_ranges[16][2]; /* [lo,hi], newest first */
    int nrecv_ranges;
    u64 largest_acked;
    int have_acked;
    struct q_sent sent[48];
    int sent_head;
    int need_ack;
    struct q_keys tx, rx;
    /* CRYPTO stream */
    u8 crypto_tx[Q_CRYPTO_BUF];
    int crypto_tx_len;
    u8 crypto_tx_state[Q_CRYPTO_BUF / Q_CHUNK];
    u32 crypto_tx_time[Q_CRYPTO_BUF / Q_CHUNK];
    u8 crypto_rx[Q_CRYPTO_BUF];
    int crypto_rx_contig;
    int crypto_rx_max;
    int crypto_rx_parsed;
    u8 crypto_rx_have[Q_CRYPTO_BUF / 8];
};

struct q_stream {
    u64 id;
    int used;
    int local_init;
    int is_uni;
    /* send side */
    u8 tx[Q_STREAM_BUF];
    int tx_len;
    u8 tx_state[Q_STREAM_BUF / Q_CHUNK]; /* 0 unsent
        1 in flight 2 acked 3 lost-resend */
    u32 tx_time[Q_STREAM_BUF / Q_CHUNK];
    int tx_fin;
    int tx_fin_acked;
    int tx_fin_inflight;
    u64 send_limit;
    int reset_sent;
    /* receive side */
    u8 rx[Q_STREAM_BUF];
    int rx_contig;
    int rx_max;
    u8 rx_have[Q_STREAM_BUF / 8];
    int rx_fin;
    u64 rx_fin_off;
    int rx_delivered;
    u64 recv_limit;
    int stop_sent;
    int reset_recv;
    int msd_out;
    int reset_out, stop_out;
    u64 reset_pn, stop_pn;
    /* H3 layer */
    int h3_kind; /* 0 req bidi, 1 control, 2 qpack-enc,
                    3 qpack-dec, 4 push, 5 wt-uni,
                    6 wt-bidi, 7 wt-connect, 8 raw uni */
    int h3_hdr_done;
    int h3_done;
    int h3_err;
    int h3_refused;
    int h3_polled;
    int status;
    u8 *resp_buf;
    int resp_cap;
    int resp_len;
    long content_length;
    int chunked;
    int body_bytes;
    int body_started;
    u64 wt_session;
    int wt_hdr_done;
    char method[16];
    char path[512];
    char authority[256];
    char protocol[64];
    u8 hdr_text[2048];
    int hdr_text_len;
    int req_body_len;
    u64 h3_frame_type;
    int h3_frame_left;
    int h3_parse_state; /* 0 frame header, 1 payload */
    int h3_uni_type_done;
    u8 blocked_hdr[Q_HDRBLOCK_CAP];
    int blocked_hdr_len;
    u32 blocked_ric;
};

struct q_dyn_ent {
    u16 name_off, val_off;
    u16 name_len, val_len;
    u32 abs;
};

struct q_dyn {
    u8 arena[Q_QPACK_CAP * 2];
    int arena_len;
    struct q_dyn_ent ents[128];
    int nents;
    u32 insert_count;
    u32 capacity;
    u32 size;
    u32 known_received;
};

struct q_conn {
    const struct q_cfg *cfg;
    int is_server;
    int state; /* 0 init 1 handshaking 2 established
                  3 closed 4 draining */
    u8 dcid[20];
    int dcid_len;
    u8 scid[20];
    int scid_len;
    u8 odcid[20];
    int odcid_len;
    u8 peer_cid[20];
    int peer_cid_len;
    int retry_done;
    u8 retry_token[64];
    int retry_token_len;
    u8 retry_scid[20];
    int retry_scid_len;
    int vn_seen;
    struct q_space sp[3]; /* 0 initial 1 handshake 2 app */
    struct q_keys app_tx[2], app_rx[2];
    int tx_phase, rx_phase;
    int handshake_done_sent;
    int handshake_confirmed;
    /* TLS */
    tls_sha256_ctx transcript;
    u8 eph_priv[32];
    int tls_state;
    u8 peer_certs[4096];
    int peer_certs_len;
    int cert_verified;
    int anchor; /* -1 test root, >=0 bundle, -2 none */
    char alpn[16];
    struct q_tp my_tp, peer_tp;
    int peer_tp_seen;
    /* streams */
    struct q_stream streams[Q_MAX_STREAMS];
    u64 next_bidi, next_uni;
    u64 peer_opened_bidi, peer_opened_uni;
    u64 my_opened_bidi, my_opened_uni;
    u64 conn_send_limit, conn_send_total;
    u64 conn_recv_limit, conn_recv_total;
    u64 conn_recv_consumed;
    /* RTT / congestion / loss */
    u64 srtt_ms, rttvar_ms, min_rtt_ms;
    int have_rtt;
    u64 cwnd, bytes_in_flight;
    u64 now_ms, last_recv_ms, last_send_ms;
    u64 last_ack_ms, last_pto_scan_ms;
    u64 bytes_recv_total, bytes_sent_total;
    int addr_validated;
    int close_err, peer_close_err, close_is_app;
    int close_sent;
    char close_reason[64];
    u8 path_challenge[8];
    int path_challenge_out;
    u8 path_response[8];
    int path_response_out;
    int ping_out[3];
    int max_data_out, max_streams_out;
    /* H3 */
    struct q_dyn qenc, qdec;
    int h3_started;
    int peer_settings_seen;
    u64 peer_qpack_cap;
    u64 peer_blocked_streams;
    int peer_enable_connect;
    int peer_h3_datagram;
    u64 goaway_recv_id;
    int goaway_recv, goaway_sent;
    u64 control_sid, qenc_sid, qdec_sid;
    int qenc_capacity_sent;
    struct {
        long packets_tx, packets_rx, retransmits,
            loss_declared, dgrams_tx, dgrams_rx,
            path_challenges, key_updates, retry_rx,
            vn_rx, ack_rx, blocked_sections;
    } stats;
    u8 dgram[Q_DGRAM_CAP];
    u8 flush_buf[Q_DGRAM_CAP];
    int dgram_len;
    u8 payload[Q_DGRAM_CAP];
};

/* ---------- small helpers ---------- */

static int q_slen(const char *s)
{
    int n = 0;
    while (s && s[n])
        n++;
    return n;
}

static void q_memcpy(u8 *d, const u8 *s, int n)
{
    int i;
    for (i = 0; i < n; i++)
        d[i] = s[i];
}

static void q_memset(u8 *d, int v, int n)
{
    int i;
    for (i = 0; i < n; i++)
        d[i] = (u8)v;
}

static int q_memeq(const u8 *a, const u8 *b, int n)
{
    int i;
    for (i = 0; i < n; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

static void q_marker(struct q_conn *c, const char *text)
{
    if (c->cfg && c->cfg->marker)
        c->cfg->marker(c->cfg->io, text);
}

/* QUIC variable-length integers (RFC 9000 16) */
static int q_varint_len(u64 v)
{
    if (v < 64) return 1;
    if (v < 16384) return 2;
    if (v < 1073741824ULL) return 4;
    return 8;
}

static int q_put_varint(u8 *buf, int cap, int at, u64 v)
{
    int n = q_varint_len(v), i;
    if (at + n > cap)
        return -1;
    if (n == 1) {
        buf[at] = (u8)v;
    } else if (n == 2) {
        buf[at] = (u8)(0x40 | (v >> 8));
        buf[at + 1] = (u8)v;
    } else if (n == 4) {
        buf[at] = (u8)(0x80 | (v >> 24));
        for (i = 1; i < 4; i++)
            buf[at + i] = (u8)(v >> (24 - 8 * i));
    } else {
        buf[at] = (u8)(0xc0 | (v >> 56));
        for (i = 1; i < 8; i++)
            buf[at + i] = (u8)(v >> (56 - 8 * i));
    }
    return at + n;
}

static int q_get_varint(const u8 *buf, int len, int at,
                        u64 *out)
{
    int n, i;
    u64 v;
    if (at >= len)
        return -1;
    n = 1 << (buf[at] >> 6);
    if (at + n > len)
        return -1;
    v = buf[at] & 0x3f;
    for (i = 1; i < n; i++)
        v = (v << 8) | buf[at + i];
    *out = v;
    return at + n;
}

/* ---------- packet protection (RFC 9001 5) ---------- */

static const u8 Q_INITIAL_SALT[20] = {
    0x38, 0x76, 0x2c, 0xf7, 0xf5, 0x59, 0x34, 0xb3,
    0x4d, 0x17, 0x9a, 0xe6, 0xa4, 0xc8, 0x0c, 0xad,
    0xcc, 0xbb, 0x7f, 0x0a
};

static void q_derive_keys(struct q_keys *k, const u8 secret[32])
{
    u8 key[16], hp[16];
    int i;
    for (i = 0; i < 32; i++)
        k->secret[i] = secret[i];
    tls13_expand_label(4, secret, "quic key", 0, 0, key, 16);
    tls13_expand_label(4, secret, "quic iv", 0, 0, k->iv, 12);
    tls13_expand_label(4, secret, "quic hp", 0, 0, hp, 16);
    tls_gcm_init(&k->gcm, key, 16);
    tls_aes_expand(&k->hp, hp, 16);
    k->valid = 1;
}

static void q_initial_secrets(const u8 *dcid, int dcid_len,
                              u8 client_secret[32],
                              u8 server_secret[32])
{
    u8 initial[32];
    tls13_extract(4, Q_INITIAL_SALT, 20, dcid, dcid_len,
                  initial);
    tls13_expand_label(4, initial, "client in", 0, 0,
                       client_secret, 32);
    tls13_expand_label(4, initial, "server in", 0, 0,
                       server_secret, 32);
}

static void q_nonce(const struct q_keys *k, u64 pn,
                    u8 nonce[12])
{
    int i;
    for (i = 0; i < 12; i++)
        nonce[i] = k->iv[i];
    for (i = 0; i < 8; i++)
        nonce[11 - i] ^= (u8)(pn >> (8 * i));
}

/* Protect payload in place: hdr[0..hdr_len) is the
   unprotected header (pn field at pn_off, pn_len
   bytes), payload follows at hdr_len; the AEAD tag is
   appended.  Returns total packet length or -1. */
static int q_protect(struct q_keys *k, u8 *pkt, int hdr_len,
                     int pn_off, int pn_len, u64 pn,
                     int payload_len, int is_long)
{
    u8 nonce[12], tag[16], mask[16], sample[16];
    int i, sample_off;
    if (payload_len < 0)
        return -1;
    q_nonce(k, pn, nonce);
    if (tls_gcm_crypt(&k->gcm, nonce, pkt, hdr_len,
                      pkt + hdr_len, payload_len,
                      pkt + hdr_len, tag, 1) != 0)
        return -1;
    for (i = 0; i < 16; i++)
        pkt[hdr_len + payload_len + i] = tag[i];
    sample_off = pn_off + 4;
    for (i = 0; i < 16; i++)
        sample[i] = pkt[sample_off + i];
    tls_aes_encrypt(&k->hp, sample, mask);
    pkt[0] ^= (u8)(mask[0] & (is_long ? 0x0f : 0x1f));
    for (i = 0; i < pn_len; i++)
        pkt[pn_off + i] ^= mask[1 + i];
    return hdr_len + payload_len + 16;
}

/* Remove header protection in place; pn_off/pn_len
   describe the (still protected) packet number field.
   The caller reconstructs the full packet number from
   the truncated value this leaves behind. */
static void q_unprotect_header(struct q_keys *k, u8 *pkt,
                               int pn_off, int pn_len,
                               int is_long)
{
    u8 mask[16], sample[16];
    int i, sample_off = pn_off + 4;
    for (i = 0; i < 16; i++)
        sample[i] = pkt[sample_off + i];
    tls_aes_encrypt(&k->hp, sample, mask);
    pkt[0] ^= (u8)(mask[0] & (is_long ? 0x0f : 0x1f));
    for (i = 0; i < pn_len; i++)
        pkt[pn_off + i] ^= mask[1 + i];
}

static int q_unprotect_payload(struct q_keys *k, u8 *pkt,
                               int hdr_len, u64 pn,
                               int total_len)
{
    u8 nonce[12];
    int payload_len = total_len - hdr_len - 16;
    if (payload_len < 0)
        return -1;
    q_nonce(k, pn, nonce);
    if (tls_gcm_crypt(&k->gcm, nonce, pkt, hdr_len,
                      pkt + hdr_len, payload_len,
                      pkt + hdr_len, pkt + hdr_len +
                      payload_len, 0) != 0)
        return -1;
    return payload_len;
}

/* packet number reconstruction (RFC 9000 A.3) */
static u64 q_pn_reconstruct(u64 largest, u64 truncated,
                            int pn_len)
{
    u64 pn_nbits = (u64)pn_len * 8;
    u64 expected = largest + 1;
    u64 pn_win = 1ULL << pn_nbits;
    u64 pn_hwin = pn_win / 2;
    u64 pn_mask = pn_win - 1;
    u64 candidate = (expected & ~pn_mask) | truncated;
    if (candidate + pn_hwin <= expected &&
        candidate + pn_win < (1ULL << 62))
        return candidate + pn_win;
    if (candidate > expected + pn_hwin &&
        candidate >= pn_win)
        return candidate - pn_win;
    return candidate;
}

static int q_pn_len_for(u64 pn, u64 largest_acked,
                        int have_acked)
{
    u64 range = have_acked ? pn - largest_acked : pn + 1;
    if (range < 128) return 1;
    if (range < 32768) return 2;
    if (range < 8388608) return 3;
    return 4;
}

/* ---------- transport parameters (RFC 9000 18) ---------- */

static int q_tp_put_varint(u8 *buf, int cap, int at, u64 id,
                           u64 v)
{
    u8 tmp[8];
    int tn = q_put_varint(tmp, 8, 0, v);
    at = q_put_varint(buf, cap, at, id);
    if (at < 0)
        return -1;
    at = q_put_varint(buf, cap, at, (u64)tn);
    if (at < 0 || at + tn > cap)
        return -1;
    q_memcpy(buf + at, tmp, tn);
    return at + tn;
}

static int q_tp_put_bytes(u8 *buf, int cap, int at, u64 id,
                          const u8 *v, int len)
{
    at = q_put_varint(buf, cap, at, id);
    if (at < 0)
        return -1;
    at = q_put_varint(buf, cap, at, (u64)len);
    if (at < 0 || at + len > cap)
        return -1;
    q_memcpy(buf + at, v, len);
    return at + len;
}

static int q_tp_encode(struct q_conn *c, u8 *buf, int cap)
{
    int at = 0;
    struct q_tp *t = &c->my_tp;
    if (c->is_server) {
        at = q_tp_put_bytes(buf, cap, at, 0x00,
                            c->odcid, c->odcid_len);
        if (at < 0) return -1;
        if (c->retry_done) {
            at = q_tp_put_bytes(buf, cap, at, 0x10,
                                c->scid, c->scid_len);
            if (at < 0) return -1;
        }
    }
    at = q_tp_put_varint(buf, cap, at, 0x01,
                         t->idle_timeout_ms);
    if (at < 0) return -1;
    at = q_tp_put_varint(buf, cap, at, 0x03,
                         t->max_udp_payload);
    if (at < 0) return -1;
    at = q_tp_put_varint(buf, cap, at, 0x04, t->max_data);
    if (at < 0) return -1;
    at = q_tp_put_varint(buf, cap, at, 0x05,
                         t->max_stream_data_bidi_local);
    if (at < 0) return -1;
    at = q_tp_put_varint(buf, cap, at, 0x06,
                         t->max_stream_data_bidi_remote);
    if (at < 0) return -1;
    at = q_tp_put_varint(buf, cap, at, 0x07,
                         t->max_stream_data_uni);
    if (at < 0) return -1;
    at = q_tp_put_varint(buf, cap, at, 0x08,
                         t->max_streams_bidi);
    if (at < 0) return -1;
    at = q_tp_put_varint(buf, cap, at, 0x09,
                         t->max_streams_uni);
    if (at < 0) return -1;
    at = q_tp_put_varint(buf, cap, at, 0x0a,
                         t->ack_delay_exp);
    if (at < 0) return -1;
    at = q_tp_put_varint(buf, cap, at, 0x0b,
                         t->max_ack_delay_ms);
    if (at < 0) return -1;
    at = q_tp_put_varint(buf, cap, at, 0x0e, 2);
    if (at < 0) return -1;
    at = q_tp_put_bytes(buf, cap, at, 0x0f,
                        c->scid, c->scid_len);
    if (at < 0) return -1;
    at = q_tp_put_varint(buf, cap, at, 0x20,
                         t->max_datagram);
    if (at < 0) return -1;
    return at;
}

static int q_tp_decode(struct q_conn *c, const u8 *buf,
                       int len)
{
    struct q_tp *t = &c->peer_tp;
    int at = 0;
    q_memset((u8 *)t, 0, sizeof *t);
    t->max_udp_payload = 65527;
    t->ack_delay_exp = 3;
    t->max_ack_delay_ms = 25;
    while (at < len) {
        u64 id, vlen;
        const u8 *v;
        at = q_get_varint(buf, len, at, &id);
        if (at < 0)
            return -1;
        at = q_get_varint(buf, len, at, &vlen);
        if (at < 0 || at + (int)vlen > len)
            return -1;
        v = buf + at;
        if (id == 0x00 || id == 0x0f || id == 0x10) {
            u8 *dst = id == 0x00 ? t->odcid :
                      id == 0x0f ? t->iscid : t->rscid;
            int *dl = id == 0x00 ? &t->odcid_len :
                      id == 0x0f ? &t->iscid_len :
                      &t->rscid_len;
            if (vlen > 20)
                return -1;
            q_memcpy(dst, v, (int)vlen);
            *dl = (int)vlen;
        } else if (id == 0x0c) {
            t->disable_migration = 1;
        } else {
            u64 val;
            int used = q_get_varint(v, (int)vlen, 0, &val);
            if (used != (int)vlen) {
                /* byte-string params we do not model
                   (preferred_address 0x0d, version info
                   0x11, grease) are skipped whole */
                if (id == 0x0d || id == 0x11 || id >= 0x1f)
                    val = 0;
                else
                    return -1;
            }
            switch (id) {
            case 0x01: t->idle_timeout_ms = val; break;
            case 0x03: t->max_udp_payload = val; break;
            case 0x04: t->max_data = val; break;
            case 0x05:
                t->max_stream_data_bidi_local = val; break;
            case 0x06:
                t->max_stream_data_bidi_remote = val; break;
            case 0x07: t->max_stream_data_uni = val; break;
            case 0x08: t->max_streams_bidi = val; break;
            case 0x09: t->max_streams_uni = val; break;
            case 0x0a: t->ack_delay_exp = val; break;
            case 0x0b: t->max_ack_delay_ms = val; break;
            case 0x20: t->max_datagram = val; break;
            default: break; /* unknown: ignore */
            }
        }
        at += (int)vlen;
    }
    c->peer_tp_seen = 1;
    return 0;
}

/* ---------- ECDSA P-256 sign (server CertificateVerify)
   Adapted from rtc.c's ecdsa_sign_sha256; rng injected. */
static int q_ecdsa_sign_sha256(struct q_conn *c,
                               const u8 priv[32],
                               const u8 hash[32],
                               u8 r_out[32], u8 s_out[32])
{
    tls_u256 n, d, z, k, r, s, t;
    int tries;
    tls_p256_ord(&n);
    tls_u256_from_bytes(&d, priv);
    tls_u256_from_bytes(&z, hash);
    if (tls_u256_cmp(&z, &n) >= 0) {
        tls_u256 t2;
        tls_u256_submod(&t2, &z, &n, &n);
        tls_u256_copy(&z, &t2);
    }
    for (tries = 0; tries < 16; tries++) {
        u8 rnd[32], kpriv[32], kpub[65];
        c->cfg->rand_bytes(c->cfg->rng_ctx, rnd, 32);
        tls_p256_keypair(rnd, kpriv, kpub);
        tls_u256_from_bytes(&k, kpriv);
        tls_u256_from_bytes(&r, kpub + 1);
        if (tls_u256_cmp(&r, &n) >= 0) {
            tls_u256 t2;
            tls_u256_submod(&t2, &r, &n, &n);
            tls_u256_copy(&r, &t2);
        }
        if (tls_u256_iszero(&r))
            continue;
        tls_u256_mulmod(&t, &r, &d, &n);
        tls_u256_addmod(&s, &z, &t, &n);
        tls_u256_invmod(&t, &k, &n);
        tls_u256_mulmod(&s, &s, &t, &n);
        if (tls_u256_iszero(&s))
            continue;
        tls_u256_to_bytes(&r, r_out);
        tls_u256_to_bytes(&s, s_out);
        return 0;
    }
    return -1;
}

/* ---------- TLS 1.3 handshake over CRYPTO ---------- */

static void q_transcript_hash(struct q_conn *c, u8 out[32])
{
    tls_sha256_ctx copy = c->transcript;
    tls_sha256_final(&copy, out);
}

static void q_crypto_queue(struct q_conn *c, int level,
                           const u8 *msg, int len)
{
    struct q_space *sp = &c->sp[level];
    if (sp->crypto_tx_len + len > Q_CRYPTO_BUF) {
        c->close_err = Q_ERR_INTERNAL;
        return;
    }
    {
        int i;
        for (i = sp->crypto_tx_len / Q_CHUNK;
             i <= (sp->crypto_tx_len + len) / Q_CHUNK &&
             i < Q_CRYPTO_BUF / Q_CHUNK; i++)
            if (sp->crypto_tx_state[i] == 1 ||
                sp->crypto_tx_state[i] == 2)
                sp->crypto_tx_state[i] = 3;
    }
    q_memcpy(sp->crypto_tx + sp->crypto_tx_len, msg, len);
    sp->crypto_tx_len += len;
    tls_sha256_update(&c->transcript, msg, len);
}

static int q_is_ip_literal(const char *s)
{
    int i, dots = 0, digits = 0;
    if (!s)
        return 0;
    for (i = 0; s[i]; i++) {
        if (s[i] == '.')
            dots++;
        else if (s[i] >= '0' && s[i] <= '9')
            digits++;
        else
            return 0;
    }
    return dots == 3 && digits >= 4;
}

static int q_ext_put(u8 *buf, int cap, int at, int type,
                     const u8 *val, int vlen)
{
    if (at + 4 + vlen > cap)
        return -1;
    buf[at] = (u8)(type >> 8);
    buf[at + 1] = (u8)type;
    buf[at + 2] = (u8)(vlen >> 8);
    buf[at + 3] = (u8)vlen;
    q_memcpy(buf + at + 4, val, vlen);
    return at + 4 + vlen;
}

/* ClientHello -> sp[0] CRYPTO */
static int q_send_client_hello(struct q_conn *c)
{
    u8 msg[1024], ext[768], rnd[32], pub[32], seed[32];
    int at = 0, eat = 0, body_at;
    c->cfg->rand_bytes(c->cfg->rng_ctx, rnd, 32);
    c->cfg->rand_bytes(c->cfg->rng_ctx, seed, 32);
    tls_x25519_keypair(seed, c->eph_priv, pub);
    /* extensions */
    if (c->cfg->server_name &&
        !q_is_ip_literal(c->cfg->server_name)) {
        u8 v[300];
        int n = q_slen(c->cfg->server_name), vn = 0;
        if (n > 250)
            return -1;
        v[vn++] = (u8)((n + 3) >> 8);
        v[vn++] = (u8)(n + 3);
        v[vn++] = 0;
        v[vn++] = (u8)(n >> 8);
        v[vn++] = (u8)n;
        q_memcpy(v + vn, (const u8 *)c->cfg->server_name, n);
        vn += n;
        eat = q_ext_put(ext, sizeof ext, eat, 0x0000, v, vn);
        if (eat < 0) return -1;
    }
    {
        static const u8 sv[3] = {2, 0x03, 0x04};
        static const u8 sg[4] = {0, 2, 0x00, 0x1d};
        static const u8 sa[6] = {0, 4, 0x04, 0x03,
                                 0x08, 0x04};
        static const u8 alpn[5] = {0, 3, 2, 'h', '3'};
        u8 ks[40];
        int kn = 0;
        eat = q_ext_put(ext, sizeof ext, eat, 0x002b,
                        sv, 3);
        if (eat < 0) return -1;
        eat = q_ext_put(ext, sizeof ext, eat, 0x000a,
                        sg, 4);
        if (eat < 0) return -1;
        eat = q_ext_put(ext, sizeof ext, eat, 0x000d,
                        sa, 6);
        if (eat < 0) return -1;
        eat = q_ext_put(ext, sizeof ext, eat, 0x0010,
                        alpn, 5);
        if (eat < 0) return -1;
        ks[kn++] = 0;
        ks[kn++] = 36;
        ks[kn++] = 0x00;
        ks[kn++] = 0x1d;
        ks[kn++] = 0;
        ks[kn++] = 32;
        q_memcpy(ks + kn, pub, 32);
        kn += 32;
        eat = q_ext_put(ext, sizeof ext, eat, 0x0033,
                        ks, kn);
        if (eat < 0) return -1;
    }
    {
        u8 tp[256];
        int tn = q_tp_encode(c, tp, sizeof tp);
        if (tn < 0)
            return -1;
        eat = q_ext_put(ext, sizeof ext, eat, 0x0039,
                        tp, tn);
        if (eat < 0) return -1;
    }
    msg[at++] = 0x01;
    body_at = at;
    at += 3;
    msg[at++] = 0x03;
    msg[at++] = 0x03;
    q_memcpy(msg + at, rnd, 32);
    at += 32;
    msg[at++] = 0; /* legacy session id: empty in QUIC */
    msg[at++] = 0;
    msg[at++] = 2;
    msg[at++] = 0x13;
    msg[at++] = 0x01;
    msg[at++] = 1;
    msg[at++] = 0;
    msg[at++] = (u8)(eat >> 8);
    msg[at++] = (u8)eat;
    q_memcpy(msg + at, ext, eat);
    at += eat;
    msg[body_at] = (u8)((at - body_at - 3) >> 16);
    msg[body_at + 1] = (u8)((at - body_at - 3) >> 8);
    msg[body_at + 2] = (u8)(at - body_at - 3);
    q_crypto_queue(c, 0, msg, at);
    return 0;
}

static void q_derive_handshake_keys(struct q_conn *c,
                                    const u8 ecdhe[32])
{
    u8 early[32], derived[32], hs[32], th[32];
    u8 empty_hash[32], c_hs[32], s_hs[32];
    tls_sha256((const u8 *)"", 0, empty_hash);
    tls13_extract(4, 0, 0, (const u8 *)"", 0, early);
    /* early secret from zero PSK: extract(0, zeros) -
       tls13_extract with empty ikm hashes the empty
       string as IKM; TLS wants HashLen zero bytes */
    {
        u8 zeros[32];
        q_memset(zeros, 0, 32);
        tls13_extract(4, 0, 0, zeros, 32, early);
    }
    tls13_derive_secret(4, early, "derived", empty_hash,
                        derived);
    tls13_extract(4, derived, 32, ecdhe, 32, hs);
    q_transcript_hash(c, th);
    tls13_derive_secret(4, hs, "c hs traffic", th, c_hs);
    tls13_derive_secret(4, hs, "s hs traffic", th, s_hs);
    if (c->is_server) {
        q_derive_keys(&c->sp[1].tx, s_hs);
        q_derive_keys(&c->sp[1].rx, c_hs);
    } else {
        q_derive_keys(&c->sp[1].tx, c_hs);
        q_derive_keys(&c->sp[1].rx, s_hs);
    }
    /* stash handshake secret for master derivation */
    q_memcpy(c->app_tx[0].secret, hs, 32);
}

static void q_derive_app_keys(struct q_conn *c)
{
    u8 derived[32], master[32], th[32], empty_hash[32];
    u8 c_ap[32], s_ap[32], zeros[32];
    tls_sha256((const u8 *)"", 0, empty_hash);
    tls13_derive_secret(4, c->app_tx[0].secret, "derived",
                        empty_hash, derived);
    q_memset(zeros, 0, 32);
    tls13_extract(4, derived, 32, zeros, 32, master);
    q_transcript_hash(c, th);
    tls13_derive_secret(4, master, "c ap traffic", th,
                        c_ap);
    tls13_derive_secret(4, master, "s ap traffic", th,
                        s_ap);
    if (c->is_server) {
        q_derive_keys(&c->app_tx[0], s_ap);
        q_derive_keys(&c->app_rx[0], c_ap);
    } else {
        q_derive_keys(&c->app_tx[0], c_ap);
        q_derive_keys(&c->app_rx[0], s_ap);
    }
    c->tx_phase = 0;
    c->rx_phase = 0;
}

static void q_finished_mac(const u8 secret[32],
                           const u8 th[32], u8 out[32])
{
    u8 fk[32];
    tls13_expand_label(4, secret, "finished", 0, 0, fk, 32);
    tls13_hmac(4, fk, 32, th, 32, out);
}

/* verify peer chain against cfg anchors; leaf SAN
   must match server_name when set */
static int q_verify_chain(struct q_conn *c)
{
    tls_cert certs[4];
    const u8 *ders[4];
    int lens[4], n = 0, at = 0, i;
    const u8 *buf = c->peer_certs;
    int len = c->peer_certs_len;
    if (len < 4)
        return -1;
    at = 1; /* certificate_request_context length byte
               already stripped by caller; here buf is
               the certificate_list body */
    at = 0;
    {
        int list_len = (buf[0] << 16) | (buf[1] << 8) |
                       buf[2];
        if (list_len + 3 > len)
            return -1;
        at = 3;
        while (at + 3 <= 3 + list_len && n < 4) {
            int dl = (buf[at] << 16) | (buf[at + 1] << 8) |
                     buf[at + 2];
            at += 3;
            if (at + dl + 2 > len)
                return -1;
            ders[n] = buf + at;
            lens[n] = dl;
            at += dl;
            {
                int el = (buf[at] << 8) | buf[at + 1];
                at += 2 + el;
            }
            n++;
        }
    }
    if (n == 0)
        return -1;
    for (i = 0; i < n; i++)
        if (tls_cert_parse(ders[i], lens[i], &certs[i]) != 0)
            return -1;
    for (i = 0; i + 1 < n; i++)
        if (tls_cert_verify_sig(&certs[i], &certs[i + 1]) != 0)
            return -1;
    c->anchor = -2;
    if (c->cfg->root_der) {
        tls_cert root;
        if (tls_cert_parse(c->cfg->root_der,
                           c->cfg->root_der_len, &root) == 0 &&
            tls_cert_verify_sig(&certs[n - 1], &root) == 0)
            c->anchor = -1;
    }
    if (c->anchor == -2 && c->cfg->roots_blob) {
        for (i = 0; i < c->cfg->roots_count; i++) {
            tls_cert root;
            if (tls_cert_parse(c->cfg->roots_blob +
                               c->cfg->roots_off[i],
                               (int)c->cfg->roots_len[i],
                               &root) == 0 &&
                tls_cert_verify_sig(&certs[n - 1],
                                    &root) == 0) {
                c->anchor = i;
                break;
            }
        }
    }
    if ((c->cfg->root_der || c->cfg->roots_blob) &&
        c->anchor == -2)
        return -1;
    if (c->cfg->server_name &&
        !tls_cert_san_match(&certs[0], c->cfg->server_name,
                            q_slen(c->cfg->server_name)))
        return -1;
    if (c->cfg->now_epoch) {
        long long now = c->cfg->now_epoch(c->cfg->time_ctx);
        if (now < certs[0].not_before ||
            now > certs[0].not_after)
            return -1;
    }
    c->cert_verified = 1;
    return 0;
}

/* forward declarations across the layers below */
static void q_pump(struct q_conn *c);
static void q_fail(struct q_conn *c, int err, int is_app,
                   const char *reason);
static struct q_stream *q_stream_get(struct q_conn *c,
                                     u64 id, int create);
static void q_h3_start(struct q_conn *c);
static void q_h3_stream_data(struct q_conn *c,
                             struct q_stream *s);
static void q_h3_stream_fin(struct q_conn *c,
                            struct q_stream *s);
static int q_stream_write(struct q_conn *c,
                          struct q_stream *s,
                          const u8 *data, int len, int fin);
static u64 q_open_stream(struct q_conn *c, int uni);

/* parse one extension block; cb returns -1 to abort */
struct q_ext_walk {
    const u8 *tp;
    int tp_len;
    const u8 *alpn;
    int alpn_len;
    const u8 *key_share;
    int key_share_len;
    int supported_version;
};

static int q_walk_extensions(const u8 *buf, int len,
                             struct q_ext_walk *w)
{
    int at = 0;
    q_memset((u8 *)w, 0, sizeof *w);
    while (at + 4 <= len) {
        int type = (buf[at] << 8) | buf[at + 1];
        int vlen = (buf[at + 2] << 8) | buf[at + 3];
        const u8 *v = buf + at + 4;
        if (at + 4 + vlen > len)
            return -1;
        if (type == 0x0039) {
            w->tp = v;
            w->tp_len = vlen;
        } else if (type == 0x0010) {
            w->alpn = v;
            w->alpn_len = vlen;
        } else if (type == 0x0033) {
            w->key_share = v;
            w->key_share_len = vlen;
        } else if (type == 0x002b && vlen >= 2) {
            w->supported_version = (v[0] << 8) | v[1];
        }
        at += 4 + vlen;
    }
    return at == len ? 0 : -1;
}

/* ALPN list value -> first protocol into c->alpn;
   returns 1 when it is exactly "h3" */
static int q_alpn_is_h3(struct q_conn *c, const u8 *v,
                        int vlen)
{
    int at, n;
    if (vlen < 4)
        return 0;
    at = 2;
    n = v[at];
    if (at + 1 + n > vlen || n > 15)
        return 0;
    q_memcpy((u8 *)c->alpn, v + at + 1, n);
    c->alpn[n] = 0;
    return n == 2 && v[at + 1] == 'h' && v[at + 2] == '3';
}

static const u8 Q_HRR_RANDOM[32] = {
    0xcf, 0x21, 0xad, 0x74, 0xe5, 0x9a, 0x61, 0x11,
    0xbe, 0x1d, 0x8c, 0x02, 0x1e, 0x65, 0xb8, 0x91,
    0xc2, 0xa2, 0x11, 0x16, 0x7a, 0xbb, 0x8c, 0x5e,
    0x07, 0x9e, 0x09, 0xe2, 0xc8, 0xa8, 0x33, 0x9c
};

/* client: ServerHello */
static int q_client_server_hello(struct q_conn *c,
                                 const u8 *msg, int len)
{
    int at = 4, sid_len, ext_len;
    struct q_ext_walk w;
    u8 ecdhe[32];
    if (len < 4 + 2 + 32 + 1 + 2 + 1 + 2)
        return -1;
    at += 2; /* legacy version */
    if (q_memeq(msg + at, Q_HRR_RANDOM, 32))
        return -2; /* HelloRetryRequest: refused */
    at += 32;
    sid_len = msg[at++];
    at += sid_len;
    if (at + 3 > len)
        return -1;
    if (msg[at] != 0x13 || msg[at + 1] != 0x01)
        return -1; /* only AES-128-GCM-SHA256 */
    at += 3; /* suite + compression */
    ext_len = (msg[at] << 8) | msg[at + 1];
    at += 2;
    if (at + ext_len > len)
        return -1;
    if (q_walk_extensions(msg + at, ext_len, &w) != 0)
        return -1;
    if (w.supported_version != 0x0304)
        return -1;
    if (!w.key_share || w.key_share_len != 36 ||
        w.key_share[0] != 0x00 || w.key_share[1] != 0x1d)
        return -1;
    tls_sha256_update(&c->transcript, msg, len);
    if (tls_x25519(c->eph_priv, w.key_share + 4, ecdhe) != 0)
        return -1;
    q_derive_handshake_keys(c, ecdhe);
    c->tls_state = 1;
    return 0;
}

/* client: EncryptedExtensions */
static int q_client_encrypted_ext(struct q_conn *c,
                                  const u8 *msg, int len)
{
    int ext_len;
    struct q_ext_walk w;
    if (len < 6)
        return -1;
    ext_len = (msg[4] << 8) | msg[5];
    if (6 + ext_len > len)
        return -1;
    if (q_walk_extensions(msg + 6, ext_len, &w) != 0)
        return -1;
    if (!w.tp || q_tp_decode(c, w.tp, w.tp_len) != 0)
        return -1;
    if (!w.alpn || !q_alpn_is_h3(c, w.alpn, w.alpn_len))
        return -1;
    /* transport parameter connection-id checks */
    if (c->peer_tp.iscid_len != c->dcid_len ||
        !q_memeq(c->peer_tp.iscid, c->dcid, c->dcid_len))
        return -1;
    if (c->peer_tp.odcid_len != c->odcid_len ||
        !q_memeq(c->peer_tp.odcid, c->odcid, c->odcid_len))
        return -1;
    if (c->retry_done &&
        (c->peer_tp.rscid_len != c->retry_scid_len ||
         !q_memeq(c->peer_tp.rscid, c->retry_scid,
                  c->retry_scid_len)))
        return -1;
    c->conn_send_limit = c->peer_tp.max_data;
    tls_sha256_update(&c->transcript, msg, len);
    c->tls_state = 2;
    return 0;
}

/* client: Certificate (stored; verified at CertVerify) */
static int q_client_certificate(struct q_conn *c,
                                const u8 *msg, int len)
{
    int ctx_len;
    if (len < 5)
        return -1;
    ctx_len = msg[4];
    if (5 + ctx_len > len)
        return -1;
    if (len - 5 - ctx_len > (int)sizeof c->peer_certs)
        return -1;
    q_memcpy(c->peer_certs, msg + 5 + ctx_len,
             len - 5 - ctx_len);
    c->peer_certs_len = len - 5 - ctx_len;
    tls_sha256_update(&c->transcript, msg, len);
    c->tls_state = 3;
    return 0;
}

/* client: CertificateVerify */
static int q_client_cert_verify(struct q_conn *c,
                                const u8 *msg, int len)
{
    int scheme, sig_len;
    u8 th[32], signed_data[64 + 33 + 1 + 32];
    static const char ctx[] =
        "TLS 1.3, server CertificateVerify";
    tls_cert leaf;
    int at = 0, i;
    if (len < 8)
        return -1;
    scheme = (msg[4] << 8) | msg[5];
    sig_len = (msg[6] << 8) | msg[7];
    if (8 + sig_len > len)
        return -1;
    if (q_verify_chain(c) != 0)
        return -1;
    /* leaf parse again for the public key */
    {
        int dl = (c->peer_certs[3] << 16) |
                 (c->peer_certs[4] << 8) | c->peer_certs[5];
        if (tls_cert_parse(c->peer_certs + 6, dl, &leaf) != 0)
            return -1;
    }
    q_transcript_hash(c, th);
    for (i = 0; i < 64; i++)
        signed_data[at++] = 0x20;
    for (i = 0; ctx[i]; i++)
        signed_data[at++] = (u8)ctx[i];
    signed_data[at++] = 0;
    q_memcpy(signed_data + at, th, 32);
    at += 32;
    if (scheme == 0x0403) {
        u8 digest[32], r[32], s[32];
        const u8 *sig = msg + 8;
        int p = 0;
        if (leaf.key_kind != 2)
            return -1;
        /* DER SEQUENCE of two INTEGERs */
        if (sig_len < 8 || sig[p++] != 0x30)
            return -1;
        if (sig[p] & 0x80)
            p += 1 + (sig[p] & 0x7f);
        else
            p++;
        for (i = 0; i < 2; i++) {
            int il;
            u8 *dst = i == 0 ? r : s;
            int k;
            for (k = 0; k < 32; k++)
                dst[k] = 0;
            if (p + 2 > sig_len || sig[p++] != 0x02)
                return -1;
            il = sig[p++];
            if (p + il > sig_len)
                return -1;
            if (il > 1 && sig[p] == 0) {
                p++;
                il--;
            }
            if (il > 32)
                return -1;
            q_memcpy(dst + 32 - il, sig + p, il);
            p += il;
        }
        tls_sha256(signed_data, at, digest);
        if (tls_p256_ecdsa_verify(leaf.ec_pub, 4, digest,
                                  r, s) != 0)
            return -1;
    } else if (scheme == 0x0804) {
        u8 digest[32];
        if (leaf.key_kind != 1)
            return -1;
        tls_sha256(signed_data, at, digest);
        if (tls_rsa_pss_verify_digest(leaf.rsa_mod,
                                      leaf.rsa_mod_len,
                                      leaf.rsa_exp,
                                      leaf.rsa_exp_len,
                                      4, 4, digest,
                                      msg + 8) != 0)
            return -1;
    } else {
        return -1;
    }
    tls_sha256_update(&c->transcript, msg, len);
    c->tls_state = 4;
    return 0;
}

/* client: server Finished -> app keys, client Finished */
static int q_client_finished(struct q_conn *c,
                             const u8 *msg, int len)
{
    u8 th[32], want[32], fin[36];
    if (len != 36)
        return -1;
    q_transcript_hash(c, th);
    q_finished_mac(c->sp[1].rx.secret, th, want);
    if (!q_memeq(want, msg + 4, 32))
        return -1;
    tls_sha256_update(&c->transcript, msg, len);
    q_derive_app_keys(c);
    q_transcript_hash(c, th);
    q_finished_mac(c->sp[1].tx.secret, th, want);
    fin[0] = 0x14;
    fin[1] = 0;
    fin[2] = 0;
    fin[3] = 32;
    q_memcpy(fin + 4, want, 32);
    /* transcript no longer needed after this */
    q_crypto_queue(c, 1, fin, 36);
    c->tls_state = 5;
    c->handshake_confirmed = 1;
    c->state = 2;
    q_h3_start(c);
    if (c->cfg->on_event)
        c->cfg->on_event(c->cfg->io, c, Q_EV_ESTABLISHED, 0);
    return 0;
}

/* server: ClientHello -> ServerHello + flight */
static int q_server_client_hello(struct q_conn *c,
                                 const u8 *msg, int len)
{
    int at = 4, sid_len, suites_len, ext_len, i;
    struct q_ext_walk w;
    int offered_suite = 0, offered_alpn_h3 = 0;
    u8 peer_pub[32], ecdhe[32], pub[32], seed[32];
    if (len < 4 + 2 + 32 + 1)
        return -1;
    at += 2 + 32;
    sid_len = msg[at++];
    at += sid_len;
    if (at + 2 > len)
        return -1;
    suites_len = (msg[at] << 8) | msg[at + 1];
    at += 2;
    for (i = 0; i + 1 < suites_len && at + i + 1 < len; i += 2)
        if (msg[at + i] == 0x13 && msg[at + i + 1] == 0x01)
            offered_suite = 1;
    at += suites_len;
    if (at >= len)
        return -1;
    at += 1 + msg[at]; /* compression methods */
    if (at + 2 > len)
        return -1;
    ext_len = (msg[at] << 8) | msg[at + 1];
    at += 2;
    if (at + ext_len > len)
        return -1;
    if (q_walk_extensions(msg + at, ext_len, &w) != 0)
        return -1;
    if (!offered_suite)
        return -1;
    if (w.alpn) {
        int p = 2;
        while (p < w.alpn_len) {
            int n = w.alpn[p];
            if (n == 2 && p + 2 < w.alpn_len &&
                w.alpn[p + 1] == 'h' && w.alpn[p + 2] == '3')
                offered_alpn_h3 = 1;
            p += 1 + n;
        }
    }
    if (!offered_alpn_h3)
        return -1;
    if (!w.tp || q_tp_decode(c, w.tp, w.tp_len) != 0)
        return -1;
    if (c->peer_tp.iscid_len != c->peer_cid_len ||
        !q_memeq(c->peer_tp.iscid, c->peer_cid,
                 c->peer_cid_len))
        return -1;
    if (!w.key_share || w.key_share_len < 2)
        return -1;
    {
        int p = 2, found = 0;
        while (p + 4 <= w.key_share_len) {
            int grp = (w.key_share[p] << 8) |
                      w.key_share[p + 1];
            int kl = (w.key_share[p + 2] << 8) |
                     w.key_share[p + 3];
            if (grp == 0x001d && kl == 32 &&
                p + 4 + 32 <= w.key_share_len) {
                q_memcpy(peer_pub, w.key_share + p + 4, 32);
                found = 1;
            }
            p += 4 + kl;
        }
        if (!found)
            return -1;
    }
    c->conn_send_limit = c->peer_tp.max_data;
    tls_sha256_update(&c->transcript, msg, len);
    /* ServerHello */
    {
        u8 sh[128], rnd[32], ext[64];
        int sat = 0, eat = 0;
        static const u8 sv[2] = {0x03, 0x04};
        u8 ks[36];
        c->cfg->rand_bytes(c->cfg->rng_ctx, rnd, 32);
        c->cfg->rand_bytes(c->cfg->rng_ctx, seed, 32);
        tls_x25519_keypair(seed, c->eph_priv, pub);
        eat = q_ext_put(ext, sizeof ext, eat, 0x002b,
                        sv, 2);
        ks[0] = 0x00;
        ks[1] = 0x1d;
        ks[2] = 0;
        ks[3] = 32;
        q_memcpy(ks + 4, pub, 32);
        eat = q_ext_put(ext, sizeof ext, eat, 0x0033,
                        ks, 36);
        sh[sat++] = 0x02;
        sh[sat++] = 0;
        sh[sat++] = 0;
        sh[sat++] = 0; /* length patched below */
        sh[sat++] = 0x03;
        sh[sat++] = 0x03;
        q_memcpy(sh + sat, rnd, 32);
        sat += 32;
        sh[sat++] = 0; /* session id echo: empty */
        sh[sat++] = 0x13;
        sh[sat++] = 0x01;
        sh[sat++] = 0;
        sh[sat++] = (u8)(eat >> 8);
        sh[sat++] = (u8)eat;
        q_memcpy(sh + sat, ext, eat);
        sat += eat;
        sh[3] = (u8)(sat - 4);
        q_crypto_queue(c, 0, sh, sat);
    }
    if (tls_x25519(c->eph_priv, peer_pub, ecdhe) != 0)
        return -1;
    q_derive_handshake_keys(c, ecdhe);
    /* EncryptedExtensions: ALPN + transport params */
    {
        u8 ee[512], ext[448], tp[256];
        int eat = 0, at2 = 0, tn;
        static const u8 alpn[5] = {0, 3, 2, 'h', '3'};
        eat = q_ext_put(ext, sizeof ext, eat, 0x0010,
                        alpn, 5);
        tn = q_tp_encode(c, tp, sizeof tp);
        if (tn < 0)
            return -1;
        eat = q_ext_put(ext, sizeof ext, eat, 0x0039,
                        tp, tn);
        if (eat < 0)
            return -1;
        ee[at2++] = 0x08;
        ee[at2++] = (u8)((eat + 2) >> 16);
        ee[at2++] = (u8)((eat + 2) >> 8);
        ee[at2++] = (u8)(eat + 2);
        ee[at2++] = (u8)(eat >> 8);
        ee[at2++] = (u8)eat;
        q_memcpy(ee + at2, ext, eat);
        at2 += eat;
        q_crypto_queue(c, 1, ee, at2);
    }
    /* Certificate */
    {
        u8 cert[1200];
        int at2 = 0, list_len;
        if (!c->cfg->cert_der || c->cfg->cert_len > 1000)
            return -1;
        list_len = 3 + c->cfg->cert_len + 2;
        cert[at2++] = 0x0b;
        cert[at2++] = (u8)((1 + 3 + list_len) >> 16);
        cert[at2++] = (u8)((1 + 3 + list_len) >> 8);
        cert[at2++] = (u8)(1 + 3 + list_len);
        cert[at2++] = 0; /* context */
        cert[at2++] = (u8)(list_len >> 16);
        cert[at2++] = (u8)(list_len >> 8);
        cert[at2++] = (u8)list_len;
        cert[at2++] = (u8)(c->cfg->cert_len >> 16);
        cert[at2++] = (u8)(c->cfg->cert_len >> 8);
        cert[at2++] = (u8)c->cfg->cert_len;
        q_memcpy(cert + at2, c->cfg->cert_der,
                 c->cfg->cert_len);
        at2 += c->cfg->cert_len;
        cert[at2++] = 0;
        cert[at2++] = 0; /* extensions */
        q_crypto_queue(c, 1, cert, at2);
    }
    /* CertificateVerify (ECDSA P-256) */
    {
        u8 th[32], digest[32], r[32], s[32];
        u8 signed_data[64 + 33 + 1 + 32];
        static const char ctx[] =
            "TLS 1.3, server CertificateVerify";
        u8 cv[128];
        int at2 = 0, p = 0, i2;
        if (!c->cfg->cert_priv)
            return -1;
        q_transcript_hash(c, th);
        for (i2 = 0; i2 < 64; i2++)
            signed_data[p++] = 0x20;
        for (i2 = 0; ctx[i2]; i2++)
            signed_data[p++] = (u8)ctx[i2];
        signed_data[p++] = 0;
        q_memcpy(signed_data + p, th, 32);
        p += 32;
        tls_sha256(signed_data, p, digest);
        if (q_ecdsa_sign_sha256(c, c->cfg->cert_priv,
                                digest, r, s) != 0)
            return -1;
        cv[at2++] = 0x0f;
        at2 += 3;
        cv[at2++] = 0x04;
        cv[at2++] = 0x03;
        {
            int sig_at = at2;
            int o = at2 + 2;
            int start = o;
            cv[o++] = 0x30;
            o++; /* length */
            for (i2 = 0; i2 < 2; i2++) {
                const u8 *v = i2 == 0 ? r : s;
                int k = 0;
                while (k < 31 && v[k] == 0 &&
                       !(v[k + 1] & 0x80))
                    k++;
                cv[o++] = 0x02;
                if (v[k] & 0x80) {
                    cv[o++] = (u8)(32 - k + 1);
                    cv[o++] = 0;
                } else {
                    cv[o++] = (u8)(32 - k);
                }
                q_memcpy(cv + o, v + k, 32 - k);
                o += 32 - k;
            }
            cv[start + 1] = (u8)(o - start - 2);
            cv[sig_at] = (u8)((o - sig_at - 2) >> 8);
            cv[sig_at + 1] = (u8)(o - sig_at - 2);
            at2 = o;
        }
        cv[1] = (u8)((at2 - 4) >> 16);
        cv[2] = (u8)((at2 - 4) >> 8);
        cv[3] = (u8)(at2 - 4);
        q_crypto_queue(c, 1, cv, at2);
    }
    /* Finished */
    {
        u8 th[32], mac[32], fin[36];
        q_transcript_hash(c, th);
        q_finished_mac(c->sp[1].tx.secret, th, mac);
        fin[0] = 0x14;
        fin[1] = 0;
        fin[2] = 0;
        fin[3] = 32;
        q_memcpy(fin + 4, mac, 32);
        q_crypto_queue(c, 1, fin, 36);
    }
    q_derive_app_keys(c);
    c->tls_state = 1;
    return 0;
}

/* server: client Finished */
static int q_server_finished(struct q_conn *c,
                             const u8 *msg, int len)
{
    u8 th[32], want[32];
    if (len != 36)
        return -1;
    q_transcript_hash(c, th);
    q_finished_mac(c->sp[1].rx.secret, th, want);
    if (!q_memeq(want, msg + 4, 32))
        return -1;
    c->tls_state = 2;
    c->handshake_confirmed = 1;
    c->state = 2;
    q_h3_start(c);
    if (c->cfg->on_event)
        c->cfg->on_event(c->cfg->io, c, Q_EV_ESTABLISHED, 0);
    return 0;
}

/* dispatch complete TLS messages from a CRYPTO level;
   crypto_rx_parsed is the absolute parse cursor */
static int q_tls_process(struct q_conn *c, int level)
{
    struct q_space *sp = &c->sp[level];
    for (;;) {
        int mlen, total, rc = 0, base = sp->crypto_rx_parsed;
        u8 type;
        const u8 *msg;
        if (sp->crypto_rx_contig - base < 4)
            return 0;
        msg = sp->crypto_rx + base;
        type = msg[0];
        mlen = (msg[1] << 16) | (msg[2] << 8) | msg[3];
        total = 4 + mlen;
        if (base + total > Q_CRYPTO_BUF)
            return -1;
        if (sp->crypto_rx_contig - base < total)
            return 0;
        if (c->is_server) {
            if (level == 0 && type == 0x01 &&
                c->tls_state == 0)
                rc = q_server_client_hello(c, msg, total);
            else if (level == 1 && type == 0x14)
                rc = q_server_finished(c, msg, total);
            else
                rc = -1;
        } else {
            if (level == 0 && type == 0x02)
                rc = q_client_server_hello(c, msg, total);
            else if (level == 1 && type == 0x08)
                rc = q_client_encrypted_ext(c, msg, total);
            else if (level == 1 && type == 0x0b)
                rc = q_client_certificate(c, msg, total);
            else if (level == 1 && type == 0x0f)
                rc = q_client_cert_verify(c, msg, total);
            else if (level == 1 && type == 0x14)
                rc = q_client_finished(c, msg, total);
            else if (level == 2 && type == 0x04) {
                /* NewSessionTicket: parsed, dropped
                   (no resumption in this profile) */
                rc = 0;
            } else
                rc = -1;
        }
        if (rc != 0)
            return rc;
        sp->crypto_rx_parsed += total;
    }
}

/* ---------- stream table ---------- */

static struct q_stream *q_stream_find(struct q_conn *c,
                                      u64 id)
{
    int i;
    for (i = 0; i < Q_MAX_STREAMS; i++)
        if (c->streams[i].used && c->streams[i].id == id)
            return &c->streams[i];
    return 0;
}

static struct q_stream *q_stream_get(struct q_conn *c,
                                     u64 id, int create)
{
    struct q_stream *s = q_stream_find(c, id);
    int i;
    if (s || !create)
        return s;
    for (i = 0; i < Q_MAX_STREAMS; i++) {
        if (!c->streams[i].used) {
            s = &c->streams[i];
            q_memset((u8 *)s, 0, sizeof *s);
            s->used = 1;
            s->id = id;
            s->is_uni = (id & 2) != 0;
            s->local_init =
                ((id & 1) != 0) == (c->is_server != 0);
            s->recv_limit = s->is_uni ?
                c->my_tp.max_stream_data_uni :
                (s->local_init ?
                 c->my_tp.max_stream_data_bidi_local :
                 c->my_tp.max_stream_data_bidi_remote);
            s->send_limit = s->is_uni ?
                c->peer_tp.max_stream_data_uni :
                (s->local_init ?
                 c->peer_tp.max_stream_data_bidi_local :
                 c->peer_tp.max_stream_data_bidi_remote);
            s->content_length = -1;
            return s;
        }
    }
    return 0;
}

static void q_stream_maybe_free(struct q_conn *c,
                                struct q_stream *s)
{
    (void)c;
    if (!s->used)
        return;
    if (s->resp_buf && !s->h3_polled)
        return; /* caller has not collected the response */
    if (s->tx_fin && !s->reset_sent) {
        int i;
        for (i = 0; i * Q_CHUNK < s->tx_len; i++)
            if (s->tx_state[i] != 2)
                return; /* unacked data still owed */
    }
    if ((s->tx_fin_acked || s->reset_sent ||
         (s->is_uni && !s->local_init)) &&
        ((s->rx_fin &&
          s->rx_delivered >= (int)s->rx_fin_off) ||
         s->reset_recv || (s->is_uni && s->local_init)) &&
        s->h3_done)
        s->used = 0;
}

static u64 q_open_stream(struct q_conn *c, int uni)
{
    u64 id, limit;
    struct q_stream *s;
    if (uni) {
        limit = c->peer_tp.max_streams_uni;
        if (c->my_opened_uni >= limit)
            return (u64)-1;
        id = c->next_uni;
        c->next_uni += 4;
        c->my_opened_uni++;
    } else {
        limit = c->peer_tp.max_streams_bidi;
        if (c->my_opened_bidi >= limit)
            return (u64)-1;
        id = c->next_bidi;
        c->next_bidi += 4;
        c->my_opened_bidi++;
    }
    s = q_stream_get(c, id, 1);
    if (!s)
        return (u64)-1;
    return id;
}

static int q_stream_write(struct q_conn *c,
                          struct q_stream *s,
                          const u8 *data, int len, int fin)
{
    int i;
    if (s->tx_len + len > Q_STREAM_BUF)
        return -1;
    /* appending into a chunk already in flight or
       acked: the chunk must be (re)sent whole so the
       new tail reaches the peer (peer dedups bytes) */
    for (i = s->tx_len / Q_CHUNK;
         i <= (s->tx_len + len) / Q_CHUNK &&
         i < Q_STREAM_BUF / Q_CHUNK; i++)
        if (s->tx_state[i] == 1 || s->tx_state[i] == 2)
            s->tx_state[i] = 3;
    q_memcpy(s->tx + s->tx_len, data, len);
    s->tx_len += len;
    if (fin)
        s->tx_fin = 1;
    q_pump(c);
    return len;
}

static void q_stream_reset(struct q_conn *c, struct q_stream *s,
                           u64 err)
{
    s->reset_sent = 1;
    s->reset_out = 1;
    s->tx_fin = 1;
    (void)err;
    q_pump(c);
}

/* ---------- packet send ---------- */

#define Q_RANGE_HSDONE 0xfffffffffffffff0ULL
#define Q_RANGE_CLOSE 0xfffffffffffffff1ULL

static int q_flush(struct q_conn *c)
{
    int len = c->dgram_len;
    if (len == 0)
        return 0;
    if (c->is_server && !c->addr_validated &&
        c->bytes_sent_total + (u64)len >
            3 * c->bytes_recv_total)
        return -1; /* anti-amplification: hold */
    /* copy out and clear before the callback: delivery
       may re-enter this connection (loopback peer, or a
       synchronous stack) and build the next datagram */
    q_memcpy(c->flush_buf, c->dgram, len);
    c->dgram_len = 0;
    c->bytes_sent_total += (u64)len;
    c->stats.dgrams_tx++;
    c->last_send_ms = c->now_ms;
    if (c->cfg->send_dgram(c->cfg->io, c->flush_buf,
                           len) != 0)
        return -1;
    return 0;
}

/* append one protected packet to the datagram under
   construction; frames are in c->payload[0..flen) */
static int q_send_packet(struct q_conn *c, int space,
                         int flen,
                         struct q_sent_range *ranges,
                         int nranges, int ack_eliciting,
                         int pad_datagram_to)
{
    struct q_space *sp = &c->sp[space];
    struct q_keys *k = space < 2 ? &sp->tx :
                       &c->app_tx[c->tx_phase];
    u8 *pkt;
    int at, pn_off, pn_len, hdr_len, total, i;
    u64 pn;
    if (!k->valid)
        return -1;
    if (c->dgram_len + flen + 64 > Q_DGRAM_CAP) {
        if (q_flush(c) != 0)
            return -1;
    }
    pkt = c->dgram + c->dgram_len;
    at = 0;
    pn = sp->next_pn;
    pn_len = q_pn_len_for(pn, sp->largest_acked,
                          sp->have_acked);
    if (space < 2) {
        pkt[at++] = (u8)(0xc0 | (space == 0 ? 0x00 : 0x20) |
                         (pn_len - 1));
        pkt[at++] = 0;
        pkt[at++] = 0;
        pkt[at++] = 0;
        pkt[at++] = 1;
        pkt[at++] = (u8)c->dcid_len;
        q_memcpy(pkt + at, c->dcid, c->dcid_len);
        at += c->dcid_len;
        pkt[at++] = (u8)c->scid_len;
        q_memcpy(pkt + at, c->scid, c->scid_len);
        at += c->scid_len;
        if (space == 0) {
            if (!c->is_server && c->retry_token_len > 0) {
                at = q_put_varint(pkt, Q_DGRAM_CAP, at,
                                  (u64)c->retry_token_len);
                q_memcpy(pkt + at, c->retry_token,
                         c->retry_token_len);
                at += c->retry_token_len;
            } else {
                at = q_put_varint(pkt, Q_DGRAM_CAP, at, 0);
            }
        }
        /* length: pn + payload + tag (+padding) */
        {
            int want = pn_len + flen + 16;
            int pad = 0;
            if (pad_datagram_to > 0) {
                int projected = c->dgram_len + at + 2 +
                                want;
                if (projected < pad_datagram_to)
                    pad = pad_datagram_to - projected;
            }
            if (at + 2 + want + pad > Q_DGRAM_CAP -
                c->dgram_len)
                return -1;
            pkt[at++] = (u8)(0x40 | ((want + pad) >> 8));
            pkt[at++] = (u8)(want + pad);
            pn_off = at;
            for (i = 0; i < pn_len; i++)
                pkt[at++] = (u8)(pn >> (8 * (pn_len - 1 - i)));
            hdr_len = at;
            q_memcpy(pkt + at, c->payload, flen);
            at += flen;
            for (i = 0; i < pad; i++)
                pkt[at++] = 0;
            total = q_protect(k, pkt, hdr_len, pn_off,
                              pn_len, pn, flen + pad, 1);
        }
    } else {
        pkt[at++] = (u8)(0x40 | (c->tx_phase << 2) |
                         (pn_len - 1));
        q_memcpy(pkt + at, c->dcid, c->dcid_len);
        at += c->dcid_len;
        pn_off = at;
        for (i = 0; i < pn_len; i++)
            pkt[at++] = (u8)(pn >> (8 * (pn_len - 1 - i)));
        hdr_len = at;
        if (hdr_len + flen + 16 > Q_DGRAM_CAP -
            c->dgram_len)
            return -1;
        q_memcpy(pkt + at, c->payload, flen);
        at += flen;
        total = q_protect(k, pkt, hdr_len, pn_off, pn_len,
                          pn, flen, 0);
    }
    if (total < 0)
        return -1;
    /* record sent packet */
    {
        struct q_sent *se = &sp->sent[sp->sent_head];
        sp->sent_head = (sp->sent_head + 1) % 48;
        q_memset((u8 *)se, 0, sizeof *se);
        se->pn = pn;
        se->time = c->now_ms;
        se->size = total;
        se->ack_eliciting = ack_eliciting;
        se->in_flight = ack_eliciting;
        se->nranges = nranges > 8 ? 8 : nranges;
        for (i = 0; i < se->nranges; i++)
            se->ranges[i] = ranges[i];
        if (ack_eliciting)
            c->bytes_in_flight += (u64)total;
    }
    sp->next_pn++;
    c->dgram_len += total;
    c->stats.packets_tx++;
    return total;
}

static int q_put_ack(struct q_conn *c, int space, u8 *buf,
                     int cap, int at)
{
    struct q_space *sp = &c->sp[space];
    u64 delay_us;
    int i;
    if (!sp->have_recv || sp->nrecv_ranges == 0)
        return at;
    at = q_put_varint(buf, cap, at, 0x02);
    at = q_put_varint(buf, cap, at, sp->recv_ranges[0][1]);
    delay_us = (c->now_ms - sp->largest_recv_time) * 1000;
    at = q_put_varint(buf, cap, at,
                      delay_us >> c->my_tp.ack_delay_exp);
    at = q_put_varint(buf, cap, at,
                      (u64)(sp->nrecv_ranges - 1));
    at = q_put_varint(buf, cap, at,
                      sp->recv_ranges[0][1] -
                      sp->recv_ranges[0][0]);
    for (i = 1; i < sp->nrecv_ranges; i++) {
        u64 gap = sp->recv_ranges[i - 1][0] -
                  sp->recv_ranges[i][1] - 2;
        u64 range_len = sp->recv_ranges[i][1] -
                        sp->recv_ranges[i][0];
        at = q_put_varint(buf, cap, at, gap);
        at = q_put_varint(buf, cap, at, range_len);
    }
    return at;
}

static void q_record_recv(struct q_space *sp, u64 pn,
                          u64 now)
{
    int i;
    if (!sp->have_recv || pn > sp->largest_recv) {
        sp->largest_recv = pn;
        sp->largest_recv_time = now;
        sp->have_recv = 1;
    }
    for (i = 0; i < sp->nrecv_ranges; i++) {
        if (pn >= sp->recv_ranges[i][0] &&
            pn <= sp->recv_ranges[i][1])
            return;
        if (pn == sp->recv_ranges[i][1] + 1) {
            sp->recv_ranges[i][1] = pn;
            /* merge with previous range if now adjacent */
            if (i > 0 && sp->recv_ranges[i - 1][0] ==
                             pn + 1) {
                sp->recv_ranges[i - 1][0] =
                    sp->recv_ranges[i][0];
                {
                    int j;
                    for (j = i; j + 1 < sp->nrecv_ranges; j++) {
                        sp->recv_ranges[j][0] =
                            sp->recv_ranges[j + 1][0];
                        sp->recv_ranges[j][1] =
                            sp->recv_ranges[j + 1][1];
                    }
                    sp->nrecv_ranges--;
                }
            }
            return;
        }
        if (pn + 1 == sp->recv_ranges[i][0]) {
            sp->recv_ranges[i][0] = pn;
            if (i + 1 < sp->nrecv_ranges &&
                sp->recv_ranges[i + 1][1] + 1 == pn) {
                sp->recv_ranges[i][0] =
                    sp->recv_ranges[i + 1][0];
                {
                    int j;
                    for (j = i + 1; j + 1 < sp->nrecv_ranges;
                         j++) {
                        sp->recv_ranges[j][0] =
                            sp->recv_ranges[j + 1][0];
                        sp->recv_ranges[j][1] =
                            sp->recv_ranges[j + 1][1];
                    }
                    sp->nrecv_ranges--;
                }
            }
            return;
        }
    }
    /* insert new range keeping descending order */
    if (sp->nrecv_ranges >= 16) {
        /* drop the oldest (lowest) range */
        sp->nrecv_ranges = 15;
    }
    i = sp->nrecv_ranges;
    while (i > 0 && sp->recv_ranges[i - 1][1] < pn) {
        sp->recv_ranges[i][0] = sp->recv_ranges[i - 1][0];
        sp->recv_ranges[i][1] = sp->recv_ranges[i - 1][1];
        i--;
    }
    sp->recv_ranges[i][0] = pn;
    sp->recv_ranges[i][1] = pn;
    sp->nrecv_ranges++;
}

static int q_pn_seen(struct q_space *sp, u64 pn)
{
    int i;
    for (i = 0; i < sp->nrecv_ranges; i++)
        if (pn >= sp->recv_ranges[i][0] &&
            pn <= sp->recv_ranges[i][1])
            return 1;
    return 0;
}

/* ---------- loss recovery (RFC 9002 subset) ---------- */

static void q_mark_range_acked(struct q_conn *c,
                               struct q_sent_range *r)
{
    int i;
    if (r->crypto) {
        struct q_space *sp = &c->sp[r->sid];
        int first = (int)(r->off / Q_CHUNK);
        int last = (int)((r->off + (u64)r->len - 1) /
                         Q_CHUNK);
        for (i = first; i <= last && i < Q_CRYPTO_BUF /
             Q_CHUNK; i++) {
            /* only a range covering the whole chunk
               (or the whole tail) acks it: an ACK for
               an earlier, shorter send of the same
               chunk must not ack bytes appended later */
            u64 cs = (u64)i * Q_CHUNK;
            u64 ce = cs + Q_CHUNK;
            if (ce > (u64)sp->crypto_tx_len)
                ce = (u64)sp->crypto_tx_len;
            if (r->off <= cs && r->off + (u64)r->len >= ce)
                sp->crypto_tx_state[i] = 2;
        }
        return;
    }
    if (r->sid == Q_RANGE_HSDONE) {
        c->handshake_done_sent = 2;
        return;
    }
    if (r->sid >= Q_RANGE_HSDONE)
        return;
    {
        struct q_stream *s = q_stream_find(c, r->sid);
        int first, last;
        if (!s)
            return;
        if (r->len > 0) {
            first = (int)(r->off / Q_CHUNK);
            last = (int)((r->off + (u64)r->len - 1) /
                         Q_CHUNK);
            for (i = first; i <= last &&
                 i < Q_STREAM_BUF / Q_CHUNK; i++) {
                u64 cs = (u64)i * Q_CHUNK;
                u64 ce = cs + Q_CHUNK;
                if (ce > (u64)s->tx_len)
                    ce = (u64)s->tx_len;
                if (r->off <= cs &&
                    r->off + (u64)r->len >= ce)
                    s->tx_state[i] = 2;
            }
        }
        if (r->fin) {
            s->tx_fin_acked = 1;
            s->tx_fin_inflight = 0;
        }
        q_stream_maybe_free(c, s);
    }
}

static void q_declare_lost(struct q_conn *c, int space,
                           struct q_sent *se)
{
    int i;
    if (se->acked || se->lost || !se->ack_eliciting)
        return;
    se->lost = 1;
    if (se->in_flight) {
        se->in_flight = 0;
        if (c->bytes_in_flight >= (u64)se->size)
            c->bytes_in_flight -= (u64)se->size;
        else
            c->bytes_in_flight = 0;
    }
    c->stats.loss_declared++;
    for (i = 0; i < se->nranges; i++) {
        struct q_sent_range *r = &se->ranges[i];
        if (r->crypto) {
            struct q_space *sp = &c->sp[r->sid];
            int first = (int)(r->off / Q_CHUNK);
            int last = (int)((r->off + (u64)r->len - 1) /
                             Q_CHUNK);
            int j;
            for (j = first; j <= last &&
                 j < Q_CRYPTO_BUF / Q_CHUNK; j++)
                if (sp->crypto_tx_state[j] == 1)
                    sp->crypto_tx_state[j] = 3;
        } else if (r->sid == Q_RANGE_HSDONE) {
            if (c->handshake_done_sent == 1)
                c->handshake_done_sent = 0;
        } else if (r->sid < Q_RANGE_HSDONE) {
            struct q_stream *s = q_stream_find(c, r->sid);
            int first, last, j;
            if (!s)
                continue;
            if (r->fin && r->len == 0)
                s->tx_fin_inflight = 0;
            if (r->len == 0)
                continue;
            first = (int)(r->off / Q_CHUNK);
            last = (int)((r->off + (u64)r->len - 1) /
                         Q_CHUNK);
            for (j = first; j <= last &&
                 j < Q_STREAM_BUF / Q_CHUNK; j++)
                if (s->tx_state[j] == 1)
                    s->tx_state[j] = 3;
        }
    }
    (void)space;
}

static void q_on_ack(struct q_conn *c, int space,
                     const u8 *buf, int len, int at,
                     int has_ecn)
{
    struct q_space *sp = &c->sp[space];
    u64 largest, delay, nranges, first_range, i;
    u64 hi, acked_bytes = 0;
    u64 largest_newly = 0;
    int have_newly = 0, lost_any = 0;
    at = q_get_varint(buf, len, at, &largest);
    if (at < 0) return;
    at = q_get_varint(buf, len, at, &delay);
    if (at < 0) return;
    at = q_get_varint(buf, len, at, &nranges);
    if (at < 0) return;
    at = q_get_varint(buf, len, at, &first_range);
    if (at < 0) return;
    c->stats.ack_rx++;
    c->last_ack_ms = c->now_ms;
    hi = largest;
    for (i = 0; i <= nranges; i++) {
        u64 lo, gap, rlen;
        int j;
        if (i == 0) {
            lo = hi >= first_range ? hi - first_range : 0;
        } else {
            at = q_get_varint(buf, len, at, &gap);
            if (at < 0) return;
            at = q_get_varint(buf, len, at, &rlen);
            if (at < 0) return;
            hi = hi >= gap + 2 ? hi - gap - 2 : 0;
            lo = hi >= rlen ? hi - rlen : 0;
        }
        for (j = 0; j < 48; j++) {
            struct q_sent *se = &sp->sent[j];
            if (se->ack_eliciting && !se->acked &&
                se->pn >= lo && se->pn <= hi) {
                int k;
                se->acked = 1;
                if (se->in_flight) {
                    se->in_flight = 0;
                    if (c->bytes_in_flight >= (u64)se->size)
                        c->bytes_in_flight -=
                            (u64)se->size;
                    else
                        c->bytes_in_flight = 0;
                    acked_bytes += (u64)se->size;
                }
                for (k = 0; k < se->nranges; k++)
                    q_mark_range_acked(c, &se->ranges[k]);
                if (!have_newly || se->pn > largest_newly) {
                    largest_newly = se->pn;
                    have_newly = 1;
                }
            }
        }
        if (hi == 0)
            break;
        hi = lo;
    }
    if (has_ecn) {
        u64 v;
        int k;
        for (k = 0; k < 3; k++) {
            at = q_get_varint(buf, len, at, &v);
            if (at < 0) return;
        }
    }
    if (!sp->have_acked || largest > sp->largest_acked) {
        sp->largest_acked = largest;
        sp->have_acked = 1;
    }
    /* RTT sample from the largest newly acked packet */
    if (have_newly && largest_newly == largest) {
        int j;
        for (j = 0; j < 48; j++) {
            struct q_sent *se = &sp->sent[j];
            if (se->pn == largest && se->acked) {
                u64 ack_delay_ms =
                    (delay << c->peer_tp.ack_delay_exp) /
                    1000;
                u64 sample = c->now_ms >= se->time ?
                    c->now_ms - se->time : 0;
                if (sample > ack_delay_ms &&
                    sample - ack_delay_ms >=
                        (c->have_rtt ? c->min_rtt_ms : 0))
                    sample -= ack_delay_ms;
                if (!c->have_rtt) {
                    c->srtt_ms = sample ? sample : 1;
                    c->rttvar_ms = c->srtt_ms / 2;
                    c->min_rtt_ms = sample;
                    c->have_rtt = 1;
                } else {
                    u64 err = c->srtt_ms > sample ?
                        c->srtt_ms - sample :
                        sample - c->srtt_ms;
                    c->rttvar_ms = (3 * c->rttvar_ms + err) / 4;
                    c->srtt_ms = (7 * c->srtt_ms + sample) / 8;
                    if (sample < c->min_rtt_ms)
                        c->min_rtt_ms = sample;
                }
                if (c->srtt_ms == 0)
                    c->srtt_ms = 1;
                break;
            }
        }
    }
    /* packet-threshold loss detection */
    {
        int j;
        for (j = 0; j < 48; j++) {
            struct q_sent *se = &sp->sent[j];
            if (se->ack_eliciting && !se->acked &&
                !se->lost &&
                largest >= se->pn + 3) {
                q_declare_lost(c, space, se);
                lost_any = 1;
            }
        }
    }
    /* simple congestion window */
    if (lost_any) {
        c->cwnd = c->cwnd / 2;
        if (c->cwnd < 2400)
            c->cwnd = 2400;
    } else if (acked_bytes > 0) {
        if (c->bytes_in_flight >= c->cwnd)
            c->cwnd += acked_bytes;
        else
            c->cwnd += acked_bytes * 1200 /
                       (c->cwnd ? c->cwnd : 1200);
        if (c->cwnd > 1048576)
            c->cwnd = 1048576;
    }
    /* address validation: a Handshake ACK from the
       client validates its address for the server */
    if (c->is_server && space >= 1)
        c->addr_validated = 1;
    if (!c->is_server && space == 1)
        c->handshake_confirmed = 1;
}

static u64 q_pto_ms(struct q_conn *c)
{
    u64 srtt = c->have_rtt ? c->srtt_ms : 333;
    u64 var = c->have_rtt ? c->rttvar_ms : 166;
    u64 pto = srtt + 4 * var +
              (c->peer_tp.max_ack_delay_ms ?
               c->peer_tp.max_ack_delay_ms : 25);
    return pto < 50 ? 50 : pto;
}

/* ---------- pump: build packets from pending state ---------- */

static int q_chunk_needs_send(const u8 *state, int idx)
{
    return state[idx] == 0 || state[idx] == 3;
}

/* Build frames for one packet in c->payload; returns
   frame bytes, fills ranges/ack_eliciting.  budget is
   the payload byte budget for this packet. */
static int q_build_frames(struct q_conn *c, int space,
                          int budget,
                          struct q_sent_range *ranges,
                          int *nranges, int *ack_eliciting)
{
    struct q_space *sp = &c->sp[space];
    u8 *buf = c->payload;
    int at = 0, i;
    *nranges = 0;
    *ack_eliciting = 0;
    if (sp->need_ack) {
        int nat = q_put_ack(c, space, buf, budget, at);
        if (nat > at) {
            at = nat;
            sp->need_ack = 0;
        }
    }
    if (c->state == 4 && space == 2 && !c->close_sent) {
        c->close_sent = 1;
        /* CONNECTION_CLOSE, repeated on tick while
           draining (rate-limited by the caller) */
        at = q_put_varint(buf, budget, at,
                          c->close_is_app ? 0x1d : 0x1c);
        at = q_put_varint(buf, budget, at,
                          (u64)c->close_err);
        if (!c->close_is_app)
            at = q_put_varint(buf, budget, at, 0);
        {
            int rl = q_slen(c->close_reason);
            at = q_put_varint(buf, budget, at, (u64)rl);
            if (at + rl <= budget) {
                q_memcpy(buf + at,
                         (const u8 *)c->close_reason, rl);
                at += rl;
            }
        }
        *ack_eliciting = 1;
        if (*nranges < 8) {
            ranges[*nranges].sid = Q_RANGE_CLOSE;
            ranges[*nranges].off = 0;
            ranges[*nranges].len = 0;
            ranges[*nranges].fin = 0;
            ranges[*nranges].crypto = 0;
            (*nranges)++;
        }
        return at;
    }
    if (space == 2 && c->path_response_out) {
        if (at + 9 <= budget) {
            buf[at++] = 0x1b;
            q_memcpy(buf + at, c->path_response, 8);
            at += 8;
            c->path_response_out = 0;
            *ack_eliciting = 1;
        }
    }
    if (space == 2 && c->path_challenge_out) {
        if (at + 9 <= budget) {
            buf[at++] = 0x1a;
            q_memcpy(buf + at, c->path_challenge, 8);
            at += 8;
            c->path_challenge_out = 0;
            *ack_eliciting = 1;
            c->stats.path_challenges++;
        }
    }
    if (space == 2 && c->is_server &&
        c->handshake_confirmed &&
        c->handshake_done_sent == 0) {
        if (at + 1 <= budget) {
            buf[at++] = 0x1e;
            c->handshake_done_sent = 1;
            *ack_eliciting = 1;
            if (*nranges < 8) {
                ranges[*nranges].sid = Q_RANGE_HSDONE;
                ranges[*nranges].off = 0;
                ranges[*nranges].len = 0;
                ranges[*nranges].fin = 0;
                ranges[*nranges].crypto = 0;
                (*nranges)++;
            }
        }
    }
    if (space == 2 && c->max_data_out) {
        int nat = at;
        nat = q_put_varint(buf, budget, nat, 0x10);
        nat = q_put_varint(buf, budget, nat,
                           c->conn_recv_limit);
        if (nat > at && nat <= budget) {
            at = nat;
            c->max_data_out = 0;
            *ack_eliciting = 1;
        }
    }
    if (space == 2 && c->max_streams_out) {
        int nat = at;
        nat = q_put_varint(buf, budget, nat, 0x12);
        nat = q_put_varint(buf, budget, nat,
                           c->my_tp.max_streams_bidi +
                           c->peer_opened_bidi);
        nat = q_put_varint(buf, budget, nat, 0x13);
        nat = q_put_varint(buf, budget, nat,
                           c->my_tp.max_streams_uni +
                           c->peer_opened_uni);
        if (nat > at && nat <= budget) {
            at = nat;
            c->max_streams_out = 0;
            *ack_eliciting = 1;
        }
    }
    /* CRYPTO chunks */
    {
        int idx;
        for (idx = 0; idx * Q_CHUNK < sp->crypto_tx_len;
             idx++) {
            int off, len, nat;
            if (!q_chunk_needs_send(sp->crypto_tx_state,
                                    idx))
                continue;
            off = idx * Q_CHUNK;
            len = sp->crypto_tx_len - off;
            if (len > Q_CHUNK)
                len = Q_CHUNK;
            nat = at;
            nat = q_put_varint(buf, budget, nat, 0x06);
            nat = q_put_varint(buf, budget, nat, (u64)off);
            nat = q_put_varint(buf, budget, nat, (u64)len);
            if (nat < 0 || nat + len > budget)
                break;
            q_memcpy(buf + nat, sp->crypto_tx + off, len);
            nat += len;
            at = nat;
            if (sp->crypto_tx_state[idx] == 3)
                c->stats.retransmits++;
            sp->crypto_tx_state[idx] = 1;
            sp->crypto_tx_time[idx] = (u32)c->now_ms;
            *ack_eliciting = 1;
            if (*nranges < 8) {
                ranges[*nranges].sid = (u64)space;
                ranges[*nranges].off = (u64)off;
                ranges[*nranges].len = len;
                ranges[*nranges].fin = 0;
                ranges[*nranges].crypto = 1;
                (*nranges)++;
            }
        }
    }
    if (space != 2)
        goto done;
    /* per-stream control + data */
    for (i = 0; i < Q_MAX_STREAMS; i++) {
        struct q_stream *s = &c->streams[i];
        if (!s->used)
            continue;
        if (s->msd_out) {
            int nat = at;
            nat = q_put_varint(buf, budget, nat, 0x11);
            nat = q_put_varint(buf, budget, nat, s->id);
            nat = q_put_varint(buf, budget, nat,
                               s->recv_limit);
            if (nat > at && nat <= budget) {
                at = nat;
                s->msd_out = 0;
                *ack_eliciting = 1;
            }
        }
        if (s->reset_out) {
            int nat = at;
            nat = q_put_varint(buf, budget, nat, 0x04);
            nat = q_put_varint(buf, budget, nat, s->id);
            nat = q_put_varint(buf, budget, nat,
                               H3_ERR_REQUEST_CANCELLED);
            nat = q_put_varint(buf, budget, nat,
                               (u64)s->tx_len);
            if (nat > at && nat <= budget) {
                at = nat;
                s->reset_out = 0;
                *ack_eliciting = 1;
            }
        }
        if (s->stop_out) {
            int nat = at;
            nat = q_put_varint(buf, budget, nat, 0x05);
            nat = q_put_varint(buf, budget, nat, s->id);
            nat = q_put_varint(buf, budget, nat,
                               H3_ERR_REQUEST_CANCELLED);
            if (nat > at && nat <= budget) {
                at = nat;
                s->stop_out = 0;
                *ack_eliciting = 1;
            }
        }
    }
    for (i = 0; i < Q_MAX_STREAMS; i++) {
        struct q_stream *s = &c->streams[i];
        int idx;
        if (!s->used || s->reset_sent)
            continue;
        if (s->is_uni && !s->local_init)
            continue;
        for (idx = 0; idx * Q_CHUNK < s->tx_len ||
             (s->tx_fin && !s->tx_fin_acked &&
              idx * Q_CHUNK <= s->tx_len && idx == 0);
             idx++) {
            int off = idx * Q_CHUNK;
            int len, nat, fin = 0;
            if (off < s->tx_len) {
                if (!q_chunk_needs_send(s->tx_state, idx))
                    continue;
                len = s->tx_len - off;
                if (len > Q_CHUNK)
                    len = Q_CHUNK;
                if ((u64)(off + len) > s->send_limit) {
                    if ((u64)off >= s->send_limit)
                        break;
                    len = (int)(s->send_limit - (u64)off);
                }
                if (c->conn_send_total + (u64)len >
                    c->conn_send_limit &&
                    s->tx_state[idx] == 0) {
                    if (c->conn_send_total >=
                        c->conn_send_limit)
                        break;
                    len = (int)(c->conn_send_limit -
                                c->conn_send_total);
                }
                if (s->tx_fin && off + len == s->tx_len)
                    fin = 1;
            } else {
                /* empty FIN */
                len = 0;
                fin = 1;
                off = s->tx_len;
                s->tx_fin_inflight = 1;
            }
            nat = at;
            nat = q_put_varint(buf, budget, nat,
                               0x08 | 0x04 | 0x02 |
                               (fin ? 0x01 : 0));
            nat = q_put_varint(buf, budget, nat, s->id);
            nat = q_put_varint(buf, budget, nat, (u64)off);
            nat = q_put_varint(buf, budget, nat, (u64)len);
            if (nat < 0 || nat + len > budget)
                goto done;
            q_memcpy(buf + nat, s->tx + off, len);
            nat += len;
            at = nat;
            if (len > 0) {
                if (s->tx_state[idx] == 3)
                    c->stats.retransmits++;
                else if (s->tx_state[idx] == 0)
                    c->conn_send_total += (u64)len;
                s->tx_state[idx] = 1;
                s->tx_time[idx] = (u32)c->now_ms;
            }
            *ack_eliciting = 1;
            if (*nranges < 8) {
                ranges[*nranges].sid = s->id;
                ranges[*nranges].off = (u64)off;
                ranges[*nranges].len = len;
                ranges[*nranges].fin = fin;
                ranges[*nranges].crypto = 0;
                (*nranges)++;
            }
            if (len == 0)
                break;
        }
        /* empty FIN owed when the last data chunk was
           acked before fin was set */
        if (s->tx_fin && !s->tx_fin_acked &&
            !s->tx_fin_inflight && s->tx_len > 0) {
            int last = (s->tx_len - 1) / Q_CHUNK;
            int nat;
            if (s->tx_state[last] == 2) {
                nat = at;
                nat = q_put_varint(buf, budget, nat, 0x0f);
                nat = q_put_varint(buf, budget, nat, s->id);
                nat = q_put_varint(buf, budget, nat,
                                   (u64)s->tx_len);
                nat = q_put_varint(buf, budget, nat, 0);
                if (nat > at && nat <= budget) {
                    at = nat;
                    *ack_eliciting = 1;
                    s->tx_fin_inflight = 1;
                    if (*nranges < 8) {
                        ranges[*nranges].sid = s->id;
                        ranges[*nranges].off =
                            (u64)s->tx_len;
                        ranges[*nranges].len = 0;
                        ranges[*nranges].fin = 1;
                        ranges[*nranges].crypto = 0;
                        (*nranges)++;
                    }
                }
            }
        }
    }
done:
    if (c->ping_out[space] && at + 1 <= budget) {
        buf[at++] = 0x01;
        c->ping_out[space] = 0;
        *ack_eliciting = 1;
    }
    return at;
}

static int q_space_has_work(struct q_conn *c, int space)
{
    struct q_space *sp = &c->sp[space];
    int i;
    if (sp->need_ack || c->ping_out[space])
        return 1;
    for (i = 0; i * Q_CHUNK < sp->crypto_tx_len; i++)
        if (q_chunk_needs_send(sp->crypto_tx_state, i))
            return 1;
    if (space != 2)
        return 0;
    if ((c->state == 4 && !c->close_sent) ||
        c->path_response_out ||
        c->path_challenge_out || c->max_data_out ||
        c->max_streams_out)
        return 1;
    if (c->is_server && c->handshake_confirmed &&
        c->handshake_done_sent == 0)
        return 1;
    for (i = 0; i < Q_MAX_STREAMS; i++) {
        struct q_stream *s = &c->streams[i];
        int idx;
        if (!s->used)
            continue;
        if (s->msd_out || s->reset_out || s->stop_out)
            return 1;
        if (s->reset_sent)
            continue;
        if (s->is_uni && !s->local_init)
            continue;
        for (idx = 0; idx * Q_CHUNK < s->tx_len; idx++)
            if (q_chunk_needs_send(s->tx_state, idx) &&
                (u64)(idx * Q_CHUNK) < s->send_limit)
                return 1;
        if (s->tx_fin && !s->tx_fin_acked &&
            !s->tx_fin_inflight && s->tx_len == 0)
            return 1;
        if (s->tx_fin && !s->tx_fin_acked &&
            !s->tx_fin_inflight && s->tx_len > 0) {
            /* fin rides the last chunk; if that chunk
               was acked without fin (sent before fin was
               set), an empty fin frame is owed */
            int last = (s->tx_len - 1) / Q_CHUNK;
            if (s->tx_state[last] == 2)
                return 1;
        }
    }
    return 0;
}

static void q_pump(struct q_conn *c)
{
    int space, guard = 0;
    if (c->state == 3)
        return;
    if (c->dgram_len > 0 && q_flush(c) != 0)
        return; /* held by anti-amplification */
    for (space = 0; space < 3; space++) {
        struct q_keys *k = space < 2 ? &c->sp[space].tx :
                           &c->app_tx[c->tx_phase];
        if (!k->valid)
            continue;
        while (q_space_has_work(c, space) && guard++ < 64) {
            struct q_sent_range ranges[8];
            int nranges, ack_eliciting, flen, pad_to = 0;
            if (space == 2 && c->bytes_in_flight >=
                c->cwnd && c->state == 2 &&
                !c->sp[2].need_ack)
                break;
            flen = q_build_frames(c, space, 1150, ranges,
                                  &nranges, &ack_eliciting);
            if (flen == 0)
                break;
            if (!c->is_server && space == 0)
                pad_to = 1200;
            if (q_send_packet(c, space, flen, ranges,
                              nranges, ack_eliciting,
                              pad_to) < 0) {
                /* datagram full or held: flush and stop;
                   chunk states were already marked in
                   flight, so a dropped packet here would
                   strand data - flush must succeed for
                   the common path; on failure requeue by
                   declaring the just-built ranges lost */
                int i;
                for (i = 0; i < nranges; i++) {
                    struct q_sent fake;
                    q_memset((u8 *)&fake, 0, sizeof fake);
                    fake.ack_eliciting = 1;
                    fake.nranges = 1;
                    fake.ranges[0] = ranges[i];
                    q_declare_lost(c, space, &fake);
                }
                break;
            }
            if (space == 2) {
                /* short-header packets carry no length:
                   one per datagram, flushed at once */
                if (q_flush(c) != 0)
                    return;
            } else if (c->dgram_len > 1100) {
                if (q_flush(c) != 0)
                    return;
            }
        }
    }
    q_flush(c);
}

/* ---------- frame receive ---------- */

static void q_fail(struct q_conn *c, int err, int is_app,
                   const char *reason)
{
    int i;
    if (c->state == 4 || c->state == 3)
        return;
    c->close_err = err;
    c->close_is_app = is_app;
    for (i = 0; i < 63 && reason && reason[i]; i++)
        c->close_reason[i] = reason[i];
    c->close_reason[i] = 0;
    c->state = 4;
    q_pump(c);
    if (c->cfg->on_event)
        c->cfg->on_event(c->cfg->io, c, Q_EV_CLOSED,
                         (u64)err);
}

static void q_stream_data_in(struct q_conn *c, u64 sid,
                             u64 off, const u8 *data,
                             int len, int fin)
{
    struct q_stream *s;
    int peer_init = ((sid & 1) != 0) != (c->is_server != 0);
    int i;
    if (peer_init) {
        u64 idx = sid >> 2;
        if (sid & 2) {
            if (idx >= c->my_tp.max_streams_uni +
                       c->peer_opened_uni) {
                q_fail(c, Q_ERR_STREAM_LIMIT, 0,
                       "stream limit");
                return;
            }
        } else {
            if (idx >= c->my_tp.max_streams_bidi +
                       c->peer_opened_bidi) {
                q_fail(c, Q_ERR_STREAM_LIMIT, 0,
                       "stream limit");
                return;
            }
        }
    }
    s = q_stream_get(c, sid, 1);
    if (!s) {
        q_fail(c, Q_ERR_INTERNAL, 0, "stream slots");
        return;
    }
    if (s->is_uni && s->local_init) {
        q_fail(c, Q_ERR_STREAM_STATE, 0, "uni recv");
        return;
    }
    if (off + (u64)len > s->recv_limit) {
        q_fail(c, Q_ERR_FLOW_CONTROL, 0, "stream flow");
        return;
    }
    if (fin) {
        if (s->rx_fin && s->rx_fin_off != off + (u64)len) {
            q_fail(c, Q_ERR_FINAL_SIZE, 0, "final size");
            return;
        }
        s->rx_fin = 1;
        s->rx_fin_off = off + (u64)len;
    }
    if (off + (u64)len > Q_STREAM_BUF) {
        /* beyond the stated buffer cap: reset the
           stream, keep the connection (profile cap) */
        s->h3_err = H3_ERR_EXCESSIVE_LOAD;
        s->stop_out = 1;
        if (!s->h3_done) {
            s->h3_done = 1;
            q_h3_stream_fin(c, s);
        }
        return;
    }
    for (i = 0; i < len; i++) {
        u64 p = off + (u64)i;
        if (!(s->rx_have[p >> 3] & (1 << (p & 7)))) {
            s->rx_have[p >> 3] |= (u8)(1 << (p & 7));
            s->rx[p] = data[i];
            c->conn_recv_total++;
            if (c->conn_recv_total > c->conn_recv_limit) {
                q_fail(c, Q_ERR_FLOW_CONTROL, 0,
                       "conn flow");
                return;
            }
        }
    }
    if (off + (u64)len > (u64)s->rx_max)
        s->rx_max = (int)(off + (u64)len);
    while (s->rx_contig < Q_STREAM_BUF &&
           (s->rx_have[s->rx_contig >> 3] &
            (1 << (s->rx_contig & 7))))
        s->rx_contig++;
    q_h3_stream_data(c, s);
    if (s->rx_fin && s->rx_contig >= (int)s->rx_fin_off &&
        !s->h3_done) {
        s->h3_done = 1;
        q_h3_stream_fin(c, s);
    }
    /* flow-control replenishment */
    if (s->recv_limit - (u64)s->rx_delivered <
        (u64)(Q_STREAM_BUF / 2) &&
        s->rx_delivered > 0) {
        s->recv_limit = (u64)s->rx_delivered +
                        Q_STREAM_BUF;
        s->msd_out = 1;
    }
    if (c->conn_recv_limit - c->conn_recv_consumed <
        131072 && c->conn_recv_consumed > 0) {
        c->conn_recv_limit = c->conn_recv_consumed +
                             262144;
        c->max_data_out = 1;
    }
}

static void q_crypto_data_in(struct q_conn *c, int space,
                             u64 off, const u8 *data,
                             int len)
{
    struct q_space *sp = &c->sp[space];
    int i;
    if (off + (u64)len > Q_CRYPTO_BUF) {
        q_fail(c, Q_ERR_CRYPTO_BASE + 80, 0, "crypto size");
        return;
    }
    for (i = 0; i < len; i++) {
        u64 p = off + (u64)i;
        if (!(sp->crypto_rx_have[p >> 3] & (1 << (p & 7)))) {
            sp->crypto_rx_have[p >> 3] |=
                (u8)(1 << (p & 7));
            sp->crypto_rx[p] = data[i];
        }
    }
    if (off + (u64)len > (u64)sp->crypto_rx_max)
        sp->crypto_rx_max = (int)(off + (u64)len);
    while (sp->crypto_rx_contig < Q_CRYPTO_BUF &&
           (sp->crypto_rx_have[sp->crypto_rx_contig >> 3] &
            (1 << (sp->crypto_rx_contig & 7))))
        sp->crypto_rx_contig++;
    if (q_tls_process(c, space) != 0)
        q_fail(c, Q_ERR_CRYPTO_BASE + 40, 0,
               "tls handshake");
}

static void q_frames_in(struct q_conn *c, int space,
                        const u8 *buf, int len)
{
    int at = 0, ack_eliciting = 0;
    while (at < len) {
        u64 type;
        int nat = q_get_varint(buf, len, at, &type);
        if (nat < 0)
            break;
        at = nat;
        if (type == 0x00) {
            continue;
        } else if (type == 0x01) {
            ack_eliciting = 1;
        } else if (type == 0x02 || type == 0x03) {
            /* ACK: q_on_ack parses from at; it needs
               the remaining length to walk ranges, so
               hand it the whole tail and then skip by
               re-walking the same fields here */
            int save = at;
            u64 v, nr, k;
            q_on_ack(c, space, buf, len, at, type == 0x03);
            at = q_get_varint(buf, len, at, &v);
            at = q_get_varint(buf, len, at, &v);
            at = q_get_varint(buf, len, at, &nr);
            at = q_get_varint(buf, len, at, &v);
            for (k = 0; k < nr; k++) {
                at = q_get_varint(buf, len, at, &v);
                at = q_get_varint(buf, len, at, &v);
            }
            if (type == 0x03) {
                for (k = 0; k < 3; k++)
                    at = q_get_varint(buf, len, at, &v);
            }
            if (at < 0) {
                at = save;
                break;
            }
        } else if (type == 0x04) {
            u64 sid, err, final_size;
            struct q_stream *s;
            at = q_get_varint(buf, len, at, &sid);
            at = q_get_varint(buf, len, at, &err);
            at = q_get_varint(buf, len, at, &final_size);
            if (at < 0) break;
            ack_eliciting = 1;
            s = q_stream_get(c, sid, 1);
            if (s && !s->h3_done) {
                s->reset_recv = 1;
                s->h3_err = (int)err;
                s->h3_done = 1;
                q_h3_stream_fin(c, s);
            }
        } else if (type == 0x05) {
            u64 sid, err;
            struct q_stream *s;
            at = q_get_varint(buf, len, at, &sid);
            at = q_get_varint(buf, len, at, &err);
            if (at < 0) break;
            ack_eliciting = 1;
            s = q_stream_find(c, sid);
            if (s && !s->reset_sent) {
                s->reset_sent = 1;
                s->reset_out = 1;
            }
        } else if (type == 0x06) {
            u64 off, clen;
            at = q_get_varint(buf, len, at, &off);
            at = q_get_varint(buf, len, at, &clen);
            if (at < 0 || at + (int)clen > len) break;
            ack_eliciting = 1;
            q_crypto_data_in(c, space, off, buf + at,
                             (int)clen);
            at += (int)clen;
        } else if (type == 0x07) {
            u64 tlen;
            at = q_get_varint(buf, len, at, &tlen);
            if (at < 0 || at + (int)tlen > len) break;
            at += (int)tlen; /* NEW_TOKEN: stored nowhere,
                                unused in this profile */
            ack_eliciting = 1;
        } else if (type >= 0x08 && type <= 0x0f) {
            u64 sid, off = 0, slen;
            int fin = (type & 0x01) != 0;
            at = q_get_varint(buf, len, at, &sid);
            if (at < 0) break;
            if (type & 0x04) {
                at = q_get_varint(buf, len, at, &off);
                if (at < 0) break;
            }
            if (type & 0x02) {
                at = q_get_varint(buf, len, at, &slen);
                if (at < 0) break;
            } else {
                slen = (u64)(len - at);
            }
            if (at + (int)slen > len) break;
            ack_eliciting = 1;
            if (space == 2)
                q_stream_data_in(c, sid, off, buf + at,
                                 (int)slen, fin);
            at += (int)slen;
        } else if (type == 0x10) {
            u64 v;
            at = q_get_varint(buf, len, at, &v);
            if (at < 0) break;
            if (v > c->conn_send_limit)
                c->conn_send_limit = v;
            ack_eliciting = 1;
        } else if (type == 0x11) {
            u64 sid, v;
            struct q_stream *s;
            at = q_get_varint(buf, len, at, &sid);
            at = q_get_varint(buf, len, at, &v);
            if (at < 0) break;
            s = q_stream_find(c, sid);
            if (s && v > s->send_limit)
                s->send_limit = v;
            ack_eliciting = 1;
        } else if (type == 0x12 || type == 0x13) {
            u64 v;
            at = q_get_varint(buf, len, at, &v);
            if (at < 0) break;
            if (type == 0x12)
                c->peer_tp.max_streams_bidi = v;
            else
                c->peer_tp.max_streams_uni = v;
            ack_eliciting = 1;
        } else if (type >= 0x14 && type <= 0x17) {
            u64 v;
            at = q_get_varint(buf, len, at, &v);
            if (at < 0) break;
            if (type == 0x15) {
                at = q_get_varint(buf, len, at, &v);
                if (at < 0) break;
            }
            ack_eliciting = 1; /* BLOCKED family: noted */
        } else if (type == 0x18) {
            u64 seq, retire, cidlen;
            at = q_get_varint(buf, len, at, &seq);
            at = q_get_varint(buf, len, at, &retire);
            if (at < 0 || at >= len) break;
            cidlen = buf[at++];
            if (at + (int)cidlen + 16 > len) break;
            at += (int)cidlen + 16;
            ack_eliciting = 1; /* NEW_CONNECTION_ID: stored
                                  nowhere; no rotation */
        } else if (type == 0x19) {
            u64 seq;
            at = q_get_varint(buf, len, at, &seq);
            if (at < 0) break;
            ack_eliciting = 1;
        } else if (type == 0x1a) {
            if (at + 8 > len) break;
            q_memcpy(c->path_response, buf + at, 8);
            c->path_response_out = 1;
            at += 8;
            ack_eliciting = 1;
        } else if (type == 0x1b) {
            if (at + 8 > len) break;
            if (c->path_challenge_out == 0 &&
                q_memeq(buf + at, c->path_challenge, 8)) {
                c->addr_validated = 1;
                if (c->cfg->on_event)
                    c->cfg->on_event(c->cfg->io, c,
                                     Q_EV_PATH_VALIDATED,
                                     0);
            }
            at += 8;
            ack_eliciting = 1;
        } else if (type == 0x1c || type == 0x1d) {
            u64 err, rlen;
            at = q_get_varint(buf, len, at, &err);
            if (at < 0) break;
            if (type == 0x1c) {
                u64 ft;
                at = q_get_varint(buf, len, at, &ft);
                if (at < 0) break;
            }
            at = q_get_varint(buf, len, at, &rlen);
            if (at < 0 || at + (int)rlen > len) break;
            at += (int)rlen;
            c->peer_close_err = (int)err;
            if (c->state != 4 && c->state != 3) {
                c->state = 4;
                if (c->cfg->on_event)
                    c->cfg->on_event(c->cfg->io, c,
                                     Q_EV_CLOSED, err);
            }
            return;
        } else if (type == 0x1e) {
            ack_eliciting = 1;
            if (!c->is_server) {
                c->handshake_confirmed = 1;
                if (c->cfg->on_event)
                    c->cfg->on_event(c->cfg->io, c,
                                     Q_EV_HANDSHAKE_DONE, 0);
            }
        } else if (type == 0x30 || type == 0x31) {
            u64 qsid, dlen;
            at = q_get_varint(buf, len, at, &qsid);
            if (at < 0) break;
            if (type == 0x31) {
                at = q_get_varint(buf, len, at, &dlen);
                if (at < 0) break;
            } else {
                dlen = (u64)(len - at);
            }
            if (at + (int)dlen > len) break;
            ack_eliciting = 1;
            if (c->cfg->on_wt_datagram)
                c->cfg->on_wt_datagram(c->cfg->io, c,
                                       qsid * 4, buf + at,
                                       (int)dlen);
            at += (int)dlen;
        } else {
            q_fail(c, Q_ERR_FRAME_ENCODING, 0,
                   "unknown frame");
            return;
        }
    }
    if (ack_eliciting)
        c->sp[space].need_ack = 1;
}

/* ---------- packet receive ---------- */

static const u8 Q_RETRY_KEY[16] = {
    0xbe, 0x0c, 0x69, 0x0b, 0x9f, 0x66, 0x57, 0x5a,
    0x1d, 0x76, 0x6b, 0x54, 0xe3, 0x68, 0xc8, 0x4e
};
static const u8 Q_RETRY_NONCE[12] = {
    0x46, 0x15, 0x99, 0xd3, 0x5d, 0x63, 0x2b, 0xf2,
    0x23, 0x98, 0x25, 0xbb
};

/* Retry integrity tag (RFC 9001 5.8): AEAD over the
   pseudo-packet ODCID-len || ODCID || Retry packet
   without its last 16 bytes */
static void q_retry_tag(const u8 *odcid, int odcid_len,
                        const u8 *pkt, int pkt_len_no_tag,
                        u8 tag[16])
{
    tls_gcm_ctx g;
    u8 aad[64];
    int at = 0;
    tls_gcm_init(&g, Q_RETRY_KEY, 16);
    aad[at++] = (u8)odcid_len;
    q_memcpy(aad + at, odcid, odcid_len);
    at += odcid_len;
    q_memcpy(aad + at, pkt, pkt_len_no_tag);
    at += pkt_len_no_tag;
    tls_gcm_crypt(&g, Q_RETRY_NONCE, aad, at, aad, 0, aad,
                  tag, 1);
}

static void q_send_retry(struct q_conn *c, const u8 *peer_scid,
                         int peer_scid_len,
                         const u8 *odcid, int odcid_len)
{
    u8 pkt[128], tag[16], token[32];
    int at = 0, token_len = 0, i;
    /* token: magic + original DCID (validated on the
       follow-up Initial; loopback profile, stated) */
    {
        static const char magic[8] = {'A', 'P', 'O', 'S',
                                      'R', 'T', 'R', 'Y'};
        for (i = 0; i < 8; i++)
            token[token_len++] = (u8)magic[i];
        q_memcpy(token + token_len, odcid, odcid_len);
        token_len += odcid_len;
    }
    pkt[at++] = 0xf0;
    pkt[at++] = 0;
    pkt[at++] = 0;
    pkt[at++] = 0;
    pkt[at++] = 1;
    pkt[at++] = (u8)peer_scid_len;
    q_memcpy(pkt + at, peer_scid, peer_scid_len);
    at += peer_scid_len;
    pkt[at++] = (u8)c->scid_len;
    q_memcpy(pkt + at, c->scid, c->scid_len);
    at += c->scid_len;
    q_memcpy(pkt + at, token, token_len);
    at += token_len;
    q_retry_tag(odcid, odcid_len, pkt, at, tag);
    q_memcpy(pkt + at, tag, 16);
    at += 16;
    c->cfg->send_dgram(c->cfg->io, pkt, at);
    c->bytes_sent_total += (u64)at;
    c->stats.dgrams_tx++;
}

static void q_derive_initial(struct q_conn *c,
                             const u8 *dcid, int dcid_len)
{
    u8 cs[32], ss[32];
    q_initial_secrets(dcid, dcid_len, cs, ss);
    if (c->is_server) {
        q_derive_keys(&c->sp[0].tx, ss);
        q_derive_keys(&c->sp[0].rx, cs);
    } else {
        q_derive_keys(&c->sp[0].tx, cs);
        q_derive_keys(&c->sp[0].rx, ss);
    }
}

/* try one key set on a pristine copy of the packet;
   returns payload length or -1, sets *pn_out and
   leaves the unprotected packet in pkt */
static int q_try_open(struct q_conn *c, int space,
                      struct q_keys *k, u8 *pkt,
                      int pkt_len, int pn_off,
                      int is_long, u64 *pn_out)
{
    u8 mask[16], sample[16], saved[4];
    int i, pn_len, hdr_len, payload_len;
    u64 truncated = 0, pn;
    if (!k->valid || pn_off + 4 + 16 > pkt_len)
        return -1;
    for (i = 0; i < 16; i++)
        sample[i] = pkt[pn_off + 4 + i];
    tls_aes_encrypt(&k->hp, sample, mask);
    for (i = 0; i < 4; i++)
        saved[i] = pkt[pn_off + i];
    pkt[0] ^= (u8)(mask[0] & (is_long ? 0x0f : 0x1f));
    pn_len = (pkt[0] & 0x03) + 1;
    for (i = 0; i < pn_len; i++) {
        pkt[pn_off + i] = (u8)(saved[i] ^ mask[1 + i]);
        truncated = (truncated << 8) | pkt[pn_off + i];
    }
    pn = q_pn_reconstruct(
        c->sp[space].have_recv ?
            c->sp[space].largest_recv : 0,
        truncated, pn_len);
    hdr_len = pn_off + pn_len;
    payload_len = q_unprotect_payload(k, pkt, hdr_len, pn,
                                      pkt_len);
    if (payload_len < 0)
        return -1;
    *pn_out = pn;
    return payload_len;
}

/* unprotect one packet; for 1-RTT the key phase bit
   is itself header-protected, so try the current
   phase first and then the next (key update) */
static int q_open_packet(struct q_conn *c, int space,
                         u8 *pkt, int pkt_len, int pn_off,
                         int is_long, int phase_hint,
                         u64 *pn_out)
{
    u8 orig[Q_DGRAM_CAP];
    int payload_len;
    (void)phase_hint;
    if (space < 2) {
        return q_try_open(c, space, &c->sp[space].rx, pkt,
                          pkt_len, pn_off, is_long, pn_out);
    }
    q_memcpy(orig, pkt, pkt_len);
    payload_len = q_try_open(c, space,
                             &c->app_rx[c->rx_phase], pkt,
                             pkt_len, pn_off, is_long,
                             pn_out);
    if (payload_len >= 0)
        return payload_len;
    /* next phase: derive if needed, retry on the
       pristine copy */
    if (!c->app_rx[c->rx_phase ^ 1].valid) {
        u8 next_secret[32];
        tls13_expand_label(4, c->app_rx[c->rx_phase].secret,
                           "quic ku", 0, 0, next_secret, 32);
        q_derive_keys(&c->app_rx[c->rx_phase ^ 1],
                      next_secret);
    }
    q_memcpy(pkt, orig, pkt_len);
    payload_len = q_try_open(c, space,
                             &c->app_rx[c->rx_phase ^ 1],
                             pkt, pkt_len, pn_off, is_long,
                             pn_out);
    if (payload_len >= 0) {
        c->rx_phase ^= 1;
        c->stats.key_updates++;
        if (c->cfg->on_event)
            c->cfg->on_event(c->cfg->io, c,
                             Q_EV_KEY_UPDATE, 0);
    }
    return payload_len;
}

static void q_feed_datagram(struct q_conn *c,
                            const u8 *buf, int len,
                            u64 now_ms)
{
    int at = 0;
    c->now_ms = now_ms;
    c->last_recv_ms = now_ms;
    c->bytes_recv_total += (u64)len;
    c->stats.dgrams_rx++;
    while (at < len) {
        u8 pkt[Q_DGRAM_CAP];
        int avail = len - at;
        if (avail > Q_DGRAM_CAP)
            avail = Q_DGRAM_CAP;
        q_memcpy(pkt, buf + at, avail);
        if (pkt[0] & 0x80) {
            u32 version;
            int type, dcid_len, scid_len, p;
            const u8 *dcid, *scid;
            if (avail < 7)
                return;
            version = ((u32)pkt[1] << 24) |
                      ((u32)pkt[2] << 16) |
                      ((u32)pkt[3] << 8) | pkt[4];
            type = (pkt[0] >> 4) & 0x03;
            dcid_len = pkt[5];
            if (6 + dcid_len + 1 > avail)
                return;
            dcid = pkt + 6;
            p = 6 + dcid_len;
            scid_len = pkt[p++];
            if (p + scid_len > avail)
                return;
            scid = pkt + p;
            p += scid_len;
            if (version == 0) {
                /* Version Negotiation */
                if (!c->is_server && c->state == 1) {
                    c->vn_seen = 1;
                    c->stats.vn_rx++;
                    if (c->cfg->on_event)
                        c->cfg->on_event(c->cfg->io, c,
                                         Q_EV_VERSION_NEG,
                                         0);
                    q_fail(c, Q_ERR_PROTOCOL, 0,
                           "version negotiation");
                }
                return;
            }
            if (version != 1) {
                /* answer with Version Negotiation when
                   we are a fresh server */
                if (c->is_server && c->state == 1 &&
                    !c->peer_cid_len) {
                    u8 vn[64];
                    int vat = 0;
                    vn[vat++] = 0x80;
                    vn[vat++] = 0;
                    vn[vat++] = 0;
                    vn[vat++] = 0;
                    vn[vat++] = 0;
                    vn[vat++] = (u8)scid_len;
                    q_memcpy(vn + vat, scid, scid_len);
                    vat += scid_len;
                    vn[vat++] = (u8)dcid_len;
                    q_memcpy(vn + vat, dcid, dcid_len);
                    vat += dcid_len;
                    vn[vat++] = 0;
                    vn[vat++] = 0;
                    vn[vat++] = 0;
                    vn[vat++] = 1;
                    c->cfg->send_dgram(c->cfg->io, vn, vat);
                }
                return;
            }
            if (type == 3) {
                /* Retry */
                u8 tag[16];
                int token_len;
                if (c->is_server || c->retry_done ||
                    c->state != 1)
                    return;
                if (avail < p + 16)
                    return;
                q_retry_tag(c->odcid, c->odcid_len, pkt,
                            avail - 16, tag);
                if (!q_memeq(tag, pkt + avail - 16, 16))
                    return;
                token_len = avail - 16 - p;
                if (token_len <= 0 || token_len > 64)
                    return;
                q_memcpy(c->retry_token, pkt + p, token_len);
                c->retry_token_len = token_len;
                q_memcpy(c->retry_scid, scid, scid_len);
                c->retry_scid_len = scid_len;
                q_memcpy(c->dcid, scid, scid_len);
                c->dcid_len = scid_len;
                c->retry_done = 1;
                c->stats.retry_rx++;
                /* restart Initial space with new keys;
                   CRYPTO bytes are retransmitted */
                q_derive_initial(c, c->dcid, c->dcid_len);
                q_memset(c->sp[0].crypto_tx_state, 0,
                         sizeof c->sp[0].crypto_tx_state);
                q_memset((u8 *)c->sp[0].sent, 0,
                         sizeof c->sp[0].sent);
                if (c->cfg->on_event)
                    c->cfg->on_event(c->cfg->io, c,
                                     Q_EV_RETRY, 0);
                q_pump(c);
                return;
            }
            if (type == 1)
                return; /* 0-RTT: not in profile */
            {
                int space = type == 0 ? 0 : 1;
                u64 plen;
                int pn_off, pkt_len, payload_len;
                u64 pn;
                if (space == 0) {
                    u64 token_len;
                    int nat = q_get_varint(pkt, avail, p,
                                           &token_len);
                    if (nat < 0 ||
                        nat + (int)token_len > avail)
                        return;
                    if (c->is_server &&
                        c->peer_cid_len == 0) {
                        /* first Initial */
                        if (c->cfg->send_retry &&
                            token_len == 0) {
                            q_send_retry(c, scid, scid_len,
                                         dcid, dcid_len);
                            return;
                        }
                        q_memcpy(c->peer_cid, scid,
                                 scid_len);
                        c->peer_cid_len = scid_len;
                        q_memcpy(c->dcid, scid, scid_len);
                        c->dcid_len = scid_len;
                        if (token_len > 0) {
                            static const char magic[8] = {
                                'A', 'P', 'O', 'S',
                                'R', 'T', 'R', 'Y'};
                            if (token_len < 8 ||
                                !q_memeq(pkt + nat,
                                         (const u8 *)magic,
                                         8))
                                return;
                            q_memcpy(c->odcid, pkt + nat + 8,
                                     (int)token_len - 8);
                            c->odcid_len =
                                (int)token_len - 8;
                            c->retry_done = 1;
                            c->addr_validated = 1;
                        } else {
                            q_memcpy(c->odcid, dcid,
                                     dcid_len);
                            c->odcid_len = dcid_len;
                        }
                        q_derive_initial(c, dcid, dcid_len);
                    } else if (!c->is_server &&
                               c->peer_cid_len == 0) {
                        q_memcpy(c->peer_cid, scid,
                                 scid_len);
                        c->peer_cid_len = scid_len;
                        q_memcpy(c->dcid, scid, scid_len);
                        c->dcid_len = scid_len;
                    }
                    p = nat + (int)token_len;
                }
                {
                    int nat = q_get_varint(pkt, avail, p,
                                           &plen);
                    if (nat < 0)
                        return;
                    pn_off = nat;
                    pkt_len = pn_off + (int)plen;
                    if (pkt_len > avail)
                        return;
                }
                payload_len = q_open_packet(
                    c, space, pkt, pkt_len, pn_off, 1, 0,
                    &pn);
                if (payload_len < 0)
                    return;
                c->stats.packets_rx++;
                if (!q_pn_seen(&c->sp[space], pn)) {
                    q_record_recv(&c->sp[space], pn,
                                  now_ms);
                    q_frames_in(c, space,
                                pkt + pn_off +
                                    ((pkt[0] & 0x03) + 1),
                                payload_len);
                } else {
                    c->sp[space].need_ack = 1;
                }
                at += pkt_len;
            }
        } else {
            /* short header */
            int pn_off = 1 + c->scid_len;
            int phase = (pkt[0] >> 2) & 1;
            int payload_len;
            u64 pn;
            if (avail < pn_off + 20)
                return;
            if (!q_memeq(pkt + 1, c->scid, c->scid_len))
                return;
            payload_len = q_open_packet(c, 2, pkt, avail,
                                        pn_off, 0, phase,
                                        &pn);
            if (payload_len < 0)
                return;
            c->stats.packets_rx++;
            if (!q_pn_seen(&c->sp[2], pn)) {
                q_record_recv(&c->sp[2], pn, now_ms);
                q_frames_in(c, 2,
                            pkt + pn_off +
                                ((pkt[0] & 0x03) + 1),
                            payload_len);
            } else {
                c->sp[2].need_ack = 1;
            }
            at = len;
        }
    }
    q_pump(c);
}

/* ---------- connection lifecycle ---------- */

static void q_conn_init(struct q_conn *c,
                        const struct q_cfg *cfg)
{
    q_memset((u8 *)c, 0, sizeof *c);
    c->cfg = cfg;
    c->is_server = cfg->is_server;
    c->state = 1;
    c->cwnd = 12000;
    c->my_tp.idle_timeout_ms = 30000;
    c->my_tp.max_udp_payload = Q_DGRAM_CAP;
    c->my_tp.max_data = 262144;
    c->my_tp.max_stream_data_bidi_local = Q_STREAM_BUF;
    c->my_tp.max_stream_data_bidi_remote = Q_STREAM_BUF;
    c->my_tp.max_stream_data_uni = Q_STREAM_BUF;
    c->my_tp.max_streams_bidi = 8;
    c->my_tp.max_streams_uni = 8;
    c->my_tp.ack_delay_exp = 3;
    c->my_tp.max_ack_delay_ms = 25;
    c->my_tp.max_datagram = 1200;
    c->conn_recv_limit = c->my_tp.max_data;
    c->scid_len = 8;
    cfg->rand_bytes(cfg->rng_ctx, c->scid, 8);
    c->next_bidi = c->is_server ? 1 : 0;
    c->next_uni = c->is_server ? 3 : 2;
    c->control_sid = c->qenc_sid = c->qdec_sid = (u64)-1;
    tls_sha256_init(&c->transcript);
    if (!c->is_server) {
        c->dcid_len = 8;
        cfg->rand_bytes(cfg->rng_ctx, c->dcid, 8);
        q_memcpy(c->odcid, c->dcid, 8);
        c->odcid_len = 8;
        q_derive_initial(c, c->dcid, c->dcid_len);
        q_send_client_hello(c);
    }
}

static void q_close(struct q_conn *c, int err,
                    const char *reason)
{
    q_fail(c, err, 1, reason);
}

static void q_tick(struct q_conn *c, u64 now_ms)
{
    int space, j;
    c->now_ms = now_ms;
    if (c->state == 3)
        return;
    /* idle timeout */
    if (c->state == 2 && c->last_recv_ms != 0) {
        u64 idle = c->my_tp.idle_timeout_ms;
        if (c->peer_tp.idle_timeout_ms &&
            c->peer_tp.idle_timeout_ms < idle)
            idle = c->peer_tp.idle_timeout_ms;
        if (idle && now_ms - c->last_recv_ms > idle) {
            c->state = 3;
            if (c->cfg->on_event)
                c->cfg->on_event(c->cfg->io, c,
                                 Q_EV_CLOSED, 0);
            return;
        }
    }
    if (c->state == 4 && c->close_sent &&
        now_ms - c->last_send_ms > q_pto_ms(c))
        c->close_sent = 0;
    /* PTO: declare stale unacked packets lost and probe */
    for (space = 0; space < 3; space++) {
        struct q_space *sp = &c->sp[space];
        u64 oldest = 0;
        int have = 0;
        for (j = 0; j < 48; j++) {
            struct q_sent *se = &sp->sent[j];
            if (se->ack_eliciting && !se->acked &&
                !se->lost) {
                if (!have || se->time < oldest)
                    oldest = se->time;
                have = 1;
            }
        }
        if (have && now_ms - oldest > q_pto_ms(c)) {
            int lost_any = 0;
            for (j = 0; j < 48; j++) {
                struct q_sent *se = &sp->sent[j];
                if (se->ack_eliciting && !se->acked &&
                    !se->lost &&
                    now_ms - se->time > q_pto_ms(c)) {
                    q_declare_lost(c, space, se);
                    lost_any = 1;
                }
            }
            if (lost_any) {
                c->cwnd = c->cwnd / 2;
                if (c->cwnd < 2400)
                    c->cwnd = 2400;
                c->ping_out[space] = 1;
                /* sent-record ring may have overwritten
                   the record for a chunk still marked
                   in flight; on PTO every in-flight
                   chunk in this space is retransmitted
                   (peer dedups) so nothing can strand */
                {
                    int idx, si;
                    struct q_space *sp2 = &c->sp[space];
                    for (idx = 0;
                         idx < Q_CRYPTO_BUF / Q_CHUNK;
                         idx++)
                        if (sp2->crypto_tx_state[idx] == 1)
                            sp2->crypto_tx_state[idx] = 3;
                    if (space == 2) {
                        for (si = 0; si < Q_MAX_STREAMS;
                             si++) {
                            struct q_stream *st =
                                &c->streams[si];
                            if (!st->used)
                                continue;
                            for (idx = 0;
                                 idx < Q_STREAM_BUF /
                                           Q_CHUNK;
                                 idx++)
                                if (st->tx_state[idx] == 1)
                                    st->tx_state[idx] = 3;
                            st->tx_fin_inflight = 0;
                        }
                    }
                }
            }
        }
    }
    /* stranded in-flight chunks whose sent records were
       overwritten by the ring: age-based rescan */
    if (c->state == 2) {
        int si, idx;
        u64 pto = q_pto_ms(c);
        for (si = 0; si < Q_MAX_STREAMS; si++) {
            struct q_stream *st = &c->streams[si];
            if (!st->used)
                continue;
            for (idx = 0; idx < Q_STREAM_BUF / Q_CHUNK;
                 idx++)
                if (st->tx_state[idx] == 1 &&
                    now_ms - st->tx_time[idx] > pto)
                    st->tx_state[idx] = 3;
        }
        for (si = 0; si < 3; si++) {
            struct q_space *sp2 = &c->sp[si];
            for (idx = 0; idx < Q_CRYPTO_BUF / Q_CHUNK;
                 idx++)
                if (sp2->crypto_tx_state[idx] == 1 &&
                    now_ms - sp2->crypto_tx_time[idx] > pto)
                    sp2->crypto_tx_state[idx] = 3;
        }
    }
    q_pump(c);
}

/* client-initiated key update */
static void q_key_update(struct q_conn *c)
{
    u8 next_secret[32];
    if (!c->app_tx[c->tx_phase].valid)
        return;
    tls13_expand_label(4, c->app_tx[c->tx_phase].secret,
                       "quic ku", 0, 0, next_secret, 32);
    q_derive_keys(&c->app_tx[c->tx_phase ^ 1], next_secret);
    c->tx_phase ^= 1;
    c->stats.key_updates++;
    c->ping_out[2] = 1;
    q_pump(c);
}

/* connection migration subset: the caller has moved
   the datagram path (new local port / peer address);
   we validate the new path with PATH_CHALLENGE and
   keep the same connection IDs (no rotation in this
   profile - stated). */
static int q_migrate(struct q_conn *c)
{
    if (c->peer_tp.disable_migration)
        return -1;
    c->cfg->rand_bytes(c->cfg->rng_ctx, c->path_challenge,
                       8);
    c->path_challenge_out = 1;
    c->ping_out[2] = 1;
    q_pump(c);
    return 0;
}

static int q_datagram_send(struct q_conn *c, u64 session,
                           const u8 *data, int len)
{
    struct q_sent_range ranges[1];
    int at = 0, ack_eliciting = 1, nranges = 0;
    if (c->peer_tp.max_datagram == 0 ||
        (u64)(len + 16) > c->peer_tp.max_datagram)
        return -1;
    if (c->dgram_len > 0 && q_flush(c) != 0)
        return -1;
    at = q_put_varint(c->payload, 1150, at, 0x31);
    at = q_put_varint(c->payload, 1150, at, session / 4);
    at = q_put_varint(c->payload, 1150, at, (u64)len);
    if (at < 0 || at + len > 1150)
        return -1;
    q_memcpy(c->payload + at, data, len);
    at += len;
    if (q_send_packet(c, 2, at, ranges, nranges,
                      ack_eliciting, 0) < 0)
        return -1;
    return q_flush(c);
}

/* ---------- QPACK (RFC 9204) ---------- */

struct q_static_ent {
    const char *name;
    const char *value;
};

static const struct q_static_ent Q_STATIC[99] = {
    {":authority", ""}, {":path", "/"}, {"age", "0"},
    {"content-disposition", ""}, {"content-length", "0"},
    {"cookie", ""}, {"date", ""}, {"etag", ""},
    {"if-modified-since", ""}, {"if-none-match", ""},
    {"last-modified", ""}, {"link", ""}, {"location", ""},
    {"referer", ""}, {"set-cookie", ""},
    {":method", "CONNECT"}, {":method", "DELETE"},
    {":method", "GET"}, {":method", "HEAD"},
    {":method", "OPTIONS"}, {":method", "POST"},
    {":method", "PUT"}, {":scheme", "http"},
    {":scheme", "https"}, {":status", "103"},
    {":status", "200"}, {":status", "304"},
    {":status", "404"}, {":status", "503"},
    {"accept", "*/*"},
    {"accept", "application/dns-message"},
    {"accept-encoding", "gzip, deflate, br"},
    {"accept-ranges", "bytes"},
    {"access-control-allow-headers", "cache-control"},
    {"access-control-allow-headers", "content-type"},
    {"access-control-allow-origin", "*"},
    {"cache-control", "max-age=0"},
    {"cache-control", "max-age=2592000"},
    {"cache-control", "max-age=604800"},
    {"cache-control", "no-cache"},
    {"cache-control", "no-store"},
    {"cache-control", "public, max-age=31536000"},
    {"content-encoding", "br"}, {"content-encoding", "gzip"},
    {"content-type", "application/dns-message"},
    {"content-type", "application/javascript"},
    {"content-type", "application/json"},
    {"content-type", "application/x-www-form-urlencoded"},
    {"content-type", "image/gif"},
    {"content-type", "image/jpeg"},
    {"content-type", "image/png"},
    {"content-type", "text/css"},
    {"content-type", "text/html; charset=utf-8"},
    {"content-type", "text/plain"},
    {"content-type", "text/plain;charset=utf-8"},
    {"range", "bytes=0-"},
    {"strict-transport-security", "max-age=31536000"},
    {"strict-transport-security",
     "max-age=31536000; includesubdomains"},
    {"strict-transport-security",
     "max-age=31536000; includesubdomains; preload"},
    {"vary", "accept-encoding"}, {"vary", "origin"},
    {"x-content-type-options", "nosniff"},
    {"x-xss-protection", "1; mode=block"},
    {":status", "100"}, {":status", "204"},
    {":status", "206"}, {":status", "302"},
    {":status", "400"}, {":status", "403"},
    {":status", "421"}, {":status", "425"},
    {":status", "500"}, {"accept-language", ""},
    {"access-control-allow-credentials", "FALSE"},
    {"access-control-allow-credentials", "TRUE"},
    {"access-control-allow-headers", "*"},
    {"access-control-allow-methods", "get"},
    {"access-control-allow-methods", "get, post, options"},
    {"access-control-allow-methods", "options"},
    {"access-control-expose-headers", "content-length"},
    {"access-control-request-headers", "content-type"},
    {"access-control-request-method", "get"},
    {"access-control-request-method", "post"},
    {"alt-svc", "clear"}, {"authorization", ""},
    {"content-security-policy",
     "script-src 'none'; object-src 'none'; base-uri 'none'"},
    {"early-data", "1"}, {"expect-ct", ""},
    {"forwarded", ""}, {"if-range", ""}, {"origin", ""},
    {"purpose", "prefetch"}, {"server", ""},
    {"timing-allow-origin", "*"},
    {"upgrade-insecure-requests", "1"}, {"user-agent", ""},
    {"x-forwarded-for", ""}, {"x-frame-options", "deny"},
    {"x-frame-options", "sameorigin"}
};

static int q_str_eq_ci(const char *a, const u8 *b, int blen)
{
    int i;
    for (i = 0; i < blen; i++) {
        char x = a[i], y = (char)b[i];
        if (!x)
            return 0;
        if (x >= 'A' && x <= 'Z')
            x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z')
            y = (char)(y + 32);
        if (x != y)
            return 0;
    }
    return a[blen] == 0;
}

/* QPACK prefixed integer (RFC 9204 4.1.1) */
static int q_qpack_put_int(u8 *buf, int cap, int at,
                           int prefix_bits, u8 pattern,
                           u64 value)
{
    u64 max_prefix = (1ULL << prefix_bits) - 1;
    if (at >= cap)
        return -1;
    if (value < max_prefix) {
        buf[at] = (u8)(pattern | value);
        return at + 1;
    }
    buf[at++] = (u8)(pattern | max_prefix);
    value -= max_prefix;
    while (value >= 128) {
        if (at >= cap)
            return -1;
        buf[at++] = (u8)((value & 0x7f) | 0x80);
        value >>= 7;
    }
    if (at >= cap)
        return -1;
    buf[at++] = (u8)value;
    return at;
}

static int q_qpack_get_int(const u8 *buf, int len, int at,
                           int prefix_bits, u64 *out)
{
    u64 max_prefix = (1ULL << prefix_bits) - 1;
    u64 value;
    int shift = 0;
    if (at >= len)
        return -1;
    value = buf[at] & (u8)max_prefix;
    at++;
    if (value < max_prefix) {
        *out = value;
        return at;
    }
    for (;;) {
        u8 b;
        if (at >= len || shift > 56)
            return -1;
        b = buf[at++];
        value += (u64)(b & 0x7f) << shift;
        shift += 7;
        if (!(b & 0x80))
            break;
    }
    *out = value;
    return at;
}

/* string literal with Huffman option (RFC 9204 4.1.2);
   prefix_bits applies to the length integer, the H bit
   sits just above it */
static int q_qpack_put_str(u8 *buf, int cap, int at,
                           int prefix_bits, u8 pattern,
                           const u8 *str, int slen)
{
    u8 huff[1024];
    int hlen = -1;
    if (slen <= 700) {
        hlen = h2_huff_encoded_len(str, slen);
        if (hlen >= 0 && hlen < slen)
            hlen = h2_huff_encode(str, slen, huff);
    }
    if (hlen >= 0 && hlen < slen) {
        at = q_qpack_put_int(buf, cap, at, prefix_bits,
                             (u8)(pattern |
                                  (1 << prefix_bits)),
                             (u64)hlen);
        if (at < 0 || at + hlen > cap)
            return -1;
        q_memcpy(buf + at, huff, hlen);
        return at + hlen;
    }
    at = q_qpack_put_int(buf, cap, at, prefix_bits, pattern,
                         (u64)slen);
    if (at < 0 || at + slen > cap)
        return -1;
    q_memcpy(buf + at, str, slen);
    return at + slen;
}

static int q_qpack_get_str(const u8 *buf, int len, int at,
                           int prefix_bits, u8 *out,
                           int out_cap, int *out_len)
{
    int huff;
    u64 slen;
    if (at >= len)
        return -1;
    huff = (buf[at] >> prefix_bits) & 1;
    at = q_qpack_get_int(buf, len, at, prefix_bits, &slen);
    if (at < 0 || at + (int)slen > len)
        return -1;
    if (huff) {
        int n = h2_huff_decode(buf + at, (int)slen, out,
                               out_cap);
        if (n < 0)
            return -1;
        *out_len = n;
    } else {
        if ((int)slen > out_cap)
            return -1;
        q_memcpy(out, buf + at, (int)slen);
        *out_len = (int)slen;
    }
    return at + (int)slen;
}

/* dynamic table */
static u32 q_dyn_ent_size(int name_len, int val_len)
{
    return (u32)(name_len + val_len + 32);
}

static void q_dyn_rebuild_arena(struct q_dyn *d)
{
    u8 tmp[Q_QPACK_CAP * 2];
    int at = 0, i;
    for (i = 0; i < d->nents; i++) {
        struct q_dyn_ent *e = &d->ents[i];
        int noff = at;
        q_memcpy(tmp + at, d->arena + e->name_off,
                 e->name_len);
        at += e->name_len;
        e->name_off = (u16)noff;
        q_memcpy(tmp + at, d->arena + e->val_off,
                 e->val_len);
        e->val_off = (u16)at;
        at += e->val_len;
    }
    q_memcpy(d->arena, tmp, at);
    d->arena_len = at;
}

static void q_dyn_evict(struct q_dyn *d)
{
    while (d->size > d->capacity && d->nents > 0) {
        struct q_dyn_ent *e = &d->ents[0];
        int i;
        d->size -= q_dyn_ent_size(e->name_len, e->val_len);
        for (i = 0; i + 1 < d->nents; i++)
            d->ents[i] = d->ents[i + 1];
        d->nents--;
    }
    q_dyn_rebuild_arena(d);
}

static int q_dyn_insert(struct q_dyn *d, const u8 *name,
                        int name_len, const u8 *val,
                        int val_len)
{
    struct q_dyn_ent *e;
    u32 esize = q_dyn_ent_size(name_len, val_len);
    if (esize > d->capacity)
        return -1;
    while (d->size + esize > d->capacity && d->nents > 0) {
        struct q_dyn_ent *old = &d->ents[0];
        int i;
        d->size -= q_dyn_ent_size(old->name_len,
                                  old->val_len);
        for (i = 0; i + 1 < d->nents; i++)
            d->ents[i] = d->ents[i + 1];
        d->nents--;
    }
    if (d->nents >= 128 ||
        d->arena_len + name_len + val_len >
            (int)sizeof d->arena) {
        q_dyn_rebuild_arena(d);
        if (d->nents >= 128 ||
            d->arena_len + name_len + val_len >
                (int)sizeof d->arena)
            return -1;
    }
    e = &d->ents[d->nents++];
    e->name_off = (u16)d->arena_len;
    e->name_len = (u16)name_len;
    q_memcpy(d->arena + d->arena_len, name, name_len);
    d->arena_len += name_len;
    e->val_off = (u16)d->arena_len;
    e->val_len = (u16)val_len;
    q_memcpy(d->arena + d->arena_len, val, val_len);
    d->arena_len += val_len;
    e->abs = d->insert_count++;
    d->size += esize;
    return 0;
}

static struct q_dyn_ent *q_dyn_by_abs(struct q_dyn *d,
                                      u32 abs)
{
    int i;
    for (i = 0; i < d->nents; i++)
        if (d->ents[i].abs == abs)
            return &d->ents[i];
    return 0;
}

/* encoder side: field list in, header block out.
   fields are name/value C strings (values may be
   arbitrary bytes via lengths array when vlen >= 0) */
struct q_field {
    const char *name;
    const u8 *value;
    int value_len;
};

static int q_dyn_find_exact(struct q_dyn *d,
                            const char *name,
                            const u8 *val, int val_len)
{
    int i;
    for (i = d->nents - 1; i >= 0; i--) {
        struct q_dyn_ent *e = &d->ents[i];
        if (q_str_eq_ci(name, d->arena + e->name_off,
                        e->name_len) &&
            e->val_len == val_len &&
            q_memeq(d->arena + e->val_off, val, val_len))
            return (int)e->abs;
    }
    return -1;
}

static int q_dyn_find_name(struct q_dyn *d, const char *name)
{
    int i;
    for (i = d->nents - 1; i >= 0; i--) {
        struct q_dyn_ent *e = &d->ents[i];
        if (q_str_eq_ci(name, d->arena + e->name_off,
                        e->name_len))
            return (int)e->abs;
    }
    return -1;
}

static int q_static_find_exact(const char *name,
                               const u8 *val, int val_len)
{
    int i;
    for (i = 0; i < 99; i++)
        if (q_str_eq_ci(Q_STATIC[i].name,
                        (const u8 *)name, q_slen(name)) &&
            q_slen(Q_STATIC[i].value) == val_len &&
            q_memeq((const u8 *)Q_STATIC[i].value, val,
                    val_len))
            return i;
    return -1;
}

static int q_static_find_name(const char *name)
{
    int i;
    for (i = 0; i < 99; i++)
        if (q_str_eq_ci(Q_STATIC[i].name,
                        (const u8 *)name, q_slen(name)))
            return i;
    return -1;
}

/* fields worth inserting into the dynamic table */
static int q_field_insertable(const char *name)
{
    static const char *names[] = {
        ":authority", ":path", "cookie", "user-agent",
        "content-type", "accept", "referer", "origin",
        "server", "date", "etag", "location",
        "cache-control", 0
    };
    int i;
    for (i = 0; names[i]; i++)
        if (q_str_eq_ci(names[i], (const u8 *)name,
                        q_slen(name)))
            return 1;
    return 0;
}

/* Encode a header block.  Encoder instructions are
   appended to enc_out (sent on the QPACK encoder
   stream by the caller).  Returns block length. */
static int q_qpack_encode(struct q_conn *c,
                          const struct q_field *fields,
                          int nfields, u8 *out, int cap,
                          u8 *enc_out, int enc_cap,
                          int *enc_len)
{
    struct q_dyn *d = &c->qenc;
    int at = 0, eat = 0, i;
    u32 ric = 0, base;
    /* first pass: insert insertable fields not already
       present, when capacity allows and the peer's
       blocked-stream budget is not exhausted by this
       section (one blocked section at a time here) */
    if (d->capacity > 0) {
        for (i = 0; i < nfields; i++) {
            const struct q_field *f = &fields[i];
            int name_len = q_slen(f->name);
            if (!q_field_insertable(f->name))
                continue;
            if (q_dyn_find_exact(d, f->name, f->value,
                                 f->value_len) >= 0)
                continue;
            if (q_static_find_exact(f->name, f->value,
                                    f->value_len) >= 0)
                continue;
            if (q_dyn_ent_size(name_len, f->value_len) >
                d->capacity)
                continue;
            /* encoder instruction: insert with literal
               name (name strings are short here) */
            {
                int nat = eat;
                nat = q_qpack_put_str(enc_out, enc_cap, nat,
                                      5, 0x40,
                                      (const u8 *)f->name,
                                      name_len);
                if (nat < 0)
                    continue;
                nat = q_qpack_put_str(enc_out, enc_cap, nat,
                                      7, 0x00, f->value,
                                      f->value_len);
                if (nat < 0)
                    continue;
                if (q_dyn_insert(d, (const u8 *)f->name,
                                 name_len, f->value,
                                 f->value_len) != 0)
                    continue;
                eat = nat;
            }
        }
    }
    base = d->insert_count;
    /* placeholder for prefix; RIC/Base patched after */
    {
        u8 body[Q_HDRBLOCK_CAP];
        int bat = 0;
        for (i = 0; i < nfields; i++) {
            const struct q_field *f = &fields[i];
            int dyn_abs = q_dyn_find_exact(d, f->name,
                                           f->value,
                                           f->value_len);
            int stat = q_static_find_exact(f->name,
                                           f->value,
                                           f->value_len);
            if (dyn_abs >= 0) {
                u32 rel = base - 1 - (u32)dyn_abs;
                bat = q_qpack_put_int(body, sizeof body,
                                      bat, 6, 0x80, rel);
                if ((u32)dyn_abs + 1 > ric)
                    ric = (u32)dyn_abs + 1;
            } else if (stat >= 0) {
                bat = q_qpack_put_int(body, sizeof body,
                                      bat, 6, 0xc0,
                                      (u64)stat);
            } else {
                int dyn_name = q_dyn_find_name(d, f->name);
                int stat_name = q_static_find_name(f->name);
                if (dyn_name >= 0) {
                    u32 rel = base - 1 - (u32)dyn_name;
                    bat = q_qpack_put_int(body, sizeof body,
                                          bat, 4, 0x40, rel);
                    if ((u32)dyn_name + 1 > ric)
                        ric = (u32)dyn_name + 1;
                } else if (stat_name >= 0) {
                    bat = q_qpack_put_int(body, sizeof body,
                                          bat, 4, 0x50,
                                          (u64)stat_name);
                } else {
                    bat = q_qpack_put_str(
                        body, sizeof body, bat, 3, 0x20,
                        (const u8 *)f->name,
                        q_slen(f->name));
                }
                if (bat < 0)
                    return -1;
                bat = q_qpack_put_str(body, sizeof body,
                                      bat, 7, 0x00,
                                      f->value,
                                      f->value_len);
            }
            if (bat < 0)
                return -1;
        }
        /* prefix: Required Insert Count encoded modulo
           2*MaxEntries+1, Base with sign bit */
        {
            u64 max_entries = d->capacity / 32;
            u64 enc_ric = ric == 0 ? 0 :
                (ric % (2 * max_entries + 1)) + 1;
            at = q_qpack_put_int(out, cap, at, 8, 0x00,
                                 enc_ric);
            if (at < 0)
                return -1;
            /* Base == insert count: sign 0, delta 0 when
               base == ric... general form: */
            if (base >= ric) {
                at = q_qpack_put_int(out, cap, at, 7, 0x00,
                                     base - ric);
            } else {
                at = q_qpack_put_int(out, cap, at, 7, 0x80,
                                     ric - base - 1);
            }
            if (at < 0 || at + bat > cap)
                return -1;
            q_memcpy(out + at, body, bat);
            at += bat;
        }
    }
    *enc_len = eat;
    return at;
}

/* Decode a header block into fields (name/value byte
   strings in caller storage).  Returns field count,
   -1 error, -2 blocked (RIC beyond insert count). */
struct q_dec_field {
    u8 name[128];
    int name_len;
    u8 value[1024];
    int value_len;
};

static int q_qpack_decode(struct q_conn *c,
                          const u8 *buf, int len,
                          struct q_dec_field *fields,
                          int max_fields, u32 *ric_out)
{
    struct q_dyn *d = &c->qdec;
    u64 enc_ric, base_delta;
    u32 ric, base;
    int at = 0, n = 0, sign;
    at = q_qpack_get_int(buf, len, at, 8, &enc_ric);
    if (at < 0 || at >= len)
        return -1;
    sign = (buf[at] & 0x80) != 0;
    at = q_qpack_get_int(buf, len, at, 7, &base_delta);
    if (at < 0)
        return -1;
    if (enc_ric == 0) {
        ric = 0;
    } else {
        u64 max_entries = d->capacity / 32;
        u64 full = 2 * max_entries + 1;
        u64 max_value = d->insert_count + max_entries;
        u64 max_wrapped = (max_value / full) * full;
        u64 ric_tmp;
        if (enc_ric > full)
            return -1;
        ric_tmp = max_wrapped + enc_ric - 1;
        if (ric_tmp > max_value) {
            if (ric_tmp <= full)
                return -1;
            ric_tmp -= full;
        }
        if (ric_tmp == 0)
            return -1;
        ric = (u32)ric_tmp;
    }
    base = sign ? ric - (u32)base_delta - 1 :
                  ric + (u32)base_delta;
    *ric_out = ric;
    if (ric > d->insert_count)
        return -2;
    while (at < len) {
        u8 b = buf[at];
        struct q_dec_field *f;
        if (n >= max_fields)
            return -1;
        f = &fields[n];
        if (b & 0x80) {
            /* indexed */
            int is_static = (b & 0x40) != 0;
            u64 idx;
            at = q_qpack_get_int(buf, len, at, 6, &idx);
            if (at < 0)
                return -1;
            if (is_static) {
                if (idx >= 99)
                    return -1;
                f->name_len = q_slen(Q_STATIC[idx].name);
                q_memcpy(f->name,
                         (const u8 *)Q_STATIC[idx].name,
                         f->name_len);
                f->value_len = q_slen(Q_STATIC[idx].value);
                q_memcpy(f->value,
                         (const u8 *)Q_STATIC[idx].value,
                         f->value_len);
            } else {
                u32 abs;
                struct q_dyn_ent *e;
                if (idx >= base)
                    return -1;
                abs = base - 1 - (u32)idx;
                e = q_dyn_by_abs(d, abs);
                if (!e)
                    return -1;
                f->name_len = e->name_len;
                q_memcpy(f->name, d->arena + e->name_off,
                         e->name_len);
                f->value_len = e->val_len;
                q_memcpy(f->value, d->arena + e->val_off,
                         e->val_len);
            }
            n++;
        } else if ((b & 0xc0) == 0x40) {
            /* literal with name reference */
            int is_static = (b & 0x10) != 0;
            u64 idx;
            at = q_qpack_get_int(buf, len, at, 4, &idx);
            if (at < 0)
                return -1;
            if (is_static) {
                if (idx >= 99)
                    return -1;
                f->name_len = q_slen(Q_STATIC[idx].name);
                q_memcpy(f->name,
                         (const u8 *)Q_STATIC[idx].name,
                         f->name_len);
            } else {
                u32 abs;
                struct q_dyn_ent *e;
                if (idx >= base)
                    return -1;
                abs = base - 1 - (u32)idx;
                e = q_dyn_by_abs(d, abs);
                if (!e)
                    return -1;
                f->name_len = e->name_len;
                q_memcpy(f->name, d->arena + e->name_off,
                         e->name_len);
            }
            at = q_qpack_get_str(buf, len, at, 7, f->value,
                                 sizeof f->value,
                                 &f->value_len);
            if (at < 0)
                return -1;
            n++;
        } else if ((b & 0xe0) == 0x20) {
            /* literal with literal name */
            at = q_qpack_get_str(buf, len, at, 3, f->name,
                                 sizeof f->name,
                                 &f->name_len);
            if (at < 0)
                return -1;
            at = q_qpack_get_str(buf, len, at, 7, f->value,
                                 sizeof f->value,
                                 &f->value_len);
            if (at < 0)
                return -1;
            n++;
        } else if ((b & 0xf0) == 0x10) {
            /* indexed post-base */
            u64 idx;
            u32 abs;
            struct q_dyn_ent *e;
            at = q_qpack_get_int(buf, len, at, 4, &idx);
            if (at < 0)
                return -1;
            abs = base + (u32)idx;
            e = q_dyn_by_abs(d, abs);
            if (!e)
                return -1;
            f->name_len = e->name_len;
            q_memcpy(f->name, d->arena + e->name_off,
                     e->name_len);
            f->value_len = e->val_len;
            q_memcpy(f->value, d->arena + e->val_off,
                     e->val_len);
            n++;
        } else if ((b & 0xf0) == 0x00) {
            /* literal post-base name reference */
            u64 idx;
            u32 abs;
            struct q_dyn_ent *e;
            at = q_qpack_get_int(buf, len, at, 3, &idx);
            if (at < 0)
                return -1;
            abs = base + (u32)idx;
            e = q_dyn_by_abs(d, abs);
            if (!e)
                return -1;
            f->name_len = e->name_len;
            q_memcpy(f->name, d->arena + e->name_off,
                     e->name_len);
            at = q_qpack_get_str(buf, len, at, 7, f->value,
                                 sizeof f->value,
                                 &f->value_len);
            if (at < 0)
                return -1;
            n++;
        } else {
            return -1;
        }
    }
    return n;
}

/* encoder instructions from the peer (their encoder
   stream): set capacity / insert / duplicate */
static int q_qpack_encoder_in(struct q_conn *c,
                              const u8 *buf, int len,
                              int *consumed)
{
    struct q_dyn *d = &c->qdec;
    int at = 0;
    while (at < len) {
        u8 b = buf[at];
        int save = at;
        if ((b & 0xe0) == 0x20) {
            u64 cap;
            at = q_qpack_get_int(buf, len, at, 5, &cap);
            if (at < 0) { at = save; break; }
            if (cap > Q_QPACK_CAP)
                return -1;
            d->capacity = (u32)cap;
            q_dyn_evict(d);
        } else if (b & 0x80) {
            int is_static = (b & 0x40) != 0;
            u64 idx;
            u8 value[1024];
            int value_len;
            const u8 *name;
            int name_len;
            u8 name_buf[128];
            at = q_qpack_get_int(buf, len, at, 6, &idx);
            if (at < 0) { at = save; break; }
            if (is_static) {
                if (idx >= 99)
                    return -1;
                name = (const u8 *)Q_STATIC[idx].name;
                name_len = q_slen(Q_STATIC[idx].name);
            } else {
                struct q_dyn_ent *e;
                if (idx >= d->insert_count)
                    return -1;
                e = q_dyn_by_abs(d,
                                 d->insert_count - 1 -
                                     (u32)idx);
                if (!e)
                    return -1;
                name_len = e->name_len;
                q_memcpy(name_buf, d->arena + e->name_off,
                         name_len);
                name = name_buf;
            }
            {
                int nat = q_qpack_get_str(buf, len, at, 7,
                                          value,
                                          sizeof value,
                                          &value_len);
                if (nat < 0) { at = save; break; }
                at = nat;
            }
            if (q_dyn_insert(d, name, name_len, value,
                             value_len) != 0)
                return -1;
        } else if ((b & 0xc0) == 0x40) {
            u8 name[128], value[1024];
            int name_len, value_len, nat;
            nat = q_qpack_get_str(buf, len, at, 5, name,
                                  sizeof name, &name_len);
            if (nat < 0) { at = save; break; }
            at = nat;
            nat = q_qpack_get_str(buf, len, at, 7, value,
                                  sizeof value, &value_len);
            if (nat < 0) { at = save; break; }
            at = nat;
            if (q_dyn_insert(d, name, name_len, value,
                             value_len) != 0)
                return -1;
        } else if ((b & 0xe0) == 0x00) {
            u64 idx;
            struct q_dyn_ent *e;
            u8 name[128], value[1024];
            int name_len, value_len;
            at = q_qpack_get_int(buf, len, at, 5, &idx);
            if (at < 0) { at = save; break; }
            if (idx >= d->insert_count)
                return -1;
            e = q_dyn_by_abs(d, d->insert_count - 1 -
                                (u32)idx);
            if (!e)
                return -1;
            name_len = e->name_len;
            value_len = e->val_len;
            q_memcpy(name, d->arena + e->name_off, name_len);
            q_memcpy(value, d->arena + e->val_off,
                     value_len);
            if (q_dyn_insert(d, name, name_len, value,
                             value_len) != 0)
                return -1;
        } else {
            return -1;
        }
    }
    *consumed = at;
    return 0;
}

/* decoder instructions from the peer (their decoder
   stream): section ack / cancellation / increment */
static int q_qpack_decoder_in(struct q_conn *c,
                              const u8 *buf, int len,
                              int *consumed)
{
    int at = 0;
    while (at < len) {
        u8 b = buf[at];
        int save = at;
        u64 v;
        if (b & 0x80) {
            at = q_qpack_get_int(buf, len, at, 7, &v);
            if (at < 0) { at = save; break; }
            /* section ack: everything inserted so far is
               known received (conservative, stated) */
            c->qenc.known_received = c->qenc.insert_count;
        } else if ((b & 0xc0) == 0x40) {
            at = q_qpack_get_int(buf, len, at, 6, &v);
            if (at < 0) { at = save; break; }
            /* stream cancellation: nothing to release in
               this profile beyond known-received */
        } else if ((b & 0xc0) == 0x00) {
            at = q_qpack_get_int(buf, len, at, 6, &v);
            if (at < 0) { at = save; break; }
            c->qenc.known_received += (u32)v;
            if (c->qenc.known_received >
                c->qenc.insert_count)
                c->qenc.known_received =
                    c->qenc.insert_count;
        } else {
            return -1;
        }
    }
    *consumed = at;
    return 0;
}

/* ---------- HTTP/3 (RFC 9114 subset) ---------- */

#define H3_FRAME_DATA 0x00
#define H3_FRAME_HEADERS 0x01
#define H3_FRAME_CANCEL_PUSH 0x03
#define H3_FRAME_SETTINGS 0x04
#define H3_FRAME_PUSH_PROMISE 0x05
#define H3_FRAME_GOAWAY 0x07
#define H3_FRAME_MAX_PUSH_ID 0x0d
#define H3_FRAME_PRIORITY 0x0f

static int q_h3_write_frame(struct q_conn *c,
                            struct q_stream *s, u64 type,
                            const u8 *payload, int len,
                            int fin)
{
    u8 hdr[16];
    int at = 0;
    at = q_put_varint(hdr, sizeof hdr, at, type);
    at = q_put_varint(hdr, sizeof hdr, at, (u64)len);
    if (q_stream_write(c, s, hdr, at, 0) < 0)
        return -1;
    if (len > 0 && q_stream_write(c, s, payload, len,
                                  fin) < 0)
        return -1;
    if (len == 0 && fin) {
        s->tx_fin = 1;
        q_pump(c);
    }
    return 0;
}

static void q_h3_send_encoder(struct q_conn *c,
                              const u8 *ins, int len)
{
    struct q_stream *s;
    if (len <= 0 || c->qenc_sid == (u64)-1)
        return;
    s = q_stream_find(c, c->qenc_sid);
    if (s)
        q_stream_write(c, s, ins, len, 0);
}

static void q_h3_send_decoder(struct q_conn *c,
                              const u8 *ins, int len)
{
    struct q_stream *s;
    if (len <= 0 || c->qdec_sid == (u64)-1)
        return;
    s = q_stream_find(c, c->qdec_sid);
    if (s)
        q_stream_write(c, s, ins, len, 0);
}

static void q_h3_start(struct q_conn *c)
{
    u8 buf[128];
    int at = 0;
    struct q_stream *s;
    if (c->h3_started)
        return;
    c->h3_started = 1;
    c->qdec.capacity = Q_QPACK_CAP;
    /* control stream + SETTINGS */
    c->control_sid = q_open_stream(c, 1);
    s = q_stream_find(c, c->control_sid);
    if (!s)
        return;
    s->h3_kind = 1;
    buf[at++] = 0x00; /* control stream type */
    {
        u8 set[96];
        int sat = 0;
        sat = q_put_varint(set, sizeof set, sat, 0x01);
        sat = q_put_varint(set, sizeof set, sat,
                           Q_QPACK_CAP);
        sat = q_put_varint(set, sizeof set, sat, 0x06);
        sat = q_put_varint(set, sizeof set, sat, 16384);
        sat = q_put_varint(set, sizeof set, sat, 0x07);
        sat = q_put_varint(set, sizeof set, sat,
                           Q_QPACK_BLOCKED);
        sat = q_put_varint(set, sizeof set, sat, 0x08);
        sat = q_put_varint(set, sizeof set, sat, 1);
        sat = q_put_varint(set, sizeof set, sat, 0x33);
        sat = q_put_varint(set, sizeof set, sat, 1);
        /* draft-ietf-webtrans-http3 settings */
        sat = q_put_varint(set, sizeof set, sat,
                           0x2b603742ULL);
        sat = q_put_varint(set, sizeof set, sat, 1);
        sat = q_put_varint(set, sizeof set, sat,
                           0x2b603743ULL);
        sat = q_put_varint(set, sizeof set, sat, 4);
        q_stream_write(c, s, buf, at, 0);
        q_h3_write_frame(c, s, H3_FRAME_SETTINGS, set,
                         sat, 0);
    }
    /* QPACK encoder / decoder streams */
    c->qenc_sid = q_open_stream(c, 1);
    s = q_stream_find(c, c->qenc_sid);
    if (s) {
        u8 t = 0x02;
        s->h3_kind = 2;
        q_stream_write(c, s, &t, 1, 0);
    }
    c->qdec_sid = q_open_stream(c, 1);
    s = q_stream_find(c, c->qdec_sid);
    if (s) {
        u8 t = 0x03;
        s->h3_kind = 3;
        q_stream_write(c, s, &t, 1, 0);
    }
    q_marker(c, c->is_server ? "H3 server start" :
                               "H3 client start");
}

static void q_h3_goaway(struct q_conn *c)
{
    struct q_stream *s = q_stream_find(c, c->control_sid);
    u8 payload[8];
    int at = 0;
    if (!s || c->goaway_sent)
        return;
    at = q_put_varint(payload, sizeof payload, at,
                      c->is_server ? c->next_bidi :
                                     c->peer_opened_bidi * 4);
    q_h3_write_frame(c, s, H3_FRAME_GOAWAY, payload, at, 0);
    c->goaway_sent = 1;
}

/* settings from the peer control stream */
static void q_h3_settings_in(struct q_conn *c,
                             const u8 *buf, int len)
{
    int at = 0;
    while (at < len) {
        u64 id, v;
        at = q_get_varint(buf, len, at, &id);
        if (at < 0) break;
        at = q_get_varint(buf, len, at, &v);
        if (at < 0) break;
        switch (id) {
        case 0x01: c->peer_qpack_cap = v; break;
        case 0x07: c->peer_blocked_streams = v; break;
        case 0x08: c->peer_enable_connect = v != 0; break;
        case 0x33: c->peer_h3_datagram = v != 0; break;
        default: break;
        }
    }
    c->peer_settings_seen = 1;
    /* encoder capacity now known: adopt and announce */
    {
        u32 cap = c->peer_qpack_cap > Q_QPACK_CAP ?
            Q_QPACK_CAP : (u32)c->peer_qpack_cap;
        if (cap != c->qenc.capacity) {
            u8 ins[8];
            int at2 = q_qpack_put_int(ins, sizeof ins, 0, 5,
                                      0x20, cap);
            c->qenc.capacity = cap;
            if (at2 > 0)
                q_h3_send_encoder(c, ins, at2);
        }
    }
}

static int q_resp_append(struct q_stream *s, const u8 *data,
                         int len)
{
    if (!s->resp_buf)
        return 0;
    if (s->resp_len + len > s->resp_cap)
        return -1;
    q_memcpy(s->resp_buf + s->resp_len, data, len);
    s->resp_len += len;
    return 0;
}

static int q_resp_append_str(struct q_stream *s,
                             const char *str)
{
    return q_resp_append(s, (const u8 *)str, q_slen(str));
}

static void q_h3_headers_in(struct q_conn *c,
                            struct q_stream *s,
                            const u8 *block, int len);

static void q_h3_retry_blocked(struct q_conn *c)
{
    int i;
    for (i = 0; i < Q_MAX_STREAMS; i++) {
        struct q_stream *s = &c->streams[i];
        if (s->used && s->blocked_hdr_len > 0 &&
            s->blocked_ric <= c->qdec.insert_count) {
            u8 tmp[Q_HDRBLOCK_CAP];
            int tl = s->blocked_hdr_len;
            q_memcpy(tmp, s->blocked_hdr, tl);
            s->blocked_hdr_len = 0;
            q_h3_headers_in(c, s, tmp, tl);
        }
    }
}

static void q_h3_headers_in(struct q_conn *c,
                            struct q_stream *s,
                            const u8 *block, int len)
{
    struct q_dec_field fields[32];
    u32 ric = 0;
    int n, i;
    n = q_qpack_decode(c, block, len, fields, 32, &ric);
    if (n == -2) {
        if (len <= Q_HDRBLOCK_CAP) {
            q_memcpy(s->blocked_hdr, block, len);
            s->blocked_hdr_len = len;
            s->blocked_ric = ric;
            c->stats.blocked_sections++;
        }
        return;
    }
    if (n < 0) {
        q_fail(c, H3_ERR_QPACK_DECOMPRESSION, 1,
               "qpack decode");
        return;
    }
    if (ric > 0) {
        u8 ins[8];
        int at = q_qpack_put_int(ins, sizeof ins, 0, 7,
                                 0x80, s->id);
        if (at > 0)
            q_h3_send_decoder(c, ins, at);
    }
    if (s->h3_hdr_done) {
        return; /* trailers: consumed and dropped */
    }
    s->h3_hdr_done = 1;
    if (c->is_server) {
        /* request headers */
        s->hdr_text_len = 0;
        for (i = 0; i < n; i++) {
            struct q_dec_field *f = &fields[i];
            f->name[f->name_len] = 0;
            f->value[f->value_len] = 0;
            if (q_str_eq_ci(":method", f->name,
                            f->name_len)) {
                int k;
                for (k = 0; k < f->value_len && k < 15; k++)
                    s->method[k] = (char)f->value[k];
                s->method[k] = 0;
            } else if (q_str_eq_ci(":path", f->name,
                                   f->name_len)) {
                int k;
                for (k = 0; k < f->value_len && k < 511; k++)
                    s->path[k] = (char)f->value[k];
                s->path[k] = 0;
            } else if (q_str_eq_ci(":authority", f->name,
                                   f->name_len)) {
                int k;
                for (k = 0; k < f->value_len && k < 255; k++)
                    s->authority[k] = (char)f->value[k];
                s->authority[k] = 0;
            } else if (q_str_eq_ci(":protocol", f->name,
                                   f->name_len)) {
                int k;
                for (k = 0; k < f->value_len && k < 63; k++)
                    s->protocol[k] = (char)f->value[k];
                s->protocol[k] = 0;
            } else if (f->name[0] != ':') {
                int room = (int)sizeof s->hdr_text -
                           s->hdr_text_len;
                if (room > f->name_len + f->value_len + 4) {
                    q_memcpy(s->hdr_text + s->hdr_text_len,
                             f->name, f->name_len);
                    s->hdr_text_len += f->name_len;
                    s->hdr_text[s->hdr_text_len++] = ':';
                    s->hdr_text[s->hdr_text_len++] = ' ';
                    q_memcpy(s->hdr_text + s->hdr_text_len,
                             f->value, f->value_len);
                    s->hdr_text_len += f->value_len;
                    s->hdr_text[s->hdr_text_len++] = '\n';
                }
                if (q_str_eq_ci("content-length", f->name,
                                f->name_len)) {
                    long v = 0;
                    int k;
                    for (k = 0; k < f->value_len; k++)
                        if (f->value[k] >= '0' &&
                            f->value[k] <= '9')
                            v = v * 10 + f->value[k] - '0';
                    s->content_length = v;
                }
            }
        }
        s->hdr_text[s->hdr_text_len] = 0;
        if (q_str_eq_ci("CONNECT", (const u8 *)s->method,
                        q_slen(s->method)) &&
            q_str_eq_ci("webtransport",
                        (const u8 *)s->protocol,
                        q_slen(s->protocol))) {
            s->h3_kind = 7;
            s->wt_session = s->id;
            if (c->cfg->on_wt_session)
                c->cfg->on_wt_session(c->cfg->io, c, s->id);
            if (c->cfg->on_event)
                c->cfg->on_event(c->cfg->io, c,
                                 Q_EV_WT_SESSION, s->id);
        }
    } else {
        /* response headers: synthesize HTTP/1.1 shape */
        int status = 0;
        for (i = 0; i < n; i++) {
            struct q_dec_field *f = &fields[i];
            if (q_str_eq_ci(":status", f->name,
                            f->name_len)) {
                int k;
                for (k = 0; k < f->value_len; k++)
                    if (f->value[k] >= '0' &&
                        f->value[k] <= '9')
                        status = status * 10 +
                                 f->value[k] - '0';
            }
        }
        s->status = status;
        if (status >= 100 && status < 200) {
            s->h3_hdr_done = 0; /* 1xx consumed; the real
                                   header block follows */
            return;
        }
        {
            char line[64];
            int at = 0, v = status, div = 100;
            const char *pre = "HTTP/1.1 ";
            while (*pre)
                line[at++] = *pre++;
            while (div > 0) {
                line[at++] = (char)('0' + v / div);
                v %= div;
                div /= 10;
            }
            line[at++] = ' ';
            line[at++] = 'O';
            line[at++] = 'K';
            line[at++] = '\r';
            line[at++] = '\n';
            line[at] = 0;
            q_resp_append_str(s, line);
        }
        for (i = 0; i < n; i++) {
            struct q_dec_field *f = &fields[i];
            if (f->name[0] == ':')
                continue;
            q_resp_append(s, f->name, f->name_len);
            q_resp_append_str(s, ": ");
            q_resp_append(s, f->value, f->value_len);
            q_resp_append_str(s, "\r\n");
            if (q_str_eq_ci("content-length", f->name,
                            f->name_len)) {
                long v = 0;
                int k;
                for (k = 0; k < f->value_len; k++)
                    if (f->value[k] >= '0' &&
                        f->value[k] <= '9')
                        v = v * 10 + f->value[k] - '0';
                s->content_length = v;
            }
        }
        if (s->content_length < 0 && status != 204 &&
            status != 304) {
            s->chunked = 1;
            q_resp_append_str(s,
                              "transfer-encoding: "
                              "chunked\r\n");
        }
        if (status == 204 || status == 304) {
            if (s->content_length < 0)
                q_resp_append_str(s,
                                  "content-length: 0\r\n");
            s->content_length = 0;
        }
        q_resp_append_str(s, "\r\n");
        s->body_started = 1;
        if (s->h3_kind == 7 && status >= 200 &&
            status < 300) {
            if (c->cfg->on_event)
                c->cfg->on_event(c->cfg->io, c,
                                 Q_EV_WT_SESSION, s->id);
        }
    }
}

static void q_h3_data_in(struct q_conn *c,
                         struct q_stream *s,
                         const u8 *data, int len)
{
    if (c->is_server) {
        /* request body accumulates (cap stated) */
        if (s->req_body_len + len <= Q_HDRBLOCK_CAP) {
            q_memcpy(s->blocked_hdr + s->req_body_len,
                     data, len);
            s->req_body_len += len;
        } else {
            s->h3_err = H3_ERR_EXCESSIVE_LOAD;
        }
        return;
    }
    if (s->chunked) {
        char hdr[24];
        int at = 0, v = len, i;
        char hexd[8];
        int hn = 0;
        if (v == 0)
            hexd[hn++] = '0';
        while (v > 0) {
            int d = v & 0xf;
            hexd[hn++] = (char)(d < 10 ? '0' + d :
                                         'a' + d - 10);
            v >>= 4;
        }
        for (i = hn - 1; i >= 0; i--)
            hdr[at++] = hexd[i];
        hdr[at++] = '\r';
        hdr[at++] = '\n';
        hdr[at] = 0;
        q_resp_append_str(s, hdr);
        q_resp_append(s, data, len);
        q_resp_append_str(s, "\r\n");
    } else {
        q_resp_append(s, data, len);
    }
    s->body_bytes += len;
}

/* incremental H3 frame parser over the stream's
   contiguous receive buffer */
static void q_h3_frames_parse(struct q_conn *c,
                              struct q_stream *s)
{
    for (;;) {
        if (s->h3_parse_state == 0) {
            u64 type, flen;
            int at = s->rx_delivered;
            int nat = q_get_varint(s->rx, s->rx_contig,
                                   at, &type);
            if (nat < 0)
                return;
            at = q_get_varint(s->rx, s->rx_contig, nat,
                              &flen);
            if (at < 0)
                return;
            s->h3_frame_type = type;
            s->h3_frame_left = (int)flen;
            s->rx_delivered = at;
            s->h3_parse_state = 1;
            if (flen > Q_STREAM_BUF) {
                q_fail(c, H3_ERR_FRAME, 1, "frame size");
                return;
            }
        }
        {
            int avail = s->rx_contig - s->rx_delivered;
            int take = avail < s->h3_frame_left ?
                avail : s->h3_frame_left;
            const u8 *payload = s->rx + s->rx_delivered;
            int whole = take == s->h3_frame_left;
            if (s->h3_kind == 1) {
                if (!whole)
                    return;
                if (s->h3_frame_type == H3_FRAME_SETTINGS) {
                    if (c->peer_settings_seen) {
                        q_fail(c, H3_ERR_SETTINGS, 1,
                               "second settings");
                        return;
                    }
                    q_h3_settings_in(c, payload, take);
                } else if (s->h3_frame_type ==
                           H3_FRAME_GOAWAY) {
                    u64 id;
                    if (q_get_varint(payload, take, 0,
                                     &id) >= 0) {
                        c->goaway_recv = 1;
                        c->goaway_recv_id = id;
                        if (c->cfg->on_event)
                            c->cfg->on_event(c->cfg->io, c,
                                             Q_EV_GOAWAY,
                                             id);
                    }
                } else if (s->h3_frame_type ==
                           H3_FRAME_MAX_PUSH_ID) {
                    q_fail(c, H3_ERR_FRAME_UNEXPECTED, 1,
                           "max push id");
                    return;
                }
                /* PRIORITY and unknown: ignored */
            } else if (s->h3_kind == 0 || s->h3_kind == 7) {
                if (s->h3_frame_type == H3_FRAME_HEADERS) {
                    if (!whole)
                        return;
                    q_h3_headers_in(c, s, payload, take);
                } else if (s->h3_frame_type ==
                           H3_FRAME_DATA) {
                    if (take > 0)
                        q_h3_data_in(c, s, payload, take);
                } else if (s->h3_frame_type ==
                           H3_FRAME_PUSH_PROMISE) {
                    q_fail(c, H3_ERR_FRAME_UNEXPECTED, 1,
                           "push refused");
                    return;
                }
                /* other frames ignored */
            }
            s->rx_delivered += take;
            c->conn_recv_consumed += (u64)take;
            s->h3_frame_left -= take;
            if (s->h3_frame_left == 0)
                s->h3_parse_state = 0;
            else
                return;
        }
    }
}

/* WebTransport capsules on the CONNECT stream */
static void q_wt_capsules_parse(struct q_conn *c,
                                struct q_stream *s)
{
    for (;;) {
        u64 type, clen;
        int at = s->rx_delivered;
        int nat = q_get_varint(s->rx, s->rx_contig, at,
                               &type);
        if (nat < 0)
            return;
        at = q_get_varint(s->rx, s->rx_contig, nat, &clen);
        if (at < 0 || at + (int)clen > s->rx_contig)
            return;
        if (type == 0x2843) { /* WT_CLOSE_SESSION */
            if (c->cfg->on_event)
                c->cfg->on_event(c->cfg->io, c,
                                 Q_EV_WT_CLOSED, s->id);
        }
        /* WT_DRAIN_SESSION 0x78ae and unknown capsules
           are parsed and ignored */
        s->rx_delivered = at + (int)clen;
        c->conn_recv_consumed += (u64)(at + (int)clen -
                                       (s->rx_delivered -
                                        (int)clen));
    }
}

static void q_h3_stream_data(struct q_conn *c,
                             struct q_stream *s)
{
    if (s->is_uni && !s->local_init &&
        !s->h3_uni_type_done) {
        u64 type;
        int at = q_get_varint(s->rx, s->rx_contig,
                              s->rx_delivered, &type);
        if (at < 0)
            return;
        if (type == 0x54) {
            /* WT unidirectional stream: session id
               follows */
            u64 session;
            int nat = q_get_varint(s->rx, s->rx_contig, at,
                                   &session);
            if (nat < 0)
                return;
            s->h3_kind = 5;
            s->wt_session = session;
            s->rx_delivered = nat;
            s->h3_uni_type_done = 1;
        } else {
            s->h3_kind = type == 0 ? 1 :
                         type == 1 ? 4 :
                         type == 2 ? 2 :
                         type == 3 ? 3 : 8;
            s->rx_delivered = at;
            s->h3_uni_type_done = 1;
            if (s->h3_kind == 4) {
                q_fail(c, H3_ERR_STREAM_CREATION, 1,
                       "push stream refused");
                return;
            }
        }
    }
    if (!s->is_uni && !s->local_init && !s->wt_hdr_done &&
        s->h3_kind == 0) {
        /* peer-opened bidi: could be a WT bidi stream
           (signal 0x41 + session) or an H3 request.
           Peek: WT signal is a varint 0x41 followed by
           a session id that names a live CONNECT
           stream; anything else is H3 frames. */
        u64 v, session;
        int at = q_get_varint(s->rx, s->rx_contig,
                              s->rx_delivered, &v);
        if (at >= 0 && v == 0x41) {
            int nat = q_get_varint(s->rx, s->rx_contig, at,
                                   &session);
            if (nat >= 0) {
                struct q_stream *cs =
                    q_stream_find(c, session);
                if (cs && cs->h3_kind == 7) {
                    s->h3_kind = 6;
                    s->wt_session = session;
                    s->rx_delivered = nat;
                }
            }
        }
        s->wt_hdr_done = 1;
    }
    switch (s->h3_kind) {
    case 1: /* control */
    case 0: /* request/response */
        q_h3_frames_parse(c, s);
        break;
    case 7: /* WT connect: headers first, then capsules */
        if (!s->h3_hdr_done)
            q_h3_frames_parse(c, s);
        else
            q_wt_capsules_parse(c, s);
        break;
    case 2: { /* peer QPACK encoder stream */
        int consumed = 0;
        u32 before = c->qdec.insert_count;
        if (q_qpack_encoder_in(c, s->rx + s->rx_delivered,
                               s->rx_contig -
                                   s->rx_delivered,
                               &consumed) != 0) {
            q_fail(c, H3_ERR_QPACK_ENCODER, 1,
                   "qpack encoder");
            return;
        }
        s->rx_delivered += consumed;
        c->conn_recv_consumed += (u64)consumed;
        if (c->qdec.insert_count > before) {
            u8 ins[8];
            int at = q_qpack_put_int(
                ins, sizeof ins, 0, 6, 0x00,
                c->qdec.insert_count - before);
            if (at > 0)
                q_h3_send_decoder(c, ins, at);
            q_h3_retry_blocked(c);
        }
        break;
    }
    case 3: { /* peer QPACK decoder stream */
        int consumed = 0;
        if (q_qpack_decoder_in(c, s->rx + s->rx_delivered,
                               s->rx_contig -
                                   s->rx_delivered,
                               &consumed) != 0) {
            q_fail(c, H3_ERR_QPACK_DECODER, 1,
                   "qpack decoder");
            return;
        }
        s->rx_delivered += consumed;
        c->conn_recv_consumed += (u64)consumed;
        break;
    }
    case 5: /* WT uni stream data */
    case 6: /* WT bidi stream data */
        if (s->rx_contig > s->rx_delivered) {
            if (c->cfg->on_wt_stream)
                c->cfg->on_wt_stream(
                    c->cfg->io, c, s->id, s->wt_session,
                    s->rx + s->rx_delivered,
                    s->rx_contig - s->rx_delivered, 0);
            c->conn_recv_consumed +=
                (u64)(s->rx_contig - s->rx_delivered);
            s->rx_delivered = s->rx_contig;
        }
        break;
    default:
        /* unknown uni stream: drain */
        c->conn_recv_consumed +=
            (u64)(s->rx_contig - s->rx_delivered);
        s->rx_delivered = s->rx_contig;
        break;
    }
}

static void q_h3_stream_fin(struct q_conn *c,
                            struct q_stream *s)
{
    /* deliver any tail first */
    q_h3_stream_data(c, s);
    if (s->h3_kind == 5 || s->h3_kind == 6) {
        if (c->cfg->on_wt_stream)
            c->cfg->on_wt_stream(c->cfg->io, c, s->id,
                                 s->wt_session, s->rx, 0, 1);
    }
    if (!c->is_server && s->h3_kind == 0 && s->chunked) {
        q_resp_append_str(s, "0\r\n\r\n");
        s->chunked = 0;
    }
    if (c->is_server && s->h3_kind == 0 &&
        s->h3_hdr_done && !s->reset_recv) {
        if (c->cfg->on_h3_request)
            c->cfg->on_h3_request(c->cfg->io, c, s->id);
    }
    /* replenish peer stream credit */
    if (!s->local_init) {
        if (s->is_uni) {
            c->peer_opened_uni++;
        } else {
            c->peer_opened_bidi++;
        }
        c->max_streams_out = 1;
    }
    q_stream_maybe_free(c, s);
    q_pump(c);
}

/* ---------- H3 client request / server response ---------- */

/* parse "name: value" lines from HTTP/1.1 header text
   into fields; returns count or -1 */
static int q_parse_header_lines(const u8 *text, int len,
                                struct q_field *fields,
                                int max_fields,
                                char (*names)[64],
                                int skip_host,
                                char *host_out, int host_cap)
{
    int at = 0, n = 0;
    while (at < len) {
        int line_end = at, colon = -1, i;
        while (line_end < len && text[line_end] != '\n')
            line_end++;
        for (i = at; i < line_end; i++)
            if (text[i] == ':') {
                colon = i;
                break;
            }
        if (colon > at) {
            int name_len = colon - at;
            int vstart = colon + 1, vend = line_end;
            while (vstart < vend &&
                   (text[vstart] == ' ' ||
                    text[vstart] == '\t'))
                vstart++;
            while (vend > vstart &&
                   (text[vend - 1] == '\r' ||
                    text[vend - 1] == ' ' ||
                    text[vend - 1] == '\t'))
                vend--;
            if (name_len > 63)
                name_len = 63;
            /* FETCHMETA-S1: never write past the field
               table (extra header lines are dropped,
               not overflowed) */
            if (n >= max_fields) {
                at = line_end + 1;
                continue;
            }
            for (i = 0; i < name_len; i++) {
                char ch = (char)text[at + i];
                if (ch >= 'A' && ch <= 'Z')
                    ch = (char)(ch + 32);
                names[n][i] = ch;
            }
            names[n][name_len] = 0;
            if (skip_host &&
                q_str_eq_ci("host", (const u8 *)names[n],
                            name_len)) {
                if (host_out) {
                    int k, vl = vend - vstart;
                    if (vl > host_cap - 1)
                        vl = host_cap - 1;
                    for (k = 0; k < vl; k++)
                        host_out[k] = (char)text[vstart + k];
                    host_out[vl] = 0;
                }
            } else if (!q_str_eq_ci("connection",
                                    (const u8 *)names[n],
                                    name_len) &&
                       !q_str_eq_ci("transfer-encoding",
                                    (const u8 *)names[n],
                                    name_len) &&
                       !q_str_eq_ci("keep-alive",
                                    (const u8 *)names[n],
                                    name_len) &&
                       n < max_fields) {
                fields[n].name = names[n];
                fields[n].value = text + vstart;
                fields[n].value_len = vend - vstart;
                n++;
            }
        }
        at = line_end + 1;
    }
    return n;
}

/* Send an HTTP/3 request from HTTP/1.1 request text.
   Response is synthesized into resp_buf as it arrives;
   completion is s->h3_done (poll via q_h3_poll).
   Returns stream id or -1. */
static long q_h3_request(struct q_conn *c,
                         const u8 *req, int req_len,
                         u8 *resp_buf, int resp_cap)
{
    char method[16], path[512], host[256];
    int at = 0, i, hdr_end = -1, body_at;
    struct q_field fields[40];
    char names[40][64];
    int nfields = 0;
    u64 sid;
    struct q_stream *s;
    u8 block[Q_HDRBLOCK_CAP], enc[2048];
    int block_len, enc_len = 0;
    if (c->state != 2)
        return -1;
    /* request line */
    i = 0;
    while (at < req_len && req[at] != ' ' && i < 15)
        method[i++] = (char)req[at++];
    method[i] = 0;
    while (at < req_len && req[at] == ' ')
        at++;
    i = 0;
    while (at < req_len && req[at] != ' ' && i < 511)
        path[i++] = (char)req[at++];
    path[i] = 0;
    while (at < req_len && req[at] != '\n')
        at++;
    at++;
    for (i = at; i + 3 < req_len; i++) {
        if (req[i] == '\r' && req[i + 1] == '\n' &&
            req[i + 2] == '\r' && req[i + 3] == '\n') {
            hdr_end = i;
            break;
        }
        if (req[i] == '\n' && req[i + 1] == '\n') {
            hdr_end = i;
            break;
        }
    }
    if (hdr_end < 0)
        return -1;
    body_at = hdr_end;
    while (body_at < req_len &&
           (req[body_at] == '\r' || req[body_at] == '\n'))
        body_at++;
    host[0] = 0;
    fields[nfields].name = ":method";
    fields[nfields].value = (const u8 *)method;
    fields[nfields].value_len = q_slen(method);
    nfields++;
    fields[nfields].name = ":scheme";
    fields[nfields].value = (const u8 *)"https";
    fields[nfields].value_len = 5;
    nfields++;
    /* authority placeholder patched after Host parse:
       reserve slot 2 */
    fields[nfields].name = ":authority";
    fields[nfields].value = (const u8 *)host;
    fields[nfields].value_len = 0;
    nfields++;
    fields[nfields].name = ":path";
    fields[nfields].value = (const u8 *)path;
    fields[nfields].value_len = q_slen(path);
    nfields++;
    {
        int extra = q_parse_header_lines(
            req + at, hdr_end - at, fields + nfields,
            40 - nfields, names + nfields, 1, host,
            sizeof host);
        if (extra < 0)
            return -1;
        nfields += extra;
    }
    if (!host[0] && c->cfg->server_name) {
        int k;
        for (k = 0; c->cfg->server_name[k] && k < 255; k++)
            host[k] = c->cfg->server_name[k];
        host[k] = 0;
    }
    fields[2].value_len = q_slen(host);
    sid = q_open_stream(c, 0);
    if (sid == (u64)-1)
        return -1;
    if (c->goaway_recv && sid >= c->goaway_recv_id) {
        struct q_stream *gs = q_stream_find(c, sid);
        if (gs) {
            gs->h3_refused = 1;
            gs->h3_done = 1;
        }
        return (long)sid;
    }
    s = q_stream_find(c, sid);
    s->h3_kind = 0;
    s->resp_buf = resp_buf;
    s->resp_cap = resp_cap;
    s->resp_len = 0;
    block_len = q_qpack_encode(c, fields, nfields, block,
                               sizeof block, enc,
                               sizeof enc, &enc_len);
    if (block_len < 0)
        return -1;
    q_h3_send_encoder(c, enc, enc_len);
    if (q_h3_write_frame(c, s, H3_FRAME_HEADERS, block,
                         block_len, 0) != 0)
        return -1;
    if (body_at < req_len) {
        if (q_h3_write_frame(c, s, H3_FRAME_DATA,
                             req + body_at,
                             req_len - body_at, 1) != 0)
            return -1;
    } else {
        s->tx_fin = 1;
        q_pump(c);
    }
    return (long)sid;
}

/* poll a client request stream: 1 done, 0 pending,
   -1 error/refused; resp_len via out param */
static int q_h3_poll(struct q_conn *c, u64 sid,
                     int *resp_len, int *status)
{
    struct q_stream *s = q_stream_find(c, sid);
    if (!s)
        return -1;
    if (resp_len)
        *resp_len = s->resp_len;
    if (status)
        *status = s->status;
    if (s->h3_refused)
        return -1;
    if (s->h3_done) {
        int rc = s->h3_err ? -1 : 1;
        s->h3_polled = 1;
        q_stream_maybe_free(c, s);
        return rc;
    }
    if (c->state >= 3)
        return -1;
    return 0;
}

static const u8 *q_h3_request_body(struct q_conn *c, u64 sid,
                                   int *len)
{
    struct q_stream *s = q_stream_find(c, sid);
    if (!s) {
        *len = 0;
        return (const u8 *)"";
    }
    *len = s->req_body_len;
    return s->blocked_hdr;
}

/* server response; hdr_text is "name: value\n" lines.
   fin=0 keeps the stream open (WT accept). */
static int q_h3_respond(struct q_conn *c, u64 sid,
                        int status, const char *hdr_text,
                        const u8 *body, int body_len,
                        int fin)
{
    struct q_stream *s = q_stream_find(c, sid);
    struct q_field fields[24];
    char names[24][64];
    char status_str[8], cl_str[24];
    int nfields = 0, i, v;
    u8 block[Q_HDRBLOCK_CAP], enc[2048];
    int block_len, enc_len = 0;
    if (!s)
        return -1;
    v = status;
    status_str[0] = (char)('0' + v / 100);
    status_str[1] = (char)('0' + (v / 10) % 10);
    status_str[2] = (char)('0' + v % 10);
    status_str[3] = 0;
    fields[nfields].name = ":status";
    fields[nfields].value = (const u8 *)status_str;
    fields[nfields].value_len = 3;
    nfields++;
    if (hdr_text) {
        int extra = q_parse_header_lines(
            (const u8 *)hdr_text, q_slen(hdr_text),
            fields + nfields, 24 - nfields,
            names + nfields, 0, 0, 0);
        if (extra > 0)
            nfields += extra;
    }
    if (fin && nfields < 24) {
        /* content-length */
        char rev[24];
        int rn = 0, cn = 0;
        v = body_len;
        if (v == 0)
            rev[rn++] = '0';
        while (v > 0) {
            rev[rn++] = (char)('0' + v % 10);
            v /= 10;
        }
        for (i = rn - 1; i >= 0; i--)
            cl_str[cn++] = rev[i];
        cl_str[cn] = 0;
        fields[nfields].name = "content-length";
        fields[nfields].value = (const u8 *)cl_str;
        fields[nfields].value_len = cn;
        nfields++;
    }
    block_len = q_qpack_encode(c, fields, nfields, block,
                               sizeof block, enc,
                               sizeof enc, &enc_len);
    if (block_len < 0)
        return -1;
    q_h3_send_encoder(c, enc, enc_len);
    if (q_h3_write_frame(c, s, H3_FRAME_HEADERS, block,
                         block_len, 0) != 0)
        return -1;
    if (body_len > 0) {
        if (q_h3_write_frame(c, s, H3_FRAME_DATA, body,
                             body_len, fin) != 0)
            return -1;
    } else if (fin) {
        s->tx_fin = 1;
        q_pump(c);
    }
    return 0;
}

/* ---------- WebTransport API ---------- */

static long q_wt_connect(struct q_conn *c,
                         const char *authority,
                         const char *path)
{
    struct q_field fields[5];
    u64 sid;
    struct q_stream *s;
    u8 block[Q_HDRBLOCK_CAP], enc[2048];
    int block_len, enc_len = 0;
    if (c->state != 2)
        return -1;
    fields[0].name = ":method";
    fields[0].value = (const u8 *)"CONNECT";
    fields[0].value_len = 7;
    fields[1].name = ":protocol";
    fields[1].value = (const u8 *)"webtransport";
    fields[1].value_len = 12;
    fields[2].name = ":scheme";
    fields[2].value = (const u8 *)"https";
    fields[2].value_len = 5;
    fields[3].name = ":authority";
    fields[3].value = (const u8 *)authority;
    fields[3].value_len = q_slen(authority);
    fields[4].name = ":path";
    fields[4].value = (const u8 *)path;
    fields[4].value_len = q_slen(path);
    sid = q_open_stream(c, 0);
    if (sid == (u64)-1)
        return -1;
    s = q_stream_find(c, sid);
    s->h3_kind = 7;
    s->wt_session = sid;
    block_len = q_qpack_encode(c, fields, 5, block,
                               sizeof block, enc,
                               sizeof enc, &enc_len);
    if (block_len < 0)
        return -1;
    q_h3_send_encoder(c, enc, enc_len);
    if (q_h3_write_frame(c, s, H3_FRAME_HEADERS, block,
                         block_len, 0) != 0)
        return -1;
    return (long)sid;
}

static long q_wt_open_stream(struct q_conn *c, u64 session,
                             int uni)
{
    u64 sid = q_open_stream(c, uni);
    struct q_stream *s;
    u8 hdr[16];
    int at = 0;
    if (sid == (u64)-1)
        return -1;
    s = q_stream_find(c, sid);
    s->h3_kind = uni ? 5 : 6;
    s->wt_session = session;
    s->wt_hdr_done = 1;
    at = q_put_varint(hdr, sizeof hdr, at,
                      uni ? 0x54 : 0x41);
    at = q_put_varint(hdr, sizeof hdr, at, session);
    q_stream_write(c, s, hdr, at, 0);
    return (long)sid;
}

static int q_wt_write(struct q_conn *c, u64 sid,
                      const u8 *data, int len, int fin)
{
    struct q_stream *s = q_stream_find(c, sid);
    if (!s)
        return -1;
    return q_stream_write(c, s, data, len, fin);
}

static int q_wt_close_session(struct q_conn *c, u64 sid,
                              u32 code, const char *reason)
{
    struct q_stream *s = q_stream_find(c, sid);
    u8 capsule[128];
    int at = 0, rl = q_slen(reason);
    if (!s)
        return -1;
    if (rl > 100)
        rl = 100;
    at = q_put_varint(capsule, sizeof capsule, at, 0x2843);
    at = q_put_varint(capsule, sizeof capsule, at,
                      (u64)(4 + rl));
    capsule[at++] = (u8)(code >> 24);
    capsule[at++] = (u8)(code >> 16);
    capsule[at++] = (u8)(code >> 8);
    capsule[at++] = (u8)code;
    q_memcpy(capsule + at, (const u8 *)reason, rl);
    at += rl;
    return q_stream_write(c, s, capsule, at, 1);
}

#endif /* QUIC_H */
