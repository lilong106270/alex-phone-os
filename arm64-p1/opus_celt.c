/* opus_celt.c - CELT decoder half of OPUS-S1.
 *
 * Implements the CELT layer of RFC 6716 section 4.3 for the
 * 48 kHz mode only (frame sizes 120..960, 21 bands, mono or
 * stereo, full-band start or the hybrid high band at band 17).
 * Written from the RFC structure; the normative constants in
 * opus_celt_tab.h are generated from the opus 1.4 source
 * package by state/opus-s1/gen-celt-tables.py.  Float TU,
 * freestanding: no malloc/stdio, double math cast to float.
 *
 * Bit allocation and the theta split resolution reproduce the
 * reference integer arithmetic exactly, because the entropy
 * stream depends on them; the signal path is float throughout.
 */
#include "opus_celt.h"
#include "opus_celt_tab.h"

double sin(double);
double sqrt(double);
double exp(double);
void *memset(void *, int, unsigned long);
void *memcpy(void *, const void *, unsigned long);

#define NBANDS 21
/* OPUS-S1 integration: active end band for the
   frame being decoded (13/17/19/21 by bandwidth);
   set by celt_decode_frame, single instance. */
static int g_end = NBANDS;
#define OVERLAP 120
#define BITRES 3
#define MAX_FINE 8
#define HIST 1024            /* comb-filter history kept */
#define SYN_OFF HIST         /* current frame offset in buf */

struct celt_priv {
    float band_e[2][NBANDS];   /* decoded log energies */
    float log_e[2][NBANDS];
    float log_e2[2][NBANDS];
    float bg_e[2][NBANDS];
    float deemph_mem[2];
    /* Per channel: HIST samples of comb-filtered history, then
       the current frame (<=960) plus its 60-sample raw tail. */
    float buf[2][HIST + 960 + 60];
    int pf_period, pf_period_old;
    int pf_tapset, pf_tapset_old;
    float pf_gain, pf_gain_old;
    unsigned int rng;          /* folding / anti-collapse seed */
    int prev_frame;            /* last frame size, for the shift */
    int cos_ready;
    /* Scratch (single decode at a time). */
    float spec[2][960];        /* normalised spectrum X */
    float normbuf[2][640];     /* folding source, scaled */
    float freq[960];
    float tmp[192];            /* hadamard / lowband scratch */
    float lowband_scratch[192];
    int iy[192];
    unsigned int urow[140];
    float sin_tab[3840];       /* sin(pi*j/3840), j < 3840 */
};

typedef char celt_priv_fits[
    (sizeof(struct celt_priv) <= CELT_STATE_BYTES) ? 1 : -1];

static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }
static float fminf_(float a, float b) { return a < b ? a : b; }
static float fmaxf_(float a, float b) { return a > b ? a : b; }

static unsigned int lcg_next(unsigned int s)
{
    return 1664525u * s + 1013904223u;
}

/* Fractional entropy tell in 1/8-bit units.  Implemented here
   rather than using opus_ec.h's ec_tell_frac, whose correction
   table is declared unsigned char and truncates every entry
   (values are up to 65535); that would skew bit allocation. */
/* Decode a bit with P(1) = 1/2^logp.  Implemented here rather
   than using opus_ec.h's ec_dec_bit_logp, whose two branches
   are swapped (it shrinks rng by 2^logp on the common outcome
   and underflows val on the rare one). */
/* Range-coder symbol update.  Implemented here rather than
   using opus_ec.h's ec_update, which subtracts s*(ft-fl) from
   val where the correct term is s*(ft-fh) (val is stored in
   complemented form); every fl>0 symbol would desync. */
static void range_update(struct ec_dec *ec, unsigned int fl,
                         unsigned int fh, unsigned int ft)
{
    unsigned int s = ec->rng / ft;
    unsigned int t = s * (ft - fh);
    ec->val -= t;
    ec->rng = fl > 0 ? s * (fh - fl) : ec->rng - t;
    ec_dec_normalize(ec);
}

/* Uniform integer in [0,ft).  Local version because
   opus_ec.h's ec_dec_uint routes through its broken ec_update. */
static unsigned int dec_uint(struct ec_dec *ec, unsigned int ft)
{
    int ftb = ec_ilog(ft - 1);
    unsigned int s;
    if (ftb > 8) {
        unsigned int t;
        ftb -= 8;
        s = ec_decode(ec, ((ft - 1) >> ftb) + 1);
        range_update(ec, s, s + 1, ((ft - 1) >> ftb) + 1);
        t = (s << ftb) | ec_dec_bits(ec, ftb);
        if (t <= ft - 1)
            return t;
        ec->error = 1;
        return ft - 1;
    }
    s = ec_decode(ec, ft);
    range_update(ec, s, s + 1, ft);
    return s;
}

static int bit_logp(struct ec_dec *ec, int logp)
{
    unsigned int s = ec->rng >> logp;
    int ret = ec->val < s;
    if (!ret)
        ec->val -= s;
    ec->rng = ret ? s : ec->rng - s;
    ec_dec_normalize(ec);
    return ret;
}

static int tell_frac(struct ec_dec *ec)
{
    static const unsigned short correction[8] = {
        35733, 38967, 42495, 46340, 50535, 55109, 60097, 65535
    };
    unsigned int r = ec->rng;
    int l = ec_ilog(r);
    int b;
    r >>= (l - 16);
    b = (int)(r >> 12) - 8;
    b += (r > correction[b]) ? 1 : 0;
    l = (l << 3) + b;
    return (ec->nbits_total << 3) - l;
}

/* Bit-exact cos(pi/2 * x/16384) in Q15, x in [0,16384].  The
   exact integer form matters: it feeds the theta allocation
   delta, which the entropy stream depends on. */
static int cos_q15(int x)
{
    int x2 = (4096 + x * x) >> 13;
    x2 = (32767 - x2) + ((16384 + x2 * (-7651 +
          ((16384 + x2 * (8277 +
          ((16384 + (-626) * x2) >> 15))) >> 15))) >> 15);
    return 1 + x2;
}

/* Bit-exact log2(iside/imid) in Q11 (allocation delta). */
static int log2tan_q11(int isin, int icos)
{
    int lc = ec_ilog((unsigned int)icos);
    int ls = ec_ilog((unsigned int)isin);
    icos <<= 15 - lc;
    isin <<= 15 - ls;
    return (ls - lc) * 2048
        + ((16384 + isin * (((16384 + isin * (-2597)) >> 15) + 7932)) >> 15)
        - ((16384 + icos * (((16384 + icos * (-2597)) >> 15) + 7932)) >> 15);
}

static unsigned int isqrt_u32(unsigned int v)
{
    unsigned int r = (unsigned int)sqrt((double)v);
    while ((r + 1) * (r + 1) <= v)
        r++;
    while (r * r > v)
        r--;
    return r;
}

void celt_state_init(struct celt_state *st)
{
    struct celt_priv *p = (struct celt_priv *)st;
    int i;
    memset(p, 0, sizeof(*p));
    for (i = 0; i < 3840; i++)
        p->sin_tab[i] = (float)sin(3.141592653589793 * i / 3840.0);
    p->cos_ready = 1;
    celt_state_reset(st);
}

void celt_state_reset(struct celt_state *st)
{
    struct celt_priv *p = (struct celt_priv *)st;
    int c, i;
    if (!p->cos_ready) {
        celt_state_init(st);
        return;
    }
    for (c = 0; c < 2; c++) {
        for (i = 0; i < NBANDS; i++) {
            p->band_e[c][i] = 0.0f;
            p->log_e[c][i] = -28.0f;
            p->log_e2[c][i] = -28.0f;
            p->bg_e[c][i] = 0.0f;
        }
        p->deemph_mem[c] = 0.0f;
        memset(p->buf[c], 0, sizeof(p->buf[c]));
    }
    p->pf_period = p->pf_period_old = 0;
    p->pf_tapset = p->pf_tapset_old = 0;
    p->pf_gain = p->pf_gain_old = 0.0f;
    p->rng = 0;
    p->prev_frame = 0;
}

/* ---- coarse / fine band energies (RFC 4.3.2) ---- */

