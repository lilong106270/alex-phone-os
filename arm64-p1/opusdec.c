/* opusdec.c - OPUS-S1 packet layer + Ogg demux.
 *
 * RFC 6716 section 3 packet framing (TOC, code 0-3
 * frame packing, padding) and the SILK/CELT/hybrid
 * orchestration over one shared entropy state; the
 * codec halves live in opus_silk.c / opus_celt.c.
 * Ogg-Opus (RFC 7845) whole-file decode for <audio>,
 * and a bare packet-sequence entry for the WebM
 * audio track (<video> sound).
 *
 * Scope, stated: mapping family 0 only (1-2 channels;
 * multistream/surround refused), clean decode only -
 * no PLC/FEC reconstruction: LBRR and hybrid
 * redundancy data are consumed and discarded, DTX
 * 1-byte packets render as silence. Output is mono
 * s16 at the requested rate (downmix by averaging,
 * box-average decimation / linear interpolation,
 * the mediadec.c resamplingconvention), pre-skip trimmed,
 * OpusHead output gain applied.
 *
 * Float TU, JS-group flags like mediadec.c. */
#include "mediadec.h"
#include "opus_ec.h"
#include "opus_celt.h"
#include "opus_silk.h"
#include <math.h>
#include <string.h>

#define OPUS_MAX_FRAME 1275
#define OPUS_MAX_FRAMES_PKT 48
#define OPUS_MAX_PKT (OPUS_MAX_FRAME * OPUS_MAX_FRAMES_PKT)

/* single-threaded guest: one decoder instance */
static struct celt_state g_celt;
static struct silk_state g_silk;
static float g_pcm[2880 * 2]; /* 60 ms stereo at 48 kHz */

/* ---------- mono resampler (mediadecconvention) ---------- */
struct oresamp {
    double ratio, pos, acc, wacc;
    long in_idx;
    float prev;
    int started;
    short *out;
    int cap, n;
};
static void ors_init(struct oresamp *r, int in_rate,
                     int out_rate, short *out, int cap)
{
    r->ratio = (double)in_rate / (double)out_rate;
    r->pos = 0;
    r->acc = 0;
    r->wacc = 0;
    r->in_idx = 0;
    r->prev = 0;
    r->started = 0;
    r->out = out;
    r->cap = cap;
    r->n = 0;
}
static void ors_emit(struct oresamp *r, double v)
{
    if (r->n >= r->cap)
        return;
    if (v > 1.0) v = 1.0;
    if (v < -1.0) v = -1.0;
    r->out[r->n++] = (short)(v * 32767.0);
}
static void ors_feed(struct oresamp *r, float x)
{
    if (r->n >= r->cap)
        return;
    if (r->ratio >= 1.0) {
        double s0 = (double)r->in_idx, s1 = s0 + 1.0;
        while (s0 < s1) {
            double end = r->pos + r->ratio;
            double take = (s1 < end ? s1 : end) - s0;
            r->acc += (double)x * take;
            r->wacc += take;
            s0 += take;
            if (s0 >= end - 1e-12) {
                ors_emit(r, r->acc / r->wacc);
                r->acc = 0;
                r->wacc = 0;
                r->pos = end;
                if (r->n >= r->cap)
                    break;
            }
        }
    } else {
        /* linear interpolation upsampling */
        double p = (double)r->in_idx;
        if (!r->started) {
            r->prev = x;
            r->started = 1;
            r->pos = p;
        }
        while (r->pos < p + 1.0) {
            double f = r->pos - p;
            ors_emit(r, r->prev * (1.0 - f) + x * f);
            r->pos += r->ratio;
            if (r->n >= r->cap)
                break;
        }
        r->prev = x;
    }
    r->in_idx++;
}

/* ---------- packet framing (RFC 6716 sec. 3) ---------- */
/* config -> mode: 0 SILK, 1 hybrid, 2 CELT;
   internal SILK rate; frame samples at 48 kHz */
