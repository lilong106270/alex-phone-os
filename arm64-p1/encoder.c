/* encoder.c - ENCODER-S1: WebCodecs encoder cores.
 * See encoder.h for the stated scope.  Each encoder is
 * written as the inverse of this guest's own decoder
 * core (h264dec.h / vp8dec.h / aacdec.c / opus_celt.c):
 * syntax, contexts, prediction, dequantisation and
 * reconstruction mirror the decoder exactly so the
 * encoder's reconstruction never drifts from what a
 * decoder produces.  Normative constant tables come
 * from the decoder table headers (h264tab.h,
 * enc_vp8tab.h, aactab.h, opus_celt_tab.h). */
#include <stddef.h>
#include <string.h>
#include <math.h>
#include "encoder.h"
#include "h264tab.h"
#include "enc_vp8tab.h"
#include "aactab.h"
#include "opus_celt_tab.h"

extern void *malloc(size_t);
extern void *calloc(size_t, size_t);
extern void free(void *);
static int enc_abs(int v){return v<0?-v:v;}

static int enc_clip8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}
static int enc_clampi(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* ---------- bit writer (MSB first) ---------- */
struct enc_bw {
    unsigned char *buf;
    int cap;
    int nbits;
    int over;
};
static void bw_init(struct enc_bw *b, unsigned char *buf,
                    int cap)
{
    b->buf = buf;
    b->cap = cap;
    b->nbits = 0;
    b->over = 0;
    if (cap > 0)
        buf[0] = 0;
}
static void bw_bit(struct enc_bw *b, int bit)
{
    int byte = b->nbits >> 3;
    if (byte >= b->cap) {
        b->over = 1;
        return;
    }
    if (bit)
        b->buf[byte] |= (unsigned char)(0x80 >> (b->nbits & 7));
    b->nbits++;
    if ((b->nbits & 7) == 0 && (b->nbits >> 3) < b->cap)
        b->buf[b->nbits >> 3] = 0;
}
static void bw_bits(struct enc_bw *b, unsigned int v, int n)
{
    int i;
    for (i = n - 1; i >= 0; i--)
        bw_bit(b, (int)((v >> i) & 1));
}
static void bw_ue(struct enc_bw *b, unsigned int v)
{
    unsigned int c = v + 1;
    int n = 0;
    while ((1u << (n + 1)) <= c)
        n++;
    bw_bits(b, 0, n);
    bw_bits(b, c, n + 1);
}
static void bw_se(struct enc_bw *b, int v)
{
    bw_ue(b, v <= 0 ? (unsigned int)(-2 * v)
                    : (unsigned int)(2 * v - 1));
}
static void bw_align_zero(struct enc_bw *b)
{
    while (b->nbits & 7)
        bw_bit(b, 0);
}
static int bw_bytes(const struct enc_bw *b)
{
    return (b->nbits + 7) >> 3;
}
/* rbsp trailing bits */
static void bw_trailing(struct enc_bw *b)
{
    bw_bit(b, 1);
    bw_align_zero(b);
}

/* RGBA -> YUV420 BT.601 limited, coded size cw x ch
   (even), edge replication outside w x h.  Planes are
   cw x ch, cw/2 x ch/2. */
static void enc_rgba_to_yuv(const unsigned char *rgba,
                            int w, int h, int cw, int ch,
                            unsigned char *Y,
                            unsigned char *U,
                            unsigned char *V)
{
    int x, y;
    for (y = 0; y < ch; y++) {
        int sy = y < h ? y : h - 1;
        for (x = 0; x < cw; x++) {
            int sx = x < w ? x : w - 1;
            const unsigned char *p =
                rgba + ((size_t)sy * w + sx) * 4;
            int r = p[0], g = p[1], bl = p[2];
            Y[y * cw + x] = (unsigned char)enc_clip8(
                16 + ((66 * r + 129 * g + 25 * bl + 128) >> 8));
        }
    }
    for (y = 0; y < ch / 2; y++) {
        int sy = 2 * y < h ? 2 * y : h - 1;
        int sy2 = 2 * y + 1 < h ? 2 * y + 1 : h - 1;
        for (x = 0; x < cw / 2; x++) {
            int sx = 2 * x < w ? 2 * x : w - 1;
            int sx2 = 2 * x + 1 < w ? 2 * x + 1 : w - 1;
            int r = 0, g = 0, bl = 0, i, j;
            const int xs[2] = { sx, sx2 };
            const int ys[2] = { sy, sy2 };
            for (j = 0; j < 2; j++)
                for (i = 0; i < 2; i++) {
                    const unsigned char *p =
                        rgba + ((size_t)ys[j] * w + xs[i]) * 4;
                    r += p[0];
                    g += p[1];
                    bl += p[2];
                }
            r = (r + 2) >> 2;
            g = (g + 2) >> 2;
            bl = (bl + 2) >> 2;
            U[y * (cw / 2) + x] = (unsigned char)enc_clip8(
                128 + ((-38 * r - 74 * g + 112 * bl + 128) >> 8));
            V[y * (cw / 2) + x] = (unsigned char)enc_clip8(
                128 + ((112 * r - 94 * g - 18 * bl + 128) >> 8));
        }
    }
}

int enc_video_init(struct enc_video *e, int kind, int w,
                   int h, int bitrate, double framerate)
{
    int cw, ch;
    double bpp;
    memset(e, 0, sizeof *e);
    e->kind = kind;
    e->w = w;
    e->h = h;
    cw = (w + 15) & ~15;
    ch = (h + 15) & ~15;
    e->y = malloc((size_t)cw * ch);
    e->u = malloc((size_t)(cw / 2) * (ch / 2));
    e->v = malloc((size_t)(cw / 2) * (ch / 2));
    e->nz = calloc((size_t)(cw / 16) * (ch / 16), 24);
    if (!e->y || !e->u || !e->v || !e->nz) {
        enc_video_free(e);
        return -1;
    }
    if (framerate <= 0)
        framerate = 30;
    if (bitrate <= 0)
        bitrate = (int)(w * h * framerate * 0.2);
    bpp = (double)bitrate / (w * h * framerate);
    /* coarse quantizer mapping only (stated) */
    e->qp = enc_clampi(
        (int)(30.0 - 5.0 * (log(bpp / 0.2) / log(2.0)) + 0.5),
        12, 44);
    e->vq = enc_clampi((e->qp - 10) * 3, 4, 112);
    return 0;
}
void enc_video_free(struct enc_video *e)
{
    free(e->y);
    free(e->u);
    free(e->v);
    free(e->nz);
    e->y = e->u = e->v = e->nz = 0;
}

/* ================= H.264 ================= */
static const unsigned char enc_zigzag4[16] = {
    0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15
};
static const unsigned char enc_blk4_xy[16][2] = {
    {0,0},{1,0},{0,1},{1,1},{2,0},{3,0},{2,1},{3,1},
    {0,2},{1,2},{0,3},{1,3},{2,2},{3,2},{2,3},{3,3}
};
/* forward transform D = 64 * Minv * R * Minv^T where
   Minv inverts the decoder 1D inverse transform */
static const float enc_minv[4][4] = {
    { 0.25f, 0.25f, 0.25f, 0.25f },
    { 0.4f, 0.2f, -0.2f, -0.4f },
    { 0.25f, -0.25f, -0.25f, 0.25f },
    { 0.2f, -0.4f, 0.4f, -0.2f }
};
static void enc_fwd4(const int *r, float *d)
{
    float tmp[16];
    int x, y, k;
    for (y = 0; y < 4; y++)
        for (x = 0; x < 4; x++) {
            float s = 0;
            for (k = 0; k < 4; k++)
                s += enc_minv[x][k] * r[y * 4 + k];
            tmp[y * 4 + x] = s;
        }
    for (y = 0; y < 4; y++)
        for (x = 0; x < 4; x++) {
            float s = 0;
            for (k = 0; k < 4; k++)
                s += enc_minv[y][k] * tmp[k * 4 + x];
            d[y * 4 + x] = 64.0f * s;
        }
}
static float enc_h264_step(int qp, int x, int y)
{
    int ls = h264_dequant4_init[qp % 6][(x & 1) + (y & 1)];
    return (float)ls * (float)(1 << (qp / 6));
}
static int enc_quant(float d, float step)
{
    float a = d < 0 ? -d : d;
    int l = (int)(a / step + 0.375f);
    return d < 0 ? -l : l;
}
/* decoder-mirror dequant + inverse transform */
static void enc_h264_dequant4(short *c, int qp)
{
    int x, y;
    for (y = 0; y < 4; y++)
        for (x = 0; x < 4; x++) {
            int i = y * 4 + x;
            int ls = h264_dequant4_init[qp % 6]
                                        [(x & 1) + (y & 1)];
            int v = c[i] * ls * 16;
            if (qp >= 24)
                v *= 1 << (qp / 6 - 4);
            else
                v = (v + (1 << (3 - qp / 6))) >>
                    (4 - qp / 6);
            c[i] = (short)v;
        }
}
static void enc_h264_itransform4(const short *c,
                                 unsigned char *dst,
                                 int stride)
{
    int tmp[16];
    int x, y;
    for (y = 0; y < 4; y++) {
        int d0 = c[y * 4 + 0], d1 = c[y * 4 + 1];
        int d2 = c[y * 4 + 2], d3 = c[y * 4 + 3];
        int e0 = d0 + d2, e1 = d0 - d2;
        int e2 = (d1 >> 1) - d3, e3 = d1 + (d3 >> 1);
        tmp[y * 4 + 0] = e0 + e3;
        tmp[y * 4 + 1] = e1 + e2;
        tmp[y * 4 + 2] = e1 - e2;
        tmp[y * 4 + 3] = e0 - e3;
    }
    for (x = 0; x < 4; x++) {
        int d0 = tmp[0 * 4 + x], d1 = tmp[1 * 4 + x];
        int d2 = tmp[2 * 4 + x], d3 = tmp[3 * 4 + x];
        int e0 = d0 + d2, e1 = d0 - d2;
        int e2 = (d1 >> 1) - d3, e3 = d1 + (d3 >> 1);
        int f0 = e0 + e3, f1 = e1 + e2;
        int f2 = e1 - e2, f3 = e0 - e3;
        dst[0 * stride + x] = (unsigned char)enc_clip8(
            dst[0 * stride + x] + ((f0 + 32) >> 6));
        dst[1 * stride + x] = (unsigned char)enc_clip8(
            dst[1 * stride + x] + ((f1 + 32) >> 6));
        dst[2 * stride + x] = (unsigned char)enc_clip8(
            dst[2 * stride + x] + ((f2 + 32) >> 6));
        dst[3 * stride + x] = (unsigned char)enc_clip8(
            dst[3 * stride + x] + ((f3 + 32) >> 6));
    }
}
static void enc_h264_luma_dc(short *c, int qp)
{
    int tmp[16];
    int x, y;
    for (y = 0; y < 4; y++) {
        int a = c[y * 4 + 0], b = c[y * 4 + 1];
        int cc = c[y * 4 + 2], d = c[y * 4 + 3];
        tmp[y * 4 + 0] = a + b + cc + d;
        tmp[y * 4 + 1] = a + b - cc - d;
        tmp[y * 4 + 2] = a - b - cc + d;
        tmp[y * 4 + 3] = a - b + cc - d;
    }
    for (x = 0; x < 4; x++) {
        int a = tmp[0 * 4 + x], b = tmp[1 * 4 + x];
        int cc = tmp[2 * 4 + x], d = tmp[3 * 4 + x];
        int f[4];
        int ls = h264_dequant4_init[qp % 6][0];
        f[0] = a + b + cc + d;
        f[1] = a + b - cc - d;
        f[2] = a - b - cc + d;
        f[3] = a - b + cc - d;
        for (y = 0; y < 4; y++) {
            int v = f[y] * ls * 16;
            if (qp >= 36)
                v <<= (qp / 6 - 6);
            else
                v = (v + (1 << (5 - qp / 6))) >>
                    (6 - qp / 6);
            c[y * 4 + x] = (short)v;
        }
    }
}
static void enc_h264_chroma_dc(short *c, int qp)
{
    int a = c[0], b = c[1], cc = c[2], d = c[3];
    int f[4];
    int ls = h264_dequant4_init[qp % 6][0];
    int i;
    f[0] = a + b + cc + d;
    f[1] = a - b + cc - d;
    f[2] = a + b - cc - d;
    f[3] = a - b - cc + d;
    for (i = 0; i < 4; i++) {
        int v = f[i] * ls * 16;
        if (qp >= 30)
            v <<= (qp / 6 - 5);
        else
            v = (v + (1 << (4 - qp / 6))) >>
                (5 - qp / 6);
        c[i] = (short)v;
    }
}
/* CAVLC encode one block: scan[] levels in scan order,
   max_coeff entries.  Returns TotalCoeff. */
static int enc_cavlc(struct enc_bw *bw, const short *scan,
                     int max_coeff, int nC, int chroma_dc)
{
    int pos[16], lev[16];
    int tc = 0, to = 0, i;
    for (i = 0; i < max_coeff; i++)
        if (scan[i]) {
            pos[tc] = i;
            lev[tc] = scan[i];
            tc++;
        }
    if (chroma_dc) {
        int idx = tc * 4 + 0;
        /* trailing ones computed below; patch after */
        (void)idx;
    }
    for (i = tc - 1; i >= 0 && to < 3; i--) {
        if (lev[i] == 1 || lev[i] == -1)
            to++;
        else
            break;
    }
    {
        int idx = tc * 4 + to;
        if (chroma_dc) {
            bw_bits(bw, h264_cavlc_cdc_bits[idx],
                    h264_cavlc_cdc_len[idx]);
        } else {
            int table = nC < 2 ? 0 : nC < 4 ? 1 :
                        nC < 8 ? 2 : 3;
            bw_bits(bw, h264_cavlc_ct_bits[table][idx],
                    h264_cavlc_ct_len[table][idx]);
        }
    }
    if (tc == 0)
        return 0;
    for (i = 0; i < to; i++)
        bw_bit(bw, lev[tc - 1 - i] < 0);
    {
        int suffix_length = (tc > 10 && to < 3) ? 1 : 0;
        for (i = to; i < tc; i++) {
            int level = lev[tc - 1 - i];
            int code = level > 0 ? 2 * level - 2
                                 : -2 * level - 1;
            int prefix, suffix_size, suffix;
            if (i == to && to < 3)
                code -= 2;
            if (suffix_length == 0) {
                if (code < 14) {
                    prefix = code;
                    suffix_size = 0;
                    suffix = 0;
                } else if (code < 30) {
                    prefix = 14;
                    suffix_size = 4;
                    suffix = code - 14;
                } else {
                    int v = code + 4066;
                    int k = 0;
                    while ((1 << (k + 1)) <= v)
                        k++;
                    prefix = k + 3;
                    suffix_size = prefix - 3;
                    suffix = v - (1 << k);
                }
            } else if (code < (15 << suffix_length)) {
                prefix = code >> suffix_length;
                suffix_size = suffix_length;
                suffix = code & ((1 << suffix_length) - 1);
            } else {
                int v = code - (15 << suffix_length) + 4096;
                int k = 0;
                while ((1 << (k + 1)) <= v)
                    k++;
                prefix = k + 3;
                suffix_size = prefix - 3;
                suffix = v - (1 << k);
            }
            bw_bits(bw, 0, prefix);
            bw_bit(bw, 1);
            if (suffix_size > 0)
                bw_bits(bw, (unsigned int)suffix,
                        suffix_size);
            if (suffix_length == 0)
                suffix_length = 1;
            if ((level < 0 ? -level : level) >
                    (3 << (suffix_length - 1)) &&
                suffix_length < 6)
                suffix_length++;
        }
    }
    if (tc < max_coeff) {
        int total_zeros = pos[tc - 1] - (tc - 1);
        int zeros_left = total_zeros;
        if (chroma_dc)
            bw_bits(bw,
                    h264_cavlc_cdc_tz_bits[tc - 1]
                                          [total_zeros],
                    h264_cavlc_cdc_tz_len[tc - 1]
                                         [total_zeros]);
        else
            bw_bits(bw,
                    h264_cavlc_tz_bits[tc - 1][total_zeros],
                    h264_cavlc_tz_len[tc - 1][total_zeros]);
        for (i = 0; i < tc - 1; i++) {
            int run = pos[tc - 1 - i] - pos[tc - 2 - i] - 1;
            if (zeros_left > 0) {
                int table = zeros_left > 7 ? 6
                                           : zeros_left - 1;
                bw_bits(bw,
                        h264_cavlc_run_bits[table][run],
                        h264_cavlc_run_len[table][run]);
            }
            zeros_left -= run;
        }
    }
    return tc;
}

struct enc_h264_ctx {
    struct enc_video *e;
    int mbw, mbh, cw, ch;
    const unsigned char *sy, *su, *sv;
};
struct enc_mb_cand {
    unsigned char y[256], u[64], v[64];
    unsigned char nz[24];
    unsigned char bits[8192];
    int nbits;
    long cost;
};
static int enc_nz_at(struct enc_h264_ctx *c, int mbx,
                     int mby, int rblk,
                     const unsigned char *cand_nz,
                     int cur_mbx, int cur_mby)
{
    if (mbx < 0 || mby < 0 || mbx >= c->mbw ||
        mby >= c->mbh)
        return -1;
    if (mbx == cur_mbx && mby == cur_mby)
        return cand_nz[rblk];
    return c->e->nz[(mby * c->mbw + mbx) * 24 + rblk];
}
/* nC for luma block (bx,by) of MB (mbx,mby) */
static int enc_nc_luma(struct enc_h264_ctx *c, int mbx,
                       int mby, int bx, int by,
                       const unsigned char *cand_nz)
{
    int na, nb;
    if (bx > 0)
        na = cand_nz[by * 4 + bx - 1];
    else
        na = enc_nz_at(c, mbx - 1, mby, by * 4 + 3,
                       cand_nz, mbx, mby);
    if (by > 0)
        nb = cand_nz[(by - 1) * 4 + bx];
    else
        nb = enc_nz_at(c, mbx, mby - 1, 12 + bx,
                       cand_nz, mbx, mby);
    if (na >= 0 && nb >= 0)
        return (na + nb + 1) >> 1;
    return na >= 0 ? na : nb >= 0 ? nb : 0;
}
static int enc_nc_chroma(struct enc_h264_ctx *c, int mbx,
                         int mby, int comp, int bx, int by,
                         const unsigned char *cand_nz)
{
    int off = 16 + comp * 4;
    int na, nb;
    if (bx > 0)
        na = cand_nz[off + by * 2 + bx - 1];
    else
        na = enc_nz_at(c, mbx - 1, mby, off + by * 2 + 1,
                       cand_nz, mbx, mby);
    if (by > 0)
        nb = cand_nz[off + (by - 1) * 2 + bx];
    else
        nb = enc_nz_at(c, mbx, mby - 1, off + 2 + bx,
                       cand_nz, mbx, mby);
    if (na >= 0 && nb >= 0)
        return (na + nb + 1) >> 1;
    return na >= 0 ? na : nb >= 0 ? nb : 0;
}
/* chroma DC prediction value for quadrant (qx,qy) */
static int enc_chroma_pred(struct enc_h264_ctx *c,
                           const unsigned char *plane,
                           int mbx, int mby, int qx, int qy)
{
    int cs = c->cw / 2;
    int have_top = mby > 0, have_left = mbx > 0;
    int top[8], left[8], i, s_top = 0, s_left = 0;
    for (i = 0; i < 8; i++) {
        top[i] = have_top
            ? plane[(mby * 8 - 1) * cs + mbx * 8 + i] : 128;
        left[i] = have_left
            ? plane[(mby * 8 + i) * cs + mbx * 8 - 1] : 128;
    }
    for (i = 0; i < 4; i++) {
        s_top += top[qx * 4 + i];
        s_left += left[qy * 4 + i];
    }
    if (qx == 1 && qy == 0)
        return have_top ? (s_top + 2) >> 2
            : have_left
                ? (left[0] + left[1] + left[2] + left[3] + 2) >> 2
                : 128;
    if (qx == 0 && qy == 1)
        return have_left ? (s_left + 2) >> 2
            : have_top
                ? (top[0] + top[1] + top[2] + top[3] + 2) >> 2
                : 128;
    if (have_top && have_left)
        return (s_top + s_left + 4) >> 3;
    if (have_top)
        return (s_top + 2) >> 2;
    if (have_left)
        return (s_left + 2) >> 2;
    return 128;
}
/* Encode chroma for one MB into cand (recon + nz);
   levels saved for the syntax writer.  Returns
   cbp_chroma. */
struct enc_chroma_lev {
    short dc[2][4];       /* raster 2x2 levels */
    short ac[2][4][16];   /* raster levels, [0] unused */
};
static int enc_h264_chroma(struct enc_h264_ctx *c,
                           int mbx, int mby,
                           struct enc_mb_cand *cand,
                           struct enc_chroma_lev *lev)
{
    int qp = c->e->qp;
    int qpc = h264_chroma_qp[qp];
    int cs = c->cw / 2;
    int comp, bx, by, i;
    int any_ac = 0, any_dc = 0;
    for (comp = 0; comp < 2; comp++) {
        const unsigned char *src = comp ? c->sv : c->su;
        const unsigned char *rec = comp ? c->e->v : c->e->u;
        unsigned char *dst = comp ? cand->v : cand->u;
        float dcs[4];
        short dclev[4];
        short dcdeq[4];
        for (by = 0; by < 2; by++)
            for (bx = 0; bx < 2; bx++) {
                int rblk = by * 2 + bx;
                int pred = enc_chroma_pred(c, rec, mbx, mby,
                                           bx, by);
                int r[16];
                float d[16];
                int x, y;
                for (y = 0; y < 4; y++)
                    for (x = 0; x < 4; x++) {
                        dst[(by * 4 + y) * 8 + bx * 4 + x] =
                            (unsigned char)pred;
                        r[y * 4 + x] =
                            src[(mby * 8 + by * 4 + y) * cs +
                                mbx * 8 + bx * 4 + x] - pred;
                    }
                enc_fwd4(r, d);
                dcs[rblk] = d[0];
                for (i = 1; i < 16; i++) {
                    int l = enc_quant(
                        d[i], enc_h264_step(qpc, i & 3, i >> 2));
                    lev->ac[comp][rblk][i] = (short)l;
                    if (l)
                        any_ac = 1;
                }
                lev->ac[comp][rblk][0] = 0;
            }
        {
            float step = (float)h264_dequant4_init[qpc % 6][0] *
                         (float)(1 << (qpc / 6)) * 0.5f;
            static const int m[4][4] = {
                {1,1,1,1},{1,-1,1,-1},
                {1,1,-1,-1},{1,-1,-1,1}
            };
            for (i = 0; i < 4; i++) {
                float f = (m[i][0] * dcs[0] + m[i][1] * dcs[1] +
                           m[i][2] * dcs[2] + m[i][3] * dcs[3]) /
                          (4.0f * step);
                dclev[i] = (short)enc_quant(f, 1.0f);
                if (dclev[i])
                    any_dc = 1;
                lev->dc[comp][i] = dclev[i];
                dcdeq[i] = dclev[i];
            }
        }
        enc_h264_chroma_dc(dcdeq, qpc);
        for (by = 0; by < 2; by++)
            for (bx = 0; bx < 2; bx++) {
                int rblk = by * 2 + bx;
                short blk[16];
                for (i = 0; i < 16; i++)
                    blk[i] = lev->ac[comp][rblk][i];
                enc_h264_dequant4(blk, qpc);
                blk[0] = dcdeq[rblk];
                enc_h264_itransform4(
                    blk, dst + (by * 4) * 8 + bx * 4, 8);
            }
    }
    return any_ac ? 2 : any_dc ? 1 : 0;
}
static void enc_h264_write_chroma(
    struct enc_h264_ctx *c, struct enc_bw *bw, int mbx,
    int mby, struct enc_mb_cand *cand,
    const struct enc_chroma_lev *lev, int cbp_chroma)
{
    int comp, bx, by, i;
    if (cbp_chroma < 1)
        return;
    for (comp = 0; comp < 2; comp++) {
        short scan[4];
        for (i = 0; i < 4; i++)
            scan[i] = lev->dc[comp][i];
        enc_cavlc(bw, scan, 4, 0, 1);
    }
    for (comp = 0; comp < 2; comp++)
        for (by = 0; by < 2; by++)
            for (bx = 0; bx < 2; bx++) {
                int rblk = by * 2 + bx;
                int tc = 0;
                if (cbp_chroma == 2) {
                    short scan[15];
                    int nc = enc_nc_chroma(c, mbx, mby, comp,
                                           bx, by, cand->nz);
                    for (i = 0; i < 15; i++)
                        scan[i] = lev->ac[comp][rblk]
                                         [enc_zigzag4[i + 1]];
                    tc = enc_cavlc(bw, scan, 15, nc, 0);
                }
                cand->nz[16 + comp * 4 + rblk] =
                    (unsigned char)tc;
            }
}
static long enc_mb_sse(struct enc_h264_ctx *c, int mbx,
                       int mby, const struct enc_mb_cand *cand)
{
    long sse = 0;
    int x, y;
    for (y = 0; y < 16; y++)
        for (x = 0; x < 16; x++) {
            int d = cand->y[y * 16 + x] -
                    c->sy[(mby * 16 + y) * c->cw + mbx * 16 + x];
            sse += (long)d * d;
        }
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++) {
            int d1 = cand->u[y * 8 + x] -
                     c->su[(mby * 8 + y) * (c->cw / 2) +
                           mbx * 8 + x];
            int d2 = cand->v[y * 8 + x] -
                     c->sv[(mby * 8 + y) * (c->cw / 2) +
                           mbx * 8 + x];
            sse += (long)d1 * d1 + (long)d2 * d2;
        }
    return sse;
}
/* I_4x4 DC candidate */
static void enc_h264_mb_i4(struct enc_h264_ctx *c, int mbx,
                           int mby, struct enc_mb_cand *cand)
{
    int qp = c->e->qp;
    short lev[16][16];
    int cbp_luma = 0, cbp_chroma, s, i;
    struct enc_chroma_lev clev;
    struct enc_bw bw;
    memset(cand->nz, 0, 24);
    for (s = 0; s < 16; s++) {
        int bx = enc_blk4_xy[s][0], by = enc_blk4_xy[s][1];
        int rblk = by * 4 + bx;
        int have_top = by > 0 || mby > 0;
        int have_left = bx > 0 || mbx > 0;
        int top[4], left[4], pred, r[16], x, y;
        float d[16];
        short blk[16];
        for (i = 0; i < 4; i++) {
            top[i] = by > 0
                ? cand->y[(by * 4 - 1) * 16 + bx * 4 + i]
                : mby > 0
                    ? c->e->y[(mby * 16 - 1) * c->cw +
                              mbx * 16 + bx * 4 + i]
                    : 128;
            left[i] = bx > 0
                ? cand->y[(by * 4 + i) * 16 + bx * 4 - 1]
                : mbx > 0
                    ? c->e->y[(mby * 16 + by * 4 + i) * c->cw +
                              mbx * 16 - 1]
                    : 128;
        }
        if (have_top && have_left)
            pred = (top[0] + top[1] + top[2] + top[3] +
                    left[0] + left[1] + left[2] + left[3] + 4) >> 3;
        else if (have_top)
            pred = (top[0] + top[1] + top[2] + top[3] + 2) >> 2;
        else if (have_left)
            pred = (left[0] + left[1] + left[2] + left[3] + 2) >> 2;
        else
            pred = 128;
        for (y = 0; y < 4; y++)
            for (x = 0; x < 4; x++) {
                cand->y[(by * 4 + y) * 16 + bx * 4 + x] =
                    (unsigned char)pred;
                r[y * 4 + x] =
                    c->sy[(mby * 16 + by * 4 + y) * c->cw +
                          mbx * 16 + bx * 4 + x] - pred;
            }
        enc_fwd4(r, d);
        cand->nz[rblk] = 0;
        for (i = 0; i < 16; i++) {
            int l = enc_quant(d[i],
                              enc_h264_step(qp, i & 3, i >> 2));
            lev[rblk][i] = (short)l;
            blk[i] = (short)l;
            if (l)
                cand->nz[rblk]++;
        }
        if (cand->nz[rblk])
            cbp_luma |= 1 << ((by >> 1) * 2 + (bx >> 1));
        enc_h264_dequant4(blk, qp);
        enc_h264_itransform4(blk,
                             cand->y + (by * 4) * 16 + bx * 4,
                             16);
    }
    cbp_chroma = enc_h264_chroma(c, mbx, mby, cand, &clev);
    bw_init(&bw, cand->bits, (int)sizeof cand->bits);
    bw_ue(&bw, 0);                 /* mb_type I_NxN */
    for (i = 0; i < 16; i++)
        bw_bit(&bw, 1);            /* prev mode = DC */
    bw_ue(&bw, 0);                 /* chroma DC */
    {
        int cbp = cbp_luma | (cbp_chroma << 4);
        int code = 0;
        for (i = 0; i < 48; i++)
            if (h264_me_intra_cbp[i] == cbp)
                code = i;
        bw_ue(&bw, (unsigned int)code);
        if (cbp != 0)
            bw_se(&bw, 0);         /* mb_qp_delta */
    }
    {
        int quad, bx, by;
        for (quad = 0; quad < 4; quad++) {
            int qx = (quad & 1) * 2, qy = (quad >> 1) * 2;
            if (!(cbp_luma & (1 << quad))) {
                for (by = 0; by < 2; by++)
                    for (bx = 0; bx < 2; bx++)
                        cand->nz[(qy + by) * 4 + qx + bx] = 0;
                continue;
            }
            for (by = 0; by < 2; by++)
                for (bx = 0; bx < 2; bx++) {
                    int rblk = (qy + by) * 4 + qx + bx;
                    short scan[16];
                    int nc = enc_nc_luma(c, mbx, mby,
                                         qx + bx, qy + by,
                                         cand->nz);
                    for (i = 0; i < 16; i++)
                        scan[i] = lev[rblk][enc_zigzag4[i]];
                    cand->nz[rblk] = (unsigned char)enc_cavlc(
                        &bw, scan, 16, nc, 0);
                }
        }
    }
    enc_h264_write_chroma(c, &bw, mbx, mby, cand, &clev,
                          cbp_chroma);
    cand->nbits = bw.nbits;
    cand->cost = enc_mb_sse(c, mbx, mby, cand) +
                 (long)qp * bw.nbits;
}
/* I_16x16 DC candidate */
static void enc_h264_mb_i16(struct enc_h264_ctx *c, int mbx,
                            int mby, struct enc_mb_cand *cand)
{
    int qp = c->e->qp;
    short lev[16][16];
    short dclev[16], dcdeq[16];
    float dcs[16];
    int cbp_luma = 0, cbp_chroma, bx, by, i, pred;
    struct enc_chroma_lev clev;
    struct enc_bw bw;
    memset(cand->nz, 0, 24);
    {
        int have_top = mby > 0, have_left = mbx > 0;
        int s_top = 0, s_left = 0;
        for (i = 0; i < 16; i++) {
            if (have_top)
                s_top += c->e->y[(mby * 16 - 1) * c->cw +
                                 mbx * 16 + i];
            if (have_left)
                s_left += c->e->y[(mby * 16 + i) * c->cw +
                                  mbx * 16 - 1];
        }
        if (have_top && have_left)
            pred = (s_top + s_left + 16) >> 5;
        else if (have_top)
            pred = (s_top + 8) >> 4;
        else if (have_left)
            pred = (s_left + 8) >> 4;
        else
            pred = 128;
    }
    for (by = 0; by < 4; by++)
        for (bx = 0; bx < 4; bx++) {
            int rblk = by * 4 + bx;
            int r[16], x, y;
            float d[16];
            for (y = 0; y < 4; y++)
                for (x = 0; x < 4; x++) {
                    cand->y[(by * 4 + y) * 16 + bx * 4 + x] =
                        (unsigned char)pred;
                    r[y * 4 + x] =
                        c->sy[(mby * 16 + by * 4 + y) * c->cw +
                              mbx * 16 + bx * 4 + x] - pred;
                }
            enc_fwd4(r, d);
            dcs[rblk] = d[0];
            lev[rblk][0] = 0;
            for (i = 1; i < 16; i++) {
                int l = enc_quant(
                    d[i], enc_h264_step(qp, i & 3, i >> 2));
                lev[rblk][i] = (short)l;
                if (l)
                    cbp_luma = 15;
            }
        }
    {
        static const int hm[4][4] = {
            {1,1,1,1},{1,1,-1,-1},
            {1,-1,-1,1},{1,-1,1,-1}
        };
        float step = (float)h264_dequant4_init[qp % 6][0] *
                     (float)(1 << (qp / 6)) * 0.25f;
        int x, y, k;
        float f[16];
        /* f = dcD / step; levels c = H^T f H / 16 */
        for (i = 0; i < 16; i++)
            f[i] = dcs[i] / step;
        for (y = 0; y < 4; y++)
            for (x = 0; x < 4; x++) {
                float s = 0;
                int yy, xx;
                for (yy = 0; yy < 4; yy++)
                    for (xx = 0; xx < 4; xx++)
                        s += hm[yy][y] * f[yy * 4 + xx] *
                             hm[xx][x];
                (void)k;
                dclev[y * 4 + x] =
                    (short)enc_quant(s / 16.0f, 1.0f);
                dcdeq[y * 4 + x] = dclev[y * 4 + x];
            }
    }
    enc_h264_luma_dc(dcdeq, qp);
    for (by = 0; by < 4; by++)
        for (bx = 0; bx < 4; bx++) {
            int rblk = by * 4 + bx;
            short blk[16];
            for (i = 0; i < 16; i++)
                blk[i] = lev[rblk][i];
            enc_h264_dequant4(blk, qp);
            blk[0] = dcdeq[rblk];
            enc_h264_itransform4(blk,
                                 cand->y + (by * 4) * 16 + bx * 4,
                                 16);
        }
    cbp_chroma = enc_h264_chroma(c, mbx, mby, cand, &clev);
    bw_init(&bw, cand->bits, (int)sizeof cand->bits);
    {
        int t = (cbp_luma ? 12 : 0) + cbp_chroma * 4 + 2;
        bw_ue(&bw, (unsigned int)(t + 1));  /* mb_type */
    }
    bw_ue(&bw, 0);                 /* chroma DC */
    bw_se(&bw, 0);                 /* mb_qp_delta */
    {
        short scan[16];
        int na = enc_nz_at(c, mbx - 1, mby, 3, cand->nz,
                           mbx, mby);
        int nb = enc_nz_at(c, mbx, mby - 1, 12, cand->nz,
                           mbx, mby);
        int nc = na >= 0 && nb >= 0 ? (na + nb + 1) >> 1
                 : na >= 0 ? na : nb >= 0 ? nb : 0;
        for (i = 0; i < 16; i++)
            scan[i] = dclev[enc_zigzag4[i]];
        enc_cavlc(&bw, scan, 16, nc, 0);
    }
    if (cbp_luma) {
        int quad;
        for (quad = 0; quad < 4; quad++) {
            int qx = (quad & 1) * 2, qy = (quad >> 1) * 2;
            for (by = 0; by < 2; by++)
                for (bx = 0; bx < 2; bx++) {
                    int rblk = (qy + by) * 4 + qx + bx;
                    short scan[15];
                    int nc = enc_nc_luma(c, mbx, mby,
                                         qx + bx, qy + by,
                                         cand->nz);
                    for (i = 0; i < 15; i++)
                        scan[i] = lev[rblk][enc_zigzag4[i + 1]];
                    cand->nz[rblk] = (unsigned char)enc_cavlc(
                        &bw, scan, 15, nc, 0);
                }
        }
    }
    enc_h264_write_chroma(c, &bw, mbx, mby, cand, &clev,
                          cbp_chroma);
    cand->nbits = bw.nbits;
    cand->cost = enc_mb_sse(c, mbx, mby, cand) +
                 (long)qp * bw.nbits;
}
static int enc_h264_sps(struct enc_video *e,
                        unsigned char *out, int cap)
{
    struct enc_bw bw;
    int mbw = (e->w + 15) / 16, mbh = (e->h + 15) / 16;
    int crop_r = (mbw * 16 - e->w) / 2;
    int crop_b = (mbh * 16 - e->h) / 2;
    bw_init(&bw, out, cap);
    bw_bits(&bw, 66, 8);           /* profile Baseline */
    bw_bits(&bw, 0, 8);            /* constraint flags */
    bw_bits(&bw, 30, 8);           /* level 3.0 */
    bw_ue(&bw, 0);                 /* sps id */
    bw_ue(&bw, 0);                 /* log2_max_frame_num-4 */
    bw_ue(&bw, 2);                 /* poc type 2 */
    bw_ue(&bw, 4);                 /* max ref frames */
    bw_bit(&bw, 0);                /* gaps not allowed */
    bw_ue(&bw, (unsigned int)(mbw - 1));
    bw_ue(&bw, (unsigned int)(mbh - 1));
    bw_bit(&bw, 1);                /* frame_mbs_only */
    bw_bit(&bw, 1);                /* direct_8x8_inference */
    if (crop_r || crop_b) {
        bw_bit(&bw, 1);
        bw_ue(&bw, 0);
        bw_ue(&bw, (unsigned int)crop_r);
        bw_ue(&bw, 0);
        bw_ue(&bw, (unsigned int)crop_b);
    } else
        bw_bit(&bw, 0);
    bw_bit(&bw, 0);                /* no VUI */
    bw_trailing(&bw);
    return bw.over ? -1 : bw_bytes(&bw);
}
static int enc_h264_pps(struct enc_video *e,
                        unsigned char *out, int cap)
{
    struct enc_bw bw;
    bw_init(&bw, out, cap);
    bw_ue(&bw, 0);                 /* pps id */
    bw_ue(&bw, 0);                 /* sps id */
    bw_bit(&bw, 0);                /* CAVLC */
    bw_bit(&bw, 0);                /* bottom_field_poc */
    bw_ue(&bw, 0);                 /* slice groups - 1 */
    bw_ue(&bw, 0);                 /* ref l0 - 1 */
    bw_ue(&bw, 0);                 /* ref l1 - 1 */
    bw_bit(&bw, 0);                /* weighted pred */
    bw_bits(&bw, 0, 2);            /* weighted bipred */
    bw_se(&bw, e->qp - 26);        /* pic_init_qp-26 */
    bw_se(&bw, 0);                 /* pic_init_qs-26 */
    bw_se(&bw, 0);                 /* chroma_qp_offset */
    bw_bit(&bw, 1);                /* deblock ctrl present */
    bw_bit(&bw, 0);                /* constrained intra */
    bw_bit(&bw, 0);                /* redundant pic cnt */
    bw_trailing(&bw);
    return bw.over ? -1 : bw_bytes(&bw);
}
/* append one NAL (header byte + rbsp with emulation
   prevention), annexb start code or 4-byte length */
