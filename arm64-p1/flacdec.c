/* flacdec.c - FLAC-S1 FLAC decoder.
 *
 * Native FLAC (RFC 9639) full decode: STREAMINFO and
 * metadata skipping, frame header (all blocksize /
 * sample-rate / bps codes, UTF-8 coded frame or sample
 * number), subframes constant / verbatim / fixed LPC
 * (orders 0-4) / LPC (orders 1-32), Rice residual
 * (4- and 5-bit parameters, partition orders, escape
 * partitions), wasted bits, channel decorrelation
 * (independent, left/side, right/side, mid/side).
 * Ogg-FLAC (.oga / Ogg container) is unwrapped by
 * reassembling the first logical stream's packets -
 * their concatenation after the 9-byte mapping prefix
 * is a native stream - and decoding that.
 *
 * CRC policy, stated: the frame header CRC-8 and the
 * frame footer CRC-16 are both verified. A frame
 * failing either (or with an invalid header) is
 * skipped by resynchronising to the next sync with a
 * valid header CRC; if no frame decodes at all, or
 * the stream ends mid-frame short of the STREAMINFO
 * total, the result is MEDIA_ECORRUPT. The STREAMINFO
 * MD5 is not verified.
 *
 * Output is mono s16 at the requested rate, channels
 * downmixed by averaging, resampled with the mediadec
 * convention (box-average decimation / linear
 * interpolation). The emit scale is x32768 with
 * round-to-nearest, clamped, so a native-rate mono
 * 16-bit stream reproduces its samples exactly (the
 * lossless contract); other depths scale exactly by
 * powers of two before the same rounding.
 *
 * Stated caps (past them: MEDIA_EUNSUPPORTED or
 * MEDIA_ECORRUPT, never silent truncation):
 * channels <= 8, blocksize <= 65535, bps 4..32,
 * Ogg reassembly <= 2 MiB. No malloc: static pools,
 * one decoder instance (single-threaded guest).
 *
 * Float TU, JS-group flags like mediadec.c; ui.c
 * stays integer-only and calls via mediadec.h. The
 * prediction arithmetic itself is exact integer
 * (64-bit samples, 128-bit LPC accumulation). */
#include "mediadec.h"
#include <string.h>

#define FLAC_MAX_CH 8
#define FLAC_MAX_BS 65535
#define FLAC_OGG_CAP (2 * 1024 * 1024)

/* ---------- mono resampler (mediadec convention,
   x32768 round-to-nearest emit, see header) ---------- */
