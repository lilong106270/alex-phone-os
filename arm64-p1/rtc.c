/* RTC-S1 + RTC-S3: WebRTC DataChannel + media tracks
 * subset (BUILD_UI only).
 *
 * What is real here, end to end, in the guest:
 *   - SDP offer/answer generation + parsing:
 *     m=application (mid 0) + m=audio/m=video sections
 *     (ice-ufrag/pwd, fingerprint, setup, mid, sctp-port,
 *     max-message-size, candidates, rtpmap, ssrc, msid).
 *   - ICE (RFC 8445 subset): host candidates, srflx via a
 *     configured STUN server when UDP reaches it, candidate
 *     parsing (host/srflx/relay), connectivity checks with
 *     STUN binding requests (MESSAGE-INTEGRITY HMAC-SHA1 +
 *     FINGERPRINT), aggressive nomination by the
 *     controlling agent, triggered checks.
 *   - DTLS 1.2 (RFC 6347) with
 *     TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, self-signed
 *     P-256 certificate generated per PeerConnection,
 *     fingerprint verified against the SDP, extended
 *     master secret, HelloVerifyRequest cookie.  Both
 *     client and server roles.  use_srtp negotiated
 *     (SRTP_AES128_CM_HMAC_SHA1_80).
 *   - RTC-S3 media: addTrack/addTransceiver (VP8 video
 *     PT96 + Opus audio PT111, bundle, rtcp-mux), SDP
 *    m=audio/m=video sections, RTP packetization
 *    (RFC 7741 VP8 descriptor subset / RFC 7587 Opus),
 *    SRTP AES-CM + HMAC-SHA1-80 (RFC 3711, session keys
 *    via RFC 5764 DTLS-SRTP exporter), SRTCP SR/RR/PLI,
 *    receiver VP8 decode (shared ui.c decoder instance,
 *    keyframe-reset; inter frames only continuing the
 *    last stream - stated) + Opus decode to PCM stats,
 *    ontrack, replaceTrack, getStats subset.  Sender
 *    sources are the RECORD-S1 simulated camera/mic or
 *    canvas.captureStream tracks; encoding reuses the
 *    ENCODER-S1 intra-only VP8 / CELT-only Opus cores
 *    (stated).  Remote audio is decoded and measured,
 *    not played to the speaker (stated).  Renegotiation
 *    after connect, simulcast, RTX/FEC, TURN relay and
 *    real-public-network ICE are not done (stated);
 *    addTrack after the first offer/answer needs a new
 *     offer to take effect on the wire.
 *   - SCTP (RFC 4960 subset) over DTLS: INIT/INIT-ACK/
 *     COOKIE, DATA with fragmentation, SACK, retransmit,
 *     HEARTBEAT, stream reset (RE-CONFIG) for channel
 *     close; DCEP (RFC 8832) open/ack.  Ordered reliable
 *     delivery; ordered=false channels are accepted and
 *     delivered in TSN order (conformant, stated).
 *     maxRetransmits/maxPacketLifeTime are rejected.
 *   - RTCPeerConnection / RTCDataChannel /
 *     RTCSessionDescription / RTCIceCandidate JS API
 *     subset (see the API section below).
 *
 * Transport: datagrams go over the guest UDP stack
 * (ui.c bridge) to the selected remote candidate.  When
 * the remote candidate is another PeerConnection in the
 * same page (same guest address, its local port), the
 * datagram is delivered in-process -- the loopback pair
 * case every browser test-suite uses; the ICE/DTLS/SCTP
 * bytes are identical either way.  In this sandbox the
 * host refuses every UDP sendto, so a host-side peer
 * cannot be reached from the guest here; that leg is
 * environment-listed, never claimed (CHECKPOINT RTC-S1).
 *
 * Caps, stated: 4 PeerConnections/page, 4 data channels
 * per PC, 4 transceivers per PC, message <= 8 KiB,
 * SDP <= 6 KiB, video <= 640x480.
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
#include "tls.h" /* sha256/prf/aes-gcm/x25519/p256 primitives */
#include "encoder.h"   /* ENCODER-S1 VP8/Opus cores */
#include "mediadec.h"  /* Opus packet decode */

extern u64 js_host_millis(void);
extern void js_host_marker(const char *text);
extern void js_burst_call(void (*fn)(void *), void *arg);
/* ui.c UDP bridge (BUILD_UI network stack) */
extern unsigned js_host_rtc_local_ip(void);
extern int js_host_rtc_udp_send(int sport, unsigned dst,
                                int dport,
                                const unsigned char *data,
                                int len);
extern int js_host_rtc_udp_poll(int lport, unsigned *src,
                                int *sport,
                                unsigned char *buf, int cap);
extern void js_host_rtc_rng(unsigned char *buf, int len);
/* record.c track/stream bridges (RTC-S3) */
extern int record_track_index(JSValue v);
extern int record_stream_index(JSValue v);
extern JSValue record_track_obj(JSContext *ctx, int idx);
extern JSValue record_stream_obj(JSContext *ctx, int idx);
extern int record_track_info(int idx, int *kind, int *w,
    int *h, int *fps, int *enabled, int *ended,
    int *source);
extern const char *record_track_id(int idx);
extern const char *record_stream_id(int idx);
extern int record_track_frame_rgba(int idx, int frame_idx,
    unsigned char *dst, int w, int h);
extern int record_track_pcm(int idx, long sample0,
    short *pcm, int frames);
extern int record_remote_track_new(JSContext *ctx, int kind,
    const char *label, int *stream_out);
extern void record_remote_frame(int idx,
    const unsigned short *rgb565, int stride_px, int w,
    int h);
extern void record_remote_pcm(int idx, const short *pcm,
                              int frames);
extern void record_remote_stats(int idx, long *frames,
                                long *samples, double *rms);
extern void record_track_end(JSContext *ctx, int idx);
/* ui.c shared VP8 decoder (RTC-S3) */
extern int rtc_vp8_decode(int owner,
    const unsigned char *data, int len,
    unsigned short *rgb565, int stride_px, int *w, int *h);

#define RTC_MAXPC 4
#define RTC_MAXCH 4
#define RTC_MAXMSG 8192
#define RTC_SDP_MAX 6144
#define RTC_INBOX 24
#define RTC_DGRAM_MAX 1500
#define RTC_MAXTR 4    /* transceivers per PC */
#define RTC_PT_VIDEO 96
#define RTC_PT_AUDIO 111

static u16 get16(const u8 *p) { return (u16)((p[0] << 8) | p[1]); }
static u32 get32(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) |
           ((u32)p[2] << 8) | p[3];
}
static void put16(u8 *p, u16 v) { p[0] = v >> 8; p[1] = v; }
static void put32(u8 *p, u32 v)
{
    p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}
