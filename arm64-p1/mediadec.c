/* mediadec.c - MEDIA-S1 audio decoding (see mediadec.h).
 * Written from the MPEG-1 Layer III spec structure; the
 * constant tables come from mp3tab.h (provenance there).
 * Float code: compiled with the QuickJS group's flags,
 * never into the integer-only ui.c translation unit. */
#include "mediadec.h"
#include "mp3tab.h"
#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ---------- resampler: native mono float -> s16 ---------- */
struct resamp {
    double ratio;     /* input samples per output sample */
    double pos;       /* input index of next output start */
    double acc, wacc; /* box-average accumulator */
    long in_idx;      /* index of next input sample */
    float prev;       /* linear interp delay */
    int started;
    short *out;
    int cap, n;
};

static void rs_init(struct resamp *r, int in_rate, int out_rate,
                    short *out, int cap)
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

static void rs_emit(struct resamp *r, double v)
{
    if (r->n >= r->cap)
        return;
    if (v > 1.0) v = 1.0;
    if (v < -1.0) v = -1.0;
    r->out[r->n++] = (short)(v * 32767.0);
}

/* Feed one native-rate mono sample. */
static void rs_feed(struct resamp *r, float x)
{
    if (r->n >= r->cap)
        return;
    if (r->ratio >= 1.0) {
        /* box average over [pos, pos+ratio) */
        double s0 = (double)r->in_idx, s1 = s0 + 1.0;
        while (s0 < s1) {
            double end = r->pos + r->ratio;
            double take = (s1 < end ? s1 : end) - s0;
            if (take > 0) {
                r->acc += (double)x * take;
                r->wacc += take;
                s0 += take;
            }
            if (s0 >= end - 1e-9) {
                rs_emit(r, r->wacc > 0 ? r->acc / r->wacc : 0);
                r->acc = 0;
                r->wacc = 0;
                r->pos = end;
                if (r->n >= r->cap)
                    return;
            }
        }
        r->in_idx++;
    } else {
        /* linear interpolation; output j at input pos j*ratio */
        if (!r->started) {
            r->prev = x;
            r->started = 1;
            r->in_idx = 1;
            return;
        }
        double cur = (double)r->in_idx; /* x is sample cur */
        while (r->pos <= cur) {
            double f = r->pos - (cur - 1.0);
            if (f < 0) f = 0;
            if (f > 1) f = 1;
            rs_emit(r, (double)r->prev * (1.0 - f) +
                       (double)x * f);
            r->pos += r->ratio;
            if (r->n >= r->cap)
                return;
        }
        r->prev = x;
        r->in_idx++;
    }
}

/* ---------- WAV ---------- */
static unsigned rd16le(const unsigned char *p)
{
    return p[0] | (p[1] << 8);
}
static unsigned rd32le(const unsigned char *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8) |
           ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

struct wav_fmt {
    int format;   /* 1 PCM, 3 float, 6 alaw, 7 mulaw */
    int channels;
    int rate;
    int bits;
    int block_align;
    const unsigned char *data;
    int data_len;
};

static int wav_parse(const unsigned char *d, int len,
                     struct wav_fmt *w)
{
    int i;
    if (len < 44 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4))
        return MEDIA_EUNKNOWN;
    memset(w, 0, sizeof *w);
    i = 12;
    while (i + 8 <= len) {
        unsigned sz = rd32le(d + i + 4);
        const unsigned char *body = d + i + 8;
        int avail = len - (i + 8);
        if ((int)sz > avail)
            sz = (unsigned)avail;
        if (!memcmp(d + i, "fmt ", 4) && sz >= 16) {
            w->format = (int)rd16le(body);
            w->channels = (int)rd16le(body + 2);
            w->rate = (int)rd32le(body + 4);
            w->block_align = (int)rd16le(body + 12);
            w->bits = (int)rd16le(body + 14);
            if (w->format == 0xfffe && sz >= 40)
                w->format = (int)rd16le(body + 24);
        } else if (!memcmp(d + i, "data", 4)) {
            w->data = body;
            w->data_len = (int)sz;
        }
        if (sz == (unsigned)avail && (int)sz < (int)rd32le(d + i + 4))
            break;
        i += 8 + (int)sz + (int)(sz & 1);
    }
    if (!w->rate || !w->channels || !w->data)
        return MEDIA_ECORRUPT;
    if (w->format != 1 && w->format != 3 &&
        w->format != 6 && w->format != 7)
        return MEDIA_EUNSUPPORTED;
    if (w->format == 1 &&
        w->bits != 8 && w->bits != 16 && w->bits != 24 &&
        w->bits != 32)
        return MEDIA_EUNSUPPORTED;
    if (w->format == 3 && w->bits != 32 && w->bits != 64)
        return MEDIA_EUNSUPPORTED;
    if ((w->format == 6 || w->format == 7) && w->bits != 8)
        return MEDIA_EUNSUPPORTED;
    if (w->block_align <= 0)
        w->block_align = w->channels * ((w->bits + 7) / 8);
    return 0;
}

static float wav_sample(const struct wav_fmt *w,
                        const unsigned char *p)
{
    switch (w->format) {
    case 3:
        if (w->bits == 32) {
            unsigned u = rd32le(p);
            float f;
            memcpy(&f, &u, 4);
            return f;
        } else {
            unsigned long long u = rd32le(p) |
                ((unsigned long long)rd32le(p + 4) << 32);
            double v;
            memcpy(&v, &u, 8);
            return (float)v;
        }
    case 6: { /* A-law */
        int a = p[0] ^ 0x55;
        int v = ((a & 0x0f) << 4) + 8;
        int seg = (a >> 4) & 7;
        if (seg == 1) v += 0x100;
        else if (seg > 1) v = (v + 0x100) << (seg - 1);
        return (float)((a & 0x80) ? v : -v) / 32768.0f;
    }
    case 7: { /* mu-law */
        int a = ~p[0] & 0xff;
        int v = (((a & 0x0f) << 3) + 0x84) << ((a >> 4) & 7);
        v -= 0x84;
        return (float)((a & 0x80) ? -v : v) / 32768.0f;
    }
    default: /* PCM integer */
        switch (w->bits) {
        case 8:
            return ((int)p[0] - 128) / 128.0f;
        case 16:
            return (short)rd16le(p) / 32768.0f;
        case 24: {
            int v = p[0] | (p[1] << 8) | (p[2] << 16);
            if (v & 0x800000) v -= 0x1000000;
            return v / 8388608.0f;
        }
        default:
            return (int)rd32le(p) / 2147483648.0f;
        }
    }
}