static int enc_put_nal(unsigned char *out, int cap, int pos,
                       int annexb, int nal_header,
                       const unsigned char *rbsp, int rlen)
{
    int i, zeros = 0;
    if (annexb) {
        if (pos + 4 > cap)
            return -1;
        out[pos++] = 0;
        out[pos++] = 0;
        out[pos++] = 0;
        out[pos++] = 1;
    } else {
        int total = 1 + rlen, j;
        /* count emulation bytes first */
        zeros = 0;
        for (i = 0; i < rlen; i++) {
            if (zeros >= 2 && rbsp[i] <= 3) {
                total++;
                zeros = 0;
            }
            zeros = rbsp[i] == 0 ? zeros + 1 : 0;
        }
        if (pos + 4 + total > cap)
            return -1;
        for (j = 3; j >= 0; j--)
            out[pos++] = (unsigned char)(total >> (j * 8));
    }
    if (pos >= cap)
        return -1;
    out[pos++] = (unsigned char)nal_header;
    zeros = 0;
    for (i = 0; i < rlen; i++) {
        if (zeros >= 2 && rbsp[i] <= 3) {
            if (pos >= cap)
                return -1;
            out[pos++] = 3;
            zeros = 0;
        }
        if (pos >= cap)
            return -1;
        out[pos++] = rbsp[i];
        zeros = rbsp[i] == 0 ? zeros + 1 : 0;
    }
    return pos;
}
static int enc_h264_frame(struct enc_video *e,
                          const unsigned char *rgba,
                          int key, int annexb,
                          unsigned char *out, int cap,
                          int *out_len, int *is_key,
                          unsigned char *desc, int *desc_len)
{
    int mbw = (e->w + 15) / 16, mbh = (e->h + 15) / 16;
    int cw = mbw * 16, ch = mbh * 16;
    unsigned char *sy, *su, *sv, *rbsp;
    struct enc_h264_ctx ctx;
    struct enc_bw bw;
    int mbx, mby, pos = 0, idr;
    unsigned char sps[64], pps[64];
    int sps_len, pps_len;
    *desc_len = 0;
    idr = key || !e->started;
    sy = malloc((size_t)cw * ch);
    su = malloc((size_t)(cw / 2) * (ch / 2));
    sv = malloc((size_t)(cw / 2) * (ch / 2));
    rbsp = malloc(1024 * 1024);
    if (!sy || !su || !sv || !rbsp) {
        free(sy); free(su); free(sv); free(rbsp);
        return -1;
    }
    enc_rgba_to_yuv(rgba, e->w, e->h, cw, ch, sy, su, sv);
    ctx.e = e;
    ctx.mbw = mbw;
    ctx.mbh = mbh;
    ctx.cw = cw;
    ctx.ch = ch;
    ctx.sy = sy;
    ctx.su = su;
    ctx.sv = sv;
    bw_init(&bw, rbsp, 1024 * 1024);
    bw_ue(&bw, 0);                 /* first_mb */
    bw_ue(&bw, 7);                 /* slice_type I (all) */
    bw_ue(&bw, 0);                 /* pps id */
    bw_bits(&bw, (unsigned int)(e->frame_num & 15), 4);
    if (idr)
        bw_ue(&bw, (unsigned int)e->idr_id);
    if (idr) {
        bw_bit(&bw, 0);            /* no_output_prior */
        bw_bit(&bw, 0);            /* long_term_ref */
    }
    /* delta pictures are non-reference (nal_ref_idc 0):
       intra-only, nothing references them, so no
       dec_ref_pic_marking field */
    bw_se(&bw, 0);                 /* slice_qp_delta */
    bw_ue(&bw, 1);                 /* deblocking disabled */
    for (mby = 0; mby < mbh; mby++)
        for (mbx = 0; mbx < mbw; mbx++) {
            struct enc_mb_cand c4, c16;
            struct enc_mb_cand *win;
            int i, x, y;
            enc_h264_mb_i4(&ctx, mbx, mby, &c4);
            enc_h264_mb_i16(&ctx, mbx, mby, &c16);
            win = c16.cost < c4.cost ? &c16 : &c4;
            for (i = 0; i < win->nbits; i++)
                bw_bit(&bw, (win->bits[i >> 3] >>
                             (7 - (i & 7))) & 1);
            for (y = 0; y < 16; y++)
                memcpy(e->y + (mby * 16 + y) * cw + mbx * 16,
                       win->y + y * 16, 16);
            for (y = 0; y < 8; y++) {
                memcpy(e->u + (mby * 8 + y) * (cw / 2) +
                           mbx * 8, win->u + y * 8, 8);
                memcpy(e->v + (mby * 8 + y) * (cw / 2) +
                           mbx * 8, win->v + y * 8, 8);
            }
            (void)x;
            memcpy(e->nz + (mby * mbw + mbx) * 24, win->nz,
                   24);
        }
    bw_trailing(&bw);
    if (bw.over) {
        free(sy); free(su); free(sv); free(rbsp);
        return -1;
    }
    sps_len = enc_h264_sps(e, sps, (int)sizeof sps);
    pps_len = enc_h264_pps(e, pps, (int)sizeof pps);
    if (idr && annexb) {
        pos = enc_put_nal(out, cap, pos, 1, 0x67, sps,
                          sps_len);
        if (pos >= 0)
            pos = enc_put_nal(out, cap, pos, 1, 0x68, pps,
                              pps_len);
    }
    if (pos >= 0)
        pos = enc_put_nal(out, cap, pos, annexb,
                          idr ? 0x65 : 0x01, rbsp,
                          bw_bytes(&bw));
    free(sy); free(su); free(sv); free(rbsp);
    if (pos < 0)
        return -1;
    if (idr && !annexb) {
        /* avcC description */
        int p = 0, i;
        desc[p++] = 1;
        desc[p++] = 66;
        desc[p++] = 0;
        desc[p++] = 30;
        desc[p++] = 0xff;
        desc[p++] = 0xe1;
        desc[p++] = (unsigned char)((sps_len + 1) >> 8);
        desc[p++] = (unsigned char)(sps_len + 1);
        desc[p++] = 0x67;       /* SPS NAL header */
        for (i = 0; i < sps_len; i++)
            desc[p++] = sps[i];
        desc[p++] = 1;
        desc[p++] = (unsigned char)((pps_len + 1) >> 8);
        desc[p++] = (unsigned char)(pps_len + 1);
        desc[p++] = 0x68;       /* PPS NAL header */
        for (i = 0; i < pps_len; i++)
            desc[p++] = pps[i];
        *desc_len = p;
    }
    e->frame_num++;
    if (idr)
        e->idr_id++;
    e->started = 1;
    *out_len = pos;
    *is_key = idr;
    return 0;
}