static void opus_config(int cfg, int *mode, int *rate,
                        int *samples, int *end_band)
{
    static const short dur_silk[4] = {480, 960, 1920, 2880};
    static const short dur_hyb[2] = {480, 960};
    static const short dur_celt[4] = {120, 240, 480, 960};
    /* CELT end band by bandwidth: NB 13, WB 17,
       SWB 19, FB 21 */
    if (cfg < 12) {
        *mode = 0;
        *rate = cfg < 4 ? 8000 : cfg < 8 ? 12000 : 16000;
        *samples = dur_silk[cfg & 3];
        *end_band = cfg < 4 ? 13 : 17;
    } else if (cfg < 16) {
        *mode = 1;
        *rate = 16000;
        *samples = dur_hyb[cfg & 1];
        *end_band = cfg < 14 ? 19 : 21;
    } else {
        *mode = 2;
        *rate = 48000;
        *samples = dur_celt[cfg & 3];
        *end_band = cfg < 20 ? 13 : cfg < 24 ? 17
                    : cfg < 28 ? 19 : 21;
    }
}

/* frame size field: 1 byte if < 252, else 252+4*b2.
   Returns bytes consumed or -1. */
static int opus_frame_size(const unsigned char *p, int avail,
                           int *size)
{
    if (avail < 1)
        return -1;
    if (p[0] < 252) {
        *size = p[0];
        return 1;
    }
    if (avail < 2)
        return -1;
    *size = 252 + 4 * p[1];
    return 2;
}

struct opus_pkt_info {
    int config, stereo, code;
    int mode, rate, frame_samples; /* per frame, 48 kHz */
    int end_band;
    int nframes;
    int frame_off[OPUS_MAX_FRAMES_PKT];
    int frame_len[OPUS_MAX_FRAMES_PKT];
};

/* Parse one packet's framing. 0 ok, MEDIA_E* else. */
static int opus_parse_packet(const unsigned char *p, int len,
                             struct opus_pkt_info *pi)
{
    int pos, i, pad = 0;
    if (len < 1)
        return MEDIA_ECORRUPT;
    pi->config = p[0] >> 3;
    pi->stereo = (p[0] >> 2) & 1;
    pi->code = p[0] & 3;
    opus_config(pi->config, &pi->mode, &pi->rate,
                &pi->frame_samples, &pi->end_band);
    pos = 1;
    if (pi->code == 0) {
        pi->nframes = 1;
        pi->frame_off[0] = pos;
        pi->frame_len[0] = len - pos;
    } else if (pi->code == 1) {
        int body = len - pos;
        if (body & 1)
            return MEDIA_ECORRUPT;
        pi->nframes = 2;
        pi->frame_off[0] = pos;
        pi->frame_len[0] = body / 2;
        pi->frame_off[1] = pos + body / 2;
        pi->frame_len[1] = body / 2;
    } else if (pi->code == 2) {
        int sz, used = opus_frame_size(p + pos, len - pos, &sz);
        if (used < 0)
            return MEDIA_ECORRUPT;
        pos += used;
        if (sz > len - pos)
            return MEDIA_ECORRUPT;
        pi->nframes = 2;
        pi->frame_off[0] = pos;
        pi->frame_len[0] = sz;
        pi->frame_off[1] = pos + sz;
        pi->frame_len[1] = len - pos - sz;
    } else {
        int vbr, count;
        if (len < 2)
            return MEDIA_ECORRUPT;
        vbr = (p[1] >> 7) & 1;
        count = p[1] & 63;
        pos = 2;
        if (count == 0 || count > OPUS_MAX_FRAMES_PKT)
            return MEDIA_ECORRUPT;
        if (p[1] & 64) { /* padding */
            for (;;) {
                int b;
                if (pos >= len)
                    return MEDIA_ECORRUPT;
                b = p[pos++];
                pad += b == 255 ? 254 : b;
                if (b < 255)
                    break;
            }
        }
        pi->nframes = count;
        if (vbr) {
            int total = 0;
            for (i = 0; i < count - 1; i++) {
                int sz, used =
                    opus_frame_size(p + pos, len - pos, &sz);
                if (used < 0)
                    return MEDIA_ECORRUPT;
                pos += used;
                pi->frame_len[i] = sz;
                total += sz;
            }
            if (total > len - pos - pad)
                return MEDIA_ECORRUPT;
            pi->frame_len[count - 1] = len - pos - pad - total;
        } else {
            int body = len - pos - pad;
            if (body < 0 || body % count)
                return MEDIA_ECORRUPT;
            for (i = 0; i < count; i++)
                pi->frame_len[i] = body / count;
        }
        for (i = 0; i < count; i++) {
            pi->frame_off[i] = pos;
            pos += pi->frame_len[i];
        }
    }
    if (pi->nframes * pi->frame_samples > 5760)
        return MEDIA_ECORRUPT; /* > 120 ms packet */
    for (i = 0; i < pi->nframes; i++)
        if (pi->frame_len[i] < 0 ||
            pi->frame_len[i] > OPUS_MAX_FRAME)
            return MEDIA_ECORRUPT;
    return 0;
}