static int wav_decode(const unsigned char *d, int len,
                      short *out, int cap, int out_rate,
                      struct media_info *info)
{
    struct wav_fmt w;
    int rc = wav_parse(d, len, &w);
    int frames, i, ch, bps;
    struct resamp rs;
    if (rc)
        return rc;
    frames = w.data_len / w.block_align;
    if (info) {
        info->fmt = MEDIA_FMT_WAV;
        info->rate = w.rate;
        info->channels = w.channels;
        info->frames = frames;
        info->dur_ms = (int)((long long)frames * 1000 / w.rate);
    }
    if (!out)
        return 0;
    bps = (w.bits + 7) / 8;
    rs_init(&rs, w.rate, out_rate, out, cap);
    for (i = 0; i < frames && rs.n < cap; i++) {
        const unsigned char *p = w.data + i * w.block_align;
        float sum = 0;
        for (ch = 0; ch < w.channels; ch++)
            sum += wav_sample(&w, p + ch * bps);
        rs_feed(&rs, sum / (float)w.channels);
    }
    return rs.n;
}

/* ---------- MP3 (MPEG-1/2/2.5 Layer III) ---------- */
static const short mp3_bitrate[15] = {
    0, 32, 40, 48, 56, 64, 80, 96,
    112, 128, 160, 192, 224, 256, 320
};
static const int mp3_rates[3] = { 44100, 48000, 32000 };
static const unsigned char mp3_slen[16][2] = {
    {0,0},{0,1},{0,2},{0,3},{3,0},{1,1},{1,2},{1,3},
    {2,1},{2,2},{2,3},{3,1},{3,2},{3,3},{4,2},{4,3}
};
static const unsigned char mp3_pretab[22] = {
    0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,2,2,3,3,3,2,0
};

struct mp3_hdr {
    int version;     /* 3 = MPEG1, 2 = MPEG2, 0 = MPEG2.5 */
    int bitrate;     /* kbit/s */
    int rate;
    int sr_idx;
    int padding;
    int channels;
    int mode;        /* 0 stereo 1 joint 2 dual 3 mono */
    int mode_ext;
    int crc;
    int frame_len;
};

/* Parse a header at d (needs 4 bytes). 0 ok, <0 not Layer III. */
static int mp3_parse_hdr(const unsigned char *d, struct mp3_hdr *h)
{
    unsigned v = ((unsigned)d[0] << 24) | ((unsigned)d[1] << 16) |
                 ((unsigned)d[2] << 8) | d[3];
    int br_idx, sr_idx;
    if ((v >> 21) != 0x7ff)
        return -1;
    h->version = (v >> 19) & 3;
    if (h->version == 1)
        return -1;
    if (((v >> 17) & 3) != 1) /* Layer III */
        return -1;
    br_idx = (v >> 12) & 15;
    sr_idx = (v >> 10) & 3;
    if (br_idx == 0 || br_idx == 15 || sr_idx == 3)
        return -1;
    h->sr_idx = sr_idx;
    h->padding = (v >> 9) & 1;
    h->mode = (v >> 6) & 3;
    h->mode_ext = (v >> 4) & 3;
    h->crc = !((v >> 16) & 1);
    h->channels = h->mode == 3 ? 1 : 2;
    if (h->version == 3) {
        h->bitrate = mp3_bitrate[br_idx];
        h->rate = mp3_rates[sr_idx];
        h->frame_len = 144 * h->bitrate * 1000 / h->rate +
                       h->padding;
    } else {
        static const short br2[15] = {
            0, 8, 16, 24, 32, 40, 48, 56,
            64, 80, 96, 112, 128, 144, 160
        };
        h->bitrate = br2[br_idx];
        h->rate = mp3_rates[sr_idx] >> (h->version == 2 ? 1 : 2);
        h->frame_len = 72 * h->bitrate * 1000 / h->rate +
                       h->padding;
    }
    if (h->frame_len < 24)
        return -1;
    return 0;
}

/* Skip ID3v2, return offset of first frame candidate. */
static int mp3_skip_id3(const unsigned char *d, int len)
{
    if (len > 10 && !memcmp(d, "ID3", 3)) {
        int sz = ((d[6] & 0x7f) << 21) | ((d[7] & 0x7f) << 14) |
                 ((d[8] & 0x7f) << 7) | (d[9] & 0x7f);
        int off = 10 + sz + ((d[5] & 0x10) ? 10 : 0);
        if (off < len)
            return off;
    }
    return 0;
}

/* Find next valid frame at or after pos; -1 none. A frame is
   trusted when the following frame syncs too (or it ends the
   buffer), which rejects false syncs inside payload. */
static int mp3_find_frame(const unsigned char *d, int len, int pos,
                          struct mp3_hdr *h)
{
    int i;
    for (i = pos; i + 4 <= len; i++) {
        if (d[i] != 0xff || (d[i + 1] & 0xe0) != 0xe0)
            continue;
        if (mp3_parse_hdr(d + i, h))
            continue;
        if (i + h->frame_len >= len)
            return i;
        {
            struct mp3_hdr h2;
            if (i + h->frame_len + 4 <= len &&
                !mp3_parse_hdr(d + i + h->frame_len, &h2) &&
                h2.version == h->version && h2.rate == h->rate)
                return i;
            /* tolerate a truncated tail frame */
            if (i + h->frame_len + 4 > len)
                return i;
        }
    }
    return -1;
}

struct bitrd {
    const unsigned char *d;
    int len;      /* bytes available */
    long bitpos;  /* absolute bit position */
};

static int br_bits(struct bitrd *b, int n)
{
    int v = 0, i;
    for (i = 0; i < n; i++) {
        long p = b->bitpos++;
        int byte = p >> 3;
        v = (v << 1) |
            (byte < b->len ? (b->d[byte] >> (7 - (p & 7))) & 1 : 0);
    }
    return v;
}

