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
 * HE-AAC v1/v2 (AAC-S2): SBR + PS decode, explicit
 * (ASC AOT 5/29, incl. downsampled SBR) and implicit
 * (ADTS/MP4 FIL extension detection) signalling.
 * Stated refusals (MEDIA_EUNSUPPORTED, never silently
 * misdecoded): Main/SSR/LTP profiles,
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
#include "sbrtab.h"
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
    int aot;              /* 2 = LC, 5 = SBR, 29 = PS */
    int out_rate, out_channels;
    int sbr_active, ps_active, downsampled;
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
    float pcm[AAC_MAX_CH][2048];
    int nch;
    int nsamp;            /* 1024 LC/downsampled,
                             2048 SBR dual-rate */
};

/* ---------- SBR / PS (HE-AAC) ---------- */
/* Spectral Band Replication + Parametric Stereo,
   ISO/IEC 14496-3. Spec constant tables in sbrtab.h
   (provenance there). QMF conventions oracle-verified
   against perfect reconstruction (gain -32, delay 289
   core samples, corr 0.996 on lowpassed noise):
     analysis  X(k,l) = sum_i z_i c[2i]
               exp(j pi/64 (2k+1) i), z_0 newest
     synthesis v_l[i] = sum_k Re{X(k,l)
               exp(j pi/128 (2k+1) i)}, i=0..127
               y[64l+i] = -1/32 sum_n c[64n+i]
               (-1)^(n/2) v_{l-n}[i+64(n&1)]
   Downsampled SBR uses the 32-band form of the same
   pair. Envelope/noise dequantisation constants are
   calibrated to this X scaling (see sbr_env_dequant). */

#define SBR_MAX_ENV 8
struct sbr_hdr {
    int amp_res, start_freq, stop_freq, xover_band;
    int freq_scale, alter_scale, noise_bands;
    int limiter_bands, limiter_gains;
    int interpol_freq, smoothing_mode;
    int valid;
};
struct sbr_bands {
    int k0, k2, kx, num_master, num_hi, num_lo;
    int num_noise, num_limiter;
    unsigned char f_master[65], f_hi[65], f_lo[33];
    unsigned char f_noise[9], f_limiter[33];
    int num_patches;
    unsigned char patch_start[8], patch_bands[8];
    unsigned char patch_source[8];
    signed char noise_of_hi[64], limiter_of_hi[64];
};
struct sbr_ch {
    float ana_buf[320];
    float syn_v[10][128];
    int syn_slot;
    float xlow_re[34][32], xlow_im[34][32];
    short prev_env[64];
    int prev_env_bands, prev_env_valid;
    short prev_noise[8];
    int prev_noise_bands;
    int prev_invf[8], prev_invf_valid;
    float gain_prev[64], ngain_prev[64];
    float bw_array[8];
    int prev_e_a, prev_num_env;
    float g_hist[4][64], q_hist[4][64];
    int noise_index;
    int started;
};
struct sbr_frame_ch {
    int num_env, num_noise_env;
    int t_env[9], t_noise[3], freq_res[8];
    int invf_mode[8];
    int df_env[8], df_noise[2];
    int amp_res;          /* effective (FIXFIX 1-env
                             forces 1.5 dB) */
    int e_a, e_a0;        /* transient envelope idx,
                             -1 none */
    short env_val[8][64];
    short noise_val[2][8];
    unsigned char harmonic[64];
    int harmonic_flag;
};

/* PS state (defined here, used by ps_apply below) */
#define PS_MAX_HYBRID 91
struct ps_state {
    int started;
    int iid_mode, icc_mode, ipdopd;
    int enable_iid, enable_icc, enable_ext;
    int num_iid_bands, num_icc_bands, num_ipd_bands;
    int num_env, num_env_old, border[6];
    /* per-envelope parameters */
    short iid[5][34], icc[5][34];
    short ipd[5][17], opd[5][17];
    /* hybrid analysis history: QMF0..4, 12 slots */
    float hyb_hist_re[5][12], hyb_hist_im[5][12];
    /* decorrelator: per hybrid band input history
       (16 slots) and allpass link state history */
    float s_hist_re[PS_MAX_HYBRID][16];
    float s_hist_im[PS_MAX_HYBRID][16];
    float ap_state_re[PS_MAX_HYBRID][3][8];
    float ap_state_im[PS_MAX_HYBRID][3][8];
    /* transient detection per parameter band */
    float peak_decay_nrg[34];
    float power_smooth[34];
    float peak_decay_diff_smooth[34];
    /* previous envelope H (real/imag x h11..h22) */
    float h_prev[34][2][4];
    int h_valid, prev_is34;
    int ipd_hist[34], opd_hist[34];
};

struct sbr_state {
    struct sbr_hdr hdr;
    struct sbr_bands bands;
    int bands_valid;
    struct sbr_ch ch[AAC_MAX_CH];
    int active;          /* SBR present (explicit or
                            implicit-detected) */
    int ps_active;
    int downsampled;
    int out_rate;        /* 0 until known */
    int out_channels;
    struct ps_state ps;
    /* PS data captured during SBR parse */
    const unsigned char *ps_data;
    int ps_bitpos, ps_bits;
};
static struct sbr_state g_sbr;

/* SBR/PS Huffman trees */
static struct huff g_huff_sbr_env_t15, g_huff_sbr_env_f15;
static struct huff g_huff_sbr_env_t15b, g_huff_sbr_env_f15b;
static struct huff g_huff_sbr_env_t30, g_huff_sbr_env_f30;
static struct huff g_huff_sbr_env_t30b, g_huff_sbr_env_f30b;
static struct huff g_huff_sbr_noise_t, g_huff_sbr_noise_tb;
static struct huff g_huff_ps_iid_df1, g_huff_ps_iid_dt1;
static struct huff g_huff_ps_iid_df0, g_huff_ps_iid_dt0;
static struct huff g_huff_ps_icc_df, g_huff_ps_icc_dt;
static struct huff g_huff_ps_ipd_df, g_huff_ps_ipd_dt;
static struct huff g_huff_ps_opd_df, g_huff_ps_opd_dt;
static int g_sbr_tab_ready;
/* QMF modulation tables */
static float g_qmf_ana_cos[32][64], g_qmf_ana_sin[32][64];
static float g_qmf_syn_cos[128][64], g_qmf_syn_sin[128][64];
static float g_qmf_syn32_cos[64][32], g_qmf_syn32_sin[64][32];
/* PS derived tables (spec formulas, init-computed) */
static float g_ps_ha[46][8][4], g_ps_hb[46][8][4];
static float g_ps_f20[8][8][2], g_ps_f34_0[12][8][2];
static float g_ps_f34_1[8][8][2], g_ps_f34_2[4][8][2];
static float g_ps_q_ap[2][50][3][2], g_ps_phi[2][50][2];
static float g_ps_pd_re[512], g_ps_pd_im[512];

static void sbr_tables_init(void)
{
    int i, k;
    if (g_sbr_tab_ready)
        return;
    g_sbr_tab_ready = 1;
    huff_build(&g_huff_sbr_env_t15,
               sbr_t_huffman_env_1_5dB_codes,
               sbr_t_huffman_env_1_5dB_bits, 121);
    huff_build(&g_huff_sbr_env_f15,
               sbr_f_huffman_env_1_5dB_codes,
               sbr_f_huffman_env_1_5dB_bits, 121);
    huff_build(&g_huff_sbr_env_t15b,
               sbr_t_huffman_env_bal_1_5dB_codes,
               sbr_t_huffman_env_bal_1_5dB_bits, 49);
    huff_build(&g_huff_sbr_env_f15b,
               sbr_f_huffman_env_bal_1_5dB_codes,
               sbr_f_huffman_env_bal_1_5dB_bits, 49);
    huff_build(&g_huff_sbr_env_t30,
               sbr_t_huffman_env_3_0dB_codes,
               sbr_t_huffman_env_3_0dB_bits, 63);
    huff_build(&g_huff_sbr_env_f30,
               sbr_f_huffman_env_3_0dB_codes,
               sbr_f_huffman_env_3_0dB_bits, 63);
    huff_build(&g_huff_sbr_env_t30b,
               sbr_t_huffman_env_bal_3_0dB_codes,
               sbr_t_huffman_env_bal_3_0dB_bits, 25);
    huff_build(&g_huff_sbr_env_f30b,
               sbr_f_huffman_env_bal_3_0dB_codes,
               sbr_f_huffman_env_bal_3_0dB_bits, 25);
    huff_build(&g_huff_sbr_noise_t,
               sbr_t_huffman_noise_3_0dB_codes,
               sbr_t_huffman_noise_3_0dB_bits, 63);
    huff_build(&g_huff_sbr_noise_tb,
               sbr_t_huffman_noise_bal_3_0dB_codes,
               sbr_t_huffman_noise_bal_3_0dB_bits, 25);
    huff_build(&g_huff_ps_iid_df1, ps_huff_iid_df1_codes,
               ps_huff_iid_df1_bits, 61);
    huff_build(&g_huff_ps_iid_dt1, ps_huff_iid_dt1_codes,
               ps_huff_iid_dt1_bits, 61);
    huff_build(&g_huff_ps_iid_df0, ps_huff_iid_df0_codes,
               ps_huff_iid_df0_bits, 29);
    huff_build(&g_huff_ps_iid_dt0, ps_huff_iid_dt0_codes,
               ps_huff_iid_dt0_bits, 29);
    huff_build(&g_huff_ps_icc_df, ps_huff_icc_df_codes,
               ps_huff_icc_df_bits, 15);
    huff_build(&g_huff_ps_icc_dt, ps_huff_icc_dt_codes,
               ps_huff_icc_dt_bits, 15);
    huff_build(&g_huff_ps_ipd_df, ps_huff_ipd_df_codes,
               ps_huff_ipd_df_bits, 8);
    huff_build(&g_huff_ps_ipd_dt, ps_huff_ipd_dt_codes,
               ps_huff_ipd_dt_bits, 8);
    huff_build(&g_huff_ps_opd_df, ps_huff_opd_df_codes,
               ps_huff_opd_df_bits, 8);
    huff_build(&g_huff_ps_opd_dt, ps_huff_opd_dt_codes,
               ps_huff_opd_dt_bits, 8);
    for (k = 0; k < 32; k++)
        for (i = 0; i < 64; i++) {
            double ph = M_PI / 64.0 * (2 * k + 1) * i;
            g_qmf_ana_cos[k][i] = (float)cos(ph);
            g_qmf_ana_sin[k][i] = (float)sin(ph);
        }
    for (i = 0; i < 128; i++)
        for (k = 0; k < 64; k++) {
            double ph = M_PI / 128.0 * (2 * k + 1) * i;
            g_qmf_syn_cos[i][k] = (float)cos(ph);
            g_qmf_syn_sin[i][k] = (float)sin(ph);
        }
    for (i = 0; i < 64; i++)
        for (k = 0; k < 32; k++) {
            double ph = M_PI / 64.0 * (2 * k + 1) * i;
            g_qmf_syn32_cos[i][k] = (float)cos(ph);
            g_qmf_syn32_sin[i][k] = (float)sin(ph);
        }
    /* PS derived tables: spec formulas over the
       constants in sbrtab.h */
    {
        int iid, icc, q, nn, m, pd0, pd1, pd2;
        static const float ipd_sin[8] = {
            0, 0.70710678f, 1, 0.70710678f,
            0, -0.70710678f, -1, -0.70710678f
        };
        static const float ipd_cos[8] = {
            1, 0.70710678f, 0, -0.70710678f,
            -1, -0.70710678f, 0, 0.70710678f
        };
        for (pd0 = 0; pd0 < 8; pd0++)
            for (pd1 = 0; pd1 < 8; pd1++)
                for (pd2 = 0; pd2 < 8; pd2++) {
                    float re = 0.25f * ipd_cos[pd0] +
                               0.5f * ipd_cos[pd1] +
                               ipd_cos[pd2];
                    float im = 0.25f * ipd_sin[pd0] +
                               0.5f * ipd_sin[pd1] +
                               ipd_sin[pd2];
                    float mag = 1.0f / sqrt(re * re +
                                             im * im);
                    g_ps_pd_re[pd0 * 64 + pd1 * 8 + pd2] =
                        re * mag;
                    g_ps_pd_im[pd0 * 64 + pd1 * 8 + pd2] =
                        im * mag;
                }
        for (iid = 0; iid < 46; iid++) {
            float cc = ps_iid_dequant[iid];
            float c1 = 1.41421356f /
                       sqrt(1.0f + cc * cc);
            float c2 = cc * c1;
            for (icc = 0; icc < 8; icc++) {
                float alpha = 0.5f * ps_acos_icc_invq[icc];
                float beta = alpha * (c1 - c2) *
                             0.70710678f;
                float rho, mu, gamma;
                g_ps_ha[iid][icc][0] =
                    c2 * cos(beta + alpha);
                g_ps_ha[iid][icc][1] =
                    c1 * cos(beta - alpha);
                g_ps_ha[iid][icc][2] =
                    c2 * sin(beta + alpha);
                g_ps_ha[iid][icc][3] =
                    c1 * sin(beta - alpha);
                rho = ps_icc_invq[icc] > 0.05f
                    ? ps_icc_invq[icc] : 0.05f;
                alpha = 0.5f * atan2(2.0f * cc * rho,
                                      cc * cc - 1.0f);
                mu = cc + 1.0f / cc;
                mu = sqrt(1.0f + (4 * rho * rho - 4) /
                           (mu * mu));
                gamma = atan(sqrt((1.0f - mu) /
                                    (1.0f + mu)));
                if (alpha < 0)
                    alpha += (float)(M_PI / 2);
                g_ps_hb[iid][icc][0] = 1.41421356f *
                    cos(alpha) * cos(gamma);
                g_ps_hb[iid][icc][1] = 1.41421356f *
                    sin(alpha) * cos(gamma);
                g_ps_hb[iid][icc][2] = -1.41421356f *
                    sin(alpha) * sin(gamma);
                g_ps_hb[iid][icc][3] = 1.41421356f *
                    cos(alpha) * sin(gamma);
            }
        }
        /* hybrid filters from prototypes */
        {
            struct { float (*f)[8][2]; const float *p;
                     int bands; } hf[4];
            hf[0].f = g_ps_f20;   hf[0].p = ps_proto_g0_Q8;
            hf[0].bands = 8;
            hf[1].f = g_ps_f34_0; hf[1].p = ps_proto_g0_Q12;
            hf[1].bands = 12;
            hf[2].f = g_ps_f34_1; hf[2].p = ps_proto_g1_Q8;
            hf[2].bands = 8;
            hf[3].f = g_ps_f34_2; hf[3].p = ps_proto_g2_Q4;
            hf[3].bands = 4;
            for (i = 0; i < 4; i++)
                for (q = 0; q < hf[i].bands; q++)
                    for (nn = 0; nn < 7; nn++) {
                        double th = 2 * M_PI * (q + 0.5) *
                                    (nn - 6) / hf[i].bands;
                        hf[i].f[q][nn][0] =
                            (float)(hf[i].p[nn] * cos(th));
                        hf[i].f[q][nn][1] =
                            (float)(hf[i].p[nn] * -sin(th));
                    }
        }
        for (k = 0; k < 30; k++) {
            double fc = k < 10 ? ps_f_center_20[k] * 0.125
                               : k - 6.5;
            for (m = 0; m < 3; m++) {
                double th = -M_PI *
                    ps_frac_delay_links[m] * fc;
                g_ps_q_ap[0][k][m][0] = (float)cos(th);
                g_ps_q_ap[0][k][m][1] = (float)sin(th);
            }
            g_ps_phi[0][k][0] = (float)cos(
                -M_PI * PS_FRAC_DELAY_GAIN * fc);
            g_ps_phi[0][k][1] = (float)sin(
                -M_PI * PS_FRAC_DELAY_GAIN * fc);
        }
        for (k = 0; k < 50; k++) {
            double fc = k < 32 ? ps_f_center_34[k] / 24.0
                               : k - 26.5;
            for (m = 0; m < 3; m++) {
                double th = -M_PI *
                    ps_frac_delay_links[m] * fc;
                g_ps_q_ap[1][k][m][0] = (float)cos(th);
                g_ps_q_ap[1][k][m][1] = (float)sin(th);
            }
            g_ps_phi[1][k][0] = (float)cos(
                -M_PI * PS_FRAC_DELAY_GAIN * fc);
            g_ps_phi[1][k][1] = (float)sin(
                -M_PI * PS_FRAC_DELAY_GAIN * fc);
        }
    }
}