/* ---------- decode orchestration ---------- */
struct opus_out {
    struct oresamp rs;
    double gain;
    long skip;      /* pre-skip samples left to discard */
    long limit;     /* audible 48k samples to emit, -1 inf */
    long emitted;   /* audible samples fed to resampler */
    int prev_mode;  /* -1 start, else 0/1/2 */
    int prev_redundancy;
};

static void opus_out_init(struct opus_out *o, short *out,
                          int cap, int out_rate, int preskip,
                          int gain_q8, long limit)
{
    ors_init(&o->rs, 48000, out_rate, out, cap);
    o->gain = gain_q8
                  ? pow(10.0, gain_q8 / 256.0 / 20.0)
                  : 1.0;
    o->skip = preskip;
    o->limit = limit;
    o->emitted = 0;
    o->prev_mode = -1;
    o->prev_redundancy = 0;
    celt_state_init(&g_celt);
    silk_state_init(&g_silk);
}

/* feed one decoded frame (interleaved float) out;
   head_skip drops samples from the frame head first
   (WebM overlap trim), after pre-skip accounting */
static void opus_out_feed(struct opus_out *o,
                          const float *pcm, int samples,
                          int channels, int head_skip)
{
    int i;
    for (i = 0; i < samples; i++) {
        float m;
        if (o->skip > 0) {
            o->skip--;
            continue;
        }
        if (head_skip > 0) {
            head_skip--;
            o->emitted++;
            continue;
        }
        if (o->limit >= 0 && o->emitted >= o->limit)
            return;
        m = channels == 2
                ? (pcm[2 * i] + pcm[2 * i + 1]) * 0.5f
                : pcm[i];
        ors_feed(&o->rs, (float)(m * o->gain));
        o->emitted++;
    }
}

static void opus_out_silence(struct opus_out *o, int samples)
{
    int i;
    for (i = 0; i < samples; i++) {
        if (o->skip > 0) {
            o->skip--;
            continue;
        }
        if (o->limit >= 0 && o->emitted >= o->limit)
            return;
        ors_feed(&o->rs, 0.0f);
        o->emitted++;
    }
}

/* Decode one packet; head_skip applies to its first
   frame (WebM placement). 0 ok, MEDIA_E* else.
   Redundancy (RFC 6716 sec. 4.5): a 5 ms CELT frame
   at the packet tail covering the 0-8 kHz band,
   crossfaded 2.5 ms into the frame head
   (CELT->SILK) or tail (SILK->CELT). Reset rules
   follow the reference decoder; the PLC transition
   fade for redundancy-free mode switches is not
   reproduced (stated residual). */