/* Huffman decode one symbol from a (len,code)-sorted table.
   Returns entry index or -1. */
static int huff_decode(struct bitrd *b, const unsigned int *codes,
                       const unsigned char *lencount, int off,
                       int count)
{
    int code = 0, len, base = 0;
    (void)count;
    for (len = 1; len <= 19; len++) {
        int cnt = lencount[len], lo, hi;
        code = (code << 1) | br_bits(b, 1);
        lo = base;
        hi = base + cnt - 1;
        while (lo <= hi) {
            int mid = (lo + hi) >> 1;
            unsigned c = codes[off + mid];
            if (c == (unsigned)code)
                return mid;
            if (c < (unsigned)code)
                lo = mid + 1;
            else
                hi = mid - 1;
        }
        base += cnt;
    }
    return -1;
}

struct gr_info {
    int part2_3_length;
    int big_values;
    int global_gain;
    int scalefac_compress;
    int block_type;      /* 0 long, 1 start, 2 short, 3 end */
    int mixed;
    int table_select[3];
    int subblock_gain[3];
    int region1start;    /* in pairs */
    int region2start;
    int preflag;
    int scalefac_scale;
    int count1table;
};

struct mp3_dec {
    /* bit reservoir */
    unsigned char res[8192];
    int res_len;
    /* synthesis state */
    float overlap[2][32][18];
    /* polyphase history: per step the two matrixing
       vectors P[j], Q[j] (see mp3_synth) */
    float pq_hist[16][2][32];
    int pq_pos;
    /* tables built at init */
    float ispow[8207];
    float gain_q[512];     /* 2^(q/4), q = idx - 384 */
    float win[4][36];      /* IMDCT windows by block type */
    float win_short[12];
    float pq_cos[32][32];  /* cos((2k+1)(j+16)pi/64) */
    float pq_sin[32][32];  /* (-1)^k sin((2k+1)(j+16)pi/64) */
    float awin[512];       /* synthesis window A[i] */
    int init_done;
};

static struct mp3_dec g_mp3; /* single-threaded guest: one
                                decoder state is enough; the
                                tables are built once */

static void mp3_init_tables(struct mp3_dec *s)
{
    int i, k;
    if (s->init_done)
        return;
    for (i = 0; i < 8207; i++)
        s->ispow[i] = (float)pow((double)i, 4.0 / 3.0); /* guest libm has no powf */
    for (i = 0; i < 512; i++)
        s->gain_q[i] = (float)exp2((double)(i - 384) * 0.25);
    /* IMDCT windows (spec sine windows) */
    for (i = 0; i < 36; i++) {
        s->win[0][i] = (float)sin(M_PI / 36.0 * (i + 0.5));
        s->win[1][i] = i < 18 ? (float)sin(M_PI / 36.0 * (i + 0.5))
                     : i < 24 ? 1.0f
                     : i < 30 ? (float)sin(M_PI / 12.0 * (29 - i + 0.5))
                     : 0.0f;
        s->win[3][i] = i < 6 ? 0.0f
                     : i < 12 ? (float)sin(M_PI / 12.0 * (i - 6 + 0.5))
                     : i < 18 ? 1.0f
                     : (float)sin(M_PI / 36.0 * (i + 0.5));
        s->win[2][i] = 0;
    }
    for (i = 0; i < 12; i++)
        s->win_short[i] = (float)sin(M_PI / 12.0 * (i + 0.5));
    for (i = 0; i < 32; i++)
        for (k = 0; k < 32; k++) {
            double th = (2 * k + 1) * (i + 16) * M_PI / 64.0;
            s->pq_cos[i][k] = (float)cos(th);
            s->pq_sin[i][k] = (float)((k & 1) ? -sin(th)
                                              : sin(th));
        }
    /* A[i] = win_base[i+1] / 65536 (mirror past the
       centre); the synthesis window in the form the
       polyphase sum below consumes it. Derived and
       verified against a reference decoder's impulse
       response (state/media-s1). */
    for (i = 0; i < 512; i++) {
        int j = i + 1;
        if (j > 256)
            j = 512 - j;
        s->awin[i] = (float)mp3_win_base[j] / 65536.0f;
    }
    s->init_done = 1;
}

static float gain_of(struct mp3_dec *s, int q)
{
    int idx = q + 384;
    if (idx < 0) idx = 0;
    if (idx > 511) idx = 511;
    return s->gain_q[idx];
}

/* scalefactors for one granule/channel; returns bits used.
   sf layout: long sfb 0..20 in sf[0..20]; short sf[sfb*3+w];
   mixed: long sfb 0..7 (MPEG-1) / 0..5 (LSF) in sf[0..],
   short sfb 3..11 in sf[sfb*3+w] (same indexing as pure
   short). LSF (MEDIA-S2): 9-bit scalefac_compress selects
   four group slens + preflag (ISO/IEC 13818-3 table,
   constants read from the mpg123 1.32.5 source package
   like mp3tab.h, layout ours): normal sfc<400 ->
   slen=[sfc/80,(sfc%80)/16,(sfc%16)/4,sfc%4] type 0;
   400<=sfc<500 -> [(sfc-400)/20,((sfc-400)%20)/4,
   (sfc-400)%4,0] type 1; sfc>=500 -> [(sfc-500)/3,
   (sfc-500)%3,0,0] type 2 with preflag=1. Intensity
   right channel uses sfc>>1 (LSB = intensity_scale):
   <180 -> [n/36,(n%36)/6,n%6,0] type 3; 180..243 ->
   [(n-180)/16,((n-180)%16)/4,(n-180)%4,0] type 4;
   >=244 -> [(n-244)/3,(n-244)%3,0,0] type 5. Group
   counts stab[block][type] below (block 0 long, 1
   short, 2 mixed); transmitted order maps onto the sf
   layout above (mixed: 6 long then 27 short). */
