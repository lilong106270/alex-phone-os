/* aacdec.c - AAC-S1 AAC-LC decoder.
 *
 * MPEG-4 / MPEG-2 AAC Low Complexity full decode:
 * ADTS and MP4/M4A (esds AudioSpecificConfig + sample
 * table) containers, SCE/CPE/LFE elements, PCE channel
 * configuration, section/scalefactor/spectral Huffman
 * data (codebooks 1..11 incl. escape), inverse
 * quantisation, pulse data, M/S and intensity stereo
 * (both intensity codebooks), perceptual noise
 * substitution, temporal noise shaping, sine/KBD
 * windows (long/start/short/stop sequences, shape
 * transitions), FFT IMDCT with overlap-add.
 *
 * Stated refusals (MEDIA_EUNSUPPORTED, never silently
 * misdecoded): Main/SSR/LTP profiles, HE-AAC SBR/PS
 * (explicit signalling in ASC; implicit SBR in ADTS
 * decodes the LC core only, as LC-only decoders do),
 * coupling channel elements, 960-sample frames,
 * LATM/LOAS, DRM. Sample rates 7350..96000, channels
 * 1..8 downmixed by averaging (mediadec convention).
 * ADTS CRC is skipped, not verified. MP4 edit lists
 * and iTunSMPB priming trim are not applied (duration
 * from the sample table; encoder delay samples are
 * emitted). No malloc: static pools, one instance.
 *
 * Spec constant tables live in aactab.h (provenance
 * there). Float TU, JS-group flags like mediadec.c;
 * ui.c stays integer-only and calls via mediadec.h.
 * Output mono s16 at the requested rate, resampled
 * with the mediadec convention (box-average decimation
 * / linear interpolation, x32767 truncating emit). */
#include "mediadec.h"
#include "aactab.h"
#include <math.h>
#include <string.h>
#ifdef AAC_DEBUG
#include <stdio.h>
#define DBG(...) fprintf(stderr, __VA_ARGS__)
#else
#define DBG(...)
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define AAC_MAX_CH 8
#define AAC_MAX_SFB 51

static const int aac_rates[13] = {
    96000, 88200, 64000, 48000, 44100, 32000, 24000,
    22050, 16000, 12000, 11025, 8000, 7350
};

/* ---------- mono resampler (mediadec convention) --- */
struct aresamp {
    double ratio, pos, acc, wacc;
    long in_idx;
    float prev;
    int started;
    short *out;
    int cap, n;
};
static void ars_init(struct aresamp *r, int in_rate,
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
static void ars_emit(struct aresamp *r, double v)
{
    if (r->n >= r->cap)
        return;
    if (v > 1.0) v = 1.0;
    if (v < -1.0) v = -1.0;
    r->out[r->n++] = (short)(v * 32767.0);
}
static void ars_feed(struct aresamp *r, float x)
{
    if (r->n >= r->cap)
        return;
    if (r->ratio >= 1.0) {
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
                ars_emit(r, r->wacc > 0 ?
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
                ars_emit(r, (double)r->prev * (1.0 - f) +
                         (double)x * f);
                r->pos += r->ratio;
                if (r->n >= r->cap)
                    return;
            }
        }
        r->prev = x;
        r->in_idx++;
    }
}

/* ---------- bit reader ---------- */
struct bits {
    const unsigned char *d;
    int len;      /* bytes */
    int pos;      /* bit position */
    int over;     /* overrun flag */
};
static unsigned getbits(struct bits *b, int n)
{
    unsigned v = 0;
    int i;
    for (i = 0; i < n; i++) {
        int byte = b->pos >> 3;
        v <<= 1;
        if (byte < b->len)
            v |= (b->d[byte] >> (7 - (b->pos & 7))) & 1;
        else
            b->over = 1;
        b->pos++;
    }
    return v;
}
static int getbit(struct bits *b)
{
    return (int)getbits(b, 1);
}
static void byte_align(struct bits *b)
{
    b->pos = (b->pos + 7) & ~7;
}

/* ---------- Huffman trees from aactab planes ------- */
/* Node pools: child[2] index or -1; leaf value >= 0
   in val[] when child[0] == -2. */
#define HUFF_MAX_NODES 600
struct huff {
    short child[HUFF_MAX_NODES][2];
    short val[HUFF_MAX_NODES];
    int nnodes;
};
static struct huff g_huff_sf;
static struct huff g_huff_spec[11];
static int g_huff_ready;

static void huff_build(struct huff *h, const unsigned int *codes,
                       const unsigned char *lens, int n)
{
    int i, j;
    h->nnodes = 1;
    h->child[0][0] = h->child[0][1] = -1;
    h->val[0] = -1;
    for (i = 0; i < n; i++) {
        int node = 0;
        for (j = lens[i] - 1; j >= 0; j--) {
            int bit = (codes[i] >> j) & 1;
            if (h->child[node][bit] < 0) {
                int nn = h->nnodes++;
                h->child[nn][0] = h->child[nn][1] = -1;
                h->val[nn] = -1;
                h->child[node][bit] = (short)nn;
            }
            node = h->child[node][bit];
        }
        h->val[node] = (short)i;
    }
}
static int huff_decode(struct bits *b, const struct huff *h)
{
    int node = 0, guard = 0;
    while (h->val[node] < 0) {
        int bit = getbit(b);
        node = h->child[node][bit];
        if (node < 0 || ++guard > 24) {
            b->over = 1;
            return 0;
        }
    }
    return h->val[node];
}

/* ---------- windows + IMDCT ---------- */
static float g_win_sine_long[2048], g_win_kbd_long[2048];
static float g_win_sine_short[256], g_win_kbd_short[256];
static float g_iq[8192];       /* |q|^(4/3) */
static float g_sf_gain[256];   /* 2^((sf-100)/4) */
static int g_tab_ready;

static double bessel_i0(double x)
{
    double sum = 1.0, term = 1.0;
    int k;
    for (k = 1; k < 40; k++) {
        term *= (x * x / 4.0) / ((double)k * k);
        sum += term;
        if (term < 1e-15 * sum)
            break;
    }
    return sum;
}
/* KBD window, length 2n, shape alpha (spec form):
   f(i) = I0(pi*alpha*sqrt(1-((i-n/2)/(n/2))^2)) /
          I0(pi*alpha), i = 0..n
   w(i) = sqrt(sum_{j<=i} f(j) / sum f) for i < n,
   mirrored for the right half. */