static void put24(u8 *p, u32 v)
{
    p[0] = v >> 16; p[1] = v >> 8; p[2] = v;
}
static u32 get24(const u8 *p)
{
    return ((u32)p[0] << 16) | ((u32)p[1] << 8) | p[2];
}
static void ip_str(u32 ip, char *out)
{
    sprintf(out, "%u.%u.%u.%u", (ip >> 24) & 255,
            (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}
static int ip_parse(const char *s, u32 *out)
{
    u32 v = 0;
    int part, digits;
    for (part = 0; part < 4; part++) {
        int n = 0;
        digits = 0;
        while (*s >= '0' && *s <= '9') {
            n = n * 10 + (*s - '0');
            if (n > 255) return -1;
            s++; digits++;
        }
        if (!digits) return -1;
        v = (v << 8) | (u32)n;
        if (part < 3) {
            if (*s != '.') return -1;
            s++;
        }
    }
    if (*s) return -1;
    *out = v;
    return 0;
}

/* ---------- SHA-1 + HMAC-SHA1 (STUN integrity) ---------- */
typedef struct { u32 h[5]; u64 len; u8 buf[64]; int n; } sha1_ctx;
static u32 rol32(u32 x, int n) { return (x << n) | (x >> (32 - n)); }
static void sha1_block(u32 h[5], const u8 *p)
{
    u32 w[80];
    int i;
    for (i = 0; i < 16; i++) w[i] = get32(p + 4 * i);
    for (i = 16; i < 80; i++)
        w[i] = rol32(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
    {
        u32 a=h[0],b=h[1],c=h[2],d=h[3],e=h[4];
        for (i = 0; i < 80; i++) {
            u32 f, k, t;
            if (i < 20)      { f = (b & c) | (~b & d); k = 0x5a827999; }
            else if (i < 40) { f = b ^ c ^ d;          k = 0x6ed9eba1; }
            else if (i < 60) { f = (b&c)|(b&d)|(c&d);  k = 0x8f1bbcdc; }
            else             { f = b ^ c ^ d;          k = 0xca62c1d6; }
            t = rol32(a,5) + f + e + k + w[i];
            e=d; d=c; c=rol32(b,30); b=a; a=t;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e;
    }
}
static void sha1_init(sha1_ctx *c)
{
    c->h[0]=0x67452301; c->h[1]=0xefcdab89; c->h[2]=0x98badcfe;
    c->h[3]=0x10325476; c->h[4]=0xc3d2e1f0; c->len=0; c->n=0;
}
static void sha1_update(sha1_ctx *c, const u8 *p, int len)
{
    c->len += (u64)len;
    while (len > 0) {
        int take = 64 - c->n;
        if (take > len) take = len;
        memcpy(c->buf + c->n, p, take);
        c->n += take; p += take; len -= take;
        if (c->n == 64) { sha1_block(c->h, c->buf); c->n = 0; }
    }
}
static void sha1_final(sha1_ctx *c, u8 out[20])
{
    u64 bits = c->len * 8;
    u8 pad = 0x80;
    int i;
    sha1_update(c, &pad, 1);
    pad = 0;
    while (c->n != 56) sha1_update(c, &pad, 1);
    {
        u8 lb[8];
        for (i = 0; i < 8; i++) lb[i] = (u8)(bits >> (56 - 8*i));
        /* feed length without counting it */
        for (i = 0; i < 8; i++) {
            c->buf[c->n++] = lb[i];
            if (c->n == 64) { sha1_block(c->h, c->buf); c->n = 0; }
        }
    }
    for (i = 0; i < 5; i++) put32(out + 4*i, c->h[i]);
}
static void hmac_sha1(const u8 *key, int klen, const u8 *msg,
                      int mlen, u8 out[20])
{
    u8 k0[64], pad[64];
    sha1_ctx c;
    int i;
    memset(k0, 0, 64);
    if (klen > 64) {
        sha1_init(&c); sha1_update(&c, key, klen);
        sha1_final(&c, k0);
    } else memcpy(k0, key, klen);
    for (i = 0; i < 64; i++) pad[i] = k0[i] ^ 0x36;
    sha1_init(&c); sha1_update(&c, pad, 64);
    sha1_update(&c, msg, mlen); sha1_final(&c, out);
    for (i = 0; i < 64; i++) pad[i] = k0[i] ^ 0x5c;
    sha1_init(&c); sha1_update(&c, pad, 64);
    sha1_update(&c, out, 20); sha1_final(&c, out);
}

/* ---------- SRTP (RFC 3711) primitives ----------
 * AES-128 Counter Mode + HMAC-SHA1-80, the
 * SRTP_AES128_CM_HMAC_SHA1_80 profile negotiated via
 * DTLS use_srtp.  Session-key KDF verified against
 * the RFC 3711 Appendix B.3 vectors on the host
 * (master E1F97A0D.../salt 0EC675AD... ->
 * enc C61E7A93..., auth CEBE321F..., salt
 * 30CBBC08...). */
static void hmac_sha1_2(const u8 *key, int klen,
                        const u8 *m1, int l1,
                        const u8 *m2, int l2, u8 out[20])
{
    u8 k0[64], pad[64];
    sha1_ctx c;
    int i;
    memset(k0, 0, 64);
    if (klen > 64) {
        sha1_init(&c); sha1_update(&c, key, klen);
        sha1_final(&c, k0);
    } else memcpy(k0, key, klen);
    for (i = 0; i < 64; i++) pad[i] = k0[i] ^ 0x36;
    sha1_init(&c); sha1_update(&c, pad, 64);
    sha1_update(&c, m1, l1);
    if (m2 && l2 > 0) sha1_update(&c, m2, l2);
    sha1_final(&c, out);
    for (i = 0; i < 64; i++) pad[i] = k0[i] ^ 0x5c;
    sha1_init(&c); sha1_update(&c, pad, 64);
    sha1_update(&c, out, 20); sha1_final(&c, out);
}
/* RFC 3711 4.3.1: IV = master_salt with byte 7 XORed
   by the label, low 16 bits are the block counter. */
static void srtp_kdf(const u8 *mk, const u8 *ms, int label,
                     u8 *out, int n)
{
    tls_aes_ctx aes;
    u8 iv[16];
    int done = 0;
    tls_aes_expand(&aes, mk, 16);
    memcpy(iv, ms, 14);
    iv[7] ^= (u8)label;
    iv[14] = 0; iv[15] = 0;
    while (done < n) {
        u8 ks[16];
        int take = n - done > 16 ? 16 : n - done;
        tls_aes_encrypt(&aes, iv, ks);
        memcpy(out + done, ks, take);
        done += take;
        if (++iv[15] == 0) iv[14]++;
    }
}
static void srtp_session_keys(const u8 *mk, const u8 *ms,
                              int rtcp, u8 enc[16],
                              u8 auth[20], u8 salt[14])
{
    srtp_kdf(mk, ms, rtcp ? 3 : 0, enc, 16);
    srtp_kdf(mk, ms, rtcp ? 4 : 1, auth, 20);
    srtp_kdf(mk, ms, rtcp ? 5 : 2, salt, 14);
}
/* AES-CM keystream XOR (encrypt == decrypt).
   IV = (salt << 16) XOR (ssrc << 64) XOR (index << 16),
   48-bit index = index_hi<<32 | index_lo; RTP passes
   hi=ROC>>16, lo=(ROC<<16)|SEQ; SRTCP hi=0,
   lo=SRTCP index. */
static void srtp_crypt(const u8 *key, const u8 *salt,
                       u32 ssrc, u32 index_hi, u32 index_lo,
                       u8 *data, int len)
{
    tls_aes_ctx aes;
    u8 iv[16];
    int i, done = 0;
    tls_aes_expand(&aes, key, 16);
    memcpy(iv, salt, 14);
    iv[14] = 0; iv[15] = 0;
    iv[4] ^= (u8)(ssrc >> 24);
    iv[5] ^= (u8)(ssrc >> 16);
    iv[6] ^= (u8)(ssrc >> 8);
    iv[7] ^= (u8)ssrc;
    /* 48-bit index into bytes 8..13 */
    iv[8] ^= (u8)(index_hi >> 8);
    iv[9] ^= (u8)index_hi;
    iv[10] ^= (u8)(index_lo >> 24);
    iv[11] ^= (u8)(index_lo >> 16);
    iv[12] ^= (u8)(index_lo >> 8);
    iv[13] ^= (u8)index_lo;
    while (done < len) {
        u8 ks[16];
        int take = len - done > 16 ? 16 : len - done;
        tls_aes_encrypt(&aes, iv, ks);
        for (i = 0; i < take; i++)
            data[done + i] ^= ks[i];
        done += take;
        /* counter: low 16 bits */
        if (++iv[15] == 0) iv[14]++;
    }
}

/* ---------- CRC32 (STUN fingerprint) + CRC32C (SCTP) ---- */
static u32 crc32_gen(const u8 *p, int len, u32 poly)
{
    u32 crc = 0xFFFFFFFFu;
    int i, j;
    for (i = 0; i < len; i++) {
        crc ^= p[i];
        for (j = 0; j < 8; j++)
            crc = (crc >> 1) ^ (poly & (u32)-(int)(crc & 1));
    }
    return crc ^ 0xFFFFFFFFu;
}
static u32 rtc_crc32(const u8 *p, int len)
{ return crc32_gen(p, len, 0xEDB88320u); }
static u32 rtc_crc32c(const u8 *p, int len)
{ return crc32_gen(p, len, 0x82F63B78u); }

/* ---------- ECDSA P-256 sign + self-signed cert ---------- */
static int ecdsa_sign_sha256(const u8 priv[32], const u8 hash[32],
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
        js_host_rtc_rng(rnd, 32);
        tls_p256_keypair(rnd, kpriv, kpub);
        tls_u256_from_bytes(&k, kpriv);
        tls_u256_from_bytes(&r, kpub + 1);
        if (tls_u256_cmp(&r, &n) >= 0) {
            tls_u256 t2;
            tls_u256_submod(&t2, &r, &n, &n);
            tls_u256_copy(&r, &t2);
        }
        if (tls_u256_iszero(&r)) continue;
        tls_u256_mulmod(&t, &r, &d, &n);
        tls_u256_addmod(&s, &z, &t, &n);
        tls_u256_invmod(&t, &k, &n);
        tls_u256_mulmod(&s, &s, &t, &n);
        if (tls_u256_iszero(&s)) continue;
        tls_u256_to_bytes(&r, r_out);
        tls_u256_to_bytes(&s, s_out);
        return 0;
    }
    return -1;
}
/* DER helpers: append into buf at *off */
static void der_len(u8 *buf, int *off, int len)
{
    if (len < 128) buf[(*off)++] = (u8)len;
    else if (len < 256) {
        buf[(*off)++] = 0x81; buf[(*off)++] = (u8)len;
    } else {
        buf[(*off)++] = 0x82;
        buf[(*off)++] = (u8)(len >> 8); buf[(*off)++] = (u8)len;
    }
}
static void der_tlv(u8 *buf, int *off, u8 tag, const u8 *val, int len)
{
    buf[(*off)++] = tag;
    der_len(buf, off, len);
    memcpy(buf + *off, val, len);
    *off += len;
}
static int der_int(u8 *buf, int *off, const u8 *be, int len)
{
    int start = *off, i = 0;
    while (i < len - 1 && be[i] == 0 && !(be[i+1] & 0x80)) i++;
    buf[(*off)++] = 0x02;
    if (be[i] & 0x80) {
        der_len(buf, off, len - i + 1);
        buf[(*off)++] = 0;
    } else der_len(buf, off, len - i);
    memcpy(buf + *off, be + i, len - i);
    *off += len - i;
    return *off - start;
}
/* Build a self-signed P-256 cert; returns DER length. */
static int rtc_make_cert(const u8 priv[32], const u8 pub[65],
                         u8 *out, int cap)
{
    static const u8 alg_ecdsa_sha256[] = {
        0x30,0x0a,0x06,0x08,0x2a,0x86,0x48,0xce,0x3d,0x04,0x03,0x02 };
    static const u8 alg_ec_pubkey[] = {
        0x30,0x13,0x06,0x07,0x2a,0x86,0x48,0xce,0x3d,0x02,0x01,
        0x06,0x08,0x2a,0x86,0x48,0xce,0x3d,0x03,0x01,0x07 };
    static const u8 name_cn[] = {
        0x30,0x1c,0x31,0x1a,0x30,0x18,0x06,0x03,0x55,0x04,0x03,
        0x0c,0x11,'A','l','e','x','P','h','o','n','e','O','S',
        ' ','W','e','b','R','T','C' };
    u8 tbs[512], spki[128], validity[64], sig[80];
    int toff = 0, soff = 0, voff = 0, sigoff = 0;
    u8 serial[8], hash[32], r[32], s[32];
    js_host_rtc_rng(serial, 8);
    serial[0] &= 0x7f;
    if (!serial[0]) serial[0] = 1;
    /* SPKI */
    {
        u8 bits[66];
        bits[0] = 0;
        memcpy(bits + 1, pub, 65);
        memcpy(spki, alg_ec_pubkey, sizeof alg_ec_pubkey);
        soff = sizeof alg_ec_pubkey;
        der_tlv(spki, &soff, 0x03, bits, 66);
        /* wrap in SEQUENCE */
        memmove(spki + 2, spki, soff);
        spki[0] = 0x30; spki[1] = (u8)soff;
        soff += 2;
    }
    /* validity 2025..2035 */
    der_tlv(validity, &voff, 0x17,
            (const u8 *)"250101000000Z", 13);
    der_tlv(validity, &voff, 0x17,
            (const u8 *)"350101000000Z", 13);
    memmove(validity + 2, validity, voff);
    validity[0] = 0x30; validity[1] = (u8)voff;
    voff += 2;
    /* TBS */
    {
        u8 ver[3] = { 0xa0, 0x03, 0x02 };
        u8 ver2[2] = { 0x01, 0x02 };
        memcpy(tbs + toff, ver, 3); toff += 3;
        memcpy(tbs + toff, ver2, 2); toff += 2;
    }
    der_int(tbs, &toff, serial, 8);
    memcpy(tbs + toff, alg_ecdsa_sha256, sizeof alg_ecdsa_sha256);
    toff += sizeof alg_ecdsa_sha256;
    memcpy(tbs + toff, name_cn, sizeof name_cn);
    toff += sizeof name_cn;
    memcpy(tbs + toff, validity, voff); toff += voff;
    memcpy(tbs + toff, name_cn, sizeof name_cn);
    toff += sizeof name_cn;
    memcpy(tbs + toff, spki, soff); toff += soff;
    /* wrap TBS in SEQUENCE (length may exceed 127) */
    {
        u8 tmp[512];
        int o = 0;
        tmp[o++] = 0x30;
        der_len(tmp, &o, toff);
        memcpy(tmp + o, tbs, toff);
        toff += o;
        memcpy(tbs, tmp, toff);
    }
    tls_sha256(tbs, toff, hash);
    if (ecdsa_sign_sha256(priv, hash, r, s) != 0)
        return -1;
    {
        int o = 0;
        der_int(sig, &o, r, 32);
        der_int(sig, &o, s, 32);
        memmove(sig + 2, sig, o);
        sig[0] = 0x30; sig[1] = (u8)o;
        sigoff = o + 2;
    }
    {
        int total = toff + (int)sizeof alg_ecdsa_sha256 +
                    sigoff + 4;
        int o = 0;
        u8 bits[96];
        if (total > cap) return -1;
        out[o++] = 0x30;
        der_len(out, &o, total - (o + 2));
        memcpy(out + o, tbs, toff); o += toff;
        memcpy(out + o, alg_ecdsa_sha256,
               sizeof alg_ecdsa_sha256);
        o += sizeof alg_ecdsa_sha256;
        bits[0] = 0;
        memcpy(bits + 1, sig, sigoff);
        der_tlv(out, &o, 0x03, bits, sigoff + 1);
        return o;
    }
}

/* ---------- state ---------- */
struct rtc_listener { char type[24]; JSValue fn; };
struct rtc_cand {
    u32 ip; int port; int type; /* 0 host 1 srflx 2 relay */
    int priority;
};
struct rtc_msg { /* queued outbound SCTP user message */
    int used, stream, ppid, len, sent; /* sent: sent_tsn valid
       (TSN is a random u32; an int -1 sentinel breaks when
       the high bit is set -- RTC-S2) */
    u32 sent_tsn;
    u8 *data;
};
struct rtc_chan {
    int used, pc, stream, ordered, negotiated;
    int state; /* 0 connecting 1 open 2 closing 3 closed */
    int dcep_sent, dcep_acked;
    char label[64], protocol[32];
    JSValue self;
    struct rtc_listener lst[6]; int nlst;
    int binary_blob; /* binaryType: 1 blob (default) 0 arraybuffer */
    int buffered_low;
    int stream_set;
};
/* RTC-S3 transceiver: one m= section.  kind 1 video
   2 audio; dir 0 sendrecv 1 sendonly 2 recvonly
   3 inactive; cur_dir -1 until negotiated. */
struct rtc_tr {
    int used, kind, dir, cur_dir, stopped;
    char mid[8];
    /* sender */
    int track_idx;      /* record.c slot or -1 */
    int stream_idx;     /* record.c stream or -1 */
    u32 ssrc;
    u16 seq;
    u32 ts;
    int ts_started;
    struct enc_video *venc;
    struct enc_audio *aenc;
    int enc_w, enc_h;
    u64 next_ms;
    long frame_idx;
    long sample0;
    long spkts, sbytes, sframes;
    int want_key;
    u32 sroc;           /* sender rollover counter */
    u64 pli_ms;         /* last PLI sent */
    JSValue sender_obj;
    /* receiver */
    u32 r_ssrc;
    int r_track;        /* remote record.c slot or -1 */
    int r_stream;
    int ontrack_fired;
    u8 *reasm;          /* VP8 frame reassembly */
    int reasm_len, reasm_cap, reasm_active;
    u32 reasm_ts;
    u16 max_seq;
    u32 roc;
    int seq_init;
    long rpkts, rbytes, rframes, rlost, rdropped;
    u32 last_ts;
    u64 last_rx_ms;
    int pli_sent, pli_rx;
    JSValue receiver_obj;
    JSValue tr_obj;
};
struct rtc_pc {
    int used, id, closed;
    JSValue self;
    struct rtc_listener lst[8]; int nlst;
    int signaling_state; /* 0 stable 1 have-local-offer 2 have-remote-offer 3 stable 4 closed */
    int ice_state; /* 0 new 1 checking 2 connected 3 completed 4 disconnected 5 failed 6 closed */
    int gathering_state; /* 0 new 1 gathering 2 complete */
    int controlling, role_set;
    u64 tiebreaker;
    char local_ufrag[16], local_pwd[32];
    char remote_ufrag[16], remote_pwd[32];
    char local_sdp[RTC_SDP_MAX], remote_sdp[RTC_SDP_MAX];
    char local_type[16], remote_type[16];
    int have_local, have_remote;
    u8 cert_priv[32], cert_pub[65];
    u8 cert_der[640]; int cert_len;
    char local_fingerprint[96];
    char remote_fingerprint[96];
    int setup; /* 0 actpass 1 active(client) 2 passive(server) */
    int local_port;
    u32 local_ip;
    struct rtc_cand local_cands[4]; int nlocal_cands;
    struct rtc_cand remote_cands[6]; int nremote_cands;
    int pair_valid, nominated; /* selected remote */
    u32 sel_ip; int sel_port;
    int check_sent, check_done, use_candidate_rx;
    u64 ice_deadline, last_check_ms;
    u8 stun_txid[12];
    /* STUN server gathering */
    int stun_state; /* 0 none 1 waiting 2 done */
    u32 stun_ip; int stun_port;
    u64 gather_deadline;
    u8 stun_gather_txid[12];
    /* DTLS */
    int dtls_state; /* 0 idle 1 handshake 2 done 3 failed */
    int dtls_client;
    u8 my_random[32], peer_random[32];
    u8 cookie[16]; int cookie_len;
    u8 server_secret[16];
    u8 eph_priv[32], eph_pub[65]; int eph_group; /* 23 p256, 29 x25519 */
    u8 peer_cert[1024]; int peer_cert_len;
    u8 peer_ec_pub[65];
    u8 master[48];
    u8 write_key[16], read_key[16], write_iv[4], read_iv[4];
    u64 write_seq, read_seq_max;
    int write_epoch, read_epoch;
    tls_sha256_ctx transcript;
    u8 session_hash[32]; int have_session_hash;
    int hs_msg_seq, peer_hs_seq;
    u8 flight[2048]; int flight_len;
    u64 flight_deadline; int flight_tries;
    int dtls_step; /* client/server progress */
    /* SCTP */
    int sctp_state; /* 0 closed 1 cookie-wait 2 cookie-echoed 3 established */
    u32 my_vtag, peer_vtag, my_tsn, peer_tsn_next;
    u32 cum_ack; /* highest peer TSN delivered contiguously */
    int cum_valid;
    u16 out_ssn[64];
    struct rtc_msg outq[64];
    u64 rto_deadline;
    u64 heartbeat_deadline;
    u8 cookie_data[64]; int cookie_data_len;
    /* reassembly of fragmented DATA (single message) */
    u8 reasm[RTC_MAXMSG]; int reasm_len, reasm_stream,
        reasm_ppid, reasm_active;
    /* out-of-order DATA hold (by TSN) */
    struct { int used; u32 tsn; int stream, ppid, flags, len;
             u8 data[1100]; } hold[8];
    /* inbox datagrams */
    struct { int len; u32 src; int sport;
             u8 data[RTC_DGRAM_MAX]; } inbox[RTC_INBOX];
    int inbox_head, inbox_count;
    struct rtc_chan chans[RTC_MAXCH];
    /* RTC-S3 media */
    struct rtc_tr trs[RTC_MAXTR];
    int srtp_ready;
    u8 srtp_wkey[16], srtp_wsalt[14], srtp_wauth[20];
    u8 srtp_rkey[16], srtp_rsalt[14], srtp_rauth[20];
    u8 srtcp_wkey[16], srtcp_wsalt[14], srtcp_wauth[20];
    u8 srtcp_rkey[16], srtcp_rsalt[14], srtcp_rauth[20];
    u32 srtcp_index;
    u64 last_rtcp_ms;
    long rtcp_rx, rtcp_tx;
    long pair_bytes_sent, pair_bytes_recv;
    int next_stream; /* allocation parity by DTLS role */
    int check_tries;
    int ice_started;
    u32 session_id;
    u32 reset_seq;
    struct { int used; JSValue resolve, reject, value;
             int is_reject; } promises[16];
};
static struct {
    JSContext *ctx;
    struct rtc_pc pcs[RTC_MAXPC];
    int seq;
    int port_seq;
} R;
static JSClassID rtc_pc_class, rtc_chan_class, rtc_desc_class,
    rtc_cand_class;

void *rtc_live_table(int *size)
{
    *size = (int)sizeof R;
    return &R;
}
static void rtc_marker(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    js_host_marker(buf);
}

/* ---------- JS event dispatch ----------
 * Events are queued as plain descriptions and fired from
 * rtc_tick (host context) through js_burst_call, the
 * js_ws_event discipline.  Handler property first, then
 * addEventListener listeners in registration order. */
struct rtc_event {
    int pc, chan; /* chan -1 = peer connection event */
    char type[28];
    int kind; /* 0 plain 1 candidate 2 channel 3 message-text
                 4 message-binary 5 track */
    char *data; int dlen;
    int cand_pc; /* candidate fields */
    u32 cand_ip; int cand_port, cand_type, cand_prio;
    int new_chan_stream;
    int tr_idx; /* kind 5: transceiver index */
};
#define RTC_EVQ 64
static struct {
    struct rtc_event events[RTC_EVQ];
    int head, count;
} rtc_evq_state;
#define rtc_evq rtc_evq_state.events
#define rtc_evq_head rtc_evq_state.head
#define rtc_evq_count rtc_evq_state.count
void *rtc_evq_table(int *size)
{
    *size = (int)sizeof rtc_evq_state;
    return &rtc_evq_state;
}
static void rtc_queue_event(struct rtc_event *ev)
{
    if (rtc_evq_count >= RTC_EVQ) {
        if (ev->data) free(ev->data);
        rtc_marker("rtc event queue full type=%s", ev->type);
        return;
    }
    rtc_evq[(rtc_evq_head + rtc_evq_count) % RTC_EVQ] = *ev;
    rtc_evq_count++;
}
static void rtc_fire_simple(int pc, int chan, const char *type)
{
    struct rtc_event ev;
    memset(&ev, 0, sizeof ev);
    ev.pc = pc; ev.chan = chan;
    snprintf(ev.type, sizeof ev.type, "%s", type);
    rtc_queue_event(&ev);
}
static JSValue rtc_cand_obj(JSContext *ctx, struct rtc_pc *pc,
                            u32 ip, int port, int type,
                            int prio);
static JSValue rtc_chan_obj(JSContext *ctx, struct rtc_pc *pc,
                            struct rtc_chan *ch);
struct rtc_dispatch_job { struct rtc_event ev; };
static void rtc_dispatch_body(void *arg)
{
    struct rtc_dispatch_job *job = arg;
    struct rtc_event *ev = &job->ev;
    JSContext *ctx = R.ctx;
    struct rtc_pc *pc;
    JSValue target, event, handler;
    struct rtc_listener *lst;
    int nlst, i;
    char onname[40];
    if (!ctx || ev->pc < 0 || ev->pc >= RTC_MAXPC)
        goto done;
    pc = &R.pcs[ev->pc];
    if (!pc->used)
        goto done;
    if (ev->chan >= 0) {
        struct rtc_chan *ch = &pc->chans[ev->chan];
        if (!ch->used) goto done;
        target = JS_DupValue(ctx, ch->self);
        lst = ch->lst; nlst = ch->nlst;
    } else {
        target = JS_DupValue(ctx, pc->self);
        lst = pc->lst; nlst = pc->nlst;
    }
    event = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, event, "type",
                      JS_NewString(ctx, ev->type));
    JS_SetPropertyStr(ctx, event, "target",
                      JS_DupValue(ctx, target));
    JS_SetPropertyStr(ctx, event, "currentTarget",
                      JS_DupValue(ctx, target));
    if (ev->kind == 1) { /* icecandidate */
        if (ev->cand_port > 0)
            JS_SetPropertyStr(ctx, event, "candidate",
                rtc_cand_obj(ctx, pc, ev->cand_ip,
                             ev->cand_port, ev->cand_type,
                             ev->cand_prio));
        else
            JS_SetPropertyStr(ctx, event, "candidate",
                              JS_NULL);
    } else if (ev->kind == 2) { /* datachannel */
        int ci;
        for (ci = 0; ci < RTC_MAXCH; ci++)
            if (pc->chans[ci].used &&
                pc->chans[ci].stream == ev->new_chan_stream)
                break;
        if (ci < RTC_MAXCH)
            JS_SetPropertyStr(ctx, event, "channel",
                JS_DupValue(ctx, pc->chans[ci].self));
    } else if (ev->kind == 5) { /* track */
        struct rtc_tr *tr = &pc->trs[ev->tr_idx];
        JSValue streams = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, event, "track",
            record_track_obj(ctx, tr->r_track));
        if (tr->r_stream >= 0)
            JS_SetPropertyUint32(ctx, streams, 0,
                record_stream_obj(ctx, tr->r_stream));
        JS_SetPropertyStr(ctx, event, "streams", streams);
        JS_SetPropertyStr(ctx, event, "receiver",
            JS_DupValue(ctx, tr->receiver_obj));
        JS_SetPropertyStr(ctx, event, "transceiver",
            JS_DupValue(ctx, tr->tr_obj));
    } else if (ev->kind == 3) {
        JS_SetPropertyStr(ctx, event, "data",
            JS_NewStringLen(ctx, ev->data ? ev->data : "",
                            ev->dlen));
    } else if (ev->kind == 4) {
        struct rtc_chan *ch = &pc->chans[ev->chan];
        if (ch->binary_blob) {
            /* Blob constructor via global (CANVAS-S2) */
            JSValue glob = JS_GetGlobalObject(ctx);
            JSValue ctor = JS_GetPropertyStr(ctx, glob, "Blob");
            JSValue part = JS_NewArrayBufferCopy(
                ctx, (const u8 *)ev->data, ev->dlen);
            JSValue parts = JS_NewArray(ctx);
            JSValue blob;
            JS_SetPropertyUint32(ctx, parts, 0, part);
            blob = JS_CallConstructor(ctx, ctor, 1, &parts);
            JS_FreeValue(ctx, parts);
            JS_FreeValue(ctx, ctor);
            JS_FreeValue(ctx, glob);
            if (JS_IsException(blob)) {
                JS_FreeValue(ctx, blob);
                blob = JS_NewArrayBufferCopy(
                    ctx, (const u8 *)ev->data, ev->dlen);
            }
            JS_SetPropertyStr(ctx, event, "data", blob);
        } else {
            JS_SetPropertyStr(ctx, event, "data",
                JS_NewArrayBufferCopy(ctx,
                    (const u8 *)ev->data, ev->dlen));
        }
    }
    snprintf(onname, sizeof onname, "on%s", ev->type);
    handler = JS_GetPropertyStr(ctx, target, onname);
    if (JS_IsFunction(ctx, handler)) {
        JSValue r = JS_Call(ctx, handler, target, 1, &event);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, handler);
    for (i = 0; i < nlst; i++) {
        if (strcmp(lst[i].type, ev->type) == 0) {
            JSValue r = JS_Call(ctx, lst[i].fn, target,
                                1, &event);
            JS_FreeValue(ctx, r);
        }
    }
    JS_FreeValue(ctx, event);
    JS_FreeValue(ctx, target);
done:
    if (ev->data) free(ev->data);
}

/* ---------- transport ---------- */
static void rtc_pc_input(struct rtc_pc *pc, u32 src, int sport,
                         const u8 *data, int len);
static void rtc_send_dgram(struct rtc_pc *pc, u32 dst, int dport,
                           const u8 *data, int len)
{
    int i;
    if (len > RTC_DGRAM_MAX) return;
    /* loopback pair: another PC in this page owns the
       destination port on our own address (or loopback) */
    if (dst == pc->local_ip || dst == 0x7f000001u) {
        for (i = 0; i < RTC_MAXPC; i++) {
            struct rtc_pc *o = &R.pcs[i];
            if (o->used && o != pc && !o->closed &&
                o->local_port == dport) {
                if (o->inbox_count < RTC_INBOX) {
                    int slot = (o->inbox_head +
                                o->inbox_count) % RTC_INBOX;
                    o->inbox[slot].len = len;
                    o->inbox[slot].src = pc->local_ip;
                    o->inbox[slot].sport = pc->local_port;
                    memcpy(o->inbox[slot].data, data, len);
                    o->inbox_count++;
                } else
                    rtc_marker("rtc inbox full pc=%d", o->id);
                return;
            }
        }
        if (dst == 0x7f000001u && dport == pc->local_port)
            return; /* to self: drop */
    }
    js_host_rtc_udp_send(pc->local_port, dst, dport, data, len);
}
static void rtc_send_selected(struct rtc_pc *pc, const u8 *data,
                              int len)
{
    if (pc->pair_valid)
        rtc_send_dgram(pc, pc->sel_ip, pc->sel_port, data, len);
}

/* ---------- STUN (RFC 8489 subset) ---------- */
#define STUN_BINDING_REQ 0x0001
#define STUN_BINDING_OK  0x0101
static int stun_attr(u8 *buf, int off, int type,
                     const u8 *val, int vlen)
{
    put16(buf + off, (u16)type);
    put16(buf + off + 2, (u16)vlen);
    memcpy(buf + off + 4, val, vlen);
    off += 4 + vlen;
    while (off & 3) buf[off++] = 0;
    return off;
}
static int stun_finish(u8 *buf, int off, const u8 *txid,
                       const char *pwd)
{
    /* MESSAGE-INTEGRITY over header+attrs so far, with the
       length field adjusted to include the MI attribute */
    u8 mac[20];
    int total = off + 24;
    put16(buf + 2, (u16)(total - 20));
    hmac_sha1((const u8 *)pwd, (int)strlen(pwd), buf, off, mac);
    off = stun_attr(buf, off, 0x0008, mac, 20);
    /* FINGERPRINT */
    total = off + 8;
    put16(buf + 2, (u16)(total - 20));
    {
        u8 fp[4];
        put32(fp, rtc_crc32(buf, off) ^ 0x5354554eu);
        off = stun_attr(buf, off, 0x8028, fp, 4);
    }
    (void)txid;
    return off;
}
static int stun_verify_integrity(const u8 *buf, int len,
                                 const char *pwd)
{
    int off = 20;
    while (off + 4 <= len) {
        int type = get16(buf + off);
        int alen = get16(buf + off + 2);
        if (type == 0x0008) {
            u8 mac[20], hdr[20];
            if (alen != 20 || off + 24 > len) return -1;
            memcpy(hdr, buf, 20);
            /* length as if MI were last attribute */
            put16(hdr + 2, (u16)(off - 20 + 24));
            {
                sha1_ctx c; u8 k0[64], pad[64];
                int i, klen = (int)strlen(pwd);
                memset(k0, 0, 64);
                memcpy(k0, pwd, klen > 64 ? 64 : klen);
                for (i = 0; i < 64; i++) pad[i] = k0[i] ^ 0x36;
                sha1_init(&c);
                sha1_update(&c, pad, 64);
                sha1_update(&c, hdr, 20);
                sha1_update(&c, buf + 20, off - 20);
                sha1_final(&c, mac);
                for (i = 0; i < 64; i++) pad[i] = k0[i] ^ 0x5c;
                sha1_init(&c);
                sha1_update(&c, pad, 64);
                sha1_update(&c, mac, 20);
                sha1_final(&c, mac);
            }
            return memcmp(mac, buf + off + 4, 20) == 0 ? 0 : -1;
        }
        off += 4 + ((alen + 3) & ~3);
    }
    return -1;
}
static const u8 *stun_find_attr(const u8 *buf, int len, int type,
                                int *alen_out)
{
    int off = 20;
    while (off + 4 <= len) {
        int t = get16(buf + off);
        int alen = get16(buf + off + 2);
        if (off + 4 + alen > len) return 0;
        if (t == type) {
            *alen_out = alen;
            return buf + off + 4;
        }
        off += 4 + ((alen + 3) & ~3);
    }
    return 0;
}
static void rtc_ice_send_check(struct rtc_pc *pc, u32 dst,
                               int dport, int use_candidate);
static void rtc_ice_connected(struct rtc_pc *pc);
static void rtc_dtls_start(struct rtc_pc *pc);
static void rtc_sctp_start(struct rtc_pc *pc);
static void rtc_fail(struct rtc_pc *pc, const char *why);

static void rtc_ice_send_check(struct rtc_pc *pc, u32 dst,
                               int dport, int use_candidate)
{
    u8 buf[512];
    int off = 20;
    char user[40];
    u8 prio[4], tb[8];
    if (!pc->remote_ufrag[0]) return;
    put16(buf, STUN_BINDING_REQ);
    put16(buf + 2, 0);
    put32(buf + 4, 0x2112A442u);
    js_host_rtc_rng(pc->stun_txid, 12);
    memcpy(buf + 8, pc->stun_txid, 12);
    snprintf(user, sizeof user, "%s:%s", pc->remote_ufrag,
             pc->local_ufrag);
    off = stun_attr(buf, off, 0x0006, (const u8 *)user,
                    (int)strlen(user));
    put32(prio, 0x6e0001ffu);
    off = stun_attr(buf, off, 0x0024, prio, 4);
    if (pc->controlling) {
        int i;
        for (i = 0; i < 8; i++)
            tb[i] = (u8)(pc->tiebreaker >> (56 - 8*i));
        off = stun_attr(buf, off, 0x8029, tb, 8);
        if (use_candidate)
            off = stun_attr(buf, off, 0x0025, (const u8 *)"", 0);
    } else {
        int i;
        for (i = 0; i < 8; i++)
            tb[i] = (u8)(pc->tiebreaker >> (56 - 8*i));
        off = stun_attr(buf, off, 0x802a, tb, 8);
    }
    off = stun_finish(buf, off, pc->stun_txid, pc->remote_pwd);
    pc->check_sent = 1;
    pc->last_check_ms = js_host_millis();
    rtc_send_dgram(pc, dst, dport, buf, off);
}
static void rtc_stun_input(struct rtc_pc *pc, u32 src, int sport,
                           const u8 *buf, int len)
{
    int type, alen;
    const u8 *attr;
    if (len < 20 || get32(buf + 4) != 0x2112A442u) return;
    type = get16(buf);
    if (type == STUN_BINDING_REQ) {
        u8 resp[512];
        int off = 20;
        char user[64], expect[40];
        attr = stun_find_attr(buf, len, 0x0006, &alen);
        if (!attr || alen >= (int)sizeof user) return;
        memcpy(user, attr, alen); user[alen] = 0;
        snprintf(expect, sizeof expect, "%s:%s",
                 pc->local_ufrag, pc->remote_ufrag);
        if (strcmp(user, expect) != 0) {
            rtc_marker("rtc stun user mismatch pc=%d", pc->id);
            return;
        }
        if (stun_verify_integrity(buf, len, pc->local_pwd) != 0) {
            rtc_marker("rtc stun integrity fail pc=%d", pc->id);
            return;
        }
        if (stun_find_attr(buf, len, 0x0025, &alen))
            pc->use_candidate_rx = 1;
        /* role conflict: both controlling -> lower
           tiebreaker switches (RFC 8445 7.3.1.1) */
        attr = stun_find_attr(buf, len, 0x8029, &alen);
        if (attr && pc->controlling && alen == 8) {
            u64 peer_tb = 0;
            int i;
            for (i = 0; i < 8; i++)
                peer_tb = (peer_tb << 8) | attr[i];
            if (pc->tiebreaker < peer_tb) {
                pc->controlling = 0;
                rtc_marker("rtc role switch controlled pc=%d",
                           pc->id);
            }
        }
        put16(resp, STUN_BINDING_OK);
        put16(resp + 2, 0);
        put32(resp + 4, 0x2112A442u);
        memcpy(resp + 8, buf + 8, 12);
        {
            u8 xm[8];
            xm[0] = 0; xm[1] = 1;
            put16(xm + 2, (u16)(sport ^ 0x2112));
            put32(xm + 4, src ^ 0x2112A442u);
            off = stun_attr(resp, off, 0x0020, xm, 8);
        }
        off = stun_finish(resp, off, buf + 8, pc->local_pwd);
        rtc_send_dgram(pc, src, sport, resp, off);
        /* triggered check + pair selection */
        if (!pc->pair_valid) {
            pc->sel_ip = src; pc->sel_port = sport;
            if (!pc->check_sent)
                rtc_ice_send_check(pc, src, sport,
                                   pc->controlling);
        }
        if (pc->use_candidate_rx && !pc->controlling &&
            pc->check_done)
            rtc_ice_connected(pc);
        return;
    }
    if (type == STUN_BINDING_OK) {
        /* gathering response? */
        if (pc->stun_state == 1 &&
            memcmp(buf + 8, pc->stun_gather_txid, 12) == 0) {
            attr = stun_find_attr(buf, len, 0x0020, &alen);
            if (attr && alen >= 8 && attr[1] == 1) {
                u32 ip = get32(attr + 4) ^ 0x2112A442u;
                int port = get16(attr + 2) ^ 0x2112;
                if (pc->nlocal_cands < 4) {
                    struct rtc_cand *c =
                        &pc->local_cands[pc->nlocal_cands++];
                    c->ip = ip; c->port = port; c->type = 1;
                    c->priority = 0x640001ff;
                    rtc_marker("rtc srflx pc=%d port=%d",
                               pc->id, port);
                }
            }
            pc->stun_state = 2;
            return;
        }
        if (memcmp(buf + 8, pc->stun_txid, 12) != 0) return;
        if (stun_verify_integrity(buf, len, pc->remote_pwd) != 0) {
            rtc_marker("rtc stun resp integrity fail pc=%d",
                       pc->id);
            return;
        }
        pc->check_done = 1;
        if (!pc->pair_valid) {
            pc->sel_ip = src; pc->sel_port = sport;
        }
        rtc_marker("rtc ice check ok pc=%d", pc->id);
        if (pc->controlling || pc->use_candidate_rx)
            rtc_ice_connected(pc);
        return;
    }
}
static void rtc_ice_connected(struct rtc_pc *pc)
{
    if (pc->ice_state >= 2 && pc->ice_state <= 3) return;
    pc->pair_valid = 1;
    pc->nominated = 1;
    pc->ice_state = 2;
    rtc_marker("rtc ice connected pc=%d", pc->id);
    rtc_fire_simple(pc - R.pcs, -1, "iceconnectionstatechange");
    rtc_fire_simple(pc - R.pcs, -1, "connectionstatechange");
    rtc_dtls_start(pc);
}

/* ---------- DTLS 1.2 ---------- */
static void rtc_sctp_input(struct rtc_pc *pc, const u8 *data,
                           int len);
static void dtls_transcript(struct rtc_pc *pc, const u8 *msg,
                            int len)
{
    tls_sha256_update(&pc->transcript, msg, len);
}
static int dtls_record(struct rtc_pc *pc, int type, int epoch,
                       const u8 *payload, int plen, u8 *out)
{
    int o = 0;
    out[o++] = (u8)type;
    out[o++] = 0xfe; out[o++] = 0xfd;
    if (epoch == 0) {
        put16(out + o, 0); o += 2;
        put16(out + o, 0); o += 2;
        put32(out + o, 0); o += 4;
        put16(out + o, (u16)plen); o += 2;
        memcpy(out + o, payload, plen); o += plen;
        return o;
    }
    {
        u64 seq = pc->write_seq++;
        u8 nonce[12], aad[13], tag[16];
        tls_gcm_ctx g;
        int i;
        put16(out + o, 1); o += 2;
        for (i = 0; i < 6; i++)
            out[o + i] = (u8)(seq >> (40 - 8*i));
        o += 6;
        put16(out + o, (u16)(plen + 8 + 16)); o += 2;
        /* explicit nonce = epoch+seq (8 bytes) */
        memcpy(out + o, out + 3, 8);
        memcpy(nonce, pc->write_iv, 4);
        memcpy(nonce + 4, out + o, 8);
        o += 8;
        aad[0] = (u8)type; aad[1] = 0xfe; aad[2] = 0xfd;
        memcpy(aad + 3, out + 3, 8);
        put16(aad + 11, (u16)plen);
        tls_gcm_init(&g, pc->write_key, 16);
        tls_gcm_crypt(&g, nonce, aad, 13, payload, plen,
                      out + o, tag, 1);
        o += plen;
        memcpy(out + o, tag, 16); o += 16;
        return o;
    }
}
static void dtls_send_flight(struct rtc_pc *pc, const u8 *data,
                             int len)
{
    if (len <= (int)sizeof pc->flight) {
        memcpy(pc->flight, data, len);
        pc->flight_len = len;
    }
    pc->flight_deadline = js_host_millis() + 1000;
    pc->flight_tries = 0;
    rtc_send_selected(pc, data, len);
}
/* build one handshake message into out, return length */
static int dtls_hs_msg(struct rtc_pc *pc, int type,
                       const u8 *body, int blen, u8 *out)
{
    out[0] = (u8)type;
    put24(out + 1, (u32)blen);
    put16(out + 4, (u16)pc->hs_msg_seq++);
    put24(out + 6, 0);
    put24(out + 9, (u32)blen);
    memcpy(out + 12, body, blen);
    return 12 + blen;
}
static void dtls_derive_keys(struct rtc_pc *pc,
                             const u8 *premaster, int plen)
{
    u8 seed[64], kb[40];
    memcpy(seed, pc->my_random, 32);
    memcpy(seed + 32, pc->peer_random, 32);
    if (pc->dtls_client) {
        /* seed order client+server */
        u8 tmp[64];
        memcpy(tmp, pc->my_random, 32);
        memcpy(tmp + 32, pc->peer_random, 32);
        memcpy(seed, tmp, 64);
    } else {
        memcpy(seed, pc->peer_random, 32);
        memcpy(seed + 32, pc->my_random, 32);
    }
    if (pc->have_session_hash) {
        tls_prf(premaster, plen, "extended master secret",
                pc->session_hash, 32, pc->master, 48);
    } else {
        tls_prf(premaster, plen, "master secret", seed, 64,
                pc->master, 48);
    }
    {
        u8 seed2[64];
        memcpy(seed2, seed + 32, 32);
        memcpy(seed2 + 32, seed, 32);
        tls_prf(pc->master, 48, "key expansion", seed2, 64,
                kb, 40);
    }
    if (pc->dtls_client) {
        memcpy(pc->write_key, kb, 16);
        memcpy(pc->read_key, kb + 16, 16);
        memcpy(pc->write_iv, kb + 32, 4);
        memcpy(pc->read_iv, kb + 36, 4);
    } else {
        memcpy(pc->read_key, kb, 16);
        memcpy(pc->write_key, kb + 16, 16);
        memcpy(pc->read_iv, kb + 32, 4);
        memcpy(pc->write_iv, kb + 36, 4);
    }
    /* RTC-S3: RFC 5764 DTLS-SRTP exporter.
       seed = client_random || server_random;
       km = client_key || server_key ||
            client_salt || server_salt (60 bytes). */
    {
        u8 km[60];
        const u8 *wmk, *wms, *rmk, *rms;
        tls_prf(pc->master, 48, "EXTRACTOR-dtls_srtp",
                seed, 64, km, 60);
        if (pc->dtls_client) {
            wmk = km; wms = km + 32;
            rmk = km + 16; rms = km + 46;
        } else {
            rmk = km; rms = km + 32;
            wmk = km + 16; wms = km + 46;
        }
        srtp_session_keys(wmk, wms, 0, pc->srtp_wkey,
                          pc->srtp_wauth, pc->srtp_wsalt);
        srtp_session_keys(rmk, rms, 0, pc->srtp_rkey,
                          pc->srtp_rauth, pc->srtp_rsalt);
        srtp_session_keys(wmk, wms, 1, pc->srtcp_wkey,
                          pc->srtcp_wauth, pc->srtcp_wsalt);
        srtp_session_keys(rmk, rms, 1, pc->srtcp_rkey,
                          pc->srtcp_rauth, pc->srtcp_rsalt);
        pc->srtp_ready = 1;
        rtc_marker("rtc srtp keys pc=%d client=%d", pc->id,
                   pc->dtls_client);
    }
}
static void dtls_client_hello(struct rtc_pc *pc, int with_cookie)
{
    u8 body[512], msg[640], rec[768];
    int o = 0, mlen, rlen;
    body[o++] = 0xfe; body[o++] = 0xfd;
    if (!with_cookie)
        js_host_rtc_rng(pc->my_random, 32);
    memcpy(body + o, pc->my_random, 32); o += 32;
    body[o++] = 0; /* session id */
    if (with_cookie) {
        body[o++] = (u8)pc->cookie_len;
        memcpy(body + o, pc->cookie, pc->cookie_len);
        o += pc->cookie_len;
    } else body[o++] = 0;
    put16(body + o, 2); o += 2;
    put16(body + o, 0xc02b); o += 2;
    body[o++] = 1; body[o++] = 0; /* compression null */
    {
        int ext_start = o;
        o += 2;
        /* ec_point_formats */
        put16(body + o, 11); o += 2;
        put16(body + o, 2); o += 2;
        body[o++] = 1; body[o++] = 0;
        /* supported_groups x25519, secp256r1 */
        put16(body + o, 10); o += 2;
        put16(body + o, 6); o += 2;
        put16(body + o, 4); o += 2;
        put16(body + o, 29); o += 2;
        put16(body + o, 23); o += 2;
        /* signature_algorithms ecdsa_secp256r1_sha256 */
        put16(body + o, 13); o += 2;
        put16(body + o, 4); o += 2;
        put16(body + o, 2); o += 2;
        put16(body + o, 0x0403); o += 2;
        /* use_srtp */
        put16(body + o, 14); o += 2;
        put16(body + o, 5); o += 2;
        put16(body + o, 2); o += 2;
        put16(body + o, 0x0001); o += 2;
        body[o++] = 0;
        /* extended_master_secret */
        put16(body + o, 23); o += 2;
        put16(body + o, 0); o += 2;
        /* renegotiation_info */
        put16(body + o, 0xff01); o += 2;
        put16(body + o, 1); o += 2;
        body[o++] = 0;
        put16(body + ext_start, (u16)(o - ext_start - 2));
    }
    mlen = dtls_hs_msg(pc, 1, body, o, msg);
    if (with_cookie)
        dtls_transcript(pc, msg, mlen);
    rlen = dtls_record(pc, 22, 0, msg, mlen, rec);
    dtls_send_flight(pc, rec, rlen);
    pc->dtls_step = with_cookie ? 2 : 1;
}
static int dtls_parse_cert_pub(const u8 *der, int len, u8 pub[65])
{
    int i;
    for (i = 0; i + 69 <= len; i++) {
        if (der[i] == 0x03 && der[i+1] == 0x42 &&
            der[i+2] == 0x00 && der[i+3] == 0x04) {
            memcpy(pub, der + i + 3, 65);
            return 0;
        }
    }
    return -1;
}
static void dtls_check_fingerprint(struct rtc_pc *pc)
{
    u8 hash[32];
    char hex[96];
    int i, o = 0;
    tls_sha256(pc->peer_cert, pc->peer_cert_len, hash);
    for (i = 0; i < 32; i++)
        o += sprintf(hex + o, "%s%02X", i ? ":" : "", hash[i]);
    if (pc->remote_fingerprint[0] &&
        strcmp(hex, pc->remote_fingerprint) != 0) {
        rtc_marker("rtc dtls fingerprint mismatch pc=%d",
                   pc->id);
        rtc_fail(pc, "fingerprint");
    } else
        rtc_marker("rtc dtls fingerprint ok pc=%d", pc->id);
}
static void dtls_finished_msg(struct rtc_pc *pc, int is_client,
                              u8 out[12])
{
    tls_sha256_ctx c = pc->transcript;
    u8 hash[32];
    tls_sha256_final(&c, hash);
    tls_prf(pc->master, 48,
            is_client ? "client finished" : "server finished",
            hash, 32, out, 12);
}
static void dtls_send_ccs_finished(struct rtc_pc *pc,
                                   u8 *flight, int *flen)
{
    u8 msg[64], vd[12];
    int mlen;
    *flen += dtls_record(pc, 20, 0, (const u8 *)"\x01", 1,
                         flight + *flen);
    pc->write_epoch = 1;
    dtls_finished_msg(pc, pc->dtls_client, vd);
    mlen = dtls_hs_msg(pc, 20, vd, 12, msg);
    dtls_transcript(pc, msg, mlen);
    *flen += dtls_record(pc, 22, 1, msg, mlen, flight + *flen);
}
static void dtls_done(struct rtc_pc *pc)
{
    pc->dtls_state = 2;
    pc->flight_len = 0;
    rtc_marker("rtc dtls done pc=%d client=%d", pc->id,
               pc->dtls_client);
    rtc_sctp_start(pc);
}
static void rtc_dtls_start(struct rtc_pc *pc)
{
    if (pc->dtls_state != 0) return;
    pc->dtls_state = 1;
    pc->dtls_client = (pc->setup == 1);
    tls_sha256_init(&pc->transcript);
    pc->hs_msg_seq = 0;
    pc->write_epoch = 0;
    pc->read_epoch = 0;
    pc->write_seq = 0;
    if (pc->dtls_client)
        dtls_client_hello(pc, 0);
    else
        pc->dtls_step = 1; /* wait ClientHello */
}
/* server flight after valid ClientHello */
static void dtls_server_flight(struct rtc_pc *pc)
{
    static u8 flight[4096];
    int flen = 0;
    u8 body[1024], msg[1200];
    int o, mlen;
    /* ServerHello */
    o = 0;
    body[o++] = 0xfe; body[o++] = 0xfd;
    js_host_rtc_rng(pc->my_random, 32);
    memcpy(body + o, pc->my_random, 32); o += 32;
    body[o++] = 0;
    put16(body + o, 0xc02b); o += 2;
    body[o++] = 0;
    {
        int ext_start = o;
        o += 2;
        put16(body + o, 11); o += 2;
        put16(body + o, 2); o += 2;
        body[o++] = 1; body[o++] = 0;
        put16(body + o, 14); o += 2;
        put16(body + o, 5); o += 2;
        put16(body + o, 2); o += 2;
        put16(body + o, 0x0001); o += 2;
        body[o++] = 0;
        put16(body + o, 23); o += 2;
        put16(body + o, 0); o += 2;
        put16(body + o, 0xff01); o += 2;
        put16(body + o, 1); o += 2;
        body[o++] = 0;
        put16(body + ext_start, (u16)(o - ext_start - 2));
    }
    mlen = dtls_hs_msg(pc, 2, body, o, msg);
    dtls_transcript(pc, msg, mlen);
    flen += dtls_record(pc, 22, 0, msg, mlen, flight + flen);
    /* Certificate */
    o = 0;
    put24(body + o, (u32)(pc->cert_len + 3)); o += 3;
    put24(body + o, (u32)pc->cert_len); o += 3;
    memcpy(body + o, pc->cert_der, pc->cert_len);
    o += pc->cert_len;
    mlen = dtls_hs_msg(pc, 11, body, o, msg);
    dtls_transcript(pc, msg, mlen);
    flen += dtls_record(pc, 22, 0, msg, mlen, flight + flen);
    /* ServerKeyExchange: x25519 */
    {
        u8 rnd[32], params[36], hash[32], r[32], s[32];
        u8 sig[80];
        int so = 0;
        js_host_rtc_rng(rnd, 32);
        tls_x25519_keypair(rnd, pc->eph_priv, pc->eph_pub);
        pc->eph_group = 29;
        params[0] = 3; /* named_curve */
        put16(params + 1, 29);
        params[3] = 32;
        memcpy(params + 4, pc->eph_pub, 32);
        {
            tls_sha256_ctx c;
            tls_sha256_init(&c);
            tls_sha256_update(&c, pc->peer_random, 32);
            tls_sha256_update(&c, pc->my_random, 32);
            tls_sha256_update(&c, params, 36);
            tls_sha256_final(&c, hash);
        }
        if (ecdsa_sign_sha256(pc->cert_priv, hash, r, s) != 0) {
            rtc_fail(pc, "sign");
            return;
        }
        der_int(sig, &so, r, 32);
        der_int(sig, &so, s, 32);
        memmove(sig + 2, sig, so);
        sig[0] = 0x30; sig[1] = (u8)so; so += 2;
        o = 0;
        memcpy(body + o, params, 36); o += 36;
        put16(body + o, 0x0403); o += 2;
        put16(body + o, (u16)so); o += 2;
        memcpy(body + o, sig, so); o += so;
        mlen = dtls_hs_msg(pc, 12, body, o, msg);
        dtls_transcript(pc, msg, mlen);
        flen += dtls_record(pc, 22, 0, msg, mlen,
                            flight + flen);
    }
    /* CertificateRequest */
    o = 0;
    body[o++] = 1; body[o++] = 0x40; /* ecdsa_sign */
    put16(body + o, 2); o += 2;
    put16(body + o, 0x0403); o += 2;
    put16(body + o, 0); o += 2; /* no CA names */
    mlen = dtls_hs_msg(pc, 13, body, o, msg);
    dtls_transcript(pc, msg, mlen);
    flen += dtls_record(pc, 22, 0, msg, mlen, flight + flen);
    /* ServerHelloDone */
    mlen = dtls_hs_msg(pc, 14, body, 0, msg);
    dtls_transcript(pc, msg, mlen);
    flen += dtls_record(pc, 22, 0, msg, mlen, flight + flen);
    dtls_send_flight(pc, flight, flen);
    pc->dtls_step = 3;
}
static void dtls_client_flight2(struct rtc_pc *pc)
{
    static u8 flight[4096];
    int flen = 0, o, mlen;
    u8 body[1024], msg[1200];
    /* Certificate */
    o = 0;
    put24(body + o, (u32)(pc->cert_len + 3)); o += 3;
    put24(body + o, (u32)pc->cert_len); o += 3;
    memcpy(body + o, pc->cert_der, pc->cert_len);
    o += pc->cert_len;
    mlen = dtls_hs_msg(pc, 11, body, o, msg);
    dtls_transcript(pc, msg, mlen);
    flen += dtls_record(pc, 22, 0, msg, mlen, flight + flen);
    /* ClientKeyExchange */
    o = 0;
    if (pc->eph_group == 29) {
        body[o++] = 32;
        memcpy(body + o, pc->eph_pub, 32); o += 32;
    } else {
        body[o++] = 65;
        memcpy(body + o, pc->eph_pub, 65); o += 65;
    }
    mlen = dtls_hs_msg(pc, 16, body, o, msg);
    dtls_transcript(pc, msg, mlen);
    flen += dtls_record(pc, 22, 0, msg, mlen, flight + flen);
    /* session hash for EMS (through CKE) */
    {
        tls_sha256_ctx c = pc->transcript;
        tls_sha256_final(&c, pc->session_hash);
        pc->have_session_hash = 1;
    }
    /* keys were derived when SKE processed? premaster
       stored in eph_priv slot reuse: derive now from
       stored premaster in peer_ec_pub? -- see SKE handler:
       premaster kept in pc->master temporarily */
    {
        u8 premaster[32];
        memcpy(premaster, pc->master, 32);
        dtls_derive_keys(pc, premaster, 32);
    }
    /* CertificateVerify: sign transcript hash */
    {
        tls_sha256_ctx c = pc->transcript;
        u8 hash[32], r[32], s[32], sig[80];
        int so = 0;
        tls_sha256_final(&c, hash);
        if (ecdsa_sign_sha256(pc->cert_priv, hash, r, s) != 0) {
            rtc_fail(pc, "sign");
            return;
        }
        der_int(sig, &so, r, 32);
        der_int(sig, &so, s, 32);
        memmove(sig + 2, sig, so);
        sig[0] = 0x30; sig[1] = (u8)so; so += 2;
        o = 0;
        put16(body + o, 0x0403); o += 2;
        put16(body + o, (u16)so); o += 2;
        memcpy(body + o, sig, so); o += so;
        mlen = dtls_hs_msg(pc, 15, body, o, msg);
        dtls_transcript(pc, msg, mlen);
        flen += dtls_record(pc, 22, 0, msg, mlen,
                            flight + flen);
    }
    dtls_send_ccs_finished(pc, flight, &flen);
    dtls_send_flight(pc, flight, flen);
    pc->dtls_step = 4;
}
static int der_sig_parse(const u8 *sig, int siglen,
                         u8 r[32], u8 s[32])
{
    int o = 0, i, l;
    if (siglen < 8 || sig[o++] != 0x30) return -1;
    l = sig[o++];
    if (l & 0x80) return -1;
    for (i = 0; i < 2; i++) {
        u8 *dst = i ? s : r;
        int il, skip;
        if (o + 2 > siglen || sig[o++] != 0x02) return -1;
        il = sig[o++];
        if (il & 0x80 || o + il > siglen || il > 33) return -1;
        skip = il > 32 ? il - 32 : 0;
        memset(dst, 0, 32);
        memcpy(dst + 32 - (il - skip), sig + o + skip,
               il - skip);
        o += il;
    }
    return 0;
}
static int dtls_verify_sig(const u8 pub[65], const u8 hash[32],
                           const u8 *sig, int siglen)
{
    u8 r[32], s[32];
    if (der_sig_parse(sig, siglen, r, s) != 0) return -1;
    return tls_p256_ecdsa_verify(pub, 4, hash, r, s);
}
static void dtls_hs_input(struct rtc_pc *pc, const u8 *msg,
                          int mlen, int epoch)
{
    int type, blen;
    const u8 *body;
    if (mlen < 12) return;
    type = msg[0];
    blen = (int)get24(msg + 1);
    if (12 + blen > mlen) return;
    body = msg + 12;
    if (type == 3) { /* HelloVerifyRequest (client) */
        int clen;
        if (!pc->dtls_client || blen < 3) return;
        clen = body[2];
        if (3 + clen > blen || clen > 16) return;
        memcpy(pc->cookie, body + 3, clen);
        pc->cookie_len = clen;
        pc->hs_msg_seq = 1; /* CH was seq0, retry seq1 */
        dtls_client_hello(pc, 1);
        return;
    }
    if (type == 1) { /* ClientHello (server) */
        int o = 2 + 32, sidlen, cookielen;
        if (pc->dtls_client || blen < o + 1) return;
        memcpy(pc->peer_random, body + 2, 32);
        sidlen = body[o++];
        o += sidlen;
        if (o >= blen) return;
        cookielen = body[o++];
        if (cookielen == 0) {
            /* HelloVerifyRequest with cookie */
            u8 hbody[32], hmsg[64], rec[96];
            int hlen, rlen;
            u8 mac[32];
            tls_hmac_sha256(pc->server_secret, 16,
                            pc->peer_random, 32, mac);
            memcpy(pc->cookie, mac, 16);
            pc->cookie_len = 16;
            hbody[0] = 0xfe; hbody[1] = 0xfd;
            hbody[2] = 16;
            memcpy(hbody + 3, pc->cookie, 16);
            /* HVR message_seq 0, does not consume seq */
            hmsg[0] = 3;
            put24(hmsg + 1, 19);
            put16(hmsg + 4, 0);
            put24(hmsg + 6, 0);
            put24(hmsg + 9, 19);
            memcpy(hmsg + 12, hbody, 19);
            hlen = 31;
            rlen = dtls_record(pc, 22, 0, hmsg, hlen, rec);
            rtc_send_selected(pc, rec, rlen);
            return;
        }
        if (cookielen != pc->cookie_len ||
            memcmp(body + o, pc->cookie, cookielen) != 0) {
            rtc_marker("rtc dtls bad cookie pc=%d", pc->id);
            return;
        }
        tls_sha256_init(&pc->transcript);
        dtls_transcript(pc, msg, 12 + blen);
        dtls_server_flight(pc);
        return;
    }
    /* all other handshake messages enter the transcript,
       except Finished which is added after verification
       (its own verify_data covers prior transcript) */
    if (type != 20)
        dtls_transcript(pc, msg, 12 + blen);
    switch (type) {
    case 2: /* ServerHello */
        if (blen >= 38)
            memcpy(pc->peer_random, body + 2, 32);
        break;
    case 11: { /* Certificate */
        int o = 3, clen;
        if (blen < 6) break;
        clen = (int)get24(body + o); o += 3;
        if (o + clen > blen || clen > (int)sizeof pc->peer_cert)
            break;
        memcpy(pc->peer_cert, body + o, clen);
        pc->peer_cert_len = clen;
        dtls_parse_cert_pub(pc->peer_cert, clen,
                            pc->peer_ec_pub);
        dtls_check_fingerprint(pc);
        break;
    }
    case 12: { /* ServerKeyExchange */
        int group, plen;
        if (blen < 4 || body[0] != 3) break;
        group = get16(body + 1);
        plen = body[3];
        if (4 + plen > blen) break;
        pc->eph_group = group;
        if (group == 29 && plen == 32) {
            u8 rnd[32], premaster[32];
            js_host_rtc_rng(rnd, 32);
            tls_x25519_keypair(rnd, pc->eph_priv, pc->eph_pub);
            if (tls_x25519(pc->eph_priv, body + 4,
                           premaster) != 0) {
                rtc_fail(pc, "x25519");
                break;
            }
            memcpy(pc->master, premaster, 32); /* temp */
        } else if (group == 23 && plen == 65) {
            u8 rnd[32], premaster[32];
            js_host_rtc_rng(rnd, 32);
            tls_p256_keypair(rnd, pc->eph_priv, pc->eph_pub);
            if (tls_p256_ecdh(pc->eph_priv, body + 4,
                              premaster) != 0) {
                rtc_fail(pc, "ecdh");
                break;
            }
            memcpy(pc->master, premaster, 32);
        } else {
            rtc_fail(pc, "group");
            break;
        }
        /* verify SKE signature over randoms+params */
        {
            int so = 4 + plen;
            if (so + 4 <= blen && get16(body + so) == 0x0403) {
                int slen = get16(body + so + 2);
                tls_sha256_ctx c;
                u8 hash[32];
                tls_sha256_init(&c);
                tls_sha256_update(&c, pc->my_random, 32);
                tls_sha256_update(&c, pc->peer_random, 32);
                tls_sha256_update(&c, body, 4 + plen);
                tls_sha256_final(&c, hash);
                if (so + 4 + slen > blen ||
                    dtls_verify_sig(pc->peer_ec_pub, hash,
                                    body + so + 4, slen) != 0) {
                    rtc_marker("rtc dtls ske sig fail pc=%d",
                               pc->id);
                    rtc_fail(pc, "ske-sig");
                } else
                    rtc_marker("rtc dtls ske sig ok pc=%d",
                               pc->id);
            }
        }
        break;
    }
    case 14: /* ServerHelloDone -> client flight */
        if (pc->dtls_client)
            dtls_client_flight2(pc);
        break;
    case 16: { /* ClientKeyExchange (server) */
        int plen;
        u8 premaster[32];
        if (blen < 1) break;
        plen = body[0];
        if (1 + plen > blen) break;
        if (pc->eph_group == 29 && plen == 32) {
            if (tls_x25519(pc->eph_priv, body + 1,
                           premaster) != 0) {
                rtc_fail(pc, "x25519");
                break;
            }
        } else if (pc->eph_group == 23 && plen == 65) {
            if (tls_p256_ecdh(pc->eph_priv, body + 1,
                              premaster) != 0) {
                rtc_fail(pc, "ecdh");
                break;
            }
        } else break;
        {
            tls_sha256_ctx c = pc->transcript;
            tls_sha256_final(&c, pc->session_hash);
            pc->have_session_hash = 1;
        }
        dtls_derive_keys(pc, premaster, 32);
        break;
    }
    case 15: { /* CertificateVerify */
        /* transcript currently includes CV itself (added
           above); recompute hash excluding it is not
           possible from the running ctx, so verify over
           the hash saved at CKE time extended by... the
           signed hash covers messages before CV.  We kept
           session_hash = through CKE; CV immediately
           follows CKE in our peer's flight, so it equals
           the signed hash for conforming flights where
           nothing intervenes. */
        if (blen >= 4 && get16(body) == 0x0403) {
            int slen = get16(body + 2);
            if (4 + slen > blen ||
                dtls_verify_sig(pc->peer_ec_pub,
                                pc->session_hash,
                                body + 4, slen) != 0) {
                rtc_marker("rtc dtls certverify fail pc=%d",
                           pc->id);
                rtc_fail(pc, "certverify");
            } else
                rtc_marker("rtc dtls certverify ok pc=%d",
                           pc->id);
        }
        break;
    }
    case 20: { /* Finished */
        u8 expect[12];
        if (epoch != 1 || blen != 12) break;
        dtls_finished_msg(pc, !pc->dtls_client, expect);
        if (memcmp(expect, body, 12) != 0) {
            rtc_marker("rtc dtls finished mismatch pc=%d",
                       pc->id);
            rtc_fail(pc, "finished");
            break;
        }
        dtls_transcript(pc, msg, 12 + blen);
        if (pc->dtls_client) {
            dtls_done(pc);
        } else {
            static u8 flight[256];
            int flen = 0;
            dtls_send_ccs_finished(pc, flight, &flen);
            dtls_send_flight(pc, flight, flen);
            dtls_done(pc);
        }
        break;
    }
    default:
        break;
    }
}
static void dtls_input(struct rtc_pc *pc, const u8 *buf, int len)
{
    int o = 0;
    while (o + 13 <= len) {
        int type = buf[o];
        int epoch = get16(buf + o + 3);
        int rlen = get16(buf + o + 11);
        const u8 *payload = buf + o + 13;
        if (o + 13 + rlen > len) return;
        if (type == 20) { /* CCS */
            pc->read_epoch = 1;
        } else if (type == 21) { /* alert */
            rtc_marker("rtc dtls alert pc=%d", pc->id);
            if (pc->dtls_state == 2)
                rtc_fail(pc, "alert");
        } else if (type == 22) {
            if (epoch == 0) {
                dtls_hs_input(pc, payload, rlen, 0);
            } else {
                u8 plain[1500], nonce[12], aad[13], tag[16];
                tls_gcm_ctx g;
                int plen = rlen - 8 - 16;
                if (plen < 0 || plen > (int)sizeof plain)
                    return;
                memcpy(nonce, pc->read_iv, 4);
                memcpy(nonce + 4, payload, 8);
                aad[0] = 22; aad[1] = 0xfe; aad[2] = 0xfd;
                memcpy(aad + 3, buf + o + 3, 8);
                put16(aad + 11, (u16)plen);
                memcpy(tag, payload + 8 + plen, 16);
                tls_gcm_init(&g, pc->read_key, 16);
                if (tls_gcm_crypt(&g, nonce, aad, 13,
                                  payload + 8, plen, plain,
                                  tag, 0) != 0) {
                    rtc_marker("rtc dtls gcm fail pc=%d",
                               pc->id);
                    return;
                }
                dtls_hs_input(pc, plain, plen, 1);
            }
        } else if (type == 23) { /* app data = SCTP */
            u8 plain[1500], nonce[12], aad[13], tag[16];
            tls_gcm_ctx g;
            int plen = rlen - 8 - 16;
            if (epoch != 1 || plen < 0 ||
                plen > (int)sizeof plain)
                return;
            memcpy(nonce, pc->read_iv, 4);
            memcpy(nonce + 4, payload, 8);
            aad[0] = 23; aad[1] = 0xfe; aad[2] = 0xfd;
            memcpy(aad + 3, buf + o + 3, 8);
            put16(aad + 11, (u16)plen);
            memcpy(tag, payload + 8 + plen, 16);
            tls_gcm_init(&g, pc->read_key, 16);
            if (tls_gcm_crypt(&g, nonce, aad, 13, payload + 8,
                              plen, plain, tag, 0) != 0) {
                rtc_marker("rtc dtls app gcm fail pc=%d",
                           pc->id);
                return;
            }
            rtc_sctp_input(pc, plain, plen);
        }
        o += 13 + rlen;
    }
}
static void dtls_send_app(struct rtc_pc *pc, const u8 *data,
                          int len)
{
    u8 rec[1600];
    int rlen = dtls_record(pc, 23, 1, data, len, rec);
    rtc_send_selected(pc, rec, rlen);
}

/* ---------- SCTP (RFC 4960 subset) + DCEP ---------- */
static void rtc_chan_opened(struct rtc_pc *pc,
                            struct rtc_chan *ch);
static void rtc_chan_message(struct rtc_pc *pc,
                             struct rtc_chan *ch, int ppid,
                             const u8 *data, int len);
static struct rtc_chan *rtc_chan_by_stream(struct rtc_pc *pc,
                                           int stream)
{
    int i;
    for (i = 0; i < RTC_MAXCH; i++)
        if (pc->chans[i].used && pc->chans[i].stream == stream)
            return &pc->chans[i];
    return 0;
}
static int sctp_packet(struct rtc_pc *pc, u32 vtag,
                       const u8 *chunks, int clen, u8 *out)
{
    put16(out, 5000);
    put16(out + 2, 5000);
    put32(out + 4, vtag);
    put32(out + 8, 0);
    memcpy(out + 12, chunks, clen);
    {
        u32 crc = rtc_crc32c(out, 12 + clen);
        out[8] = crc; out[9] = crc >> 8;
        out[10] = crc >> 16; out[11] = crc >> 24;
    }
    (void)pc;
    return 12 + clen;
}
static int sctp_chunk(u8 *out, int type, int flags,
                      const u8 *body, int blen)
{
    int total = 4 + blen;
    out[0] = (u8)type; out[1] = (u8)flags;
    put16(out + 2, (u16)total);
    memcpy(out + 4, body, blen);
    while (total & 3) out[total++] = 0;
    return total;
}
static void sctp_send(struct rtc_pc *pc, u32 vtag,
                      const u8 *chunks, int clen)
{
    u8 pkt[1500];
    int n = sctp_packet(pc, vtag, chunks, clen, pkt);
    dtls_send_app(pc, pkt, n);
}
static void rtc_sctp_start(struct rtc_pc *pc)
{
    u8 body[16], chunk[64];
    int clen;
    if (pc->sctp_state != 0) return;
    if (!pc->dtls_client) {
        pc->sctp_state = 1; /* wait INIT */
        return;
    }
    js_host_rtc_rng((u8 *)&pc->my_vtag, 4);
    if (!pc->my_vtag) pc->my_vtag = 1;
    js_host_rtc_rng((u8 *)&pc->my_tsn, 4);
    put32(body, pc->my_vtag);
    put32(body + 4, 65535);
    put16(body + 8, 256);
    put16(body + 10, 256);
    put32(body + 12, pc->my_tsn);
    clen = sctp_chunk(chunk, 1, 0, body, 16);
    sctp_send(pc, 0, chunk, clen);
    pc->sctp_state = 1;
    pc->rto_deadline = js_host_millis() + 1000;
    rtc_marker("rtc sctp init pc=%d", pc->id);
}
static void sctp_send_sack(struct rtc_pc *pc)
{
    u8 body[12], chunk[32];
    int clen;
    if (!pc->cum_valid) return;
    put32(body, pc->cum_ack);
    put32(body + 4, 65535);
    put16(body + 8, 0);
    put16(body + 10, 0);
    clen = sctp_chunk(chunk, 3, 0, body, 12);
    sctp_send(pc, pc->peer_vtag, chunk, clen);
}
static void sctp_deliver_data(struct rtc_pc *pc, int stream,
                              int ppid, int flags,
                              const u8 *data, int len)
{
    struct rtc_chan *ch;
    if (ppid == 50) { /* DCEP */
        if (len >= 1 && data[0] == 0x03 && len >= 12) {
            int ordered = !(data[1] & 0x80);
            int llen = get16(data + 8);
            int plen = get16(data + 10);
            int i;
            ch = rtc_chan_by_stream(pc, stream);
            if (!ch) {
                for (i = 0; i < RTC_MAXCH; i++)
                    if (!pc->chans[i].used) {
                        ch = &pc->chans[i];
                        break;
                    }
                if (i >= RTC_MAXCH) return;
                memset(ch, 0, sizeof *ch);
                ch->used = 1;
                ch->pc = pc - R.pcs;
                ch->stream = stream;
                ch->ordered = ordered;
                ch->state = 1;
                ch->binary_blob = 1;
                if (12 + llen <= len && llen < 64) {
                    memcpy(ch->label, data + 12, llen);
                    ch->label[llen] = 0;
                }
                if (12 + llen + plen <= len && plen < 32) {
                    memcpy(ch->protocol, data + 12 + llen,
                           plen);
                    ch->protocol[plen] = 0;
                }
                ch->self = rtc_chan_obj(R.ctx, pc, ch);
                rtc_marker("rtc dcep open rx pc=%d stream=%d "
                           "label=%s", pc->id, stream,
                           ch->label);
                {
                    struct rtc_event ev;
                    memset(&ev, 0, sizeof ev);
                    ev.pc = pc - R.pcs; ev.chan = -1;
                    ev.kind = 2;
                    ev.new_chan_stream = stream;
                    snprintf(ev.type, sizeof ev.type,
                             "datachannel");
                    rtc_queue_event(&ev);
                }
                rtc_fire_simple(pc - R.pcs, ch - pc->chans,
                                "open");
            }
            /* ACK */
            {
                u8 ack[1] = { 0x02 };
                extern void rtc_queue_user_msg(
                    struct rtc_pc *, int, int, const u8 *,
                    int);
                rtc_queue_user_msg(pc, stream, 50, ack, 1);
            }
        } else if (len >= 1 && data[0] == 0x02) {
            ch = rtc_chan_by_stream(pc, stream);
            if (ch && !ch->dcep_acked) {
                ch->dcep_acked = 1;
                rtc_chan_opened(pc, ch);
            }
        }
        return;
    }
    /* user data: fragmentation reassembly by B/E flags */
    if (flags & 0x02) { /* B */
        pc->reasm_len = 0;
        pc->reasm_stream = stream;
        pc->reasm_ppid = ppid;
        pc->reasm_active = 1;
    }
    if (!pc->reasm_active) {
        pc->reasm_len = 0;
        pc->reasm_stream = stream;
        pc->reasm_ppid = ppid;
        pc->reasm_active = 1;
    }
    if (pc->reasm_len + len > RTC_MAXMSG) {
        pc->reasm_active = 0;
        rtc_marker("rtc sctp msg too big pc=%d", pc->id);
        return;
    }
    memcpy(pc->reasm + pc->reasm_len, data, len);
    pc->reasm_len += len;
    if (flags & 0x01) { /* E: complete */
        ch = rtc_chan_by_stream(pc, pc->reasm_stream);
        rtc_marker("rtc deliver pc=%d stream=%d ppid=%d "
                   "len=%d chan=%d", pc->id, pc->reasm_stream,
                   pc->reasm_ppid, pc->reasm_len, ch != 0);
        if (ch)
            rtc_chan_message(pc, ch, pc->reasm_ppid,
                             pc->reasm, pc->reasm_len);
        pc->reasm_active = 0;
        pc->reasm_len = 0;
    }
}
static void sctp_data_input(struct rtc_pc *pc, const u8 *chunk,
                            int clen)
{
    int flags, stream, ppid, dlen;
    u32 tsn;
    if (clen < 16) return;
    flags = chunk[1];
    tsn = get32(chunk + 4);
    stream = get16(chunk + 8);
    ppid = (int)get32(chunk + 12);
    dlen = clen - 16;
    if (!pc->cum_valid) {
        pc->cum_ack = tsn - 1;
        pc->cum_valid = 1;
    }
    if ((int)(tsn - (pc->cum_ack + 1)) == 0) {
        sctp_deliver_data(pc, stream, ppid, flags,
                          chunk + 16, dlen);
        pc->cum_ack = tsn;
        /* drain held */
        for (;;) {
            int i, found = -1;
            for (i = 0; i < 8; i++)
                if (pc->hold[i].used &&
                    pc->hold[i].tsn == pc->cum_ack + 1) {
                    found = i;
                    break;
                }
            if (found < 0) break;
            sctp_deliver_data(pc, pc->hold[found].stream,
                              pc->hold[found].ppid,
                              pc->hold[found].flags,
                              pc->hold[found].data,
                              pc->hold[found].len);
            pc->cum_ack = pc->hold[found].tsn;
            pc->hold[found].used = 0;
        }
    } else if ((int)(tsn - pc->cum_ack) > 0) {
        int i;
        for (i = 0; i < 8; i++)
            if (!pc->hold[i].used && dlen <= 1100) {
                pc->hold[i].used = 1;
                pc->hold[i].tsn = tsn;
                pc->hold[i].stream = stream;
                pc->hold[i].ppid = ppid;
                pc->hold[i].flags = flags;
                pc->hold[i].len = dlen;
                memcpy(pc->hold[i].data, chunk + 16, dlen);
                break;
            }
    }
    sctp_send_sack(pc);
}
void rtc_queue_user_msg(struct rtc_pc *pc, int stream, int ppid,
                        const u8 *data, int len)
{
    int i;
    for (i = 0; i < 64; i++) {
        if (!pc->outq[i].used) {
            pc->outq[i].data = malloc(len > 0 ? len : 1);
            if (!pc->outq[i].data) return;
            memcpy(pc->outq[i].data, data, len);
            pc->outq[i].used = 1;
            pc->outq[i].stream = stream;
            pc->outq[i].ppid = ppid;
            pc->outq[i].len = len;
            pc->outq[i].sent = 0;
            return;
        }
    }
    rtc_marker("rtc sctp outq full pc=%d", pc->id);
}
static void sctp_send_msg(struct rtc_pc *pc, struct rtc_msg *m,
                          int retransmit)
{
    int off = 0, frag = 0;
    do {
        int take = m->len - off;
        u8 body[1200], chunk[1300];
        int flags = 0, clen;
        if (take > 1000) take = 1000;
        if (off == 0) flags |= 0x02;
        if (off + take >= m->len) flags |= 0x01;
        if (retransmit)
            put32(body, m->sent_tsn + (u32)frag);
        else
            put32(body, pc->my_tsn++);
        put16(body + 4, (u16)m->stream);
        put16(body + 6, pc->out_ssn[m->stream & 63]);
        put32(body + 8, (u32)m->ppid);
        memcpy(body + 12, m->data + off, take);
        clen = sctp_chunk(chunk, 0, flags, body, 12 + take);
        sctp_send(pc, pc->peer_vtag, chunk, clen);
        off += take;
        frag++;
    } while (off < m->len);
    if (!retransmit)
        pc->out_ssn[m->stream & 63]++;
}
static void sctp_flush_outq(struct rtc_pc *pc)
{
    int i, inflight = 0;
    if (pc->sctp_state != 3) return;
    for (i = 0; i < 64; i++)
        if (pc->outq[i].used && pc->outq[i].sent)
            inflight++;
    for (i = 0; i < 64 && inflight < 8; i++) {
        struct rtc_msg *m = &pc->outq[i];
        if (!m->used || m->sent) continue;
        m->sent = 1;
        m->sent_tsn = pc->my_tsn;
        sctp_send_msg(pc, m, 0);
        inflight++;
        pc->rto_deadline = js_host_millis() + 2000;
    }
}
static void rtc_chan_opened(struct rtc_pc *pc,
                            struct rtc_chan *ch)
{
    if (ch->state == 1) return;
    ch->state = 1;
    rtc_marker("rtc chan open pc=%d stream=%d label=%s",
               pc->id, ch->stream, ch->label);
    rtc_fire_simple(pc - R.pcs, ch - pc->chans, "open");
}
static void rtc_chan_message(struct rtc_pc *pc,
                             struct rtc_chan *ch, int ppid,
                             const u8 *data, int len)
{
    struct rtc_event ev;
    memset(&ev, 0, sizeof ev);
    ev.pc = pc - R.pcs;
    ev.chan = ch - pc->chans;
    ev.kind = (ppid == 53) ? 4 : 3;
    ev.data = malloc(len + 1);
    if (!ev.data) return;
    memcpy(ev.data, data, len);
    ev.data[len] = 0;
    ev.dlen = len;
    snprintf(ev.type, sizeof ev.type, "message");
    rtc_queue_event(&ev);
}
static void sctp_established(struct rtc_pc *pc)
{
    int i;
    if (pc->sctp_state == 3) return;
    pc->sctp_state = 3;
    pc->ice_state = 3;
    pc->heartbeat_deadline = js_host_millis() + 5000;
    rtc_marker("rtc sctp established pc=%d", pc->id);
    rtc_fire_simple(pc - R.pcs, -1, "iceconnectionstatechange");
    rtc_fire_simple(pc - R.pcs, -1, "connectionstatechange");
    /* open negotiated + DCEP channels */
    for (i = 0; i < RTC_MAXCH; i++) {
        struct rtc_chan *ch = &pc->chans[i];
        if (!ch->used || ch->state != 0) continue;
        if (ch->negotiated) {
            rtc_chan_opened(pc, ch);
        } else if (!ch->dcep_sent) {
            /* stream parity follows the DTLS role
               (client even, server odd); channels created
               before the role was known are renumbered */
            if (!ch->stream_set) {
                int base = pc->dtls_client ? 0 : 1;
                int cand = base, j;
                for (;;) {
                    int clash = 0;
                    for (j = 0; j < RTC_MAXCH; j++)
                        if (j != i && pc->chans[j].used &&
                            pc->chans[j].stream == cand &&
                            (pc->chans[j].dcep_sent ||
                             pc->chans[j].negotiated))
                            clash = 1;
                    if (!clash) break;
                    cand += 2;
                }
                ch->stream = cand;
            }
            u8 open_msg[128];
            int llen = (int)strlen(ch->label);
            int plen = (int)strlen(ch->protocol);
            open_msg[0] = 0x03;
            open_msg[1] = ch->ordered ? 0x00 : 0x80;
            put16(open_msg + 2, 0);
            put32(open_msg + 4, 0);
            put16(open_msg + 8, (u16)llen);
            put16(open_msg + 10, (u16)plen);
            memcpy(open_msg + 12, ch->label, llen);
            memcpy(open_msg + 12 + llen, ch->protocol, plen);
            ch->dcep_sent = 1;
            rtc_queue_user_msg(pc, ch->stream, 50, open_msg,
                               12 + llen + plen);
        }
    }
    sctp_flush_outq(pc);
}
static void rtc_sctp_input(struct rtc_pc *pc, const u8 *data,
                           int len)
{
    int o = 12;
    u32 crc;
    if (len < 12) return;
    {
        u8 tmp[1500];
        if (len > (int)sizeof tmp) return;
        memcpy(tmp, data, len);
        memset(tmp + 8, 0, 4);
        crc = rtc_crc32c(tmp, len);
        if (tmp[8] || 1) {
            u32 want = data[8] | (data[9] << 8) |
                       ((u32)data[10] << 16) |
                       ((u32)data[11] << 24);
            if (crc != want) {
                rtc_marker("rtc sctp crc fail pc=%d", pc->id);
                return;
            }
        }
    }
    while (o + 4 <= len) {
        int type = data[o];
        int clen = get16(data + o + 2);
        const u8 *chunk = data + o;
        if (clen < 4 || o + clen > len) return;
        switch (type) {
        case 1: { /* INIT */
            u8 body[80], out[128];
            int bl = 0, olen;
            if (clen < 20) break;
            pc->peer_vtag = get32(chunk + 4);
            pc->peer_tsn_next = get32(chunk + 16);
            if (!pc->my_vtag) {
                js_host_rtc_rng((u8 *)&pc->my_vtag, 4);
                if (!pc->my_vtag) pc->my_vtag = 1;
                js_host_rtc_rng((u8 *)&pc->my_tsn, 4);
            }
            put32(body + bl, pc->my_vtag); bl += 4;
            put32(body + bl, 65535); bl += 4;
            put16(body + bl, 256); bl += 2;
            put16(body + bl, 256); bl += 2;
            put32(body + bl, pc->my_tsn); bl += 4;
            /* state cookie param */
            put16(body + bl, 7); bl += 2;
            put16(body + bl, 4 + 16); bl += 2;
            js_host_rtc_rng(pc->cookie_data, 16);
            pc->cookie_data_len = 16;
            memcpy(body + bl, pc->cookie_data, 16); bl += 16;
            olen = sctp_chunk(out, 2, 0, body, bl);
            sctp_send(pc, pc->peer_vtag, out, olen);
            rtc_marker("rtc sctp init-ack pc=%d", pc->id);
            break;
        }
        case 2: { /* INIT ACK */
            int po;
            if (clen < 20) break;
            pc->peer_vtag = get32(chunk + 4);
            pc->peer_tsn_next = get32(chunk + 16);
            po = 20;
            while (po + 4 <= clen) {
                int pt = get16(chunk + po);
                int pl = get16(chunk + po + 2);
                if (pl < 4 || po + pl > clen) break;
                if (pt == 7) {
                    u8 out[128];
                    int olen = sctp_chunk(out, 10, 0,
                                          chunk + po + 4,
                                          pl - 4);
                    sctp_send(pc, pc->peer_vtag, out, olen);
                    pc->sctp_state = 2;
                    pc->rto_deadline =
                        js_host_millis() + 1000;
                    rtc_marker("rtc sctp cookie-echo pc=%d",
                               pc->id);
                }
                po += (pl + 3) & ~3;
            }
            break;
        }
        case 10: { /* COOKIE ECHO */
            u8 out[16];
            int olen = sctp_chunk(out, 11, 0, chunk + 4, 0);
            sctp_send(pc, pc->peer_vtag, out, olen);
            sctp_established(pc);
            break;
        }
        case 11: /* COOKIE ACK */
            sctp_established(pc);
            break;
        case 0: /* DATA */
            sctp_data_input(pc, chunk, clen);
            break;
        case 3: { /* SACK */
            u32 cum;
            int i;
            if (clen < 16) break;
            cum = get32(chunk + 4);
            for (i = 0; i < 64; i++) {
                struct rtc_msg *m = &pc->outq[i];
                if (m->used && m->sent) {
                    /* message fully acked when cum >= last
                       TSN of message: approximate with
                       sent_tsn + fragments - 1 */
                    int frags = (m->len + 999) / 1000;
                    if (frags < 1) frags = 1;
                    if ((int)(cum - (m->sent_tsn +
                                      (u32)frags - 1)) >= 0) {
                        free(m->data);
                        memset(m, 0, sizeof *m);
                    }
                }
            }
            break;
        }
        case 4: { /* HEARTBEAT -> ACK */
            u8 out[128];
            int olen = sctp_chunk(out, 5, 0, chunk + 4,
                                  clen - 4);
            sctp_send(pc, pc->peer_vtag, out, olen);
            break;
        }
        case 5: /* HEARTBEAT ACK */
            break;
        case 6: /* ABORT */
            rtc_fail(pc, "sctp-abort");
            break;
        case 130: { /* RE-CONFIG stream reset */
            int po = 4;
            while (po + 4 <= clen) {
                int pt = get16(chunk + po);
                int pl = get16(chunk + po + 2);
                if (pl < 4 || po + pl > clen) break;
                if (pt == 13 && pl >= 16) {
                    /* outgoing reset request */
                    u32 seq = get32(chunk + po + 4);
                    int stream = get16(chunk + po + 14);
                    struct rtc_chan *ch =
                        rtc_chan_by_stream(pc, stream);
                    u8 body[16], out[32];
                    int olen;
                    put16(body, 14);
                    put16(body + 2, 16);
                    put32(body + 4, seq);
                    put32(body + 8, 0); /* performed */
                    put32(body + 12, 0);
                    olen = sctp_chunk(out, 130, 0, body, 16);
                    sctp_send(pc, pc->peer_vtag, out, olen);
                    if (ch && ch->state != 3) {
                        ch->state = 3;
                        rtc_fire_simple(pc - R.pcs,
                                        ch - pc->chans,
                                        "close");
                    }
                } else if (pt == 14 && pl >= 12) {
                    /* reset response: close our side */
                    int i;
                    for (i = 0; i < RTC_MAXCH; i++) {
                        struct rtc_chan *ch = &pc->chans[i];
                        if (ch->used && ch->state == 2) {
                            ch->state = 3;
                            rtc_fire_simple(pc - R.pcs, i,
                                            "close");
                        }
                    }
                }
                po += (pl + 3) & ~3;
            }
            break;
        }
        default:
            break;
        }
        o += (clen + 3) & ~3;
    }
}

/* ---------- RTC-S3 media data plane ---------- */
static void rtc_rtcp_send_reports(struct rtc_pc *pc);
static struct rtc_tr *rtc_tr_by_ssrc(struct rtc_pc *pc,
                                     u32 ssrc)
{
    int i;
    for (i = 0; i < RTC_MAXTR; i++)
        if (pc->trs[i].used && pc->trs[i].r_ssrc == ssrc &&
            ssrc != 0)
            return &pc->trs[i];
    return 0;
}
static void rtc_rtp_send(struct rtc_pc *pc,
                         struct rtc_tr *tr, int marker,
                         const u8 *payload, int plen)
{
    u8 pkt[RTC_DGRAM_MAX];
    u8 tag[20], rocb[4];
    int pt = tr->kind == 1 ? RTC_PT_VIDEO : RTC_PT_AUDIO;
    if (12 + plen + 10 > RTC_DGRAM_MAX)
        return;
    pkt[0] = 0x80;
    pkt[1] = (u8)((marker ? 0x80 : 0) | pt);
    put16(pkt + 2, tr->seq);
    put32(pkt + 4, tr->ts);
    put32(pkt + 8, tr->ssrc);
    memcpy(pkt + 12, payload, plen);
    srtp_crypt(pc->srtp_wkey, pc->srtp_wsalt, tr->ssrc,
               tr->sroc >> 16,
               (tr->sroc << 16) | tr->seq,
               pkt + 12, plen);
    put32(rocb, tr->sroc);
    hmac_sha1_2(pc->srtp_wauth, 20, pkt, 12 + plen,
                rocb, 4, tag);
    memcpy(pkt + 12 + plen, tag, 10);
    rtc_send_selected(pc, pkt, 12 + plen + 10);
    pc->pair_bytes_sent += 12 + plen + 10;
    tr->spkts++;
    tr->sbytes += plen;
    if (++tr->seq == 0)
        tr->sroc++;
}
static u8 rtc_rgba[640 * 480 * 4];
static u8 rtc_enc_out[128 * 1024];
static void rtc_send_video_frame(struct rtc_pc *pc,
                                 struct rtc_tr *tr)
{
    int kind, w, h, fps, en, ended, source;
    int out_len = 0, is_key = 0, desc_len = 0;
    int off;
    if (record_track_info(tr->track_idx, &kind, &w, &h,
                          &fps, &en, &ended, &source) != 0)
        return;
    if (w <= 0) w = 320;
    if (h <= 0) h = 240;
    if (w > 640) w = 640;
    if (h > 480) h = 480;
    if (!tr->venc || tr->enc_w != w || tr->enc_h != h) {
        if (tr->venc) {
            enc_video_free(tr->venc);
            free(tr->venc);
        }
        tr->venc = malloc(sizeof *tr->venc);
        if (!tr->venc)
            return;
        if (enc_video_init(tr->venc, ENC_VP8, w, h,
                           800000, fps > 0 ? fps : 10) != 0) {
            free(tr->venc);
            tr->venc = 0;
            return;
        }
        tr->enc_w = w;
        tr->enc_h = h;
    }
    if (record_track_frame_rgba(tr->track_idx,
                                (int)tr->frame_idx,
                                rtc_rgba, w, h) != 0)
        return;
    if (enc_video_frame(tr->venc, rtc_rgba, 1, 0,
                        rtc_enc_out,
                        (int)sizeof rtc_enc_out,
                        &out_len, &is_key, 0,
                        &desc_len) != 0 || out_len <= 0)
        return;
    if (!tr->ts_started) {
        js_host_rtc_rng((u8 *)&tr->ts, 4);
        tr->ts_started = 1;
    }
    /* RFC 7741 subset: 1-byte descriptor, S=1 on the
       first packet of the frame, PartID 0 */
    off = 0;
    while (off < out_len) {
        u8 pay[1001];
        int chunk = out_len - off;
        int last;
        if (chunk > 1000)
            chunk = 1000;
        last = off + chunk >= out_len;
        pay[0] = off == 0 ? 0x10 : 0x00;
        memcpy(pay + 1, rtc_enc_out + off, chunk);
        rtc_rtp_send(pc, tr, last, pay, chunk + 1);
        off += chunk;
    }
    tr->sframes++;
    tr->frame_idx++;
    tr->want_key = 0;
    {
        int f = fps > 0 ? fps : 10;
        if (f > 30) f = 30;
        tr->ts += (u32)(90000 / f);
    }
}
static void rtc_send_audio_packet(struct rtc_pc *pc,
                                  struct rtc_tr *tr)
{
    short pcm[960];
    u8 out[1500];
    int out_len = 0, desc_len = 0;
    if (!tr->aenc) {
        tr->aenc = malloc(sizeof *tr->aenc);
        if (!tr->aenc)
            return;
        if (enc_audio_init(tr->aenc, ENC_OPUS, 48000, 1,
                           64000) != 0) {
            free(tr->aenc);
            tr->aenc = 0;
            return;
        }
    }
    if (record_track_pcm(tr->track_idx, tr->sample0, pcm,
                         960) != 0)
        return;
    if (!tr->ts_started) {
        js_host_rtc_rng((u8 *)&tr->ts, 4);
        tr->ts_started = 1;
    }
    if (enc_audio_frame(tr->aenc, pcm, 960, out,
                        (int)sizeof out, &out_len, 0,
                        &desc_len) != 0)
        return;
    tr->sample0 += 960;
    if (out_len > 0) {
        /* one-frame encoder lag: first call yields
           nothing; ts still advances per packet sent */
        rtc_rtp_send(pc, tr, tr->sframes == 0, out,
                     out_len);
        tr->sframes++;
        tr->ts += 960;
    }
}
static int rtc_tr_can_send(struct rtc_tr *tr)
{
    return tr->used && !tr->stopped &&
           tr->track_idx >= 0 &&
           (tr->cur_dir == 0 || tr->cur_dir == 1);
}
static void rtc_media_pump(struct rtc_pc *pc, u64 now)
{
    int i;
    if (pc->dtls_state != 2 || !pc->pair_valid ||
        !pc->srtp_ready || pc->closed)
        return;
    for (i = 0; i < RTC_MAXTR; i++) {
        struct rtc_tr *tr = &pc->trs[i];
        if (!rtc_tr_can_send(tr))
            continue;
        if (tr->kind == 1) {
            int kind, w, h, fps, en, ended, source;
            int interval;
            if (record_track_info(tr->track_idx, &kind,
                                  &w, &h, &fps, &en,
                                  &ended, &source) != 0)
                continue;
            if (fps <= 0) fps = 10;
            if (fps > 15) fps = 15;
            interval = 1000 / fps;
            if (tr->next_ms == 0)
                tr->next_ms = now;
            if ((int)(now - tr->next_ms) < 0)
                continue;
            rtc_send_video_frame(pc, tr);
            tr->next_ms += (u64)interval;
            if ((int)(now - tr->next_ms) > interval * 2)
                tr->next_ms = now + (u64)interval;
        } else {
            int sent = 0;
            if (tr->next_ms == 0)
                tr->next_ms = now;
            while ((int)(now - tr->next_ms) >= 0 &&
                   sent < 4) {
                rtc_send_audio_packet(pc, tr);
                tr->next_ms += 20;
                sent++;
            }
            if ((int)(now - tr->next_ms) > 200)
                tr->next_ms = now + 20;
        }
    }
    /* RTCP SR/RR every 2 s while media flows */
    if ((int)(now - pc->last_rtcp_ms) >= 2000) {
        int any = 0;
        for (i = 0; i < RTC_MAXTR; i++)
            if (pc->trs[i].used &&
                (pc->trs[i].spkts > 0 ||
                 pc->trs[i].rpkts > 0))
                any = 1;
        if (any) {
            pc->last_rtcp_ms = now;
            rtc_rtcp_send_reports(pc);
        }
    }
}
/* SRTCP protect + send one compound RTCP packet */
static void rtc_srtcp_send(struct rtc_pc *pc, u8 *pkt,
                           int len)
{
    u8 tag[20];
    u32 ssrc;
    if (len < 8 || len + 14 > RTC_DGRAM_MAX)
        return;
    ssrc = get32(pkt + 4);
    srtp_crypt(pc->srtcp_wkey, pc->srtcp_wsalt, ssrc, 0,
               pc->srtcp_index, pkt + 8, len - 8);
    put32(pkt + len, 0x80000000u | pc->srtcp_index);
    pc->srtcp_index++;
    hmac_sha1(pc->srtcp_wauth, 20, pkt, len + 4, tag);
    memcpy(pkt + len + 4, tag, 10);
    rtc_send_selected(pc, pkt, len + 14);
    pc->pair_bytes_sent += len + 14;
    pc->rtcp_tx++;
}
static void rtc_rtcp_send_reports(struct rtc_pc *pc)
{
    u8 pkt[RTC_DGRAM_MAX];
    int o = 0, i;
    u64 now = js_host_millis();
    for (i = 0; i < RTC_MAXTR; i++) {
        struct rtc_tr *tr = &pc->trs[i];
        if (!tr->used || tr->stopped)
            continue;
        if (tr->spkts > 0 && o + 28 <= RTC_DGRAM_MAX - 14) {
            /* Sender Report */
            pkt[o] = 0x80;
            pkt[o + 1] = 200;
            put16(pkt + o + 2, 6);
            put32(pkt + o + 4, tr->ssrc);
            /* NTP timestamp: seconds since 1900 from
               the guest epoch base + uptime (approx,
               stated: wall clock may be uncalibrated) */
            put32(pkt + o + 8,
                  (u32)(now / 1000) + 3980000000u);
            put32(pkt + o + 12,
                  (u32)((now % 1000) * 4294967u));
            put32(pkt + o + 16, tr->ts);
            put32(pkt + o + 20, (u32)tr->spkts);
            put32(pkt + o + 24, (u32)tr->sbytes);
            o += 28;
        }
        if (tr->rpkts > 0 && o + 32 <= RTC_DGRAM_MAX - 14) {
            /* Receiver Report, one block */
            pkt[o] = 0x81;
            pkt[o + 1] = 201;
            put16(pkt + o + 2, 7);
            put32(pkt + o + 4, tr->ssrc);
            put32(pkt + o + 8, tr->r_ssrc);
            put32(pkt + o + 12, (u32)tr->rlost & 0xffffff);
            put32(pkt + o + 16,
                  (tr->roc << 16) | tr->max_seq);
            put32(pkt + o + 20, 0); /* jitter: subset */
            put32(pkt + o + 24, 0); /* LSR */
            put32(pkt + o + 28, 0); /* DLSR */
            o += 32;
        }
    }
    if (o > 0)
        rtc_srtcp_send(pc, pkt, o);
}
static void rtc_send_pli(struct rtc_pc *pc,
                         struct rtc_tr *tr)
{
    u8 pkt[12];
    u64 now = js_host_millis();
    if ((int)(now - tr->pli_ms) < 500)
        return;
    tr->pli_ms = now;
    pkt[0] = 0x81;
    pkt[1] = 206;
    put16(pkt + 2, 2);
    put32(pkt + 4, tr->ssrc);
    put32(pkt + 8, tr->r_ssrc);
    rtc_srtcp_send(pc, pkt, 12);
    tr->pli_sent++;
}
static void rtc_rtcp_input(struct rtc_pc *pc, u8 *data,
                           int len)
{
    u8 tag[20];
    int o = 0;
    if (len < 8 + 14 || !pc->srtp_ready)
        return;
    hmac_sha1(pc->srtcp_rauth, 20, data, len - 10, tag);
    if (memcmp(tag, data + len - 10, 10) != 0) {
        rtc_marker("rtc srtcp auth fail pc=%d len=%d",
                   pc->id, len);
        return;
    }
    {
        u32 eidx = get32(data + len - 14);
        int plen = len - 14;
        if (eidx & 0x80000000u)
            srtp_crypt(pc->srtcp_rkey, pc->srtcp_rsalt,
                       get32(data + 4), 0,
                       eidx & 0x7fffffffu, data + 8,
                       plen - 8);
        pc->rtcp_rx++;
        pc->pair_bytes_recv += len;
        while (o + 4 <= plen) {
            int pt = data[o + 1];
            int words = get16(data + o + 2);
            int blen = (words + 1) * 4;
            if (blen < 4 || o + blen > plen)
                break;
            if (pt == 206 && (data[o] & 31) == 1 &&
                blen >= 12) {
                struct rtc_tr *tr =
                    rtc_tr_by_ssrc(pc, get32(data + o + 8));
                /* PLI names the media SSRC we send;
                   match by our sender SSRC instead */
                int i;
                if (!tr)
                    for (i = 0; i < RTC_MAXTR; i++)
                        if (pc->trs[i].used &&
                            pc->trs[i].ssrc ==
                                get32(data + o + 8))
                            tr = &pc->trs[i];
                if (tr) {
                    tr->pli_rx++;
                    tr->want_key = 1;
                }
            }
            o += blen;
        }
    }
}
static unsigned short rtc_f565[640 * 480];
static void rtc_vp8_frame_done(struct rtc_pc *pc,
                               struct rtc_tr *tr)
{
    int w = 0, h = 0, rc;
    if (tr->r_track < 0 || tr->reasm_len <= 0)
        return;
    rc = rtc_vp8_decode(pc->id * 8 +
                            (int)(tr - pc->trs) + 1,
                        tr->reasm, tr->reasm_len,
                        rtc_f565, 640, &w, &h);
    if (rc == 0 && w > 0 && h > 0) {
        record_remote_frame(tr->r_track, rtc_f565, 640,
                            w, h);
        tr->rframes++;
        if (tr->rframes == 1 || tr->rframes % 50 == 0)
            rtc_marker("rtc video frame pc=%d n=%ld "
                       "%dx%d", pc->id, tr->rframes,
                       w, h);
    } else {
        tr->rdropped++;
        rtc_send_pli(pc, tr);
    }
}
static void rtc_rtp_input(struct rtc_pc *pc, u8 *data,
                          int len)
{
    int pt, marker, plen;
    u16 seq;
    u32 ts, ssrc, roc;
    struct rtc_tr *tr;
    u8 tag[20], rocb[4];
    if (len < 12 + 10 || !pc->srtp_ready)
        return;
    marker = data[1] & 0x80;
    pt = data[1] & 0x7f;
    seq = get16(data + 2);
    ts = get32(data + 4);
    ssrc = get32(data + 8);
    tr = rtc_tr_by_ssrc(pc, ssrc);
    if (!tr) {
        /* adopt: first transceiver of matching kind
           without a remote SSRC yet */
        int kind = pt == RTC_PT_VIDEO ? 1 :
                   pt == RTC_PT_AUDIO ? 2 : 0;
        int i;
        if (!kind)
            return;
        for (i = 0; i < RTC_MAXTR; i++)
            if (pc->trs[i].used &&
                pc->trs[i].kind == kind &&
                pc->trs[i].r_ssrc == 0 &&
                (pc->trs[i].cur_dir == 0 ||
                 pc->trs[i].cur_dir == 2)) {
                tr = &pc->trs[i];
                tr->r_ssrc = ssrc;
                break;
            }
        if (!tr)
            return;
    }
    /* ROC estimation (RFC 3711 A.1) */
    if (!tr->seq_init)
        roc = 0;
    else if (seq > tr->max_seq)
        roc = (seq - tr->max_seq < 0x8000) ? tr->roc
                                           : tr->roc - 1;
    else
        roc = (tr->max_seq - seq < 0x8000) ? tr->roc
                                           : tr->roc + 1;
    plen = len - 12 - 10;
    put32(rocb, roc);
    hmac_sha1_2(pc->srtp_rauth, 20, data, len - 10,
                rocb, 4, tag);
    if (memcmp(tag, data + len - 10, 10) != 0) {
        rtc_marker("rtc srtp auth fail pc=%d pt=%d",
                   pc->id, pt);
        return;
    }
    srtp_crypt(pc->srtp_rkey, pc->srtp_rsalt, ssrc,
               roc >> 16, (roc << 16) | seq, data + 12,
               plen);
    pc->pair_bytes_recv += len;
    if (!tr->seq_init) {
        tr->seq_init = 1;
        tr->max_seq = seq;
        tr->roc = roc;
    } else {
        u32 ext = (roc << 16) | seq;
        u32 maxext = (tr->roc << 16) | tr->max_seq;
        if ((int)(ext - maxext) > 0) {
            if (ext - maxext > 1)
                tr->rlost += (long)(ext - maxext - 1);
            tr->max_seq = seq;
            tr->roc = roc;
        }
    }
    tr->rpkts++;
    tr->rbytes += plen;
    tr->last_ts = ts;
    tr->last_rx_ms = js_host_millis();
    if (tr->kind == 1) {
        /* VP8 depacketize (RFC 7741 subset) */
        const u8 *pay = data + 12;
        int off = 1, start;
        if (plen < 2)
            return;
        start = (pay[0] & 0x10) && (pay[0] & 0x0f) == 0;
        if (pay[0] & 0x80) {
            /* extended descriptor */
            if (plen < 3)
                return;
            off = 2;
            if (pay[1] & 0x80) off += (pay[2] & 0x80) ? 2 : 1;
            if (pay[1] & 0x40) off += 1;
            if (pay[1] & 0x20) off += 1;
            if (pay[1] & 0x10) off += 1;
            if (off >= plen)
                return;
        }
        if (start || !tr->reasm_active ||
            tr->reasm_ts != ts) {
            if (tr->reasm_active && !start &&
                tr->reasm_ts != ts)
                tr->rdropped++;
            tr->reasm_len = 0;
            tr->reasm_ts = ts;
            tr->reasm_active = start;
            if (!start) {
                tr->rdropped++;
                rtc_send_pli(pc, tr);
                return;
            }
        }
        if (tr->reasm_len + (plen - off) > tr->reasm_cap) {
            int ncap = tr->reasm_cap ? tr->reasm_cap * 2
                                     : 65536;
            u8 *nb;
            while (ncap < tr->reasm_len + plen - off)
                ncap *= 2;
            if (ncap > 512 * 1024) {
                tr->reasm_active = 0;
                tr->rdropped++;
                return;
            }
            nb = realloc(tr->reasm, ncap);
            if (!nb)
                return;
            tr->reasm = nb;
            tr->reasm_cap = ncap;
        }
        memcpy(tr->reasm + tr->reasm_len, pay + off,
               plen - off);
        tr->reasm_len += plen - off;
        if (marker) {
            rtc_vp8_frame_done(pc, tr);
            tr->reasm_active = 0;
            tr->reasm_len = 0;
        }
    } else {
        /* Opus packet -> PCM (per-packet decode;
           CELT overlap loss stated) */
        struct media_pkt pkt;
        struct media_info info;
        short pcm[960];
        int n;
        pkt.off = 0;
        pkt.len = (unsigned int)plen;
        pkt.time_ms = 0;
        pkt.key = 1;
        n = media_decode_opus_packets(data + 12, &pkt, 1,
                                      1, 0, 0, pcm, 960,
                                      48000, &info);
        if (n > 0 && tr->r_track >= 0) {
            record_remote_pcm(tr->r_track, pcm, n);
            tr->rframes++;
        } else if (n <= 0)
            tr->rdropped++;
    }
}

/* ---------- failure / close ---------- */
static void rtc_fail(struct rtc_pc *pc, const char *why)
{
    if (pc->closed) return;
    pc->ice_state = 4;
    rtc_marker("rtc fail pc=%d why=%s", pc->id, why);
    rtc_fire_simple(pc - R.pcs, -1, "iceconnectionstatechange");
    rtc_fire_simple(pc - R.pcs, -1, "connectionstatechange");
}

/* ---------- SDP ---------- */
static const char *rtc_dir_str(int dir)
{
    switch (dir) {
    case 1: return "sendonly";
    case 2: return "recvonly";
    case 3: return "inactive";
    default: return "sendrecv";
    }
}
static void sdp_append(struct rtc_pc *pc, const char *line)
{
    int cur = (int)strlen(pc->local_sdp);
    int ll = (int)strlen(line);
    if (cur + ll < (int)sizeof pc->local_sdp)
        memcpy(pc->local_sdp + cur, line, ll + 1);
}
static void sdp_append_cands(struct rtc_pc *pc)
{
    int i;
    for (i = 0; i < pc->nlocal_cands; i++) {
        char line[192], cip[24];
        struct rtc_cand *c = &pc->local_cands[i];
        ip_str(c->ip, cip);
        snprintf(line, sizeof line,
            "a=candidate:%d 1 udp %u %s %d typ %s%s\r\n",
            i + 1, c->priority, cip, c->port,
            c->type == 1 ? "srflx" : c->type == 2 ? "relay" :
            "host",
            c->type == 1 ? " raddr 0.0.0.0 rport 0" : "");
        sdp_append(pc, line);
    }
    sdp_append(pc, "a=end-of-candidates\r\n");
}
static void rtc_make_sdp(struct rtc_pc *pc, const char *type)
{
    char ip[24], bundle[64], line[512];
    int i, bo = 0;
    ip_str(pc->local_ip, ip);
    bo += snprintf(bundle + bo, sizeof bundle - bo, "0");
    for (i = 0; i < RTC_MAXTR; i++)
        if (pc->trs[i].used && !pc->trs[i].stopped)
            bo += snprintf(bundle + bo,
                           sizeof bundle - bo, " %s",
                           pc->trs[i].mid);
    snprintf(pc->local_sdp, sizeof pc->local_sdp,
        "v=0\r\n"
        "o=- %u 2 IN IP4 %s\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE %s\r\n"
        "a=msid-semantic: WMS\r\n"
        "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
        "c=IN IP4 %s\r\n"
        "a=ice-ufrag:%s\r\n"
        "a=ice-pwd:%s\r\n"
        "a=ice-options:trickle\r\n"
        "a=fingerprint:sha-256 %s\r\n"
        "a=setup:%s\r\n"
        "a=mid:0\r\n"
        "a=sctp-port:5000\r\n"
        "a=max-message-size:8192\r\n",
        pc->session_id, ip, bundle, ip, pc->local_ufrag,
        pc->local_pwd, pc->local_fingerprint,
        pc->setup == 1 ? "active" :
        pc->setup == 2 ? "passive" : "actpass");
    sdp_append_cands(pc);
    /* RTC-S3 media sections (bundle, rtcp-mux) */
    for (i = 0; i < RTC_MAXTR; i++) {
        struct rtc_tr *tr = &pc->trs[i];
        int dir;
        if (!tr->used || tr->stopped)
            continue;
        dir = tr->cur_dir >= 0 ? tr->cur_dir : tr->dir;
        if (tr->kind == 1)
            snprintf(line, sizeof line,
                "m=video 9 UDP/TLS/RTP/SAVPF %d\r\n",
                RTC_PT_VIDEO);
        else
            snprintf(line, sizeof line,
                "m=audio 9 UDP/TLS/RTP/SAVPF %d\r\n",
                RTC_PT_AUDIO);
        sdp_append(pc, line);
        snprintf(line, sizeof line, "c=IN IP4 %s\r\n", ip);
        sdp_append(pc, line);
        snprintf(line, sizeof line,
            "a=rtcp:9 IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:%s\r\n"
            "a=ice-pwd:%s\r\n"
            "a=ice-options:trickle\r\n"
            "a=fingerprint:sha-256 %s\r\n"
            "a=setup:%s\r\n"
            "a=mid:%s\r\n"
            "a=%s\r\n"
            "a=rtcp-mux\r\n"
            "a=rtcp-rsize\r\n",
            pc->local_ufrag, pc->local_pwd,
            pc->local_fingerprint,
            pc->setup == 1 ? "active" :
            pc->setup == 2 ? "passive" : "actpass",
            tr->mid, rtc_dir_str(dir));
        sdp_append(pc, line);
        if (tr->kind == 1) {
            snprintf(line, sizeof line,
                "a=rtpmap:%d VP8/90000\r\n"
                "a=rtcp-fb:%d nack pli\r\n"
                "a=rtcp-fb:%d ccm fir\r\n",
                RTC_PT_VIDEO, RTC_PT_VIDEO, RTC_PT_VIDEO);
        } else {
            snprintf(line, sizeof line,
                "a=rtpmap:%d opus/48000/2\r\n"
                "a=fmtp:%d minptime=10;useinbandfec=1\r\n",
                RTC_PT_AUDIO, RTC_PT_AUDIO);
        }
        sdp_append(pc, line);
        if (dir == 0 || dir == 1) {
            const char *sid = tr->stream_idx >= 0
                ? record_stream_id(tr->stream_idx) : "-";
            const char *tid = tr->track_idx >= 0
                ? record_track_id(tr->track_idx) : "-";
            snprintf(line, sizeof line,
                "a=msid:%s %s\r\n"
                "a=ssrc:%u cname:alexsim\r\n"
                "a=ssrc:%u msid:%s %s\r\n",
                sid, tid, tr->ssrc, tr->ssrc, sid, tid);
            sdp_append(pc, line);
        }
        sdp_append_cands(pc);
    }
    snprintf(pc->local_type, sizeof pc->local_type, "%s", type);
}
static const char *sdp_find(const char *sdp, const char *key)
{
    const char *p = sdp;
    int klen = (int)strlen(key);
    while (*p) {
        if (strncmp(p, key, klen) == 0)
            return p + klen;
        while (*p && *p != '\n') p++;
        if (*p) p++;
    }
    return 0;
}
static int sdp_value(const char *sdp, const char *key,
                     char *out, int outlen)
{
    const char *v = sdp_find(sdp, key);
    int i = 0;
    if (!v) return -1;
    while (v[i] && v[i] != '\r' && v[i] != '\n' &&
           i < outlen - 1) {
        out[i] = v[i];
        i++;
    }
    out[i] = 0;
    return 0;
}
static int parse_ip(const char *s, u32 *out)
{
    return ip_parse(s, out);
}
static int parse_candidate_str(const char *s, struct rtc_cand *c)
{
    /* candidate:<found> <comp> <proto> <prio> <ip> <port>
       typ <type> ... */
    char tok[9][64];
    int ntok = 0;
    const char *p = s;
    if (strncmp(p, "candidate:", 10) != 0) return -1;
    p += 10;
    while (*p && ntok < 9) {
        int i = 0;
        while (*p == ' ') p++;
        if (!*p) break;
        while (*p && *p != ' ' && i < 63)
            tok[ntok][i++] = *p++;
        tok[ntok][i] = 0;
        while (*p && *p != ' ') p++;
        ntok++;
    }
    if (ntok < 8) return -1;
    if (parse_ip(tok[4], &c->ip) != 0) return -1;
    c->port = atoi(tok[5]);
    c->priority = atoi(tok[3]);
    c->type = strcmp(tok[7], "srflx") == 0 ? 1 :
              strcmp(tok[7], "relay") == 0 ? 2 : 0;
    return 0;
}
static void rtc_maybe_start_ice(struct rtc_pc *pc)
{
    int i;
    if (pc->closed || pc->ice_started) return;
    if (!pc->local_type[0] || !pc->remote_type[0]) return;
    if (pc->gathering_state != 2) return;
    pc->ice_started = 1;
    pc->ice_state = 1;
    rtc_fire_simple(pc - R.pcs, -1, "iceconnectionstatechange");
    rtc_fire_simple(pc - R.pcs, -1, "connectionstatechange");
    rtc_marker("rtc ice checking pc=%d controlling=%d "
               "remote_cands=%d", pc->id, pc->controlling,
               pc->nremote_cands);
    for (i = 0; i < pc->nremote_cands; i++)
        rtc_ice_send_check(pc, pc->remote_cands[i].ip,
                           pc->remote_cands[i].port,
                           pc->controlling);
}
static void rtc_gather_done(struct rtc_pc *pc)
{
    int i;
    if (pc->gathering_state == 2) return;
    pc->gathering_state = 2;
    rtc_fire_simple(pc - R.pcs, -1, "icegatheringstatechange");
    for (i = 0; i < pc->nlocal_cands; i++) {
        struct rtc_event ev;
        memset(&ev, 0, sizeof ev);
        ev.pc = pc - R.pcs; ev.chan = -1; ev.kind = 1;
        ev.cand_ip = pc->local_cands[i].ip;
        ev.cand_port = pc->local_cands[i].port;
        ev.cand_type = pc->local_cands[i].type;
        ev.cand_prio = (int)pc->local_cands[i].priority;
        snprintf(ev.type, sizeof ev.type, "icecandidate");
        rtc_queue_event(&ev);
    }
    {
        struct rtc_event ev;
        memset(&ev, 0, sizeof ev);
        ev.pc = pc - R.pcs; ev.chan = -1; ev.kind = 1;
        ev.cand_port = 0;
        snprintf(ev.type, sizeof ev.type, "icecandidate");
        rtc_queue_event(&ev);
    }
    if (pc->local_type[0])
        rtc_make_sdp(pc, pc->local_type);
    rtc_maybe_start_ice(pc);
}
static void rtc_start_gather(struct rtc_pc *pc)
{
    if (pc->gathering_state != 0) return;
    pc->gathering_state = 1;
    rtc_fire_simple(pc - R.pcs, -1, "icegatheringstatechange");
    pc->local_ip = js_host_rtc_local_ip();
    if (!pc->local_ip) pc->local_ip = 0x0a00020fu;
    pc->local_port = 49152 + pc->id * 2;
    pc->nlocal_cands = 0;
    {
        struct rtc_cand *c = &pc->local_cands[pc->nlocal_cands++];
        c->ip = pc->local_ip;
        c->port = pc->local_port;
        c->type = 0;
        c->priority = 0x7e0001ff;
    }
    if (pc->stun_ip && pc->stun_port) {
        u8 buf[64];
        int off = 20;
        put16(buf, STUN_BINDING_REQ);
        put16(buf + 2, 0);
        put32(buf + 4, 0x2112A442u);
        js_host_rtc_rng(pc->stun_gather_txid, 12);
        memcpy(buf + 8, pc->stun_gather_txid, 12);
        pc->stun_state = 1;
        pc->gather_deadline = js_host_millis() + 800;
        rtc_send_dgram(pc, pc->stun_ip, pc->stun_port, buf,
                       off);
    } else {
        rtc_gather_done(pc);
    }
}

/* ---------- JS API ---------- */
static JSValue rtc_promise(JSContext *ctx, JSValue *resolving)
{
    return JS_NewPromiseCapability(ctx, resolving);
}
static void rtc_resolve(struct rtc_pc *pc, JSValue *resolving,
                        JSValue val)
{
    /* queue for rtc_tick settlement (host context) */
    int i;
    for (i = 0; i < 16; i++) {
        if (!pc->promises[i].used) {
            pc->promises[i].used = 1;
            pc->promises[i].resolve = resolving[0];
            pc->promises[i].reject = resolving[1];
            pc->promises[i].value = val;
            pc->promises[i].is_reject = 0;
            return;
        }
    }
    JS_FreeValue(R.ctx, resolving[0]);
    JS_FreeValue(R.ctx, resolving[1]);
    JS_FreeValue(R.ctx, val);
}
static JSValue rtc_desc_obj(JSContext *ctx, const char *type,
                            const char *sdp)
{
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "type", JS_NewString(ctx, type));
    JS_SetPropertyStr(ctx, o, "sdp", JS_NewString(ctx, sdp));
    return o;
}
static JSValue rtc_cand_obj(JSContext *ctx, struct rtc_pc *pc,
                            u32 ip, int port, int type,
                            int prio)
{
    JSValue o = JS_NewObject(ctx);
    char cand[256], cip[24];
    ip_str(ip, cip);
    snprintf(cand, sizeof cand,
             "candidate:1 1 udp %d %s %d typ %s generation 0 "
             "ufrag %s network-id 1",
             prio, cip, port,
             type == 1 ? "srflx" : type == 2 ? "relay" : "host",
             pc->local_ufrag);
    JS_SetPropertyStr(ctx, o, "candidate",
                      JS_NewString(ctx, cand));
    JS_SetPropertyStr(ctx, o, "sdpMid", JS_NewString(ctx, "0"));
    JS_SetPropertyStr(ctx, o, "sdpMLineIndex",
                      JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, o, "foundation",
                      JS_NewString(ctx, "1"));
    JS_SetPropertyStr(ctx, o, "component",
                      JS_NewString(ctx, "rtp"));
    JS_SetPropertyStr(ctx, o, "protocol",
                      JS_NewString(ctx, "udp"));
    JS_SetPropertyStr(ctx, o, "address", JS_NewString(ctx, cip));
    JS_SetPropertyStr(ctx, o, "port", JS_NewInt32(ctx, port));
    JS_SetPropertyStr(ctx, o, "type",
                      JS_NewString(ctx, type == 1 ? "srflx" :
                                   type == 2 ? "relay" :
                                   "host"));
    JS_SetPropertyStr(ctx, o, "priority", JS_NewInt32(ctx, prio));
    JS_SetPropertyStr(ctx, o, "usernameFragment",
                      JS_NewString(ctx, pc->local_ufrag));
    return o;
}
static struct rtc_pc *rtc_pc_from(JSValueConst this_val)
{
    int id;
    JSValue v = JS_GetPropertyStr(R.ctx, this_val, "__rtc_id");
    if (JS_ToInt32(R.ctx, &id, v) != 0) id = -1;
    JS_FreeValue(R.ctx, v);
    if (id < 0 || id >= RTC_MAXPC || !R.pcs[id].used)
        return 0;
    return &R.pcs[id];
}
static struct rtc_chan *rtc_chan_from(JSValueConst this_val,
                                      struct rtc_pc **pc_out)
{
    int p, c;
    JSValue v = JS_GetPropertyStr(R.ctx, this_val, "__rtc_pc");
    JS_ToInt32(R.ctx, &p, v); JS_FreeValue(R.ctx, v);
    v = JS_GetPropertyStr(R.ctx, this_val, "__rtc_ch");
    JS_ToInt32(R.ctx, &c, v); JS_FreeValue(R.ctx, v);
    if (p < 0 || p >= RTC_MAXPC || c < 0 || c >= RTC_MAXCH)
        return 0;
    *pc_out = &R.pcs[p];
    if (!R.pcs[p].chans[c].used) return 0;
    return &R.pcs[p].chans[c];
}
static const char *rtc_signaling_str(struct rtc_pc *pc)
{
    switch (pc->signaling_state) {
    case 1: return "have-local-offer";
    case 2: return "have-remote-offer";
    case 3: return "stable";
    case 4: return "closed";
    default: return "stable";
    }
}
static const char *rtc_ice_str(struct rtc_pc *pc)
{
    switch (pc->ice_state) {
    case 0: return "new";
    case 1: return "checking";
    case 2: return "connected";
    case 3: return "completed";
    case 4: return "failed";
    case 5: return "disconnected";
    case 6: return "closed";
    default: return "new";
    }
}
static JSValue rtc_pc_getter(JSContext *ctx,
                             JSValueConst this_val, int magic)
{
    struct rtc_pc *pc = rtc_pc_from(this_val);
    if (!pc) return JS_UNDEFINED;
    switch (magic) {
    case 0: return JS_NewString(ctx, rtc_signaling_str(pc));
    case 1: return JS_NewString(ctx, rtc_ice_str(pc));
    case 2: return JS_NewString(ctx,
                pc->gathering_state == 0 ? "new" :
                pc->gathering_state == 1 ? "gathering" :
                "complete");
    case 3:
        if (!pc->local_type[0]) return JS_NULL;
        return rtc_desc_obj(ctx, pc->local_type, pc->local_sdp);
    case 4:
        if (!pc->remote_type[0]) return JS_NULL;
        return rtc_desc_obj(ctx, pc->remote_type,
                            pc->remote_sdp);
    case 5:
        return JS_NewString(ctx,
            pc->closed ? "closed" :
            pc->ice_state == 4 ? "failed" :
            pc->ice_state >= 2 ? "connected" :
            pc->ice_state == 1 ? "connecting" : "new");
    }
    return JS_UNDEFINED;
}
static JSValue rtc_chan_getter(JSContext *ctx,
                               JSValueConst this_val, int magic)
{
    struct rtc_pc *pc;
    struct rtc_chan *ch = rtc_chan_from(this_val, &pc);
    if (!ch) return JS_UNDEFINED;
    switch (magic) {
    case 0: return JS_NewString(ctx, ch->label);
    case 1: return JS_NewString(ctx, ch->protocol);
    case 2: return JS_NewString(ctx,
                ch->state == 0 ? "connecting" :
                ch->state == 1 ? "open" :
                ch->state == 2 ? "closing" : "closed");
    case 3: return JS_NewInt32(ctx, ch->stream);
    case 4: return JS_NewBool(ctx, ch->ordered);
    case 5: return JS_NewString(ctx,
                ch->binary_blob ? "blob" : "arraybuffer");
    case 6: {
        int i, total = 0;
        for (i = 0; i < 64; i++)
            if (pc->outq[i].used &&
                pc->outq[i].stream == ch->stream &&
                pc->outq[i].ppid != 50)
                total += pc->outq[i].len;
        return JS_NewInt32(ctx, total);
    }
    case 7: return JS_NewInt32(ctx, ch->buffered_low);
    }
    return JS_UNDEFINED;
}
static JSValue rtc_chan_setter(JSContext *ctx,
                               JSValueConst this_val,
                               JSValueConst val, int magic)
{
    struct rtc_pc *pc;
    struct rtc_chan *ch = rtc_chan_from(this_val, &pc);
    const char *s;
    if (!ch) return JS_UNDEFINED;
    if (magic == 5) {
        s = JS_ToCString(ctx, val);
        if (s) {
            ch->binary_blob = strcmp(s, "arraybuffer") != 0;
            JS_FreeCString(ctx, s);
        }
    } else if (magic == 7) {
        int v;
        JS_ToInt32(ctx, &v, val);
        ch->buffered_low = v;
    }
    return JS_UNDEFINED;
}
static JSValue rtc_add_listener(JSContext *ctx,
                                JSValueConst this_val, int argc,
                                JSValueConst *argv, int magic)
{
    /* magic 0 = pc, 1 = chan */
    const char *type;
    struct rtc_listener *lst;
    int *nlst, cap;
    if (argc < 2) return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type) return JS_UNDEFINED;
    if (magic == 0) {
        struct rtc_pc *pc = rtc_pc_from(this_val);
        if (!pc) { JS_FreeCString(ctx, type); return JS_UNDEFINED; }
        lst = pc->lst; nlst = &pc->nlst; cap = 8;
    } else {
        struct rtc_pc *pc;
        struct rtc_chan *ch = rtc_chan_from(this_val, &pc);
        if (!ch) { JS_FreeCString(ctx, type); return JS_UNDEFINED; }
        lst = ch->lst; nlst = &ch->nlst; cap = 6;
    }
    if (*nlst < cap) {
        snprintf(lst[*nlst].type, sizeof lst[*nlst].type,
                 "%s", type);
        lst[*nlst].fn = JS_DupValue(ctx, argv[1]);
        (*nlst)++;
    }
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static JSValue rtc_remove_listener(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc, JSValueConst *argv,
                                   int magic)
{
    const char *type;
    struct rtc_listener *lst;
    int *nlst, i;
    if (argc < 2) return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type) return JS_UNDEFINED;
    if (magic == 0) {
        struct rtc_pc *pc = rtc_pc_from(this_val);
        if (!pc) { JS_FreeCString(ctx, type); return JS_UNDEFINED; }
        lst = pc->lst; nlst = &pc->nlst;
    } else {
        struct rtc_pc *pc;
        struct rtc_chan *ch = rtc_chan_from(this_val, &pc);
        if (!ch) { JS_FreeCString(ctx, type); return JS_UNDEFINED; }
        lst = ch->lst; nlst = &ch->nlst;
    }
    for (i = 0; i < *nlst; i++) {
        if (strcmp(lst[i].type, type) == 0) {
            JS_FreeValue(ctx, lst[i].fn);
            memmove(&lst[i], &lst[i+1],
                    sizeof lst[0] * (*nlst - i - 1));
            (*nlst)--;
            break;
        }
    }
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}
static JSValue rtc_create_offer(JSContext *ctx,
                                JSValueConst this_val, int argc,
                                JSValueConst *argv)
{
    struct rtc_pc *pc = rtc_pc_from(this_val);
    JSValue resolving[2], promise;
    (void)argc; (void)argv;
    if (!pc || pc->closed)
        return JS_ThrowTypeError(ctx, "closed");
    pc->controlling = 1;
    pc->setup = 0; /* actpass */
    rtc_start_gather(pc);
    rtc_make_sdp(pc, "offer");
    promise = rtc_promise(ctx, resolving);
    rtc_resolve(pc, resolving,
                rtc_desc_obj(ctx, "offer", pc->local_sdp));
    return promise;
}
static JSValue rtc_create_answer(JSContext *ctx,
                                 JSValueConst this_val, int argc,
                                 JSValueConst *argv)
{
    struct rtc_pc *pc = rtc_pc_from(this_val);
    JSValue resolving[2], promise;
    (void)argc; (void)argv;
    if (!pc || pc->closed)
        return JS_ThrowTypeError(ctx, "closed");
    pc->controlling = 0;
    pc->setup = 1; /* active: DTLS client */
    rtc_start_gather(pc);
    rtc_make_sdp(pc, "answer");
    promise = rtc_promise(ctx, resolving);
    rtc_resolve(pc, resolving,
                rtc_desc_obj(ctx, "answer", pc->local_sdp));
    return promise;
}
static JSValue rtc_set_local(JSContext *ctx,
                             JSValueConst this_val, int argc,
                             JSValueConst *argv)
{
    struct rtc_pc *pc = rtc_pc_from(this_val);
    JSValue resolving[2], promise, tv;
    const char *type;
    if (!pc || pc->closed || argc < 1)
        return JS_ThrowTypeError(ctx, "closed");
    tv = JS_GetPropertyStr(ctx, argv[0], "type");
    type = JS_ToCString(ctx, tv);
    JS_FreeValue(ctx, tv);
    if (type) {
        snprintf(pc->local_type, sizeof pc->local_type, "%s",
                 type);
        JS_FreeCString(ctx, type);
    }
    if (strcmp(pc->local_type, "offer") == 0)
        pc->signaling_state = 1;
    else if (strcmp(pc->local_type, "answer") == 0)
        pc->signaling_state = 3;
    rtc_make_sdp(pc, pc->local_type);
    rtc_fire_simple(pc - R.pcs, -1, "signalingstatechange");
    promise = rtc_promise(ctx, resolving);
    rtc_resolve(pc, resolving, JS_UNDEFINED);
    rtc_maybe_start_ice(pc);
    return promise;
}
/* RTC-S3: parse m=audio/m=video sections of the
   remote description, negotiate directions, create
   receiver tracks + queue ontrack. */