/* ================= VP8 ================= */
/* boolean range encoder, inverse of vp8dec.h's v8_bd:
   prob is P(bit=0)*256, split = 1+((range-1)*prob>>8) */
struct enc_bool {
    unsigned char *buf;
    int cap, len;
    unsigned long long low;
    unsigned int rng;
    int sh;
    int over;
};
static void enc_bool_init(struct enc_bool *b,
                          unsigned char *buf, int cap)
{
    b->buf = buf;
    b->cap = cap;
    b->len = 0;
    b->low = 0;
    b->rng = 255;
    b->sh = 48;
    b->over = 0;
}
static void enc_bool_emit(struct enc_bool *b)
{
    unsigned long long v = b->low >> 48;
    if (v > 255) {
        int i = b->len - 1;
        while (i >= 0 && b->buf[i] == 255) {
            b->buf[i] = 0;
            i--;
        }
        if (i >= 0)
            b->buf[i]++;
        v &= 255;
    }
    if (b->len >= b->cap) {
        b->over = 1;
        return;
    }
    b->buf[b->len++] = (unsigned char)v;
    b->low = (b->low & ((1ULL << 48) - 1)) << 8;
    b->sh += 8;
}
static void enc_bool_bit(struct enc_bool *b, int bit,
                         int prob)
{
    unsigned int split = 1 + (((b->rng - 1) *
                               (unsigned int)prob) >> 8);
    int s = 0;
    if (bit) {
        b->low += (unsigned long long)split << b->sh;
        b->rng -= split;
    } else {
        b->rng = split;
    }
    while ((b->rng << s) < 128)
        s++;
    b->rng <<= s;
    b->sh -= s;
    while (b->sh < 40)
        enc_bool_emit(b);
}
static void enc_bool_value(struct enc_bool *b,
                           unsigned int v, int bits)
{
    int i;
    for (i = bits - 1; i >= 0; i--)
        enc_bool_bit(b, (int)((v >> i) & 1), 128);
}
static void enc_bool_stop(struct enc_bool *b)
{
    int i;
    b->low += (unsigned long long)b->rng << (b->sh - 1);
    for (i = 0; i < 8; i++)
        enc_bool_emit(b);
}
static const unsigned char enc_v8_kbands[17] = {
    0, 1, 2, 3, 6, 4, 5, 6, 6, 6, 6, 6, 6, 6, 6, 7, 0
};
static const unsigned char enc_v8_cat3[3] = { 173, 148, 140 };
static const unsigned char enc_v8_cat4[4] = {
    176, 155, 140, 135
};
static const unsigned char enc_v8_cat5[5] = {
    180, 157, 141, 134, 130
};
static const unsigned char enc_v8_cat6[11] = {
    254, 254, 243, 230, 196, 177, 153, 140, 133, 130, 129
};
static void enc_v8_large(struct enc_bool *b,
                         const unsigned char *p, int v)
{
    if (v == 2) {
        enc_bool_bit(b, 0, p[3]);
        enc_bool_bit(b, 0, p[4]);
    } else if (v <= 4) {
        enc_bool_bit(b, 0, p[3]);
        enc_bool_bit(b, 1, p[4]);
        enc_bool_bit(b, v - 3, p[5]);
    } else if (v <= 6) {
        enc_bool_bit(b, 1, p[3]);
        enc_bool_bit(b, 0, p[6]);
        enc_bool_bit(b, 0, p[7]);
        enc_bool_bit(b, v - 5, 159);
    } else if (v <= 10) {
        enc_bool_bit(b, 1, p[3]);
        enc_bool_bit(b, 0, p[6]);
        enc_bool_bit(b, 1, p[7]);
        enc_bool_bit(b, (v - 7) / 2, 165);
        enc_bool_bit(b, (v - 7) % 2, 145);
    } else {
        int cat, base, nbits, i;
        const unsigned char *tab;
        if (v < 19) {
            cat = 0; base = 11; nbits = 3; tab = enc_v8_cat3;
        } else if (v < 35) {
            cat = 1; base = 19; nbits = 4; tab = enc_v8_cat4;
        } else if (v < 67) {
            cat = 2; base = 35; nbits = 5; tab = enc_v8_cat5;
        } else {
            cat = 3; base = 67; nbits = 11; tab = enc_v8_cat6;
        }
        enc_bool_bit(b, 1, p[3]);
        enc_bool_bit(b, 1, p[6]);
        enc_bool_bit(b, cat >> 1, p[8]);
        enc_bool_bit(b, cat & 1, p[9 + (cat >> 1)]);
        v -= base;
        for (i = nbits - 1; i >= 0; i--)
            enc_bool_bit(b, (v >> i) & 1, tab[nbits - 1 - i]);
    }
}
/* write one 4x4 block, lev[] in scan order from first;
   returns decoder's nz (last nonzero scan pos + 1, or
   first when all zero) */