static void kbd_window(float *w, int n, double alpha)
{
    double f[1025], total = 0, acc = 0;
    int i;
    for (i = 0; i <= n; i++) {
        double t = ((double)i - n / 2.0) / (n / 2.0);
        double s = 1.0 - t * t;
        f[i] = bessel_i0(M_PI * alpha *
                         sqrt(s > 0 ? s : 0)) /
               bessel_i0(M_PI * alpha);
        total += f[i];
    }
    for (i = 0; i < n; i++) {
        acc += f[i];
        w[i] = (float)sqrt(acc / total);
        w[2 * n - 1 - i] = w[i];
    }
}
static void sine_window(float *w, int n)
{
    int i;
    for (i = 0; i < 2 * n; i++)
        w[i] = (float)sin(M_PI / (2.0 * n) * (i + 0.5));
}
static void aac_tables_init(void)
{
    int i, cb;
    if (g_tab_ready)
        return;
    g_tab_ready = 1;
    sine_window(g_win_sine_long, 1024);
    sine_window(g_win_sine_short, 128);
    kbd_window(g_win_kbd_long, 1024, 4.0);
    kbd_window(g_win_kbd_short, 128, 6.0);
    for (i = 0; i < 8192; i++)
        g_iq[i] = (float)pow((double)i, 4.0 / 3.0);
    for (i = 0; i < 256; i++)
        g_sf_gain[i] = (float)pow(2.0, (i - 100) / 4.0);
    if (!g_huff_ready) {
        unsigned int codes[289];
        g_huff_ready = 1;
        huff_build(&g_huff_sf, aac_sf_code, aac_sf_bits, 121);
        for (cb = 0; cb < 11; cb++) {
            for (i = 0; i < 289; i++)
                codes[i] = aac_spec_code[cb][i];
            huff_build(&g_huff_spec[cb], codes,
                       aac_spec_bits[cb],
                       aac_spec_sizes[cb]);
        }
    }
}

/* FFT IMDCT: in[0..n-1] spectrum -> out[0..2n-1],
   out[i] = (2/n) * sum_k in[k] *
     cos(pi/(4n) * (2i+1+n/2) * (2k+1)).
   Computed as a Vorbis-form IMDCT (phase offset
   (n+1)/2) rotated by n/4 with the sign flip the
   2n-periodicity implies. */
static double g_fft_re[2048], g_fft_im[2048];
static void aac_imdct(const float *in, int n, float *out)
{
    int m = 2 * n, i, j, len;
    static float tmp[2048];
    for (i = 0; i < m; i++) {
        if (i < n) {
            double ph = M_PI * (n + 1) * (2 * i + 1) /
                        (4.0 * n);
            g_fft_re[i] = in[i] * cos(ph);
            g_fft_im[i] = in[i] * sin(ph);
        } else {
            g_fft_re[i] = 0;
            g_fft_im[i] = 0;
        }
    }
    for (i = 1, j = 0; i < m; i++) {
        int bit = m >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j) {
            double t;
            t = g_fft_re[i]; g_fft_re[i] = g_fft_re[j];
            g_fft_re[j] = t;
            t = g_fft_im[i]; g_fft_im[i] = g_fft_im[j];
            g_fft_im[j] = t;
        }
    }
    for (len = 2; len <= m; len <<= 1) {
        double ang = 2.0 * M_PI / len;
        double wr = cos(ang), wi = sin(ang);
        int half = len / 2, base;
        for (base = 0; base < m; base += len) {
            double cwr = 1.0, cwi = 0.0;
            for (i = 0; i < half; i++) {
                int u = base + i, w = u + half;
                double vr = g_fft_re[w] * cwr -
                            g_fft_im[w] * cwi;
                double vi = g_fft_re[w] * cwi +
                            g_fft_im[w] * cwr;
                double t;
                g_fft_re[w] = g_fft_re[u] - vr;
                g_fft_im[w] = g_fft_im[u] - vi;
                g_fft_re[u] += vr;
                g_fft_im[u] += vi;
                t = cwr * wr - cwi * wi;
                cwi = cwr * wi + cwi * wr;
                cwr = t;
            }
        }
    }
    for (i = 0; i < m; i++) {
        double ph = M_PI * i / m;
        tmp[i] = (float)(g_fft_re[i] * cos(ph) -
                         g_fft_im[i] * sin(ph));
    }
    /* Scale 1/n (spec IMDCT 2/N with N=2n) and
       1/32768 into float PCM units; no output
       rotation - the phase terms above already
       place the window (oracle-verified: corr
       0.99999998 at lag 0 vs ffmpeg, amp 0.99984;
       an n/4 rotation was tried and refuted). */
    {
        double scale = 1.0 / (n * 32768.0);
        for (i = 0; i < m; i++)
            out[i] = (float)(tmp[i] * scale);
    }
}

/* ---------- channel / ICS state ---------- */
enum { WIN_LONG = 0, WIN_START = 1, WIN_SHORT = 2,
       WIN_STOP = 3 };
struct aac_chan {
    float coef[1024];     /* spectral, short: [win][bin] */
    float overlap[1024];  /* windowed tail of prev frame */
    int prev_seq, prev_shape;
    int started;
};
struct ics {
    int window_sequence, window_shape;
    int max_sfb;
    int num_groups;
    int group_len[8];
    unsigned char sect_cb[8][AAC_MAX_SFB];
    short sf[8][AAC_MAX_SFB];      /* scalefactor or
                                      intensity position or
                                      noise energy */
    unsigned char ms_used[8][AAC_MAX_SFB];
    /* pulse */
    int pulse_present, num_pulse, pulse_start_sfb;
    int pulse_offset[4], pulse_amp[4];
    /* tns */
    int tns_present, tns_n_filt[8], tns_coef_res[8];
    int tns_length[8][4], tns_order[8][4];
    int tns_direction[8][4], tns_coef_compress[8][4];
    int tns_coef[8][4][20];
};
struct aac_dec {
    int rate_idx, rate, channels;
    int aot;              /* 2 = LC */
    struct aac_chan ch[AAC_MAX_CH];
    unsigned int pns_state;
    int err;              /* sticky MEDIA_E* */
};

static int ics_num_swb(const struct aac_dec *d,
                       const struct ics *ics)
{
    return ics->window_sequence == WIN_SHORT
        ? aac_num_swb_short[d->rate_idx]
        : aac_num_swb_long[d->rate_idx];
}
static const unsigned short *ics_swb(const struct aac_dec *d,
                                     const struct ics *ics)
{
    return ics->window_sequence == WIN_SHORT
        ? aac_swb_short[d->rate_idx]
        : aac_swb_long[d->rate_idx];
}

/* ics_info(): returns 0 or MEDIA_E* */
static int parse_ics_info(struct aac_dec *d, struct bits *b,
                          struct ics *ics)
{
    int g;
    getbit(b); /* ics_reserved */
    ics->window_sequence = getbits(b, 2);
    ics->window_shape = getbit(b);
    ics->num_groups = 1;
    ics->group_len[0] = 1;
    if (ics->window_sequence == WIN_SHORT) {
        int grouping;
        ics->max_sfb = getbits(b, 4);
        grouping = getbits(b, 7);
        ics->num_groups = 1;
        ics->group_len[0] = 1;
        for (g = 0; g < 7; g++) {
            if (grouping & (1 << (6 - g))) {
                ics->group_len[ics->num_groups - 1]++;
            } else {
                ics->group_len[ics->num_groups++] = 1;
            }
        }
    } else {
        int predictor_present;
        ics->max_sfb = getbits(b, 6);
        predictor_present = getbit(b);
        if (predictor_present) {
            /* LC: LTP data follows in MPEG-4; Main
               prediction in MPEG-2. Neither is LC
               core - refuse stated. */
            return MEDIA_EUNSUPPORTED;
        }
    }
    if (ics->max_sfb > ics_num_swb(d, ics))
        ics->max_sfb = ics_num_swb(d, ics);
    return b->over ? MEDIA_ECORRUPT : 0;
}

/* section_data + scale_factor_data.
   global_gain is the first scalefactor. */