static int laplace_decode(struct ec_dec *ec, unsigned int fs0, int decay)
{
    unsigned int fm = ec_decode(ec, 32768);
    unsigned int fl = 0, fs = fs0;
    int val = 0;
    if (fm >= fs) {
        val = 1;
        fl = fs;
        fs = ((32768u - 32u - fs0) * (unsigned int)(16384 - decay) >> 15) + 1;
        while (fs > 1 && fm >= fl + 2 * fs) {
            fs *= 2;
            fl += fs;
            fs = ((fs - 2) * (unsigned int)decay >> 15) + 1;
            val++;
        }
        if (fs <= 1) {
            unsigned int di = (fm - fl) >> 1;
            val += (int)di;
            fl += 2 * di;
        }
        if (fm < fl + fs)
            val = -val;
        else
            fl += fs;
    }
    range_update(ec, fl, imin((int)(fl + fs), 32768), 32768);
    return val;
}

static void coarse_energy(struct celt_priv *p, int start, int intra,
                          struct ec_dec *ec, int C, int LM, int budget)
{
    float prev[2] = {0.0f, 0.0f};
    float coef = intra ? 0.0f : celt_pred_coef[LM];
    float beta = intra ? CELT_BETA_INTRA : celt_beta_coef[LM];
    int i, c;
    for (i = start; i < g_end; i++) {
        for (c = 0; c < C; c++) {
            int qi, left = budget - ec_tell(ec);
            float old;
            if (left >= 15) {
                const unsigned char *m =
                    celt_eprob[LM][intra][imin(i, 20)];
                qi = laplace_decode(ec, (unsigned int)m[0] << 7,
                                    (int)m[1] << 6);
            } else if (left >= 2) {
                qi = ec_dec_icdf(ec, celt_small_e_icdf, 2);
                qi = (qi >> 1) ^ -(qi & 1);
            } else if (left >= 1) {
                qi = -bit_logp(ec, 1);
            } else {
                qi = -1;
            }
            old = fmaxf_(-9.0f, p->band_e[c][i]);
            p->band_e[c][i] = coef * old + prev[c] + (float)qi;
            prev[c] += (float)qi * (1.0f - beta);
        }
    }
}

static void fine_energy(struct celt_priv *p, int start,
                        const int *fine_quant, struct ec_dec *ec, int C)
{
    int i, c;
    for (i = start; i < g_end; i++) {
        if (fine_quant[i] <= 0)
            continue;
        for (c = 0; c < C; c++) {
            int q2 = (int)ec_dec_bits(ec, fine_quant[i]);
            p->band_e[c][i] += (q2 + 0.5f) *
                (float)(1 << (14 - fine_quant[i])) * (1.0f / 16384.0f)
                - 0.5f;
        }
    }
}

static void finalise_energy(struct celt_priv *p, int start,
                            const int *fine_quant,
                            const int *fine_priority, int bits_left,
                            struct ec_dec *ec, int C)
{
    int prio, i, c;
    for (prio = 0; prio < 2; prio++) {
        for (i = start; i < g_end && bits_left >= C; i++) {
            if (fine_quant[i] >= MAX_FINE || fine_priority[i] != prio)
                continue;
            for (c = 0; c < C; c++) {
                int q2 = (int)ec_dec_bits(ec, 1);
                p->band_e[c][i] += (q2 - 0.5f) *
                    (float)(1 << (13 - fine_quant[i])) * (1.0f / 16384.0f);
                bits_left--;
            }
        }
    }
}

/* ---- TF resolution flags (RFC 4.3.3) ---- */

static void tf_decode(int start, int transient, int *tf_res, int LM,
                      struct ec_dec *ec, int budget)
{
    int i, curr = 0, changed = 0, select = 0, reserved;
    int logp = transient ? 2 : 4;
    int tell = ec_tell(ec);
    reserved = LM > 0 && tell + logp + 1 <= budget;
    budget -= reserved;
    for (i = start; i < g_end; i++) {
        if (tell + logp <= budget) {
            curr ^= bit_logp(ec, logp);
            tell = ec_tell(ec);
            changed |= curr;
        }
        tf_res[i] = curr;
        logp = transient ? 4 : 5;
    }
    if (reserved &&
        celt_tf_table[LM][4 * transient + changed] !=
        celt_tf_table[LM][4 * transient + 2 + changed])
        select = bit_logp(ec, 1);
    for (i = start; i < g_end; i++)
        tf_res[i] = celt_tf_table[LM][4 * transient + 2 * select + tf_res[i]];
}

/* ---- bit allocation (RFC 4.3.3) ---- */

static int get_pulses(int i)
{
    return i < 8 ? i : (8 + (i & 7)) << ((i >> 3) - 1);
}

static const unsigned char *cache_entry(int band, int LM)
{
    int idx;
    if (LM < -1 || LM > 3)
        return 0;
    idx = celt_cache_idx[LM + 1][band];
    return idx < 0 ? 0 : celt_cache_bits + idx;
}

static int bits2pulses(int band, int LM, int bits)
{
    const unsigned char *cache = cache_entry(band, LM);
    int lo = 0, hi, i;
    if (!cache)
        return 0;
    hi = cache[0];
    bits--;
    for (i = 0; i < 6; i++) {
        int mid = (lo + hi + 1) >> 1;
        if ((int)cache[mid] >= bits)
            hi = mid;
        else
            lo = mid;
    }
    if (bits - (lo == 0 ? -1 : (int)cache[lo]) <= (int)cache[hi] - bits)
        return lo;
    return hi;
}

static int pulses2bits(int band, int LM, int pulses)
{
    const unsigned char *cache = cache_entry(band, LM);
    if (!cache || pulses == 0)
        return 0;
    return cache[pulses] + 1;
}

struct alloc_out {
    int intensity, dual_stereo, coded_bands;
    int balance;
};

/* Second allocation stage: interpolate between two allocation
   vectors, signal skipped bands, intensity/dual, then split
   each band's bits into fine-energy and PVQ parts.  All units
   are 1/8 bit.  Returns via pulses[] (PVQ bits), ebits[]
   (fine bits) and fine_priority[]. */
static void alloc_interp(int start, const int *bits1, const int *bits2,
                         const int *thresh, const int *cap, int total,
                         int skip_start, int skip_rsv, int intensity_rsv,
                         int dual_rsv, int *pulses, int *ebits,
                         int *fine_priority, int C, int LM,
                         struct ec_dec *ec, struct alloc_out *out)
{
    int lo = 0, hi = 64, i, j, psum, done, coded;
    int alloc_floor = C << BITRES;
    int stereo = C > 1;
    int left, percoeff, balance;

    for (i = 0; i < 6; i++) {
        int mid = (lo + hi) >> 1;
        psum = 0;
        done = 0;
        for (j = g_end; j-- > start;) {
            int tmp = bits1[j] + (mid * bits2[j] >> 6);
            if (tmp >= thresh[j] || done) {
                done = 1;
                psum += imin(tmp, cap[j]);
            } else if (tmp >= alloc_floor) {
                psum += alloc_floor;
            }
        }
        if (psum > total)
            hi = mid;
        else
            lo = mid;
    }
    psum = 0;
    done = 0;
    for (j = g_end; j-- > start;) {
        int tmp = bits1[j] + (lo * bits2[j] >> 6);
        if (tmp < thresh[j] && !done)
            tmp = tmp >= alloc_floor ? alloc_floor : 0;
        else
            done = 1;
        tmp = imin(tmp, cap[j]);
        pulses[j] = tmp;
        psum += tmp;
    }

    /* Skipped-band signalling, from the top band down. */
    for (coded = g_end;; coded--) {
        int band_width, band_bits, rem;
        j = coded - 1;
        if (j <= skip_start) {
            total += skip_rsv;
            break;
        }
        left = total - psum;
        percoeff = left / (celt_ebands[coded] - celt_ebands[start]);
        left -= (celt_ebands[coded] - celt_ebands[start]) * percoeff;
        rem = imax(left - (celt_ebands[j] - celt_ebands[start]), 0);
        band_width = celt_ebands[coded] - celt_ebands[j];
        band_bits = pulses[j] + percoeff * band_width + rem;
        if (band_bits >= imax(thresh[j], alloc_floor + (1 << BITRES))) {
            if (bit_logp(ec, 1))
                break;
            psum += 1 << BITRES;
            band_bits -= 1 << BITRES;
        }
        psum -= pulses[j] + intensity_rsv;
        if (intensity_rsv > 0)
            intensity_rsv = celt_log2_frac[j - start];
        psum += intensity_rsv;
        if (band_bits >= alloc_floor) {
            psum += alloc_floor;
            pulses[j] = alloc_floor;
        } else {
            pulses[j] = 0;
        }
    }
    out->coded_bands = coded;