static int enc_v8_coeffs(struct enc_bool *b, int type,
                         int ctx, const short *lev, int first)
{
    int n = first;
    const unsigned char *p = &enc_v8_coef_probs0[
        ((type * 8 + enc_v8_kbands[n]) * 3 + ctx) * 11];
    while (n < 16) {
        int i, any = 0, v, nextctx;
        for (i = n; i < 16; i++)
            if (lev[i])
                any = 1;
        if (!any) {
            enc_bool_bit(b, 0, p[0]);
            return n;
        }
        enc_bool_bit(b, 1, p[0]);
        while (!lev[n]) {
            enc_bool_bit(b, 0, p[1]);
            n++;
            p = &enc_v8_coef_probs0[
                ((type * 8 + enc_v8_kbands[n]) * 3 + 0) * 11];
        }
        enc_bool_bit(b, 1, p[1]);
        v = lev[n] < 0 ? -lev[n] : lev[n];
        if (v == 1) {
            enc_bool_bit(b, 0, p[2]);
            nextctx = 1;
        } else {
            enc_bool_bit(b, 1, p[2]);
            enc_v8_large(b, p, v);
            nextctx = 2;
        }
        enc_bool_bit(b, lev[n] < 0, 128);
        n++;
        if (n < 16)
            p = &enc_v8_coef_probs0[
                ((type * 8 + enc_v8_kbands[n]) * 3 +
                 nextctx) * 11];
    }
    return 16;
}
#define ENC_MUL1(x) ((((x) * 20091) >> 16) + (x))
#define ENC_MUL2(x) (((x) * 35468) >> 16)
static void enc_v8_transform_one(const short *in,
                                 unsigned char *dst, int stride)
{
    int C[16], i;
    for (i = 0; i < 4; i++) {
        const int a = in[0] + in[8];
        const int bb = in[0] - in[8];
        const int c = ENC_MUL2(in[4]) - ENC_MUL1(in[12]);
        const int d = ENC_MUL1(in[4]) + ENC_MUL2(in[12]);
        C[i * 4 + 0] = a + d;
        C[i * 4 + 1] = bb + c;
        C[i * 4 + 2] = bb - c;
        C[i * 4 + 3] = a - d;
        in++;
    }
    for (i = 0; i < 4; i++) {
        const int dc = C[i] + 4;
        const int a = dc + C[i + 8];
        const int bb = dc - C[i + 8];
        const int c = ENC_MUL2(C[i + 4]) - ENC_MUL1(C[i + 12]);
        const int d = ENC_MUL1(C[i + 4]) + ENC_MUL2(C[i + 12]);
        dst[0 * stride + i] = (unsigned char)enc_clip8(
            dst[0 * stride + i] + ((a + d) >> 3));
        dst[1 * stride + i] = (unsigned char)enc_clip8(
            dst[1 * stride + i] + ((bb + c) >> 3));
        dst[2 * stride + i] = (unsigned char)enc_clip8(
            dst[2 * stride + i] + ((bb - c) >> 3));
        dst[3 * stride + i] = (unsigned char)enc_clip8(
            dst[3 * stride + i] + ((a - d) >> 3));
    }
}
static void enc_v8_transform_ac3(const short *in,
                                 unsigned char *dst, int stride)
{
    const int a = in[0] + 4;
    const int c4 = ENC_MUL2(in[4]);
    const int d4 = ENC_MUL1(in[4]);
    const int c1 = ENC_MUL2(in[1]);
    const int d1 = ENC_MUL1(in[1]);
    int dc, row;
    const int rows[4][2] = {
        {0, 0}, {0, 0}, {0, 0}, {0, 0}
    };
    (void)rows;
    for (row = 0; row < 4; row++) {
        dc = a + (row == 0 ? d4 : row == 1 ? c4 :
                  row == 2 ? -c4 : -d4);
        dst[row * stride + 0] = (unsigned char)enc_clip8(
            dst[row * stride + 0] + ((dc + d1) >> 3));
        dst[row * stride + 1] = (unsigned char)enc_clip8(
            dst[row * stride + 1] + ((dc + c1) >> 3));
        dst[row * stride + 2] = (unsigned char)enc_clip8(
            dst[row * stride + 2] + ((dc - c1) >> 3));
        dst[row * stride + 3] = (unsigned char)enc_clip8(
            dst[row * stride + 3] + ((dc - d1) >> 3));
    }
}
static void enc_v8_transform_dc(const short *in,
                                unsigned char *dst, int stride)
{
    const int dc = in[0] + 4;
    int i, j;
    for (j = 0; j < 4; j++)
        for (i = 0; i < 4; i++)
            dst[j * stride + i] = (unsigned char)enc_clip8(
                dst[j * stride + i] + (dc >> 3));
}
static void enc_v8_wht(const short *in, short *out16)
{
    int tmp[16];
    int i;
    for (i = 0; i < 4; i++) {
        const int a0 = in[0 + i] + in[12 + i];
        const int a1 = in[4 + i] + in[8 + i];
        const int a2 = in[4 + i] - in[8 + i];
        const int a3 = in[0 + i] - in[12 + i];
        tmp[0 + i] = a0 + a1;
        tmp[8 + i] = a0 - a1;
        tmp[4 + i] = a3 + a2;
        tmp[12 + i] = a3 - a2;
    }
    for (i = 0; i < 4; i++) {
        const int dc = tmp[0 + i * 4] + 3;
        const int a0 = dc + tmp[3 + i * 4];
        const int a1 = tmp[1 + i * 4] + tmp[2 + i * 4];
        const int a2 = tmp[1 + i * 4] - tmp[2 + i * 4];
        const int a3 = dc - tmp[3 + i * 4];
        out16[i * 4 + 0] = (short)((a0 + a1) >> 3);
        out16[i * 4 + 1] = (short)((a3 + a2) >> 3);
        out16[i * 4 + 2] = (short)((a0 - a1) >> 3);
        out16[i * 4 + 3] = (short)((a3 - a2) >> 3);
    }
}
/* forward: D = (Mc^T R Mc) / 2 */
static void enc_v8_fwd4(const int *r, float *d)
{
    static const float mc[4][4] = {
        { 1.0f, 1.30656f, 1.0f, 0.54120f },
        { 1.0f, 0.54120f, -1.0f, -1.30656f },
        { 1.0f, -0.54120f, -1.0f, 1.30656f },
        { 1.0f, -1.30656f, 1.0f, -0.54120f }
    };
    float tmp[16];
    int x, y, k;
    for (y = 0; y < 4; y++)
        for (x = 0; x < 4; x++) {
            float s = 0;
            for (k = 0; k < 4; k++)
                s += mc[k][y] * r[k * 4 + x];
            tmp[y * 4 + x] = s;
        }
    for (y = 0; y < 4; y++)
        for (x = 0; x < 4; x++) {
            float s = 0;
            for (k = 0; k < 4; k++)
                s += tmp[y * 4 + k] * mc[k][x];
            d[y * 4 + x] = s * 0.5f;
        }
}
static int enc_v8_quant(float d, int q)
{
    int l = enc_quant(d, (float)q);
    return enc_clampi(l, -2047, 2047);
}
static int enc_vp8_frame(struct enc_video *e,
                         const unsigned char *rgba,
                         int key, unsigned char *out,
                         int cap, int *out_len, int *is_key)
{
    int mbw = (e->w + 15) / 16, mbh = (e->h + 15) / 16;
    int cw = mbw * 16, ch = mbh * 16;
    int cs = cw / 2;
    unsigned char *sy, *su, *sv, *hdrbuf, *tokbuf;
    struct enc_bool hdr, tok;
    int idr = key || !e->started;
    int mbx, mby, i;
    int q = e->vq;
    int q_y1_dc = enc_v8_dc_table[q];
    int q_y1_ac = enc_v8_ac_table[q];
    int q_y2_dc = enc_v8_dc_table[q] * 2;
    int q_y2_ac = (enc_v8_ac_table[q] * 101581) >> 16;
    int q_uv_dc = enc_v8_dc_table[q > 117 ? 117 : q];
    int q_uv_ac = enc_v8_ac_table[q];
    unsigned char *tnz_y, *tnz_u, *tnz_v, *tnz_dc;
    if (q_y2_ac < 8)
        q_y2_ac = 8;
    sy = malloc((size_t)cw * ch);
    su = malloc((size_t)cs * (ch / 2));
    sv = malloc((size_t)cs * (ch / 2));
    hdrbuf = malloc(256 * 1024);
    tokbuf = malloc(1024 * 1024);
    tnz_y = calloc((size_t)mbw, 4);
    tnz_u = calloc((size_t)mbw, 2);
    tnz_v = calloc((size_t)mbw, 2);
    tnz_dc = calloc((size_t)mbw, 1);
    if (!sy || !su || !sv || !hdrbuf || !tokbuf ||
        !tnz_y || !tnz_u || !tnz_v || !tnz_dc) {
        free(sy); free(su); free(sv); free(hdrbuf);
        free(tokbuf); free(tnz_y); free(tnz_u);
        free(tnz_v); free(tnz_dc);
        return -1;
    }
    enc_rgba_to_yuv(rgba, e->w, e->h, cw, ch, sy, su, sv);
    enc_bool_init(&hdr, hdrbuf, 256 * 1024);
    enc_bool_init(&tok, tokbuf, 1024 * 1024);
    if (idr) {
        enc_bool_bit(&hdr, 0, 128);  /* color space */
        enc_bool_bit(&hdr, 0, 128);  /* clamping */
    }
    enc_bool_bit(&hdr, 0, 128);      /* segmentation off */
    enc_bool_bit(&hdr, 0, 128);      /* filter: normal */
    enc_bool_value(&hdr, 0, 6);      /* filter level 0 */
    enc_bool_value(&hdr, 0, 3);      /* sharpness 0 */
    enc_bool_bit(&hdr, 0, 128);      /* no lf deltas */
    enc_bool_value(&hdr, 0, 2);      /* 1 token partition */
    enc_bool_value(&hdr, (unsigned int)q, 7);
    for (i = 0; i < 5; i++)
        enc_bool_bit(&hdr, 0, 128);  /* no dq deltas */
    if (idr) {
        enc_bool_bit(&hdr, 1, 128);  /* refresh entropy */
    } else {
        enc_bool_bit(&hdr, 1, 128);  /* refresh golden */
        enc_bool_bit(&hdr, 1, 128);  /* refresh altref */
        enc_bool_bit(&hdr, 0, 128);  /* sign bias gold */
        enc_bool_bit(&hdr, 0, 128);  /* sign bias alt */
        enc_bool_bit(&hdr, 1, 128);  /* refresh entropy */
        enc_bool_bit(&hdr, 1, 128);  /* refresh last */
    }
    for (i = 0; i < 1056; i++)
        enc_bool_bit(&hdr, 0, enc_v8_coef_update_probs[i]);
    enc_bool_bit(&hdr, 0, 128);      /* no skip prob */
    if (!idr) {
        enc_bool_value(&hdr, 63, 8);   /* prob_intra */
        enc_bool_value(&hdr, 63, 8);   /* prob_last */
        enc_bool_value(&hdr, 63, 8);   /* prob_gf */
        enc_bool_bit(&hdr, 0, 128);    /* ymode probs keep */
        enc_bool_bit(&hdr, 0, 128);    /* uv probs keep */
        {
            int p, j;
            for (p = 0; p < 2; p++)
                for (j = 0; j < 19; j++)
                    enc_bool_bit(&hdr, 0,
                                 enc_v8_mv_update_probs[p][j]);
        }
    }
    for (mby = 0; mby < mbh; mby++) {
        unsigned char lnz_y[4] = { 0, 0, 0, 0 };
        unsigned char lnz_u[2] = { 0, 0 };
        unsigned char lnz_v[2] = { 0, 0 };
        int lnz_dc = 0;
        for (mbx = 0; mbx < mbw; mbx++) {
            /* MB mode: DC_PRED luma, DC chroma */
            if (idr) {
                enc_bool_bit(&hdr, 1, 145);
                enc_bool_bit(&hdr, 0, 156);
                enc_bool_bit(&hdr, 0, 163);
                enc_bool_bit(&hdr, 0, 142);
            } else {
                enc_bool_bit(&hdr, 0, 63);   /* intra */
                enc_bool_bit(&hdr, 0, 112);  /* ymode DC */
                enc_bool_bit(&hdr, 0, 162);  /* uv DC */
            }
            /* prediction */
            {
                int pred_y, pred_u, pred_v, x, y;
                if (mbx == 0 && mby == 0)
                    pred_y = 128;
                else if (mbx == 0) {
                    int s = 8;
                    for (i = 0; i < 16; i++)
                        s += e->y[(mby * 16 - 1) * cw +
                                  mbx * 16 + i];
                    pred_y = s >> 4;
                } else if (mby == 0) {
                    int s = 8;
                    for (i = 0; i < 16; i++)
                        s += e->y[(mby * 16 + i) * cw +
                                  mbx * 16 - 1];
                    pred_y = s >> 4;
                } else {
                    int s = 16;
                    for (i = 0; i < 16; i++)
                        s += e->y[(mby * 16 - 1) * cw +
                                  mbx * 16 + i] +
                             e->y[(mby * 16 + i) * cw +
                                  mbx * 16 - 1];
                    pred_y = s >> 5;
                }
                for (y = 0; y < 16; y++)
                    for (x = 0; x < 16; x++)
                        e->y[(mby * 16 + y) * cw + mbx * 16 + x] =
                            (unsigned char)pred_y;
                {
                    const unsigned char *planes[2];
                    unsigned char *dsts[2];
                    int preds[2], comp;
                    planes[0] = e->u;
                    planes[1] = e->v;
                    dsts[0] = e->u;
                    dsts[1] = e->v;
                    for (comp = 0; comp < 2; comp++) {
                        const unsigned char *pl = planes[comp];
                        if (mbx == 0 && mby == 0)
                            preds[comp] = 128;
                        else if (mbx == 0) {
                            int s = 4;
                            for (i = 0; i < 8; i++)
                                s += pl[(mby * 8 - 1) * cs +
                                        mbx * 8 + i];
                            preds[comp] = s >> 3;
                        } else if (mby == 0) {
                            int s = 4;
                            for (i = 0; i < 8; i++)
                                s += pl[(mby * 8 + i) * cs +
                                        mbx * 8 - 1];
                            preds[comp] = s >> 3;
                        } else {
                            int s = 8;
                            for (i = 0; i < 8; i++)
                                s += pl[(mby * 8 - 1) * cs +
                                        mbx * 8 + i] +
                                     pl[(mby * 8 + i) * cs +
                                        mbx * 8 - 1];
                            preds[comp] = s >> 4;
                        }
                        for (y = 0; y < 8; y++)
                            for (x = 0; x < 8; x++)
                                dsts[comp][(mby * 8 + y) * cs +
                                           mbx * 8 + x] =
                                    (unsigned char)preds[comp];
                    }
                    pred_u = preds[0];
                    pred_v = preds[1];
                    (void)pred_u;
                    (void)pred_v;
                }
            }
            /* luma residual: 16 blocks */
            {
                float dcs[16];
                short ylev[16][16];
                short y2lev_raster[16];
                short y2scan[16];
                short dcdeq[16];
                int bx, by, nz;
                for (by = 0; by < 4; by++)
                    for (bx = 0; bx < 4; bx++) {
                        int rblk = by * 4 + bx;
                        int r[16], x, y;
                        float d[16];
                        for (y = 0; y < 4; y++)
                            for (x = 0; x < 4; x++)
                                r[y * 4 + x] =
                                    sy[(mby * 16 + by * 4 + y) *
                                           cw + mbx * 16 +
                                       bx * 4 + x] -
                                    e->y[(mby * 16 + by * 4 + y) *
                                             cw + mbx * 16 +
                                         bx * 4 + x];
                        enc_v8_fwd4(r, d);
                        dcs[rblk] = d[0];
                        ylev[rblk][0] = 0;
                        for (i = 1; i < 16; i++)
                            ylev[rblk][enc_zigzag4[i]] =
                                (short)enc_v8_quant(
                                    d[enc_zigzag4[i]],
                                    q_y1_ac);
                    }
                {
                    static const int hm[4][4] = {
                        {1,1,1,1},{1,1,-1,-1},
                        {1,-1,-1,1},{1,-1,1,-1}
                    };
                    int x, y;
                    for (y = 0; y < 4; y++)
                        for (x = 0; x < 4; x++) {
                            float s = 0;
                            int yy, xx;
                            for (yy = 0; yy < 4; yy++)
                                for (xx = 0; xx < 4; xx++)
                                    s += hm[yy][y] *
                                         dcs[yy * 4 + xx] *
                                         hm[xx][x];
                            s *= 0.5f;
                            y2lev_raster[y * 4 + x] = (short)
                                enc_v8_quant(
                                    s, (y == 0 && x == 0)
                                           ? q_y2_dc
                                           : q_y2_ac);
                        }
                }
                for (i = 0; i < 16; i++)
                    y2scan[i] = y2lev_raster[enc_zigzag4[i]];
                nz = enc_v8_coeffs(&tok, 1,
                                   tnz_dc[mbx] + lnz_dc,
                                   y2scan, 0);
                tnz_dc[mbx] = (unsigned char)(nz > 0);
                lnz_dc = nz > 0;
                {
                    short dcq[16];
                    for (i = 0; i < 16; i++)
                        dcq[i] = (short)(y2lev_raster[i] *
                                         (i == 0 ? q_y2_dc
                                                 : q_y2_ac));
                    if (nz > 1) {
                        enc_v8_wht(dcq, dcdeq);
                    } else {
                        int dc0 = (dcq[0] + 3) >> 3;
                        for (i = 0; i < 16; i++)
                            dcdeq[i] = (short)dc0;
                    }
                }
                {
                    unsigned char topf[4], botf[4];
                    int x, y;
                    for (x = 0; x < 4; x++)
                        topf[x] = tnz_y[mbx * 4 + x];
                    for (y = 0; y < 4; y++) {
                        int l = lnz_y[y];
                        for (x = 0; x < 4; x++) {
                            int rblk = y * 4 + x;
                            int ctx = l + topf[x];
                            int nz2 = enc_v8_coeffs(
                                &tok, 0, ctx, ylev[rblk], 1);
                            short coeffs[16];
                            int code;
                            l = nz2 > 1;
                            topf[x] = (unsigned char)l;
                            botf[x] = (unsigned char)l;
                            coeffs[0] = dcdeq[rblk];
                            for (i = 1; i < 16; i++)
                                coeffs[enc_zigzag4[i]] =
                                    (short)(ylev[rblk][i] *
                                            q_y1_ac);
                            code = nz2 > 3 ? 3 : nz2 > 1 ? 2 :
                                   coeffs[0] != 0;
                            if (code == 3)
                                enc_v8_transform_one(
                                    coeffs,
                                    e->y + (mby * 16 + y * 4) *
                                               cw + mbx * 16 +
                                           x * 4, cw);
                            else if (code == 2)
                                enc_v8_transform_ac3(
                                    coeffs,
                                    e->y + (mby * 16 + y * 4) *
                                               cw + mbx * 16 +
                                           x * 4, cw);
                            else if (code == 1)
                                enc_v8_transform_dc(
                                    coeffs,
                                    e->y + (mby * 16 + y * 4) *
                                               cw + mbx * 16 +
                                           x * 4, cw);
                        }
                        lnz_y[y] = (unsigned char)l;
                    }
                    for (x = 0; x < 4; x++)
                        tnz_y[mbx * 4 + x] = botf[x];
                }
                (void)q_y1_dc;
            }
            /* chroma residual */
            {
                int comp;
                for (comp = 0; comp < 2; comp++) {
                    const unsigned char *src =
                        comp ? sv : su;
                    unsigned char *dst = comp ? e->v : e->u;
                    unsigned char *tnz =
                        comp ? tnz_v : tnz_u;
                    unsigned char *lnz =
                        comp ? lnz_v : lnz_u;
                    unsigned char topf[2], botf[2];
                    short coeffs_all[4][16];
                    int codes[4];
                    int x, y, bits = 0;
                    topf[0] = tnz[mbx * 2];
                    topf[1] = tnz[mbx * 2 + 1];
                    for (y = 0; y < 2; y++) {
                        int l = lnz[y];
                        for (x = 0; x < 2; x++) {
                            int rblk = y * 2 + x;
                            int r[16], xx, yy;
                            float d[16];
                            short scan[16];
                            int ctx = l + topf[x];
                            int nz2;
                            for (yy = 0; yy < 4; yy++)
                                for (xx = 0; xx < 4; xx++)
                                    r[yy * 4 + xx] =
                                        src[(mby * 8 + y * 4 +
                                             yy) * cs +
                                            mbx * 8 + x * 4 +
                                            xx] -
                                        dst[(mby * 8 + y * 4 +
                                             yy) * cs +
                                            mbx * 8 + x * 4 + xx];
                            enc_v8_fwd4(r, d);
                            for (i = 0; i < 16; i++) {
                                int lev = enc_v8_quant(
                                    d[enc_zigzag4[i]],
                                    i == 0 ? q_uv_dc
                                           : q_uv_ac);
                                scan[i] = (short)lev;
                                coeffs_all[rblk]
                                          [enc_zigzag4[i]] =
                                    (short)(lev *
                                            (i == 0 ? q_uv_dc
                                                    : q_uv_ac));
                            }
                            nz2 = enc_v8_coeffs(&tok, 2, ctx,
                                                scan, 0);
                            l = nz2 > 0;
                            topf[x] = (unsigned char)l;
                            botf[x] = (unsigned char)l;
                            codes[rblk] =
                                nz2 > 3 ? 3 : nz2 > 1 ? 2 :
                                coeffs_all[rblk][0] != 0;
                        }
                        lnz[y] = (unsigned char)l;
                    }
                    tnz[mbx * 2] = botf[0];
                    tnz[mbx * 2 + 1] = botf[1];
                    for (i = 0; i < 4; i++)
                        bits = (bits << 2) | codes[i];
                    if (bits & 0xff) {
                        if (bits & 0xaa) {
                            int bx, by;
                            for (by = 0; by < 2; by++)
                                for (bx = 0; bx < 2; bx++)
                                    enc_v8_transform_one(
                                        coeffs_all[by * 2 + bx],
                                        dst + (mby * 8 +
                                               by * 4) * cs +
                                            mbx * 8 + bx * 4, cs);
                        } else {
                            int bx, by;
                            for (by = 0; by < 2; by++)
                                for (bx = 0; bx < 2; bx++)
                                    if (coeffs_all[by * 2 + bx][0])
                                        enc_v8_transform_dc(
                                            coeffs_all[by * 2 + bx],
                                            dst + (mby * 8 +
                                                   by * 4) * cs +
                                                mbx * 8 + bx * 4,
                                            cs);
                        }
                    }
                }
            }
        }
    }
    enc_bool_stop(&hdr);
    enc_bool_stop(&tok);
    {
        int pos = 0;
        unsigned int tag;
        if (hdr.over || tok.over)
            goto fail;
        tag = (idr ? 0 : 1) | (0 << 1) | (1 << 4) |
              ((unsigned int)hdr.len << 5);
        if (cap < 3 + (idr ? 7 : 0) + hdr.len + tok.len)
            goto fail;
        out[pos++] = (unsigned char)tag;
        out[pos++] = (unsigned char)(tag >> 8);
        out[pos++] = (unsigned char)(tag >> 16);
        if (idr) {
            out[pos++] = 0x9d;
            out[pos++] = 0x01;
            out[pos++] = 0x2a;
            out[pos++] = (unsigned char)e->w;
            out[pos++] = (unsigned char)(e->w >> 8);
            out[pos++] = (unsigned char)e->h;
            out[pos++] = (unsigned char)(e->h >> 8);
        }
        memcpy(out + pos, hdrbuf, hdr.len);
        pos += hdr.len;
        memcpy(out + pos, tokbuf, tok.len);
        pos += tok.len;
        *out_len = pos;
        *is_key = idr;
        e->started = 1;
        free(sy); free(su); free(sv); free(hdrbuf);
        free(tokbuf); free(tnz_y); free(tnz_u);
        free(tnz_v); free(tnz_dc);
        return 0;
    }
fail:
    free(sy); free(su); free(sv); free(hdrbuf);
    free(tokbuf); free(tnz_y); free(tnz_u);
    free(tnz_v); free(tnz_dc);
    return -1;
}
int enc_video_frame(struct enc_video *e,
                    const unsigned char *rgba, int key,
                    int annexb, unsigned char *out,
                    int cap, int *out_len, int *is_key,
                    unsigned char *desc, int *desc_len)
{
    *desc_len = 0;
    if (e->kind == ENC_AVC)
        return enc_h264_frame(e, rgba, key, annexb, out,
                              cap, out_len, is_key, desc,
                              desc_len);
    return enc_vp8_frame(e, rgba, key, out, cap, out_len,
                         is_key);
}