static int parse_section_sf(struct aac_dec *d, struct bits *b,
                            struct ics *ics, int global_gain)
{
    int g, sfb, short_win =
        ics->window_sequence == WIN_SHORT;
    int sf = global_gain, noise_sf = global_gain - 90;
    int is_pos = 0, first_noise = 1;
    /* section_data is run-length coded: a codebook
       (4 bits) then sect_len_incr chunks (3 bits
       short / 5 long, repeat while maximal);
       oracle-verified against ffmpeg streams */
    for (g = 0; g < ics->num_groups; g++) {
        sfb = 0;
        while (sfb < ics->max_sfb) {
            int cb = getbits(b, 4);
            int sect_len = 0, incr, i;
            if (cb == 12)
                return MEDIA_ECORRUPT;
            do {
                incr = getbits(b, short_win ? 3 : 5);
                sect_len += incr;
            } while (incr == (short_win ? 7 : 31));
            if (sect_len < 1 ||
                sfb + sect_len > ics->max_sfb)
                return MEDIA_ECORRUPT;
            for (i = 0; i < sect_len; i++)
                ics->sect_cb[g][sfb + i] =
                    (unsigned char)cb;
            sfb += sect_len;
        }
    }
    for (g = 0; g < ics->num_groups; g++)
        for (sfb = 0; sfb < ics->max_sfb; sfb++) {
            int cb = ics->sect_cb[g][sfb];
            if (cb == 0)
                continue;
            if (cb == 13) { /* noise */
                if (first_noise) {
                    /* first noise energy is a 9-bit PCM
                       delta (oracle-verified against
                       ffmpeg streams; no flag bit) */
                    first_noise = 0;
                    noise_sf += (int)getbits(b, 9) - 256;
                } else {
                    noise_sf +=
                        huff_decode(b, &g_huff_sf) - 60;
                }
                ics->sf[g][sfb] = (short)noise_sf;
            } else if (cb == 14 || cb == 15) { /* intensity */
                is_pos += huff_decode(b, &g_huff_sf) - 60;
                ics->sf[g][sfb] = (short)is_pos;
            } else {
                sf += huff_decode(b, &g_huff_sf) - 60;
                if (sf < 0 || sf > 255)
                    return MEDIA_ECORRUPT;
                ics->sf[g][sfb] = (short)sf;
            }
        }
    return b->over ? MEDIA_ECORRUPT : 0;
}

static int parse_pulse_tns(struct aac_dec *d, struct bits *b,
                           struct ics *ics)
{
    int short_win = ics->window_sequence == WIN_SHORT;
    int w, f, i;
    (void)d;
    ics->pulse_present = getbit(b);
    if (ics->pulse_present) {
        if (short_win)
            return MEDIA_ECORRUPT;
        ics->num_pulse = getbits(b, 2) + 1;
        ics->pulse_start_sfb = getbits(b, 6);
        for (i = 0; i < ics->num_pulse; i++) {
            ics->pulse_offset[i] = getbits(b, 5);
            ics->pulse_amp[i] = getbits(b, 4);
        }
    }
    ics->tns_present = getbit(b);
    if (ics->tns_present) {
        int nwin = short_win ? 8 : 1;
        for (w = 0; w < nwin; w++) {
            ics->tns_n_filt[w] =
                getbits(b, short_win ? 1 : 2);
            if (ics->tns_n_filt[w]) {
                /* coef_res follows n_filt, per window
                   (oracle-verified bit consumption) */
                ics->tns_coef_res[w] = getbit(b) + 3;
                int coef_compress;
                for (f = 0; f < ics->tns_n_filt[w]; f++) {
                    ics->tns_length[w][f] =
                        getbits(b, short_win ? 4 : 6);
                    ics->tns_order[w][f] =
                        getbits(b, short_win ? 3 : 5);
                    if (ics->tns_order[w][f] > 20)
                        return MEDIA_ECORRUPT;
                    if (ics->tns_order[w][f]) {
                        ics->tns_direction[w][f] = getbit(b);
                        coef_compress = getbit(b);
                        ics->tns_coef_compress[w][f] =
                            coef_compress;
                        for (i = 0;
                             i < ics->tns_order[w][f]; i++)
                            ics->tns_coef[w][f][i] =
                                getbits(b, ics->tns_coef_res[w] -
                                        coef_compress);
                    }
                }
            }
        }
    }
    if (getbit(b)) /* gain_control_data_present: SSR */
        return MEDIA_EUNSUPPORTED;
    return b->over ? MEDIA_ECORRUPT : 0;
}

/* spectral_data for one channel into ch->coef */
static int parse_spectral(struct aac_dec *d, struct bits *b,
                          struct ics *ics,
                          struct aac_chan *ch)
{
    const unsigned short *swb = ics_swb(d, ics);
    int short_win = ics->window_sequence == WIN_SHORT;
    int g, sfb, win, win_base = 0;
    memset(ch->coef, 0, sizeof(ch->coef));
    for (g = 0; g < ics->num_groups; g++) {
        for (sfb = 0; sfb < ics->max_sfb; sfb++) {
            int cb = ics->sect_cb[g][sfb];
            int start = swb[sfb], end = swb[sfb + 1];
            float gain;
            if (cb == 0 || cb >= 13)
                continue;
            gain = g_sf_gain[ics->sf[g][sfb] & 0xff];
            for (win = 0; win < ics->group_len[g]; win++) {
                float *coef = short_win
                    ? ch->coef + (win_base + win) * 128
                    : ch->coef;
                int k = start;
                if (cb <= 4) { /* quad */
                    while (k < end) {
                        int idx = huff_decode(
                            b, &g_huff_spec[cb - 1]);
                        int v[4], i;
                        if (cb <= 2) { /* signed -1..1 */
                            v[0] = idx / 27 - 1;
                            v[1] = (idx / 9) % 3 - 1;
                            v[2] = (idx / 3) % 3 - 1;
                            v[3] = idx % 3 - 1;
                            for (i = 0; i < 4; i++)
                                coef[k + i] = v[i] * gain;
                        } else { /* unsigned 0..2 + signs */
                            v[0] = idx / 27;
                            v[1] = (idx / 9) % 3;
                            v[2] = (idx / 3) % 3;
                            v[3] = idx % 3;
                            for (i = 0; i < 4; i++) {
                                float q = g_iq[v[i]];
                                if (v[i] && getbit(b))
                                    q = -q;
                                coef[k + i] = q * gain;
                            }
                        }
                        k += 4;
                    }
                } else { /* pair */
                    while (k < end) {
                        int idx = huff_decode(
                            b, &g_huff_spec[cb - 1]);
                        int v[2], i;
                        if (cb <= 6) { /* signed -4..4 */
                            v[0] = idx / 9 - 4;
                            v[1] = idx % 9 - 4;
                            for (i = 0; i < 2; i++) {
                                int a = v[i] < 0 ? -v[i] : v[i];
                                coef[k + i] =
                                    (v[i] < 0 ? -g_iq[a]
                                              : g_iq[a]) * gain;
                            }
                        } else { /* unsigned + signs */
                            int base = cb <= 8 ? 8
                                     : cb <= 10 ? 13 : 17;
                            v[0] = idx / base;
                            v[1] = idx % base;
                            /* sign bits for both
                               coefficients precede the
                               escape sequences (oracle-
                               verified bit consumption
                               on ffmpeg streams) */
                            {
                                int neg[2] = { 0, 0 };
                                for (i = 0; i < 2; i++)
                                    if (v[i])
                                        neg[i] = getbit(b);
                                for (i = 0; i < 2; i++) {
                                    float q;
                                    if (cb == 11 &&
                                        v[i] == 16) {
                                        int n = 4;
                                        while (getbit(b))
                                            n++;
                                        if (n > 24)
                                            return
                                              MEDIA_ECORRUPT;
                                        v[i] = (1 << n) +
                                            (int)getbits(b, n);
                                    }
                                    q = v[i] < 8192
                                        ? g_iq[v[i]]
                                        : (float)pow(
                                              (double)v[i],
                                              4.0 / 3.0);
                                    if (neg[i])
                                        q = -q;
                                    coef[k + i] = q * gain;
                                }
                            }
                        }
                        k += 2;
                    }
                }
            }
        }
        win_base += ics->group_len[g];
    }
    /* pulse data: amplitude adds to the quantised
       magnitude before dequantisation */
    if (ics->pulse_present) {
        const unsigned short *swbl =
            aac_swb_long[d->rate_idx];
        int k, i;
        if (ics->pulse_start_sfb >=
            aac_num_swb_long[d->rate_idx])
            return MEDIA_ECORRUPT;
        k = swbl[ics->pulse_start_sfb];
        for (i = 0; i < ics->num_pulse; i++) {
            int sfb;
            float gain, mag;
            int q;
            k += ics->pulse_offset[i];
            if (k >= 1024)
                return MEDIA_ECORRUPT;
            for (sfb = 0; sfb + 1 <
                 aac_num_swb_long[d->rate_idx] &&
                 k >= swbl[sfb + 1]; sfb++)
                ;
            gain = sfb < ics->max_sfb
                ? g_sf_gain[ics->sf[0][sfb] & 0xff] : 1.0f;
            mag = ch->coef[k] >= 0 ? ch->coef[k]
                                   : -ch->coef[k];
            q = (int)(pow((double)(mag / gain), 0.75) +
                      0.5);
            q += ics->pulse_amp[i];
            mag = (q < 8192 ? g_iq[q]
                            : (float)pow((double)q,
                                         4.0 / 3.0)) *
                  gain;
            ch->coef[k] = ch->coef[k] < 0 ? -mag : mag;
        }
    }
    return b->over ? MEDIA_ECORRUPT : 0;
}