    if (intensity_rsv > 0)
        out->intensity = start + (int)dec_uint(ec, coded + 1 - start);
    else
        out->intensity = 0;
    if (out->intensity <= start) {
        total += dual_rsv;
        dual_rsv = 0;
    }
    out->dual_stereo = dual_rsv > 0 ? bit_logp(ec, 1) : 0;

    /* Hand out the leftover bits evenly per coefficient. */
    left = total - psum;
    percoeff = left / (celt_ebands[coded] - celt_ebands[start]);
    left -= (celt_ebands[coded] - celt_ebands[start]) * percoeff;
    for (j = start; j < coded; j++)
        pulses[j] += percoeff * (celt_ebands[j + 1] - celt_ebands[j]);
    for (j = start; j < coded; j++) {
        int tmp = imin(left, celt_ebands[j + 1] - celt_ebands[j]);
        pulses[j] += tmp;
        left -= tmp;
    }

    balance = 0;
    for (j = start; j < coded; j++) {
        int n0 = celt_ebands[j + 1] - celt_ebands[j];
        int N = n0 << LM;
        int bit = pulses[j] + balance;
        int excess;
        if (N > 1) {
            int den, nclogn, offset;
            excess = imax(bit - cap[j], 0);
            pulses[j] = bit - excess;
            den = C * N + ((C == 2 && N > 2 && !out->dual_stereo &&
                            j < out->intensity) ? 1 : 0);
            nclogn = den * (celt_logn[j] + (LM << BITRES));
            offset = (nclogn >> 1) - den * 21;      /* FINE_OFFSET */
            if (N == 2)
                offset += den << BITRES >> 2;
            if (pulses[j] + offset < den * 2 << BITRES)
                offset += nclogn >> 2;
            else if (pulses[j] + offset < den * 3 << BITRES)
                offset += nclogn >> 3;
            ebits[j] = imax(0, pulses[j] + offset + (den << (BITRES - 1)));
            ebits[j] = (ebits[j] / den) >> BITRES;
            if (C * ebits[j] > (pulses[j] >> BITRES))
                ebits[j] = pulses[j] >> stereo >> BITRES;
            ebits[j] = imin(ebits[j], MAX_FINE);
            fine_priority[j] = ebits[j] * (den << BITRES) >= pulses[j] + offset;
            pulses[j] -= C * ebits[j] << BITRES;
        } else {
            excess = imax(0, bit - (C << BITRES));
            pulses[j] = bit - excess;
            ebits[j] = 0;
            fine_priority[j] = 1;
        }
        if (excess > 0) {
            int extra_fine = imin(excess >> (stereo + BITRES),
                                  MAX_FINE - ebits[j]);
            int extra_bits;
            ebits[j] += extra_fine;
            extra_bits = extra_fine * C << BITRES;
            fine_priority[j] = extra_bits >= excess - balance;
            excess -= extra_bits;
        }
        balance = excess;
    }
    out->balance = balance;
    for (; j < g_end; j++) {
        ebits[j] = pulses[j] >> stereo >> BITRES;
        pulses[j] = 0;
        fine_priority[j] = ebits[j] < 1;
    }
}

static void compute_allocation(int start, const int *offsets,
                               const int *cap, int trim, int total,
                               int *pulses, int *ebits, int *fine_priority,
                               int C, int LM, struct ec_dec *ec,
                               struct alloc_out *out)
{
    int bits1[NBANDS], bits2[NBANDS], thresh[NBANDS], trim_off[NBANDS];
    int lo, hi, j, skip_start = start, skip_rsv, intensity_rsv = 0;
    int dual_rsv = 0;

    total = imax(total, 0);
    skip_rsv = total >= (1 << BITRES) ? (1 << BITRES) : 0;
    total -= skip_rsv;
    if (C == 2) {
        intensity_rsv = celt_log2_frac[g_end - start];
        if (intensity_rsv > total) {
            intensity_rsv = 0;
        } else {
            total -= intensity_rsv;
            dual_rsv = total >= (1 << BITRES) ? (1 << BITRES) : 0;
            total -= dual_rsv;
        }
    }
    for (j = start; j < g_end; j++) {
        int n = celt_ebands[j + 1] - celt_ebands[j];
        thresh[j] = imax(C << BITRES, (3 * n << LM << BITRES) >> 4);
        trim_off[j] = C * n * (trim - 5 - LM) * (g_end - j - 1) *
                      (1 << (LM + BITRES)) >> 6;
        if (n << LM == 1)
            trim_off[j] -= C << BITRES;
    }
    lo = 1;
    hi = 10;
    do {
        int done = 0, psum = 0, mid = (lo + hi) >> 1;
        for (j = g_end; j-- > start;) {
            int n = celt_ebands[j + 1] - celt_ebands[j];
            int bitsj = C * n * celt_alloc_vec[mid][j] << LM >> 2;
            if (bitsj > 0)
                bitsj = imax(0, bitsj + trim_off[j]);
            bitsj += offsets[j];
            if (bitsj >= thresh[j] || done) {
                done = 1;
                psum += imin(bitsj, cap[j]);
            } else if (bitsj >= C << BITRES) {
                psum += C << BITRES;
            }
        }
        if (psum > total)
            hi = mid - 1;
        else
            lo = mid + 1;
    } while (lo <= hi);
    hi = lo--;
    for (j = start; j < g_end; j++) {
        int n = celt_ebands[j + 1] - celt_ebands[j];
        int b1 = C * n * celt_alloc_vec[lo][j] << LM >> 2;
        int b2 = hi >= 11 ? cap[j]
                          : C * n * celt_alloc_vec[hi][j] << LM >> 2;
        if (b1 > 0)
            b1 = imax(0, b1 + trim_off[j]);
        if (b2 > 0)
            b2 = imax(0, b2 + trim_off[j]);
        if (lo > 0)
            b1 += offsets[j];
        b2 += offsets[j];
        if (offsets[j] > 0)
            skip_start = j;
        bits1[j] = b1;
        bits2[j] = imax(0, b2 - b1);
    }
    alloc_interp(start, bits1, bits2, thresh, cap, total, skip_start,
                 skip_rsv, intensity_rsv, dual_rsv, pulses, ebits,
                 fine_priority, C, LM, ec, out);
}

/* Spreading rotation over pairs (x[i], x[i+stride]), swept
   forward then backward (RFC 4.3.4.3). */
static void rotate_pairs(float *x, int len, int stride, float c, float s)
{
    int i;
    for (i = 0; i < len - stride; i++) {
        float x1 = x[i], x2 = x[i + stride];
        x[i + stride] = c * x2 + s * x1;
        x[i] = c * x1 - s * x2;
    }
    for (i = len - 2 * stride - 1; i >= 0; i--) {
        float x1 = x[i], x2 = x[i + stride];
        x[i + stride] = c * x2 + s * x1;
        x[i] = c * x1 - s * x2;
    }
}

static void renormalise(float *x, int N, float gain)
{
    double e = 1e-15;
    float g;
    int i;
    for (i = 0; i < N; i++)
        e += (double)x[i] * x[i];
    g = gain / (float)sqrt(e);
    for (i = 0; i < N; i++)
        x[i] *= g;
}

/* ---- PVQ shape decoding (RFC 4.3.4) ---- */

/* U(n,k): number of pulse vectors in n dims with at most k-1
   pulses in the first n-1 dims (half the sign variants).
   U(0,0)=1, U(n,0)=0 for n>0, and
   U(n,k)=U(n-1,k)+U(n,k-1)+U(n-1,k-1).
   The codebook size is V(n,k)=U(n,k)+U(n,k+1), which the pulse
   cache guarantees fits in 32 bits at every leaf we decode.
   We build the row U(n,0..k+1) by recurrence, then walk the
   dimensions, stepping the row down with the inverse
   recurrence U(n-1,t)=U(n,t)-U(n,t-1)-U(n-1,t-1). */