/* ================= AAC-LC ================= */
static const int enc_aac_rates[13] = {
    96000, 88200, 64000, 48000, 44100, 32000, 24000,
    22050, 16000, 12000, 11025, 8000, 7350
};
int enc_aac_rate_index(int rate)
{
    int i;
    for (i = 0; i < 13; i++)
        if (enc_aac_rates[i] == rate)
            return i;
    return -1;
}
static float enc_cos_tab[8192];
static int enc_cos_ready;
static void enc_cos_init(void)
{
    int i;
    if (enc_cos_ready)
        return;
    enc_cos_ready = 1;
    for (i = 0; i < 8192; i++)
        enc_cos_tab[i] =
            (float)cos(3.141592653589793 * i / 4096.0);
}
/* forward MDCT, inverse of aacdec.c's IMDCT:
   X[k] = sum_i w[i] s[i] cos(pi/4096 *
          (2i+1+512)(2k+1)), s in PCM units,
   w = sine window sin(pi/2048*(i+0.5)) */
static void enc_aac_mdct(const float *s, float *spec)
{
    int i, k;
    float ws[2048];
    enc_cos_init();
    for (i = 0; i < 2048; i++)
        ws[i] = s[i] *
                (float)sin(3.141592653589793 / 2048.0 *
                           (i + 0.5));
    for (k = 0; k < 1024; k++) {
        double acc = 0;
        int step = 2 * (2 * k + 1);
        int idx = (512 + 1) * (2 * k + 1);
        for (i = 0; i < 2048; i++) {
            acc += ws[i] * enc_cos_tab[idx & 8191];
            idx += step;
        }
        spec[k] = (float)(2.0 * acc);
    }
}
struct enc_aac_chan {
    float spec[1024];
    short q[1024];
    int sf[52];
    int cb[52];
    int max_sfb;
};
static int enc_aac_cb_cost(const struct enc_aac_chan *ch,
                           int sfb, const unsigned short *swb,
                           int cb)
{
    int start = swb[sfb], end = swb[sfb + 1];
    int k, cost = 0;
    if (cb <= 4) {
        for (k = start; k < end; k += 4) {
            int idx, i;
            if (cb <= 2)
                idx = ((ch->q[k] + 1) * 27 +
                       (ch->q[k + 1] + 1) * 9 +
                       (ch->q[k + 2] + 1) * 3 +
                       (ch->q[k + 3] + 1));
            else
                idx = ((enc_abs(ch->q[k])) * 27 +
                       enc_abs(ch->q[k + 1]) * 9 +
                       enc_abs(ch->q[k + 2]) * 3 +
                       enc_abs(ch->q[k + 3]));
            cost += aac_spec_bits[cb - 1][idx];
            if (cb >= 3)
                for (i = 0; i < 4; i++)
                    if (ch->q[k + i])
                        cost++;
        }
    } else {
        int base = cb <= 6 ? 9 : cb <= 8 ? 8 :
                   cb <= 10 ? 13 : 17;
        for (k = start; k < end; k += 2) {
            int idx, i;
            if (cb <= 6)
                idx = (ch->q[k] + 4) * 9 + (ch->q[k + 1] + 4);
            else {
                int a = enc_abs(ch->q[k]), bb = enc_abs(ch->q[k + 1]);
                if (a > 16) a = 16;
                if (bb > 16) bb = 16;
                idx = a * base + bb;
            }
            cost += aac_spec_bits[cb - 1][idx];
            if (cb >= 7) {
                for (i = 0; i < 2; i++) {
                    int a = enc_abs(ch->q[k + i]);
                    if (a)
                        cost++;
                    if (cb == 11 && a >= 16) {
                        int n = 0;
                        while ((1 << (n + 1)) <= a)
                            n++;
                        cost += (n - 4) + 1 + n;
                    }
                }
            }
        }
    }
    return cost;
}
static void enc_aac_quantize(struct enc_aac_chan *ch,
                             int rate_idx, int sf_offset,
                             int qmax)
{
    const unsigned short *swb = aac_swb_long[rate_idx];
    float global_max = 0;
    int sfb, k, prev_sf = -1;
    for (k = 0; k < 1024; k++) {
        float a = ch->spec[k] < 0 ? -ch->spec[k]
                                  : ch->spec[k];
        if (a > global_max)
            global_max = a;
    }
    for (sfb = 0; sfb < ch->max_sfb; sfb++) {
        int start = swb[sfb], end = swb[sfb + 1];
        float xmax = 0;
        int sf, maxabs = 0, cb, best_cb = 11, best_cost;
        float gain;
        for (k = start; k < end; k++) {
            float a = ch->spec[k] < 0 ? -ch->spec[k]
                                      : ch->spec[k];
            if (a > xmax)
                xmax = a;
        }
        if (xmax < global_max * 0.0004f || xmax < 64.0f) {
            ch->cb[sfb] = 0;
            ch->sf[sfb] = 0;
            for (k = start; k < end; k++)
                ch->q[k] = 0;
            continue;
        }
        sf = 100 + (int)(4.0 * (log((double)xmax /
                                     pow((double)qmax,
                                         4.0 / 3.0)) /
                                 log(2.0)) + 0.5) + sf_offset;
        sf = enc_clampi(sf, 0, 255);
        /* scalefactor deltas are coded in +-60: clamp
           before quantising so the decoder gain matches
           the quantiser gain */
        if (prev_sf >= 0)
            sf = enc_clampi(sf, prev_sf - 60,
                            prev_sf + 60);
        ch->sf[sfb] = sf;
        gain = (float)pow(2.0, (sf - 100) / 4.0);
        for (k = start; k < end; k++) {
            float a = ch->spec[k] < 0 ? -ch->spec[k]
                                      : ch->spec[k];
            int qq = (int)(pow((double)(a / gain), 0.75) +
                           0.4054);
            if (qq > 8191)
                qq = 8191;
            ch->q[k] = (short)(ch->spec[k] < 0 ? -qq : qq);
            if (qq > maxabs)
                maxabs = qq;
        }
        if (maxabs == 0) {
            ch->cb[sfb] = 0;
            continue;
        }
        prev_sf = sf;
        best_cost = 1 << 30;
        for (cb = 1; cb <= 11; cb++) {
            int cost;
            if (cb <= 2 && maxabs > 1)
                continue;
            if (cb >= 3 && cb <= 4 && maxabs > 2)
                continue;
            if (cb >= 5 && cb <= 6 && maxabs > 4)
                continue;
            if (cb >= 7 && cb <= 8 && maxabs > 7)
                continue;
            if (cb >= 9 && cb <= 10 && maxabs > 12)
                continue;
            cost = enc_aac_cb_cost(ch, sfb, swb, cb);
            if (cost < best_cost) {
                best_cost = cost;
                best_cb = cb;
            }
        }
        ch->cb[sfb] = best_cb;
    }
    for (sfb = ch->max_sfb; sfb < 52; sfb++) {
        ch->cb[sfb] = 0;
        ch->sf[sfb] = 0;
    }
    for (k = swb[ch->max_sfb]; k < 1024; k++)
        ch->q[k] = 0;
}
/* write one individual_channel_stream (no ics_info when
   common_window; caller wrote it + ms_mask) */