/* ---------- SBR band tables ---------- */
/* Spec formulas (ISO 14496-3 SBR derived tables):
   k0/k2 from start/stop freq, master table geometric
   (two regions when k2/k0 large) or linear, lo/noise/
   limiter tables, HF patch construction. */
static void sbr_make_widths(int *widths, int start,
                            int stop, int num)
{
    double base = pow((double)stop / start, 1.0 / num);
    double prod = start;
    int prev = start, k;
    for (k = 0; k < num - 1; k++) {
        int present;
        prod *= base;
        present = (int)(prod + 0.5);
        widths[k] = present - prev;
        prev = present;
    }
    widths[num - 1] = stop - prev;
}
static void sbr_sort_ints(int *a, int n)
{
    int i, j;
    for (i = 1; i < n; i++) {
        int v = a[i];
        for (j = i - 1; j >= 0 && a[j] > v; j--)
            a[j + 1] = a[j];
        a[j + 1] = v;
    }
}
static int sbr_make_bands(struct sbr_state *s, int fs_sbr)
{
    struct sbr_hdr *h = &s->hdr;
    struct sbr_bands *b = &s->bands;
    int row, k0, k2, i, temp, start_min, stop_min;
    if (fs_sbr == 16000) row = 0;
    else if (fs_sbr == 22050) row = 1;
    else if (fs_sbr == 24000) row = 2;
    else if (fs_sbr == 32000) row = 3;
    else if (fs_sbr == 44100 || fs_sbr == 48000 ||
             fs_sbr == 64000) row = 4;
    else if (fs_sbr >= 88200) row = 5;
    else if (fs_sbr < 22050) row = 0;
    else if (fs_sbr < 32000) row = 2;
    else row = 4;
    temp = fs_sbr < 32000 ? 3000
         : fs_sbr < 64000 ? 4000 : 5000;
    start_min = ((temp << 7) + (fs_sbr >> 1)) / fs_sbr;
    stop_min = ((temp << 8) + (fs_sbr >> 1)) / fs_sbr;
    k0 = start_min + sbr_offset[row][h->start_freq];
    if (h->stop_freq < 14) {
        int dk[13];
        k2 = stop_min;
        sbr_make_widths(dk, stop_min, 64, 13);
        sbr_sort_ints(dk, 13);
        for (i = 0; i < h->stop_freq; i++)
            k2 += dk[i];
    } else if (h->stop_freq == 14) {
        k2 = 2 * k0;
    } else {
        k2 = 3 * k0;
    }
    if (k2 > 64) k2 = 64;
    if (k0 < 1 || k2 <= k0 || k0 > 32)
        return MEDIA_ECORRUPT;
    b->k0 = k0;
    b->k2 = k2;
    /* master table */
    if (h->freq_scale == 0) {
        int dk = h->alter_scale + 1;
        int n_master = ((k2 - k0 + (dk & 2)) >> dk) << 1;
        int k2diff;
        if (n_master < 1 || n_master > 48)
            return MEDIA_ECORRUPT;
        for (i = 1; i <= n_master; i++)
            b->f_master[i] = (unsigned char)dk;
        k2diff = k2 - k0 - n_master * dk;
        if (k2diff < 0) {
            b->f_master[1]--;
            b->f_master[2] -= (k2diff < -1);
        } else if (k2diff) {
            b->f_master[n_master]++;
        }
        b->f_master[0] = (unsigned char)k0;
        for (i = 1; i <= n_master; i++)
            b->f_master[i] += b->f_master[i - 1];
        b->num_master = n_master;
    } else {
        int half_bands = 7 - h->freq_scale;
        int two_regions = 49 * k2 > 110 * k0;
        int k1 = two_regions ? 2 * k0 : k2;
        int num0 = (int)(half_bands *
                         log((double)k1 / k0) /
                         log(2.0) + 0.5) * 2;
        int widths[49];
        int vdk0_max;
        if (num0 < 2 || num0 > 48)
            return MEDIA_ECORRUPT;
        sbr_make_widths(widths + 1, k0, k1, num0);
        sbr_sort_ints(widths + 1, num0);
        vdk0_max = widths[num0];
        widths[0] = k0;
        for (i = 1; i <= num0; i++) {
            if (widths[i] <= 0)
                return MEDIA_ECORRUPT;
            widths[i] += widths[i - 1];
            b->f_master[i] = (unsigned char)widths[i];
        }
        b->f_master[0] = (unsigned char)k0;
        b->num_master = num0;
        if (two_regions) {
            double invwarp = h->alter_scale
                ? 0.7692307692307692 : 1.0;
            int num1 = (int)(half_bands * invwarp *
                             log((double)k2 / k1) /
                             log(2.0) + 0.5) * 2;
            int w1[49], vdk1_min;
            if (num1 < 2 || num0 + num1 > 48)
                return MEDIA_ECORRUPT;
            sbr_make_widths(w1 + 1, k1, k2, num1);
            vdk1_min = w1[1];
            for (i = 2; i <= num1; i++)
                if (w1[i] < vdk1_min)
                    vdk1_min = w1[i];
            if (vdk1_min < vdk0_max) {
                int change;
                sbr_sort_ints(w1 + 1, num1);
                change = vdk0_max - w1[1];
                if (change > (w1[num1] - w1[1]) >> 1)
                    change = (w1[num1] - w1[1]) >> 1;
                w1[1] += change;
                w1[num1] -= change;
            }
            sbr_sort_ints(w1 + 1, num1);
            w1[0] = k1;
            for (i = 1; i <= num1; i++) {
                if (w1[i] <= 0)
                    return MEDIA_ECORRUPT;
                w1[i] += w1[i - 1];
                b->f_master[num0 + i] =
                    (unsigned char)w1[i];
            }
            b->num_master = num0 + num1;
        }
    }
    if (h->xover_band > b->num_master)
        return MEDIA_ECORRUPT;
    b->kx = b->f_master[h->xover_band];
    b->num_hi = b->num_master - h->xover_band;
    for (i = 0; i <= b->num_hi; i++)
        b->f_hi[i] = b->f_master[h->xover_band + i];
    b->num_lo = (b->num_hi + 1) >> 1;
    b->f_lo[0] = b->f_hi[0];
    {
        int t = b->num_hi & 1;
        for (i = 1; i <= b->num_lo; i++)
            b->f_lo[i] = b->f_hi[2 * i - t];
    }
    /* noise bands */
    b->num_noise = (int)(h->noise_bands *
                         log((double)k2 / b->kx) /
                         log(2.0) + 0.5);
    if (b->num_noise < 1)
        b->num_noise = 1;
    if (b->num_noise > 5)
        return MEDIA_ECORRUPT;
    b->f_noise[0] = b->f_lo[0];
    {
        int t = 0;
        for (i = 1; i <= b->num_noise; i++) {
            t += (b->num_lo - t) /
                 (b->num_noise + 1 - i);
            b->f_noise[i] = b->f_lo[t];
        }
    }
    /* patch construction (spec fig.) */
    {
        int msb = k0, usb = b->kx, sb = 0, k, last_k = -1;
        int last_msb = -1;
        int goal_sb = ((1000 << 11) + (fs_sbr >> 1)) /
                      fs_sbr;
        if (goal_sb < b->kx + (k2 - b->kx)) {
            for (k = 0; b->f_master[k] < goal_sb; k++)
                ;
        } else
            k = b->num_master;
        b->num_patches = 0;
        do {
            int odd = 0, ii;
            if (k == last_k && msb == last_msb)
                return MEDIA_ECORRUPT;
            last_k = k;
            last_msb = msb;
            for (ii = k;
                 ii == k || sb > (k0 - 1 + msb - odd);
                 ii--) {
                sb = b->f_master[ii];
                odd = (sb + k0) & 1;
            }
            if (b->num_patches > 5)
                return MEDIA_ECORRUPT;
            {
                int width = sb - usb;
                if (width < 0)
                    width = 0;
                b->patch_bands[b->num_patches] =
                    (unsigned char)width;
                b->patch_source[b->num_patches] =
                    (unsigned char)(k0 - odd - width);
                b->patch_start[b->num_patches] =
                    (unsigned char)usb;
                if (width > 0) {
                    usb = sb;
                    msb = sb;
                    b->num_patches++;
                } else
                    msb = b->kx;
            }
            if (b->f_master[k] - sb < 3)
                k = b->num_master;
        } while (sb != k2);
        if (b->num_patches > 1 &&
            b->patch_bands[b->num_patches - 1] < 3)
            b->num_patches--;
    }
    /* limiter bands */
    if (h->limiter_bands > 0) {
        static const float warped[3] = {
            1.3271517423385680f, 1.1850927709415821f,
            1.1198716040467591f
        };
        float warp = warped[h->limiter_bands - 1];
        int borders[8], table[40], n_tab, in, out, n_lim;
        borders[0] = b->kx;
        for (i = 1; i <= b->num_patches; i++)
            borders[i] = borders[i - 1] +
                         b->patch_bands[i - 1];
        for (i = 0; i <= b->num_lo; i++)
            table[i] = b->f_lo[i];
        n_tab = b->num_lo + 1;
        for (i = 1; i < b->num_patches; i++)
            table[n_tab++] = borders[i];
        sbr_sort_ints(table, n_tab);
        n_lim = b->num_lo + b->num_patches - 1;
        in = 1;
        out = 0;
        while (out < n_lim) {
            int in_border = 0, out_border = 0, j;
            for (j = 0; j <= b->num_patches; j++) {
                if (borders[j] == table[in])
                    in_border = 1;
                if (borders[j] == table[out])
                    out_border = 1;
            }
            if (table[in] >= table[out] * warp) {
                table[++out] = table[in++];
            } else if (table[in] == table[out] ||
                       !in_border) {
                in++;
                n_lim--;
            } else if (!out_border) {
                table[out] = table[in++];
                n_lim--;
            } else {
                table[++out] = table[in++];
            }
        }
        b->num_limiter = n_lim;
        for (i = 0; i <= n_lim; i++)
            b->f_limiter[i] = (unsigned char)table[i];
    } else {
        b->num_limiter = 1;
        b->f_limiter[0] = b->f_lo[0];
        b->f_limiter[1] = b->f_lo[b->num_lo];
    }
    /* per-hi-band noise/limiter membership */
    for (i = 0; i < b->num_hi; i++) {
        int lo = b->f_hi[i], j;
        b->noise_of_hi[i] = 0;
        for (j = 0; j < b->num_noise; j++)
            if (lo >= b->f_noise[j] &&
                lo < b->f_noise[j + 1])
                b->noise_of_hi[i] = (signed char)j;
        b->limiter_of_hi[i] = 0;
        for (j = 0; j < b->num_limiter; j++)
            if (lo >= b->f_limiter[j] &&
                lo < b->f_limiter[j + 1])
                b->limiter_of_hi[i] = (signed char)j;
    }
    s->bands_valid = 1;
    DBG("sbr: fs=%d k0=%d kx=%d k2=%d master=%d hi=%d "
        "lo=%d noise=%d lim=%d patches=%d\n",
        fs_sbr, b->k0, b->kx, b->k2, b->num_master,
        b->num_hi, b->num_lo, b->num_noise,
        b->num_limiter, b->num_patches);
    return 0;
}

/* ---------- SBR syntax ---------- */
static int sbr_parse_header(struct sbr_state *s,
                            struct bits *b)
{
    struct sbr_hdr *h = &s->hdr;
    h->amp_res = getbit(b);
    h->start_freq = getbits(b, 4);
    h->stop_freq = getbits(b, 4);
    h->xover_band = getbits(b, 3);
    getbits(b, 2); /* reserved */
    {
        int extra1 = getbit(b), extra2 = getbit(b);
        h->freq_scale = 2;
        h->alter_scale = 1;
        h->noise_bands = 2;
        h->limiter_bands = 2;
        h->limiter_gains = 2;
        h->interpol_freq = 1;
        h->smoothing_mode = 1;
        if (extra1) {
            h->freq_scale = getbits(b, 2);
            h->alter_scale = getbit(b);
            h->noise_bands = getbits(b, 2);
        }
        if (extra2) {
            h->limiter_bands = getbits(b, 2);
            h->limiter_gains = getbits(b, 2);
            h->interpol_freq = getbit(b);
            h->smoothing_mode = getbit(b);
        }
    }
    h->valid = 1;
    DBG("sbr hdr: amp_res=%d start=%d stop=%d xover=%d "
        "freq_scale=%d alter=%d noise_bands=%d "
        "lim_bands=%d lim_gains=%d interpol=%d smooth=%d\n",
        h->amp_res, h->start_freq, h->stop_freq,
        h->xover_band, h->freq_scale, h->alter_scale,
        h->noise_bands, h->limiter_bands,
        h->limiter_gains, h->interpol_freq,
        h->smoothing_mode);
    return b->over ? MEDIA_ECORRUPT : 0;
}