/* ---------- joint stereo tools ---------- */
/* Iterate one band's coefficients in both channels. */
#define BAND_LOOP(ics, g, sfb, win_base, body) do { \
    const unsigned short *swb_ = ics_swb(d, ics); \
    int short_ = (ics)->window_sequence == WIN_SHORT; \
    int win_, k_; \
    for (win_ = 0; win_ < (ics)->group_len[g]; win_++) { \
        int base_ = short_ ? (win_base + win_) * 128 : 0; \
        for (k_ = swb_[sfb]; k_ < swb_[sfb + 1]; k_++) { \
            int idx_ = base_ + k_; \
            body \
        } \
    } \
} while (0)

static void apply_ms_is_pns(struct aac_dec *d,
                            struct ics *ics_l,
                            struct ics *ics_r,
                            struct aac_chan *cl,
                            struct aac_chan *cr,
                            int common_window)
{
    int g, sfb, win_base = 0;
    /* PNS first: fill noise bands in either channel.
       Noise generator and energy scaling per spec:
       state = state*69069 + 1, value from high bits;
       vector scaled so its mean square equals
       2^((noise_sf-10)/2): noise_sf carries the
       -90 offset from global_gain, so the energy
       it names is on the scalefactor grid shifted
       by 90 (oracle-verified amp ratio). */
    {
        struct ics *icss[2] = { ics_l, ics_r };
        struct aac_chan *chs[2] = { cl, cr };
        int c;
        for (c = 0; c < 2; c++) {
            int wb = 0;
            for (g = 0; g < icss[c]->num_groups; g++) {
                for (sfb = 0; sfb < icss[c]->max_sfb;
                     sfb++) {
                    if (icss[c]->sect_cb[g][sfb] == 13) {
                        const unsigned short *swb =
                            ics_swb(d, icss[c]);
                        int width = swb[sfb + 1] - swb[sfb];
                        int count = width *
                            icss[c]->group_len[g];
                        double energy = 0, scale;
                        int n = 0;
                        BAND_LOOP(icss[c], g, sfb, wb, {
                            d->pns_state = d->pns_state *
                                69069u + 1u;
                            chs[c]->coef[idx_] =
                                (float)((int)(d->pns_state
                                              >> 16) - 32768);
                            energy += (double)chs[c]->
                                coef[idx_] *
                                chs[c]->coef[idx_];
                            n++;
                        });
                        scale = count > 0 && energy > 0
                            ? sqrt(pow(2.0, (icss[c]->
                                        sf[g][sfb] - 10) /
                                       2.0) * count /
                                   energy)
                            : 0;
                        BAND_LOOP(icss[c], g, sfb, wb, {
                            chs[c]->coef[idx_] *=
                                (float)scale;
                        });
                    }
                }
                wb += icss[c]->group_len[g];
            }
        }
    }
    if (!common_window)
        return;
    /* M/S and intensity share the left channel's
       grouping (common window). */
    for (g = 0; g < ics_l->num_groups; g++) {
        for (sfb = 0; sfb < ics_l->max_sfb; sfb++) {
            int cb_r = sfb < ics_r->max_sfb
                ? ics_r->sect_cb[g][sfb] : 0;
            if (cb_r == 14 || cb_r == 15) {
                /* intensity: right = left * scale,
                   scale = 2^(-is_pos/2); codebook 14
                   marks out-of-phase (negated). */
                float scale = (float)pow(
                    2.0, -ics_r->sf[g][sfb] / 2.0);
                if (cb_r == 14)
                    scale = -scale;
                BAND_LOOP(ics_l, g, sfb, win_base, {
                    cr->coef[idx_] = cl->coef[idx_] * scale;
                });
            } else if (ics_l->ms_used[g][sfb]) {
                BAND_LOOP(ics_l, g, sfb, win_base, {
                    float l = cl->coef[idx_];
                    float r = cr->coef[idx_];
                    cl->coef[idx_] = l + r;
                    cr->coef[idx_] = l - r;
                });
            }
        }
        win_base += ics_l->group_len[g];
    }
}