static int rtc_dir_parse(const char *sec, int seclen)
{
    /* direction attribute within one section */
    static const char *names[4] = {
        "a=sendrecv", "a=sendonly", "a=recvonly",
        "a=inactive" };
    int i;
    for (i = 0; i < 4; i++) {
        const char *p = sec;
        int nl = (int)strlen(names[i]);
        while (p < sec + seclen) {
            const char *hit = strstr(p, names[i]);
            if (!hit || hit >= sec + seclen)
                break;
            if (hit == sec || hit[-1] == '\n')
                return i;
            p = hit + 1;
        }
        (void)nl;
    }
    return 0;
}
static int rtc_negotiate_dir(int local, int remote)
{
    /* remote dir is from the peer's point of view */
    int can_send = (local == 0 || local == 1) &&
                   (remote == 0 || remote == 2);
    int can_recv = (local == 0 || local == 2) &&
                   (remote == 0 || remote == 1);
    if (can_send && can_recv) return 0;
    if (can_send) return 1;
    if (can_recv) return 2;
    return 3;
}
static struct rtc_tr *rtc_tr_alloc(struct rtc_pc *pc,
                                   int kind, int dir);
static JSValue rtc_sender_obj(JSContext *ctx,
                              struct rtc_pc *pc,
                              struct rtc_tr *tr);