static int sbr_parse_grid(struct sbr_state *s,
                          struct bits *b,
                          struct sbr_frame_ch *fc)
{
    static const int ceil_log2_tab[6] = {0,1,2,2,3,3};
    int frame_class = getbits(b, 2);
    int i, pointer = 0;
    int abs_trail = 16;
    fc->amp_res = s->hdr.amp_res;
    if (frame_class == 0) { /* FIXFIX */
        fc->num_env = 1 << getbits(b, 2);
        if (fc->num_env > 4)
            return MEDIA_ECORRUPT;
        if (fc->num_env == 1)
            fc->amp_res = 0;
        fc->t_env[0] = 0;
        fc->t_env[fc->num_env] = 16;
        {
            int step = (16 + (fc->num_env >> 1)) /
                       fc->num_env;
            for (i = 0; i + 1 < fc->num_env; i++)
                fc->t_env[i + 1] = fc->t_env[i] + step;
        }
        {
            int fr = getbit(b);
            for (i = 0; i < fc->num_env; i++)
                fc->freq_res[i] = fr;
        }
    } else if (frame_class == 1) { /* FIXVAR */
        int num_rel;
        abs_trail += getbits(b, 2);
        num_rel = getbits(b, 2);
        fc->num_env = num_rel + 1;
        fc->t_env[0] = 0;
        fc->t_env[fc->num_env] = abs_trail;
        for (i = 0; i < num_rel; i++)
            fc->t_env[fc->num_env - 1 - i] =
                fc->t_env[fc->num_env - i] -
                2 * getbits(b, 2) - 2;
        pointer = getbits(b, ceil_log2_tab[fc->num_env]);
        for (i = 0; i < fc->num_env; i++)
            fc->freq_res[fc->num_env - 1 - i] = getbit(b);
    } else if (frame_class == 2) { /* VARFIX */
        int num_rel;
        fc->t_env[0] = getbits(b, 2);
        num_rel = getbits(b, 2);
        fc->num_env = num_rel + 1;
        fc->t_env[fc->num_env] = 16;
        for (i = 0; i < num_rel; i++)
            fc->t_env[i + 1] = fc->t_env[i] +
                               2 * getbits(b, 2) + 2;
        pointer = getbits(b, ceil_log2_tab[fc->num_env]);
        for (i = 0; i < fc->num_env; i++)
            fc->freq_res[i] = getbit(b);
    } else { /* VARVAR */
        int num_lead, num_trail;
        fc->t_env[0] = getbits(b, 2);
        abs_trail += getbits(b, 2);
        num_lead = getbits(b, 2);
        num_trail = getbits(b, 2);
        fc->num_env = num_lead + num_trail + 1;
        if (fc->num_env > 5)
            return MEDIA_ECORRUPT;
        fc->t_env[fc->num_env] = abs_trail;
        for (i = 0; i < num_lead; i++)
            fc->t_env[i + 1] = fc->t_env[i] +
                               2 * getbits(b, 2) + 2;
        for (i = 0; i < num_trail; i++)
            fc->t_env[fc->num_env - 1 - i] =
                fc->t_env[fc->num_env - i] -
                2 * getbits(b, 2) - 2;
        pointer = getbits(b, ceil_log2_tab[fc->num_env]);
        for (i = 0; i < fc->num_env; i++)
            fc->freq_res[i] = getbit(b);
    }
    fc->e_a = -1;
    if ((frame_class & 1) && pointer)
        fc->e_a = fc->num_env + 1 - pointer;
    else if (frame_class == 2 && pointer > 1)
        fc->e_a = pointer - 1;
    for (i = 1; i <= fc->num_env; i++)
        if (fc->t_env[i - 1] >= fc->t_env[i])
            return MEDIA_ECORRUPT;
    fc->num_noise_env = fc->num_env > 1 ? 2 : 1;
    fc->t_noise[0] = fc->t_env[0];
    fc->t_noise[fc->num_noise_env] = fc->t_env[fc->num_env];
    if (fc->num_noise_env > 1) {
        int idx;
        if (frame_class == 0)
            idx = fc->num_env >> 1;
        else if (frame_class & 1)
            idx = fc->num_env -
                  (pointer - 1 > 1 ? pointer - 1 : 1);
        else if (!pointer)
            idx = 1;
        else if (pointer == 1)
            idx = fc->num_env - 1;
        else
            idx = pointer - 1;
        if (idx < 0) idx = 0;
        if (idx > fc->num_env) idx = fc->num_env;
        fc->t_noise[1] = fc->t_env[idx];
    }
    return b->over ? MEDIA_ECORRUPT : 0;
}

static int sbr_parse_dtdf(struct sbr_frame_ch *fc,
                          struct bits *b)
{
    int l;
    for (l = 0; l < fc->num_env; l++)
        fc->df_env[l] = getbit(b);
    for (l = 0; l < fc->num_noise_env; l++)
        fc->df_noise[l] = getbit(b);
    return b->over ? MEDIA_ECORRUPT : 0;
}
static int sbr_parse_invf(struct sbr_state *s,
                          struct sbr_frame_ch *fc,
                          struct bits *b)
{
    int l;
    for (l = 0; l < s->bands.num_noise; l++)
        fc->invf_mode[l] = getbits(b, 2);
    return b->over ? MEDIA_ECORRUPT : 0;
}

/* envelope values for one channel (or coupled
   pair when fc2 != NULL: fc = envelope, fc2 = balance) */
static int sbr_parse_env(struct sbr_state *s,
                         struct bits *b,
                         struct sbr_frame_ch *fc,
                         struct sbr_frame_ch *fc2,
                         struct sbr_ch *st,
                         struct sbr_ch *st2, int which)
{
    struct sbr_bands *bd = &s->bands;
    int amp_res = fc->amp_res;
    int l, band;
    /* bs_amp_res=1: 3.0 dB steps; 0: 1.5 dB steps */
    const struct huff *book_t = amp_res
        ? &g_huff_sbr_env_t30 : &g_huff_sbr_env_t15;
    const struct huff *book_f = amp_res
        ? &g_huff_sbr_env_f30 : &g_huff_sbr_env_f15;
    const struct huff *book_tb = amp_res
        ? &g_huff_sbr_env_t30b : &g_huff_sbr_env_t15b;
    const struct huff *book_fb = amp_res
        ? &g_huff_sbr_env_f30b : &g_huff_sbr_env_f15b;
    int env_offset = amp_res ? 31 : 60;
    int bal_offset = amp_res ? 12 : 24;
    int *df_env = which ? fc2->df_env : fc->df_env;
    /* envelopes */
    for (l = 0; l < fc->num_env; l++) {
        int bands = fc->freq_res[l] ? bd->num_hi
                                     : bd->num_lo;
        if (!df_env[l]) { /* frequency delta */
            int v = 0;
            if (!which) {
            v = getbits(b, amp_res ? 6 : 7);
            fc->env_val[l][0] = (short)v;
            for (band = 1; band < bands; band++) {
                v += huff_decode(b, book_f) - env_offset;
                fc->env_val[l][band] = (short)v;
            }
            }
            if (fc2) {
                v = getbits(b, amp_res ? 5 : 6);
                fc2->env_val[l][0] = (short)v;
                for (band = 1; band < bands; band++) {
                    v += huff_decode(b, book_fb) -
                         bal_offset;
                    fc2->env_val[l][band] = (short)v;
                }
            }
        } else { /* time delta */
            if (!which)
            for (band = 0; band < bands; band++) {
                int prev;
                if (l > 0) {
                    int pb = fc->freq_res[l - 1]
                        ? bd->num_hi : bd->num_lo;
                    prev = pb == bands
                        ? fc->env_val[l - 1][band]
                        : fc->env_val[l - 1]
                            [bands > pb ? band / 2
                                        : band * 2];
                } else if (st->prev_env_valid) {
                    int pb = st->prev_env_bands;
                    prev = pb == bands
                        ? st->prev_env[band]
                        : st->prev_env[bands > pb
                                           ? band / 2
                                           : band * 2];
                } else {
                    prev = 0;
                }
                fc->env_val[l][band] = (short)(
                    prev + huff_decode(b, book_t) -
                    env_offset);
            }
            if (fc2) {
                for (band = 0; band < bands; band++) {
                    int prev;
                    if (l > 0) {
                        int pb = fc->freq_res[l - 1]
                            ? bd->num_hi : bd->num_lo;
                        prev = pb == bands
                            ? fc2->env_val[l - 1][band]
                            : fc2->env_val[l - 1]
                                [bands > pb ? band / 2
                                            : band * 2];
                    } else if (st2->prev_env_valid) {
                        int pb = st2->prev_env_bands;
                        prev = pb == bands
                            ? st2->prev_env[band]
                            : st2->prev_env[bands > pb
                                                ? band / 2
                                                : band * 2];
                    } else {
                        prev = 6;
                    }
                    fc2->env_val[l][band] = (short)(
                        prev + huff_decode(b, book_tb) -
                        bal_offset);
                }
            }
        }
    }
    return b->over ? MEDIA_ECORRUPT : 0;
}

static int sbr_parse_noise(struct sbr_state *s,
                           struct bits *b,
                           struct sbr_frame_ch *fc,
                           struct sbr_frame_ch *fc2,
                           struct sbr_ch *st,
                           struct sbr_ch *st2, int which)
{
    struct sbr_bands *bd = &s->bands;
    int l, band;
    int *df_noise = which ? fc2->df_noise : fc->df_noise;
    for (l = 0; l < fc->num_noise_env; l++) {
        if (!df_noise[l]) {
            int v = 0;
            if (!which) {
            v = getbits(b, 5);
            fc->noise_val[l][0] = (short)v;
            for (band = 1; band < bd->num_noise; band++) {
                v += huff_decode(b,
                                 &g_huff_sbr_env_f30) - 31;
                fc->noise_val[l][band] = (short)v;
            }
            }
            if (fc2) {
                v = getbits(b, 5);
                fc2->noise_val[l][0] = (short)v;
                for (band = 1; band < bd->num_noise;
                     band++) {
                    v += huff_decode(
                             b, &g_huff_sbr_env_f30b) - 12;
                    fc2->noise_val[l][band] = (short)v;
                }
            }
        } else {
            if (!which)
            for (band = 0; band < bd->num_noise; band++) {
                int prev = l > 0
                    ? fc->noise_val[l - 1][band]
                    : (st->prev_noise_bands ==
                               bd->num_noise
                           ? st->prev_noise[band] : 0);
                fc->noise_val[l][band] = (short)(
                    prev +
                    huff_decode(b, &g_huff_sbr_noise_t) -
                    31);
            }
            if (fc2) {
                for (band = 0; band < bd->num_noise;
                     band++) {
                    int prev = l > 0
                        ? fc2->noise_val[l - 1][band]
                        : (st2->prev_noise_bands ==
                                   bd->num_noise
                               ? st2->prev_noise[band]
                               : 3);
                    fc2->noise_val[l][band] = (short)(
                        prev + huff_decode(
                                   b,
                                   &g_huff_sbr_noise_tb) -
                        12);
                }
            }
        }
    }
    return b->over ? MEDIA_ECORRUPT : 0;
}

static int sbr_parse_harmonic(struct sbr_bands *bd,
                              struct bits *b,
                              struct sbr_frame_ch *fc)
{
    int i;
    fc->harmonic_flag = getbit(b);
    memset(fc->harmonic, 0, sizeof(fc->harmonic));
    if (fc->harmonic_flag)
        for (i = 0; i < bd->num_hi; i++)
            fc->harmonic[i] = (unsigned char)getbit(b);
    return b->over ? MEDIA_ECORRUPT : 0;
}

/* extended data: capture PS payload if present */
static int sbr_parse_extended(struct sbr_state *s,
                              struct bits *b, int end_bit)
{
    int extended = getbit(b);
    DBG("sbr ext: flag=%d pos=%d end=%d over=%d\n",
        extended, b->pos, end_bit, b->over);
    s->ps_data = 0;
    s->ps_bits = 0;
    if (!extended)
        return 0;
    {
        int cnt = getbits(b, 4);
        int ext_end;
        if (cnt == 15)
            cnt += getbits(b, 8);
        ext_end = b->pos + cnt * 8;
        DBG("sbr ext: cnt=%d ext_end=%d\n", cnt, ext_end);
        if (ext_end > end_bit + 8)
            ext_end = end_bit + 8;
        while (b->pos + 2 <= ext_end) {
            int id = getbits(b, 2);
            if (id == 2) { /* PS */
                s->ps_data = b->d;
                s->ps_bitpos = b->pos;
                s->ps_bits = ext_end - b->pos;
                DBG("sbr: PS data %d bits\n", s->ps_bits);
                b->pos = ext_end;
                break;
            } else {
                /* unknown extension: skip rest */
                DBG("sbr: unknown ext id=%d\n", id);
                b->pos = ext_end;
                break;
            }
        }
        b->pos = ext_end;
    }
    return b->over ? MEDIA_ECORRUPT : 0;
}

/* ---------- QMF ---------- */
/* analysis: 1024 core samples -> X_low[32 slots][32]
   stored in st->xlow_* with 2 history slots at [0..1],
   current frame slots at [2..33] */
static void sbr_qmf_analysis(struct sbr_ch *st,
                             const float *pcm /*1024*/)
{
    int l, k, i, m;
    memmove(&st->xlow_re[0][0], &st->xlow_re[32][0],
            2 * 32 * sizeof(float));
    memmove(&st->xlow_im[0][0], &st->xlow_im[32][0],
            2 * 32 * sizeof(float));
    for (l = 0; l < 32; l++) {
        float p[64];
        memmove(st->ana_buf + 32, st->ana_buf,
                288 * sizeof(float));
        for (i = 0; i < 32; i++)
            st->ana_buf[31 - i] = pcm[l * 32 + i];
        for (i = 0; i < 64; i++)
            p[i] = 0;
        for (m = 0; m < 5; m++) {
            float sgn = (m & 1) ? -1.0f : 1.0f;
            for (i = 0; i < 64; i++)
                p[i] += sgn * st->ana_buf[64 * m + i] *
                        sbr_qmf_window[2 * (64 * m + i)];
        }
        for (k = 0; k < 32; k++) {
            float re = 0, im = 0;
            for (i = 0; i < 64; i++) {
                re += p[i] * g_qmf_ana_cos[k][i];
                im += p[i] * g_qmf_ana_sin[k][i];
            }
            st->xlow_re[2 + l][k] = re;
            st->xlow_im[2 + l][k] = im;
        }
    }
}