/* ---------- TNS ---------- */
static void apply_tns(struct aac_dec *d, struct ics *ics,
                      struct aac_chan *ch)
{
    int short_win = ics->window_sequence == WIN_SHORT;
    const unsigned short *swb = ics_swb(d, ics);
    int tns_max = short_win
        ? aac_tns_max_short[d->rate_idx]
        : aac_tns_max_long[d->rate_idx];
    int nwin = short_win ? 8 : 1;
    int w, f, i, k;
    if (!ics->tns_present)
        return;
    for (w = 0; w < nwin; w++) {
        int bottom = ics->max_sfb < tns_max
            ? ics->max_sfb : tns_max;
        float *coef = short_win ? ch->coef + w * 128
                                : ch->coef;
        for (f = 0; f < ics->tns_n_filt[w]; f++) {
            int order = ics->tns_order[w][f];
            int top = bottom;
            float refl[20], lpc[21], tmp[21];
            const float *map;
            int start, end;
            bottom -= ics->tns_length[w][f];
            if (bottom < 0)
                bottom = 0;
            if (!order || top <= bottom)
                continue;
            map = ics->tns_coef_compress[w][f]
                ? (ics->tns_coef_res[w] == 3
                       ? aac_tns_map_1_3 : aac_tns_map_1_4)
                : (ics->tns_coef_res[w] == 3
                       ? aac_tns_map_0_3 : aac_tns_map_0_4);
            for (i = 0; i < order; i++)
                refl[i] = map[ics->tns_coef[w][f][i]];
            /* reflection -> LPC (step-up) */
            for (i = 0; i <= order; i++)
                lpc[i] = 0;
            lpc[0] = 1.0f;
            for (i = 0; i < order; i++) {
                for (k = 0; k <= i + 1; k++)
                    tmp[k] = lpc[k];
                for (k = 1; k <= i + 1; k++)
                    lpc[k] = tmp[k] + refl[i] * tmp[i + 1 - k];
            }
            start = swb[bottom];
            end = swb[top];
            if (!ics->tns_direction[w][f]) {
                for (k = start; k < end; k++) {
                    double acc = coef[k];
                    for (i = 1; i <= order && k - i >= start;
                         i++)
                        acc -= (double)lpc[i] * coef[k - i];
                    coef[k] = (float)acc;
                }
            } else {
                for (k = end - 1; k >= start; k--) {
                    double acc = coef[k];
                    for (i = 1; i <= order && k + i < end;
                         i++)
                        acc -= (double)lpc[i] * coef[k + i];
                    coef[k] = (float)acc;
                }
            }
        }
    }
}

/* ---------- filterbank ---------- */
static const float *win_table(int shape, int short_win)
{
    return short_win
        ? (shape ? g_win_kbd_short : g_win_sine_short)
        : (shape ? g_win_kbd_long : g_win_sine_long);
}
/* Window function for one frame: left half shape is
   the previous frame's shape, right half the current
   frame's (TDAC transition rule). */
static void frame_window(struct aac_chan *ch, struct ics *ics,
                         float *w /* 2048 */)
{
    const float *wl = win_table(ch->prev_shape, 0);
    const float *wr = win_table(ics->window_shape, 0);
    const float *sl = win_table(ch->prev_shape, 1);
    const float *sr = win_table(ics->window_shape, 1);
    int i;
    switch (ics->window_sequence) {
    case WIN_LONG:
        for (i = 0; i < 1024; i++) w[i] = wl[i];
        for (i = 0; i < 1024; i++) w[1024 + i] = wr[1024 + i];
        break;
    case WIN_START:
        for (i = 0; i < 1024; i++) w[i] = wl[i];
        for (i = 1024; i < 1472; i++) w[i] = 1.0f;
        for (i = 0; i < 128; i++) w[1472 + i] = sr[128 + i];
        for (i = 1600; i < 2048; i++) w[i] = 0;
        break;
    case WIN_STOP:
        for (i = 0; i < 448; i++) w[i] = 0;
        for (i = 0; i < 128; i++) w[448 + i] = sl[i];
        for (i = 576; i < 1024; i++) w[i] = 1.0f;
        for (i = 0; i < 1024; i++) w[1024 + i] = wr[1024 + i];
        break;
    default: /* WIN_SHORT handled per sub-window */
        for (i = 0; i < 2048; i++) w[i] = 0;
        break;
    }
}
/* coef -> 1024 PCM samples (overlap-add). */
static void filterbank(struct aac_chan *ch, struct ics *ics,
                       float *pcm /* 1024 */)
{
    static float buf[2048], win[2048], sub[256];
    int i, w;
    if (ics->window_sequence == WIN_SHORT) {
        const float *sw = win_table(ics->window_shape, 1);
        const float *sw_prev =
            win_table(ch->prev_shape, 1);
        memset(buf, 0, sizeof(buf));
        for (w = 0; w < 8; w++) {
            aac_imdct(ch->coef + w * 128, 128, sub);
            for (i = 0; i < 256; i++) {
                /* first sub-window's left half
                   transitions from the previous
                   frame's shape */
                float wv = (w == 0 && i < 128)
                    ? sw_prev[i] : sw[i];
                buf[448 + w * 128 + i] += sub[i] * wv;
            }
        }
    } else {
        aac_imdct(ch->coef, 1024, buf);
        frame_window(ch, ics, win);
        for (i = 0; i < 2048; i++)
            buf[i] *= win[i];
    }
    for (i = 0; i < 1024; i++) {
        pcm[i] = ch->overlap[i] + buf[i];
        ch->overlap[i] = buf[1024 + i];
    }
    ch->prev_seq = ics->window_sequence;
    ch->prev_shape = ics->window_shape;
    ch->started = 1;
}

/* ---------- elements ---------- */
/* individual_channel_stream: parse + spectral decode.
   common_window: ics_info already parsed (shared).
   Returns 0 or MEDIA_E*. */
static int decode_ics(struct aac_dec *d, struct bits *b,
                      struct ics *ics, struct aac_chan *ch,
                      int common_window)
{
    int global_gain, rc;
    global_gain = getbits(b, 8);
    if (!common_window) {
        rc = parse_ics_info(d, b, ics);
        if (rc)
            return rc;
    }
    rc = parse_section_sf(d, b, ics, global_gain);
    if (rc) {
        DBG("aac: section_sf rc=%d pos=%d gg=%d seq=%d "
            "max_sfb=%d\n", rc, b->pos, global_gain,
            ics->window_sequence, ics->max_sfb);
        return rc;
    }
#ifdef AAC_DEBUG
    {
        int g, sfb;
        DBG("aac: after sf pos=%d\n", b->pos);
        for (g = 0; g < ics->num_groups; g++) {
            DBG(" cb:");
            for (sfb = 0; sfb < ics->max_sfb; sfb++)
                DBG(" %d", ics->sect_cb[g][sfb]);
            DBG("\n sf:");
            for (sfb = 0; sfb < ics->max_sfb; sfb++)
                DBG(" %d", ics->sf[g][sfb]);
            DBG("\n");
        }
    }
#endif
    rc = parse_pulse_tns(d, b, ics);
    if (rc) {
        DBG("aac: pulse_tns rc=%d pos=%d\n", rc, b->pos);
        return rc;
    }
    DBG("aac: pulse=%d tns=%d spectral start pos=%d\n",
        ics->pulse_present, ics->tns_present, b->pos);
    rc = parse_spectral(d, b, ics, ch);
    DBG("aac: spectral rc=%d end pos=%d\n", rc, b->pos);
    return rc;
}

struct frame_out {
    float pcm[AAC_MAX_CH][1024];
    int nch;
};

/* One raw_data_block -> up to 8 channels of PCM.
   Channel order = element order in the block (the
   PCE/config order); downmix averages all. */