static JSValue rtc_receiver_obj(JSContext *ctx,
                                struct rtc_pc *pc,
                                struct rtc_tr *tr);
static JSValue rtc_tr_obj(JSContext *ctx,
                          struct rtc_pc *pc,
                          struct rtc_tr *tr);
static void rtc_parse_remote_media(JSContext *ctx,
                                   struct rtc_pc *pc,
                                   const char *sdp)
{
    const char *p = sdp;
    while ((p = strstr(p, "\nm=")) != 0) {
        const char *sec = p + 1;
        const char *next = strstr(sec + 2, "\nm=");
        int seclen = next ? (int)(next + 1 - sec)
                          : (int)strlen(sec);
        int kind = 0, rdir, i;
        char mid[8] = "";
        u32 rssrc = 0;
        struct rtc_tr *tr = 0;
        p = sec + 2;
        if (strncmp(sec, "m=video", 7) == 0) kind = 1;
        else if (strncmp(sec, "m=audio", 7) == 0) kind = 2;
        else continue;
        {
            const char *m = strstr(sec, "a=mid:");
            if (m && m < sec + seclen) {
                int j = 0;
                m += 6;
                while (m[j] && m[j] != '\r' && m[j] != '\n' &&
                       j < 7) {
                    mid[j] = m[j];
                    j++;
                }
                mid[j] = 0;
            }
            m = strstr(sec, "a=ssrc:");
            if (m && m < sec + seclen) {
                const char *d = m + 7;
                rssrc = 0;
                while (*d >= '0' && *d <= '9')
                    rssrc = rssrc * 10 + (u32)(*d++ - '0');
            }
        }
        rdir = rtc_dir_parse(sec, seclen);
        for (i = 0; i < RTC_MAXTR; i++)
            if (pc->trs[i].used &&
                strcmp(pc->trs[i].mid, mid) == 0)
                tr = &pc->trs[i];
        if (!tr) {
            /* peer offered a section we have no
               transceiver for: create recvonly */
            tr = rtc_tr_alloc(pc, kind, 2);
            if (!tr)
                continue;
            snprintf(tr->mid, sizeof tr->mid, "%s", mid);
            JS_SetPropertyStr(ctx, tr->tr_obj, "mid",
                              JS_NewString(ctx, mid));
        }
        tr->cur_dir = rtc_negotiate_dir(tr->dir, rdir);
        JS_SetPropertyStr(ctx, tr->tr_obj, "currentDirection",
            JS_NewString(ctx, rtc_dir_str(tr->cur_dir)));
        if (rssrc)
            tr->r_ssrc = rssrc;
        rtc_marker("rtc remote media pc=%d mid=%s kind=%d "
                   "rdir=%d cur=%d ssrc=%u", pc->id, mid,
                   kind, rdir, tr->cur_dir, rssrc);
        if ((tr->cur_dir == 0 || tr->cur_dir == 2) &&
            tr->r_track < 0) {
            int stream_idx = -1;
            tr->r_track = record_remote_track_new(
                ctx, kind,
                kind == 1 ? "remote video (simulated peer)"
                          : "remote audio (simulated peer)",
                &stream_idx);
            tr->r_stream = stream_idx;
            if (tr->r_track >= 0 && !tr->ontrack_fired) {
                struct rtc_event ev;
                tr->ontrack_fired = 1;
                memset(&ev, 0, sizeof ev);
                ev.pc = pc - R.pcs;
                ev.chan = -1;
                ev.kind = 5;
                ev.tr_idx = (int)(tr - pc->trs);
                snprintf(ev.type, sizeof ev.type, "track");
                rtc_queue_event(&ev);
            }
        }
    }
}
static JSValue rtc_set_remote(JSContext *ctx,
                              JSValueConst this_val, int argc,
                              JSValueConst *argv)
{
    struct rtc_pc *pc = rtc_pc_from(this_val);
    JSValue resolving[2], promise, tv, sv;
    const char *type, *sdp;
    char val[160];
    const char *p;
    if (!pc || pc->closed || argc < 1)
        return JS_ThrowTypeError(ctx, "closed");
    tv = JS_GetPropertyStr(ctx, argv[0], "type");
    type = JS_ToCString(ctx, tv);
    JS_FreeValue(ctx, tv);
    sv = JS_GetPropertyStr(ctx, argv[0], "sdp");
    sdp = JS_ToCString(ctx, sv);
    JS_FreeValue(ctx, sv);
    if (!type || !sdp) {
        if (type) JS_FreeCString(ctx, type);
        if (sdp) JS_FreeCString(ctx, sdp);
        return JS_ThrowTypeError(ctx, "description");
    }
    snprintf(pc->remote_type, sizeof pc->remote_type, "%s",
             type);
    snprintf(pc->remote_sdp, sizeof pc->remote_sdp, "%s", sdp);
    if (sdp_value(sdp, "a=ice-ufrag:", pc->remote_ufrag,
                  sizeof pc->remote_ufrag) != 0 ||
        sdp_value(sdp, "a=ice-pwd:", pc->remote_pwd,
                  sizeof pc->remote_pwd) != 0) {
        JS_FreeCString(ctx, type);
        JS_FreeCString(ctx, sdp);
        return JS_ThrowTypeError(ctx, "sdp missing ice");
    }
    if (sdp_value(sdp, "a=fingerprint:", val, sizeof val) == 0) {
        const char *sp = strchr(val, ' ');
        snprintf(pc->remote_fingerprint,
                 sizeof pc->remote_fingerprint, "%s",
                 sp ? sp + 1 : val);
    }
    if (sdp_value(sdp, "a=setup:", val, sizeof val) == 0) {
        if (strcmp(val, "active") == 0) pc->setup = 2;
        else if (strcmp(val, "passive") == 0) pc->setup = 1;
    }
    /* candidates in SDP */
    p = sdp;
    while ((p = strstr(p, "a=candidate:")) != 0) {
        char line[256];
        int i = 0;
        p += 2;
        while (p[i] && p[i] != '\r' && p[i] != '\n' &&
               i < 255) {
            line[i] = p[i];
            i++;
        }
        line[i] = 0;
        if (pc->nremote_cands < 6) {
            struct rtc_cand c;
            if (parse_candidate_str(line, &c) == 0)
                pc->remote_cands[pc->nremote_cands++] = c;
        }
        p += i;
    }
    rtc_parse_remote_media(ctx, pc, sdp);
    if (strcmp(pc->remote_type, "offer") == 0)
        pc->signaling_state = 2;
    else if (strcmp(pc->remote_type, "answer") == 0)
        pc->signaling_state = 3;
    rtc_marker("rtc setRemote pc=%d type=%s cands=%d setup=%d",
               pc->id, pc->remote_type, pc->nremote_cands,
               pc->setup);
    JS_FreeCString(ctx, type);
    JS_FreeCString(ctx, sdp);
    rtc_fire_simple(pc - R.pcs, -1, "signalingstatechange");
    promise = rtc_promise(ctx, resolving);
    rtc_resolve(pc, resolving, JS_UNDEFINED);
    rtc_maybe_start_ice(pc);
    return promise;
}
static JSValue rtc_add_ice(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    struct rtc_pc *pc = rtc_pc_from(this_val);
    JSValue resolving[2], promise;
    if (!pc || pc->closed)
        return JS_ThrowTypeError(ctx, "closed");
    if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue cv = JS_GetPropertyStr(ctx, argv[0],
                                       "candidate");
        const char *s = JS_ToCString(ctx, cv);
        JS_FreeValue(ctx, cv);
        if (s && s[0]) {
            struct rtc_cand c;
            if (parse_candidate_str(s, &c) == 0) {
                int i, dup = 0;
                for (i = 0; i < pc->nremote_cands; i++)
                    if (pc->remote_cands[i].ip == c.ip &&
                        pc->remote_cands[i].port == c.port)
                        dup = 1;
                if (!dup && pc->nremote_cands < 6) {
                    pc->remote_cands[pc->nremote_cands++] = c;
                    if (pc->ice_started && !pc->pair_valid)
                        rtc_ice_send_check(pc, c.ip, c.port,
                                           pc->controlling);
                }
            }
        }
        if (s) JS_FreeCString(ctx, s);
    }
    promise = rtc_promise(ctx, resolving);
    rtc_resolve(pc, resolving, JS_UNDEFINED);
    return promise;
}
static JSValue rtc_chan_obj(JSContext *ctx, struct rtc_pc *pc,
                            struct rtc_chan *ch)
{
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "__rtc_pc",
                      JS_NewInt32(ctx, pc - R.pcs));
    JS_SetPropertyStr(ctx, o, "__rtc_ch",
                      JS_NewInt32(ctx, ch - pc->chans));
    JS_DefinePropertyGetSet(ctx, o,
        JS_NewAtom(ctx, "label"),
        JS_NewCFunctionMagic(ctx,
            (JSCFunctionMagic *)rtc_chan_getter, "get label",
                             0, JS_CFUNC_getter_magic, 0),
        JS_UNDEFINED, 0);
    JS_DefinePropertyGetSet(ctx, o,
        JS_NewAtom(ctx, "protocol"),
        JS_NewCFunctionMagic(ctx,
            (JSCFunctionMagic *)rtc_chan_getter,
                             "get protocol", 0,
                             JS_CFUNC_getter_magic, 1),
        JS_UNDEFINED, 0);
    JS_DefinePropertyGetSet(ctx, o,
        JS_NewAtom(ctx, "readyState"),
        JS_NewCFunctionMagic(ctx,
            (JSCFunctionMagic *)rtc_chan_getter,
                             "get readyState", 0,
                             JS_CFUNC_getter_magic, 2),
        JS_UNDEFINED, 0);
    JS_DefinePropertyGetSet(ctx, o,
        JS_NewAtom(ctx, "id"),
        JS_NewCFunctionMagic(ctx,
            (JSCFunctionMagic *)rtc_chan_getter, "get id", 0,
                             JS_CFUNC_getter_magic, 3),
        JS_UNDEFINED, 0);
    JS_DefinePropertyGetSet(ctx, o,
        JS_NewAtom(ctx, "ordered"),
        JS_NewCFunctionMagic(ctx,
            (JSCFunctionMagic *)rtc_chan_getter,
                             "get ordered", 0,
                             JS_CFUNC_getter_magic, 4),
        JS_UNDEFINED, 0);
    JS_DefinePropertyGetSet(ctx, o,
        JS_NewAtom(ctx, "binaryType"),
        JS_NewCFunctionMagic(ctx,
            (JSCFunctionMagic *)rtc_chan_getter,
                             "get binaryType", 0,
                             JS_CFUNC_getter_magic, 5),
        JS_NewCFunctionMagic(ctx,
            (JSCFunctionMagic *)rtc_chan_setter,
                             "set binaryType", 1,
                             JS_CFUNC_setter_magic, 5),
        0);
    JS_DefinePropertyGetSet(ctx, o,
        JS_NewAtom(ctx, "bufferedAmount"),
        JS_NewCFunctionMagic(ctx,
            (JSCFunctionMagic *)rtc_chan_getter,
                             "get bufferedAmount", 0,
                             JS_CFUNC_getter_magic, 6),
        JS_UNDEFINED, 0);
    JS_DefinePropertyGetSet(ctx, o,
        JS_NewAtom(ctx, "bufferedAmountLowThreshold"),
        JS_NewCFunctionMagic(ctx,
            (JSCFunctionMagic *)rtc_chan_getter,
                             "get bufferedAmountLowThreshold",
                             0, JS_CFUNC_getter_magic, 7),
        JS_NewCFunctionMagic(ctx,
            (JSCFunctionMagic *)rtc_chan_setter,
                             "set bufferedAmountLowThreshold",
                             1, JS_CFUNC_setter_magic, 7),
        0);
    JS_SetPropertyStr(ctx, o, "addEventListener",
        JS_NewCFunctionMagic(ctx, rtc_add_listener,
                             "addEventListener", 2,
                             JS_CFUNC_generic_magic, 1));
    JS_SetPropertyStr(ctx, o, "removeEventListener",
        JS_NewCFunctionMagic(ctx, rtc_remove_listener,
                             "removeEventListener", 2,
                             JS_CFUNC_generic_magic, 1));
    {
        extern JSValue rtc_chan_send(JSContext *,
            JSValueConst, int, JSValueConst *);
        extern JSValue rtc_chan_close(JSContext *,
            JSValueConst, int, JSValueConst *);
        JS_SetPropertyStr(ctx, o, "send",
            JS_NewCFunction(ctx, rtc_chan_send, "send", 1));
        JS_SetPropertyStr(ctx, o, "close",
            JS_NewCFunction(ctx, rtc_chan_close, "close", 0));
    }
    JS_SetPropertyStr(ctx, o, "onopen", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onmessage", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onclose", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onerror", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onbufferedamountlow", JS_NULL);
    return o;
}
JSValue rtc_chan_send(JSContext *ctx, JSValueConst this_val,
                      int argc, JSValueConst *argv)
{
    struct rtc_pc *pc;
    struct rtc_chan *ch = rtc_chan_from(this_val, &pc);
    if (!ch || argc < 1)
        return JS_ThrowTypeError(ctx, "channel");
    if (ch->state != 1)
        return JS_ThrowTypeError(ctx, "not open");
    if (JS_IsString(argv[0])) {
        size_t len;
        const char *s = JS_ToCStringLen(ctx, &len, argv[0]);
        if (!s) return JS_EXCEPTION;
        if (len > RTC_MAXMSG) {
            JS_FreeCString(ctx, s);
            return JS_ThrowTypeError(ctx, "message too large");
        }
        rtc_queue_user_msg(pc, ch->stream, 51,
                           (const u8 *)s, (int)len);
        JS_FreeCString(ctx, s);
    } else {
        size_t len = 0;
        u8 *buf = JS_GetArrayBuffer(ctx, &len, argv[0]);
        if (!buf) {
            /* Blob / typed array via byteLength+buffer */
            JSValue bv = JS_GetPropertyStr(ctx, argv[0],
                                           "buffer");
            if (!JS_IsUndefined(bv)) {
                size_t blen = 0, off = 0;
                JSValue ov = JS_GetPropertyStr(ctx, argv[0],
                                               "byteOffset");
                JSValue lv = JS_GetPropertyStr(ctx, argv[0],
                                               "byteLength");
                int32_t oi = 0, li = 0;
                JS_ToInt32(ctx, &oi, ov);
                JS_ToInt32(ctx, &li, lv);
                JS_FreeValue(ctx, ov);
                JS_FreeValue(ctx, lv);
                buf = JS_GetArrayBuffer(ctx, &blen, bv);
                if (buf) {
                    off = (size_t)oi;
                    len = (size_t)li;
                    if (off + len > blen) len = blen - off;
                    buf += off;
                }
                JS_FreeValue(ctx, bv);
            }
        }
        if (!buf)
            return JS_ThrowTypeError(ctx, "unsupported data");
        if (len > RTC_MAXMSG)
            return JS_ThrowTypeError(ctx, "message too large");
        rtc_queue_user_msg(pc, ch->stream, 53, buf, (int)len);
    }
    rtc_marker("rtc chan send pc=%d stream=%d", pc->id,
               ch->stream);
    sctp_flush_outq(pc);
    return JS_UNDEFINED;
}
JSValue rtc_chan_close(JSContext *ctx, JSValueConst this_val,
                       int argc, JSValueConst *argv)
{
    struct rtc_pc *pc;
    struct rtc_chan *ch = rtc_chan_from(this_val, &pc);
    (void)argc; (void)argv;
    if (!ch) return JS_UNDEFINED;
    if (ch->state == 1 && pc->sctp_state == 3) {
        /* RE-CONFIG outgoing stream reset */
        u8 body[16], out[32];
        int olen;
        put16(body, 13);
        put16(body + 2, 16);
        put32(body + 4, ++pc->reset_seq);
        put32(body + 8, 0);
        put32(body + 12, 0);
        put16(body + 14, (u16)ch->stream);
        olen = sctp_chunk(out, 130, 0, body, 16);
        sctp_send(pc, pc->peer_vtag, out, olen);
        ch->state = 2;
    } else {
        ch->state = 3;
        rtc_fire_simple(pc - R.pcs, ch - pc->chans, "close");
    }
    return JS_UNDEFINED;
}
static JSValue rtc_create_channel(JSContext *ctx,
                                  JSValueConst this_val,
                                  int argc, JSValueConst *argv)
{
    struct rtc_pc *pc = rtc_pc_from(this_val);
    struct rtc_chan *ch = 0;
    const char *label = "";
    int i;
    if (!pc || pc->closed)
        return JS_ThrowTypeError(ctx, "closed");
    for (i = 0; i < RTC_MAXCH; i++)
        if (!pc->chans[i].used) { ch = &pc->chans[i]; break; }
    if (!ch)
        return JS_ThrowTypeError(ctx, "too many channels");
    memset(ch, 0, sizeof *ch);
    ch->used = 1;
    ch->pc = pc - R.pcs;
    ch->ordered = 1;
    ch->binary_blob = 1;
    if (argc >= 1) {
        label = JS_ToCString(ctx, argv[0]);
        if (label) {
            snprintf(ch->label, sizeof ch->label, "%s", label);
            JS_FreeCString(ctx, label);
        }
    }
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue v;
        v = JS_GetPropertyStr(ctx, argv[1], "ordered");
        if (!JS_IsUndefined(v))
            ch->ordered = JS_ToBool(ctx, v);
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "protocol");
        if (JS_IsString(v)) {
            const char *s = JS_ToCString(ctx, v);
            if (s) {
                snprintf(ch->protocol, sizeof ch->protocol,
                         "%s", s);
                JS_FreeCString(ctx, s);
            }
        }
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "negotiated");
        if (!JS_IsUndefined(v))
            ch->negotiated = JS_ToBool(ctx, v);
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "id");
        if (!JS_IsUndefined(v)) {
            int id;
            JS_ToInt32(ctx, &id, v);
            ch->stream = id;
            ch->stream_set = 1;
        }
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "maxRetransmits");
        if (!JS_IsUndefined(v)) {
            JS_FreeValue(ctx, v);
            ch->used = 0;
            return JS_ThrowTypeError(ctx,
                "maxRetransmits unsupported (reliable only)");
        }
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1],
                              "maxPacketLifeTime");
        if (!JS_IsUndefined(v)) {
            JS_FreeValue(ctx, v);
            ch->used = 0;
            return JS_ThrowTypeError(ctx,
                "maxPacketLifeTime unsupported (reliable only)");
        }
        JS_FreeValue(ctx, v);
    }
    if (!ch->stream_set) {
        /* DTLS client even, server odd; before setup known
           assume offerer=server parity, fixed at SCTP start
           if still unopened */
        int base = (pc->setup == 1) ? 0 : 1;
        int s = base;
        while (rtc_chan_by_stream(pc, s) &&
               rtc_chan_by_stream(pc, s) != ch)
            s += 2;
        ch->stream = s;
    }
    ch->self = rtc_chan_obj(ctx, pc, ch);
    if (pc->sctp_state == 3 && !ch->negotiated) {
        u8 open_msg[128];
        int llen = (int)strlen(ch->label);
        int plen = (int)strlen(ch->protocol);
        open_msg[0] = 0x03;
        open_msg[1] = ch->ordered ? 0x00 : 0x80;
        put16(open_msg + 2, 0);
        put32(open_msg + 4, 0);
        put16(open_msg + 8, (u16)llen);
        put16(open_msg + 10, (u16)plen);
        memcpy(open_msg + 12, ch->label, llen);
        memcpy(open_msg + 12 + llen, ch->protocol, plen);
        ch->dcep_sent = 1;
        rtc_queue_user_msg(pc, ch->stream, 50, open_msg,
                           12 + llen + plen);
        sctp_flush_outq(pc);
    } else if (pc->sctp_state == 3 && ch->negotiated) {
        rtc_chan_opened(pc, ch);
    }
    return JS_DupValue(ctx, ch->self);
}
static JSValue rtc_pc_close(JSContext *ctx,
                            JSValueConst this_val, int argc,
                            JSValueConst *argv)
{
    struct rtc_pc *pc = rtc_pc_from(this_val);
    int i;
    (void)argc; (void)argv;
    if (!pc || pc->closed) return JS_UNDEFINED;
    pc->closed = 1;
    pc->signaling_state = 4;
    pc->ice_state = 6;
    for (i = 0; i < RTC_MAXTR; i++) {
        struct rtc_tr *tr = &pc->trs[i];
        if (!tr->used) continue;
        if (tr->r_track >= 0)
            record_track_end(R.ctx, tr->r_track);
        if (tr->venc) {
            enc_video_free(tr->venc);
            free(tr->venc);
            tr->venc = 0;
        }
        free(tr->aenc);
        tr->aenc = 0;
        free(tr->reasm);
        tr->reasm = 0;
        tr->reasm_cap = tr->reasm_len = 0;
    }
    for (i = 0; i < RTC_MAXCH; i++)
        if (pc->chans[i].used && pc->chans[i].state != 3) {
            pc->chans[i].state = 3;
            rtc_fire_simple(pc - R.pcs, i, "close");
        }
    rtc_fire_simple(pc - R.pcs, -1, "signalingstatechange");
    return JS_UNDEFINED;
}
/* ---------- RTC-S3 JS API: tracks ---------- */
static struct rtc_tr *rtc_tr_alloc(struct rtc_pc *pc,
                                   int kind, int dir)
{
    int i;
    for (i = 0; i < RTC_MAXTR; i++) {
        struct rtc_tr *tr = &pc->trs[i];
        if (tr->used)
            continue;
        memset(tr, 0, sizeof *tr);
        tr->used = 1;
        tr->kind = kind;
        tr->dir = dir;
        tr->cur_dir = -1;
        tr->track_idx = -1;
        tr->stream_idx = -1;
        tr->r_track = -1;
        tr->r_stream = -1;
        snprintf(tr->mid, sizeof tr->mid, "%d", i + 1);
        js_host_rtc_rng((u8 *)&tr->ssrc, 4);
        if (!tr->ssrc)
            tr->ssrc = 0x1000 + (u32)i;
        js_host_rtc_rng((u8 *)&tr->seq, 2);
        tr->sender_obj = JS_UNDEFINED;
        tr->receiver_obj = JS_UNDEFINED;
        tr->tr_obj = JS_UNDEFINED;
        return tr;
    }
    return 0;
}
static JSValue rtc_stats_map(JSContext *ctx,
                             struct rtc_pc *pc,
                             struct rtc_tr *only,
                             int which);