/* synthesis 64-band: X[32 slots][64 bands] -> 2048 */
static void sbr_qmf_synthesis64(struct sbr_ch *st,
                                float Xre[32][64],
                                float Xim[32][64],
                                float *out /*2048*/)
{
    int l, i, k, nn;
    for (l = 0; l < 32; l++) {
        float *v = st->syn_v[st->syn_slot % 10];
        for (i = 0; i < 128; i++) {
            float acc = 0;
            for (k = 0; k < 64; k++)
                acc += Xre[l][k] * g_qmf_syn_cos[i][k] -
                       Xim[l][k] * g_qmf_syn_sin[i][k];
            v[i] = acc;
        }
        for (i = 0; i < 64; i++) {
            float acc = 0;
            for (nn = 0; nn < 10; nn++) {
                const float *vv =
                    st->syn_v[(st->syn_slot - nn + 100) %
                              10];
                float sgn = ((nn / 2) & 1) ? -1.0f : 1.0f;
                acc += sgn * sbr_qmf_window[64 * nn + i] *
                       vv[i + 64 * (nn & 1)];
            }
            out[l * 64 + i] = acc * (-1.0f / 32.0f);
        }
        st->syn_slot++;
    }
}

/* synthesis 32-band (downsampled): X[32][32] -> 1024 */
static void sbr_qmf_synthesis32(struct sbr_ch *st,
                                float Xre[32][64],
                                float Xim[32][64],
                                float *out /*1024*/)
{
    int l, i, k, nn;
    for (l = 0; l < 32; l++) {
        float *v = st->syn_v[st->syn_slot % 10];
        for (i = 0; i < 64; i++) {
            float acc = 0;
            for (k = 0; k < 32; k++)
                acc += Xre[l][k] *
                           g_qmf_syn32_cos[i][k] -
                       Xim[l][k] *
                           g_qmf_syn32_sin[i][k];
            v[i] = acc;
        }
        for (i = 0; i < 32; i++) {
            float acc = 0;
            for (nn = 0; nn < 10; nn++) {
                const float *vv =
                    st->syn_v[(st->syn_slot - nn + 100) %
                              10];
                float sgn = ((nn / 2) & 1) ? -1.0f : 1.0f;
                acc += sgn *
                       sbr_qmf_window[2 * (32 * nn + i)] *
                       vv[i + 32 * (nn & 1)];
            }
            out[l * 32 + i] = acc * (-1.0f / 32.0f);
        }
        st->syn_slot++;
    }
}

#define SBR_ENV_SCALE (1.0/(1<<26))
#define SBR_NOISE_SCALE 1.0
/* ---------- HF generation + envelope adjustment --- */
/* Xre/Xim: [32 slots][64 bands], low bands filled */
static float g_sbr_Xre[32][64], g_sbr_Xim[32][64];
static float g_sbr_Xre2[32][64], g_sbr_Xim2[32][64];

static double sbr_env_dequant(int amp_res, int v)
{
    /* E_orig = 2^(v/(amp_res?1:2)) * C, C calibrated
       to our QMF X scaling against ffmpeg amp ratio */
    return pow(2.0, v / (amp_res ? 1.0 : 2.0)) *
           SBR_ENV_SCALE;
}
static double sbr_noise_dequant(int v)
{
    /* Q_orig = 2^(6-v) * Cq (calibrated) */
    return pow(2.0, 6.0 - v) * SBR_NOISE_SCALE;
}

static void sbr_hf_generate(struct sbr_state *s,
                            struct sbr_ch *st,
                            struct sbr_frame_ch *fc,
                            float Xre[32][64],
                            float Xim[32][64])
{
    struct sbr_bands *bd = &s->bands;
    int k, l, p;
    /* inverse filtering coefficients per source band */
    static float alpha0_re[32], alpha0_im[32];
    static float alpha1_re[32], alpha1_im[32];
    static const float chirp_tab[4] = {
        0.0f, 0.75f, 0.9f, 0.98f
    };
    {
        int nb2;
        for (nb2 = 0; nb2 < bd->num_noise; nb2++) {
            float new_bw;
            int cur = fc->invf_mode[nb2];
            int prev = st->prev_invf_valid
                ? st->prev_invf[nb2] : cur;
            if (cur + prev == 1)
                new_bw = 0.6f;
            else
                new_bw = chirp_tab[cur];
            if (new_bw < st->bw_array[nb2])
                new_bw = 0.75f * new_bw +
                         0.25f * st->bw_array[nb2];
            else
                new_bw = 0.90625f * new_bw +
                         0.09375f * st->bw_array[nb2];
            st->bw_array[nb2] = new_bw < 0.015625f
                ? 0.0f : new_bw;
        }
    }
    for (k = 0; k < 32; k++) {
        alpha0_re[k] = alpha0_im[k] = 0;
        alpha1_re[k] = alpha1_im[k] = 0;
    }
    for (k = 0; k < bd->k0 && k < 32; k++) {
        double phi00 = 0, phi11 = 0;
        double phi01_re = 0, phi01_im = 0;
        double phi02_re = 0, phi02_im = 0;
        double det, chirp;
        int mode, nb;
        for (l = 2; l < 34; l++) {
            double x0r = st->xlow_re[l][k];
            double x0i = st->xlow_im[l][k];
            double x1r = st->xlow_re[l - 1][k];
            double x1i = st->xlow_im[l - 1][k];
            double x2r = st->xlow_re[l - 2][k];
            double x2i = st->xlow_im[l - 2][k];
            phi00 += x0r * x0r + x0i * x0i;
            phi11 += x1r * x1r + x1i * x1i;
            phi01_re += x0r * x1r + x0i * x1i;
            phi01_im += x0i * x1r - x0r * x1i;
            phi02_re += x0r * x2r + x0i * x2i;
            phi02_im += x0i * x2r - x0r * x2i;
        }
        /* noise band containing k (approx via hi map
           of nearest hi band) */
        nb = 0;
        {
            int hi = 0, j;
            for (j = 0; j < bd->num_hi; j++)
                if (bd->f_hi[j] <= k)
                    hi = j;
            nb = bd->noise_of_hi[hi];
        }
        mode = fc->invf_mode[nb];
        chirp = st->bw_array[nb]; /* smoothed in
                                     env_adjust entry */
        if (chirp == 0)
            continue;
        det = phi00 * phi11 -
              (phi01_re * phi01_re + phi01_im * phi01_im);
        if (det <= 1e-9 * phi00 * phi11 || phi00 <= 0)
            continue;
        {
            /* a1 = -(phi01*phi11 - phi02*conj(phi01))/det
               a2 = -(phi02*phi00 - phi01*phi01)/det */
            double a1r = -(phi01_re * phi11 -
                           (phi02_re * phi01_re +
                            phi02_im * phi01_im)) / det;
            double a1i = -(phi01_im * phi11 -
                           (phi02_im * phi01_re -
                            phi02_re * phi01_im)) / det;
            double a2r = -(phi02_re * phi00 -
                           (phi01_re * phi01_re -
                            phi01_im * phi01_im)) / det;
            double a2i = -(phi02_im * phi00 -
                           2 * phi01_re * phi01_im) / det;
            if (a1r * a1r + a1i * a1i >= 16.0 ||
                a2r * a2r + a2i * a2i >= 16.0) {
                a1r = a1i = a2r = a2i = 0;
            }
            alpha0_re[k] = (float)(a1r * chirp);
            alpha0_im[k] = (float)(a1i * chirp);
            alpha1_re[k] = (float)(a2r * chirp * chirp);
            alpha1_im[k] = (float)(a2i * chirp * chirp);
        }
    }
    /* copy patches with inverse filtering */
    for (p = 0; p < bd->num_patches; p++) {
        int start = bd->patch_start[p];
        int width = bd->patch_bands[p];
        int source = bd->patch_source[p];
        int kk;
        for (kk = 0; kk < width; kk++) {
            int dst = start + kk;
            int src = source + kk;
            if (dst >= 64 || src >= 32)
                continue;
            for (l = 0; l < 32; l++) {
                float x0r = st->xlow_re[2 + l][src];
                float x0i = st->xlow_im[2 + l][src];
                float x1r = st->xlow_re[1 + l][src];
                float x1i = st->xlow_im[1 + l][src];
                float x2r = st->xlow_re[l][src];
                float x2i = st->xlow_im[l][src];
                Xre[l][dst] = x0r +
                    alpha0_re[src] * x1r -
                    alpha0_im[src] * x1i +
                    alpha1_re[src] * x2r -
                    alpha1_im[src] * x2i;
                Xim[l][dst] = x0i +
                    alpha0_re[src] * x1i +
                    alpha0_im[src] * x1r +
                    alpha1_re[src] * x2i +
                    alpha1_im[src] * x2r;
            }
        }
    }
}

/* envelope adjustment + noise/sine addition.
   Spec gain calculation per subband: temp=E/(1+Q),
   q_m=sqrt(temp*Q), s_m=sqrt(temp*s_index),
   gain=sqrt(E/((1+e_curr)*(1+Q*delta))) or with
   sine present sqrt(E*Q/((1+e_curr)*(1+Q)));
   limiter caps gain/q_m per limiter band, then a
   capped gain boost restores band energy.
   bal_env/bal_noise: coupled balance multipliers
   (NULL = unity). */
static void sbr_env_adjust(struct sbr_state *s,
                           struct sbr_ch *st,
                           struct sbr_frame_ch *fc,
                           float Xre[32][64],
                           float Xim[32][64],
                           const double *bal_env,
                           const double *bal_noise)
{
    struct sbr_bands *bd = &s->bands;
    int amp_res = fc->amp_res;
    int l, band, k, slot;
    static const float limgain[4] = {
        0.70795f, 1.0f, 1.41254f, 1e10f
    };
    static const float h_smooth[5] = {
        0.33333333333333f, 0.30150283239582f,
        0.21816949906249f, 0.11516383427084f,
        0.03183050093751f
    };
    int h_sl = s->hdr.smoothing_mode ? 0 : 4;
    /* per-envelope per-subband gain/q_m/s_m */
    static float gain[8][64], q_m[8][64], s_m[8][64];
    fc->e_a0 = (st->prev_e_a != st->prev_num_env &&
                st->started) ? 0 : -1;
    for (l = 0; l < fc->num_env; l++) {
        int bands = fc->freq_res[l] ? bd->num_hi
                                     : bd->num_lo;
        const unsigned char *fb = fc->freq_res[l]
            ? bd->f_hi : bd->f_lo;
        int t0 = fc->t_env[l] * 2;
        int t1 = fc->t_env[l + 1] * 2;
        int nenv = (fc->num_noise_env == 2 &&
                    fc->t_env[l] >= fc->t_noise[1]) ? 1 : 0;
        int delta = !(l == fc->e_a || l == fc->e_a0);
        static double e_orig[64], q_orig[64];
        static float e_curr[64];
        static unsigned char s_index[64];
        if (t0 < 0) t0 = 0;
        if (t1 > 32) t1 = 32;
        if (t1 <= t0) { t0 = 0; t1 = 32; }
        memset(s_index, 0, sizeof(s_index));
        if (fc->harmonic_flag)
            for (band = 0; band < bd->num_hi; band++)
                if (fc->harmonic[band]) {
                    int mid = (bd->f_hi[band] +
                               bd->f_hi[band + 1]) >> 1;
                    if (mid >= bd->kx && mid < bd->k2)
                        s_index[mid] = 1;
                }
        for (k = bd->kx; k < bd->k2 && k < 64; k++) {
            int hi = 0, j;
            double ec = 0;
            for (j = 0; j < bd->num_hi; j++)
                if (bd->f_hi[j] <= k)
                    hi = j;
            band = fc->freq_res[l] ? hi : hi / 2;
            if (band >= bands)
                band = bands - 1;
            (void)fb;
            e_orig[k] = sbr_env_dequant(
                amp_res, fc->env_val[l][band]);
            if (bal_env)
                e_orig[k] *= bal_env[l * 64 + band];
            {
                int nb = bd->noise_of_hi[hi];
                q_orig[k] = sbr_noise_dequant(
                    fc->noise_val[nenv][nb]);
                if (bal_noise)
                    q_orig[k] *= bal_noise[nenv * 8 + nb];
            }
            for (slot = t0; slot < t1; slot++)
                ec += (double)Xre[slot][k] * Xre[slot][k] +
                      (double)Xim[slot][k] * Xim[slot][k];
            e_curr[k] = (float)(ec / (t1 - t0));
        }
        for (k = bd->kx; k < bd->k2 && k < 64; k++) {
            double E = e_orig[k], Q = q_orig[k];
            double temp = E / (1.0 + Q);
            q_m[l][k] = (float)sqrt(temp * Q);
            s_m[l][k] = (float)sqrt(temp * s_index[k]);
            if (!s_index[k])
                gain[l][k] = (float)sqrt(
                    E / ((1.0 + e_curr[k]) *
                         (1.0 + Q * delta)));
            else
                gain[l][k] = (float)sqrt(
                    E * Q / ((1.0 + e_curr[k]) *
                             (1.0 + Q)));
        }
        /* limiter + boost per limiter band */
        {
            int lb;
            for (lb = 0; lb < bd->num_limiter; lb++) {
                double sum0 = 0, sum1 = 0, gain_max;
                double boost;
                for (k = bd->f_limiter[lb];
                     k < bd->f_limiter[lb + 1] && k < 64;
                     k++) {
                    if (k < bd->kx)
                        continue;
                    sum0 += e_orig[k];
                    sum1 += e_curr[k];
                }
                gain_max = limgain[s->hdr.limiter_gains] *
                    sqrt((1e-12 + sum0) / (1e-12 + sum1));
                if (gain_max > 100000.0)
                    gain_max = 100000.0;
                for (k = bd->f_limiter[lb];
                     k < bd->f_limiter[lb + 1] && k < 64;
                     k++) {
                    double qmax;
                    if (k < bd->kx)
                        continue;
                    qmax = gain[l][k] > 0
                        ? q_m[l][k] * gain_max / gain[l][k]
                        : q_m[l][k];
                    if (q_m[l][k] > qmax)
                        q_m[l][k] = (float)qmax;
                    if (gain[l][k] > gain_max)
                        gain[l][k] = (float)gain_max;
                }
                sum0 = sum1 = 0;
                for (k = bd->f_limiter[lb];
                     k < bd->f_limiter[lb + 1] && k < 64;
                     k++) {
                    if (k < bd->kx)
                        continue;
                    sum0 += e_orig[k];
                    sum1 += e_curr[k] * gain[l][k] *
                                gain[l][k] +
                            s_m[l][k] * s_m[l][k] +
                            ((delta && !s_m[l][k])
                                 ? q_m[l][k] * q_m[l][k]
                                 : 0);
                }
                boost = sqrt((1e-12 + sum0) /
                             (1e-12 + sum1));
                if (boost > 1.584893192)
                    boost = 1.584893192;
                for (k = bd->f_limiter[lb];
                     k < bd->f_limiter[lb + 1] && k < 64;
                     k++) {
                    if (k < bd->kx)
                        continue;
                    gain[l][k] *= (float)boost;
                    q_m[l][k] *= (float)boost;
                    s_m[l][k] *= (float)boost;
                }
            }
        }
    }
    /* apply per slot with optional gain smoothing;
       history of last 4 slot gains kept in st */
    for (slot = 0; slot < 32; slot++) {
        int env = fc->num_env - 1;
        for (l = 0; l < fc->num_env; l++)
            if (slot >= fc->t_env[l] * 2 &&
                slot < fc->t_env[l + 1] * 2)
                env = l;
        if (slot < fc->t_env[0] * 2)
            env = 0;
        for (k = bd->kx; k < bd->k2 && k < 64; k++) {
            float g = gain[env][k];
            float q = q_m[env][k];
            float sm = s_m[env][k];
            int transient = (env == fc->e_a ||
                             env == fc->e_a0);
            if (h_sl && !transient && st->started) {
                float gf = g * h_smooth[0];
                float qf = q * h_smooth[0];
                int j;
                for (j = 1; j <= 4; j++) {
                    int idx = slot - j;
                    float hg = idx >= 0
                        ? gain[env][k] : st->g_hist[4 + idx][k];
                    float hq = idx >= 0
                        ? q_m[env][k] : st->q_hist[4 + idx][k];
                    /* within-frame env changes are
                       approximated with current env */
                    gf += hg * h_smooth[j];
                    qf += hq * h_smooth[j];
                }
                g = gf;
                q = qf;
            }
            Xre[slot][k] *= g;
            Xim[slot][k] *= g;
            if (transient) {
                if (sm > 0) {
                    if ((k + slot) & 1)
                        Xim[slot][k] += sm;
                    else
                        Xre[slot][k] += sm;
                }
            } else {
                if (q > 0) {
                    unsigned int hsh = (unsigned int)(
                        st->noise_index * 2654435761u +
                        k * 40503u + slot * 65599u);
                    double ph = (hsh >> 8) *
                                (2.0 * M_PI / 16777216.0);
                    Xre[slot][k] += (float)(q * cos(ph));
                    Xim[slot][k] += (float)(q * sin(ph));
                }
                if (sm > 0) {
                    if ((k + slot) & 1)
                        Xim[slot][k] += sm;
                    else
                        Xre[slot][k] += sm;
                }
            }
        }
        st->noise_index++;
    }
    /* save gain history (last 4 slots, last env) */
    {
        int j;
        for (j = 0; j < 4; j++)
            for (k = 0; k < 64; k++) {
                st->g_hist[j][k] =
                    gain[fc->num_env - 1][k];
                st->q_hist[j][k] =
                    q_m[fc->num_env - 1][k];
            }
    }
    /* save prev envelope/noise/invf for time delta */
    {
        int bands = fc->freq_res[fc->num_env - 1]
            ? bd->num_hi : bd->num_lo;
        for (band = 0; band < bands; band++)
            st->prev_env[band] =
                fc->env_val[fc->num_env - 1][band];
        st->prev_env_bands = bands;
        st->prev_env_valid = 1;
        for (band = 0; band < bd->num_noise; band++) {
            st->prev_noise[band] =
                fc->noise_val[fc->num_noise_env - 1][band];
            st->prev_invf[band] = fc->invf_mode[band];
        }
        st->prev_noise_bands = bd->num_noise;
        st->prev_invf_valid = 1;
        st->prev_e_a = fc->e_a;
        st->prev_num_env = fc->num_env;
    }
    st->started = 1;
}