static void enc_aac_write_ics(struct enc_bw *bw,
                              struct enc_aac_chan *ch,
                              int rate_idx, int common_window)
{
    const unsigned short *swb = aac_swb_long[rate_idx];
    int sfb, k, first_sf = -1, prev_sf;
    for (sfb = 0; sfb < ch->max_sfb; sfb++)
        if (ch->cb[sfb]) {
            first_sf = ch->sf[sfb];
            break;
        }
    if (first_sf < 0)
        first_sf = 100;
    bw_bits(bw, (unsigned int)first_sf, 8); /* global_gain */
    if (!common_window) {
        bw_bit(bw, 0);              /* ics_reserved */
        bw_bits(bw, 0, 2);          /* ONLY_LONG */
        bw_bit(bw, 0);              /* sine window */
        bw_bits(bw, (unsigned int)ch->max_sfb, 6);
        bw_bit(bw, 0);              /* no predictor */
    }
    /* section data, run-length */
    sfb = 0;
    while (sfb < ch->max_sfb) {
        int cb = ch->cb[sfb];
        int run = 1;
        while (sfb + run < ch->max_sfb &&
               ch->cb[sfb + run] == cb)
            run++;
        bw_bits(bw, (unsigned int)cb, 4);
        {
            int rem = run;
            while (rem >= 31) {
                bw_bits(bw, 31, 5);
                rem -= 31;
            }
            bw_bits(bw, (unsigned int)rem, 5);
        }
        sfb += run;
    }
    /* scalefactors */
    prev_sf = first_sf;
    for (sfb = 0; sfb < ch->max_sfb; sfb++) {
        int delta;
        if (!ch->cb[sfb])
            continue;
        delta = enc_clampi(ch->sf[sfb] - prev_sf, -60, 60);
        ch->sf[sfb] = prev_sf + delta;
        bw_bits(bw, aac_sf_code[delta + 60],
                aac_sf_bits[delta + 60]);
        prev_sf = ch->sf[sfb];
    }
    bw_bit(bw, 0);                  /* pulse */
    bw_bit(bw, 0);                  /* tns */
    bw_bit(bw, 0);                  /* gain control */
    /* spectral data */
    for (sfb = 0; sfb < ch->max_sfb; sfb++) {
        int cb = ch->cb[sfb];
        int start = swb[sfb], end = swb[sfb + 1];
        if (!cb)
            continue;
        if (cb <= 4) {
            for (k = start; k < end; k += 4) {
                int idx, i;
                if (cb <= 2)
                    idx = ((ch->q[k] + 1) * 27 +
                           (ch->q[k + 1] + 1) * 9 +
                           (ch->q[k + 2] + 1) * 3 +
                           (ch->q[k + 3] + 1));
                else
                    idx = (enc_abs(ch->q[k]) * 27 +
                           enc_abs(ch->q[k + 1]) * 9 +
                           enc_abs(ch->q[k + 2]) * 3 +
                           enc_abs(ch->q[k + 3]));
                bw_bits(bw, aac_spec_code[cb - 1][idx],
                        aac_spec_bits[cb - 1][idx]);
                if (cb >= 3)
                    for (i = 0; i < 4; i++)
                        if (ch->q[k + i])
                            bw_bit(bw, ch->q[k + i] < 0);
            }
        } else {
            int base = cb <= 6 ? 9 : cb <= 8 ? 8 :
                       cb <= 10 ? 13 : 17;
            for (k = start; k < end; k += 2) {
                int idx, i;
                if (cb <= 6) {
                    idx = (ch->q[k] + 4) * 9 +
                          (ch->q[k + 1] + 4);
                    bw_bits(bw, aac_spec_code[cb - 1][idx],
                            aac_spec_bits[cb - 1][idx]);
                } else {
                    int a = enc_abs(ch->q[k]);
                    int bb = enc_abs(ch->q[k + 1]);
                    if (a > 16) a = 16;
                    if (bb > 16) bb = 16;
                    idx = a * base + bb;
                    bw_bits(bw, aac_spec_code[cb - 1][idx],
                            aac_spec_bits[cb - 1][idx]);
                    for (i = 0; i < 2; i++)
                        if (ch->q[k + i])
                            bw_bit(bw, ch->q[k + i] < 0);
                    if (cb == 11) {
                        for (i = 0; i < 2; i++) {
                            int v = enc_abs(ch->q[k + i]);
                            if (v >= 16) {
                                int n = 0, j;
                                while ((1 << (n + 1)) <= v)
                                    n++;
                                for (j = 0; j < n - 4; j++)
                                    bw_bit(bw, 1);
                                bw_bit(bw, 0);
                                bw_bits(bw,
                                        (unsigned int)
                                            (v - (1 << n)),
                                        n);
                            }
                        }
                    }
                }
            }
        }
    }
}
static int enc_aac_frame(struct enc_audio *e,
                         const short *pcm, int frames,
                         unsigned char *out, int cap,
                         int *out_len, unsigned char *desc,
                         int *desc_len)
{
    int rate_idx = enc_aac_rate_index(e->rate);
    struct enc_aac_chan chans[2];
    int c, i, attempt, max_sfb;
    int budget_bits;
    unsigned char *tmp;
    int best_len = -1;
    (void)frames;
    *desc_len = 0;
    if (rate_idx < 0)
        return -1;
    /* bandwidth cap ~20 kHz */
    {
        int kmax = (int)(20000.0 * 2048 / e->rate);
        const unsigned short *swb = aac_swb_long[rate_idx];
        max_sfb = aac_num_swb_long[rate_idx];
        for (i = 0; i < max_sfb; i++)
            if (swb[i] >= kmax) {
                max_sfb = i;
                break;
            }
        if (max_sfb < 1)
            max_sfb = 1;
    }
    for (c = 0; c < e->channels; c++) {
        float s[2048];
        for (i = 0; i < 1024; i++)
            s[i] = e->prev[c][i];
        for (i = 0; i < 1024; i++)
            s[1024 + i] = pcm[i * e->channels + c];
        enc_aac_mdct(s, chans[c].spec);
        chans[c].max_sfb = max_sfb;
        for (i = 0; i < 1024; i++)
            e->prev[c][i] = pcm[i * e->channels + c];
    }
    budget_bits = (int)((long)e->bitrate * 1024 / e->rate);
    tmp = malloc(8192);
    if (!tmp)
        return -1;
    for (attempt = 0; attempt < 8; attempt++) {
        struct enc_bw bw;
        int sf_offset = attempt == 0 ? 0 :
                        attempt <= 4 ? attempt * 3 :
                        -(attempt - 4) * 3;
        int qmax = enc_clampi(
            e->bitrate / e->channels / 4000, 4, 64);
        bw_init(&bw, tmp, 8192);
        for (c = 0; c < e->channels; c++)
            enc_aac_quantize(&chans[c], rate_idx,
                             sf_offset, qmax);
        if (e->channels == 1) {
            bw_bits(&bw, 0, 3);     /* SCE */
            bw_bits(&bw, 0, 4);     /* tag */
            enc_aac_write_ics(&bw, &chans[0], rate_idx, 0);
        } else {
            bw_bits(&bw, 1, 3);     /* CPE */
            bw_bits(&bw, 0, 4);     /* tag */
            bw_bit(&bw, 1);         /* common_window */
            bw_bit(&bw, 0);
            bw_bits(&bw, 0, 2);
            bw_bit(&bw, 0);
            bw_bits(&bw, (unsigned int)max_sfb, 6);
            bw_bit(&bw, 0);
            bw_bits(&bw, 0, 2);     /* ms_mask = 0 */
            enc_aac_write_ics(&bw, &chans[0], rate_idx, 1);
            enc_aac_write_ics(&bw, &chans[1], rate_idx, 1);
        }
        bw_bits(&bw, 7, 3);         /* END */
        bw_align_zero(&bw);
        if (bw.over)
            continue;
        if (best_len < 0 ||
            (bw.nbits <= budget_bits &&
             bw.nbits > best_len) ||
            (best_len > budget_bits &&
             bw.nbits < best_len)) {
            if (bw_bytes(&bw) <= cap) {
                memcpy(out, tmp, bw_bytes(&bw));
                best_len = bw.nbits;
                *out_len = bw_bytes(&bw);
            }
        }
        if (bw.nbits <= budget_bits &&
            bw.nbits >= budget_bits * 3 / 4)
            break;
        if (attempt == 0 && bw.nbits < budget_bits * 3 / 4)
            attempt = 4;    /* next: finer offsets */
        else if (attempt >= 1 && attempt <= 4 &&
                 bw.nbits <= budget_bits)
            break;
    }
    free(tmp);
    if (best_len < 0)
        return -1;
    if (!e->started) {
        struct enc_bw bw;
        bw_init(&bw, desc, 8);
        bw_bits(&bw, 2, 5);         /* AAC-LC */
        bw_bits(&bw, (unsigned int)rate_idx, 4);
        bw_bits(&bw, (unsigned int)e->channels, 4);
        bw_bit(&bw, 0);             /* frameLengthFlag */
        bw_bit(&bw, 0);             /* dependsOnCoreCoder */
        bw_bit(&bw, 0);             /* extensionFlag */
        bw_align_zero(&bw);
        *desc_len = bw_bytes(&bw);
    }
    e->started = 1;
    return 0;
}
/* ---- Opus CELT-only encoder (mono 48 kHz 20 ms) ---- */
/* Inverse of opus_celt.c at LM=3, start=0, end=21, C=1,
   transient=0, intra=1 every frame, spread=2, trim=5,
   no postfilter, no dynalloc boost.  The analysis MDCT
   segment is the frame plus 120 samples of lookahead
   (the exact inverse of the decoder synthesis window),
   so output lags input by one frame. */

#define EC_BOT (1u << 23)
#define EC_TOP (1u << 31)

struct enc_ec {
    unsigned char *buf;
    int storage;
    unsigned low, rng;
    int offs, end_offs;
    unsigned end_window;
    int nend_bits;
    int nbits_total;
};

static int enc_ilog(unsigned v)
{
    int l = 0;
    while (v) { l++; v >>= 1; }
    return l;
}
static int enc_ec_tell(struct enc_ec *ec)
{
    return ec->nbits_total - enc_ilog(ec->rng);
}
static int enc_ec_tell_frac(struct enc_ec *ec)
{
    static const unsigned short correction[8] = {
        35733, 38967, 42495, 46340, 50535, 55109, 60097, 65535
    };
    unsigned r = ec->rng;
    int l = enc_ilog(r), b;
    r >>= (l - 16);
    b = (int)(r >> 12) - 8;
    b += (r > correction[b]) ? 1 : 0;
    l = (l << 3) + b;
    return (ec->nbits_total << 3) - l;
}
static void enc_ec_carry(struct enc_ec *ec)
{
    int i = ec->offs - 1;
    while (i >= 0 && ec->buf[i] == 255) {
        ec->buf[i] = 0;
        i--;
    }
    if (i >= 0)
        ec->buf[i]++;
}
static void enc_ec_add(struct enc_ec *ec, unsigned v)
{
    ec->low += v;
    if (ec->low >= EC_TOP) {
        ec->low -= EC_TOP;
        enc_ec_carry(ec);
    }
}
static void enc_ec_normalize(struct enc_ec *ec)
{
    while (ec->rng <= EC_BOT) {
        if (ec->offs < ec->storage)
            ec->buf[ec->offs] = (unsigned char)(ec->low >> 23);
        ec->offs++;
        ec->low = (ec->low << 8) & (EC_TOP - 1);
        ec->rng <<= 8;
        ec->nbits_total += 8;
    }
}
static void enc_ec_encode(struct enc_ec *ec, unsigned fl,
                          unsigned fh, unsigned ft)
{
    unsigned r = ec->rng / ft;
    if (fl > 0) {
        enc_ec_add(ec, ec->rng - r * (ft - fl));
        ec->rng = r * (fh - fl);
    } else {
        ec->rng -= r * (ft - fh);
    }
    enc_ec_normalize(ec);
}
static void enc_ec_bit_logp(struct enc_ec *ec, int bit,
                            int logp)
{
    unsigned r = ec->rng >> logp;
    if (bit) {
        enc_ec_add(ec, ec->rng - r);
        ec->rng = r;
    } else {
        ec->rng -= r;
    }
    enc_ec_normalize(ec);
}
static void enc_ec_icdf(struct enc_ec *ec, int s,
                        const unsigned char *icdf, int ftb)
{
    unsigned r = ec->rng >> ftb;
    if (s > 0) {
        enc_ec_add(ec, ec->rng - r * icdf[s - 1]);
        ec->rng = r * (unsigned)(icdf[s - 1] - icdf[s]);
    } else {
        ec->rng -= r * icdf[0];
    }
    enc_ec_normalize(ec);
}
static void enc_ec_bits(struct enc_ec *ec, unsigned val,
                        int nb)
{
    if (nb <= 0)
        return;
    ec->end_window |= (val & ((1u << nb) - 1)) << ec->nend_bits;
    ec->nend_bits += nb;
    while (ec->nend_bits >= 8) {
        ec->end_offs++;
        if (ec->storage - ec->end_offs >= 0)
            ec->buf[ec->storage - ec->end_offs] =
                (unsigned char)ec->end_window;
        ec->end_window >>= 8;
        ec->nend_bits -= 8;
    }
    ec->nbits_total += nb;
}
static void enc_ec_uint(struct enc_ec *ec, unsigned val,
                        unsigned ft)
{
    int ftb = enc_ilog(ft - 1);
    if (ftb > 8) {
        unsigned t;
        ftb -= 8;
        t = ((ft - 1) >> ftb) + 1;
        enc_ec_encode(ec, val >> ftb, (val >> ftb) + 1, t);
        enc_ec_bits(ec, val & ((1u << ftb) - 1), ftb);
    } else {
        enc_ec_encode(ec, val, val + 1, ft);
    }
}
static void enc_ec_done(struct enc_ec *ec)
{
    unsigned end = ec->low + ec->rng / 2;
    int i;
    if (end >= EC_TOP) {
        end -= EC_TOP;
        enc_ec_carry(ec);
    }
    for (i = 0; i < 5; i++) {
        if (ec->offs < ec->storage)
            ec->buf[ec->offs] = (unsigned char)(end >> 23);
        ec->offs++;
        end = (end << 8) & (EC_TOP - 1);
    }
    if (ec->nend_bits > 0) {
        ec->end_offs++;
        if (ec->storage - ec->end_offs >= 0)
            ec->buf[ec->storage - ec->end_offs] =
                (unsigned char)ec->end_window;
    }
}

/* Laplace energy symbol, inverse of laplace_decode. */
static void enc_laplace(struct enc_ec *ec, int qi,
                        unsigned fs0, int decay)
{
    unsigned fl, fs;
    int v = qi < 0 ? -qi : qi;
    if (v == 0) {
        enc_ec_encode(ec, 0, fs0, 32768);
        return;
    }
    fl = fs0;
    fs = ((32768u - 32u - fs0) * (unsigned)(16384 - decay)
          >> 15) + 1;
    {
        int val = 1;
        while (val < v && fs > 1) {
            fs *= 2;
            fl += fs;
            fs = ((fs - 2) * (unsigned)decay >> 15) + 1;
            val++;
        }
        if (fs <= 1 && val < v) {
            fl += 2u * (unsigned)(v - val);
            fs = 1;
        }
    }
    if (qi < 0)
        enc_ec_encode(ec, fl,
                      fl + fs > 32768 ? 32768 : fl + fs,
                      32768);
    else
        enc_ec_encode(ec, fl + fs,
                      fl + 2 * fs > 32768 ? 32768
                                          : fl + 2 * fs,
                      32768);
}