static int decode_raw_block(struct aac_dec *d,
                            const unsigned char *data,
                            int len, struct frame_out *fo)
{
    struct bits b;
    int nch = 0;
    b.d = data;
    b.len = len;
    b.pos = 0;
    b.over = 0;
    fo->nch = 0;
    for (;;) {
        int id, rc;
        if (b.pos + 3 > len * 8)
            break;
        id = getbits(&b, 3);
        DBG("aac: element id=%d pos=%d\n", id, b.pos);
        if (id == 7) { /* END */
            byte_align(&b);
            break;
        }
        if (id != 6)
            getbits(&b, 4); /* element_instance_tag
                               (FIL has none) */
        switch (id) {
        case 0: /* SCE */
        case 3: { /* LFE */
            struct ics ics;
            if (nch >= AAC_MAX_CH)
                return MEDIA_EUNSUPPORTED;
            memset(&ics, 0, sizeof(ics));
            rc = decode_ics(d, &b, &ics, &d->ch[nch], 0);
            if (rc)
                return rc;
            {
                /* PNS fill for single channels too:
                   dummy right channel, no bands */
                struct ics dummy;
                struct aac_chan dch;
                memset(&dummy, 0, sizeof(dummy));
                dummy.num_groups = 1;
                dummy.group_len[0] = 1;
                memset(&dch, 0, sizeof(dch));
                apply_ms_is_pns(d, &ics, &dummy,
                                &d->ch[nch], &dch, 0);
            }
            apply_tns(d, &ics, &d->ch[nch]);
            filterbank(&d->ch[nch], &ics, fo->pcm[nch]);
            nch++;
            break;
        }
        case 1: { /* CPE */
            struct ics ics_l, ics_r;
            int common_window;
            if (nch + 2 > AAC_MAX_CH)
                return MEDIA_EUNSUPPORTED;
            memset(&ics_l, 0, sizeof(ics_l));
            memset(&ics_r, 0, sizeof(ics_r));
            common_window = getbit(&b);
            if (common_window) {
                int ms_mask, g, sfb;
                rc = parse_ics_info(d, &b, &ics_l);
                if (rc)
                    return rc;
                ics_r = ics_l;
                ms_mask = getbits(&b, 2);
                if (ms_mask == 1) {
                    for (g = 0; g < ics_l.num_groups; g++)
                        for (sfb = 0;
                             sfb < ics_l.max_sfb; sfb++)
                            ics_l.ms_used[g][sfb] =
                                (unsigned char)getbit(&b);
                } else if (ms_mask == 2) {
                    for (g = 0; g < ics_l.num_groups; g++)
                        for (sfb = 0;
                             sfb < ics_l.max_sfb; sfb++)
                            ics_l.ms_used[g][sfb] = 1;
                } else if (ms_mask == 3) {
                    return MEDIA_ECORRUPT;
                }
            }
            rc = decode_ics(d, &b, &ics_l, &d->ch[nch],
                            common_window);
            if (rc) {
                DBG("aac: CPE left rc=%d pos=%d\n", rc, b.pos);
                return rc;
            }
            rc = decode_ics(d, &b, &ics_r, &d->ch[nch + 1],
                            common_window);
            if (rc) {
                DBG("aac: CPE right rc=%d pos=%d\n", rc, b.pos);
                return rc;
            }
            apply_ms_is_pns(d, &ics_l, &ics_r,
                            &d->ch[nch], &d->ch[nch + 1],
                            common_window);
            apply_tns(d, &ics_l, &d->ch[nch]);
            apply_tns(d, &ics_r, &d->ch[nch + 1]);
            filterbank(&d->ch[nch], &ics_l, fo->pcm[nch]);
            filterbank(&d->ch[nch + 1], &ics_r,
                       fo->pcm[nch + 1]);
            nch += 2;
            break;
        }
        case 2: /* CCE: coupling, refused stated */
            return MEDIA_EUNSUPPORTED;
        case 4: { /* DSE */
            int align = getbit(&b);
            int count = getbits(&b, 8);
            if (count == 255)
                count += getbits(&b, 8);
            if (align)
                byte_align(&b);
            b.pos += count * 8;
            if (b.pos > len * 8)
                return MEDIA_ECORRUPT;
            break;
        }
        case 5: { /* PCE: parse and skip (channel
                     order already follows elements) */
            int num_front, num_side, num_back, num_lfe;
            int num_assoc, num_cc, i;
            getbits(&b, 2); /* profile */
            getbits(&b, 4); /* sampling_frequency_index */
            num_front = getbits(&b, 4);
            num_side = getbits(&b, 4);
            num_back = getbits(&b, 4);
            num_lfe = getbits(&b, 2);
            num_assoc = getbits(&b, 3);
            num_cc = getbits(&b, 4);
            if (getbit(&b)) getbits(&b, 4); /* mono mix */
            if (getbit(&b)) getbits(&b, 4); /* stereo */
            if (getbit(&b)) getbits(&b, 3); /* matrix */
            for (i = 0; i < num_front + num_side +
                            num_back; i++)
                getbits(&b, 5);
            for (i = 0; i < num_lfe + num_assoc; i++)
                getbits(&b, 4);
            for (i = 0; i < num_cc; i++)
                getbits(&b, 5);
            byte_align(&b);
            {
                int comment = getbits(&b, 8);
                b.pos += comment * 8;
            }
            if (b.pos > len * 8)
                return MEDIA_ECORRUPT;
            break;
        }
        case 6: { /* FIL: skip (incl. SBR extension
                     payloads - LC core only) */
            int count = getbits(&b, 4);
            if (count == 15)
                count += getbits(&b, 8) - 1;
            if (count < 1)
                return MEDIA_ECORRUPT;
            b.pos += count * 8;
            if (b.pos > len * 8)
                return MEDIA_ECORRUPT;
            break;
        }
        default:
            return MEDIA_ECORRUPT;
        }
        if (b.over) {
            DBG("aac: overrun id=%d pos=%d len=%d\n",
                id, b.pos, len * 8);
            return MEDIA_ECORRUPT;
        }
    }
    DBG("aac: block ok pos=%d len=%d nch=%d\n",
        b.pos, len * 8, nch);
    fo->nch = nch;
    return nch > 0 ? 0 : MEDIA_ECORRUPT;
}

/* ---------- ADTS ---------- */
struct adts_hdr {
    int profile;      /* AudioObjectType - 1 */
    int rate_idx;
    int chan_config;
    int frame_len;
    int header_len;   /* 7 or 9 with CRC */
    int num_raw_blocks;
};
static int parse_adts(const unsigned char *d, int len,
                      struct adts_hdr *h)
{
    if (len < 7)
        return -1;
    if (d[0] != 0xFF || (d[1] & 0xF6) != 0xF0)
        return -1;
    h->profile = (d[2] >> 6) & 3;
    h->rate_idx = (d[2] >> 2) & 15;
    h->chan_config = ((d[2] & 1) << 2) | (d[3] >> 6);
    h->frame_len = ((d[3] & 3) << 11) | (d[4] << 3) |
                   (d[5] >> 5);
    h->num_raw_blocks = d[6] & 3;
    h->header_len = (d[1] & 1) ? 7 : 9;
    if (h->rate_idx >= 13 || h->frame_len < h->header_len)
        return -1;
    return 0;
}
static int chan_config_channels(int cc)
{
    static const int map[8] = { 0, 1, 2, 3, 4, 5, 6, 8 };
    return cc < 8 ? map[cc] : 0;
}