/* balance dequant for coupled channels:
   E_left = E * 2*bal/(1+bal)?? caller computes
   multipliers: left = bal/(1+bal)*2, right =
   1/(1+bal)*2 with bal = 2^((v-offset)/(2-amp_res)) */
static double sbr_balance_dequant(int amp_res, int v)
{
    /* returns temp2 = E_right / E_left;
       bal_q = 2*v, pan_offset = amp_res ? 12 : 24 */
    int pan = amp_res ? 12 : 24;
    return pow(2.0, (pan - 2.0 * v) /
                    (amp_res ? 1.0 : 2.0));
}

/* ---------- PS ---------- */
static int ps_parse(struct sbr_state *s, struct bits *b)
{
    struct ps_state *ps = &s->ps;
    static const int num_env_tab[2][4] = {
        {0, 1, 2, 4}, {1, 2, 3, 4}
    };
    static const int par_tab[6] = {10, 20, 34, 10, 20, 34};
    static const int ipd_tab[6] = {5, 11, 17, 5, 11, 17};
    int e, band, frame_class;
    if (getbit(b)) { /* enable_ps_header */
        ps->enable_iid = getbit(b);
        if (ps->enable_iid) {
            ps->iid_mode = getbits(b, 3);
            if (ps->iid_mode > 5)
                return MEDIA_ECORRUPT;
            ps->num_iid_bands = par_tab[ps->iid_mode];
            ps->num_ipd_bands = ipd_tab[ps->iid_mode];
        }
        ps->enable_icc = getbit(b);
        if (ps->enable_icc) {
            ps->icc_mode = getbits(b, 3);
            if (ps->icc_mode > 5)
                return MEDIA_ECORRUPT;
            ps->num_icc_bands = par_tab[ps->icc_mode];
        }
        ps->enable_ext = getbit(b);
    }
    frame_class = getbit(b);
    ps->num_env_old = ps->num_env;
    ps->num_env = num_env_tab[frame_class][getbits(b, 2)];
    ps->border[0] = -1;
    if (frame_class) {
        for (e = 1; e <= ps->num_env; e++)
            ps->border[e] = getbits(b, 5);
    } else {
        for (e = 1; e <= ps->num_env; e++)
            ps->border[e] = (e * 32 /
                             ps->num_env) - 1;
    }
    if (ps->enable_iid) {
        int fine = ps->iid_mode > 2;
        for (e = 0; e < ps->num_env; e++) {
            int dt = getbit(b);
            const struct huff *book = fine
                ? (dt ? &g_huff_ps_iid_dt1
                      : &g_huff_ps_iid_df1)
                : (dt ? &g_huff_ps_iid_dt0
                      : &g_huff_ps_iid_df0);
            int off = fine ? 30 : 14;
            int val = 0, prev_e = e ? e - 1
                : (ps->num_env_old ?
                   ps->num_env_old - 1 : 0);
            for (band = 0; band < ps->num_iid_bands;
                 band++) {
                if (dt)
                    val = ps->iid[prev_e][band] +
                          huff_decode(b, book) - off;
                else
                    val += huff_decode(b, book) - off;
                ps->iid[e][band] = (short)val;
            }
        }
    } else
        memset(ps->iid, 0, sizeof(ps->iid));
    if (ps->enable_icc) {
        for (e = 0; e < ps->num_env; e++) {
            int dt = getbit(b);
            const struct huff *book = dt
                ? &g_huff_ps_icc_dt : &g_huff_ps_icc_df;
            int val = 0, prev_e = e ? e - 1
                : (ps->num_env_old ?
                   ps->num_env_old - 1 : 0);
            for (band = 0; band < ps->num_icc_bands;
                 band++) {
                if (dt)
                    val = ps->icc[prev_e][band] +
                          huff_decode(b, book) - 7;
                else
                    val += huff_decode(b, book) - 7;
                ps->icc[e][band] = (short)val;
            }
        }
    } else
        memset(ps->icc, 0, sizeof(ps->icc));
    ps->ipdopd = 0;
    if (ps->enable_ext) {
        int cnt = getbits(b, 4);
        int ext_end;
        if (cnt == 15)
            cnt += getbits(b, 8);
        ext_end = b->pos + cnt * 8;
        while (ext_end - b->pos > 7) {
            int id = getbits(b, 2);
            if (id == 0) {
                ps->ipdopd = getbit(b);
                if (ps->ipdopd) {
                    for (e = 0; e < ps->num_env; e++) {
                        int dt, prev_e = e ? e - 1
                            : (ps->num_env_old ?
                               ps->num_env_old - 1 : 0);
                        int val = 0;
                        dt = getbit(b);
                        for (band = 0;
                             band < ps->num_ipd_bands;
                             band++) {
                            if (dt)
                                val = ps->ipd[prev_e]
                                             [band] +
                                      huff_decode(b,
                                          &g_huff_ps_ipd_dt);
                            else
                                val += huff_decode(b,
                                          &g_huff_ps_ipd_df);
                            ps->ipd[e][band] =
                                (short)(val & 7);
                        }
                        val = 0;
                        dt = getbit(b);
                        for (band = 0;
                             band < ps->num_ipd_bands;
                             band++) {
                            if (dt)
                                val = ps->opd[prev_e]
                                             [band] +
                                      huff_decode(b,
                                          &g_huff_ps_opd_dt);
                            else
                                val += huff_decode(b,
                                          &g_huff_ps_opd_df);
                            ps->opd[e][band] =
                                (short)(val & 7);
                        }
                    }
                }
                getbit(b); /* reserved */
            } else {
                break;
            }
        }
        b->pos = ext_end;
    }
    if (!ps->ipdopd) {
        memset(ps->ipd, 0, sizeof(ps->ipd));
        memset(ps->opd, 0, sizeof(ps->opd));
    }
    /* fake envelope if borders don't reach frame end */
    if (!ps->num_env ||
        ps->border[ps->num_env] < 31) {
        int src = ps->num_env ? ps->num_env - 1
                : ps->num_env_old - 1;
        if (src >= 0 && src != ps->num_env) {
            memcpy(ps->iid[ps->num_env], ps->iid[src],
                   sizeof(ps->iid[0]));
            memcpy(ps->icc[ps->num_env], ps->icc[src],
                   sizeof(ps->icc[0]));
            memcpy(ps->ipd[ps->num_env], ps->ipd[src],
                   sizeof(ps->ipd[0]));
            memcpy(ps->opd[ps->num_env], ps->opd[src],
                   sizeof(ps->opd[0]));
        }
        ps->num_env++;
        ps->border[ps->num_env] = 31;
    }
    DBG("ps: iid_mode=%d icc_mode=%d ipdopd=%d "
        "num_env=%d iid[0]=%d icc[0]=%d\n",
        ps->iid_mode, ps->icc_mode, ps->ipdopd,
        ps->num_env, ps->iid[0][0], ps->icc[0][0]);
    return b->over ? MEDIA_ECORRUPT : 0;
}

/* PS apply: mono X[32][64] -> L/R X (ISO 14496-3
   parametric stereo). Hybrid domain: 34-band config
   QMF0->12, QMF1->8, QMF2->4, QMF3->4, QMF4->4,
   QMF5..63 direct = 91; 20-band QMF0->6 (8-filter
   folded), QMF1->2, QMF2->2, QMF3..63 direct = 71.
   Hybrid analysis is the 13-tap symmetric complex
   filter (centre slot -6); synthesis sums subbands.
   Decorrelator: transient-gain-scaled allpass chain
   (3 links, fractional delay) / fixed delays.
   Stereo mixing matrix H interpolated per slot
   between envelopes. */
static float g_ps_hyb_re[32][PS_MAX_HYBRID];
static float g_ps_hyb_im[32][PS_MAX_HYBRID];
static float g_ps_dec_re[32][PS_MAX_HYBRID];
static float g_ps_dec_im[32][PS_MAX_HYBRID];
static float g_ps_hybL_re[32][PS_MAX_HYBRID];
static float g_ps_hybL_im[32][PS_MAX_HYBRID];
static float g_ps_hybR_re[32][PS_MAX_HYBRID];
static float g_ps_hybR_im[32][PS_MAX_HYBRID];

/* parameter-band remapping (spec tables) */
static void ps_map_10_20(short *dst, const short *src,
                         int full)
{
    int b = full ? 9 : 4;
    if (!full)
        dst[10] = 0;
    for (; b >= 0; b--)
        dst[2 * b + 1] = dst[2 * b] = src[b];
}
static void ps_map_10_34(short *dst, const short *src,
                         int full)
{
    if (full) {
        dst[33] = dst[32] = dst[31] = dst[30] =
            dst[29] = dst[28] = src[9];
        dst[27] = dst[26] = dst[25] = dst[24] = src[8];
        dst[23] = dst[22] = dst[21] = dst[20] = src[7];
        dst[19] = dst[18] = src[6];
        dst[17] = dst[16] = src[5];
    } else
        dst[16] = 0;
    dst[15] = dst[14] = dst[13] = dst[12] = src[4];
    dst[11] = dst[10] = src[3];
    dst[9] = dst[8] = dst[7] = dst[6] = src[2];
    dst[5] = dst[4] = dst[3] = src[1];
    dst[2] = dst[1] = dst[0] = src[0];
}
static void ps_map_20_34(short *dst, const short *src,
                         int full)
{
    if (full) {
        dst[33] = dst[32] = src[19];
        dst[31] = dst[30] = dst[29] = dst[28] = src[18];
        dst[27] = dst[26] = src[17];
        dst[25] = dst[24] = src[16];
        dst[23] = dst[22] = src[15];
        dst[21] = dst[20] = src[14];
        dst[19] = src[13];
        dst[18] = src[12];
        dst[17] = src[11];
    }
    dst[16] = src[10];
    dst[15] = dst[14] = src[9];
    dst[13] = dst[12] = src[8];
    dst[11] = src[7];
    dst[10] = src[6];
    dst[9] = dst[8] = src[5];
    dst[7] = dst[6] = src[4];
    dst[5] = src[3];
    dst[4] = (short)((src[2] + src[3]) / 2);
    dst[3] = src[2];
    dst[2] = src[1];
    dst[1] = (short)((src[0] + src[1]) / 2);
    dst[0] = src[0];
}
static void ps_map_34_20(short *dst, const short *src,
                         int full)
{
    dst[0] = (short)((2 * src[0] + src[1]) / 3);
    dst[1] = (short)((src[1] + 2 * src[2]) / 3);
    dst[2] = (short)((2 * src[3] + src[4]) / 3);
    dst[3] = (short)((src[4] + 2 * src[5]) / 3);
    dst[4] = (short)((src[6] + src[7]) / 2);
    dst[5] = (short)((src[8] + src[9]) / 2);
    dst[6] = src[10];
    dst[7] = src[11];
    dst[8] = (short)((src[12] + src[13]) / 2);
    dst[9] = (short)((src[14] + src[15]) / 2);
    dst[10] = src[16];
    if (full) {
        dst[11] = src[17];
        dst[12] = src[18];
        dst[13] = src[19];
        dst[14] = (short)((src[20] + src[21]) / 2);
        dst[15] = (short)((src[22] + src[23]) / 2);
        dst[16] = (short)((src[24] + src[25]) / 2);
        dst[17] = (short)((src[26] + src[27]) / 2);
        dst[18] = (short)((src[28] + src[29] + src[30] +
                           src[31]) / 4);
        dst[19] = (short)((src[32] + src[33]) / 2);
    }
}
static void ps_remap(short *dst, const short *src,
                     int num_par, int mode34, int full)
{
    int want = mode34 ? 34 : 20;
    if (num_par == want) {
        memcpy(dst, src, want * sizeof(short));
    } else if (mode34) {
        if (num_par == 10)
            ps_map_10_34(dst, src, full);
        else
            ps_map_20_34(dst, src, full);
    } else {
        if (num_par == 10)
            ps_map_10_20(dst, src, full);
        else
            ps_map_34_20(dst, src, full);
    }
}