static int pvq_decode(struct celt_priv *p, float *X, int N, int K,
                      int spread, int B, struct ec_dec *ec, float gain)
{
    unsigned int *u = p->urow;
    int *iy = p->iy;
    unsigned int idx, v;
    int n, k, j, yy = 0;
    unsigned int cm = 0;

    /* Row for n=2: U(2,0)=0, U(2,1)=1, U(2,t)=2t-1. */
    u[0] = 0;
    if (K + 1 >= 1)
        u[1] = 1;
    for (j = 2; j <= K + 1; j++)
        u[j] = (unsigned int)(2 * j - 1);
    if (N == 1) {
        u[0] = 0;
        for (j = 1; j <= K + 1; j++)
            u[j] = 1;
    }
    for (n = 3; n <= N; n++) {
        unsigned int prev_t = 0;   /* U(n,t-1) as we sweep t */
        unsigned int prev_tm1 = 0; /* U(n-1,t-1) */
        for (j = 0; j <= K + 1; j++) {
            unsigned int cur = (j == 0) ? 0 : u[j] + prev_t + prev_tm1;
            prev_tm1 = u[j];
            prev_t = cur;
            u[j] = cur;
        }
    }
    v = u[K] + u[K + 1];
    idx = dec_uint(ec, v);

    n = N;
    k = K;
    for (j = 0; j < N; j++) {
        int neg = idx >= u[k + 1];
        int k2;
        if (neg)
            idx -= u[k + 1];
        k2 = k;
        while (k2 > 0 && u[k2] > idx)
            k2--;
        idx -= u[k2];
        iy[j] = neg ? -(k - k2) : (k - k2);
        yy += iy[j] * iy[j];
        k = k2;
        if (j + 1 < N) {
            /* Step the U row down from n to n-1:
               U(n-1,t) = U(n,t) - U(n,t-1) - U(n-1,t-1). */
            unsigned int prev = 0, old_tm1 = 0;
            int t;
            for (t = 0; t <= k + 1; t++) {
                unsigned int old_t = u[t];
                unsigned int cur = (t == 0) ? 0
                    : old_t - old_tm1 - prev;
                old_tm1 = old_t;
                prev = cur;
                u[t] = cur;
            }
            n--;
        }
    }
    (void)n;

    if (B > 1) {
        int n0 = N / B, b;
        for (b = 0; b < B; b++) {
            int t, any = 0;
            for (t = 0; t < n0; t++)
                any |= iy[b * n0 + t];
            if (any)
                cm |= 1u << b;
        }
    } else {
        cm = 1;
    }

    {
        float g = gain / (float)sqrt((double)yy);
        for (j = 0; j < N; j++)
            X[j] = g * (float)iy[j];
    }
    /* Undo the spreading rotation (inverse direction). */
    if (2 * K < N && spread != 0) {
        static const int factor[3] = {15, 10, 5};
        float gr = (float)N / (float)(N + factor[spread - 1] * K);
        float theta = 0.5f * gr * gr;
        float s = (float)sin(1.5707963267948966 * (double)theta);
        float c = (float)sqrt(1.0 - (double)s * s);
        int stride2 = 0, len, i;
        if (N >= 8 * B) {
            stride2 = 1;
            while ((stride2 * stride2 + stride2) * B + (B >> 2) < N)
                stride2++;
        }
        len = N / B;
        for (i = 0; i < B; i++) {
            float *x = X + i * len;
            if (stride2)
                rotate_pairs(x, len, stride2, s, c);
            rotate_pairs(x, len, 1, c, s);
        }
    }
    return (int)cm;
}

/* ---- band shape decoding (RFC 4.3.4) ---- */

struct band_job {
    struct celt_priv *priv;
    struct ec_dec *ec;
    int band;
    int intensity;
    int spread;
    int tf_change;
    int remaining;             /* 1/8-bit units */
    unsigned int seed;
};

static void haar1(float *x, int n0, int stride)
{
    int i, j;
    n0 >>= 1;
    for (i = 0; i < stride; i++)
        for (j = 0; j < n0; j++) {
            float a = 0.70710678f * x[stride * 2 * j + i];
            float b = 0.70710678f * x[stride * (2 * j + 1) + i];
            x[stride * 2 * j + i] = a + b;
            x[stride * (2 * j + 1) + i] = a - b;
        }
}

/* Reorder between frequency-major (stride = block count) and
   block-major layout, optionally in Hadamard block order. */
static void reorder_blocks(struct celt_priv *p, float *x, int n0,
                           int stride, int hadamard, int inverse)
{
    const unsigned char *ordery = celt_ordery + stride - 2;
    int i, j, N = n0 * stride;
    for (i = 0; i < stride; i++) {
        int src = hadamard ? ordery[i] : i;
        for (j = 0; j < n0; j++) {
            if (inverse)
                p->tmp[j * stride + i] = x[src * n0 + j];
            else
                p->tmp[src * n0 + j] = x[j * stride + i];
        }
    }
    memcpy(x, p->tmp, (unsigned long)N * sizeof(float));
}

static int theta_resolution(int N, int b, int offset, int pulse_cap,
                            int stereo)
{
    int n2 = 2 * N - 1, qb, qn;
    if (stereo && N == 2)
        n2--;
    qb = (b + n2 * offset) / n2;
    qb = imin(b - pulse_cap - (4 << BITRES), qb);
    qb = imin(8 << BITRES, qb);
    if (qb < (1 << BITRES >> 1)) {
        qn = 1;
    } else {
        qn = celt_exp2_tab8[qb & 7] >> (14 - (qb >> BITRES));
        qn = (qn + 1) >> 1 << 1;
    }
    return qn;
}

struct split_info {
    int inv, imid, iside, delta, itheta, qalloc;
};

/* Decode the split angle theta for a partition or a stereo
   pair.  *b is reduced by the bits theta actually used, and
   *fill (collapse/fold mask over B blocks) is masked when the
   split puts all energy on one side. */
static void decode_theta(struct band_job *job, struct split_info *sp,
                         int N, int *b, int B, int B0, int LM,
                         int stereo, int *fill)
{
    struct ec_dec *ec = job->ec;
    int pulse_cap = celt_logn[job->band] + LM * (1 << BITRES);
    int offset = (pulse_cap >> 1) -
        (stereo && N == 2 ? 16 : 4);   /* QTHETA_OFFSET[_TWOPHASE] */
    int qn = theta_resolution(N, *b, offset, pulse_cap, stereo);
    int itheta = 0, inv = 0;
    int tell = tell_frac(ec);

    if (stereo && job->band >= job->intensity)
        qn = 1;
    if (qn != 1) {
        if (stereo && N > 2) {
            /* Step PDF: probability 3 up to the midpoint, 1 after. */
            int x0 = qn / 2;
            int ft = 3 * (x0 + 1) + x0;
            int fs = (int)ec_decode(ec, (unsigned int)ft);
            int x = fs < (x0 + 1) * 3 ? fs / 3 : x0 + 1 + (fs - (x0 + 1) * 3);
            range_update(ec,
                      (unsigned int)(x <= x0 ? 3 * x
                                             : (x - 1 - x0) + (x0 + 1) * 3),
                      (unsigned int)(x <= x0 ? 3 * (x + 1)
                                             : (x - x0) + (x0 + 1) * 3),
                      (unsigned int)ft);
            itheta = x;
        } else if (B0 > 1 || stereo) {
            itheta = (int)dec_uint(ec, (unsigned int)(qn + 1));
        } else {
            /* Triangular PDF. */
            int ft = ((qn >> 1) + 1) * ((qn >> 1) + 1);
            int fm = (int)ec_decode(ec, (unsigned int)ft);
            int fs, fl;
            if (fm < ((qn >> 1) * ((qn >> 1) + 1) >> 1)) {
                itheta = (int)(isqrt_u32((unsigned int)(8 * fm + 1)) - 1) >> 1;
                fs = itheta + 1;
                fl = itheta * (itheta + 1) >> 1;
            } else {
                itheta = (2 * (qn + 1) -
                          (int)isqrt_u32((unsigned int)(8 * (ft - fm - 1) + 1))) >> 1;
                fs = qn + 1 - itheta;
                fl = ft - ((qn + 1 - itheta) * (qn + 2 - itheta) >> 1);
            }
            range_update(ec, (unsigned int)fl, (unsigned int)(fl + fs),
                      (unsigned int)ft);
        }
        itheta = itheta * 16384 / qn;
    } else if (stereo) {
        /* Intensity stereo: only a phase-inversion flag. */
        if (*b > 2 << BITRES && job->remaining > 2 << BITRES)
            inv = bit_logp(ec, 2);
        itheta = 0;
    }
    sp->qalloc = tell_frac(ec) - tell;
    *b -= sp->qalloc;

    if (itheta == 0) {
        sp->imid = 32767;
        sp->iside = 0;
        *fill &= (1 << B) - 1;
        sp->delta = -16384;
    } else if (itheta == 16384) {
        sp->imid = 0;
        sp->iside = 32767;
        *fill &= ((1 << B) - 1) << B;
        sp->delta = 16384;
    } else {
        sp->imid = cos_q15(itheta);
        sp->iside = cos_q15(16384 - itheta);
        sp->delta = (16384 + ((N - 1) << 7) *
                     log2tan_q11(sp->iside, sp->imid)) >> 15;
    }
    sp->inv = inv;
    sp->itheta = itheta;
}