struct fresamp {
    double ratio, pos, acc, wacc;
    long in_idx;
    double prev;
    int started;
    short *out;
    int cap, n;
};
static void frs_init(struct fresamp *r, int in_rate,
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
static void frs_emit(struct fresamp *r, double v)
{
    long s;
    if (r->n >= r->cap)
        return;
    v *= 32768.0;
    s = (long)(v >= 0 ? v + 0.5 : v - 0.5);
    if (s > 32767) s = 32767;
    if (s < -32768) s = -32768;
    r->out[r->n++] = (short)s;
}
static void frs_feed(struct fresamp *r, double x)
{
    if (r->n >= r->cap)
        return;
    if (r->ratio >= 1.0) {
        double s0 = (double)r->in_idx, s1 = s0 + 1.0;
        while (s0 < s1) {
            double end = r->pos + r->ratio;
            double take = (s1 < end ? s1 : end) - s0;
            if (take > 0) {
                r->acc += x * take;
                r->wacc += take;
                s0 += take;
            }
            if (s0 >= end - 1e-9) {
                frs_emit(r, r->wacc > 0 ?
                         r->acc / r->wacc : 0);
                r->acc = 0;
                r->wacc = 0;
                r->pos = end;
                if (r->n >= r->cap)
                    return;
            }
        }
        r->in_idx++;
    } else {
        if (!r->started) {
            r->prev = x;
            r->started = 1;
            r->in_idx = 1;
            return;
        }
        {
            double cur = (double)r->in_idx;
            while (r->pos <= cur) {
                double f = r->pos - (cur - 1.0);
                if (f < 0) f = 0;
                if (f > 1) f = 1;
                frs_emit(r, r->prev * (1.0 - f) + x * f);
                r->pos += r->ratio;
                if (r->n >= r->cap)
                    return;
            }
        }
        r->prev = x;
        r->in_idx++;
    }
}

/* ---------- CRC-8 (x^8+x^2+x+1) / CRC-16 (x^16+x^15
   +x^2+1), both init 0, no reflection ---------- */
static unsigned char crc8_tab[256];
static unsigned short crc16_tab[256];
static int crc_ready;
static void crc_init(void)
{
    int i, j;
    if (crc_ready)
        return;
    for (i = 0; i < 256; i++) {
        unsigned c8 = (unsigned)i;
        unsigned c16 = (unsigned)i << 8;
        for (j = 0; j < 8; j++) {
            c8 = (c8 & 0x80) ? (c8 << 1) ^ 0x07 : c8 << 1;
            c16 = (c16 & 0x8000) ?
                  (c16 << 1) ^ 0x8005 : c16 << 1;
        }
        crc8_tab[i] = (unsigned char)c8;
        crc16_tab[i] = (unsigned short)c16;
    }
    crc_ready = 1;
}
static unsigned flac_crc8(const unsigned char *p, int n)
{
    unsigned c = 0;
    int i;
    for (i = 0; i < n; i++)
        c = crc8_tab[(c ^ p[i]) & 0xFF];
    return c;
}
static unsigned flac_crc16(const unsigned char *p, int n)
{
    unsigned c = 0;
    int i;
    for (i = 0; i < n; i++)
        c = ((c << 8) & 0xFFFF) ^
            crc16_tab[((c >> 8) ^ p[i]) & 0xFF];
    return c;
}

/* ---------- bit reader ---------- */
struct bread {
    const unsigned char *d;
    int len;
    int pos;        /* byte position */
    unsigned acc;   /* bit accumulator, MSB first */
    int nbits;      /* valid bits in acc (low end) */
    int err;
};
static void br_init(struct bread *b, const unsigned char *d,
                    int len, int pos)
{
    b->d = d;
    b->len = len;
    b->pos = pos;
    b->acc = 0;
    b->nbits = 0;
    b->err = 0;
}
/* read n (0..32) bits, unsigned; sets err past end */
static unsigned br_bits(struct bread *b, int n)
{
    unsigned v = 0;
    while (n > 0) {
        int take;
        if (b->nbits == 0) {
            if (b->pos >= b->len) {
                b->err = 1;
                return 0;
            }
            b->acc = b->d[b->pos++];
            b->nbits = 8;
        }
        take = n < b->nbits ? n : b->nbits;
        v = (v << take) |
            ((b->acc >> (b->nbits - take)) &
             ((1u << take) - 1u));
        b->nbits -= take;
        n -= take;
    }
    return v;
}
/* read n (1..33) bits, sign-extended */
static long long br_sbits(struct bread *b, int n)
{
    unsigned long long v = 0;
    int left = n;
    while (left > 0) {
        int take = left > 16 ? 16 : left;
        v = (v << take) | br_bits(b, take);
        left -= take;
    }
    if (n < 64 && (v & (1ull << (n - 1))))
        v |= (~0ull << n);
    return (long long)v;
}
/* unary: count of 0 bits before a 1; -1 on error.
   The cap keeps a corrupt stream from spinning. */
static int br_unary(struct bread *b)
{
    int n = 0;
    for (;;) {
        if (b->nbits == 0) {
            if (b->pos >= b->len) {
                b->err = 1;
                return -1;
            }
            b->acc = b->d[b->pos++];
            b->nbits = 8;
            if (b->acc == 0) {
                n += 8;
                b->nbits = 0;
                if (n > 1 << 20) {
                    b->err = 1;
                    return -1;
                }
                continue;
            }
        }
        if (b->acc & (1u << (b->nbits - 1))) {
            b->nbits--;
            return n;
        }
        b->nbits--;
        n++;
    }
}
static void br_align(struct bread *b)
{
    b->nbits = 0;
}

/* ---------- decoder state ---------- */
static long long flac_ch[FLAC_MAX_CH][FLAC_MAX_BS];
static unsigned char flac_ogg_buf[FLAC_OGG_CAP];

struct flac_stream {
    int rate;
    int channels;
    int bps;
    long long total;    /* STREAMINFO total, 0 unknown */
    int min_bs, max_bs;
};

static const int flac_bs_table[16] = {
    0, 192, 576, 1152, 2304, 4608, 0, 0,
    256, 512, 1024, 2048, 4096, 8192, 16384, 32768
};
static const int flac_rate_table[16] = {
    0, 88200, 176400, 192000, 8000, 16000, 22050,
    24000, 32000, 44100, 48000, 96000, 0, 0, 0, -1
};
static const int flac_bps_table[8] = {
    0, 8, 12, -1, 16, 20, 24, -1
};

/* residual: count samples into out[] (already holding
   predictor warmup before index start) */
static int flac_residual(struct bread *b, long long *res,
                         int count, int order)
{
    int method, porder, npart, i;
    method = (int)br_bits(b, 2);
    if (method > 1)
        return -1;
    porder = (int)br_bits(b, 4);
    npart = 1 << porder;
    /* partition sizes are blocksize>>porder (first
       partition fewer by the predictor order); the
       spec requires blocksize divisible by 2^porder.
       count = blocksize - order, so blocksize is
       count + order. */
    if ((count + order) % npart != 0)
        return -1;
    for (i = 0; i < npart; i++) {
        int pcnt, param, esc, pbits;
        pcnt = (count + order) / npart -
               (i == 0 ? order : 0);
        if (pcnt < 0)
            return -1;
        pbits = method == 0 ? 4 : 5;
        param = (int)br_bits(b, pbits);
        esc = (param == (1 << pbits) - 1);
        if (esc) {
            int rawbits = (int)br_bits(b, 5);
            int j;
            for (j = 0; j < pcnt; j++)
                *res++ = rawbits ?
                    br_sbits(b, rawbits) : 0;
        } else {
            int j;
            for (j = 0; j < pcnt; j++) {
                int q = br_unary(b);
                unsigned v;
                if (q < 0)
                    return -1;
                v = ((unsigned)q << param) |
                    (param ? br_bits(b, param) : 0);
                *res++ = (long long)(v >> 1) ^
                         -(long long)(v & 1);
            }
        }
        if (b->err)
            return -1;
    }
    return 0;
}

/* one subframe into out[0..bs), bps already includes
   the side-channel +1 where applicable */
static int flac_subframe(struct bread *b, long long *out,
                         int bs, int bps)
{
    int type, wasted = 0, order, i;
    static long long res[FLAC_MAX_BS];
    if (br_bits(b, 1) != 0)
        return -1;              /* padding bit */
    type = (int)br_bits(b, 6);
    if (br_bits(b, 1)) {
        int w = br_unary(b);
        if (w < 0)
            return -1;
        wasted = w + 1;
    }
    if (wasted >= bps)
        return -1;
    bps -= wasted;
    if (type == 0) {            /* constant */
        long long v = br_sbits(b, bps);
        for (i = 0; i < bs; i++)
            out[i] = v;
    } else if (type == 1) {     /* verbatim */
        for (i = 0; i < bs; i++)
            out[i] = br_sbits(b, bps);
    } else if (type >= 8 && type <= 12) {
        /* fixed LPC, order = type - 8 */
        static const int coef[5][4] = {
            {0, 0, 0, 0}, {1, 0, 0, 0},
            {2, -1, 0, 0}, {3, -3, 1, 0},
            {4, -6, 4, -1}
        };
        order = type - 8;
        if (order > bs)
            return -1;
        for (i = 0; i < order; i++)
            out[i] = br_sbits(b, bps);
        if (flac_residual(b, res, bs - order, order) < 0)
            return -1;
        for (i = order; i < bs; i++) {
            long long pred = 0;
            int j;
            for (j = 0; j < order; j++)
                pred += (long long)coef[order][j] *
                        out[i - 1 - j];
            out[i] = pred + res[i - order];
        }
    } else if (type >= 32) {    /* LPC */
        int prec, shift;
        long long coef[32];
        order = type - 31;
        if (order > bs)
            return -1;
        for (i = 0; i < order; i++)
            out[i] = br_sbits(b, bps);
        prec = (int)br_bits(b, 4);
        if (prec == 15)
            return -1;
        prec += 1;
        shift = (int)br_sbits(b, 5);
        for (i = 0; i < order; i++)
            coef[i] = br_sbits(b, prec);
        if (flac_residual(b, res, bs - order, order) < 0)
            return -1;
        for (i = order; i < bs; i++) {
            __int128 pred = 0;
            int j;
            for (j = 0; j < order; j++)
                pred += (__int128)coef[j] * out[i - 1 - j];
            if (shift >= 0)
                pred >>= shift;
            else
                pred <<= -shift;
            out[i] = (long long)pred + res[i - order];
        }
    } else {
        return -1;              /* reserved subframe */
    }
    if (b->err)
        return -1;
    if (wasted)
        for (i = 0; i < bs; i++)
            out[i] <<= wasted;
    return 0;
}

struct flac_frame_hdr {
    int bs, rate, ch_assign, channels, bps;
    int hdr_len;        /* bytes incl CRC-8 */
};

/* parse + validate a frame header at pos; 0 ok */
static int flac_frame_header(const unsigned char *d, int len,
                             int pos,
                             const struct flac_stream *si,
                             struct flac_frame_hdr *h)
{
    struct bread b;
    int bs_code, rate_code, bps_code, i, extra;
    unsigned char c;
    if (pos + 4 > len)
        return -1;
    if (d[pos] != 0xFF || (d[pos + 1] & 0xFE) != 0xF8)
        return -1;
    br_init(&b, d, len, pos);
    br_bits(&b, 14);            /* sync */
    if (br_bits(&b, 1) != 0)
        return -1;              /* reserved */
    br_bits(&b, 1);             /* blocking strategy */
    bs_code = (int)br_bits(&b, 4);
    rate_code = (int)br_bits(&b, 4);
    h->ch_assign = (int)br_bits(&b, 4);
    bps_code = (int)br_bits(&b, 3);
    if (br_bits(&b, 1) != 0)
        return -1;              /* reserved */
    /* coded frame/sample number, UTF-8 style */
    c = (unsigned char)br_bits(&b, 8);
    if (c < 0x80)
        extra = 0;
    else if ((c & 0xE0) == 0xC0)
        extra = 1;
    else if ((c & 0xF0) == 0xE0)
        extra = 2;
    else if ((c & 0xF8) == 0xF0)
        extra = 3;
    else if ((c & 0xFC) == 0xF8)
        extra = 4;
    else if ((c & 0xFE) == 0xFC)
        extra = 5;
    else if (c == 0xFE)
        extra = 6;
    else
        return -1;
    for (i = 0; i < extra; i++) {
        c = (unsigned char)br_bits(&b, 8);
        if ((c & 0xC0) != 0x80)
            return -1;
    }
    if (bs_code == 0)
        return -1;              /* reserved */
    else if (bs_code == 6)
        h->bs = (int)br_bits(&b, 8) + 1;
    else if (bs_code == 7)
        h->bs = (int)br_bits(&b, 16) + 1;
    else
        h->bs = flac_bs_table[bs_code];
    if (rate_code == 12)
        h->rate = (int)br_bits(&b, 8) * 1000;
    else if (rate_code == 13)
        h->rate = (int)br_bits(&b, 16);
    else if (rate_code == 14)
        h->rate = (int)br_bits(&b, 16) * 10;
    else if (rate_code == 15)
        return -1;
    else
        h->rate = flac_rate_table[rate_code] ?
                  flac_rate_table[rate_code] : si->rate;
    if (b.err || b.pos >= len)
        return -1;
    if (flac_crc8(d + pos, b.pos - pos) != d[b.pos])
        return -1;
    h->hdr_len = b.pos - pos + 1;
    if (h->ch_assign < 8)
        h->channels = h->ch_assign + 1;
    else if (h->ch_assign <= 10)
        h->channels = 2;
    else
        return -1;
    if (flac_bps_table[bps_code] < 0)
        return -1;
    h->bps = flac_bps_table[bps_code] ?
             flac_bps_table[bps_code] : si->bps;
    if (h->bs <= 0 || h->bs > FLAC_MAX_BS ||
        h->rate <= 0 || h->bps < 4 || h->bps > 32 ||
        h->channels > FLAC_MAX_CH)
        return -1;
    return 0;
}

/* decode one frame at pos; returns frame byte length
   or -1. Samples land in flac_ch, decorrelated. */
static int flac_frame(const unsigned char *d, int len, int pos,
                      const struct flac_stream *si,
                      struct flac_frame_hdr *h)
{
    struct bread b;
    int ch, i, end;
    unsigned crc;
    if (flac_frame_header(d, len, pos, si, h) < 0)
        return -1;
    br_init(&b, d, len, pos + h->hdr_len);
    for (ch = 0; ch < h->channels; ch++) {
        int bps = h->bps;
        if ((h->ch_assign == 8 && ch == 1) ||
            (h->ch_assign == 9 && ch == 0) ||
            (h->ch_assign == 10 && ch == 1))
            bps += 1;           /* side channel */
        if (flac_subframe(&b, flac_ch[ch], h->bs, bps) < 0)
            return -1;
    }
    br_align(&b);
    if (b.pos + 2 > len)
        return -1;
    crc = ((unsigned)d[b.pos] << 8) | d[b.pos + 1];
    end = b.pos + 2;
    if (flac_crc16(d + pos, end - 2 - pos) != crc)
        return -1;
    /* decorrelate */
    if (h->ch_assign == 8) {            /* left/side */
        for (i = 0; i < h->bs; i++)
            flac_ch[1][i] = flac_ch[0][i] - flac_ch[1][i];
    } else if (h->ch_assign == 9) {     /* right/side */
        for (i = 0; i < h->bs; i++)
            flac_ch[0][i] = flac_ch[0][i] + flac_ch[1][i];
    } else if (h->ch_assign == 10) {    /* mid/side */
        for (i = 0; i < h->bs; i++) {
            long long mid = (flac_ch[0][i] << 1) |
                            (flac_ch[1][i] & 1);
            long long side = flac_ch[1][i];
            flac_ch[0][i] = (mid + side) >> 1;
            flac_ch[1][i] = (mid - side) >> 1;
        }
    }
    return end - pos;
}

/* parse "fLaC" + metadata; returns offset of first
   frame or MEDIA_E* */
static int flac_metadata(const unsigned char *d, int len,
                         struct flac_stream *si)
{
    int pos, first = 1;
    if (len < 8 || memcmp(d, "fLaC", 4))
        return MEDIA_EUNKNOWN;
    pos = 4;
    memset(si, 0, sizeof *si);
    for (;;) {
        int last, type, blen;
        if (pos + 4 > len)
            return MEDIA_ECORRUPT;
        last = d[pos] >> 7;
        type = d[pos] & 0x7F;
        blen = (d[pos + 1] << 16) | (d[pos + 2] << 8) |
               d[pos + 3];
        pos += 4;
        if (pos + blen > len)
            return MEDIA_ECORRUPT;
        if (first && type != 0)
            return MEDIA_ECORRUPT;
        if (type == 0) {
            const unsigned char *p = d + pos;
            unsigned long long v;
            if (blen != 34)
                return MEDIA_ECORRUPT;
            si->min_bs = (p[0] << 8) | p[1];
            si->max_bs = (p[2] << 8) | p[3];
            v = ((unsigned long long)p[10] << 56) |
                ((unsigned long long)p[11] << 48) |
                ((unsigned long long)p[12] << 40) |
                ((unsigned long long)p[13] << 32) |
                ((unsigned long long)p[14] << 24) |
                ((unsigned long long)p[15] << 16) |
                ((unsigned long long)p[16] << 8) | p[17];
            si->rate = (int)(v >> 44);
            si->channels = (int)((v >> 41) & 7) + 1;
            si->bps = (int)((v >> 36) & 31) + 1;
            si->total = (long long)(v & 0xFFFFFFFFFull);
        } else if (type == 127) {
            return MEDIA_ECORRUPT;
        }
        first = 0;
        pos += blen;
        if (last)
            break;
    }
    if (si->rate <= 0 || si->channels < 1 ||
        si->channels > FLAC_MAX_CH ||
        si->bps < 4 || si->bps > 32)
        return MEDIA_EUNSUPPORTED;
    return pos;
}

static int flac_partial_ok; /* MEDIA-S3 prefix mode */
static int flac_decode_native(const unsigned char *d, int len,
                              short *out, int cap,
                              int out_rate,
                              struct media_info *info)
{
    struct flac_stream si;
    struct fresamp rs;
    int pos, frames_ok = 0, truncated = 0;
    long long decoded = 0;
    crc_init();
    pos = flac_metadata(d, len, &si);
    if (pos < 0)
        return pos;
    frs_init(&rs, si.rate, out_rate, out, cap);
    while (pos < len) {
        struct flac_frame_hdr h;
        int flen, i, ch;
        double scale;
        /* trailing zero padding ends the stream */
        if (d[pos] == 0) {
            int j = pos;
            while (j < len && d[j] == 0)
                j++;
            if (j >= len)
                break;
        }
        flen = flac_frame(d, len, pos, &si, &h);
        if (flen < 0) {
            /* resync: next sync with valid header CRC */
            int j, found = -1;
            for (j = pos + 1; j + 4 <= len; j++) {
                struct flac_frame_hdr th;
                if (d[j] == 0xFF &&
                    (d[j + 1] & 0xFE) == 0xF8 &&
                    flac_frame_header(d, len, j, &si,
                                      &th) == 0) {
                    found = j;
                    break;
                }
            }
            if (found < 0) {
                truncated = 1;
                break;
            }
            pos = found;
            continue;
        }
        scale = 1.0 / (double)(1ll << (h.bps - 1));
        if (out) {
            for (i = 0; i < h.bs; i++) {
                double acc = 0;
                for (ch = 0; ch < h.channels; ch++)
                    acc += (double)flac_ch[ch][i];
                frs_feed(&rs, acc / h.channels * scale);
            }
        }
        decoded += h.bs;
        frames_ok++;
        pos += flen;
    }
    if (frames_ok == 0)
        return MEDIA_ECORRUPT;
    /* MEDIA-S3: a progressive-download prefix ends
       mid-frame by construction; partial mode returns
       the complete frames decoded so far (info still
       reports the STREAMINFO total duration) */
    if (truncated && si.total > 0 && decoded < si.total &&
        !flac_partial_ok)
        return MEDIA_ECORRUPT;
    if (truncated && si.total == 0 && decoded == 0)
        return MEDIA_ECORRUPT;
    info->fmt = MEDIA_FMT_FLAC;
    info->rate = si.rate;
    info->channels = si.channels;
    info->frames = (int)(si.total > 0 ? si.total : decoded);
    info->dur_ms = (int)((long long)info->frames * 1000 /
                         si.rate);
    return out ? rs.n : 0;
}

/* Ogg-FLAC: reassemble first logical stream, strip
   the 9-byte mapping prefix, decode as native. */
static int flac_decode_ogg(const unsigned char *d, int len,
                           short *out, int cap, int out_rate,
                           struct media_info *info)
{
    int pos = 0, n = 0, serial = -1, first_pkt = 1;
    int pkt_len = 0;    /* current packet bytes in buf */
    int pkt_start = 0;
    while (pos + 27 <= len) {
        int nseg, i, body, s;
        const unsigned char *seg;
        if (memcmp(d + pos, "OggS", 4))
            break;
        nseg = d[pos + 26];
        if (pos + 27 + nseg > len)
            break;
        seg = d + pos + 27;
        body = pos + 27 + nseg;
        s = (int)(d[pos + 14] | (d[pos + 15] << 8) |
                  (d[pos + 16] << 16) |
                  ((unsigned)d[pos + 17] << 24));
        if (serial < 0)
            serial = s;
        if (s != serial)
            break;      /* first logical stream only */
        for (i = 0; i < nseg; i++) {
            int sl = seg[i];
            if (body + sl > len)
                return MEDIA_ECORRUPT;
            if (pkt_len == 0)
                pkt_start = n;
            if (n + sl > FLAC_OGG_CAP)
                return MEDIA_EUNSUPPORTED;
            memcpy(flac_ogg_buf + n, d + body, sl);
            n += sl;
            pkt_len += sl;
            body += sl;
            if (sl < 255) {
                if (first_pkt) {
                    /* 0x7F "FLAC" ver(2) hdrs(2) then
                       native stream; drop prefix */
                    if (pkt_len < 13 ||
                        flac_ogg_buf[pkt_start] != 0x7F ||
                        memcmp(flac_ogg_buf + pkt_start + 1,
                               "FLAC", 4) ||
                        flac_ogg_buf[pkt_start + 5] != 1)
                        return MEDIA_EUNSUPPORTED;
                    memmove(flac_ogg_buf,
                            flac_ogg_buf + pkt_start + 9,
                            n - pkt_start - 9);
                    n -= 9;
                    first_pkt = 0;
                }
                pkt_len = 0;
            }
        }
        pos = body;
    }
    if (first_pkt || n == 0)
        return MEDIA_ECORRUPT;
    return flac_decode_native(flac_ogg_buf, n, out, cap,
                              out_rate, info);
}

/* whole-file entry (media_decode dispatch);
   out == NULL probes only */
int media_decode_flac(const unsigned char *data, int len,
                      short *out, int cap, int out_rate,
                      struct media_info *info)
{
    struct media_info local;
    if (!info)
        info = &local;
    if (len >= 4 && !memcmp(data, "fLaC", 4))
        return flac_decode_native(data, len, out, cap,
                                  out_rate, info);
    if (len >= 27 && !memcmp(data, "OggS", 4))
        return flac_decode_ogg(data, len, out, cap,
                               out_rate, info);
    return MEDIA_EUNKNOWN;
}

/* MEDIA-S3 prefix entry */
int media_decode_flac_partial(const unsigned char *data,
                              int len, short *out,
                              int cap, int out_rate,
                              struct media_info *info)
{
    int rc;
    flac_partial_ok = 1;
    rc = media_decode_flac(data, len, out, cap, out_rate,
                           info);
    flac_partial_ok = 0;
    return rc;
}