static int enc_get_pulses(int i)
{
    return i < 8 ? i : (8 + (i & 7)) << ((i >> 3) - 1);
}
static const unsigned char *enc_cache_entry(int band, int LM)
{
    int idx;
    if (LM < -1 || LM > 3)
        return 0;
    idx = celt_cache_idx[LM + 1][band];
    return idx < 0 ? 0 : celt_cache_bits + idx;
}
static int enc_bits2pulses(int band, int LM, int bits)
{
    const unsigned char *cache = enc_cache_entry(band, LM);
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
    if (bits - (lo == 0 ? -1 : (int)cache[lo]) <=
        (int)cache[hi] - bits)
        return lo;
    return hi;
}
static int enc_pulses2bits(int band, int LM, int pulses)
{
    const unsigned char *cache = enc_cache_entry(band, LM);
    if (!cache || pulses == 0)
        return 0;
    return cache[pulses] + 1;
}
static int enc_cos_q15(int x)
{
    int x2 = (4096 + x * x) >> 13;
    x2 = (32767 - x2) + ((16384 + x2 * (-7651 +
          ((16384 + x2 * (8277 +
          ((16384 + (-626) * x2) >> 15))) >> 15))) >> 15);
    return 1 + x2;
}
static int enc_log2tan_q11(int isin, int icos)
{
    int lc = enc_ilog((unsigned)icos);
    int ls = enc_ilog((unsigned)isin);
    icos <<= 15 - lc;
    isin <<= 15 - ls;
    return (ls - lc) * 2048
        + ((16384 + isin * (((16384 + isin * (-2597)) >> 15)
                            + 7932)) >> 15)
        - ((16384 + icos * (((16384 + icos * (-2597)) >> 15)
                            + 7932)) >> 15);
}
static int enc_theta_resolution(int N, int b, int offset,
                                int pulse_cap)
{
    int n2 = 2 * N - 1, qb, qn;
    qb = (b + n2 * offset) / n2;
    qb = enc_clampi(qb, -1000000, b - pulse_cap - 32);
    qb = enc_clampi(qb, -1000000, 64);
    if (qb < 4) {
        qn = 1;
    } else {
        qn = celt_exp2_tab8[qb & 7] >> (14 - (qb >> 3));
        qn = (qn + 1) >> 1 << 1;
    }
    return qn;
}

/* Allocation, mirroring compute_allocation/alloc_interp
   at C=1, LM=3, trim=5, offsets all zero.  The skipped-
   band signalling writes 1 (keep coding) at the first
   opportunity the decoder offers. */
struct enc_alloc_out { int coded_bands, balance; };

static void enc_alloc_interp(const int *bits1,
                             const int *bits2,
                             const int *thresh,
                             const int *cap, int total,
                             int skip_rsv, int *pulses,
                             int *ebits, int *fine_priority,
                             struct enc_ec *ec,
                             struct enc_alloc_out *out)
{
    const int LM = 3, start = 0, g_end = 21;
    int lo = 0, hi = 64, i, j, psum, done, coded;
    int alloc_floor = 1 << 3;
    int left, percoeff, balance;

    for (i = 0; i < 6; i++) {
        int mid = (lo + hi) >> 1;
        psum = 0;
        done = 0;
        for (j = g_end; j-- > start;) {
            int tmp = bits1[j] + (mid * bits2[j] >> 6);
            if (tmp >= thresh[j] || done) {
                done = 1;
                psum += tmp < cap[j] ? tmp : cap[j];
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
        tmp = tmp < cap[j] ? tmp : cap[j];
        pulses[j] = tmp;
        psum += tmp;
    }
    for (coded = g_end;; coded--) {
        int band_width, band_bits, rem;
        j = coded - 1;
        if (j <= start) {
            total += skip_rsv;
            break;
        }
        left = total - psum;
        percoeff = left / (celt_ebands[coded] -
                           celt_ebands[start]);
        left -= (celt_ebands[coded] - celt_ebands[start]) *
                percoeff;
        rem = left - (celt_ebands[j] - celt_ebands[start]);
        if (rem < 0)
            rem = 0;
        band_width = celt_ebands[coded] - celt_ebands[j];
        band_bits = pulses[j] + percoeff * band_width + rem;
        if (band_bits >= (thresh[j] > alloc_floor + 8
                              ? thresh[j]
                              : alloc_floor + 8)) {
            enc_ec_bit_logp(ec, 1, 1);
            break;
        }
        psum -= pulses[j];
        if (band_bits >= alloc_floor) {
            psum += alloc_floor;
            pulses[j] = alloc_floor;
        } else {
            pulses[j] = 0;
        }
    }
    out->coded_bands = coded;
    left = total - psum;
    percoeff = left / (celt_ebands[coded] -
                       celt_ebands[start]);
    left -= (celt_ebands[coded] - celt_ebands[start]) *
            percoeff;
    for (j = start; j < coded; j++)
        pulses[j] += percoeff * (celt_ebands[j + 1] -
                                 celt_ebands[j]);
    for (j = start; j < coded; j++) {
        int w = celt_ebands[j + 1] - celt_ebands[j];
        int tmp = left < w ? left : w;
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
            excess = bit - cap[j] > 0 ? bit - cap[j] : 0;
            pulses[j] = bit - excess;
            den = N;
            nclogn = den * (celt_logn[j] + (LM << 3));
            offset = (nclogn >> 1) - den * 21;
            if (N == 2)
                offset += den << 3 >> 2;
            if (pulses[j] + offset < den * 2 << 3)
                offset += nclogn >> 2;
            else if (pulses[j] + offset < den * 3 << 3)
                offset += nclogn >> 3;
            ebits[j] = pulses[j] + offset + (den << 2);
            if (ebits[j] < 0)
                ebits[j] = 0;
            ebits[j] = (ebits[j] / den) >> 3;
            if (ebits[j] > (pulses[j] >> 3))
                ebits[j] = pulses[j] >> 3;
            if (ebits[j] > 8)
                ebits[j] = 8;
            fine_priority[j] =
                ebits[j] * (den << 3) >= pulses[j] + offset;
            pulses[j] -= ebits[j] << 3;
        } else {
            excess = bit - 8 > 0 ? bit - 8 : 0;
            pulses[j] = bit - excess;
            ebits[j] = 0;
            fine_priority[j] = 1;
        }
        if (excess > 0) {
            int extra_fine = excess >> 3;
            int extra_bits;
            if (extra_fine > 8 - ebits[j])
                extra_fine = 8 - ebits[j];
            ebits[j] += extra_fine;
            extra_bits = extra_fine << 3;
            fine_priority[j] = extra_bits >= excess - balance;
            excess -= extra_bits;
        }
        balance = excess;
    }
    out->balance = balance;
    for (; j < g_end; j++) {
        ebits[j] = pulses[j] >> 3;
        pulses[j] = 0;
        fine_priority[j] = ebits[j] < 1;
    }
}

static void enc_compute_allocation(const int *cap, int total,
                                   int *pulses, int *ebits,
                                   int *fine_priority,
                                   struct enc_ec *ec,
                                   struct enc_alloc_out *out)
{
    const int LM = 3, start = 0, g_end = 21, trim = 5;
    int bits1[21], bits2[21], thresh[21], trim_off[21];
    int lo, hi, j, skip_rsv;