static float g_redundant[240 * 2];
static int opus_decode_packet(struct opus_out *o,
                              const unsigned char *p, int len,
                              int head_skip)
{
    struct opus_pkt_info pi;
    int rc = opus_parse_packet(p, len, &pi);
    int f, channels = pi.stereo ? 2 : 1;
    if (rc)
        return rc;
    for (f = 0; f < pi.nframes; f++) {
        const unsigned char *fp = p + pi.frame_off[f];
        int flen = pi.frame_len[f];
        struct ec_dec ec;
        int vad = 0;
        int redundancy = 0, celt_to_silk = 0;
        int rbytes = 0;
        if (flen <= 1) {
            /* DTX / silence frame: render silence,
               codec state untouched (stated scope) */
            opus_out_silence(o, pi.frame_samples);
            o->prev_mode = pi.mode;
            o->prev_redundancy = 0;
            continue;
        }
        if (pi.mode != 2 && o->prev_mode == 2)
            silk_state_reset(&g_silk);
        ec_dec_init(&ec, fp, flen);
        if (pi.mode != 2) {
            if (silk_decode_packet(&g_silk, &ec, g_pcm,
                                   pi.frame_samples,
                                   channels, pi.rate,
                                   &vad) != 0)
                return MEDIA_ECORRUPT;
        }
        if (pi.mode != 2 &&
            ec_tell(&ec) + 17 + 20 * (pi.mode == 1)
                <= 8 * flen) {
            redundancy = pi.mode == 1
                             ? ec_dec_bit_logp(&ec, 12)
                             : 1;
            if (redundancy) {
                celt_to_silk = ec_dec_bit_logp(&ec, 1);
                rbytes = pi.mode == 1
                             ? (int)ec_dec_uint(&ec, 256) + 2
                             : flen - ((ec_tell(&ec) + 7) >> 3);
                if (rbytes < 0 || rbytes > flen ||
                    (flen - rbytes) * 8 < ec_tell(&ec)) {
                    redundancy = 0;
                    rbytes = 0;
                } else {
                    ec.storage -= rbytes;
                }
            }
        }
        if (redundancy && celt_to_silk) {
            struct ec_dec rec;
            ec_dec_init(&rec, fp + flen - rbytes, rbytes);
            celt_decode_frame(&g_celt, &rec, g_redundant,
                              240, channels, 0,
                              pi.end_band, 0);
        }
        if (pi.mode != 0) {
            if (pi.mode != o->prev_mode &&
                o->prev_mode >= 0 && !o->prev_redundancy)
                celt_state_reset(&g_celt);
            if (celt_decode_frame(&g_celt, &ec, g_pcm,
                                  pi.frame_samples,
                                  channels,
                                  pi.mode == 1 ? 17 : 0,
                                  pi.end_band,
                                  pi.mode == 1) != 0)
                return MEDIA_ECORRUPT;
        } else if (o->prev_mode == 1 &&
                   !(redundancy && celt_to_silk &&
                     o->prev_redundancy)) {
            /* hybrid -> SILK: CELT MDCT fade-out via a
               2.5 ms silence frame, accumulated */
            static const unsigned char silence[2] =
                {0xFF, 0xFF};
            struct ec_dec sec;
            ec_dec_init(&sec, silence, 2);
            celt_decode_frame(&g_celt, &sec, g_pcm, 120,
                              channels, 0, pi.end_band, 1);
        }
        if (redundancy && !celt_to_silk) {
            struct ec_dec rec;
            int tail = pi.frame_samples - 120;
            celt_state_reset(&g_celt);
            ec_dec_init(&rec, fp + flen - rbytes, rbytes);
            celt_decode_frame(&g_celt, &rec, g_redundant,
                              240, channels, 0,
                              pi.end_band, 0);
            celt_smooth_fade(g_pcm + tail * channels,
                             g_redundant + 120 * channels,
                             g_pcm + tail * channels,
                             120, channels);
        }
        if (redundancy && celt_to_silk &&
            (o->prev_mode != 0 || o->prev_redundancy)) {
            int i;
            for (i = 0; i < 120 * channels; i++)
                g_pcm[i] = g_redundant[i];
            celt_smooth_fade(g_redundant + 120 * channels,
                             g_pcm + 120 * channels,
                             g_pcm + 120 * channels,
                             120, channels);
        }
        o->prev_mode = pi.mode;
        o->prev_redundancy = redundancy;
        opus_out_feed(o, g_pcm, pi.frame_samples, channels,
                      f == 0 ? head_skip : 0);
    }
    return 0;
}