static int mp3_scalefactors(struct bitrd *b, struct gr_info *g,
                            int *sf, const int *scfsi,
                            const int *sf_prev, int granule,
                            int lsf, int i_stereo)
{
    long start = b->bitpos;
    int i, w;
    memset(sf, 0, 39 * sizeof(int));
    if (lsf) {
        static const unsigned char stab[3][6][4] = {
            { {6,5,5,5}, {6,5,7,3}, {11,10,0,0},
              {7,7,7,0}, {6,6,6,3}, {8,8,5,0} },
            { {9,9,9,9}, {9,9,12,6}, {18,18,0,0},
              {12,12,12,0}, {12,9,9,6}, {15,12,9,0} },
            { {6,9,9,9}, {6,9,12,6}, {15,18,0,0},
              {6,15,12,0}, {6,12,9,6}, {6,18,9,0} }
        };
        int sfc = g->scalefac_compress;
        int slen[4], type, blk, dst = 0, grp;
        g->preflag = 0;
        if (i_stereo) {
            int n = sfc >> 1;
            if (n < 180) {
                slen[0] = n / 36; slen[1] = (n % 36) / 6;
                slen[2] = n % 6; slen[3] = 0; type = 3;
            } else if (n < 244) {
                n -= 180;
                slen[0] = n / 16; slen[1] = (n % 16) / 4;
                slen[2] = n % 4; slen[3] = 0; type = 4;
            } else {
                n -= 244;
                slen[0] = n / 3; slen[1] = n % 3;
                slen[2] = 0; slen[3] = 0; type = 5;
            }
        } else if (sfc < 400) {
            slen[0] = sfc / 80; slen[1] = (sfc % 80) / 16;
            slen[2] = (sfc % 16) / 4; slen[3] = sfc % 4;
            type = 0;
        } else if (sfc < 500) {
            int n = sfc - 400;
            slen[0] = n / 20; slen[1] = (n % 20) / 4;
            slen[2] = n % 4; slen[3] = 0; type = 1;
        } else {
            int n = sfc - 500;
            slen[0] = n / 3; slen[1] = n % 3;
            slen[2] = 0; slen[3] = 0; type = 2;
            g->preflag = 1;
        }
        blk = g->block_type == 2 ? (g->mixed ? 2 : 1) : 0;
        for (grp = 0; grp < 4; grp++) {
            int cnt = stab[blk][type][grp];
            for (i = 0; i < cnt; i++, dst++) {
                /* mixed: after the 6 long sfb, short sfb
                   3..11 live at sf[9..35] */
                int at = (blk == 2 && dst >= 6) ? dst + 3
                                                : dst;
                sf[at] = slen[grp] ? br_bits(b, slen[grp])
                                   : 0;
            }
        }
        return (int)(b->bitpos - start);
    }
    {
    int slen1 = mp3_slen[g->scalefac_compress][0];
    int slen2 = mp3_slen[g->scalefac_compress][1];
    if (g->block_type == 2) {
        if (g->mixed) {
            for (i = 0; i < 8; i++)
                sf[i] = br_bits(b, slen1);
            for (i = 3; i < 12; i++)
                for (w = 0; w < 3; w++)
                    sf[i * 3 + w] = br_bits(b, i < 6 ? slen1 : slen2);
        } else {
            for (i = 0; i < 12; i++)
                for (w = 0; w < 3; w++)
                    sf[i * 3 + w] = br_bits(b, i < 6 ? slen1 : slen2);
        }
    } else {
        /* scfsi: granule 1 may reuse granule 0 bands in
           groups [0..5] [6..10] [11..15] [16..20] */
        static const unsigned char grp[4][2] = {
            {0, 6}, {6, 11}, {11, 16}, {16, 21}
        };
        for (i = 0; i < 4; i++) {
            int lo = grp[i][0], hi = grp[i][1], sl =
                lo < 11 ? slen1 : slen2;
            if (granule == 1 && scfsi && scfsi[i]) {
                int j;
                for (j = lo; j < hi; j++)
                    sf[j] = sf_prev[j];
            } else {
                int j;
                for (j = lo; j < hi; j++)
                    sf[j] = br_bits(b, sl);
            }
        }
    }
    }
    return (int)(b->bitpos - start);
}

/* Decode one granule/channel Huffman data into requantized
   xr[576] in transmitted order. sf as above. */