static int band_n1(struct band_job *job, float *X, float *Y,
                   float *lowband_out)
{
    int c, stereo = Y != 0;
    float *x = X;
    for (c = 0; c < 1 + stereo; c++) {
        int sign = 0;
        if (job->remaining >= 1 << BITRES) {
            sign = (int)ec_dec_bits(job->ec, 1);
            job->remaining -= 1 << BITRES;
        }
        x[0] = sign ? -1.0f : 1.0f;
        x = Y;
    }
    if (lowband_out)
        lowband_out[0] = X[0] * (1.0f / 16.0f);
    return 1;
}

static int decode_partition(struct band_job *job, float *X, int N, int b,
                            int B, float *lowband, int LM, float gain,
                            int fill)
{
    const unsigned char *cache = cache_entry(job->band, LM);
    int B0 = B;
    unsigned int cm = 0;

    if (LM != -1 && cache && b > cache[cache[0]] + 12 && N > 2) {
        struct split_info sp;
        float *Y;
        float mid, side;
        int mbits, sbits, delta, rebalance;
        float *next_lowband = 0;

        N >>= 1;
        Y = X + N;
        LM -= 1;
        if (B == 1)
            fill = (fill & 1) | (fill << 1);
        B = (B + 1) >> 1;
        decode_theta(job, &sp, N, &b, B, B0, LM, 0, &fill);
        mid = sp.imid * (1.0f / 32768.0f);
        side = sp.iside * (1.0f / 32768.0f);
        delta = sp.delta;
        if (B0 > 1 && (sp.itheta & 0x3fff)) {
            if (sp.itheta > 8192)
                delta -= delta >> (4 - LM);
            else
                delta = imin(0, delta + (N << BITRES >> (5 - LM)));
        }
        mbits = imax(0, imin(b, (b - delta) / 2));
        sbits = b - mbits;
        job->remaining -= sp.qalloc;
        if (lowband)
            next_lowband = lowband + N;
        rebalance = job->remaining;
        if (mbits >= sbits) {
            cm = (unsigned int)decode_partition(
                job, X, N, mbits, B, lowband, LM, gain * mid, fill);
            rebalance = mbits - (rebalance - job->remaining);
            if (rebalance > 3 << BITRES && sp.itheta != 0)
                sbits += rebalance - (3 << BITRES);
            cm |= (unsigned int)decode_partition(
                job, Y, N, sbits, B, next_lowband, LM, gain * side,
                fill >> B) << (B0 >> 1);
        } else {
            cm = (unsigned int)decode_partition(
                job, Y, N, sbits, B, next_lowband, LM, gain * side,
                fill >> B) << (B0 >> 1);
            rebalance = sbits - (rebalance - job->remaining);
            if (rebalance > 3 << BITRES && sp.itheta != 16384)
                mbits += rebalance - (3 << BITRES);
            cm |= (unsigned int)decode_partition(
                job, X, N, mbits, B, lowband, LM, gain * mid, fill);
        }
    } else {
        int q = bits2pulses(job->band, LM, b);
        int curr_bits = pulses2bits(job->band, LM, q);
        job->remaining -= curr_bits;
        while (job->remaining < 0 && q > 0) {
            job->remaining += curr_bits;
            q--;
            curr_bits = pulses2bits(job->band, LM, q);
            job->remaining -= curr_bits;
        }
        if (q != 0) {
            cm = (unsigned int)pvq_decode(job->priv, X, N, get_pulses(q),
                                          job->spread, B, job->ec, gain);
        } else {
            unsigned int cm_mask = (1u << B) - 1;
            int j;
            fill &= (int)cm_mask;
            if (!fill) {
                memset(X, 0, (unsigned long)N * sizeof(float));
            } else if (!lowband) {
                for (j = 0; j < N; j++) {
                    job->seed = lcg_next(job->seed);
                    X[j] = (float)((int)job->seed >> 20);
                }
                cm = cm_mask;
                renormalise(X, N, gain);
            } else {
                for (j = 0; j < N; j++) {
                    float tmp;
                    job->seed = lcg_next(job->seed);
                    tmp = (job->seed & 0x8000) ? (1.0f / 256.0f)
                                               : -(1.0f / 256.0f);
                    X[j] = lowband[j] + tmp;
                }
                cm = (unsigned int)fill;
                renormalise(X, N, gain);
            }
        }
    }
    return (int)cm;
}

static int decode_band(struct band_job *job, float *X, int N, int b, int B,
                       float *lowband, int LM, float *lowband_out,
                       float gain, float *lowband_scratch, int fill)
{
    int N0 = N, B0 = B, n_b = N / B, n_b0, time_divide = 0;
    int recombine = 0, long_blocks = B0 == 1, tf_change = job->tf_change;
    unsigned int cm;
    int k;

    if (N == 1)
        return band_n1(job, X, 0, lowband_out);
    if (tf_change > 0)
        recombine = tf_change;
    if (lowband_scratch && lowband &&
        (recombine || ((n_b & 1) == 0 && tf_change < 0) || B0 > 1)) {
        memcpy(lowband_scratch, lowband, (unsigned long)N * sizeof(float));
        lowband = lowband_scratch;
    }
    for (k = 0; k < recombine; k++) {
        static const unsigned char interleave_tab[16] = {
            0, 1, 1, 1, 2, 3, 3, 3, 2, 3, 3, 3, 2, 3, 3, 3
        };
        if (lowband)
            haar1(lowband, N >> k, 1 << k);
        fill = interleave_tab[fill & 0xF] |
               interleave_tab[fill >> 4] << 2;
    }
    B >>= recombine;
    n_b <<= recombine;
    while ((n_b & 1) == 0 && tf_change < 0) {
        if (lowband)
            haar1(lowband, n_b, B);
        fill |= fill << B;
        B <<= 1;
        n_b >>= 1;
        time_divide++;
        tf_change++;
    }
    B0 = B;
    n_b0 = n_b;
    if (B0 > 1 && lowband)
        reorder_blocks(job->priv, lowband, n_b >> recombine,
                       B0 << recombine, long_blocks, 0);

    cm = (unsigned int)decode_partition(job, X, N, b, B, lowband, LM,
                                        gain, fill);

    if (B0 > 1)
        reorder_blocks(job->priv, X, n_b >> recombine,
                       B0 << recombine, long_blocks, 1);
    n_b = n_b0;
    B = B0;
    for (k = 0; k < time_divide; k++) {
        B >>= 1;
        n_b <<= 1;
        cm |= cm >> B;
        haar1(X, n_b, B);
    }
    for (k = 0; k < recombine; k++) {
        static const unsigned char deinterleave_tab[16] = {
            0x00, 0x03, 0x0C, 0x0F, 0x30, 0x33, 0x3C, 0x3F,
            0xC0, 0xC3, 0xCC, 0xCF, 0xF0, 0xF3, 0xFC, 0xFF
        };
        cm = deinterleave_tab[cm & 0xF];
        haar1(X, N0 >> k, 1 << k);
    }
    B <<= recombine;
    if (lowband_out) {
        float n = (float)sqrt((double)N0);
        int j;
        for (j = 0; j < N0; j++)
            lowband_out[j] = n * X[j];
    }
    cm &= (1u << B) - 1;
    return (int)cm;
}

static void stereo_merge(float *X, float *Y, float mid, int N)
{
    double xp = 0.0, side = 0.0;
    float el, er, lgain, rgain;
    int j;
    for (j = 0; j < N; j++) {
        xp += (double)X[j] * Y[j];
        side += (double)Y[j] * Y[j];
    }
    xp *= mid;
    el = mid * mid + (float)side - 2.0f * (float)xp;
    er = mid * mid + (float)side + 2.0f * (float)xp;
    if (er < 6e-4f || el < 6e-4f) {
        memcpy(Y, X, (unsigned long)N * sizeof(float));
        return;
    }
    lgain = 1.0f / (float)sqrt((double)el);
    rgain = 1.0f / (float)sqrt((double)er);
    for (j = 0; j < N; j++) {
        float l = mid * X[j], r = Y[j];
        X[j] = lgain * (l - r);
        Y[j] = rgain * (l + r);
    }
}