/* one hybrid subband: 13-tap symmetric filter over
   in[0..12] (centre in[6]) */
static void ps_hyb_one(const float filt[8][2],
                       const float *in_re,
                       const float *in_im,
                       float *out_re, float *out_im)
{
    float re = filt[6][0] * in_re[6];
    float im = filt[6][0] * in_im[6];
    int j;
    for (j = 0; j < 6; j++) {
        float fr = filt[j][0], fi = filt[j][1];
        float ar = in_re[j], ai = in_im[j];
        float br = in_re[12 - j], bi = in_im[12 - j];
        re += fr * (ar + br) - fi * (ai - bi);
        im += fr * (ai + bi) + fi * (ar - br);
    }
    *out_re = re;
    *out_im = im;
}

static void ps_apply(struct sbr_state *s, int num_env,
                     int t_env[9],
                     float Xre[32][64], float Xim[32][64],
                     float Lre[32][64], float Lim[32][64],
                     float Rre[32][64], float Rim[32][64])
{
    struct ps_state *ps = &s->ps;
    int mode34 = ps->num_iid_bands == 34 ||
                 ps->num_icc_bands == 34;
    int n_hyb = mode34 ? 91 : 71;
    int n_par = mode34 ? 34 : 20;
    int n_ipd = mode34 ? 17 : 11;
    const signed char *k_to_i = mode34 ? ps_k_to_i_34
                                       : ps_k_to_i_20;
    int slot, k, e, b;
    (void)num_env;
    (void)t_env;
    if (ps->started && ps->prev_is34 != mode34) {
        /* config switch: reset decorrelator state */
        memset(ps->ap_state_re, 0, sizeof(ps->ap_state_re));
        memset(ps->ap_state_im, 0, sizeof(ps->ap_state_im));
        memset(ps->s_hist_re, 0, sizeof(ps->s_hist_re));
        memset(ps->s_hist_im, 0, sizeof(ps->s_hist_im));
        memset(ps->peak_decay_nrg, 0,
               sizeof(ps->peak_decay_nrg));
        memset(ps->power_smooth, 0,
               sizeof(ps->power_smooth));
        memset(ps->peak_decay_diff_smooth, 0,
               sizeof(ps->peak_decay_diff_smooth));
        memset(ps->ipd_hist, 0, sizeof(ps->ipd_hist));
        memset(ps->opd_hist, 0, sizeof(ps->opd_hist));
        ps->h_valid = 0;
    }
    ps->prev_is34 = mode34;
    /* ---- hybrid analysis ---- */
    {
        /* extended input for QMF 0..4: 12 history +
           32 current; output slot n centred at n-6 */
        static float ext_re[5][44], ext_im[5][44];
        int q;
        for (q = 0; q < 5; q++) {
            memcpy(ext_re[q], ps->hyb_hist_re[q],
                   12 * sizeof(float));
            memcpy(ext_im[q], ps->hyb_hist_im[q],
                   12 * sizeof(float));
            for (slot = 0; slot < 32; slot++) {
                ext_re[q][12 + slot] = Xre[slot][q];
                ext_im[q][12 + slot] = Xim[slot][q];
            }
            memcpy(ps->hyb_hist_re[q], ext_re[q] + 32,
                   12 * sizeof(float));
            memcpy(ps->hyb_hist_im[q], ext_im[q] + 32,
                   12 * sizeof(float));
        }
        for (slot = 0; slot < 32; slot++) {
            if (mode34) {
                int sub;
                for (sub = 0; sub < 12; sub++)
                    ps_hyb_one(g_ps_f34_0[sub],
                               ext_re[0] + slot,
                               ext_im[0] + slot,
                               &g_ps_hyb_re[slot][sub],
                               &g_ps_hyb_im[slot][sub]);
                for (sub = 0; sub < 8; sub++)
                    ps_hyb_one(g_ps_f34_1[sub],
                               ext_re[1] + slot,
                               ext_im[1] + slot,
                               &g_ps_hyb_re[slot][12 + sub],
                               &g_ps_hyb_im[slot][12 + sub]);
                for (sub = 0; sub < 4; sub++) {
                    ps_hyb_one(g_ps_f34_2[sub],
                               ext_re[2] + slot,
                               ext_im[2] + slot,
                               &g_ps_hyb_re[slot][20 + sub],
                               &g_ps_hyb_im[slot][20 + sub]);
                    ps_hyb_one(g_ps_f34_2[sub],
                               ext_re[3] + slot,
                               ext_im[3] + slot,
                               &g_ps_hyb_re[slot][24 + sub],
                               &g_ps_hyb_im[slot][24 + sub]);
                    ps_hyb_one(g_ps_f34_2[sub],
                               ext_re[4] + slot,
                               ext_im[4] + slot,
                               &g_ps_hyb_re[slot][28 + sub],
                               &g_ps_hyb_im[slot][28 + sub]);
                }
                for (k = 5; k < 64; k++) {
                    g_ps_hyb_re[slot][27 + k] =
                        Xre[slot][k];
                    g_ps_hyb_im[slot][27 + k] =
                        Xim[slot][k];
                }
            } else {
                float tre[8], tim[8];
                int sub;
                for (sub = 0; sub < 8; sub++)
                    ps_hyb_one(g_ps_f20[sub],
                               ext_re[0] + slot,
                               ext_im[0] + slot,
                               &tre[sub], &tim[sub]);
                g_ps_hyb_re[slot][0] = tre[6];
                g_ps_hyb_im[slot][0] = tim[6];
                g_ps_hyb_re[slot][1] = tre[7];
                g_ps_hyb_im[slot][1] = tim[7];
                g_ps_hyb_re[slot][2] = tre[0];
                g_ps_hyb_im[slot][2] = tim[0];
                g_ps_hyb_re[slot][3] = tre[1];
                g_ps_hyb_im[slot][3] = tim[1];
                g_ps_hyb_re[slot][4] = tre[2] + tre[5];
                g_ps_hyb_im[slot][4] = tim[2] + tim[5];
                g_ps_hyb_re[slot][5] = tre[3] + tre[4];
                g_ps_hyb_im[slot][5] = tim[3] + tim[4];
                /* QMF1/QMF2 -> 2 subbands each,
                   real symmetric filter */
                for (q = 1; q <= 2; q++) {
                    float re_in = ps_proto_g1_Q2[6] *
                                  ext_re[q][slot + 6];
                    float im_in = ps_proto_g1_Q2[6] *
                                  ext_im[q][slot + 6];
                    float re_op = 0, im_op = 0;
                    int j, base = q == 1 ? 6 : 8;
                    int rev = q == 1;
                    for (j = 1; j < 6; j += 2) {
                        re_op += ps_proto_g1_Q2[j] *
                            (ext_re[q][slot + j] +
                             ext_re[q][slot + 12 - j]);
                        im_op += ps_proto_g1_Q2[j] *
                            (ext_im[q][slot + j] +
                             ext_im[q][slot + 12 - j]);
                    }
                    g_ps_hyb_re[slot][base + rev] =
                        re_in + re_op;
                    g_ps_hyb_im[slot][base + rev] =
                        im_in + im_op;
                    g_ps_hyb_re[slot][base + !rev] =
                        re_in - re_op;
                    g_ps_hyb_im[slot][base + !rev] =
                        im_in - im_op;
                }
                for (k = 3; k < 64; k++) {
                    g_ps_hyb_re[slot][7 + k] =
                        Xre[slot][k];
                    g_ps_hyb_im[slot][7 + k] =
                        Xim[slot][k];
                }
            }
        }
    }
    /* ---- decorrelation ---- */
    {
        static float power[34][32];
        static float tgain[34][32];
        int ap_bands = mode34 ? 50 : 30;
        int short_band = mode34 ? 62 : 42;
        int cutoff = mode34 ? 32 : 10;
        memset(power, 0, sizeof(power));
        for (k = 0; k < n_hyb; k++) {
            int par = k_to_i[k];
            for (slot = 0; slot < 32; slot++) {
                float xr = g_ps_hyb_re[slot][k];
                float xi = g_ps_hyb_im[slot][k];
                power[par][slot] += xr * xr + xi * xi;
            }
        }
        for (b = 0; b < n_par; b++)
            for (slot = 0; slot < 32; slot++) {
                float decayed = 0.76592833836465f *
                                ps->peak_decay_nrg[b];
                float denom;
                if (power[b][slot] > decayed)
                    ps->peak_decay_nrg[b] =
                        power[b][slot];
                else
                    ps->peak_decay_nrg[b] = decayed;
                ps->power_smooth[b] += 0.25f *
                    (power[b][slot] -
                     ps->power_smooth[b]);
                ps->peak_decay_diff_smooth[b] += 0.25f *
                    (ps->peak_decay_nrg[b] -
                     power[b][slot] -
                     ps->peak_decay_diff_smooth[b]);
                denom = 1.5f *
                        ps->peak_decay_diff_smooth[b];
                tgain[b][slot] =
                    denom > ps->power_smooth[b]
                        ? ps->power_smooth[b] / denom
                        : 1.0f;
            }
        for (k = 0; k < n_hyb; k++) {
            int par = k_to_i[k];
            /* extended input history: 16 past + 32 */
            static float sre[48], sim[48];
            memcpy(sre, ps->s_hist_re[k],
                   16 * sizeof(float));
            memcpy(sim, ps->s_hist_im[k],
                   16 * sizeof(float));
            for (slot = 0; slot < 32; slot++) {
                sre[16 + slot] = g_ps_hyb_re[slot][k];
                sim[16 + slot] = g_ps_hyb_im[slot][k];
            }
            memcpy(ps->s_hist_re[k], sre + 32,
                   16 * sizeof(float));
            memcpy(ps->s_hist_im[k], sim + 32,
                   16 * sizeof(float));
            if (k < ap_bands) {
                static const float acoef[3] = {
                    0.65143905753106f,
                    0.56471812200776f,
                    0.48954165955695f
                };
                float g_decay = 1.0f -
                    0.05f * (float)(k - cutoff);
                float ag[3];
                int m;
                if (g_decay < 0)
                    g_decay = 0;
                if (g_decay > 1)
                    g_decay = 1;
                for (m = 0; m < 3; m++)
                    ag[m] = acoef[m] * g_decay;
                /* allpass link state history (apd),
                   8 past + 32 current */
                {
                    static float are[3][40], aim[3][40];
                    for (m = 0; m < 3; m++) {
                        memcpy(are[m],
                               ps->ap_state_re[k][m],
                               8 * sizeof(float));
                        memcpy(aim[m],
                               ps->ap_state_im[k][m],
                               8 * sizeof(float));
                    }
                    for (slot = 0; slot < 32; slot++) {
                        /* input delayed 2 slots,
                           fractional-delay rotation */
                        float xr = sre[16 + slot - 2];
                        float xi = sim[16 + slot - 2];
                        float pr = g_ps_phi[mode34][k][0];
                        float pi = g_ps_phi[mode34][k][1];
                        float inr = xr * pr - xi * pi;
                        float ini = xr * pi + xi * pr;
                        for (m = 0; m < 3; m++) {
                            int dly = 3 + m;
                            float lr = are[m]
                                [8 + slot - dly];
                            float li = aim[m]
                                [8 + slot - dly];
                            float qr = g_ps_q_ap[mode34]
                                                [k][m][0];
                            float qi = g_ps_q_ap[mode34]
                                                [k][m][1];
                            float outr = lr * qr -
                                         li * qi -
                                         ag[m] * inr;
                            float outi = lr * qi +
                                         li * qr -
                                         ag[m] * ini;
                            are[m][8 + slot] =
                                inr + ag[m] * outr;
                            aim[m][8 + slot] =
                                ini + ag[m] * outi;
                            inr = outr;
                            ini = outi;
                        }
                        g_ps_dec_re[slot][k] =
                            tgain[par][slot] * inr;
                        g_ps_dec_im[slot][k] =
                            tgain[par][slot] * ini;
                    }
                    for (m = 0; m < 3; m++) {
                        memcpy(ps->ap_state_re[k][m],
                               are[m] + 32,
                               8 * sizeof(float));
                        memcpy(ps->ap_state_im[k][m],
                               aim[m] + 32,
                               8 * sizeof(float));
                    }
                }
            } else {
                int dly = k < short_band ? 14 : 1;
                for (slot = 0; slot < 32; slot++) {
                    g_ps_dec_re[slot][k] =
                        tgain[par][slot] *
                        sre[16 + slot - dly];
                    g_ps_dec_im[slot][k] =
                        tgain[par][slot] *
                        sim[16 + slot - dly];
                }
            }
        }
    }
    /* ---- stereo mixing ---- */
    {
        /* H[env][par][2][4]: [0]=real, [1]=imag parts
           of (h11,h12,h21,h22) */
        static float H[6][34][2][4];
        short iid_m[5][34], icc_m[5][34];
        short ipd_m[5][34], opd_m[5][34];
        int fine = ps->iid_mode > 2;
        for (e = 0; e < ps->num_env; e++) {
            ps_remap(iid_m[e], ps->iid[e],
                     ps->num_iid_bands, mode34, 1);
            ps_remap(icc_m[e], ps->icc[e],
                     ps->num_icc_bands, mode34, 1);
            if (ps->ipdopd) {
                ps_remap(ipd_m[e], ps->ipd[e],
                         ps->num_ipd_bands, mode34, 0);
                ps_remap(opd_m[e], ps->opd[e],
                         ps->num_ipd_bands, mode34, 0);
            }
        }
        if (!ps->h_valid) {
            /* first frame: start from identity-ish
               H of first envelope (no interpolation
               ramp from garbage) */
            memset(ps->h_prev, 0, sizeof(ps->h_prev));
            for (b = 0; b < n_par; b++) {
                ps->h_prev[b][0][0] = 1.0f;
                ps->h_prev[b][0][3] = 1.0f;
            }
            ps->h_valid = 1;
        }
        for (e = 0; e < ps->num_env; e++) {
            for (b = 0; b < n_par; b++) {
                int iid_v = iid_m[e][b];
                int icc_v = icc_m[e][b];
                int ha_idx = iid_v + 7 +
                             (fine ? 23 : 0);
                const float *h;
                if (ha_idx < 0)
                    ha_idx = 0;
                if (ha_idx > 45)
                    ha_idx = 45;
                if (icc_v < 0)
                    icc_v = 0;
                if (icc_v > 7)
                    icc_v = 7;
                h = ps->icc_mode < 3
                        ? g_ps_ha[ha_idx][icc_v]
                        : g_ps_hb[ha_idx][icc_v];
                H[e][b][0][0] = h[0];
                H[e][b][0][1] = h[1];
                H[e][b][0][2] = h[2];
                H[e][b][0][3] = h[3];
                H[e][b][1][0] = H[e][b][1][1] =
                    H[e][b][1][2] = H[e][b][1][3] = 0;
                if (ps->ipdopd && b < n_ipd) {
                    int opd_idx = ps->opd_hist[b] * 8 +
                                  (opd_m[e][b] & 7);
                    int ipd_idx = ps->ipd_hist[b] * 8 +
                                  (ipd_m[e][b] & 7);
                    float opd_re = g_ps_pd_re[opd_idx];
                    float opd_im = g_ps_pd_im[opd_idx];
                    float ipd_re = g_ps_pd_re[ipd_idx];
                    float ipd_im = g_ps_pd_im[ipd_idx];
                    float adj_re = opd_re * ipd_re +
                                   opd_im * ipd_im;
                    float adj_im = opd_im * ipd_re -
                                   opd_re * ipd_im;
                    ps->opd_hist[b] = opd_idx & 0x3F;
                    ps->ipd_hist[b] = ipd_idx & 0x3F;
                    H[e][b][1][0] = h[0] * opd_im;
                    H[e][b][0][0] = h[0] * opd_re;
                    H[e][b][1][1] = h[1] * adj_im;
                    H[e][b][0][1] = h[1] * adj_re;
                    H[e][b][1][2] = h[2] * opd_im;
                    H[e][b][0][2] = h[2] * opd_re;
                    H[e][b][1][3] = h[3] * adj_im;
                    H[e][b][0][3] = h[3] * adj_re;
                }
            }
        }
        for (e = 0; e < ps->num_env; e++) {
            int start = ps->border[e] + 1;
            int stop = ps->border[e + 1] + 1;
            int len = stop - start;
            if (len <= 0)
                continue;
            for (k = 0; k < n_hyb; k++) {
                int par = k_to_i[k];
                float hcur[2][4], hstep[2][4];
                int i2, j2;
                for (i2 = 0; i2 < 2; i2++)
                    for (j2 = 0; j2 < 4; j2++) {
                        float from = e == 0
                            ? ps->h_prev[par][i2][j2]
                            : H[e - 1][par][i2][j2];
                        /* sign flip for imaginary part
                           in folded bands */
                        if (ps->ipdopd && i2 == 1 &&
                            ((mode34 && k >= 9 &&
                              k <= 13) ||
                             (!mode34 && k <= 1)))
                            from = -from;
                        hcur[i2][j2] = from;
                        hstep[i2][j2] =
                            (H[e][par][i2][j2] *
                                 ((ps->ipdopd && i2 == 1 &&
                                   ((mode34 && k >= 9 &&
                                     k <= 13) ||
                                    (!mode34 && k <= 1)))
                                      ? -1.0f : 1.0f) -
                             from) /
                            (float)len;
                    }
                for (slot = start; slot < stop; slot++) {
                    float sr = g_ps_hyb_re[slot][k];
                    float si = g_ps_hyb_im[slot][k];
                    float dr = g_ps_dec_re[slot][k];
                    float di = g_ps_dec_im[slot][k];
                    int i2, j2;
                    for (i2 = 0; i2 < 2; i2++)
                        for (j2 = 0; j2 < 4; j2++)
                            hcur[i2][j2] +=
                                hstep[i2][j2];
                    /* L = h11*s + h21*d,
                       R = h12*s + h22*d (complex H) */
                    g_ps_hybL_re[slot][k] =
                        hcur[0][0] * sr + hcur[0][2] * dr -
                        hcur[1][0] * si - hcur[1][2] * di;
                    g_ps_hybL_im[slot][k] =
                        hcur[0][0] * si + hcur[0][2] * di +
                        hcur[1][0] * sr + hcur[1][2] * dr;
                    g_ps_hybR_re[slot][k] =
                        hcur[0][1] * sr + hcur[0][3] * dr -
                        hcur[1][1] * si - hcur[1][3] * di;
                    g_ps_hybR_im[slot][k] =
                        hcur[0][1] * si + hcur[0][3] * di +
                        hcur[1][1] * sr + hcur[1][3] * dr;
                }
            }
        }
        for (b = 0; b < n_par; b++)
            memcpy(ps->h_prev[b],
                   H[ps->num_env - 1][b],
                   sizeof(ps->h_prev[b]));
    }
    /* ---- hybrid synthesis (subband sum) ---- */
    for (slot = 0; slot < 32; slot++) {
        int ch;
        for (ch = 0; ch < 2; ch++) {
            float (*hre)[PS_MAX_HYBRID] = ch
                ? g_ps_hybR_re : g_ps_hybL_re;
            float (*him)[PS_MAX_HYBRID] = ch
                ? g_ps_hybR_im : g_ps_hybL_im;
            float (*ore)[64] = ch ? Rre : Lre;
            float (*oim)[64] = ch ? Rim : Lim;
            int sub;
            if (mode34) {
                ore[slot][0] = ore[slot][1] =
                    ore[slot][2] = ore[slot][3] =
                    ore[slot][4] = 0;
                oim[slot][0] = oim[slot][1] =
                    oim[slot][2] = oim[slot][3] =
                    oim[slot][4] = 0;
                for (sub = 0; sub < 12; sub++) {
                    ore[slot][0] += hre[slot][sub];
                    oim[slot][0] += him[slot][sub];
                }
                for (sub = 0; sub < 8; sub++) {
                    ore[slot][1] += hre[slot][12 + sub];
                    oim[slot][1] += him[slot][12 + sub];
                }
                for (sub = 0; sub < 4; sub++) {
                    ore[slot][2] += hre[slot][20 + sub];
                    oim[slot][2] += him[slot][20 + sub];
                    ore[slot][3] += hre[slot][24 + sub];
                    oim[slot][3] += him[slot][24 + sub];
                    ore[slot][4] += hre[slot][28 + sub];
                    oim[slot][4] += him[slot][28 + sub];
                }
                for (k = 5; k < 64; k++) {
                    ore[slot][k] = hre[slot][27 + k];
                    oim[slot][k] = him[slot][27 + k];
                }
            } else {
                ore[slot][0] = hre[slot][0] +
                    hre[slot][1] + hre[slot][2] +
                    hre[slot][3] + hre[slot][4] +
                    hre[slot][5];
                oim[slot][0] = him[slot][0] +
                    him[slot][1] + him[slot][2] +
                    him[slot][3] + him[slot][4] +
                    him[slot][5];
                ore[slot][1] = hre[slot][6] +
                               hre[slot][7];
                oim[slot][1] = him[slot][6] +
                               him[slot][7];
                ore[slot][2] = hre[slot][8] +
                               hre[slot][9];
                oim[slot][2] = him[slot][8] +
                               him[slot][9];
                for (k = 3; k < 64; k++) {
                    ore[slot][k] = hre[slot][7 + k];
                    oim[slot][k] = him[slot][7 + k];
                }
            }
        }
    }
    ps->started = 1;
}