static void mp3_huffman(struct mp3_dec *s, struct bitrd *b,
                        struct gr_info *g, const int *sf,
                        int sr_idx, float *xr, int part2_bits)
{
    const unsigned short *lidx = mp3_sfb_long[sr_idx];
    const unsigned short *sidx = mp3_sfb_short[sr_idx];
    long budget = (long)g->part2_3_length - part2_bits;
    long start = b->bitpos;
    int pos = 0, i;
    int bv = g->big_values;
    if (bv > 288) bv = 288;
    for (i = 0; i < 576; i++)
        xr[i] = 0;

    /* per-position gain, computed on the fly by band walk */
    for (i = 0; i < bv; i++) {
        int region = i < g->region1start ? 0
                   : i < g->region2start ? 1 : 2;
        int t = g->table_select[region];
        int linbits = mp3_huff_meta[t][0];
        int off = mp3_huff_meta[t][1];
        int cnt = mp3_huff_meta[t][2];
        int x = 0, y = 0, k;
        if (cnt > 0 && b->bitpos - start < budget) {
            int e = huff_decode(b, mp3_huff_code,
                                mp3_huff_len_count[t], off, cnt);
            if (e >= 0) {
                int xy = mp3_huff_xy[off + e];
                x = xy >> 4;
                y = xy & 15;
            }
        }
        for (k = 0; k < 2; k++, pos++) {
            int v = k ? y : x;
            int sfb, win = -1, gain_q;
            if (g->block_type == 2 && !(g->mixed && pos < 36)) {
                sfb = 0;
                while (sfb < 12 && pos >= sidx[sfb + 1])
                    sfb++;
                {
                    int width = (sidx[sfb + 1] - sidx[sfb]) / 3;
                    win = width ? (pos - sidx[sfb]) / width : 0;
                }
                gain_q = g->global_gain - 210 -
                         8 * g->subblock_gain[win] -
                         (g->scalefac_scale ? 4 : 2) *
                             sf[sfb * 3 + win];
            } else {
                sfb = 0;
                while (sfb < 21 && pos >= lidx[sfb + 1])
                    sfb++;
                gain_q = g->global_gain - 210 -
                         (g->scalefac_scale ? 4 : 2) *
                             (sf[sfb] + (g->preflag ?
                                         mp3_pretab[sfb] : 0));
            }
            if (v == 15 && linbits)
                v += br_bits(b, linbits);
            if (v) {
                float val = s->ispow[v > 8206 ? 8206 : v] *
                            gain_of(s, gain_q);
                if (br_bits(b, 1))
                    val = -val;
                xr[pos] = val;
            }
        }
    }
    /* count1 region: quads of +/-1/0 until budget spent */
    {
        int t = g->count1table;
        int off = mp3_quad_meta[t][0];
        int cnt = mp3_quad_meta[t][1];
        while (pos + 4 <= 576 && b->bitpos - start < budget) {
            long save = b->bitpos;
            int e = huff_decode(b, mp3_quad_code,
                                mp3_quad_len_count[t], off, cnt);
            int nib, k;
            if (e < 0 || b->bitpos - start > budget) {
                b->bitpos = save;
                break;
            }
            nib = mp3_quad_val[off + e];
            for (k = 0; k < 4; k++, pos++) {
                int sfb, win = -1, gain_q;
                if (g->block_type == 2 &&
                    !(g->mixed && pos < 36)) {
                    sfb = 0;
                    while (sfb < 12 && pos >= sidx[sfb + 1])
                        sfb++;
                    {
                        int width =
                            (sidx[sfb + 1] - sidx[sfb]) / 3;
                        win = width ?
                            (pos - sidx[sfb]) / width : 0;
                    }
                    gain_q = g->global_gain - 210 -
                             8 * g->subblock_gain[win] -
                             (g->scalefac_scale ? 4 : 2) *
                                 sf[sfb * 3 + win];
                } else {
                    sfb = 0;
                    while (sfb < 21 && pos >= lidx[sfb + 1])
                        sfb++;
                    gain_q = g->global_gain - 210 -
                             (g->scalefac_scale ? 4 : 2) *
                                 (sf[sfb] + (g->preflag ?
                                             mp3_pretab[sfb] : 0));
                }
                if (nib & (0x8 >> k)) {
                    float val = gain_of(s, gain_q);
                    if (br_bits(b, 1))
                        val = -val;
                    xr[pos] = val;
                }
            }
        }
    }
    /* skip any padding to the granule boundary */
    if (b->bitpos - start < budget)
        b->bitpos = start + budget;
}

/* Reorder short/mixed granule from transmitted order to
   subband-major xr[sb*18 + w*6 + line]. Long: identity. */
static void mp3_reorder(struct gr_info *g, int sr_idx, float *xr)
{
    float tmp[576];
    const unsigned short *sidx = mp3_sfb_short[sr_idx];
    int pos;
    if (g->block_type != 2)
        return;
    memcpy(tmp, xr, sizeof tmp);
    for (pos = 0; pos < 576; pos++) {
        int sfb, width, o, win, line, f, sb, ll;
        if (g->mixed && pos < 36)
            continue; /* already subband-major */
        sfb = 0;
        while (sfb < 12 && pos >= sidx[sfb + 1])
            sfb++;
        if (sfb > 11) {
            xr[pos] = 0;
            continue;
        }
        width = (sidx[sfb + 1] - sidx[sfb]) / 3;
        o = pos - sidx[sfb];
        win = width ? o / width : 0;
        line = width ? o % width : 0;
        f = sidx[sfb] / 3 + line;      /* per-window freq idx */
        sb = f / 6;
        ll = f % 6;
        xr[sb * 18 + win * 6 + ll] = tmp[pos];
    }
}

/* Joint stereo in the frequency domain (transmitted order,
   before reorder). xr[0]=left/mid, xr[1]=right/side.
   MPEG-1 intensity: position 0..6 (7 = illegal, keep
   discrete), L/R = tan(pos*pi/12) split. LSF intensity
   (MEDIA-S2): position 0..30 (31 = illegal), power law
   with base 2^(-0.25*(intensity_scale+1)) where
   intensity_scale is the LSB of the right channel's
   scalefac_compress: odd pos scales left by
   base^((pos+1)/2), even pos scales right by
   base^(pos/2) (ISO/IEC 13818-3; constants as read from
   mpg123 1.32.5, layout ours). MS adds sqrt(2) to both. */
static void mp3_joint(struct gr_info *g0, struct gr_info *g1,
                      const int *sf1, int sr_idx, int ms, int is,
                      float *xr0, float *xr1, int lsf)
{
    const unsigned short *lidx = mp3_sfb_long[sr_idx];
    const unsigned short *sidx = mp3_sfb_short[sr_idx];
    int pos, illegal = lsf ? 31 : 7;
    for (pos = 0; pos < 576; pos++) {
        int intensity = 0, is_pos = illegal;
        if (is) {
            if (g0->block_type == 2 &&
                !(g0->mixed && pos < 36)) {
                int sfb = 0, width, win;
                while (sfb < 12 && pos >= sidx[sfb + 1])
                    sfb++;
                if (sfb <= 11) {
                    width = (sidx[sfb + 1] - sidx[sfb]) / 3;
                    win = width ? (pos - sidx[sfb]) / width : 0;
                    is_pos = sf1[sfb * 3 + win];
                    intensity = is_pos != illegal;
                }
            } else {
                int sfb = 0;
                while (sfb < 21 && pos >= lidx[sfb + 1])
                    sfb++;
                is_pos = sf1[sfb];
                intensity = is_pos != illegal;
            }
        }
        if (intensity && lsf) {
            double base = exp2(-0.25 *
                ((g1->scalefac_compress & 1) + 1));
            double fl = 1.0, fr = 1.0, v = xr0[pos];
            if (is_pos & 1)
                fl = pow(base, (is_pos + 1) / 2);
            else if (is_pos)
                fr = pow(base, is_pos / 2);
            if (ms) {
                fl *= 1.41421356;
                fr *= 1.41421356;
            }
            xr0[pos] = (float)(v * fl);
            xr1[pos] = (float)(v * fr);
        } else if (intensity) {
            double ratio = tan(is_pos * M_PI / 12.0);
            float v = xr0[pos];
            xr0[pos] = (float)(v / (1.0 + ratio));
            xr1[pos] = (float)(v * ratio / (1.0 + ratio));
        } else if (ms) {
            float m = xr0[pos], sd = xr1[pos];
            xr0[pos] = (m + sd) * 0.70710678f;
            xr1[pos] = (m - sd) * 0.70710678f;
        }
    }
}