static int decode_band_stereo(struct band_job *job, float *X, float *Y,
                              int N, int b, int B, float *lowband,
                              int LM, float *lowband_out,
                              float *lowband_scratch, int fill)
{
    struct split_info sp;
    float mid, side;
    unsigned int cm = 0;
    int orig_fill = fill;

    if (N == 1)
        return band_n1(job, X, Y, lowband_out);
    decode_theta(job, &sp, N, &b, B, B, LM, 1, &fill);
    mid = sp.imid * (1.0f / 32768.0f);
    side = sp.iside * (1.0f / 32768.0f);

    if (N == 2) {
        int c, sign = 0, mbits, sbits = 0;
        float *x2, *y2;
        if (sp.itheta != 0 && sp.itheta != 16384)
            sbits = 1 << BITRES;
        mbits = b - sbits;
        c = sp.itheta > 8192;
        job->remaining -= sp.qalloc + sbits;
        x2 = c ? Y : X;
        y2 = c ? X : Y;
        if (sbits)
            sign = (int)ec_dec_bits(job->ec, 1);
        sign = 1 - 2 * sign;
        cm = (unsigned int)decode_band(job, x2, N, mbits, B, lowband, LM,
                                       lowband_out, 1.0f,
                                       lowband_scratch, orig_fill);
        y2[0] = -sign * x2[1];
        y2[1] = sign * x2[0];
        {
            float tmp;
            X[0] *= mid; X[1] *= mid;
            Y[0] *= side; Y[1] *= side;
            tmp = X[0]; X[0] = tmp - Y[0]; Y[0] = tmp + Y[0];
            tmp = X[1]; X[1] = tmp - Y[1]; Y[1] = tmp + Y[1];
        }
    } else {
        int mbits = imax(0, imin(b, (b - sp.delta) / 2));
        int sbits = b - mbits;
        int rebalance;
        job->remaining -= sp.qalloc;
        rebalance = job->remaining;
        if (mbits >= sbits) {
            cm = (unsigned int)decode_band(job, X, N, mbits, B, lowband,
                                           LM, lowband_out, 1.0f,
                                           lowband_scratch, fill);
            rebalance = mbits - (rebalance - job->remaining);
            if (rebalance > 3 << BITRES && sp.itheta != 0)
                sbits += rebalance - (3 << BITRES);
            cm |= (unsigned int)decode_band(job, Y, N, sbits, B, 0, LM, 0,
                                            side, 0, fill >> B);
        } else {
            cm = (unsigned int)decode_band(job, Y, N, sbits, B, 0, LM, 0,
                                           side, 0, fill >> B);
            rebalance = sbits - (rebalance - job->remaining);
            if (rebalance > 3 << BITRES && sp.itheta != 16384)
                mbits += rebalance - (3 << BITRES);
            cm |= (unsigned int)decode_band(job, X, N, mbits, B, lowband,
                                            LM, lowband_out, 1.0f,
                                            lowband_scratch, fill);
        }
        stereo_merge(X, Y, mid, N);
    }
    if (sp.inv) {
        int j;
        for (j = 0; j < N; j++)
            Y[j] = -Y[j];
    }
    return (int)cm;
}

static void decode_all_bands(struct celt_priv *p, int start, int C,
                             const int *pulses, int short_blocks,
                             int spread, int dual_stereo, int intensity,
                             const int *tf_res, int total_bits,
                             int balance, struct ec_dec *ec, int LM,
                             int coded_bands, unsigned int *seed,
                             unsigned char *collapse_masks)
{
    int M = 1 << LM;
    int B = short_blocks ? M : 1;
    int norm_offset = M * celt_ebands[start];
    float *norm = p->normbuf[0];
    float *norm2 = p->normbuf[1];
    int lowband_offset = 0, update_lowband = 1, i;
    struct band_job job;

    job.priv = p;
    job.ec = ec;
    job.intensity = intensity;
    job.spread = spread;
    job.seed = *seed;

    for (i = start; i < g_end; i++) {
        int tell = tell_frac(ec);
        int b, N, effective_lowband = -1, last = i == g_end - 1;
        float *X = p->spec[0] + M * celt_ebands[i];
        float *Y = C == 2 ? p->spec[1] + M * celt_ebands[i] : 0;
        float *lowband_scratch = last ? 0 : p->lowband_scratch;
        unsigned int x_cm, y_cm;

        job.band = i;
        job.tf_change = tf_res[i];
        N = M * (celt_ebands[i + 1] - celt_ebands[i]);
        if (i != start)
            balance -= tell;
        job.remaining = total_bits - tell - 1;
        if (i <= coded_bands - 1) {
            int curr_balance = balance / imin(3, coded_bands - i);
            b = imax(0, imin(16383,
                             imin(job.remaining + 1, pulses[i] + curr_balance)));
        } else {
            b = 0;
        }

        if ((M * celt_ebands[i] - N >= M * celt_ebands[start] ||
             i == start + 1) && (update_lowband || lowband_offset == 0))
            lowband_offset = i;
        if (i == start + 1) {
            /* Hybrid folding: duplicate the tail of the first
               band's folding data so the second band can fold. */
            int n1 = M * (celt_ebands[start + 1] - celt_ebands[start]);
            int n2 = M * (celt_ebands[start + 2] - celt_ebands[start + 1]);
            memcpy(&norm[n1], &norm[2 * n1 - n2],
                   (unsigned long)(n2 - n1) * sizeof(float));
            if (dual_stereo)
                memcpy(&norm2[n1], &norm2[2 * n1 - n2],
                       (unsigned long)(n2 - n1) * sizeof(float));
        }

        if (lowband_offset != 0 &&
            (spread != 3 || B > 1 || job.tf_change < 0)) {
            int fold_start, fold_end, fold_i;
            effective_lowband = imax(0, M * celt_ebands[lowband_offset] -
                                        norm_offset - N);
            fold_start = lowband_offset;
            while (M * celt_ebands[--fold_start] >
                   effective_lowband + norm_offset)
                ;
            fold_end = lowband_offset - 1;
            while (++fold_end < i &&
                   M * celt_ebands[fold_end] < effective_lowband + norm_offset + N)
                ;
            x_cm = y_cm = 0;
            for (fold_i = fold_start; fold_i < fold_end; fold_i++) {
                x_cm |= collapse_masks[fold_i * C];
                y_cm |= collapse_masks[fold_i * C + C - 1];
            }
        } else {
            x_cm = y_cm = (1u << B) - 1;
        }

        if (dual_stereo && i == intensity) {
            int j;
            dual_stereo = 0;
            for (j = 0; j < M * celt_ebands[i] - norm_offset; j++)
                norm[j] = 0.5f * (norm[j] + norm2[j]);
        }
        if (dual_stereo) {
            x_cm = (unsigned int)decode_band(
                &job, X, N, b / 2, B,
                effective_lowband != -1 ? norm + effective_lowband : 0,
                LM, last ? 0 : norm + M * celt_ebands[i] - norm_offset,
                1.0f, lowband_scratch, (int)x_cm);
            y_cm = (unsigned int)decode_band(
                &job, Y, N, b / 2, B,
                effective_lowband != -1 ? norm2 + effective_lowband : 0,
                LM, last ? 0 : norm2 + M * celt_ebands[i] - norm_offset,
                1.0f, lowband_scratch, (int)y_cm);
        } else if (Y) {
            x_cm = (unsigned int)decode_band_stereo(
                &job, X, Y, N, b, B,
                effective_lowband != -1 ? norm + effective_lowband : 0,
                LM, last ? 0 : norm + M * celt_ebands[i] - norm_offset,
                lowband_scratch, (int)(x_cm | y_cm));
            y_cm = x_cm;
        } else {
            x_cm = (unsigned int)decode_band(
                &job, X, N, b, B,
                effective_lowband != -1 ? norm + effective_lowband : 0,
                LM, last ? 0 : norm + M * celt_ebands[i] - norm_offset,
                1.0f, lowband_scratch, (int)(x_cm | y_cm));
            y_cm = x_cm;
        }
        collapse_masks[i * C] = (unsigned char)x_cm;
        collapse_masks[i * C + C - 1] = (unsigned char)y_cm;
        balance += pulses[i] + tell;
        update_lowband = b > (N << BITRES);
    }
    *seed = job.seed;
}