/* ---------- SBR frame processing ---------- */
/* Process one SBR payload for element at channel ch0
   (pair if is_pair). Core PCM in fo->pcm[ch0..],
   replaced by SBR output (2048 dual-rate or 1024
   downsampled samples); fo->nsamp set. PS expands a
   mono element to stereo (fo->nch bumped by caller
   via *ps_expanded). */
static int sbr_process_payload(struct aac_dec *d,
                               const unsigned char *data,
                               int bitpos, int count,
                               int ch0, int is_pair,
                               struct frame_out *fo,
                               int *ps_expanded)
{
    struct sbr_state *s = &g_sbr;
    struct bits b;
    static struct sbr_frame_ch fc0, fc1;
    int ext_type, header_flag, rc, end_bit;
    int coupling = 0, data_extra;
    *ps_expanded = 0;
    b.d = data;
    b.len = bitpos / 8 + count + 2;
    b.pos = bitpos;
    b.over = 0;
    end_bit = bitpos + count * 8;
#ifdef AAC_DEBUG
    {
        struct bits db = b;
        int i2;
        fprintf(stderr, "sbr: raw bits:");
        for (i2 = 0; i2 < count * 8; i2++)
            fprintf(stderr, "%d", getbit(&db));
        fprintf(stderr, "\n");
    }
#endif
    ext_type = getbits(&b, 4);
    if (ext_type == 14)
        getbits(&b, 10); /* SBR CRC, not verified */
    else if (ext_type != 13)
        return MEDIA_ECORRUPT;
    header_flag = getbit(&b);
    if (header_flag) {
        rc = sbr_parse_header(s, &b);
        if (rc)
            return rc;
        rc = sbr_make_bands(s, d->out_rate);
        if (rc)
            return rc;
    }
    if (!s->bands_valid)
        return MEDIA_ECORRUPT; /* SBR data before header */
    memset(&fc0, 0, sizeof(fc0));
    memset(&fc1, 0, sizeof(fc1));
    data_extra = getbit(&b);
    if (data_extra)
        getbits(&b, 4); /* reserved */
    if (is_pair) {
        coupling = getbit(&b);
        if (coupling) {
            rc = sbr_parse_grid(s, &b, &fc0);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            fc1 = fc0;
            rc = sbr_parse_dtdf(&fc0, &b);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_dtdf(&fc1, &b);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_invf(s, &fc0, &b);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            memcpy(fc1.invf_mode, fc0.invf_mode,
                   sizeof(fc0.invf_mode));
            rc = sbr_parse_env(s, &b, &fc0, 0,
                               &s->ch[ch0], 0, 0);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_noise(s, &b, &fc0, 0,
                                 &s->ch[ch0], 0, 0);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_env(s, &b, &fc0, &fc1,
                               &s->ch[ch0],
                               &s->ch[ch0 + 1], 1);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_noise(s, &b, &fc0, &fc1,
                                 &s->ch[ch0],
                                 &s->ch[ch0 + 1], 1);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_harmonic(&s->bands, &b, &fc0);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_harmonic(&s->bands, &b, &fc1);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
        } else {
            rc = sbr_parse_grid(s, &b, &fc0);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_grid(s, &b, &fc1);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_dtdf(&fc0, &b);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_dtdf(&fc1, &b);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_invf(s, &fc0, &b);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_invf(s, &fc1, &b);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_env(s, &b, &fc0, 0,
                               &s->ch[ch0], 0, 0);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_env(s, &b, &fc1, 0,
                               &s->ch[ch0 + 1], 0, 0);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_noise(s, &b, &fc0, 0,
                                 &s->ch[ch0], 0, 0);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_noise(s, &b, &fc1, 0,
                                 &s->ch[ch0 + 1], 0, 0);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_harmonic(&s->bands, &b, &fc0);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            rc = sbr_parse_harmonic(&s->bands, &b, &fc1);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
        }
    } else {
        rc = sbr_parse_grid(s, &b, &fc0);
        if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
        rc = sbr_parse_dtdf(&fc0, &b);
        if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
        rc = sbr_parse_invf(s, &fc0, &b);
        if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
        rc = sbr_parse_env(s, &b, &fc0, 0, &s->ch[ch0], 0, 0);
        if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
        rc = sbr_parse_noise(s, &b, &fc0, 0,
                             &s->ch[ch0], 0, 0);
        if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
        rc = sbr_parse_harmonic(&s->bands, &b, &fc0);
        if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
    }
    rc = sbr_parse_extended(s, &b, end_bit);
    if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
#ifdef AAC_DEBUG
    {
        int i2;
        fprintf(stderr, "sbr: df_env=%d df_noise=%d env:",
                fc0.df_env[0], fc0.df_noise[0]);
        for (i2 = 0; i2 < 12; i2++)
            fprintf(stderr, " %d", fc0.env_val[0][i2]);
        fprintf(stderr, " bal:");
        for (i2 = 0; i2 < 12; i2++)
            fprintf(stderr, " %d", fc1.env_val[0][i2]);
        fprintf(stderr, " noise:");
        for (i2 = 0; i2 < 4; i2++)
            fprintf(stderr, " %d/%d", fc0.noise_val[0][i2],
                    fc1.noise_val[0][i2]);
        fprintf(stderr, "\n");
    }
#endif
    DBG("sbr: hdr_flag=%d data_extra=%d harm=%d "
        "freq_res=%d env0=%d noise0=%d invf0=%d\n",
        header_flag, data_extra, fc0.harmonic_flag,
        fc0.freq_res[0], fc0.env_val[0][0],
        fc0.noise_val[0][0], fc0.invf_mode[0]);
    DBG("sbr: payload consumed %d of %d bits coupling=%d "
        "num_env=%d\n", b.pos - bitpos, count * 8,
        coupling, fc0.num_env);
#ifdef AAC_DEBUG
    {
        struct bits rb = b;
        int i;
        fprintf(stderr, "sbr: remaining bits:");
        for (i = 0; i < 40 && rb.pos < end_bit; i++)
            fprintf(stderr, "%d", getbit(&rb));
        fprintf(stderr, "\n");
    }
#endif
    /* DSP per channel */
    {
        int nch_el = is_pair ? 2 : 1;
        int c, slot, k;
        static double bal_env_l[8 * 64], bal_env_r[8 * 64];
        static double bal_noise_l[2 * 8],
                      bal_noise_r[2 * 8];
        if (coupling) {
            int l, band;
            for (l = 0; l < fc0.num_env; l++) {
                int bands = fc0.freq_res[l]
                    ? s->bands.num_hi : s->bands.num_lo;
                for (band = 0; band < bands; band++) {
                    double t2 = sbr_balance_dequant(
                        fc0.amp_res,
                        fc1.env_val[l][band]);
                    bal_env_l[l * 64 + band] =
                        2.0 / (1.0 + t2);
                    bal_env_r[l * 64 + band] =
                        2.0 * t2 / (1.0 + t2);
                }
            }
            for (l = 0; l < fc0.num_noise_env; l++)
                for (band = 0; band < s->bands.num_noise;
                     band++) {
                    double t2 = pow(
                        2.0, 12.0 -
                             2.0 * fc1.noise_val[l][band]);
                    bal_noise_l[l * 8 + band] =
                        2.0 / (1.0 + t2);
                    bal_noise_r[l * 8 + band] =
                        2.0 * t2 / (1.0 + t2);
                }
        }
        for (c = 0; c < nch_el; c++) {
            struct sbr_ch *st = &s->ch[ch0 + c];
            struct sbr_frame_ch *fc = c ? &fc1 : &fc0;
            float (*Xre)[64] = c ? g_sbr_Xre2 : g_sbr_Xre;
            float (*Xim)[64] = c ? g_sbr_Xim2 : g_sbr_Xim;
            sbr_qmf_analysis(st, fo->pcm[ch0 + c]);
            for (slot = 0; slot < 32; slot++)
                for (k = 0; k < 64; k++) {
                    Xre[slot][k] = k < 32
                        ? st->xlow_re[2 + slot][k] : 0;
                    Xim[slot][k] = k < 32
                        ? st->xlow_im[2 + slot][k] : 0;
                }
            sbr_hf_generate(s, st, fc, Xre, Xim);
            if (coupling)
                sbr_env_adjust(s, st, &fc0, Xre, Xim,
                               c ? bal_env_r : bal_env_l,
                               c ? bal_noise_r
                                 : bal_noise_l);
            else
                sbr_env_adjust(s, st, fc, Xre, Xim,
                               0, 0);
        }
        if (coupling) {
            /* prev state for right channel must hold
               balance values for time-delta coding */
            struct sbr_ch *st = &s->ch[ch0 + 1];
            int bands = fc0.freq_res[fc0.num_env - 1]
                ? s->bands.num_hi : s->bands.num_lo;
            int band;
            for (band = 0; band < bands; band++)
                st->prev_env[band] =
                    fc1.env_val[fc0.num_env - 1][band];
            st->prev_env_bands = bands;
            for (band = 0; band < s->bands.num_noise;
                 band++)
                st->prev_noise[band] =
                    fc1.noise_val[fc0.num_noise_env - 1]
                                 [band];
        }
        /* PS: mono element + PS data -> stereo */
        if (!is_pair && s->ps_data) {
            struct bits pb;
            pb.d = s->ps_data;
            pb.len = s->ps_bitpos / 8 + s->ps_bits / 8 + 2;
            pb.pos = s->ps_bitpos;
            pb.over = 0;
            rc = ps_parse(s, &pb);
            if (rc) { DBG("sbr fail line %d rc=%d\n", __LINE__, rc); return rc; }
            s->ps_active = 1;
            d->ps_active = 1;
            ps_apply(s, fc0.num_env, fc0.t_env,
                     g_sbr_Xre, g_sbr_Xim,
                     g_sbr_Xre, g_sbr_Xim,
                     g_sbr_Xre2, g_sbr_Xim2);
            /* note: ps_apply reads X into hybrid
               buffers before writing L, in-place ok */
            nch_el = 2;
            *ps_expanded = 1;
            if (d->out_channels < 2)
                d->out_channels = 2;
        }
        for (c = 0; c < nch_el; c++) {
            struct sbr_ch *st = &s->ch[ch0 + c];
            float (*Xre)[64] = c ? g_sbr_Xre2 : g_sbr_Xre;
            float (*Xim)[64] = c ? g_sbr_Xim2 : g_sbr_Xim;
            if (d->downsampled)
                sbr_qmf_synthesis32(st, Xre, Xim,
                                    fo->pcm[ch0 + c]);
            else
                sbr_qmf_synthesis64(st, Xre, Xim,
                                    fo->pcm[ch0 + c]);
        }
        fo->nsamp = d->downsampled ? 1024 : 2048;
    }
    return 0;
}