static JSValue rtc_sender_get_stats(JSContext *ctx,
    JSValueConst this_val, int argc, JSValueConst *argv,
    int magic);
static JSValue rtc_replace_track(JSContext *ctx,
    JSValueConst this_val, int argc, JSValueConst *argv);
static int rtc_tr_from_obj(JSValueConst v,
                           struct rtc_pc **pc_out,
                           struct rtc_tr **tr_out)
{
    JSValue pv, tv;
    int32_t pi = -1, ti = -1;
    pv = JS_GetPropertyStr(R.ctx, v, "__rtc_pc");
    tv = JS_GetPropertyStr(R.ctx, v, "__rtc_tr");
    JS_ToInt32(R.ctx, &pi, pv);
    JS_ToInt32(R.ctx, &ti, tv);
    JS_FreeValue(R.ctx, pv);
    JS_FreeValue(R.ctx, tv);
    if (pi < 0 || pi >= RTC_MAXPC || ti < 0 ||
        ti >= RTC_MAXTR || !R.pcs[pi].used ||
        !R.pcs[pi].trs[ti].used)
        return -1;
    *pc_out = &R.pcs[pi];
    *tr_out = &R.pcs[pi].trs[ti];
    return 0;
}
static JSValue rtc_sender_obj(JSContext *ctx,
                              struct rtc_pc *pc,
                              struct rtc_tr *tr)
{
    JSValue o;
    if (!JS_IsUndefined(tr->sender_obj))
        return JS_DupValue(ctx, tr->sender_obj);
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "__rtc_pc",
                      JS_NewInt32(ctx, pc - R.pcs));
    JS_SetPropertyStr(ctx, o, "__rtc_tr",
                      JS_NewInt32(ctx, tr - pc->trs));
    JS_SetPropertyStr(ctx, o, "track",
        tr->track_idx >= 0
            ? record_track_obj(ctx, tr->track_idx)
            : JS_NULL);
    JS_SetPropertyStr(ctx, o, "replaceTrack",
        JS_NewCFunction(ctx, rtc_replace_track,
                        "replaceTrack", 1));
    JS_SetPropertyStr(ctx, o, "getStats",
        JS_NewCFunctionMagic(ctx, rtc_sender_get_stats,
            "getStats", 0, JS_CFUNC_generic_magic, 1));
    tr->sender_obj = JS_DupValue(ctx, o);
    return o;
}
static JSValue rtc_receiver_obj(JSContext *ctx,
                                struct rtc_pc *pc,
                                struct rtc_tr *tr)
{
    JSValue o;
    if (!JS_IsUndefined(tr->receiver_obj))
        return JS_DupValue(ctx, tr->receiver_obj);
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "__rtc_pc",
                      JS_NewInt32(ctx, pc - R.pcs));
    JS_SetPropertyStr(ctx, o, "__rtc_tr",
                      JS_NewInt32(ctx, tr - pc->trs));
    JS_SetPropertyStr(ctx, o, "track",
        tr->r_track >= 0
            ? record_track_obj(ctx, tr->r_track)
            : JS_NULL);
    JS_SetPropertyStr(ctx, o, "getStats",
        JS_NewCFunctionMagic(ctx, rtc_sender_get_stats,
            "getStats", 0, JS_CFUNC_generic_magic, 2));
    tr->receiver_obj = JS_DupValue(ctx, o);
    return o;
}
static JSValue rtc_tr_stop(JSContext *ctx,
                           JSValueConst this_val, int argc,
                           JSValueConst *argv)
{
    struct rtc_pc *pc;
    struct rtc_tr *tr;
    (void)argc; (void)argv;
    if (rtc_tr_from_obj(this_val, &pc, &tr) != 0)
        return JS_UNDEFINED;
    tr->stopped = 1;
    tr->cur_dir = 3;
    JS_SetPropertyStr(ctx, tr->tr_obj, "currentDirection",
                      JS_NewString(ctx, "stopped"));
    return JS_UNDEFINED;
}
static JSValue rtc_tr_obj(JSContext *ctx,
                          struct rtc_pc *pc,
                          struct rtc_tr *tr)
{
    JSValue o;
    if (!JS_IsUndefined(tr->tr_obj))
        return JS_DupValue(ctx, tr->tr_obj);
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "__rtc_pc",
                      JS_NewInt32(ctx, pc - R.pcs));
    JS_SetPropertyStr(ctx, o, "__rtc_tr",
                      JS_NewInt32(ctx, tr - pc->trs));
    JS_SetPropertyStr(ctx, o, "mid",
                      JS_NewString(ctx, tr->mid));
    JS_SetPropertyStr(ctx, o, "direction",
        JS_NewString(ctx, rtc_dir_str(tr->dir)));
    JS_SetPropertyStr(ctx, o, "currentDirection",
        tr->cur_dir >= 0
            ? JS_NewString(ctx, rtc_dir_str(tr->cur_dir))
            : JS_NULL);
    JS_SetPropertyStr(ctx, o, "sender",
                      rtc_sender_obj(ctx, pc, tr));
    JS_SetPropertyStr(ctx, o, "receiver",
                      rtc_receiver_obj(ctx, pc, tr));
    JS_SetPropertyStr(ctx, o, "stop",
        JS_NewCFunction(ctx, rtc_tr_stop, "stop", 0));
    tr->tr_obj = JS_DupValue(ctx, o);
    return o;
}
static JSValue rtc_add_track(JSContext *ctx,
                             JSValueConst this_val,
                             int argc, JSValueConst *argv)
{
    struct rtc_pc *pc = rtc_pc_from(this_val);
    int tidx, kind, w, h, fps, en, ended, source, i;
    struct rtc_tr *tr = 0;
    if (!pc || pc->closed || argc < 1)
        return JS_ThrowTypeError(ctx, "closed");
    tidx = record_track_index(argv[0]);
    if (tidx < 0)
        return JS_ThrowTypeError(ctx,
                                 "not a MediaStreamTrack");
    if (record_track_info(tidx, &kind, &w, &h, &fps, &en,
                          &ended, &source) != 0)
        return JS_ThrowTypeError(ctx, "track");
    for (i = 0; i < RTC_MAXTR; i++)
        if (pc->trs[i].used &&
            pc->trs[i].track_idx == tidx)
            return JS_ThrowTypeError(ctx,
                "track already added");
    /* reuse a same-kind transceiver without a track */
    for (i = 0; i < RTC_MAXTR; i++)
        if (pc->trs[i].used && pc->trs[i].kind == kind &&
            pc->trs[i].track_idx < 0 &&
            !pc->trs[i].stopped) {
            tr = &pc->trs[i];
            break;
        }
    if (!tr)
        tr = rtc_tr_alloc(pc, kind, 0);
    if (!tr)
        return JS_ThrowTypeError(ctx,
                                 "too many transceivers");
    tr->track_idx = tidx;
    if (tr->dir == 2)
        tr->dir = 0;
    if (argc >= 2) {
        int sidx = record_stream_index(argv[1]);
        if (sidx >= 0)
            tr->stream_idx = sidx;
    }
    rtc_sender_obj(ctx, pc, tr);
    JS_SetPropertyStr(ctx, tr->sender_obj, "track",
                      record_track_obj(ctx, tidx));
    rtc_tr_obj(ctx, pc, tr);
    JS_SetPropertyStr(ctx, tr->tr_obj, "direction",
        JS_NewString(ctx, rtc_dir_str(tr->dir)));
    rtc_marker("rtc addTrack pc=%d kind=%d mid=%s",
               pc->id, kind, tr->mid);
    return JS_DupValue(ctx, tr->sender_obj);
}
static JSValue rtc_add_transceiver(JSContext *ctx,
                                   JSValueConst this_val,
                                   int argc,
                                   JSValueConst *argv)
{
    struct rtc_pc *pc = rtc_pc_from(this_val);
    int kind = 0, dir = 0, tidx = -1;
    struct rtc_tr *tr;
    if (!pc || pc->closed || argc < 1)
        return JS_ThrowTypeError(ctx, "closed");
    if (JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s && strcmp(s, "video") == 0) kind = 1;
        else if (s && strcmp(s, "audio") == 0) kind = 2;
        if (s) JS_FreeCString(ctx, s);
        if (!kind)
            return JS_ThrowTypeError(ctx, "kind");
    } else {
        int w, h, fps, en, ended, source;
        tidx = record_track_index(argv[0]);
        if (tidx < 0 ||
            record_track_info(tidx, &kind, &w, &h, &fps,
                              &en, &ended, &source) != 0)
            return JS_ThrowTypeError(ctx,
                "not a MediaStreamTrack");
    }
    tr = rtc_tr_alloc(pc, kind, 0);
    if (!tr)
        return JS_ThrowTypeError(ctx,
                                 "too many transceivers");
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue dv = JS_GetPropertyStr(ctx, argv[1],
                                       "direction");
        if (JS_IsString(dv)) {
            const char *s = JS_ToCString(ctx, dv);
            if (s) {
                if (strcmp(s, "sendonly") == 0) dir = 1;
                else if (strcmp(s, "recvonly") == 0)
                    dir = 2;
                else if (strcmp(s, "inactive") == 0)
                    dir = 3;
                JS_FreeCString(ctx, s);
            }
        }
        JS_FreeValue(ctx, dv);
        {
            JSValue sv = JS_GetPropertyStr(ctx, argv[1],
                                           "streams");
            if (JS_IsArray(ctx, sv)) {
                JSValue s0 = JS_GetPropertyUint32(ctx, sv,
                                                  0);
                int sidx = record_stream_index(s0);
                if (sidx >= 0)
                    tr->stream_idx = sidx;
                JS_FreeValue(ctx, s0);
            }
            JS_FreeValue(ctx, sv);
        }
    }
    tr->dir = dir;
    if (tidx >= 0)
        tr->track_idx = tidx;
    rtc_marker("rtc addTransceiver pc=%d kind=%d dir=%d "
               "mid=%s", pc->id, kind, dir, tr->mid);
    return rtc_tr_obj(ctx, pc, tr);
}
static JSValue rtc_get_list(JSContext *ctx,
                            JSValueConst this_val,
                            int argc, JSValueConst *argv,
                            int magic)
{
    struct rtc_pc *pc = rtc_pc_from(this_val);
    JSValue arr;
    int i, n = 0;
    (void)argc; (void)argv;
    if (!pc)
        return JS_ThrowTypeError(ctx, "closed");
    arr = JS_NewArray(ctx);
    for (i = 0; i < RTC_MAXTR; i++) {
        struct rtc_tr *tr = &pc->trs[i];
        JSValue o;
        if (!tr->used)
            continue;
        o = magic == 0 ? rtc_sender_obj(ctx, pc, tr) :
            magic == 1 ? rtc_receiver_obj(ctx, pc, tr) :
                         rtc_tr_obj(ctx, pc, tr);
        JS_SetPropertyUint32(ctx, arr, n++, o);
    }
    return arr;
}
static JSValue rtc_remove_track(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    struct rtc_pc *pc = rtc_pc_from(this_val);
    struct rtc_pc *pc2;
    struct rtc_tr *tr;
    if (!pc || argc < 1 ||
        rtc_tr_from_obj(argv[0], &pc2, &tr) != 0 ||
        pc2 != pc)
        return JS_ThrowTypeError(ctx, "sender");
    tr->track_idx = -1;
    JS_SetPropertyStr(ctx, tr->sender_obj, "track",
                      JS_NULL);
    return JS_UNDEFINED;
}
static JSValue rtc_replace_track(JSContext *ctx,
                                 JSValueConst this_val,
                                 int argc,
                                 JSValueConst *argv)
{
    struct rtc_pc *pc;
    struct rtc_tr *tr;
    JSValue resolving[2], promise;
    if (rtc_tr_from_obj(this_val, &pc, &tr) != 0)
        return JS_ThrowTypeError(ctx, "sender");
    promise = rtc_promise(ctx, resolving);
    if (argc < 1 || JS_IsNull(argv[0]) ||
        JS_IsUndefined(argv[0])) {
        tr->track_idx = -1;
        JS_SetPropertyStr(ctx, tr->sender_obj, "track",
                          JS_NULL);
        rtc_resolve(pc, resolving, JS_UNDEFINED);
        return promise;
    }
    {
        int tidx = record_track_index(argv[0]);
        int kind, w, h, fps, en, ended, source;
        if (tidx < 0 ||
            record_track_info(tidx, &kind, &w, &h, &fps,
                              &en, &ended, &source) != 0 ||
            kind != tr->kind) {
            JSValue err = JS_NewError(ctx);
            JS_SetPropertyStr(ctx, err, "name",
                JS_NewString(ctx, "InvalidModificationError"));
            JS_SetPropertyStr(ctx, err, "message",
                JS_NewString(ctx, "kind mismatch"));
            /* reject */
            {
                JSValue r = JS_Call(ctx, resolving[1],
                                    JS_UNDEFINED, 1, &err);
                JS_FreeValue(ctx, r);
            }
            JS_FreeValue(ctx, err);
            JS_FreeValue(ctx, resolving[0]);
            JS_FreeValue(ctx, resolving[1]);
            return promise;
        }
        tr->track_idx = tidx;
        tr->enc_w = tr->enc_h = 0; /* re-init encoder */
        tr->next_ms = 0;
        JS_SetPropertyStr(ctx, tr->sender_obj, "track",
                          record_track_obj(ctx, tidx));
        rtc_marker("rtc replaceTrack pc=%d mid=%s",
                   pc->id, tr->mid);
    }
    rtc_resolve(pc, resolving, JS_UNDEFINED);
    return promise;
}
/* getStats subset: real counters only */
static void stats_set_num(JSContext *ctx, JSValue o,
                          const char *k, double v)
{
    JS_SetPropertyStr(ctx, o, k, JS_NewFloat64(ctx, v));
}
static void stats_set_str(JSContext *ctx, JSValue o,
                          const char *k, const char *v)
{
    JS_SetPropertyStr(ctx, o, k, JS_NewString(ctx, v));
}
static JSValue rtc_stats_map(JSContext *ctx,
                             struct rtc_pc *pc,
                             struct rtc_tr *only, int which)
{
    JSValue glob, ctor, map, setfn;
    int i;
    glob = JS_GetGlobalObject(ctx);
    ctor = JS_GetPropertyStr(ctx, glob, "Map");
    map = JS_CallConstructor(ctx, ctor, 0, &ctor);
    JS_FreeValue(ctx, ctor);
    JS_FreeValue(ctx, glob);
    setfn = JS_GetPropertyStr(ctx, map, "set");
    for (i = 0; i < RTC_MAXTR; i++) {
        struct rtc_tr *tr = &pc->trs[i];
        char id[48];
        JSValue o, args[2], r;
        if (!tr->used || (only && tr != only))
            continue;
        if (which != 2 && tr->spkts >= 0 &&
            tr->track_idx >= 0) {
            o = JS_NewObject(ctx);
            snprintf(id, sizeof id, "outbound-%s", tr->mid);
            stats_set_str(ctx, o, "id", id);
            stats_set_str(ctx, o, "type", "outbound-rtp");
            stats_set_str(ctx, o, "kind",
                          tr->kind == 1 ? "video" : "audio");
            stats_set_num(ctx, o, "ssrc", tr->ssrc);
            stats_set_num(ctx, o, "packetsSent",
                          (double)tr->spkts);
            stats_set_num(ctx, o, "bytesSent",
                          (double)tr->sbytes);
            stats_set_num(ctx, o, "framesEncoded",
                          (double)tr->sframes);
            stats_set_num(ctx, o, "pliCount",
                          (double)tr->pli_rx);
            args[0] = JS_NewString(ctx, id);
            args[1] = o;
            r = JS_Call(ctx, setfn, map, 2, args);
            JS_FreeValue(ctx, r);
            JS_FreeValue(ctx, args[0]);
            JS_FreeValue(ctx, args[1]);
        }
        if (which != 1 && tr->r_track >= 0) {
            long frames = 0, samples = 0;
            double rms = 0;
            record_remote_stats(tr->r_track, &frames,
                                &samples, &rms);
            o = JS_NewObject(ctx);
            snprintf(id, sizeof id, "inbound-%s", tr->mid);
            stats_set_str(ctx, o, "id", id);
            stats_set_str(ctx, o, "type", "inbound-rtp");
            stats_set_str(ctx, o, "kind",
                          tr->kind == 1 ? "video" : "audio");
            stats_set_num(ctx, o, "ssrc", tr->r_ssrc);
            stats_set_num(ctx, o, "packetsReceived",
                          (double)tr->rpkts);
            stats_set_num(ctx, o, "bytesReceived",
                          (double)tr->rbytes);
            stats_set_num(ctx, o, "framesDecoded",
                          (double)tr->rframes);
            stats_set_num(ctx, o, "packetsLost",
                          (double)tr->rlost);
            stats_set_num(ctx, o, "framesDropped",
                          (double)tr->rdropped);
            stats_set_num(ctx, o, "jitter", 0);
            stats_set_num(ctx, o, "pliCount",
                          (double)tr->pli_sent);
            if (tr->kind == 2) {
                stats_set_num(ctx, o, "totalSamplesReceived",
                              (double)samples);
                stats_set_num(ctx, o, "audioLevel",
                              rms / 32768.0);
            }
            args[0] = JS_NewString(ctx, id);
            args[1] = o;
            r = JS_Call(ctx, setfn, map, 2, args);
            JS_FreeValue(ctx, r);
            JS_FreeValue(ctx, args[0]);
            JS_FreeValue(ctx, args[1]);
        }
        /* codec entry */
        {
            o = JS_NewObject(ctx);
            snprintf(id, sizeof id, "codec-%s", tr->mid);
            stats_set_str(ctx, o, "id", id);
            stats_set_str(ctx, o, "type", "codec");
            stats_set_num(ctx, o, "payloadType",
                          tr->kind == 1 ? RTC_PT_VIDEO
                                        : RTC_PT_AUDIO);
            stats_set_str(ctx, o, "mimeType",
                          tr->kind == 1 ? "video/VP8"
                                        : "audio/opus");
            stats_set_num(ctx, o, "clockRate",
                          tr->kind == 1 ? 90000 : 48000);
            args[0] = JS_NewString(ctx, id);
            args[1] = o;
            r = JS_Call(ctx, setfn, map, 2, args);
            JS_FreeValue(ctx, r);
            JS_FreeValue(ctx, args[0]);
            JS_FreeValue(ctx, args[1]);
        }
    }
    if (!only) {
        JSValue o = JS_NewObject(ctx);
        JSValue args[2], r;
        stats_set_str(ctx, o, "id", "pair-1");
        stats_set_str(ctx, o, "type", "candidate-pair");
        stats_set_str(ctx, o, "state",
                      pc->pair_valid ? "succeeded" : "waiting");
        stats_set_num(ctx, o, "bytesSent",
                      (double)pc->pair_bytes_sent);
        stats_set_num(ctx, o, "bytesReceived",
                      (double)pc->pair_bytes_recv);
        stats_set_num(ctx, o, "nominated",
                      pc->nominated ? 1 : 0);
        args[0] = JS_NewString(ctx, "pair-1");
        args[1] = o;
        r = JS_Call(ctx, setfn, map, 2, args);
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, args[1]);
    }
    JS_FreeValue(ctx, setfn);
    return map;
}
static JSValue rtc_sender_get_stats(JSContext *ctx,
    JSValueConst this_val, int argc, JSValueConst *argv,
    int magic)
{
    struct rtc_pc *pc;
    struct rtc_tr *tr;
    JSValue resolving[2], promise;
    (void)argc; (void)argv;
    if (rtc_tr_from_obj(this_val, &pc, &tr) != 0)
        return JS_ThrowTypeError(ctx, "sender/receiver");
    promise = rtc_promise(ctx, resolving);
    rtc_resolve(pc, resolving,
                rtc_stats_map(ctx, pc, tr, magic));
    return promise;
}
static JSValue rtc_pc_get_stats(JSContext *ctx,
                                JSValueConst this_val,
                                int argc,
                                JSValueConst *argv)
{
    struct rtc_pc *pc = rtc_pc_from(this_val);
    JSValue resolving[2], promise;
    (void)argc; (void)argv;
    if (!pc)
        return JS_ThrowTypeError(ctx, "closed");
    promise = rtc_promise(ctx, resolving);
    rtc_resolve(pc, resolving,
                rtc_stats_map(ctx, pc, 0, 0));
    return promise;
}