static void anti_collapse(struct celt_priv *p, int start, int C, int LM,
                          int N, const unsigned char *collapse_masks,
                          const int *pulses, unsigned int seed)
{
    int i, c, j, k;
    for (i = start; i < g_end; i++) {
        int n0 = celt_ebands[i + 1] - celt_ebands[i];
        int depth = (1 + pulses[i]) / n0 >> LM;
        float thresh = 0.5f * (float)exp(-0.125 * depth * 0.6931471805599453);
        float sqrt_1 = 1.0f / (float)sqrt((double)(n0 << LM));
        for (c = 0; c < C; c++) {
            float prev1 = p->log_e[c][i];
            float prev2 = p->log_e2[c][i];
            float ediff, r;
            float *X;
            int renormalize = 0;
            if (C == 1) {
                prev1 = fmaxf_(prev1, p->log_e[1][i]);
                prev2 = fmaxf_(prev2, p->log_e2[1][i]);
            }
            ediff = fmaxf_(0.0f, p->band_e[c][i] - fminf_(prev1, prev2));
            r = 2.0f * (float)exp(-(double)ediff * 0.6931471805599453);
            if (LM == 3)
                r *= 1.41421356f;
            r = fminf_(thresh, r) * sqrt_1;
            X = p->spec[c] + (celt_ebands[i] << LM);
            for (k = 0; k < 1 << LM; k++) {
                if (!(collapse_masks[i * C + c] & 1 << k)) {
                    for (j = 0; j < n0; j++) {
                        seed = lcg_next(seed);
                        X[(j << LM) + k] = (seed & 0x8000) ? r : -r;
                    }
                    renormalize = 1;
                }
            }
            if (renormalize)
                renormalise(X, n0 << LM, 1.0f);
        }
    }
    (void)N;
}

/* ---- synthesis: denormalise, IMDCT, overlap (RFC 4.3.7) ---- */

/* Raw IMDCT block: z[n] = sum_k X[k] *
   cos(pi (2n+1+2NB) (2k+1) / (4NB)), n,k in [0,NB).
   With cos(a+(2k+1)pi/2) = -(-1)^k sin(a) this is a sine
   table lookup: sin(pi*m/(4NB)) with m=(2n+1)(2k+1), scaled
   to the 3840-entry table (NB divides 960).  Direct summation:
   at most 960x800 multiply-adds for a 20 ms block. */
static void imdct_block(struct celt_priv *p, const float *freq, int stride,
                        int offset, float *z, int NB)
{
    int scale = 960 / NB;
    int n, k;
    for (n = 0; n < NB; n++)
        z[n] = 0.0f;
    for (k = 0; k < NB; k++) {
        float xk = freq[offset + k * stride];
        int step, idx;
        float sign;
        if (xk == 0.0f)
            continue;
        step = (2 * k + 1) * scale;
        idx = step;                    /* m for n=0, scaled */
        sign = (k & 1) ? xk : -xk;     /* -(-1)^k * X[k] */
        for (n = 0; n < NB; n++) {
            int m = idx % 7680;
            float s = m < 3840 ? p->sin_tab[m] : -p->sin_tab[m - 3840];
            z[n] += sign * s;
            idx += 2 * step;
            if (idx >= 7680 * 64)
                idx %= 7680;
        }
    }
}

static void synthesis(struct celt_priv *p, int start, int C, int LM,
                      int transient, int silence)
{
    int M = 1 << LM;
    int N = 120 << LM;
    int B = transient ? M : 1;
    int NB = N / B;
    int c, i, b;

    for (c = 0; c < C; c++) {
        float *freq = p->freq;
        float *syn = p->buf[c] + SYN_OFF;
        for (i = 0; i < N; i++)
            freq[i] = 0.0f;
        if (!silence) {
            for (i = start; i < g_end; i++) {
                float lg = p->band_e[c][i] + celt_emeans[i];
                float g = (float)exp(0.6931471805599453 *
                                     (double)fminf_(32.0f, lg));
                int j;
                for (j = M * celt_ebands[i]; j < M * celt_ebands[i + 1]; j++)
                    freq[j] = p->spec[c][j] * g;
            }
        }
        for (b = 0; b < B; b++) {
            float *blk = syn + NB * b;
            /* Raw block into blk[60..60+NB), then mirror the
               first 120 samples against the previous tail in
               blk[0..60). */
            imdct_block(p, freq, B, b, blk + OVERLAP / 2, NB);
            for (i = 0; i < OVERLAP / 2; i++) {
                float x1 = blk[OVERLAP - 1 - i];
                float x2 = blk[i];
                blk[i] = celt_window[OVERLAP - 1 - i] * x2 -
                         celt_window[i] * x1;
                blk[OVERLAP - 1 - i] = celt_window[i] * x2 +
                                       celt_window[OVERLAP - 1 - i] * x1;
            }
        }
        for (i = 0; i < N; i++) {
            if (syn[i] > 1e6f)
                syn[i] = 1e6f;
            else if (syn[i] < -1e6f)
                syn[i] = -1e6f;
        }
    }
}

/* Pitch comb postfilter over syn[0..N), reading history at
   negative offsets, crossfading parameters over the overlap
   window when they change.  In place: taps at lag >= 15 read
   already-filtered samples, as in the reference. */
static void comb_filter(float *syn, int t0, int t1, int N,
                        float g0, float g1, int tapset0, int tapset1)
{
    float g00, g01, g02, g10, g11, g12;
    int i, overlap = OVERLAP;
    if (g0 == 0.0f && g1 == 0.0f)
        return;
    t0 = imax(t0, 15);
    t1 = imax(t1, 15);
    g00 = g0 * celt_tap_gains[tapset0][0];
    g01 = g0 * celt_tap_gains[tapset0][1];
    g02 = g0 * celt_tap_gains[tapset0][2];
    g10 = g1 * celt_tap_gains[tapset1][0];
    g11 = g1 * celt_tap_gains[tapset1][1];
    g12 = g1 * celt_tap_gains[tapset1][2];
    if (g0 == g1 && t0 == t1 && tapset0 == tapset1)
        overlap = 0;
    for (i = 0; i < overlap && i < N; i++) {
        float f = celt_window[i] * celt_window[i];
        syn[i] = syn[i]
            + (1.0f - f) * (g00 * syn[i - t0]
                            + g01 * (syn[i - t0 + 1] + syn[i - t0 - 1])
                            + g02 * (syn[i - t0 + 2] + syn[i - t0 - 2]))
            + f * (g10 * syn[i - t1]
                   + g11 * (syn[i - t1 + 1] + syn[i - t1 - 1])
                   + g12 * (syn[i - t1 + 2] + syn[i - t1 - 2]));
    }
    for (; i < N; i++) {
        syn[i] = syn[i]
            + g10 * syn[i - t1]
            + g11 * (syn[i - t1 + 1] + syn[i - t1 - 1])
            + g12 * (syn[i - t1 + 2] + syn[i - t1 - 2]);
    }
}

/* ---- one frame ---- */