/* QMF passthrough for channels without SBR data in an
   SBR stream (LFE, extra elements): analysis +
   synthesis with HF zero, keeps output rate/length. */
static void sbr_passthrough(struct aac_dec *d, int ch,
                            struct frame_out *fo)
{
    struct sbr_ch *st = &g_sbr.ch[ch];
    int slot, k;
    sbr_qmf_analysis(st, fo->pcm[ch]);
    for (slot = 0; slot < 32; slot++)
        for (k = 0; k < 64; k++) {
            g_sbr_Xre[slot][k] = k < 32
                ? st->xlow_re[2 + slot][k] : 0;
            g_sbr_Xim[slot][k] = k < 32
                ? st->xlow_im[2 + slot][k] : 0;
        }
    if (d->downsampled)
        sbr_qmf_synthesis32(st, g_sbr_Xre, g_sbr_Xim,
                            fo->pcm[ch]);
    else
        sbr_qmf_synthesis64(st, g_sbr_Xre, g_sbr_Xim,
                            fo->pcm[ch]);
}

/* One raw_data_block -> up to 8 channels of PCM.
   Channel order = element order in the block (the
   PCE/config order); downmix averages all. */
static int decode_raw_block(struct aac_dec *d,
                            const unsigned char *data,
                            int len, struct frame_out *fo)
{
    struct bits b;
    int nch = 0;
    int last_ch = -1, last_pair = 0;
    struct { int bitpos, count, ch, pair; } sbr_fil[4];
    int n_sbr_fil = 0;
    b.d = data;
    b.len = len;
    b.pos = 0;
    b.over = 0;
    fo->nch = 0;
    fo->nsamp = 1024;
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
            last_ch = nch;
            last_pair = 0;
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
            last_ch = nch;
            last_pair = 1;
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
        case 6: { /* FIL: capture SBR extension
                     payloads (type 13/14), skip rest */
            int count = getbits(&b, 4);
            int start;
            if (count == 15)
                count += getbits(&b, 8) - 1;
            if (count < 0)
                return MEDIA_ECORRUPT;
            start = b.pos;
            if (count >= 2 && last_ch >= 0 &&
                n_sbr_fil < 4) {
                int ext = (data[start / 8] >>
                           (4 - (start & 7))) & 15;
                if (start & 7)
                    ext = ((data[start / 8] << 8) |
                           data[start / 8 + 1]) >>
                          (12 - (start & 7)) & 15;
                if (ext == 13 || ext == 14) {
                    sbr_fil[n_sbr_fil].bitpos = start;
                    sbr_fil[n_sbr_fil].count = count;
                    sbr_fil[n_sbr_fil].ch = last_ch;
                    sbr_fil[n_sbr_fil].pair = last_pair;
                    n_sbr_fil++;
                }
            }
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
    if (nch <= 0)
        return MEDIA_ECORRUPT;
    if (n_sbr_fil > 0 && !d->sbr_active) {
        /* implicit SBR detection */
        d->sbr_active = 1;
        g_sbr.active = 1;
        d->out_rate = d->rate * 2;
        d->downsampled = 0;
        DBG("aac: implicit SBR, out_rate=%d\n",
            d->out_rate);
    }
    if (d->sbr_active) {
        int i, covered[AAC_MAX_CH];
        for (i = 0; i < AAC_MAX_CH; i++)
            covered[i] = 0;
        for (i = 0; i < n_sbr_fil; i++) {
            int ps_exp = 0, rc;
            rc = sbr_process_payload(
                d, data, sbr_fil[i].bitpos,
                sbr_fil[i].count, sbr_fil[i].ch,
                sbr_fil[i].pair, fo, &ps_exp);
            if (rc)
                return rc;
            covered[sbr_fil[i].ch] = 1;
            if (sbr_fil[i].pair || ps_exp) {
                covered[sbr_fil[i].ch + 1] = 1;
                if (ps_exp && fo->nch < 2)
                    fo->nch = 2;
            }
        }
        for (i = 0; i < fo->nch; i++)
            if (!covered[i])
                sbr_passthrough(d, i, fo);
        fo->nsamp = d->downsampled ? 1024 : 2048;
    }
    return 0;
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
    int ext_rate, sbr_active, ps_active, downsampled;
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
    if (mi->aot == 5 || mi->aot == 29) {
        /* explicit SBR/PS: extension sampling
           frequency, then core AOT (must be LC) */
        int ext_idx = getbits(&b, 4);
        int core_aot;
        if (ext_idx == 15)
            mi->ext_rate = getbits(&b, 24);
        else {
            if (ext_idx >= 13)
                return MEDIA_ECORRUPT;
            mi->ext_rate = aac_rates[ext_idx];
        }
        core_aot = getbits(&b, 5);
        if (core_aot == 31)
            core_aot = 32 + getbits(&b, 6);
        if (core_aot != 2)
            return MEDIA_EUNSUPPORTED;
        mi->sbr_active = 1;
        mi->ps_active = mi->aot == 29;
        mi->downsampled = mi->ext_rate == mi->rate;
        /* core rate = rate field; output = ext_rate */
    } else if (mi->aot != 2) /* Main/SSR/LTP refused */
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
    memset(&g_sbr, 0, sizeof(g_sbr));
    sbr_tables_init();
    d->rate_idx = rate_idx;
    d->rate = aac_rates[rate_idx];
    d->channels = channels;
    d->aot = 2;
    d->out_rate = d->rate;
    d->out_channels = channels;
    d->pns_state = 0x1f2e3d4cu;
}
/* Feed one decoded frame (downmix average). */
static void feed_frame(struct aresamp *rs,
                       const struct frame_out *fo)
{
    int i, c;
    for (i = 0; i < fo->nsamp; i++) {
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
    while (pos + 7 <= len) {
        struct adts_hdr fh;
        int rc;
        if (parse_adts(data + pos, len - pos, &fh) < 0)
            break;
        if (fh.profile != 1 || fh.rate_idx != h.rate_idx)
            break;
        if (pos + fh.frame_len > len)
            break; /* truncated tail frame: stop */
        if (out || frames == 0) {
            /* first frame always decoded: implicit
               SBR/PS detection for probe + rate */
            rc = decode_raw_block(
                &g_dec, data + pos + fh.header_len,
                fh.frame_len - fh.header_len, &g_fo);
            if (rc)
                return frames ? MEDIA_ECORRUPT : rc;
            if (!channels)
                channels = g_fo.nch;
            if (out) {
                if (frames == 0)
                    ars_init(&rs, g_dec.out_rate,
                             out_rate, out, cap);
                feed_frame(&rs, &g_fo);
            }
        }
        frames++;
        pos += fh.frame_len;
    }
    if (!frames)
        return MEDIA_ECORRUPT;
    info->fmt = MEDIA_FMT_AAC;
    info->rate = g_dec.out_rate;
    info->channels = g_dec.sbr_active
        ? (g_dec.out_channels > channels
               ? g_dec.out_channels : channels)
        : (channels ? channels : 2);
    info->frames = frames * (g_dec.sbr_active
        ? (g_dec.downsampled ? 1024 : 2048) : 1024);
    info->dur_ms = (int)((long)info->frames * 1000 /
                         g_dec.out_rate);
    return out ? rs.n : 0;
}

static int aac_partial_ok; /* MEDIA-S3 prefix mode */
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
    g_dec.aot = mi.aot;
    if (mi.sbr_active) {
        g_dec.sbr_active = 1;
        g_sbr.active = 1;
        g_dec.ps_active = mi.ps_active;
        g_dec.downsampled = mi.downsampled;
        g_dec.out_rate = mi.ext_rate;
        g_dec.out_channels = mi.ps_active
            ? 2 : mi.channels;
    } else {
        g_dec.out_rate = mi.rate;
        g_dec.out_channels = mi.channels;
    }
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
        if (out || i == 0) {
            if (offset < 0 || offset + ssize > len) {
                /* MEDIA-S3: prefix ends before this
                   sample; partial mode stops here with
                   the samples decoded so far (info
                   still reports the full duration) */
                if (aac_partial_ok && i > 0)
                    break;
                return MEDIA_ECORRUPT;
            }
            rc = decode_raw_block(&g_dec, data + offset,
                                  ssize, &g_fo);
            if (rc)
                return i ? MEDIA_ECORRUPT : rc;
            if (out) {
                if (i == 0)
                    ars_init(&rs, g_dec.out_rate,
                             out_rate, out, cap);
                feed_frame(&rs, &g_fo);
            }
        }
        offset += ssize;
        sample_in_chunk++;
    }
    (void)first_chunk_next;
    info->fmt = MEDIA_FMT_AAC;
    info->rate = g_dec.out_rate;
    info->channels = g_dec.out_channels;
    info->frames = g_dec.sbr_active
        ? mi.stsz_count *
              (g_dec.downsampled ? 1024 : 2048)
        : (mi.total_samples > 0
               ? (int)mi.total_samples
               : mi.stsz_count * 1024);
    info->dur_ms = (int)((long)info->frames * 1000 /
                         g_dec.out_rate);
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

/* MEDIA-S3 prefix entry */
int media_decode_aac_partial(const unsigned char *data,
                             int len, short *out,
                             int cap, int out_rate,
                             struct media_info *info)
{
    int rc;
    aac_partial_ok = 1;
    rc = media_decode_aac(data, len, out, cap, out_rate,
                          info);
    aac_partial_ok = 0;
    return rc;
}

/* VIDEO-S2: bare AAC packet sequence (MP4 audio
   track). asc = AudioSpecificConfig. */
int media_decode_aac_packets(const unsigned char *src,
                             const struct media_pkt *pkts,
                             int npkts,
                             const unsigned char *asc,
                             int asc_len,
                             short *out, int cap,
                             int out_rate,
                             struct media_info *info)
{
    struct mp4_info mi;
    struct media_info local;
    struct aresamp rs;
    int rc, i;
    if (!info)
        info = &local;
    memset(&mi, 0, sizeof(mi));
    rc = parse_asc(asc, asc_len, &mi);
    if (rc)
        return rc;
    if (!mi.channels)
        mi.channels = 2;
    aac_tables_init();
    dec_reset(&g_dec, mi.rate_idx, mi.channels);
    g_dec.rate = mi.rate;
    g_dec.aot = mi.aot;
    if (mi.sbr_active) {
        g_dec.sbr_active = 1;
        g_sbr.active = 1;
        g_dec.ps_active = mi.ps_active;
        g_dec.downsampled = mi.downsampled;
        g_dec.out_rate = mi.ext_rate;
        g_dec.out_channels = mi.ps_active
            ? 2 : mi.channels;
    } else {
        g_dec.out_rate = mi.rate;
        g_dec.out_channels = mi.channels;
    }
    for (i = 0; i < npkts; i++) {
        if (out || i == 0) {
            rc = decode_raw_block(
                &g_dec, src + pkts[i].off,
                (int)pkts[i].len, &g_fo);
            if (rc)
                return i ? MEDIA_ECORRUPT : rc;
            if (out) {
                if (i == 0)
                    ars_init(&rs, g_dec.out_rate,
                             out_rate, out, cap);
                feed_frame(&rs, &g_fo);
            }
        }
    }
    if (!npkts)
        return MEDIA_ECORRUPT;
    info->fmt = MEDIA_FMT_AAC;
    info->rate = g_dec.out_rate;
    info->channels = g_dec.out_channels;
    info->frames = npkts *
        (g_dec.sbr_active
             ? (g_dec.downsampled ? 1024 : 2048)
             : 1024);
    info->dur_ms = (int)((long)info->frames * 1000 /
                         g_dec.out_rate);
    return out ? rs.n : 0;
}