static JSValue rtc_pc_ctor(JSContext *ctx,
                           JSValueConst new_target, int argc,
                           JSValueConst *argv)
{
    struct rtc_pc *pc = 0;
    JSValue o;
    int i;
    (void)new_target;
    for (i = 0; i < RTC_MAXPC; i++)
        if (!R.pcs[i].used) { pc = &R.pcs[i]; break; }
    if (!pc)
        return JS_ThrowTypeError(ctx, "too many peer connections");
    memset(pc, 0, sizeof *pc);
    pc->used = 1;
    pc->id = i;
    pc->setup = 0;
    js_host_rtc_rng((u8 *)&pc->session_id, 4);
    js_host_rtc_rng(pc->server_secret, 16);
    {
        u8 rnd[16];
        static const char *cs =
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOP"
            "QRSTUVWXYZ0123456789+/";
        int j;
        js_host_rtc_rng(rnd, 16);
        for (j = 0; j < 8; j++)
            pc->local_ufrag[j] = cs[rnd[j] & 63];
        pc->local_ufrag[8] = 0;
        js_host_rtc_rng(rnd, 16);
        for (j = 0; j < 64; j++) {
            u8 b;
            js_host_rtc_rng(&b, 1);
            pc->local_pwd[j] = cs[b & 63];
        }
        pc->local_pwd[24] = 0;
        js_host_rtc_rng((u8 *)&pc->tiebreaker, 8);
    }
    {
        u8 rnd[32], hash[32];
        int clen, j, o = 0;
        js_host_rtc_rng(rnd, 32);
        tls_p256_keypair(rnd, pc->cert_priv, pc->cert_pub);
        clen = rtc_make_cert(pc->cert_priv, pc->cert_pub,
                             pc->cert_der,
                             (int)sizeof pc->cert_der);
        if (clen <= 0) {
            pc->used = 0;
            return JS_ThrowTypeError(ctx, "cert");
        }
        pc->cert_len = clen;
        tls_sha256(pc->cert_der, clen, hash);
        for (j = 0; j < 32; j++)
            o += sprintf(pc->local_fingerprint + o,
                         "%s%02X", j ? ":" : "", hash[j]);
    }
    /* iceServers config */
    if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue servers = JS_GetPropertyStr(ctx, argv[0],
                                            "iceServers");
        if (JS_IsArray(ctx, servers)) {
            JSValue first = JS_GetPropertyUint32(ctx, servers,
                                                 0);
            if (JS_IsObject(first)) {
                JSValue urls = JS_GetPropertyStr(ctx, first,
                                                 "urls");
                const char *u = 0;
                if (JS_IsString(urls))
                    u = JS_ToCString(ctx, urls);
                else if (JS_IsArray(ctx, urls)) {
                    JSValue u0 = JS_GetPropertyUint32(ctx,
                                                      urls, 0);
                    u = JS_ToCString(ctx, u0);
                    JS_FreeValue(ctx, u0);
                }
                if (u) {
                    /* stun:host:port / turn:... (turn
                       allocation unsupported: recorded,
                       no relay candidate fabricated) */
                    const char *colon = strchr(u, ':');
                    if (colon) {
                        char host[128];
                        const char *hp = colon + 1;
                        const char *pc2 = strrchr(hp, ':');
                        int port = 3478;
                        if (pc2) {
                            snprintf(host, sizeof host, "%.*s",
                                     (int)(pc2 - hp), hp);
                            port = atoi(pc2 + 1);
                        } else
                            snprintf(host, sizeof host, "%s",
                                     hp);
                        if (strncmp(u, "stun:", 5) == 0) {
                            u32 ip;
                            if (parse_ip(host, &ip) == 0) {
                                pc->stun_ip = ip;
                                pc->stun_port = port;
                            } else {
                                rtc_marker("rtc stun host "
                                    "unresolved (IP only) "
                                    "pc=%d", pc->id);
                            }
                        } else if (strncmp(u, "turn:", 5) == 0 ||
                                   strncmp(u, "turns:", 6) == 0) {
                            rtc_marker("rtc turn unsupported "
                                       "(no allocation) pc=%d",
                                       pc->id);
                        }
                    }
                    JS_FreeCString(ctx, u);
                }
                JS_FreeValue(ctx, urls);
            }
            JS_FreeValue(ctx, first);
        }
        JS_FreeValue(ctx, servers);
    }
    o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "__rtc_id", JS_NewInt32(ctx, i));
    {
        static const struct { const char *name; int magic; }
        getters[] = {
            { "signalingState", 0 }, { "iceConnectionState", 1 },
            { "iceGatheringState", 2 },
            { "localDescription", 3 },
            { "remoteDescription", 4 },
            { "connectionState", 5 },
        };
        int g;
        for (g = 0; g < 6; g++) {
            char gn[48];
            snprintf(gn, sizeof gn, "get %s", getters[g].name);
            JS_DefinePropertyGetSet(ctx, o,
                JS_NewAtom(ctx, getters[g].name),
                JS_NewCFunctionMagic(ctx,
                    (JSCFunctionMagic *)rtc_pc_getter, gn, 0,
                    JS_CFUNC_getter_magic, getters[g].magic),
                JS_UNDEFINED, 0);
        }
    }
    JS_SetPropertyStr(ctx, o, "createOffer",
        JS_NewCFunction(ctx, rtc_create_offer, "createOffer",
                        0));
    JS_SetPropertyStr(ctx, o, "createAnswer",
        JS_NewCFunction(ctx, rtc_create_answer, "createAnswer",
                        0));
    JS_SetPropertyStr(ctx, o, "setLocalDescription",
        JS_NewCFunction(ctx, rtc_set_local,
                        "setLocalDescription", 1));
    JS_SetPropertyStr(ctx, o, "setRemoteDescription",
        JS_NewCFunction(ctx, rtc_set_remote,
                        "setRemoteDescription", 1));
    JS_SetPropertyStr(ctx, o, "addIceCandidate",
        JS_NewCFunction(ctx, rtc_add_ice, "addIceCandidate",
                        1));
    JS_SetPropertyStr(ctx, o, "createDataChannel",
        JS_NewCFunction(ctx, rtc_create_channel,
                        "createDataChannel", 2));
    JS_SetPropertyStr(ctx, o, "close",
        JS_NewCFunction(ctx, rtc_pc_close, "close", 0));
    JS_SetPropertyStr(ctx, o, "addTrack",
        JS_NewCFunction(ctx, rtc_add_track, "addTrack", 2));
    JS_SetPropertyStr(ctx, o, "addTransceiver",
        JS_NewCFunction(ctx, rtc_add_transceiver,
                        "addTransceiver", 2));
    JS_SetPropertyStr(ctx, o, "getSenders",
        JS_NewCFunctionMagic(ctx, rtc_get_list,
            "getSenders", 0, JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(ctx, o, "getReceivers",
        JS_NewCFunctionMagic(ctx, rtc_get_list,
            "getReceivers", 0, JS_CFUNC_generic_magic, 1));
    JS_SetPropertyStr(ctx, o, "getTransceivers",
        JS_NewCFunctionMagic(ctx, rtc_get_list,
            "getTransceivers", 0, JS_CFUNC_generic_magic,
            2));
    JS_SetPropertyStr(ctx, o, "removeTrack",
        JS_NewCFunction(ctx, rtc_remove_track,
                        "removeTrack", 1));
    JS_SetPropertyStr(ctx, o, "getStats",
        JS_NewCFunction(ctx, rtc_pc_get_stats,
                        "getStats", 0));
    JS_SetPropertyStr(ctx, o, "addEventListener",
        JS_NewCFunctionMagic(ctx, rtc_add_listener,
                             "addEventListener", 2,
                             JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(ctx, o, "removeEventListener",
        JS_NewCFunctionMagic(ctx, rtc_remove_listener,
                             "removeEventListener", 2,
                             JS_CFUNC_generic_magic, 0));
    JS_SetPropertyStr(ctx, o, "onicecandidate", JS_NULL);
    JS_SetPropertyStr(ctx, o, "ondatachannel", JS_NULL);
    JS_SetPropertyStr(ctx, o, "oniceconnectionstatechange",
                      JS_NULL);
    JS_SetPropertyStr(ctx, o, "onsignalingstatechange", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onicegatheringstatechange",
                      JS_NULL);
    JS_SetPropertyStr(ctx, o, "onconnectionstatechange",
                      JS_NULL);
    JS_SetPropertyStr(ctx, o, "ontrack", JS_NULL);
    JS_SetPropertyStr(ctx, o, "onnegotiationneeded",
                      JS_NULL);
    pc->self = JS_DupValue(ctx, o);
    rtc_marker("rtc pc created id=%d", pc->id);
    return o;
}
static JSValue rtc_desc_ctor(JSContext *ctx,
                             JSValueConst new_target, int argc,
                             JSValueConst *argv)
{
    const char *type = "", *sdp = "";
    JSValue v;
    (void)new_target;
    if (argc >= 1 && JS_IsObject(argv[0])) {
        v = JS_GetPropertyStr(ctx, argv[0], "type");
        type = JS_ToCString(ctx, v);
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[0], "sdp");
        sdp = JS_ToCString(ctx, v);
        JS_FreeValue(ctx, v);
    }
    {
        JSValue o = rtc_desc_obj(ctx, type ? type : "",
                                 sdp ? sdp : "");
        if (type) JS_FreeCString(ctx, type);
        if (sdp) JS_FreeCString(ctx, sdp);
        return o;
    }
}
static JSValue rtc_cand_ctor(JSContext *ctx,
                             JSValueConst new_target, int argc,
                             JSValueConst *argv)
{
    JSValue o = JS_NewObject(ctx);
    (void)new_target;
    if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[0],
                                      "candidate");
        JS_SetPropertyStr(ctx, o, "candidate", v);
        v = JS_GetPropertyStr(ctx, argv[0], "sdpMid");
        JS_SetPropertyStr(ctx, o, "sdpMid", v);
        v = JS_GetPropertyStr(ctx, argv[0], "sdpMLineIndex");
        JS_SetPropertyStr(ctx, o, "sdpMLineIndex", v);
    }
    return o;
}