    if (total < 0)
        total = 0;
    skip_rsv = total >= 8 ? 8 : 0;
    total -= skip_rsv;
    for (j = start; j < g_end; j++) {
        int n = celt_ebands[j + 1] - celt_ebands[j];
        thresh[j] = (3 * n << LM << 3) >> 4;
        if (thresh[j] < 8)
            thresh[j] = 8;
        trim_off[j] = n * (trim - 5 - LM) * (g_end - j - 1) *
                      (1 << (LM + 3)) >> 6;
        if (n << LM == 1)
            trim_off[j] -= 8;
    }
    lo = 1;
    hi = 10;
    do {
        int done = 0, psum = 0, mid = (lo + hi) >> 1;
        for (j = g_end; j-- > start;) {
            int n = celt_ebands[j + 1] - celt_ebands[j];
            int bitsj = n * celt_alloc_vec[mid][j] << LM >> 2;
            if (bitsj > 0) {
                bitsj += trim_off[j];
                if (bitsj < 0)
                    bitsj = 0;
            }
            if (bitsj >= thresh[j] || done) {
                done = 1;
                psum += bitsj < cap[j] ? bitsj : cap[j];
            } else if (bitsj >= 8) {
                psum += 8;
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
        int b1 = n * celt_alloc_vec[lo][j] << LM >> 2;
        int b2 = hi >= 11 ? cap[j]
                          : n * celt_alloc_vec[hi][j] << LM >> 2;
        if (b1 > 0) {
            b1 += trim_off[j];
            if (b1 < 0)
                b1 = 0;
        }
        if (b2 > 0) {
            b2 += trim_off[j];
            if (b2 < 0)
                b2 = 0;
        }
        bits1[j] = b1;
        bits2[j] = b2 - b1 > 0 ? b2 - b1 : 0;
    }
    enc_alloc_interp(bits1, bits2, thresh, cap, total,
                     skip_rsv, pulses, ebits, fine_priority,
                     ec, out);
}

/* Band shape encoding. */
struct enc_job {
    struct enc_ec *ec;
    int band;
    int remaining;
    unsigned seed;
};

static void enc_rotate_pairs(float *x, int len, int stride,
                             float c, float s)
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
static void enc_rotate_pairs_inv(float *x, int len,
                                 int stride, float c,
                                 float s)
{
    int i;
    for (i = 0; i <= len - 2 * stride - 1; i++) {
        float x1 = x[i], x2 = x[i + stride];
        x[i] = c * x1 + s * x2;
        x[i + stride] = -s * x1 + c * x2;
    }
    for (i = len - stride - 1; i >= 0; i--) {
        float x1 = x[i], x2 = x[i + stride];
        x[i] = c * x1 + s * x2;
        x[i + stride] = -s * x1 + c * x2;
    }
}
static void enc_renormalise(float *x, int N, float gain)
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

/* PVQ index for pulse vector iy (sum |iy| = K), inverse
   of pvq_decode's walk. */
static unsigned enc_pvq_index(const int *iy, int N, int K,
                              unsigned *v_out)
{
    /* U rows for n=1..N kept implicitly: build U(N,*)
       then step down storing each row's needed values
       in a small stack table (N <= 176, K <= ~140). */
    static unsigned urows[177][145];
    int n, j, t;
    unsigned idx = 0;
    int k;
    for (t = 0; t <= K + 1; t++)
        urows[1][t] = t == 0 ? 0 : 1;
    for (n = 2; n <= N; n++) {
        urows[n][0] = 0;
        for (t = 1; t <= K + 1; t++)
            urows[n][t] = urows[n - 1][t] + urows[n][t - 1] +
                          urows[n - 1][t - 1];
    }
    *v_out = urows[N][K] + urows[N][K + 1];
    k = 0;                      /* suffix pulse sum */
    for (j = N - 1; j >= 0; j--) {
        int a = iy[j] < 0 ? -iy[j] : iy[j];
        int kj = k + a;
        unsigned add = urows[N - j][k];
        if (iy[j] < 0)
            add += urows[N - j][kj + 1];
        idx += add;
        k = kj;
    }
    return idx;
}

static int enc_partition(struct enc_job *job,
                         const float *target, float *recon,
                         int N, int b, float *lowband,
                         int LM, float gain, int fill)
{
    const unsigned char *cache = enc_cache_entry(job->band, LM);
    if (LM != -1 && cache && b > cache[cache[0]] + 12 &&
        N > 2) {
        int pulse_cap = celt_logn[job->band] + LM * 8;
        int offset = (pulse_cap >> 1) - 4;
        int qn, itheta_q = 0, itheta, imid, iside, delta;
        int mbits, sbits, rebalance, tell, qalloc;
        float mid, side, em = 0, es = 0;
        float tmid[176], tside[176];
        int cm, i, half;
        fill = (fill & 1) | (fill << 1);
        half = N >> 1;
        qn = enc_theta_resolution(half, b, offset, pulse_cap);
        tell = enc_ec_tell_frac(job->ec);
        if (qn != 1) {
            double ang;
            for (i = 0; i < half; i++) {
                em += target[i] * target[i];
                es += target[half + i] * target[half + i];
            }
            if (em + es > 0) {
                ang = atan2(sqrt((double)es),
                            sqrt((double)em));
                itheta_q = (int)(ang / 1.5707963267948966 *
                                 qn + 0.5);
            }
            if (itheta_q < 0)
                itheta_q = 0;
            if (itheta_q > qn)
                itheta_q = qn;
            {
                int ft = ((qn >> 1) + 1) * ((qn >> 1) + 1);
                int fl, fs;
                if (itheta_q <= qn >> 1) {
                    fs = itheta_q + 1;
                    fl = itheta_q * (itheta_q + 1) >> 1;
                } else {
                    fs = qn + 1 - itheta_q;
                    fl = ft - ((qn + 1 - itheta_q) *
                               (qn + 2 - itheta_q) >> 1);
                }
                enc_ec_encode(job->ec, (unsigned)fl,
                              (unsigned)(fl + fs),
                              (unsigned)ft);
            }
            itheta = itheta_q * 16384 / qn;
        } else {
            itheta = 0;
        }
        qalloc = enc_ec_tell_frac(job->ec) - tell;
        b -= qalloc;
        if (itheta == 0) {
            imid = 32767;
            iside = 0;
            fill &= 1;
            delta = -16384;
        } else if (itheta == 16384) {
            imid = 0;
            iside = 32767;
            fill &= 2;
            delta = 16384;
        } else {
            imid = enc_cos_q15(itheta);
            iside = enc_cos_q15(16384 - itheta);
            delta = (16384 + ((half - 1) << 7) *
                     enc_log2tan_q11(iside, imid)) >> 15;
        }
        mid = imid * (1.0f / 32768.0f);
        side = iside * (1.0f / 32768.0f);
        mbits = (b - delta) / 2;
        if (mbits < 0)
            mbits = 0;
        if (mbits > b)
            mbits = b;
        sbits = b - mbits;
        job->remaining -= qalloc;
        /* Normalised sub-targets. */
        {
            float nm = 0, ns = 0;
            for (i = 0; i < half; i++) {
                nm += target[i] * target[i];
                ns += target[half + i] * target[half + i];
            }
            nm = (float)sqrt((double)nm);
            ns = (float)sqrt((double)ns);
            for (i = 0; i < half; i++) {
                tmid[i] = nm > 0 ? target[i] / nm : 0;
                tside[i] = ns > 0 ? target[half + i] / ns : 0;
            }
        }
        rebalance = job->remaining;
        if (mbits >= sbits) {
            cm = enc_partition(job, tmid, recon, half, mbits,
                               lowband, LM - 1, gain * mid,
                               fill);
            rebalance = mbits - (rebalance - job->remaining);
            if (rebalance > 24 && itheta != 0)
                sbits += rebalance - 24;
            cm |= enc_partition(job, tside, recon + half,
                                half, sbits,
                                lowband ? lowband + half : 0,
                                LM - 1, gain * side,
                                fill >> 1) << 0;
        } else {
            cm = enc_partition(job, tside, recon + half,
                               half, sbits,
                               lowband ? lowband + half : 0,
                               LM - 1, gain * side,
                               fill >> 1);
            rebalance = sbits - (rebalance - job->remaining);
            if (rebalance > 24 && itheta != 16384)
                mbits += rebalance - 24;
            cm |= enc_partition(job, tmid, recon, half,
                                mbits, lowband, LM - 1,
                                gain * mid, fill);
        }
        return cm & 1;
    }
    {
        int q = enc_bits2pulses(job->band, LM, b);
        int curr_bits = enc_pulses2bits(job->band, LM, q);
        int j;
        job->remaining -= curr_bits;
        while (job->remaining < 0 && q > 0) {
            job->remaining += curr_bits;
            q--;
            curr_bits = enc_pulses2bits(job->band, LM, q);
            job->remaining -= curr_bits;
        }
        if (q != 0) {
            int K = enc_get_pulses(q);
            float x[176];
            int iy[176];
            int yy = 0;
            double dot = 0;
            unsigned v, idx;
            for (j = 0; j < N; j++) {
                x[j] = gain > 0 ? target[j] / gain : 0;
                iy[j] = 0;
            }
            if (gain == 0)
                x[0] = 1.0f;
            if (2 * K < N) {
                float gr = (float)N / (float)(N + 10 * K);
                float theta = 0.5f * gr * gr;
                float s = (float)sin(1.5707963267948966 *
                                     (double)theta);
                float c = (float)sqrt(1.0 - (double)s * s);
                int stride2 = 0;
                if (N >= 8) {
                    stride2 = 1;
                    while (stride2 * stride2 + stride2 < N)
                        stride2++;
                }
                enc_rotate_pairs_inv(x, N, 1, c, s);
                if (stride2)
                    enc_rotate_pairs_inv(x, N, stride2, s, c);
            }
            /* Greedy pulse allocation. */
            for (j = 0; j < K; j++) {
                int best = 0, bsign = 1, t;
                double bestv = -1e30;
                for (t = 0; t < N; t++) {
                    int sgn = x[t] >= 0 ? 1 : -1;
                    double nd = dot + sgn * x[t];
                    double ny = yy + 2 * sgn * iy[t] + 1;
                    double val = nd / sqrt(ny);
                    if (val > bestv) {
                        bestv = val;
                        best = t;
                        bsign = sgn;
                    }
                }
                iy[best] += bsign;
                dot += bsign * x[best];
                yy += 2 * bsign * (iy[best] - bsign) + 1;
            }
            idx = enc_pvq_index(iy, N, K, &v);
            enc_ec_uint(job->ec, idx, v);
            {
                float g = gain / (float)sqrt((double)yy);
                for (j = 0; j < N; j++)
                    recon[j] = g * (float)iy[j];
            }
            if (2 * K < N) {
                float gr = (float)N / (float)(N + 10 * K);
                float theta = 0.5f * gr * gr;
                float s = (float)sin(1.5707963267948966 *
                                     (double)theta);
                float c = (float)sqrt(1.0 - (double)s * s);
                int stride2 = 0;
                if (N >= 8) {
                    stride2 = 1;
                    while (stride2 * stride2 + stride2 < N)
                        stride2++;
                }
                if (stride2)
                    enc_rotate_pairs(recon, N, stride2, s, c);
                enc_rotate_pairs(recon, N, 1, c, s);
            }
            return 1;
        }
        fill &= 1;
        if (!fill) {
            memset(recon, 0, (unsigned long)N * sizeof(float));
            return 0;
        }
        if (!lowband) {
            for (j = 0; j < N; j++) {
                job->seed = 1664525u * job->seed + 1013904223u;
                recon[j] = (float)((int)job->seed >> 20);
            }
            enc_renormalise(recon, N, gain);
            return 1;
        }
        for (j = 0; j < N; j++) {
            float tmp;
            job->seed = 1664525u * job->seed + 1013904223u;
            tmp = (job->seed & 0x8000) ? (1.0f / 256.0f)
                                       : -(1.0f / 256.0f);
            recon[j] = lowband[j] + tmp;
        }
        enc_renormalise(recon, N, gain);
        return fill;
    }
}

/* Encode one CELT packet (without TOC) from the
   preemphasised 1080-sample segment into out[0..len). */
static int enc_celt_packet(struct enc_audio *e,
                           const float *seg,
                           unsigned char *out, int len)
{
    static float spec[960];
    static float recon[960];
    static float norm[640];
    float band_e[21], target_e[21];
    int pulses[21], ebits[21], fine_priority[21];
    int cap[21], tf_res[21];
    unsigned char collapse[21];
    struct enc_ec ec;
    struct enc_alloc_out alloc;
    int total_bits = len * 8;
    int tell, i, k;
    float prev_e = 0;

    /* Analysis MDCT. */
    {
        static float costab[3840];
        static int cos_ready;
        float wa[1080];
        if (!cos_ready) {
            for (i = 0; i < 3840; i++)
                costab[i] = (float)cos(3.141592653589793 *
                                       i / 3840.0);
            cos_ready = 1;
        }
        for (i = 0; i < 120; i++)
            wa[i] = celt_window[i] * seg[i];
        for (i = 120; i < 960; i++)
            wa[i] = seg[i];
        for (i = 960; i < 1080; i++)
            wa[i] = celt_window[1079 - i] * seg[i];
        for (k = 0; k < 960; k++) {
            double acc = 0;
            int base = (2 * k + 1);
            for (i = 0; i < 1080; i++) {
                int idx = (2 * i + 1801) * base;
                idx %= 7680;
                if (idx < 0)
                    idx += 7680;
                acc += wa[i] * (idx < 3840
                                    ? costab[idx]
                                    : -costab[idx - 3840]);
            }
            spec[k] = (float)(acc / 480.0);
        }
    }
    /* Band energies + normalised shape. */
    for (i = 0; i < 21; i++) {
        int lo = celt_ebands[i] << 3;
        int hi = celt_ebands[i + 1] << 3;
        double e2 = 0;
        float nrm;
        for (k = lo; k < hi; k++)
            e2 += (double)spec[k] * spec[k];
        nrm = (float)sqrt(e2);
        if (nrm > 0) {
            target_e[i] = (float)(log((double)nrm) /
                                  0.6931471805599453) -
                          celt_emeans[i];
            for (k = lo; k < hi; k++)
                spec[k] /= nrm;
        } else {
            target_e[i] = -20.0f;
        }
        if (target_e[i] < -20.0f)
            target_e[i] = -20.0f;
        if (target_e[i] > 24.0f)
            target_e[i] = 24.0f;
    }

    memset(out, 0, (unsigned long)len);
    memset(&ec, 0, sizeof ec);
    ec.buf = out;
    ec.storage = len;
    ec.rng = EC_TOP;
    ec.nbits_total = 33;

    enc_ec_bit_logp(&ec, 0, 15);          /* silence */
    tell = enc_ec_tell(&ec);
    if (tell + 16 <= total_bits)
        enc_ec_bit_logp(&ec, 0, 1);       /* postfilter */
    tell = enc_ec_tell(&ec);
    if (tell + 3 <= total_bits)
        enc_ec_bit_logp(&ec, 0, 3);       /* transient */
    /* decoder only refreshes tell when transient=1 */
    if (tell + 3 <= total_bits)
        enc_ec_bit_logp(&ec, 1, 3);       /* intra */

    /* Coarse energy (intra: coef 0). */
    for (i = 0; i < 21; i++) {
        int left = total_bits - enc_ec_tell(&ec);
        int qi = (int)floor((double)(target_e[i] - prev_e) +
                            0.5);
        if (left >= 15) {
            const unsigned char *m = celt_eprob[3][1][i];
            enc_laplace(&ec, qi, (unsigned)m[0] << 7,
                        (int)m[1] << 6);
        } else if (left >= 2) {
            int s;
            qi = qi > 1 ? 1 : qi < -1 ? -1 : qi;
            s = qi == 0 ? 0 : qi > 0 ? 3 : 1;
            enc_ec_icdf(&ec, s, celt_small_e_icdf, 2);
        } else if (left >= 1) {
            qi = qi < 0 ? -1 : 0;
            enc_ec_bit_logp(&ec, -qi, 1);
        } else {
            qi = -1;
        }
        band_e[i] = prev_e + (float)qi;
        prev_e += (float)qi * (1.0f - CELT_BETA_INTRA);
    }

    /* TF flags: all zero. */
    {
        int logp = 4, ttell = enc_ec_tell(&ec);
        int reserved = ttell + logp + 1 <= total_bits;
        int budget = total_bits - reserved;
        for (i = 0; i < 21; i++) {
            if (ttell + logp <= budget) {
                enc_ec_bit_logp(&ec, 0, logp);
                ttell = enc_ec_tell(&ec);
            }
            tf_res[i] = 0;
            logp = 5;
        }
        if (reserved &&
            celt_tf_table[3][0] != celt_tf_table[3][2])
            enc_ec_bit_logp(&ec, 0, 1);
        for (i = 0; i < 21; i++)
            tf_res[i] = celt_tf_table[3][tf_res[i]];
    }

    tell = enc_ec_tell(&ec);
    if (tell + 4 <= total_bits)
        enc_ec_icdf(&ec, 2, celt_spread_icdf, 5);

    for (i = 0; i < 21; i++) {
        int n = (celt_ebands[i + 1] - celt_ebands[i]) << 3;
        cap[i] = (celt_cache_caps[3][0][i] + 64) * n >> 2;
    }

    /* Dynalloc boosts: none. */
    {
        int total8 = total_bits << 3;
        int tell8 = enc_ec_tell_frac(&ec);
        int dynalloc_logp = 6;
        for (i = 0; i < 21; i++) {
            int width = (celt_ebands[i + 1] - celt_ebands[i])
                        << 3;
            int loop_logp = dynalloc_logp;
            if (tell8 + (loop_logp << 3) < total8) {
                enc_ec_bit_logp(&ec, 0, loop_logp);
                tell8 = enc_ec_tell_frac(&ec);
            }
            (void)width;
        }
        if (tell8 + (6 << 3) <= total8)
            enc_ec_icdf(&ec, 5, celt_trim_icdf, 7);
    }

    {
        int bits = (len * 8 << 3) - enc_ec_tell_frac(&ec) - 1;
        enc_compute_allocation(cap, bits, pulses, ebits,
                               fine_priority, &ec, &alloc);
    }

    /* Fine energy. */
    for (i = 0; i < 21; i++) {
        int fq = ebits[i];
        int q2;
        if (fq <= 0)
            continue;
        q2 = (int)floor(((double)target_e[i] - band_e[i] +
                         0.5) * (1 << fq));
        if (q2 < 0)
            q2 = 0;
        if (q2 > (1 << fq) - 1)
            q2 = (1 << fq) - 1;
        enc_ec_bits(&ec, (unsigned)q2, fq);
        band_e[i] += (q2 + 0.5f) *
                     (float)(1 << (14 - fq)) * (1.0f / 16384.0f) -
                     0.5f;
    }

    /* Band shapes (mirror decode_all_bands, mono). */
    {
        struct enc_job job;
        int balance = alloc.balance;
        int lowband_offset = 0, update_lowband = 1;
        int total_bits_frac = len * 64;
        job.ec = &ec;
        job.seed = e->seed;
        memset(norm, 0, sizeof norm);
        for (i = 0; i < 21; i++) {
            int ttell = enc_ec_tell_frac(&ec);
            int b, N, effective_lowband = -1;
            int last = i == 20;
            float *X = spec + (celt_ebands[i] << 3);
            float *R = recon + (celt_ebands[i] << 3);
            job.band = i;
            N = (celt_ebands[i + 1] - celt_ebands[i]) << 3;
            if (i != 0)
                balance -= ttell;
            job.remaining = total_bits_frac - ttell - 1;
            if (i <= alloc.coded_bands - 1) {
                int denom = 3 < alloc.coded_bands - i
                                ? 3 : alloc.coded_bands - i;
                int curr_balance = balance / denom;
                b = pulses[i] + curr_balance;
                if (b > job.remaining + 1)
                    b = job.remaining + 1;
                if (b > 16383)
                    b = 16383;
                if (b < 0)
                    b = 0;
            } else {
                b = 0;
            }
            if (((celt_ebands[i] << 3) - N >= 0 || i == 1) &&
                (update_lowband || lowband_offset == 0))
                lowband_offset = i;
            if (i == 1) {
                int n1 = (celt_ebands[1] - celt_ebands[0]) << 3;
                int n2 = (celt_ebands[2] - celt_ebands[1]) << 3;
                memcpy(&norm[n1], &norm[2 * n1 - n2],
                       (unsigned long)(n2 - n1) * sizeof(float));
            }
            if (lowband_offset != 0) {
                int fold_start, fold_end, fold_i;
                unsigned cm = 0;
                effective_lowband =
                    (celt_ebands[lowband_offset] << 3) - N;
                if (effective_lowband < 0)
                    effective_lowband = 0;
                fold_start = lowband_offset;
                while ((celt_ebands[--fold_start] << 3) >
                       effective_lowband)
                    ;
                fold_end = lowband_offset - 1;
                while (++fold_end < i &&
                       (celt_ebands[fold_end] << 3) <
                           effective_lowband + N)
                    ;
                for (fold_i = fold_start; fold_i < fold_end;
                     fold_i++)
                    cm |= collapse[fold_i];
                collapse[i] = (unsigned char)enc_partition(
                    &job, X, R, N, b,
                    effective_lowband != -1
                        ? norm + effective_lowband : 0,
                    3, 1.0f, (int)cm);
            } else {
                collapse[i] = (unsigned char)enc_partition(
                    &job, X, R, N, b, 0, 3, 1.0f, 1);
            }
            if (!last) {
                float n = (float)sqrt((double)N);
                float *lo = norm + (celt_ebands[i] << 3);
                int j;
                for (j = 0; j < N; j++)
                    lo[j] = n * R[j];
            }
            balance += pulses[i] + ttell;
            update_lowband = b > (N << 3);
        }
        e->seed = job.seed;
    }

    /* Finalise energy. */
    {
        int bits_left = len * 8 - enc_ec_tell(&ec);
        int prio;
        for (prio = 0; prio < 2; prio++) {
            for (i = 0; i < 21 && bits_left >= 1; i++) {
                int q2;
                if (ebits[i] >= 8 || fine_priority[i] != prio)
                    continue;
                q2 = target_e[i] > band_e[i] ? 1 : 0;
                enc_ec_bits(&ec, (unsigned)q2, 1);
                band_e[i] += (q2 - 0.5f) *
                             (float)(1 << (13 - ebits[i])) *
                             (1.0f / 16384.0f);
                bits_left--;
            }
        }
    }

    enc_ec_done(&ec);
    e->seed = ec.rng;
    return 0;
}

static int enc_opus_emit(struct enc_audio *e,
                         const short *next120,
                         unsigned char *out, int cap,
                         int *out_len, unsigned char *desc,
                         int *desc_len)
{
    float seg[1080];
    int i, plen;
    plen = e->bitrate / 400;
    if (plen < 40)
        plen = 40;
    if (plen > 400)
        plen = 400;
    if (cap < plen + 1)
        return -1;
    for (i = 0; i < 1080; i++) {
        float raw = i < 960 ? (float)e->opus_pend[i]
                            : (float)next120[i - 960];
        seg[i] = raw - CELT_PREEMPH * e->preemph;
        e->preemph = raw;
    }
    out[0] = 0xF8;              /* config 31, mono, code 0 */
    if (enc_celt_packet(e, seg, out + 1, plen) != 0)
        return -1;
    *out_len = plen + 1;
    if (!e->started) {
        static const unsigned char head[19] = {
            'O','p','u','s','H','e','a','d', 1, 1,
            0, 0,                    /* preskip 0 */
            0x80, 0xBB, 0x00, 0x00,  /* 48000 LE */
            0, 0, 0
        };
        memcpy(desc, head, 19);
        *desc_len = 19;
        e->started = 1;
    } else {
        *desc_len = 0;
    }
    return 0;
}

static int enc_opus_frame(struct enc_audio *e,
                          const short *pcm, int frames,
                          unsigned char *out, int cap,
                          int *out_len, unsigned char *desc,
                          int *desc_len)
{
    int rc = 0;
    if (frames != 960 || e->channels != 1 ||
        e->rate != 48000)
        return -1;
    *out_len = 0;
    *desc_len = 0;
    if (e->opus_have)
        rc = enc_opus_emit(e, pcm, out, cap, out_len,
                           desc, desc_len);
    memcpy(e->opus_pend, pcm, 960 * sizeof(short));
    e->opus_have = 1;
    return rc;
}

int enc_audio_init(struct enc_audio *e, int kind, int rate,
                   int channels, int bitrate)
{
    memset(e, 0, sizeof *e);
    e->kind = kind;
    e->rate = rate;
    e->channels = channels;
    e->bitrate = bitrate > 0 ? bitrate
                 : kind == ENC_OPUS ? 64000
                 : channels == 1 ? 64000 : 128000;
    return 0;
}
int enc_audio_frame(struct enc_audio *e, const short *pcm,
                    int frames, unsigned char *out,
                    int cap, int *out_len,
                    unsigned char *desc, int *desc_len)
{
    if (e->kind == ENC_AAC)
        return enc_aac_frame(e, pcm, frames, out, cap,
                             out_len, desc, desc_len);
    return enc_opus_frame(e, pcm, frames, out, cap,
                          out_len, desc, desc_len);
}
int enc_audio_flush(struct enc_audio *e,
                    unsigned char *out, int cap,
                    int *out_len, unsigned char *desc,
                    int *desc_len)
{
    static const short zeros[120] = {0};
    *out_len = 0;
    *desc_len = 0;
    if (e->kind != ENC_OPUS || !e->opus_have)
        return 0;
    e->opus_have = 0;
    return enc_opus_emit(e, zeros, out, cap, out_len,
                         desc, desc_len);
}