static void mp3_antialias(struct gr_info *g, float *xr)
{
    int sb, i, n;
    if (g->block_type == 2 && !g->mixed)
        return;
    n = g->mixed ? 1 : 31;
    for (sb = 0; sb < n; sb++) {
        for (i = 0; i < 8; i++) {
            float a = xr[sb * 18 + 17 - i];
            float b = xr[(sb + 1) * 18 + i];
            xr[sb * 18 + 17 - i] =
                a * mp3_aa_cs[i] - b * mp3_aa_ca[i];
            xr[(sb + 1) * 18 + i] =
                b * mp3_aa_cs[i] + a * mp3_aa_ca[i];
        }
    }
}

/* IMDCT one granule/channel: xr subband-major in, 18x32
   subband time samples out (out[sb][t]), overlap-add state
   in s->overlap[ch]. Frequency inversion applied here. */
static void mp3_imdct(struct mp3_dec *s, struct gr_info *g,
                      const float *xr, int ch, float out[32][18])
{
    int sb, i, k, w;
    for (sb = 0; sb < 32; sb++) {
        float tmp[36];
        if (g->block_type == 2 && !(g->mixed && sb < 2)) {
            for (i = 0; i < 36; i++)
                tmp[i] = 0;
            for (w = 0; w < 3; w++) {
                float acc[12];
                for (i = 0; i < 12; i++) {
                    float sum = 0;
                    for (k = 0; k < 6; k++)
                        sum += xr[sb * 18 + w * 6 + k] *
                            (float)cos(M_PI / 24.0 *
                                       (2 * i + 7) *
                                       (2 * k + 1));
                    acc[i] = sum * s->win_short[i];
                }
                for (i = 0; i < 12; i++)
                    tmp[6 + w * 6 + i] += acc[i];
            }
        } else {
            const float *win = s->win[g->block_type];
            for (i = 0; i < 36; i++) {
                float sum = 0;
                for (k = 0; k < 18; k++)
                    sum += xr[sb * 18 + k] *
                        (float)cos(M_PI / 72.0 *
                                   (2 * i + 19) *
                                   (2 * k + 1));
                tmp[i] = sum * win[i];
            }
        }
        for (i = 0; i < 18; i++) {
            float v = tmp[i] + s->overlap[ch][sb][i];
            s->overlap[ch][sb][i] = tmp[i + 18];
            if ((sb & 1) && (i & 1))
                v = -v;
            out[sb][i] = v;
        }
    }
}

/* Polyphase synthesis. The synthesis filterbank in
   direct form: an impulse in subband k at step m
   contributes A[n-32m-1] * cos((2k+1)(n-32m+16)pi/64)
   to output sample n (A = awin, 512 taps). Writing
   n = 32M+j and t = M-m, the cosine splits as
   cos(theta + (2k+1)t*pi/2) with
   theta = (2k+1)(j+16)pi/64, which cycles through
   cos, -(-1)^k sin, -cos, (-1)^k sin as t mod 4.
   So each step's subband vector is matrixed once into
   P[j] = sum_k S_k cos(theta) and
   Q[j] = sum_k S_k (-1)^k sin(theta), kept in a
   16-step history, and the output is the windowed
   sum over t. Host-verified against ffmpeg (corr
   1.000000 on the fixture set, state/media-s1). */
static void mp3_synth(struct mp3_dec *s, float sub[32][18],
                      struct resamp *rs)
{
    int t, j, k, age;
    for (t = 0; t < 18; t++) {
        float *P = s->pq_hist[s->pq_pos][0];
        float *Q = s->pq_hist[s->pq_pos][1];
        float out[32];
        for (j = 0; j < 32; j++) {
            float p = 0, q = 0;
            for (k = 0; k < 32; k++) {
                p += s->pq_cos[j][k] * sub[k][t];
                q += s->pq_sin[j][k] * sub[k][t];
            }
            P[j] = p;
            Q[j] = q;
            out[j] = 0;
        }
        for (age = 0; age < 16; age++) {
            const float *src =
                s->pq_hist[(s->pq_pos - age) & 15]
                          [(age & 1) ? 1 : 0];
            /* age mod 4: 0 -> +P, 1 -> -Q, 2 -> -P, 3 -> +Q */
            float sign = (age & 3) == 1 || (age & 3) == 2
                             ? -1.0f : 1.0f;
            for (j = 0; j < 32; j++) {
                int ai = 32 * age + j - 1;
                if (ai >= 0)
                    out[j] += sign * s->awin[ai] * src[j];
            }
        }
        s->pq_pos = (s->pq_pos + 1) & 15;
        for (j = 0; j < 32; j++)
            rs_feed(rs, out[j]);
    }
}

static int mp3_probe(const unsigned char *d, int len,
                     struct media_info *info, int *first_off)
{
    struct mp3_hdr h;
    int pos = mp3_skip_id3(d, len);
    int first = mp3_find_frame(d, len, pos, &h);
    long frames = 0, samples = 0;
    int rate = 0, channels = 0, version = -1;
    if (first < 0)
        return MEDIA_EUNKNOWN;
    pos = first;
    while (pos + 4 <= len) {
        if (mp3_parse_hdr(d + pos, &h)) {
            int nxt = mp3_find_frame(d, len, pos + 1, &h);
            if (nxt < 0)
                break;
            pos = nxt;
            continue;
        }
        if (version < 0) {
            version = h.version;
            rate = h.rate;
            channels = h.channels;
        }
        frames++;
        samples += h.version == 3 ? 1152 : 576;
        pos += h.frame_len;
    }
    if (!frames)
        return MEDIA_ECORRUPT;
    if (info) {
        info->fmt = MEDIA_FMT_MP3;
        info->rate = rate;
        info->channels = channels;
        info->frames = (int)samples;
        info->dur_ms = (int)(samples * 1000 / rate);
    }
    if (first_off)
        *first_off = first;
    return 0;
}