int celt_decode_frame(struct celt_state *st, struct ec_dec *ec,
                      float *pcm, int frame_size, int channels,
                      int start_band, int end_band, int accum)
{
    struct celt_priv *p = (struct celt_priv *)st;
    int LM, M, N, C = channels, start = start_band;
    int len, total_bits, tell, silence, transient, intra;
    int pf_pitch = 0, pf_tapset = 0;
    float pf_gain = 0.0f;
    int spread, trim, anti_collapse_rsv, anti_collapse_on = 0;
    int cap[NBANDS], offsets[NBANDS], tf_res[NBANDS];
    int pulses[NBANDS], fine_quant[NBANDS], fine_priority[NBANDS];
    unsigned char collapse_masks[2 * NBANDS];
    struct alloc_out alloc;
    unsigned int seed;
    int bits, i, c;

    if (!p->cos_ready)
        celt_state_init(st);
    for (LM = 0; LM <= 3; LM++)
        if ((120 << LM) == frame_size)
            break;
    if (LM > 3 || C < 1 || C > 2 || start < 0 ||
        end_band <= start || end_band > NBANDS || !pcm)
        return -1;
    g_end = end_band;
    M = 1 << LM;
    N = frame_size;
    len = ec->storage;
    total_bits = len * 8;

    if (C == 1)
        for (i = 0; i < NBANDS; i++)
            p->band_e[0][i] = fmaxf_(p->band_e[0][i], p->band_e[1][i]);

    tell = ec_tell(ec);
    if (tell >= total_bits)
        silence = 1;
    else if (tell == 1)
        silence = bit_logp(ec, 15);
    else
        silence = 0;
    if (silence) {
        tell = total_bits;
        ec->nbits_total += tell - ec_tell(ec);
    }

    if (start == 0 && tell + 16 <= total_bits) {
        if (bit_logp(ec, 1)) {
            int octave = (int)dec_uint(ec, 6);
            int qg;
            pf_pitch = (16 << octave) +
                       (int)ec_dec_bits(ec, 4 + octave) - 1;
            qg = (int)ec_dec_bits(ec, 3);
            if (ec_tell(ec) + 2 <= total_bits)
                pf_tapset = ec_dec_icdf(ec, celt_tapset_icdf, 2);
            pf_gain = 0.09375f * (float)(qg + 1);
        }
        tell = ec_tell(ec);
    }

    transient = (LM > 0 && tell + 3 <= total_bits)
        ? bit_logp(ec, 3) : 0;
    if (transient)
        tell = ec_tell(ec);
    intra = tell + 3 <= total_bits ? bit_logp(ec, 3) : 0;

    coarse_energy(p, start, intra, ec, C, LM, total_bits);
    tf_decode(start, transient, tf_res, LM, ec, total_bits);

    tell = ec_tell(ec);
    spread = 2;                        /* SPREAD_NORMAL */
    if (tell + 4 <= total_bits)
        spread = ec_dec_icdf(ec, celt_spread_icdf, 5);

    for (i = 0; i < NBANDS; i++) {
        int n = (celt_ebands[i + 1] - celt_ebands[i]) << LM;
        cap[i] = (celt_cache_caps[LM][C - 1][i] + 64) * C * n >> 2;
    }

    /* Dynamic allocation boosts. */
    {
        int dynalloc_logp = 6;
        int total8 = total_bits << BITRES;
        int tell8 = tell_frac(ec);
        for (i = start; i < g_end; i++) {
            int width = C * (celt_ebands[i + 1] - celt_ebands[i]) << LM;
            int quanta = imin(width << BITRES,
                              imax(6 << BITRES, width));
            int loop_logp = dynalloc_logp, boost = 0;
            while (tell8 + (loop_logp << BITRES) < total8 &&
                   boost < cap[i]) {
                int flag = bit_logp(ec, loop_logp);
                tell8 = tell_frac(ec);
                if (!flag)
                    break;
                boost += quanta;
                total8 -= quanta;
                loop_logp = 1;
            }
            offsets[i] = boost;
            if (boost > 0)
                dynalloc_logp = imax(2, dynalloc_logp - 1);
        }
        trim = tell8 + (6 << BITRES) <= total8
            ? ec_dec_icdf(ec, celt_trim_icdf, 7) : 5;
    }

    bits = (len * 8 << BITRES) - tell_frac(ec) - 1;
    anti_collapse_rsv = transient && LM >= 2 &&
                        bits >= ((LM + 2) << BITRES) ? (1 << BITRES) : 0;
    bits -= anti_collapse_rsv;

    compute_allocation(start, offsets, cap, trim, bits, pulses,
                       fine_quant, fine_priority, C, LM, ec, &alloc);
    fine_energy(p, start, fine_quant, ec, C);

    /* Shift history so the previous tail sits at SYN_OFF. */
    for (c = 0; c < 2; c++)
        if (p->prev_frame > 0) {
            int i;
            for (i = 0; i < HIST + 60; i++)
                p->buf[c][i] = p->buf[c][i + p->prev_frame];
        }

    memset(p->spec, 0, sizeof(p->spec));
    memset(p->normbuf, 0, sizeof(p->normbuf));
    memset(collapse_masks, 0, sizeof(collapse_masks));
    seed = p->rng;
    decode_all_bands(p, start, C, pulses, transient ? M : 0, spread,
                     alloc.dual_stereo, alloc.intensity, tf_res,
                     len * (8 << BITRES) - anti_collapse_rsv,
                     alloc.balance, ec, LM, alloc.coded_bands, &seed,
                     collapse_masks);
    if (anti_collapse_rsv > 0)
        anti_collapse_on = (int)ec_dec_bits(ec, 1);
    finalise_energy(p, start, fine_quant, fine_priority,
                    len * 8 - ec_tell(ec), ec, C);
    if (anti_collapse_on)
        anti_collapse(p, start, C, LM, N, collapse_masks, pulses, seed);
    if (silence)
        for (c = 0; c < C; c++)
            for (i = 0; i < NBANDS; i++)
                p->band_e[c][i] = -28.0f;

    synthesis(p, start, C, LM, transient, silence);

    for (c = 0; c < C; c++) {
        float *syn = p->buf[c] + SYN_OFF;
        p->pf_period = imax(p->pf_period, 15);
        p->pf_period_old = imax(p->pf_period_old, 15);
        comb_filter(syn, p->pf_period_old, p->pf_period, 120,
                    p->pf_gain_old, p->pf_gain,
                    p->pf_tapset_old, p->pf_tapset);
        if (LM != 0)
            comb_filter(syn + 120, p->pf_period, pf_pitch, N - 120,
                        p->pf_gain, pf_gain, p->pf_tapset, pf_tapset);
    }
    p->pf_period_old = p->pf_period;
    p->pf_gain_old = p->pf_gain;
    p->pf_tapset_old = p->pf_tapset;
    p->pf_period = pf_pitch;
    p->pf_gain = pf_gain;
    p->pf_tapset = pf_tapset;
    if (LM != 0) {
        p->pf_period_old = p->pf_period;
        p->pf_gain_old = p->pf_gain;
        p->pf_tapset_old = p->pf_tapset;
    }

    if (C == 1)
        memcpy(p->band_e[1], p->band_e[0], sizeof(p->band_e[0]));
    if (!transient) {
        memcpy(p->log_e2, p->log_e, sizeof(p->log_e));
        memcpy(p->log_e, p->band_e, sizeof(p->band_e));
    } else {
        for (c = 0; c < 2; c++)
            for (i = 0; i < NBANDS; i++)
                p->log_e[c][i] = fminf_(p->log_e[c][i], p->band_e[c][i]);
    }
    {
        float max_bg = (float)imin(160, M) * 0.001f;
        for (c = 0; c < 2; c++)
            for (i = 0; i < NBANDS; i++)
                p->bg_e[c][i] = fminf_(p->bg_e[c][i] + max_bg,
                                       p->band_e[c][i]);
    }
    for (c = 0; c < 2; c++) {
        for (i = 0; i < start; i++) {
            p->band_e[c][i] = 0.0f;
            p->log_e[c][i] = p->log_e2[c][i] = -28.0f;
        }
        for (i = g_end; i < NBANDS; i++) {
            p->band_e[c][i] = 0.0f;
            p->log_e[c][i] = p->log_e2[c][i] = -28.0f;
        }
    }
    p->rng = ec->rng;
    p->prev_frame = N;

    /* De-emphasis and output. */
    for (c = 0; c < C; c++) {
        float *syn = p->buf[c] + SYN_OFF;
        float m = p->deemph_mem[c];
        for (i = 0; i < N; i++) {
            float tmp = syn[i] + m;
            m = CELT_PREEMPH * tmp;
            tmp *= 1.0f / 32768.0f;   /* CELT internal scale */
            if (accum)
                pcm[i * C + c] += tmp;
            else
                pcm[i * C + c] = tmp;
        }
        p->deemph_mem[c] = m;
    }

    if (ec_tell(ec) > 8 * len || ec->error)
        return -1;
    return 0;
}

/* OPUS-S1 packet layer: 2.5 ms redundancy crossfade,
   out = w*in2 + (1-w)*in1 with w = window[i]^2. */
void celt_smooth_fade(const float *in1, const float *in2,
                      float *out, int n, int channels)
{
    int i, c;
    for (c = 0; c < channels; c++)
        for (i = 0; i < n; i++) {
            float w = celt_window[i] * celt_window[i];
            out[i * channels + c] =
                w * in2[i * channels + c] +
                (1.0f - w) * in1[i * channels + c];
        }
}