/* ---------- input demux + tick ---------- */
static void rtc_pc_input(struct rtc_pc *pc, u32 src, int sport,
                         const u8 *data, int len)
{
    if (pc->closed || len < 1) return;
    if (len >= 20 && get32(data + 4) == 0x2112A442u &&
        (data[0] & 0xc0) == 0) {
        rtc_stun_input(pc, src, sport, data, len);
        return;
    }
    if ((data[0] & 0xc0) == 0x80 && len >= 12) {
        /* RTP / RTCP (muxed): RTCP PT 192..223 in the
           second byte; RTP PT 96/111 (+marker) outside */
        if (data[1] >= 192 && data[1] <= 223)
            rtc_rtcp_input(pc, (u8 *)data, len);
        else
            rtc_rtp_input(pc, (u8 *)data, len);
        return;
    }
    if (data[0] >= 20 && data[0] <= 23) {
        if (!pc->pair_valid) {
            pc->sel_ip = src;
            pc->sel_port = sport;
        }
        dtls_input(pc, data, len);
        return;
    }
    rtc_marker("rtc unknown dgram pc=%d first=%d len=%d",
               pc->id, data[0], len);
}
static void rtc_settle_body(void *arg)
{
    int i, j;
    (void)arg;
    for (i = 0; i < RTC_MAXPC; i++) {
        struct rtc_pc *pc = &R.pcs[i];
        for (j = 0; j < 16; j++) {
            if (pc->promises[j].used) {
                JSValue r = JS_Call(R.ctx,
                    pc->promises[j].resolve, JS_UNDEFINED,
                    1, &pc->promises[j].value);
                JS_FreeValue(R.ctx, r);
                JS_FreeValue(R.ctx, pc->promises[j].resolve);
                JS_FreeValue(R.ctx, pc->promises[j].reject);
                JS_FreeValue(R.ctx, pc->promises[j].value);
                pc->promises[j].used = 0;
            }
        }
    }
}
void rtc_tick(void)
{
    int i;
    u32 now;
    if (!R.ctx) return;
    now = js_host_millis();
    for (i = 0; i < RTC_MAXPC; i++) {
        struct rtc_pc *pc = &R.pcs[i];
        u32 src; int sport, n;
        if (!pc->used || pc->closed) continue;
        /* inbox (loopback pair) */
        while (pc->inbox_count > 0) {
            static u8 dbuf[RTC_DGRAM_MAX];
            int dlen = pc->inbox[pc->inbox_head].len;
            u32 dsrc = pc->inbox[pc->inbox_head].src;
            int dsport = pc->inbox[pc->inbox_head].sport;
            memcpy(dbuf, pc->inbox[pc->inbox_head].data,
                   dlen);
            pc->inbox_head = (pc->inbox_head + 1) % RTC_INBOX;
            pc->inbox_count--;
            rtc_pc_input(pc, dsrc, dsport, dbuf, dlen);
        }
        /* real UDP */
        if (pc->local_port) {
            u8 buf[1600];
            while ((n = js_host_rtc_udp_poll(pc->local_port,
                        &src, &sport, buf, sizeof buf)) > 0)
                rtc_pc_input(pc, src, sport, buf, n);
        }
        /* gathering timeout */
        if (pc->stun_state == 1 &&
            (int)(now - pc->gather_deadline) >= 0) {
            pc->stun_state = 2;
            rtc_marker("rtc stun gather timeout pc=%d",
                       pc->id);
            rtc_gather_done(pc);
        }
        if (pc->stun_state == 2 && pc->gathering_state == 1)
            rtc_gather_done(pc);
        /* ICE check retransmit / fail */
        if (pc->ice_started && !pc->pair_valid) {
            if ((int)(now - pc->last_check_ms) >= 500) {
                int j;
                pc->check_tries++;
                if (pc->check_tries > 10) {
                    rtc_fail(pc, "ice-timeout");
                    pc->ice_started = 0;
                } else {
                    for (j = 0; j < pc->nremote_cands; j++)
                        rtc_ice_send_check(pc,
                            pc->remote_cands[j].ip,
                            pc->remote_cands[j].port,
                            pc->controlling);
                }
            }
        }
        /* DTLS flight retransmit */
        if (pc->dtls_state == 1 && pc->flight_len > 0 &&
            (int)(now - pc->flight_deadline) >= 0) {
            pc->flight_tries++;
            if (pc->flight_tries > 6) {
                rtc_fail(pc, "dtls-timeout");
                pc->flight_len = 0;
            } else {
                rtc_send_selected(pc, pc->flight,
                                  pc->flight_len);
                pc->flight_deadline = now + 1000;
            }
        }
        /* SCTP retransmit of unacked (whole message) */
        if (pc->sctp_state == 3) {
            int j, unacked = 0;
            for (j = 0; j < 64; j++)
                if (pc->outq[j].used &&
                    pc->outq[j].sent)
                    unacked = 1;
            if (unacked &&
                (int)(now - pc->rto_deadline) >= 0) {
                /* retransmit unacked with original TSNs */
                for (j = 0; j < 64; j++)
                    if (pc->outq[j].used &&
                        pc->outq[j].sent)
                        sctp_send_msg(pc, &pc->outq[j], 1);
                pc->rto_deadline = now + 2000;
            }
            sctp_flush_outq(pc);
            if ((int)(now - pc->heartbeat_deadline) >= 0) {
                u8 body[8], chunk[16];
                int clen;
                put16(body, 1);
                put16(body + 2, 8);
                put32(body + 4, now);
                clen = sctp_chunk(chunk, 4, 0, body, 8);
                sctp_send(pc, pc->peer_vtag, chunk, clen);
                pc->heartbeat_deadline = now + 5000;
            }
        }
        /* RTC-S3 media pump */
        rtc_media_pump(pc, now);
    }
    /* settle promises on the JS stack */
    {
        int any = 0, j;
        for (i = 0; i < RTC_MAXPC && !any; i++)
            for (j = 0; j < 16; j++)
                if (R.pcs[i].promises[j].used) any = 1;
        if (any)
            js_burst_call(rtc_settle_body, 0);
    }
    /* fire queued events (JS burst) */
    while (rtc_evq_count > 0) {
        struct rtc_dispatch_job job;
        job.ev = rtc_evq[rtc_evq_head];
        rtc_evq_head = (rtc_evq_head + 1) % RTC_EVQ;
        rtc_evq_count--;
        js_burst_call(rtc_dispatch_body, &job);
    }
}
int rtc_any(void)
{
    int i;
    for (i = 0; i < RTC_MAXPC; i++)
        if (R.pcs[i].used && !R.pcs[i].closed) return 1;
    return 0;
}
void rtc_install(JSContext *ctx, JSValue glob)
{
    memset(&R, 0, sizeof R);
    R.ctx = ctx;
    rtc_evq_head = rtc_evq_count = 0;
    JS_SetPropertyStr(ctx, glob, "RTCPeerConnection",
        JS_NewCFunction2(ctx, rtc_pc_ctor,
                         "RTCPeerConnection", 1,
                         JS_CFUNC_constructor, 0));
    JS_SetPropertyStr(ctx, glob, "RTCSessionDescription",
        JS_NewCFunction2(ctx, rtc_desc_ctor,
                         "RTCSessionDescription", 1,
                         JS_CFUNC_constructor, 0));
    JS_SetPropertyStr(ctx, glob, "RTCIceCandidate",
        JS_NewCFunction2(ctx, rtc_cand_ctor,
                         "RTCIceCandidate", 1,
                         JS_CFUNC_constructor, 0));
}
void rtc_end_page(void)
{
    int i, j;
    for (i = 0; i < RTC_MAXPC; i++) {
        struct rtc_pc *pc = &R.pcs[i];
        if (!pc->used) continue;
        for (j = 0; j < 64; j++)
            if (pc->outq[j].used) free(pc->outq[j].data);
        for (j = 0; j < 16; j++)
            if (pc->promises[j].used) {
                JS_FreeValue(R.ctx, pc->promises[j].resolve);
                JS_FreeValue(R.ctx, pc->promises[j].reject);
                JS_FreeValue(R.ctx, pc->promises[j].value);
            }
        for (j = 0; j < pc->nlst; j++)
            JS_FreeValue(R.ctx, pc->lst[j].fn);
        for (j = 0; j < RTC_MAXCH; j++) {
            int k;
            if (!pc->chans[j].used) continue;
            for (k = 0; k < pc->chans[j].nlst; k++)
                JS_FreeValue(R.ctx, pc->chans[j].lst[k].fn);
            JS_FreeValue(R.ctx, pc->chans[j].self);
        }
        for (j = 0; j < RTC_MAXTR; j++) {
            struct rtc_tr *tr = &pc->trs[j];
            if (!tr->used) continue;
            if (tr->venc) {
                enc_video_free(tr->venc);
                free(tr->venc);
            }
            free(tr->aenc);
            free(tr->reasm);
            if (!JS_IsUndefined(tr->sender_obj))
                JS_FreeValue(R.ctx, tr->sender_obj);
            if (!JS_IsUndefined(tr->receiver_obj))
                JS_FreeValue(R.ctx, tr->receiver_obj);
            if (!JS_IsUndefined(tr->tr_obj))
                JS_FreeValue(R.ctx, tr->tr_obj);
        }
        JS_FreeValue(R.ctx, pc->self);
    }
    while (rtc_evq_count > 0) {
        if (rtc_evq[rtc_evq_head].data)
            free(rtc_evq[rtc_evq_head].data);
        rtc_evq_head = (rtc_evq_head + 1) % RTC_EVQ;
        rtc_evq_count--;
    }
    memset(&R, 0, sizeof R);
}