static int mp3_decode(const unsigned char *d, int len,
                      short *out, int cap, int out_rate,
                      struct media_info *info)
{
    struct mp3_dec *s = &g_mp3;
    struct mp3_hdr h;
    struct resamp rs;
    int pos, first;
    int rc = mp3_probe(d, len, info, &first);
    if (rc)
        return rc;
    mp3_init_tables(s);
    memset(s->overlap, 0, sizeof s->overlap);
    memset(s->pq_hist, 0, sizeof s->pq_hist);
    s->pq_pos = 0;
    s->res_len = 0;
    rs_init(&rs, info->rate, out_rate, out, cap);
    pos = first;
    while (pos + 4 <= len && rs.n < cap) {
        int side_len, main_off, main_len, gr, ch;
        int main_data_begin, scfsi[2][4];
        int lsf, granules, sfb_idx;
        struct gr_info gi[2][2];
        struct bitrd sb;
        if (mp3_parse_hdr(d + pos, &h)) {
            int nxt = mp3_find_frame(d, len, pos + 1, &h);
            if (nxt < 0)
                break;
            pos = nxt;
            s->res_len = 0; /* reservoir invalid after gap */
            continue;
        }
        if (pos + h.frame_len > len)
            break; /* truncated tail frame: stop cleanly */
        lsf = h.version != 3;
        granules = lsf ? 1 : 2;
        sfb_idx = h.sr_idx + (h.version == 3 ? 0
                              : h.version == 2 ? 3 : 6);
        side_len = h.channels == 1 ? (lsf ? 9 : 17)
                                   : (lsf ? 17 : 32);
        main_off = pos + 4 + (h.crc ? 2 : 0) + side_len;
        main_len = h.frame_len - 4 - (h.crc ? 2 : 0) - side_len;
        if (main_len < 0)
            break;
        /* side info */
        sb.d = d + pos + 4 + (h.crc ? 2 : 0);
        sb.len = side_len;
        sb.bitpos = 0;
        main_data_begin = br_bits(&sb, lsf ? 8 : 9);
        br_bits(&sb, h.channels == 1 ? (lsf ? 1 : 5)
                                     : (lsf ? 2 : 3));
        if (!lsf)
            for (ch = 0; ch < h.channels; ch++)
                for (gr = 0; gr < 4; gr++)
                    scfsi[ch][gr] = br_bits(&sb, 1);
        for (gr = 0; gr < granules; gr++) {
            for (ch = 0; ch < h.channels; ch++) {
                struct gr_info *g = &gi[gr][ch];
                int i;
                g->part2_3_length = br_bits(&sb, 12);
                g->big_values = br_bits(&sb, 9);
                g->global_gain = br_bits(&sb, 8);
                g->scalefac_compress = br_bits(&sb,
                                               lsf ? 9 : 4);
                if (br_bits(&sb, 1)) {
                    g->block_type = br_bits(&sb, 2);
                    g->mixed = br_bits(&sb, 1);
                    g->table_select[0] = br_bits(&sb, 5);
                    g->table_select[1] = br_bits(&sb, 5);
                    g->table_select[2] = 0;
                    for (i = 0; i < 3; i++)
                        g->subblock_gain[i] = br_bits(&sb, 3);
                    if (!lsf || g->block_type == 2) {
                        if (h.version == 0) {
                            /* MPEG-2.5: region0 count
                               5 (pure short) or 7 */
                            int r0c = g->mixed ? 7 : 5;
                            g->region1start =
                                mp3_sfb_long[sfb_idx]
                                            [r0c + 1] / 2;
                        } else
                            g->region1start = 36 / 2;
                    } else
                        /* MPEG-2 start/end blocks */
                        g->region1start = 54 / 2;
                    g->region2start = 576 / 2;
                } else {
                    int r0c, r1c;
                    g->block_type = 0;
                    g->mixed = 0;
                    for (i = 0; i < 3; i++)
                        g->table_select[i] = br_bits(&sb, 5);
                    r0c = br_bits(&sb, 4);
                    r1c = br_bits(&sb, 3);
                    g->region1start =
                        mp3_sfb_long[sfb_idx][r0c + 1] / 2;
                    g->region2start = r0c + r1c + 2 > 22 ? 288
                        : mp3_sfb_long[sfb_idx][r0c + r1c + 2] / 2;
                }
                /* LSF has no preflag bit: it comes from
                   scalefac_compress in mp3_scalefactors */
                g->preflag = lsf ? 0 : br_bits(&sb, 1);
                g->scalefac_scale = br_bits(&sb, 1);
                g->count1table = br_bits(&sb, 1);
            }
        }
        /* reservoir: append this frame's main data; granule
           data starts main_data_begin bytes before it */
        {
            int start_byte;
            struct bitrd mb;
            int sf[2][2][39];
            if (s->res_len + main_len > (int)sizeof s->res) {
                int drop = s->res_len + main_len -
                           (int)sizeof s->res;
                memmove(s->res, s->res + drop, s->res_len - drop);
                s->res_len -= drop;
            }
            start_byte = s->res_len - main_data_begin;
            memcpy(s->res + s->res_len, d + main_off, main_len);
            s->res_len += main_len;
            if (start_byte < 0)
                start_byte = 0; /* missing reservoir: decode
                                   what we have (first frame
                                   of a stream can do this) */
            mb.d = s->res;
            mb.len = s->res_len;
            mb.bitpos = (long)start_byte * 8;
            for (gr = 0; gr < granules; gr++) {
                static float xr[2][576];
                static float sub[2][32][18];
                int part2[2];
                for (ch = 0; ch < h.channels; ch++) {
                    part2[ch] = mp3_scalefactors(
                        &mb, &gi[gr][ch], sf[gr][ch],
                        scfsi[ch], sf[0][ch], gr, lsf,
                        ch == 1 && h.mode == 1 &&
                            (h.mode_ext & 1));
                    mp3_huffman(s, &mb, &gi[gr][ch], sf[gr][ch],
                                sfb_idx, xr[ch], part2[ch]);
                }
                if (h.channels == 2 && h.mode == 1) {
                    int ms = (h.mode_ext & 2) != 0;
                    int is = (h.mode_ext & 1) != 0;
                    if (ms || is)
                        mp3_joint(&gi[gr][0], &gi[gr][1],
                                  sf[gr][1], sfb_idx, ms, is,
                                  xr[0], xr[1], lsf);
                }
                for (ch = 0; ch < h.channels; ch++) {
                    mp3_reorder(&gi[gr][ch], sfb_idx, xr[ch]);
                    mp3_antialias(&gi[gr][ch], xr[ch]);
                    mp3_imdct(s, &gi[gr][ch], xr[ch], ch,
                              sub[ch]);
                }
                if (h.channels == 2) {
                    int a, b2;
                    for (a = 0; a < 32; a++)
                        for (b2 = 0; b2 < 18; b2++)
                            sub[0][a][b2] =
                                (sub[0][a][b2] + sub[1][a][b2]) *
                                0.5f;
                }
                mp3_synth(s, sub[0], &rs);
            }
            /* keep only the tail the next frame may reach
               back into (main_data_begin <= 511) */
            if (s->res_len > 1024) {
                memmove(s->res, s->res + s->res_len - 1024, 1024);
                s->res_len = 1024;
            }
        }
        pos += h.frame_len;
    }
    return rs.n;
}