/* ---------- WebM packet sequence entry ---------- */
int media_decode_opus_packets(const unsigned char *src,
                              const struct media_pkt *pkts,
                              int npkts, int channels,
                              int preskip, int gain_q8,
                              short *out, int cap,
                              int out_rate,
                              struct media_info *info)
{
    struct opus_out o;
    long pos = 0; /* audible timeline, 48 kHz samples */
    int i, total_ms = 0;
    if (npkts <= 0)
        return MEDIA_ECORRUPT;
    if (channels < 1 || channels > 2)
        return MEDIA_EUNSUPPORTED;
    /* duration from the last packet's timestamp+span */
    for (i = 0; i < npkts; i++) {
        struct opus_pkt_info pi;
        if (opus_parse_packet(src + pkts[i].off,
                              (int)pkts[i].len, &pi) == 0) {
            int end_ms = pkts[i].time_ms +
                pi.nframes * pi.frame_samples / 48;
            if (end_ms > total_ms)
                total_ms = end_ms;
        }
    }
    if (info) {
        info->fmt = MEDIA_FMT_OPUS;
        info->rate = 48000;
        info->channels = channels;
        info->dur_ms = total_ms;
        info->frames = total_ms * 48;
    }
    if (!out)
        return 0;
    opus_out_init(&o, out, cap, out_rate, preskip, gain_q8,
                  -1);
    for (i = 0; i < npkts; i++) {
        long want = (long)pkts[i].time_ms * 48;
        int head_skip = 0, rc;
        if (want > pos) {
            opus_out_silence(&o, (int)(want - pos));
            pos = want;
        } else if (want < pos) {
            head_skip = (int)(pos - want);
        }
        rc = opus_decode_packet(&o, src + pkts[i].off,
                                (int)pkts[i].len, head_skip);
        if (rc)
            return rc;
        pos = o.emitted;
        if (o.rs.n >= cap)
            break;
    }
    return o.rs.n;
}

/* ---------- Ogg demux (RFC 7845) ---------- */
struct ogg_head {
    int channels, preskip, gain_q8, input_rate;
    long final_granule; /* -1 unknown */
    long toc_samples;   /* sum over audio packets */
};

static unsigned ogg_rd32le(const unsigned char *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8) |
           ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

/* Walk pages once. With decode==0 only the head +
   duration are collected; with decode!=0 audio
   packets are decoded into o (already initialised
   by the caller once the head is known - so this
   runs twice: probe pass, then decode pass).
   Returns 0 or MEDIA_E*. */
static unsigned char g_ogg_pkt[OPUS_MAX_PKT];