/* ---------- MP4/M4A ---------- */
struct mp4_info {
    int rate_idx, rate, channels, aot;
    long total_samples;   /* per channel, from stts */
    int nsamples;         /* AAC frames */
    /* sample location: uniform via stsc/stco/stsz */
    const unsigned char *stsz;
    int stsz_count, stsz_size;
    const unsigned char *stco;
    int stco_count, stco64;
    const unsigned char *stsc;
    int stsc_count;
};
static unsigned rd32be(const unsigned char *p)
{
    return ((unsigned)p[0] << 24) | (p[1] << 16) |
           (p[2] << 8) | p[3];
}
static int rate_to_idx(int rate)
{
    int i, best = 0;
    long bestd = 1L << 30;
    for (i = 0; i < 13; i++) {
        long dd = rate > aac_rates[i]
            ? rate - aac_rates[i] : aac_rates[i] - rate;
        if (dd < bestd) {
            bestd = dd;
            best = i;
        }
    }
    return best;
}
/* AudioSpecificConfig parse; returns 0 or MEDIA_E* */
static int parse_asc(const unsigned char *d, int len,
                     struct mp4_info *mi)
{
    struct bits b;
    b.d = d; b.len = len; b.pos = 0; b.over = 0;
    mi->aot = getbits(&b, 5);
    if (mi->aot == 31)
        mi->aot = 32 + getbits(&b, 6);
    mi->rate_idx = getbits(&b, 4);
    if (mi->rate_idx == 15) {
        mi->rate = getbits(&b, 24);
        mi->rate_idx = rate_to_idx(mi->rate);
    } else {
        if (mi->rate_idx >= 13)
            return MEDIA_ECORRUPT;
        mi->rate = aac_rates[mi->rate_idx];
    }
    mi->channels = chan_config_channels(getbits(&b, 4));
    if (mi->aot != 2) /* only LC; SBR(5)/PS(29)/Main/
                         SSR/LTP refused stated */
        return MEDIA_EUNSUPPORTED;
    if (getbit(&b)) /* frameLengthFlag: 960 */
        return MEDIA_EUNSUPPORTED;
    if (getbit(&b)) /* dependsOnCoreCoder */
        getbits(&b, 14);
    /* extensionFlag and any trailing bits ignored */
    return b.over ? MEDIA_ECORRUPT : 0;
}
static int parse_esds(const unsigned char *d, int len,
                      struct mp4_info *mi)
{
    /* version/flags 4 bytes, then descriptors */
    int pos = 4;
    while (pos < len) {
        int tag = d[pos++], dlen = 0, n = 0;
        unsigned char c;
        do {
            if (pos >= len || n++ > 4)
                return MEDIA_ECORRUPT;
            c = d[pos++];
            dlen = (dlen << 7) | (c & 0x7F);
        } while (c & 0x80);
        if (pos + dlen > len)
            return MEDIA_ECORRUPT;
        if (tag == 0x03) { /* ES_Descriptor: descend */
            int flags;
            if (dlen < 3)
                return MEDIA_ECORRUPT;
            flags = d[pos + 2];
            pos += 3;
            if (flags & 0x80) pos += 2;
            if (flags & 0x40) pos += 1 + d[pos];
            if (flags & 0x20) pos += 2;
            continue;
        }
        if (tag == 0x04) { /* DecoderConfigDescriptor */
            if (dlen < 13)
                return MEDIA_ECORRUPT;
            if (d[pos] != 0x40) /* not AAC */
                return MEDIA_EUNSUPPORTED;
            pos += 13;
            continue;
        }
        if (tag == 0x05) /* DecoderSpecificInfo = ASC */
            return parse_asc(d + pos, dlen, mi);
        pos += dlen;
    }
    return MEDIA_ECORRUPT;
}
/* Walk boxes in [d, d+len); collect mp4a track info.
   Recursive for container boxes. */
static int mp4_walk(const unsigned char *d, int len,
                    struct mp4_info *mi, int depth)
{
    int pos = 0, found = 0;
    if (depth > 6)
        return 0;
    while (pos + 8 <= len) {
        unsigned size = rd32be(d + pos);
        const unsigned char *type = d + pos + 4;
        int hdr = 8;
        if (size == 1) {
            if (pos + 16 > len)
                break;
            size = rd32be(d + pos + 12); /* low half;
                        files here are < 4 GiB */
            hdr = 16;
        } else if (size == 0) {
            size = len - pos;
        }
        if (size < (unsigned)hdr || pos + (int)size > len)
            break;
        if (!memcmp(type, "moov", 4) ||
            !memcmp(type, "trak", 4) ||
            !memcmp(type, "mdia", 4) ||
            !memcmp(type, "minf", 4) ||
            !memcmp(type, "stbl", 4)) {
            found |= mp4_walk(d + pos + hdr, size - hdr,
                              mi, depth + 1);
        } else if (!memcmp(type, "stsd", 4)) {
            /* version/flags + entry_count, then entries;
               find mp4a and its esds child */
            int epos = pos + hdr + 8;
            int eend = pos + size;
            while (epos + 8 <= eend) {
                unsigned esize = rd32be(d + epos);
                if (esize < 8 || epos + (int)esize > eend)
                    break;
                if (!memcmp(d + epos + 4, "mp4a", 4)) {
                    /* AudioSampleEntry: 8 hdr + 6 res +
                       2 dref + 8 res + 2 ch + 2 size +
                       2 predef + 2 res + 4 rate<<16,
                       then child boxes (version 0) */
                    int cpos = epos + 8 + 28;
                    int cend = epos + esize;
                    if (epos + 36 <= eend) {
                        int ch = (d[epos + 24] << 8) |
                                 d[epos + 25];
                        if (ch > 0 && ch <= AAC_MAX_CH &&
                            !mi->channels)
                            mi->channels = ch;
                    }
                    while (cpos + 8 <= cend) {
                        unsigned csize = rd32be(d + cpos);
                        if (csize < 8 ||
                            cpos + (int)csize > cend)
                            break;
                        if (!memcmp(d + cpos + 4,
                                    "esds", 4)) {
                            int rc = parse_esds(
                                d + cpos + 8, csize - 8, mi);
                            if (rc)
                                return rc;
                            found = 1;
                        }
                        cpos += csize;
                    }
                }
                epos += esize;
            }
        } else if (!memcmp(type, "stsz", 4)) {
            if ((int)size >= hdr + 12) {
                mi->stsz_size = rd32be(d + pos + hdr + 4);
                mi->stsz_count = rd32be(d + pos + hdr + 8);
                mi->stsz = d + pos + hdr + 12;
            }
        } else if (!memcmp(type, "stco", 4) ||
                   !memcmp(type, "co64", 4)) {
            if ((int)size >= hdr + 8) {
                mi->stco_count = rd32be(d + pos + hdr + 4);
                mi->stco = d + pos + hdr + 8;
                mi->stco64 = !memcmp(type, "co64", 4);
            }
        } else if (!memcmp(type, "stsc", 4)) {
            if ((int)size >= hdr + 8) {
                mi->stsc_count = rd32be(d + pos + hdr + 4);
                mi->stsc = d + pos + hdr + 8;
            }
        } else if (!memcmp(type, "stts", 4)) {
            if ((int)size >= hdr + 8) {
                int count = rd32be(d + pos + hdr + 4);
                int i;
                long total = 0;
                int nsamp = 0;
                for (i = 0; i < count; i++) {
                    const unsigned char *e =
                        d + pos + hdr + 8 + i * 8;
                    if (e + 8 > d + pos + size)
                        break;
                    nsamp += rd32be(e);
                    total += (long)rd32be(e) *
                             rd32be(e + 4);
                }
                mi->total_samples = total;
                mi->nsamples = nsamp;
            }
        }
        pos += size;
    }
    return found;
}