/* ---------- dispatch ---------- */
static int media_sniff(const unsigned char *d, int len)
{
    if (len >= 12 && !memcmp(d, "RIFF", 4) &&
        !memcmp(d + 8, "WAVE", 4))
        return MEDIA_FMT_WAV;
    /* container magics before the MP3 frame scan:
       a Vorbis setup header can contain a false MP3
       sync (VORBIS-S1 5.1 fixture) */
    if (len >= 27 && !memcmp(d, "OggS", 4)) {
        /* first packet starts after the page header +
           segment table; sniff its codec magic */
        int start = 27 + d[26];
        if (start + 8 <= len &&
            !memcmp(d + start, "OpusHead", 8))
            return MEDIA_FMT_OPUS;
        if (start + 7 <= len && d[start] == 1 &&
            !memcmp(d + start + 1, "vorbis", 6))
            return MEDIA_FMT_VORBIS;
        if (start + 5 <= len && d[start] == 0x7F &&
            !memcmp(d + start + 1, "FLAC", 4))
            return MEDIA_FMT_FLAC;
        return MEDIA_EUNSUPPORTED; /* other Ogg codec */
    }
    if (len >= 4 && !memcmp(d, "fLaC", 4))
        return MEDIA_FMT_FLAC;
    /* AAC-LC: ADTS sync (layer bits 00) or an
       MP4/M4A ftyp box (AAC-S1) */
    if (len >= 3 && d[0] == 0xFF && (d[1] & 0xF6) == 0xF0)
        return MEDIA_FMT_AAC;
    if (len >= 12 && !memcmp(d + 4, "ftyp", 4))
        return MEDIA_FMT_AAC;
    if (len >= 3 && !memcmp(d, "ID3", 3))
        return MEDIA_FMT_MP3;
    {
        struct mp3_hdr h;
        if (mp3_find_frame(d, len, 0, &h) >= 0)
            return MEDIA_FMT_MP3;
    }
    return 0;
}

int media_probe(const unsigned char *data, int len,
                struct media_info *info)
{
    int f = media_sniff(data, len);
    if (f == MEDIA_FMT_WAV) {
        int rc = wav_decode(data, len, 0, 0, 8000, info);
        return rc < 0 ? rc : 0;
    }
    if (f == MEDIA_FMT_MP3)
        return mp3_probe(data, len, info, 0);
    if (f == MEDIA_FMT_OPUS)
        return media_decode_opus_ogg(data, len, 0, 0,
                                     8000, info);
    if (f == MEDIA_FMT_VORBIS)
        return media_decode_vorbis_ogg(data, len, 0, 0,
                                       8000, info);
    if (f == MEDIA_FMT_FLAC)
        return media_decode_flac(data, len, 0, 0,
                                 8000, info);
    if (f == MEDIA_FMT_AAC)
        return media_decode_aac(data, len, 0, 0,
                                8000, info);
    if (f < 0)
        return f;
    return MEDIA_EUNKNOWN;
}

int media_decode(const unsigned char *data, int len,
                 short *out, int cap, int out_rate,
                 struct media_info *info)
{
    int f = media_sniff(data, len);
    struct media_info local;
    if (!info)
        info = &local;
    if (f == MEDIA_FMT_WAV)
        return wav_decode(data, len, out, cap, out_rate, info);
    if (f == MEDIA_FMT_MP3)
        return mp3_decode(data, len, out, cap, out_rate, info);
    if (f == MEDIA_FMT_OPUS)
        return media_decode_opus_ogg(data, len, out, cap,
                                     out_rate, info);
    if (f == MEDIA_FMT_VORBIS)
        return media_decode_vorbis_ogg(data, len, out,
                                       cap, out_rate,
                                       info);
    if (f == MEDIA_FMT_FLAC)
        return media_decode_flac(data, len, out, cap,
                                 out_rate, info);
    if (f == MEDIA_FMT_AAC)
        return media_decode_aac(data, len, out, cap,
                                out_rate, info);
    if (f < 0)
        return f;
    return MEDIA_EUNKNOWN;
}

/* MEDIA-S3 prefix decode (see mediadec.h) */
int media_decode_partial(const unsigned char *data,
                         int len, short *out, int cap,
                         int out_rate,
                         struct media_info *info)
{
    int f = media_sniff(data, len);
    struct media_info local;
    if (!info)
        info = &local;
    if (f == MEDIA_FMT_FLAC)
        return media_decode_flac_partial(data, len, out,
                                         cap, out_rate,
                                         info);
    if (f == MEDIA_FMT_AAC)
        return media_decode_aac_partial(data, len, out,
                                        cap, out_rate,
                                        info);
    return media_decode(data, len, out, cap, out_rate,
                        info);
}