static int ogg_walk(const unsigned char *d, int len,
                    struct ogg_head *h, struct opus_out *o)
{
    int pos = 0, serial = -1, pkt_index = 0;
    int pkt_len = 0, saw_head = 0;
    h->final_granule = -1;
    h->toc_samples = 0;
    while (pos + 27 <= len) {
        const unsigned char *pg = d + pos;
        int nseg, i, body_len = 0, htype;
        long granule;
        const unsigned char *segs, *body;
        if (memcmp(pg, "OggS", 4) || pg[4] != 0)
            return saw_head ? 0 : MEDIA_EUNKNOWN;
        htype = pg[5];
        granule = (long)(ogg_rd32le(pg + 6) |
                  ((unsigned long long)ogg_rd32le(pg + 10)
                   << 32));
        if (pg[13] & 0x80)
            granule = -1; /* -1 sentinel (all ones) */
        nseg = pg[26];
        if (pos + 27 + nseg > len)
            break;
        segs = pg + 27;
        for (i = 0; i < nseg; i++)
            body_len += segs[i];
        if (pos + 27 + nseg + body_len > len)
            body_len = len - (pos + 27 + nseg);
        body = segs + nseg;
        if (serial < 0)
            serial = (int)ogg_rd32le(pg + 14);
        if ((int)ogg_rd32le(pg + 14) == serial) {
            int off = 0;
            if (!(htype & 1))
                pkt_len = 0; /* not a continuation */
            for (i = 0; i < nseg && off < body_len; i++) {
                int take = segs[i];
                if (take > body_len - off)
                    take = body_len - off;
                if (pkt_len + take > OPUS_MAX_PKT)
                    return MEDIA_ECORRUPT;
                memcpy(g_ogg_pkt + pkt_len, body + off,
                       (unsigned)take);
                pkt_len += take;
                off += segs[i];
                if (segs[i] < 255) {
                    /* complete packet */
                    if (pkt_index == 0) {
                        if (pkt_len >= 8 &&
                            !memcmp(g_ogg_pkt, "OpusHead",
                                    8)) {
                            if (pkt_len < 19)
                                return MEDIA_ECORRUPT;
                            h->channels = g_ogg_pkt[9];
                            h->preskip = g_ogg_pkt[10] |
                                         (g_ogg_pkt[11] << 8);
                            h->input_rate =
                                (int)ogg_rd32le(g_ogg_pkt + 12);
                            h->gain_q8 = (short)(
                                g_ogg_pkt[16] |
                                (g_ogg_pkt[17] << 8));
                            if (g_ogg_pkt[18] != 0)
                                return MEDIA_EUNSUPPORTED;
                            if (h->channels < 1 ||
                                h->channels > 2)
                                return MEDIA_EUNSUPPORTED;
                            saw_head = 1;
                        } else {
                            /* Vorbis / other Ogg codec */
                            return MEDIA_EUNSUPPORTED;
                        }
                    } else if (pkt_index >= 2 && pkt_len > 0) {
                        struct opus_pkt_info pi;
                        if (opus_parse_packet(g_ogg_pkt,
                                              pkt_len,
                                              &pi) == 0)
                            h->toc_samples +=
                                (long)pi.nframes *
                                pi.frame_samples;
                        if (o) {
                            int rc = opus_decode_packet(
                                o, g_ogg_pkt, pkt_len, 0);
                            if (rc)
                                return rc;
                        }
                    }
                    pkt_index++;
                    pkt_len = 0;
                }
            }
            if (granule >= 0 && pkt_index > 2)
                h->final_granule = granule;
            if (htype & 4)
                break; /* EOS: first stream only */
        }
        pos += 27 + nseg + body_len;
    }
    return saw_head ? 0 : MEDIA_EUNKNOWN;
}

int media_decode_opus_ogg(const unsigned char *data,
                          int len, short *out, int cap,
                          int out_rate,
                          struct media_info *info)
{
    struct ogg_head h;
    struct opus_out o;
    long audible;
    int rc;
    memset(&h, 0, sizeof h);
    rc = ogg_walk(data, len, &h, 0);
    if (rc)
        return rc;
    audible = h.final_granule >= 0
                  ? h.final_granule - h.preskip
                  : h.toc_samples - h.preskip;
    if (audible < 0)
        audible = 0;
    if (info) {
        info->fmt = MEDIA_FMT_OPUS;
        info->rate = 48000;
        info->channels = h.channels;
        info->frames = (int)audible;
        info->dur_ms = (int)(audible / 48);
    }
    if (!out)
        return 0;
    opus_out_init(&o, out, cap, out_rate, h.preskip,
                  h.gain_q8, audible);
    rc = ogg_walk(data, len, &h, &o);
    if (rc)
        return rc;
    return o.rs.n;
}