/* ---------- entry ---------- */
static struct aac_dec g_dec;
static struct frame_out g_fo;

static void dec_reset(struct aac_dec *d, int rate_idx,
                      int channels)
{
    memset(d, 0, sizeof(*d));
    d->rate_idx = rate_idx;
    d->rate = aac_rates[rate_idx];
    d->channels = channels;
    d->aot = 2;
    d->pns_state = 0x1f2e3d4cu;
}
/* Feed one decoded frame (downmix average). */
static void feed_frame(struct aresamp *rs,
                       const struct frame_out *fo)
{
    int i, c;
    for (i = 0; i < 1024; i++) {
        float acc = 0;
        for (c = 0; c < fo->nch; c++)
            acc += fo->pcm[c][i];
        ars_feed(rs, acc / fo->nch);
    }
}

static int aac_decode_adts(const unsigned char *data, int len,
                           short *out, int cap, int out_rate,
                           struct media_info *info)
{
    struct adts_hdr h;
    struct aresamp rs;
    int pos = 0, frames = 0, channels = 0;
    /* skip an ID3v2 tag if present */
    if (len >= 10 && !memcmp(data, "ID3", 3)) {
        int tag = 10 + ((data[6] & 0x7F) << 21) +
                  ((data[7] & 0x7F) << 14) +
                  ((data[8] & 0x7F) << 7) + (data[9] & 0x7F);
        if (tag < len)
            pos = tag;
    }
    if (parse_adts(data + pos, len - pos, &h) < 0)
        return MEDIA_EUNKNOWN;
    if (h.profile != 1) /* not LC */
        return MEDIA_EUNSUPPORTED;
    if (h.num_raw_blocks != 0)
        return MEDIA_EUNSUPPORTED;
    channels = chan_config_channels(h.chan_config);
    aac_tables_init();
    dec_reset(&g_dec, h.rate_idx, channels);
    if (out)
        ars_init(&rs, g_dec.rate, out_rate, out, cap);
    while (pos + 7 <= len) {
        struct adts_hdr fh;
        int rc;
        if (parse_adts(data + pos, len - pos, &fh) < 0)
            break;
        if (fh.profile != 1 || fh.rate_idx != h.rate_idx)
            break;
        if (pos + fh.frame_len > len)
            break; /* truncated tail frame: stop */
        if (out) {
            rc = decode_raw_block(
                &g_dec, data + pos + fh.header_len,
                fh.frame_len - fh.header_len, &g_fo);
            if (rc)
                return frames ? MEDIA_ECORRUPT : rc;
            if (!channels)
                channels = g_fo.nch;
            feed_frame(&rs, &g_fo);
        }
        frames++;
        pos += fh.frame_len;
    }
    if (!frames)
        return MEDIA_ECORRUPT;
    info->fmt = MEDIA_FMT_AAC;
    info->rate = g_dec.rate;
    info->channels = channels ? channels : 2;
    info->frames = frames * 1024;
    info->dur_ms = (int)((long)info->frames * 1000 /
                         g_dec.rate);
    return out ? rs.n : 0;
}

static int aac_decode_mp4(const unsigned char *data, int len,
                          short *out, int cap, int out_rate,
                          struct media_info *info)
{
    struct mp4_info mi;
    struct aresamp rs;
    int rc, i, chunk, sample_in_chunk, samples_per_chunk;
    int stsc_idx, first_chunk_next;
    long offset;
    memset(&mi, 0, sizeof(mi));
    rc = mp4_walk(data, len, &mi, 0);
    if (rc < 0)
        return rc;
    if (!rc || !mi.stsz || !mi.stco || !mi.stsc)
        return MEDIA_EUNSUPPORTED; /* no AAC track */
    if (!mi.channels)
        mi.channels = 2;
    aac_tables_init();
    dec_reset(&g_dec, mi.rate_idx, mi.channels);
    g_dec.rate = mi.rate;
    if (out)
        ars_init(&rs, mi.rate, out_rate, out, cap);
    /* iterate samples via stsc/stco/stsz */
    chunk = 0;
    sample_in_chunk = 0;
    samples_per_chunk = 0;
    stsc_idx = 0;
    first_chunk_next = 1;
    offset = 0;
    for (i = 0; i < mi.stsz_count; i++) {
        int ssize = mi.stsz_size
            ? mi.stsz_size : (int)rd32be(mi.stsz + i * 4);
        if (sample_in_chunk >= samples_per_chunk) {
            /* advance to next chunk */
            chunk++;
            if (chunk > mi.stco_count)
                return MEDIA_ECORRUPT;
            while (stsc_idx < mi.stsc_count) {
                const unsigned char *e =
                    mi.stsc + stsc_idx * 12;
                if ((int)rd32be(e) <= chunk) {
                    samples_per_chunk = rd32be(e + 4);
                    stsc_idx++;
                } else {
                    break;
                }
            }
            if (mi.stco64)
                offset = (long)rd32be(
                    mi.stco + (chunk - 1) * 8 + 4);
            else
                offset = rd32be(mi.stco + (chunk - 1) * 4);
            sample_in_chunk = 0;
        }
        if (out) {
            if (offset < 0 || offset + ssize > len)
                return MEDIA_ECORRUPT;
            rc = decode_raw_block(&g_dec, data + offset,
                                  ssize, &g_fo);
            if (rc)
                return i ? MEDIA_ECORRUPT : rc;
            feed_frame(&rs, &g_fo);
        }
        offset += ssize;
        sample_in_chunk++;
    }
    (void)first_chunk_next;
    info->fmt = MEDIA_FMT_AAC;
    info->rate = mi.rate;
    info->channels = mi.channels;
    info->frames = mi.total_samples > 0
        ? (int)mi.total_samples
        : mi.stsz_count * 1024;
    info->dur_ms = (int)((long)info->frames * 1000 /
                         mi.rate);
    return out ? rs.n : 0;
}

/* AAC whole-file entry (media_decode dispatch);
   out == NULL probes only. */
int media_decode_aac(const unsigned char *data, int len,
                     short *out, int cap, int out_rate,
                     struct media_info *info)
{
    struct media_info local;
    if (!info)
        info = &local;
    if (len >= 12 && !memcmp(data + 4, "ftyp", 4))
        return aac_decode_mp4(data, len, out, cap,
                              out_rate, info);
    if (len >= 2 && data[0] == 0xFF &&
        (data[1] & 0xF6) == 0xF0)
        return aac_decode_adts(data, len, out, cap,
                               out_rate, info);
    if (len >= 10 && !memcmp(data, "ID3", 3))
        return aac_decode_adts(data, len, out, cap,
                               out_rate, info);
    return MEDIA_EUNKNOWN;
}
