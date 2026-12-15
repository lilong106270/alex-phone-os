/* vp9dec.h - VP9 profile 0 (8-bit 4:2:0) decoder for
 * VIDEO-S3. Integer-only, freestanding-friendly (no
 * malloc): all state is static inside struct vp9dec,
 * coded size capped at 640x480 (the <video> rule).
 * Profile 1/2/3, 10/12-bit, 4:2:2/4:4:4, SRGB and
 * show-existing of an empty slot are refused (-2),
 * never misdecoded. Superframes are split internally;
 * an invisible (altref) frame returns 1, a visible
 * frame 0 with RGB565 written and YUV retained for
 * host comparison. Errors: -1 bad stream, -2
 * unsupported, -4 oversize, -5 truncated, -6 missing
 * reference. Spec constants live in vp9tab.h
 * (generated, constants only). */
#ifndef VP9DEC_H
#define VP9DEC_H

#include "vp9tab.h"

typedef unsigned char vp9_u8;
typedef unsigned short vp9_u16;
typedef unsigned int vp9_u32;
typedef int vp9_i32;

#define VP9DEC_MAXW 640
#define VP9DEC_MAXH 480
#define VP9_MI_COLS (VP9DEC_MAXW / 8)
#define VP9_MI_ROWS (VP9DEC_MAXH / 8)
#define VP9_YSTRIDE VP9DEC_MAXW
#define VP9_UVSTRIDE (VP9DEC_MAXW / 2)

/* block sizes (spec order) */
enum {
    VP9_B64X64, VP9_B64X32, VP9_B32X64, VP9_B32X32,
    VP9_B32X16, VP9_B16X32, VP9_B16X16, VP9_B16X8,
    VP9_B8X16, VP9_B8X8, VP9_B8X4, VP9_B4X8, VP9_B4X4
};
/* intra modes 0..9, inter modes 10..13 */
enum {
    VP9_VERT, VP9_HOR, VP9_DC, VP9_D45, VP9_D135,
    VP9_D117, VP9_D153, VP9_D63, VP9_D27, VP9_TM,
    VP9_NEAREST, VP9_NEAR, VP9_ZERO, VP9_NEW
};
/* reference frame types */
enum { VP9_INTRA_FRAME, VP9_LAST, VP9_GOLDEN, VP9_ALTREF };
/* interp filters */
enum {
    VP9_FILT_REGULAR, VP9_FILT_SHARP, VP9_FILT_SMOOTH,
    VP9_FILT_BILINEAR, VP9_FILT_SWITCHABLE
};

struct vp9_probs {
    vp9_u8 y_mode[4][9];
    vp9_u8 uv_mode[10][9];
    vp9_u8 filter[4][2];
    vp9_u8 mv_mode[7][3];
    vp9_u8 intra[4];
    vp9_u8 comp[5];
    vp9_u8 single_ref[5][2];
    vp9_u8 comp_ref[5];
    vp9_u8 tx32p[2][3];
    vp9_u8 tx16p[2][2];
    vp9_u8 tx8p[2];
    vp9_u8 skip[3];
    vp9_u8 mv_joint[3];
    struct {
        vp9_u8 sign, classes[10], class0, bits[10];
        vp9_u8 class0_fp[2][3], fp[3], class0_hp, hp;
    } mv_comp[2];
    vp9_u8 partition[4][4][3];
};

struct vp9_mi {
    vp9_u8 bs, intra, comp, skip, seg, tx, filter;
    vp9_u8 seg_pred;
    vp9_u8 mode[4], uvmode, ref[2];
    short mv[4][2][2]; /* [sub][ref][y,x] 1/8 pel */
};

struct vp9_ref {
    int valid, w, h;
    vp9_u8 y[VP9_YSTRIDE * VP9DEC_MAXH];
    vp9_u8 u[VP9_UVSTRIDE * (VP9DEC_MAXH / 2)];
    vp9_u8 v[VP9_UVSTRIDE * (VP9DEC_MAXH / 2)];
};

struct vp9_prev_mv { vp9_u8 ref[2]; short mv[2][2]; };
/* frame_parallel=0 adapt counts (VIDEO-S3) */
struct vp9_counts {
    int y_mode[4][10], uv_mode[10][10];
    int partition[4][4][4];
    int coef[4][2][2][6][6][4];
    int eob_branch[4][2][2][6][6];
    int filter[4][3], inter_mode[7][14];
    int intra[4][2], comp[5][2];
    int single_ref[5][2][2], comp_ref[5][2];
    int tx8[2][2], tx16[2][3], tx32[2][4];
    int skip[3][2];
    int mv_joint[4];
    struct {
        int sign[2], classes[11], class0[2];
        int bits[10][2], class0_fp[2][4], fp[4];
        int class0_hp[2], hp[2];
    } mv_comp[2];
};
struct vp9dec {
    /* reference slots + current + shown */
    struct vp9_ref refs[8];
    struct vp9_ref cur, shown;
    int shown_w, shown_h, shown_valid;
    /* frame contexts */
    struct vp9_probs probs_ctx[4];
    vp9_u8 coef_ctx[4][4][2][2][6][6][3];
    int ctx_valid[4];
    /* segmentation state carried across frames */
    int seg_enabled;
    vp9_u8 seg_prob[7], seg_pred_prob[3];
    int seg_feature[8][4];
    vp9_u8 seg_feature_enabled[8][4];
    int seg_abs_delta;
    /* loop filter deltas carried */
    int lf_ref_delta[4], lf_mode_delta[2];
    /* per-frame */
    int w, h, mi_cols, mi_rows, sb_cols, sb_rows;
    int profile, key, intra_only, show_frame;
    int error_resilient, frame_parallel;
    int refresh_flags, refresh_ctx, ctx_idx, reset_ctx;
    int ref_idx[3], sign_bias[4];
    int allow_hp_mv, interp_filter;
    int comp_allowed, ref_mode; /*0 single 1 comp 2 select*/
    int comp_fixed, comp_var[2];
    vp9_u8 prev_seg[VP9_MI_ROWS][VP9_MI_COLS];
    struct vp9_prev_mv prev_mvs[VP9_MI_ROWS][VP9_MI_COLS];
    int use_prev_mvs, last_w, last_h, last_intra_only;
    int last_show, last_key;
    int base_q, dq_y_dc, dq_uv_dc, dq_uv_ac, lossless;
    int lf_level, lf_sharpness, lf_delta_enabled;
    int tx_mode; /* 0..3 max tx, 4 = select */
    int tile_cols_log2, tile_rows_log2;
    int seg_update_map, seg_temporal;
    struct vp9_probs probs;
    vp9_u8 coef[4][2][2][6][6][3];
    struct vp9_counts counts;
    struct vp9_mi mi[VP9_MI_ROWS][VP9_MI_COLS];
    /* entropy contexts: above per 4x4 unit, left ditto */
    vp9_u8 above_coef[3][VP9_MI_COLS * 2];
    vp9_u8 left_coef[3][VP9_MI_ROWS * 2];
    vp9_u8 above_part[VP9_MI_COLS];
    vp9_u8 left_part[VP9_MI_ROWS];
    vp9_u8 above_seg[VP9_MI_COLS];
    vp9_u8 left_seg[VP9_MI_ROWS];
    vp9_u8 above_skip[VP9_MI_COLS];
    vp9_u8 left_skip[VP9_MI_ROWS];
    int tile_col_start, tile_col_end; /* mi units */
    int tile_row_start, tile_row_end;
    int err;
};

/* ---- bool decoder (VP8/VP9 arithmetic coder) ---- */
struct vp9_bool {
    const vp9_u8 *buf, *end;
    unsigned long long value;
    vp9_u32 range;
    int count, err;
};
static void vp9_bool_fill(struct vp9_bool *b)
{
    while (b->count <= 48 && b->buf < b->end) {
        int shift = 48 - b->count;
        b->value |= (unsigned long long)(*b->buf++) << shift;
        b->count += 8;
    }
    if (b->count < 0)
        b->err = 1;
}
static int vp9_bool_read(struct vp9_bool *b, int prob);
static void vp9_bool_init(struct vp9_bool *b,
                          const vp9_u8 *buf, int len)
{
    b->buf = buf;
    b->end = buf + (len > 0 ? len : 0);
    b->value = 0;
    b->range = 255;
    b->count = -8;
    b->err = 0;
    vp9_bool_fill(b);
    if (vp9_bool_read(b, 128) != 0)
        b->err = 1; /* partition marker bit */
}
static int vp9_bool_read(struct vp9_bool *b, int prob)
{
    vp9_u32 split = 1 + (((b->range - 1) * (vp9_u32)prob) >> 8);
    vp9_u32 range = split;
    int bit = 0, shift = 0;
    if (b->count < 0)
        vp9_bool_fill(b);
    if (b->value >= ((unsigned long long)split << 56)) {
        range = b->range - split;
        b->value -= (unsigned long long)split << 56;
        bit = 1;
    }
    while ((range << shift) < 128)
        shift++;
    b->range = range << shift;
    b->value <<= shift;
    b->count -= shift;
    return bit;
}
static int vp9_bool_literal(struct vp9_bool *b, int n)
{
    int v = 0;
    while (n-- > 0)
        v = (v << 1) | vp9_bool_read(b, 128);
    return v;
}
static int vp9_bool_tree(struct vp9_bool *b,
                         const signed char tree[][2],
                         const vp9_u8 *probs)
{
    int i = 0;
    while ((i = tree[i][vp9_bool_read(b, probs[i])]) > 0)
        ;
    return -i;
}

/* ---- plain bit reader (uncompressed header, MSB) ---- */
struct vp9_bits {
    const vp9_u8 *buf;
    int len, pos; /* bit position */
    int err;
};
static int vp9_f(struct vp9_bits *b, int n)
{
    int v = 0, i;
    for (i = 0; i < n; i++) {
        int byte = b->pos >> 3;
        if (byte >= b->len) {
            b->err = 1;
        } else if ((b->buf[byte] >> (7 - (b->pos & 7))) & 1) {
            v = (v << 1) | 1;
        } else {
            v <<= 1;
        }
        b->pos++;
    }
    return v;
}
static int vp9_s(struct vp9_bits *b, int n)
{
    int v = vp9_f(b, n);
    return vp9_f(b, 1) ? -v : v;
}

static int vp9_clip(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}
static void vp9_memset(void *p, int v, int n)
{
    vp9_u8 *d = (vp9_u8 *)p;
    while (n-- > 0)
        *d++ = (vp9_u8)v;
}
static void vp9_memcpy(void *dst, const void *src, int n)
{
    vp9_u8 *d = (vp9_u8 *)dst;
    const vp9_u8 *s = (const vp9_u8 *)src;
    while (n-- > 0)
        *d++ = *s++;
}

static void vp9_reset_probs(struct vp9dec *d)
{
    vp9_memcpy(&d->probs, vp9tab_default_probs,
               sizeof(d->probs));
    vp9_memcpy(d->coef, vp9tab_default_coef_probs,
               sizeof(d->coef));
}
static void vp9dec_init(struct vp9dec *d)
{
    int i;
    vp9_memset(d, 0, sizeof(*d));
    for (i = 0; i < 4; i++) {
        d->lf_ref_delta[i] = i == 0 ? 0 : 0;
    }
    d->lf_ref_delta[VP9_INTRA_FRAME] = 1;
    d->lf_ref_delta[VP9_LAST] = 0;
    d->lf_ref_delta[VP9_GOLDEN] = -1;
    d->lf_ref_delta[VP9_ALTREF] = -1;
    d->lf_mode_delta[0] = 0;
    d->lf_mode_delta[1] = 0;
    vp9_reset_probs(d);
}
static void vp9dec_reset(struct vp9dec *d)
{
    vp9dec_init(d);
}
#define VP9_COUNTING(d) \
    (!(d)->frame_parallel && !(d)->error_resilient)

/* ---- uncompressed header ---- */
static int vp9_color_config(struct vp9dec *d,
                            struct vp9_bits *b)
{
    int color_space;
    if (d->profile >= 2) {
        vp9_f(b, 1); /* ten_or_twelve_bit: profile>0
                         is refused before this */
    }
    color_space = vp9_f(b, 3);
    if (color_space == 7)
        return -2; /* SRGB = 4:4:4, not profile 0 */
    vp9_f(b, 1); /* color_range (output is limited
                    BT.601, the vp8dec rule) */
    return 0;
}
static void vp9_frame_size(struct vp9dec *d,
                           struct vp9_bits *b)
{
    d->w = vp9_f(b, 16) + 1;
    d->h = vp9_f(b, 16) + 1;
}
static void vp9_render_size(struct vp9dec *d,
                            struct vp9_bits *b)
{
    if (vp9_f(b, 1)) {
        vp9_f(b, 16);
        vp9_f(b, 16);
    }
}
static int vp9_sync_code(struct vp9_bits *b)
{
    if (vp9_f(b, 8) != 0x49 || vp9_f(b, 8) != 0x83 ||
        vp9_f(b, 8) != 0x42)
        return -1;
    return 0;
}
static int vp9_delta_q(struct vp9_bits *b)
{
    return vp9_f(b, 1) ? vp9_s(b, 4) : 0;
}
/* returns header bytes consumed (compressed header
   starts there), or negative error. *comp_size gets
   the compressed-header byte count. */
static int vp9_parse_uncompressed(struct vp9dec *d,
                                  const vp9_u8 *data,
                                  int len, int *comp_size)
{
    struct vp9_bits b;
    int i, j;
    b.buf = data; b.len = len; b.pos = 0; b.err = 0;
    if (vp9_f(&b, 2) != 2)
        return -1; /* frame marker */
    d->profile = vp9_f(&b, 1) | (vp9_f(&b, 1) << 1);
    if (d->profile == 3)
        vp9_f(&b, 1); /* reserved */
    if (d->profile != 0)
        return -2; /* profile 1/2/3 refused, stated */
    d->show_frame = 1;
    if (vp9_f(&b, 1)) { /* show_existing_frame */
        int idx = vp9_f(&b, 3);
        if (!d->refs[idx].valid)
            return -6;
        d->cur = d->refs[idx];
        d->w = d->cur.w;
        d->h = d->cur.h;
        d->key = 0;
        d->intra_only = 0;
        *comp_size = -1; /* marker: show existing */
        return (b.pos + 7) >> 3;
    }
    d->key = vp9_f(&b, 1) == 0;
    d->show_frame = vp9_f(&b, 1);
    d->error_resilient = vp9_f(&b, 1);
    d->intra_only = 0;
    d->refresh_ctx = 1;
    d->frame_parallel = 1;
    if (d->key) {
        if (vp9_sync_code(&b) < 0)
            return -1;
        if (vp9_color_config(d, &b) < 0)
            return -2;
        vp9_frame_size(d, &b);
        vp9_render_size(d, &b);
        d->refresh_flags = 0xFF;
        for (i = 0; i < 4; i++)
            d->sign_bias[i] = 0;
    } else {
        if (!d->show_frame)
            d->intra_only = vp9_f(&b, 1);
        d->reset_ctx = d->error_resilient ? 0
                                          : vp9_f(&b, 2);
        if (d->intra_only) {
            if (vp9_sync_code(&b) < 0)
                return -1;
            if (vp9_color_config(d, &b) < 0)
                return -2;
            d->refresh_flags = vp9_f(&b, 8);
            vp9_frame_size(d, &b);
            vp9_render_size(d, &b);
        } else {
            int found = 0;
            d->refresh_flags = vp9_f(&b, 8);
            for (i = 0; i < 3; i++) {
                d->ref_idx[i] = vp9_f(&b, 3);
                d->sign_bias[i + 1] = vp9_f(&b, 1);
            }
            d->sign_bias[0] = 0;
            for (i = 0; i < 3; i++) {
                if (vp9_f(&b, 1)) {
                    struct vp9_ref *r =
                        &d->refs[d->ref_idx[i]];
                    if (!r->valid)
                        return -6;
                    d->w = r->w;
                    d->h = r->h;
                    found = 1;
                    break;
                }
            }
            if (!found)
                vp9_frame_size(d, &b);
            vp9_render_size(d, &b);
            d->allow_hp_mv = vp9_f(&b, 1);
            if (vp9_f(&b, 1)) {
                d->interp_filter = VP9_FILT_SWITCHABLE;
            } else {
                static const vp9_u8 map[4] = {
                    VP9_FILT_SMOOTH, VP9_FILT_REGULAR,
                    VP9_FILT_SHARP, VP9_FILT_BILINEAR
                };
                d->interp_filter = map[vp9_f(&b, 2)];
            }
        }
    }
    if (b.err)
        return -5;
    if (d->w <= 0 || d->h <= 0)
        return -1;
    if (d->w > VP9DEC_MAXW || d->h > VP9DEC_MAXH)
        return -4;
    if (!d->error_resilient) {
        d->refresh_ctx = vp9_f(&b, 1);
        d->frame_parallel = vp9_f(&b, 1);
    }
    d->ctx_idx = vp9_f(&b, 2);
    if (d->key || d->intra_only || d->error_resilient) {
        /* past independence: seg features, lf deltas
           and seg map back to defaults before the
           lf/seg updates below are read */
        int a, c;
        for (a = 0; a < 8; a++)
            for (c = 0; c < 4; c++) {
                d->seg_feature[a][c] = 0;
                d->seg_feature_enabled[a][c] = 0;
            }
        d->seg_abs_delta = 0;
        d->lf_ref_delta[0] = 1;
        d->lf_ref_delta[1] = 0;
        d->lf_ref_delta[2] = -1;
        d->lf_ref_delta[3] = -1;
        d->lf_mode_delta[0] = 0;
        d->lf_mode_delta[1] = 0;
        vp9_memset(d->prev_seg, 0, sizeof(d->prev_seg));
    }
    /* loop filter */
    d->lf_level = vp9_f(&b, 6);
    d->lf_sharpness = vp9_f(&b, 3);
    d->lf_delta_enabled = vp9_f(&b, 1);
    if (d->lf_delta_enabled && vp9_f(&b, 1)) {
        for (i = 0; i < 4; i++)
            if (vp9_f(&b, 1))
                d->lf_ref_delta[i] = vp9_s(&b, 6);
        for (i = 0; i < 2; i++)
            if (vp9_f(&b, 1))
                d->lf_mode_delta[i] = vp9_s(&b, 6);
    }
    /* quant */
    d->base_q = vp9_f(&b, 8);
    d->dq_y_dc = vp9_delta_q(&b);
    d->dq_uv_dc = vp9_delta_q(&b);
    d->dq_uv_ac = vp9_delta_q(&b);
    d->lossless = d->base_q == 0 && d->dq_y_dc == 0 &&
                  d->dq_uv_dc == 0 && d->dq_uv_ac == 0;
    /* segmentation */
    d->seg_enabled = vp9_f(&b, 1);
    d->seg_update_map = 0;
    d->seg_temporal = 0;
    if (d->seg_enabled) {
        d->seg_update_map = vp9_f(&b, 1);
        if (d->seg_update_map) {
            for (i = 0; i < 7; i++)
                d->seg_prob[i] = vp9_f(&b, 1)
                                     ? vp9_f(&b, 8) : 255;
            d->seg_temporal = vp9_f(&b, 1);
            if (d->seg_temporal) {
                for (i = 0; i < 3; i++)
                    d->seg_pred_prob[i] =
                        vp9_f(&b, 1) ? vp9_f(&b, 8)
                                     : 255;
            }
        }
        if (vp9_f(&b, 1)) { /* update_data */
            static const vp9_u8 fbits[4] = {8, 6, 2, 0};
            d->seg_abs_delta = vp9_f(&b, 1);
            for (i = 0; i < 8; i++)
                for (j = 0; j < 4; j++) {
                    d->seg_feature_enabled[i][j] =
                        vp9_f(&b, 1);
                    if (d->seg_feature_enabled[i][j] &&
                        fbits[j]) {
                        int v = vp9_f(&b, fbits[j]);
                        if (j < 2 && vp9_f(&b, 1))
                            v = -v;
                        d->seg_feature[i][j] = v;
                    } else {
                        d->seg_feature[i][j] = 0;
                    }
                }
        }
    }
    /* tile info */
    d->mi_cols = (d->w + 7) >> 3;
    d->mi_rows = (d->h + 7) >> 3;
    d->sb_cols = (d->mi_cols + 7) >> 3;
    d->sb_rows = (d->mi_rows + 7) >> 3;
    {
        int min_log2 = 0, max_log2 = 0;
        /* tile width 256..4096 px = 4..64 superblocks */
        while ((64 << min_log2) < d->sb_cols)
            min_log2++;
        while ((d->sb_cols >> (max_log2 + 1)) >= 4)
            max_log2++;
        d->tile_cols_log2 = min_log2;
        while (d->tile_cols_log2 < max_log2 &&
               vp9_f(&b, 1))
            d->tile_cols_log2++;
        d->tile_rows_log2 = vp9_f(&b, 1);
        if (d->tile_rows_log2)
            d->tile_rows_log2 += vp9_f(&b, 1);
    }
    *comp_size = vp9_f(&b, 16);
    if (b.err)
        return -5;
    return (b.pos + 7) >> 3;
}

/* ---- compressed header: probability updates ---- */
static int vp9_decode_term_subexp(struct vp9_bool *b)
{
    if (!vp9_bool_read(b, 128))
        return vp9_bool_literal(b, 4);
    if (!vp9_bool_read(b, 128))
        return vp9_bool_literal(b, 4) + 16;
    if (!vp9_bool_read(b, 128))
        return vp9_bool_literal(b, 5) + 32;
    {
        int v = vp9_bool_literal(b, 7);
        if (v < 65)
            return v + 64;
        return (v << 1) - 1 + vp9_bool_read(b, 128);
    }
}
static int vp9_inv_recenter(int v, int m)
{
    if (v > 2 * m)
        return v;
    return (v & 1) ? m - ((v + 1) >> 1) : m + (v >> 1);
}
static int vp9_inv_remap_prob(int delta, int prob)
{
    int m = prob - 1;
    int v = vp9tab_inv_map[delta];
    if ((m << 1) <= 255)
        return 1 + vp9_inv_recenter(v, m);
    return 255 - vp9_inv_recenter(v, 254 - m);
}
static void vp9_diff_update(struct vp9_bool *b, vp9_u8 *p)
{
    if (vp9_bool_read(b, 252))
        *p = (vp9_u8)vp9_inv_remap_prob(
            vp9_decode_term_subexp(b), *p);
}
static void vp9_diff_update_n(struct vp9_bool *b,
                              vp9_u8 *p, int n)
{
    while (n-- > 0)
        vp9_diff_update(b, p++);
}
static void vp9_mv_prob_update_n(struct vp9_bool *b,
                                 vp9_u8 *p, int n)
{
    int i;
    for (i = 0; i < n; i++)
        if (vp9_bool_read(b, 252))
            p[i] = (vp9_u8)((vp9_bool_literal(b, 7) << 1) | 1);
}
static void vp9_parse_compressed(struct vp9dec *d,
                                 struct vp9_bool *b)
{
    int i, j, k, tx;
    if (d->lossless) {
        d->tx_mode = 0;
    } else {
        d->tx_mode = vp9_bool_literal(b, 2);
        if (d->tx_mode == 3)
            d->tx_mode += vp9_bool_read(b, 128);
    }
    if (d->tx_mode == 4) {
        for (i = 0; i < 2; i++)
            vp9_diff_update(b, &d->probs.tx8p[i]);
        for (i = 0; i < 2; i++)
            for (j = 0; j < 2; j++)
                vp9_diff_update(b, &d->probs.tx16p[i][j]);
        for (i = 0; i < 2; i++)
            for (j = 0; j < 3; j++)
                vp9_diff_update(b, &d->probs.tx32p[i][j]);
    }
    {
        int max_tx = d->tx_mode == 4 ? 3 : d->tx_mode;
        for (tx = 0; tx <= max_tx; tx++) {
            int upd = vp9_bool_read(b, 128);
#ifdef VP9_DEBUG
            fprintf(stderr, "coefupd tx%d %d\n", tx, upd);
#endif
            if (!upd)
                continue;
            for (i = 0; i < 2; i++)
                for (j = 0; j < 2; j++)
                    for (k = 0; k < 6; k++) {
                        int ctxs = k == 0 ? 3 : 6;
                        int c, n;
                        for (c = 0; c < ctxs; c++)
                            for (n = 0; n < 3; n++)
                                vp9_diff_update(
                                    b, &d->coef[tx][i][j]
                                                [k][c][n]);
                    }
        }
    }
    for (k = 0; k < 3; k++)
        vp9_diff_update(b, &d->probs.skip[k]);
    if (d->key || d->intra_only) {
        d->ref_mode = 0;
        return;
    }
    for (i = 0; i < 7; i++)
        for (j = 0; j < 3; j++)
            vp9_diff_update(b, &d->probs.mv_mode[i][j]);
    if (d->interp_filter == VP9_FILT_SWITCHABLE)
        for (j = 0; j < 4; j++)
            for (i = 0; i < 2; i++)
                vp9_diff_update(b, &d->probs.filter[j][i]);
    for (i = 0; i < 4; i++)
        vp9_diff_update(b, &d->probs.intra[i]);
    /* reference mode */
    if (d->comp_allowed) {
        if (vp9_bool_read(b, 128))
            d->ref_mode = vp9_bool_read(b, 128) ? 2 : 1;
        else
            d->ref_mode = 0;
    } else {
        d->ref_mode = 0;
    }
    if (d->ref_mode == 2)
        for (i = 0; i < 5; i++)
            vp9_diff_update(b, &d->probs.comp[i]);
    if (d->ref_mode != 1)
        for (i = 0; i < 5; i++) {
            vp9_diff_update(b, &d->probs.single_ref[i][0]);
            vp9_diff_update(b, &d->probs.single_ref[i][1]);
        }
    if (d->ref_mode != 0)
        for (i = 0; i < 5; i++)
            vp9_diff_update(b, &d->probs.comp_ref[i]);
    for (j = 0; j < 4; j++)
        for (i = 0; i < 9; i++)
            vp9_diff_update(b, &d->probs.y_mode[j][i]);
    /* partition probs are updated in bsl order
       (8x8 level first); our table is 64x64 first */
    for (j = 3; j >= 0; j--)
        for (i = 0; i < 4; i++)
            for (k = 0; k < 3; k++)
                vp9_diff_update(
                    b, &d->probs.partition[j][i][k]);
    /* MV probs: literal-7 updates at prob 252 */
    vp9_mv_prob_update_n(b, d->probs.mv_joint, 3);
    for (i = 0; i < 2; i++) {
        vp9_mv_prob_update_n(b, &d->probs.mv_comp[i].sign, 1);
        vp9_mv_prob_update_n(b, d->probs.mv_comp[i].classes, 10);
        vp9_mv_prob_update_n(b, &d->probs.mv_comp[i].class0, 1);
        vp9_mv_prob_update_n(b, d->probs.mv_comp[i].bits, 10);
    }
    for (i = 0; i < 2; i++) {
        for (j = 0; j < 2; j++)
            vp9_mv_prob_update_n(
                b, d->probs.mv_comp[i].class0_fp[j], 3);
        vp9_mv_prob_update_n(b, d->probs.mv_comp[i].fp, 3);
    }
    if (d->allow_hp_mv)
        for (i = 0; i < 2; i++) {
            vp9_mv_prob_update_n(
                b, &d->probs.mv_comp[i].class0_hp, 1);
            vp9_mv_prob_update_n(
                b, &d->probs.mv_comp[i].hp, 1);
        }
}

/* ---- reconstruction helpers ---- */
static int vp9_bs_mi_w(int bs)
{
    static const vp9_u8 t[13] =
        {8,8,4,4,4,2,2,2,1,1,1,1,1};
    return t[bs];
}
static int vp9_bs_mi_h(int bs)
{
    static const vp9_u8 t[13] =
        {8,4,8,4,2,4,2,1,2,1,1,1,1};
    return t[bs];
}
static int vp9_bs_sub(int bs) /* sub-8x8 */
{
    return bs >= VP9_B8X4;
}
static int vp9_max_tx(int bs)
{
    int m = vp9_bs_mi_w(bs) < vp9_bs_mi_h(bs)
                ? vp9_bs_mi_w(bs) : vp9_bs_mi_h(bs);
    return m >= 4 ? 3 : m >= 2 ? 2 : m >= 1 && bs <= VP9_B8X8 ? 1 : 0;
}
/* transform add: coeff (dequantized, raster, stride n)
   into plane at (x,y) with stride; type 0 DCT_DCT,
   1 ADST_DCT (vert ADST), 2 DCT_ADST, 3 ADST_ADST.
   Matrix form of the spec transforms; gain per size
   calibrated on fixtures (see CHECKPOINT). */
#ifndef VP9_TX_GAIN0
#define VP9_TX_GAIN0 3
#define VP9_TX_GAIN1 3
#define VP9_TX_GAIN2 3
#define VP9_TX_GAIN3 2
#endif
static void vp9_tx_add(const short *coef, int tx,
                       int type, vp9_u8 *dst, int stride)
{
    static const vp9_u8 gain[4] = {
        VP9_TX_GAIN0, VP9_TX_GAIN1,
        VP9_TX_GAIN2, VP9_TX_GAIN3
    };
    int n = 4 << tx, i, j, k;
    int tmp[32][32];
    const short (*bv)[32] = (type & 1)
        ? vp9tab_iadst_basis[tx] : vp9tab_idct_basis[tx];
    const short (*bh)[32] = (type & 2)
        ? vp9tab_iadst_basis[tx] : vp9tab_idct_basis[tx];
    if (tx == 4) { /* lossless WHT handled by caller */ }
    /* keep 6 fractional bits between passes; the
       second accumulator is 64-bit */
    for (i = 0; i < n; i++)
        for (j = 0; j < n; j++) {
            int s = 0;
            for (k = 0; k < n; k++)
                s += coef[i * n + k] * bh[j][k];
            tmp[i][j] = (s + 128) >> 8;
        }
    for (i = 0; i < n; i++)
        for (j = 0; j < n; j++) {
            long long s = 0;
            int v, shift = 20 + gain[tx];
            for (k = 0; k < n; k++)
                s += (long long)tmp[k][j] * bv[i][k];
            v = dst[i * stride + j] +
                (int)((s + (1LL << (shift - 1))) >> shift);
            dst[i * stride + j] =
                (vp9_u8)vp9_clip(v, 0, 255);
        }
}
static void vp9_wht_add(const short *coef, vp9_u8 *dst,
                        int stride)
{
    int t[16], i;
    for (i = 0; i < 4; i++) {
        int a = coef[i * 4 + 0] >> 2;
        int c = coef[i * 4 + 1] >> 2;
        int d = coef[i * 4 + 2] >> 2;
        int b = coef[i * 4 + 3] >> 2;
        int e;
        a += c;
        d -= b;
        e = (a - d) >> 1;
        b = e - b;
        c = e - c;
        a -= b;
        d += c;
        t[i * 4 + 0] = a;
        t[i * 4 + 1] = b;
        t[i * 4 + 2] = c;
        t[i * 4 + 3] = d;
    }
    for (i = 0; i < 4; i++) {
        int a = t[0 * 4 + i];
        int c = t[1 * 4 + i];
        int d = t[2 * 4 + i];
        int b = t[3 * 4 + i];
        int e, o[4], r;
        a += c;
        d -= b;
        e = (a - d) >> 1;
        b = e - b;
        c = e - c;
        a -= b;
        d += c;
        o[0] = a; o[1] = b; o[2] = c; o[3] = d;
        for (r = 0; r < 4; r++)
            dst[r * stride + i] = (vp9_u8)vp9_clip(
                dst[r * stride + i] + o[r], 0, 255);
    }
}

/* intra prediction into dst (n x n). above/left
   samples are read from the plane; unavailable edges
   use 127 (above) / 129 (left) / 128 (neither), and
   above-right extension replicates the last above
   sample (spec rule except 4x4 right-available). */
static int vp9_avg2(int a, int b) { return (a + b + 1) >> 1; }
static int vp9_avg3(int a, int b, int c)
{
    return (a + 2 * b + c + 2) >> 2;
}
static void vp9_intra_pred(int mode, int n, vp9_u8 *dst,
                           int stride, int x, int y,
                           int have_above, int have_left,
                           int have_right, int fw, int fh)
{
    /* above[0] is corner, above[1..2n] top samples */
    vp9_u8 above[66], left[32];
    int i, r, c;
    vp9_u8 *d = dst + y * stride + x;
    if (have_above) {
        for (i = 0; i < n; i++) {
            int sx = x + i < fw ? x + i : fw - 1;
            above[1 + i] = dst[(y - 1) * stride + sx];
        }
        for (i = n; i < 2 * n; i++) {
            if (n == 4 && have_right) {
                int sx = x + i < fw ? x + i : fw - 1;
                above[1 + i] =
                    dst[(y - 1) * stride + sx];
            } else {
                above[1 + i] = above[n];
            }
        }
        above[0] = have_left
            ? dst[(y - 1) * stride + x - 1] : 129;
    } else {
        for (i = 0; i <= 2 * n; i++)
            above[i] = 127;
    }
    if (have_left) {
        for (i = 0; i < n; i++) {
            int sy = y + i < fh ? y + i : fh - 1;
            left[i] = dst[sy * stride + x - 1];
        }
    } else {
        for (i = 0; i < n; i++)
            left[i] = 129;
    }
#define VP9_A(i) above[1 + (i)] /* A(-1)=corner */
#define VP9_D(r, c) d[(r) * stride + (c)]
    switch (mode) {
    case VP9_VERT:
        for (r = 0; r < n; r++)
            for (c = 0; c < n; c++)
                VP9_D(r, c) = VP9_A(c);
        break;
    case VP9_HOR:
        for (r = 0; r < n; r++)
            for (c = 0; c < n; c++)
                VP9_D(r, c) = left[r];
        break;
    case VP9_DC: {
        int sum = 0, dc;
        if (have_above && have_left) {
            for (i = 0; i < n; i++)
                sum += VP9_A(i) + left[i];
            dc = (sum + n) / (2 * n);
        } else if (have_above) {
            for (i = 0; i < n; i++)
                sum += VP9_A(i);
            dc = (sum + (n >> 1)) / n;
        } else if (have_left) {
            for (i = 0; i < n; i++)
                sum += left[i];
            dc = (sum + (n >> 1)) / n;
        } else {
            dc = 128;
        }
        for (r = 0; r < n; r++)
            for (c = 0; c < n; c++)
                VP9_D(r, c) = (vp9_u8)dc;
        break;
    }
    case VP9_TM:
        for (r = 0; r < n; r++)
            for (c = 0; c < n; c++)
                VP9_D(r, c) = (vp9_u8)vp9_clip(
                    left[r] + VP9_A(c) - VP9_A(-1),
                    0, 255);
        break;
    case VP9_D45:
        if (n == 4) {
            for (r = 0; r < 4; r++)
                for (c = 0; c < 4; c++)
                    VP9_D(r, c) = (r + c < 6)
                        ? (vp9_u8)vp9_avg3(
                              VP9_A(r + c),
                              VP9_A(r + c + 1),
                              VP9_A(r + c + 2))
                        : VP9_A(7);
            break;
        }
        for (c = 0; c < n - 1; c++)
            VP9_D(0, c) = (vp9_u8)vp9_avg3(
                VP9_A(c), VP9_A(c + 1), VP9_A(c + 2));
        VP9_D(0, n - 1) = VP9_A(n - 1);
        for (r = 1; r < n; r++) {
            for (c = 0; c < n - r; c++)
                VP9_D(r, c) = VP9_D(0, c + r);
            for (c = n - r; c < n; c++)
                VP9_D(r, c) = VP9_A(n - 1);
        }
        break;
    case VP9_D63:
        if (n == 4) {
            for (r = 0; r < 4; r++)
                for (c = 0; c < 4; c++) {
                    int k = c + (r >> 1);
                    VP9_D(r, c) = (r & 1)
                        ? (vp9_u8)vp9_avg3(
                              VP9_A(k), VP9_A(k + 1),
                              VP9_A(k + 2))
                        : (vp9_u8)vp9_avg2(
                              VP9_A(k), VP9_A(k + 1));
                }
            break;
        }
        for (c = 0; c < n; c++) {
            VP9_D(0, c) = (vp9_u8)vp9_avg2(
                VP9_A(c), VP9_A(c + 1));
            if (n > 1)
                VP9_D(1, c) = (vp9_u8)vp9_avg3(
                    VP9_A(c), VP9_A(c + 1), VP9_A(c + 2));
        }
        for (r = 2; r < n; r++) {
            int size = n - (r >> 1);
            for (c = 0; c < size; c++)
                VP9_D(r, c) = VP9_D(r & 1, c + (r >> 1));
            for (c = size; c < n; c++)
                VP9_D(r, c) = VP9_A(n - 1);
        }
        break;
    case VP9_D117:
        for (c = 0; c < n; c++)
            VP9_D(0, c) = (vp9_u8)vp9_avg2(
                VP9_A(c - 1), VP9_A(c));
        if (n > 1) {
            VP9_D(1, 0) = (vp9_u8)vp9_avg3(
                left[0], VP9_A(-1), VP9_A(0));
            for (c = 1; c < n; c++)
                VP9_D(1, c) = (vp9_u8)vp9_avg3(
                    VP9_A(c - 2), VP9_A(c - 1), VP9_A(c));
        }
        if (n > 2) {
            VP9_D(2, 0) = (vp9_u8)vp9_avg3(
                VP9_A(-1), left[0], left[1]);
            for (r = 3; r < n; r++)
                VP9_D(r, 0) = (vp9_u8)vp9_avg3(
                    left[r - 3], left[r - 2], left[r - 1]);
            for (r = 2; r < n; r++)
                for (c = 1; c < n; c++)
                    VP9_D(r, c) = VP9_D(r - 2, c - 1);
        }
        break;
    case VP9_D135: {
        vp9_u8 border[63];
        for (i = 0; i < n - 2; i++)
            border[i] = (vp9_u8)vp9_avg3(
                left[n - 3 - i], left[n - 2 - i],
                left[n - 1 - i]);
        border[n - 2] = (vp9_u8)vp9_avg3(
            VP9_A(-1), left[0], left[1]);
        border[n - 1] = (vp9_u8)vp9_avg3(
            left[0], VP9_A(-1), VP9_A(0));
        border[n] = (vp9_u8)vp9_avg3(
            VP9_A(-1), VP9_A(0), VP9_A(1));
        for (i = 0; i < n - 2; i++)
            border[n + 1 + i] = (vp9_u8)vp9_avg3(
                VP9_A(i), VP9_A(i + 1), VP9_A(i + 2));
        for (r = 0; r < n; r++)
            for (c = 0; c < n; c++)
                VP9_D(r, c) = border[n - 1 - r + c];
        break;
    }
    case VP9_D153:
        VP9_D(0, 0) = (vp9_u8)vp9_avg2(VP9_A(-1), left[0]);
        for (r = 1; r < n; r++)
            VP9_D(r, 0) = (vp9_u8)vp9_avg2(
                left[r - 1], left[r]);
        if (n > 1) {
            VP9_D(0, 1) = (vp9_u8)vp9_avg3(
                left[0], VP9_A(-1), VP9_A(0));
            VP9_D(1, 1) = (vp9_u8)vp9_avg3(
                VP9_A(-1), left[0], left[1]);
            for (r = 2; r < n; r++)
                VP9_D(r, 1) = (vp9_u8)vp9_avg3(
                    left[r - 2], left[r - 1], left[r]);
        }
        for (c = 2; c < n; c++)
            VP9_D(0, c) = (vp9_u8)vp9_avg3(
                VP9_A(c - 3), VP9_A(c - 2), VP9_A(c - 1));
        for (r = 1; r < n; r++)
            for (c = 2; c < n; c++)
                VP9_D(r, c) = VP9_D(r - 1, c - 2);
        break;
    case VP9_D27: /* D207 in libvpx naming */
        for (r = 0; r < n - 1; r++)
            VP9_D(r, 0) = (vp9_u8)vp9_avg2(
                left[r], left[r + 1]);
        VP9_D(n - 1, 0) = left[n - 1];
        if (n > 1) {
            for (r = 0; r < n - 2; r++)
                VP9_D(r, 1) = (vp9_u8)vp9_avg3(
                    left[r], left[r + 1], left[r + 2]);
            VP9_D(n - 2, 1) = (vp9_u8)vp9_avg3(
                left[n - 2], left[n - 1], left[n - 1]);
            VP9_D(n - 1, 1) = left[n - 1];
        }
        for (c = 2; c < n; c++)
            VP9_D(n - 1, c) = left[n - 1];
        for (r = n - 2; r >= 0; r--)
            for (c = 2; c < n; c++)
                VP9_D(r, c) = VP9_D(r + 1, c - 2);
        break;
    default:
        for (r = 0; r < n; r++)
            for (c = 0; c < n; c++)
                VP9_D(r, c) = 128;
        break;
    }
#undef VP9_A
#undef VP9_D
}

/* motion compensation: predict w x h at (x,y) in dst
   from ref plane (rw x rh, stride rs), mv in 1/8 pel.
   avg=1 averages into dst (compound second ref). */
static int vp9_mc_sample(const vp9_u8 *ref, int rs,
                         int rw, int rh, int x, int y)
{
    x = vp9_clip(x, 0, rw - 1);
    y = vp9_clip(y, 0, rh - 1);
    return ref[y * rs + x];
}
static void vp9_mc(const vp9_u8 *ref, int rs, int rw,
                   int rh, vp9_u8 *dst, int ds, int x,
                   int y, int w, int h, int mvx, int mvy,
                   int filter, int avg)
{
    int i, j, sx = x + (mvx >> 3), sy = y + (mvy >> 3);
    int fx = mvx & 7, fy = mvy & 7;
    if (filter == VP9_FILT_BILINEAR) {
        for (i = 0; i < h; i++)
            for (j = 0; j < w; j++) {
                int a = vp9_mc_sample(ref, rs, rw, rh,
                                      sx + j, sy + i);
                int b = vp9_mc_sample(ref, rs, rw, rh,
                                      sx + j + 1, sy + i);
                int c = vp9_mc_sample(ref, rs, rw, rh,
                                      sx + j, sy + i + 1);
                int e = vp9_mc_sample(ref, rs, rw, rh,
                                      sx + j + 1, sy + i + 1);
                int v = (a * (8 - fx) * (8 - fy) +
                         b * fx * (8 - fy) +
                         c * (8 - fx) * fy +
                         e * fx * fy + 32) >> 6;
                vp9_u8 *p = &dst[(y + i) * ds + x + j];
                *p = avg ? (vp9_u8)((*p + v + 1) >> 1)
                         : (vp9_u8)v;
            }
        return;
    }
    {
        const short *fh = vp9tab_subpel_filters[filter][fx * 2];
        const short *fv = vp9tab_subpel_filters[filter][fy * 2];
        static short tmp[64][72];
        for (i = 0; i < h + 7; i++)
            for (j = 0; j < w; j++) {
                int s = 0, k;
                for (k = 0; k < 8; k++)
                    s += fh[k] * vp9_mc_sample(
                        ref, rs, rw, rh,
                        sx + j - 3 + k, sy - 3 + i);
                tmp[i][j] = (short)((s + 64) >> 7);
            }
        for (i = 0; i < h; i++)
            for (j = 0; j < w; j++) {
                int s = 0, k, v;
                for (k = 0; k < 8; k++)
                    s += fv[k] * tmp[i + k][j];
                v = vp9_clip((s + 64) >> 7, 0, 255);
                {
                    vp9_u8 *p = &dst[(y + i) * ds + x + j];
                    *p = avg ? (vp9_u8)((*p + v + 1) >> 1)
                             : (vp9_u8)v;
                }
            }
    }
}

/* coefficient decode for one transform block.
   scan_type: 0 default, 1 col, 2 row (by intra mode).
   Returns eob (>=0) or negative. coef[] dequantized
   raster n*n. */
static int vp9_read_cat(struct vp9_bool *b,
                        const vp9_u8 *probs, int n)
{
    int v = 0, i;
    for (i = 0; i < n; i++)
        v = (v << 1) | vp9_bool_read(b, probs[i]);
    return v;
}
static int vp9_decode_coefs(struct vp9dec *d,
                            struct vp9_bool *b, int tx,
                            int plane, int ref_type,
                            int dq_dc, int dq_ac,
                            short *coef, int above_ctx,
                            int left_ctx, int scan_type)
{
    int n = 4 << tx, max_eob = n * n, pos, eob = 0;
    int dq_shift = tx == 3;
    const short *scan = vp9tab_scans[d->lossless ? 4 : tx]
                                     [scan_type];
    const short (*nb)[2] =
        vp9tab_scans_nb[d->lossless ? 4 : tx][scan_type];
    const vp9_u8 *band_tab = tx == 0
        ? vp9tab_coefband_trans_4x4
        : vp9tab_coefband_trans_8x8plus;
    vp9_u8 cache[1024];
    int ctx = (above_ctx != 0) + (left_ctx != 0);
    for (pos = 0; pos < max_eob; pos++)
        coef[pos] = 0;
    vp9_memset(cache, 0, sizeof(cache));
    {
        int need_eob = 1;
        for (pos = 0; pos < max_eob; pos++) {
        int band = band_tab[pos];
        const vp9_u8 *probs =
            d->coef[tx][plane][ref_type][band][ctx];
        int rc, level, tok;
        if (need_eob && VP9_COUNTING(d))
            d->counts.eob_branch[tx][plane]
                [ref_type][band][ctx]++;
        if (need_eob && !vp9_bool_read(b, probs[0])) {
            if (VP9_COUNTING(d))
                d->counts.coef[tx][plane][ref_type]
                    [band][ctx][3]++;
            break; /* EOB */
        }
        rc = scan[pos];
        if (!vp9_bool_read(b, probs[1])) {
            if (VP9_COUNTING(d))
                d->counts.coef[tx][plane][ref_type]
                    [band][ctx][0]++;
            cache[rc] = 0;
            need_eob = 0;
            if (pos + 1 < max_eob)
                ctx = (1 + cache[nb[pos][0]] +
                       cache[nb[pos][1]]) >> 1;
            continue;
        }
        need_eob = 1;
        if (!vp9_bool_read(b, probs[2])) {
            if (VP9_COUNTING(d))
                d->counts.coef[tx][plane][ref_type]
                    [band][ctx][1]++;
            level = 1;
            tok = 1;
        } else {
            if (VP9_COUNTING(d))
                d->counts.coef[tx][plane][ref_type]
                    [band][ctx][2]++;
            const vp9_u8 *m =
                vp9tab_model_pareto8[probs[2]];
            if (!vp9_bool_read(b, m[0])) {
                if (vp9_bool_read(b, m[1])) {
                    level = 3 + vp9_bool_read(b, m[2]);
                    tok = 3;
                } else {
                    level = 2;
                    tok = 2;
                }
            } else if (!vp9_bool_read(b, m[3])) {
                tok = 4;
                if (vp9_bool_read(b, m[4]))
                    level = 7 + vp9_read_cat(
                        b, vp9tab_cat2_prob, 2);
                else
                    level = 5 + vp9_read_cat(
                        b, vp9tab_cat1_prob, 1);
            } else {
                tok = 5;
                if (vp9_bool_read(b, m[5])) {
                    if (vp9_bool_read(b, m[7]))
                        level = 67 + vp9_read_cat(
                            b, vp9tab_cat6_prob, 14);
                    else
                        level = 35 + vp9_read_cat(
                            b, vp9tab_cat5_prob, 5);
                } else if (vp9_bool_read(b, m[6])) {
                    level = 19 + vp9_read_cat(
                        b, vp9tab_cat4_prob, 4);
                } else {
                    level = 11 + vp9_read_cat(
                        b, vp9tab_cat3_prob, 3);
                }
            }
        }
        cache[rc] = (vp9_u8)tok;
        {
            int v = (level * (pos == 0 ? dq_dc : dq_ac))
                    >> dq_shift;
            if (vp9_bool_read(b, 128))
                v = -v;
            coef[(rc % n) * n + rc / n] = (short)v;
        }
#ifdef VP9_DEBUG
        if (pos < 20)
            fprintf(stderr, "  tok pos%d band%d ctx%d level%d\n", pos, band, ctx, level);
#endif
        eob = pos + 1;
        if (pos + 1 < max_eob)
            ctx = (1 + cache[nb[pos][0]] +
                   cache[nb[pos][1]]) >> 1;
        }
    }
    if (b->err)
        return -5;
    return eob;
}

/* ---- block decode ---- */
static struct vp9_mi *vp9_mi_at(struct vp9dec *d,
                                int row, int col)
{
    if (row < 0 || col < 0 || row >= d->mi_rows ||
        col >= d->mi_cols)
        return 0;
    return &d->mi[row][col];
}
static struct vp9_mi *vp9_above_mi(struct vp9dec *d,
                                   int row, int col)
{
    if (row <= 0)
        return 0;
    return vp9_mi_at(d, row - 1, col);
}
static struct vp9_mi *vp9_left_mi(struct vp9dec *d,
                                  int row, int col)
{
    if (col <= d->tile_col_start)
        return 0;
    return vp9_mi_at(d, row, col - 1);
}
static int vp9_seg_feature(struct vp9dec *d, int seg,
                           int feat)
{
    return d->seg_enabled &&
           d->seg_feature_enabled[seg][feat];
}
static int vp9_read_seg_id(struct vp9dec *d,
                           struct vp9_bool *b,
                           int row, int col, int intra)
{
    int seg, i, j;
    if (!d->seg_enabled)
        return 0;
    if (!d->seg_update_map) {
        seg = d->prev_seg[row][col];
        d->mi[row][col].seg_pred = 1;
        return seg;
    }
    if (!intra && d->seg_temporal) {
        struct vp9_mi *a = vp9_above_mi(d, row, col);
        struct vp9_mi *l = vp9_left_mi(d, row, col);
        int ctx = (a ? a->seg_pred : 0) +
                  (l ? l->seg_pred : 0);
        int pred = d->prev_seg[row][col];
        if (vp9_bool_read(b, d->seg_pred_prob[ctx])) {
            d->mi[row][col].seg_pred = 1;
            seg = pred;
        } else {
            d->mi[row][col].seg_pred = 0;
            seg = vp9_bool_tree(
                b, vp9tab_segmentation_tree, d->seg_prob);
        }
    } else {
        d->mi[row][col].seg_pred = 0;
        seg = vp9_bool_tree(b, vp9tab_segmentation_tree,
                            d->seg_prob);
    }
    /* fill prev_seg for the block extent later by
       caller via mi replication */
    (void)i; (void)j;
    return seg;
}
static int vp9_read_skip(struct vp9dec *d,
                         struct vp9_bool *b, int row,
                         int col, int seg)
{
    struct vp9_mi *a, *l;
    int ctx;
    if (vp9_seg_feature(d, seg, 3))
        return 1;
    a = vp9_above_mi(d, row, col);
    l = vp9_left_mi(d, row, col);
    ctx = (a ? a->skip : 0) + (l ? l->skip : 0);
    {
        int sk = vp9_bool_read(b, d->probs.skip[ctx]);
        if (VP9_COUNTING(d))
            d->counts.skip[ctx][sk]++;
        return sk;
    }
}
static int vp9_read_tx(struct vp9dec *d,
                       struct vp9_bool *b, int row,
                       int col, int bs, int allow_select)
{
    int max_tx = vp9_max_tx(bs);
    int tx;
    if (allow_select && d->tx_mode == 4 &&
        bs <= VP9_B8X8) {
        struct vp9_mi *a = vp9_above_mi(d, row, col);
        struct vp9_mi *l = vp9_left_mi(d, row, col);
        int actx = (a && !a->skip) ? a->tx : max_tx;
        int lctx = (l && !l->skip) ? l->tx : max_tx;
        int ctx;
        const vp9_u8 *probs;
        if (!l) lctx = actx;
        if (!a) actx = lctx;
        ctx = (actx + lctx) > max_tx;
        probs = max_tx == 3 ? d->probs.tx32p[ctx]
                : max_tx == 2 ? d->probs.tx16p[ctx]
                              : d->probs.tx8p;
        if (max_tx == 1)
            probs = &d->probs.tx8p[ctx];
        tx = vp9_bool_read(b, probs[0]);
        if (tx != 0 && max_tx >= 2) {
            tx += vp9_bool_read(b, probs[1]);
            if (tx != 1 && max_tx >= 3)
                tx += vp9_bool_read(b, probs[2]);
        }
        if (VP9_COUNTING(d)) {
            if (max_tx == 1)
                d->counts.tx8[ctx][tx]++;
            else if (max_tx == 2)
                d->counts.tx16[ctx][tx]++;
            else
                d->counts.tx32[ctx][tx]++;
        }
        return tx;
    }
    tx = d->tx_mode == 4 ? 3 : d->tx_mode;
    return tx < max_tx ? tx : max_tx;
}
static int vp9_read_intra_mode(struct vp9dec *d,
                               struct vp9_bool *b,
                               const vp9_u8 *probs)
{
    (void)d;
    return vp9_bool_tree(b, vp9tab_intramode_tree,
                         probs);
}

static int vp9_has_second(struct vp9_mi *m)
{
    return m && !m->intra && m->comp;
}
static int vp9_ctx_comp(struct vp9dec *d, int row, int col)
{
    struct vp9_mi *a = vp9_above_mi(d, row, col);
    struct vp9_mi *l = vp9_left_mi(d, row, col);
    if (a && l) {
        if (!vp9_has_second(a) && !vp9_has_second(l))
            return (a->ref[0] == d->comp_fixed) ^
                   (l->ref[0] == d->comp_fixed);
        if (!vp9_has_second(a))
            return 2 + (a->ref[0] == d->comp_fixed ||
                        a->intra);
        if (!vp9_has_second(l))
            return 2 + (l->ref[0] == d->comp_fixed ||
                        l->intra);
        return 4;
    }
    if (a || l) {
        struct vp9_mi *e = a ? a : l;
        if (!vp9_has_second(e))
            return e->ref[0] == d->comp_fixed;
        return 3;
    }
    return 1;
}
static int vp9_ctx_single1(struct vp9dec *d, int row,
                           int col)
{
    struct vp9_mi *a = vp9_above_mi(d, row, col);
    struct vp9_mi *l = vp9_left_mi(d, row, col);
    if (a && l) {
        if (a->intra && l->intra)
            return 2;
        if (a->intra || l->intra) {
            struct vp9_mi *e = a->intra ? l : a;
            if (!vp9_has_second(e))
                return 4 * (e->ref[0] == VP9_LAST);
            return 1 + (e->ref[0] == VP9_LAST ||
                        e->ref[1] == VP9_LAST);
        }
        if (vp9_has_second(a) && vp9_has_second(l))
            return 1 + (a->ref[0] == VP9_LAST ||
                        a->ref[1] == VP9_LAST ||
                        l->ref[0] == VP9_LAST ||
                        l->ref[1] == VP9_LAST);
        if (vp9_has_second(a) || vp9_has_second(l)) {
            int rfs = !vp9_has_second(a) ? a->ref[0]
                                         : l->ref[0];
            int c1 = vp9_has_second(a) ? a->ref[0]
                                       : l->ref[0];
            int c2 = vp9_has_second(a) ? a->ref[1]
                                       : l->ref[1];
            if (rfs == VP9_LAST)
                return 3 + (c1 == VP9_LAST ||
                            c2 == VP9_LAST);
            return c1 == VP9_LAST || c2 == VP9_LAST;
        }
        return 2 * (a->ref[0] == VP9_LAST) +
               2 * (l->ref[0] == VP9_LAST);
    }
    if (a || l) {
        struct vp9_mi *e = a ? a : l;
        if (e->intra)
            return 2;
        if (!vp9_has_second(e))
            return 4 * (e->ref[0] == VP9_LAST);
        return 1 + (e->ref[0] == VP9_LAST ||
                    e->ref[1] == VP9_LAST);
    }
    return 2;
}
static int vp9_ctx_single2(struct vp9dec *d, int row,
                           int col)
{
    struct vp9_mi *a = vp9_above_mi(d, row, col);
    struct vp9_mi *l = vp9_left_mi(d, row, col);
    if (a && l) {
        if (a->intra && l->intra)
            return 2;
        if (a->intra || l->intra) {
            struct vp9_mi *e = a->intra ? l : a;
            if (!vp9_has_second(e)) {
                if (e->ref[0] == VP9_LAST)
                    return 3;
                return 4 * (e->ref[0] == VP9_GOLDEN);
            }
            return 1 + 2 * (e->ref[0] == VP9_GOLDEN ||
                            e->ref[1] == VP9_GOLDEN);
        }
        if (vp9_has_second(a) && vp9_has_second(l)) {
            if (a->ref[0] == l->ref[0] &&
                a->ref[1] == l->ref[1])
                return 3 * (a->ref[0] == VP9_GOLDEN ||
                            a->ref[1] == VP9_GOLDEN ||
                            l->ref[0] == VP9_GOLDEN ||
                            l->ref[1] == VP9_GOLDEN);
            return 2;
        }
        if (vp9_has_second(a) || vp9_has_second(l)) {
            int rfs = !vp9_has_second(a) ? a->ref[0]
                                         : l->ref[0];
            int c1 = vp9_has_second(a) ? a->ref[0]
                                       : l->ref[0];
            int c2 = vp9_has_second(a) ? a->ref[1]
                                       : l->ref[1];
            if (rfs == VP9_GOLDEN)
                return 3 + (c1 == VP9_GOLDEN ||
                            c2 == VP9_GOLDEN);
            if (rfs == VP9_ALTREF)
                return c1 == VP9_GOLDEN ||
                       c2 == VP9_GOLDEN;
            return 1 + 2 * (c1 == VP9_GOLDEN ||
                            c2 == VP9_GOLDEN);
        }
        if (a->ref[0] == VP9_LAST &&
            l->ref[0] == VP9_LAST)
            return 3;
        if (a->ref[0] == VP9_LAST ||
            l->ref[0] == VP9_LAST) {
            int e = a->ref[0] == VP9_LAST ? l->ref[0]
                                          : a->ref[0];
            return 4 * (e == VP9_GOLDEN);
        }
        return 2 * (a->ref[0] == VP9_GOLDEN) +
               2 * (l->ref[0] == VP9_GOLDEN);
    }
    if (a || l) {
        struct vp9_mi *e = a ? a : l;
        if (e->intra ||
            (e->ref[0] == VP9_LAST &&
             !vp9_has_second(e)))
            return 2;
        if (!vp9_has_second(e))
            return 4 * (e->ref[0] == VP9_GOLDEN);
        return 3 * (e->ref[0] == VP9_GOLDEN ||
                    e->ref[1] == VP9_GOLDEN);
    }
    return 2;
}
static int vp9_ctx_comp_ref(struct vp9dec *d, int row,
                            int col)
{
    struct vp9_mi *a = vp9_above_mi(d, row, col);
    struct vp9_mi *l = vp9_left_mi(d, row, col);
    int fix_idx = d->sign_bias[d->comp_fixed];
    int var_idx = !fix_idx;
    if (a && l) {
        if (a->intra && l->intra)
            return 2;
        if (a->intra || l->intra) {
            struct vp9_mi *e = a->intra ? l : a;
            if (!vp9_has_second(e))
                return 1 + 2 * (e->ref[0] !=
                                d->comp_var[1]);
            return 1 + 2 * (e->ref[var_idx] !=
                            d->comp_var[1]);
        }
        {
            int l_sg = !vp9_has_second(l);
            int a_sg = !vp9_has_second(a);
            int vrfa = a_sg ? a->ref[0]
                            : a->ref[var_idx];
            int vrfl = l_sg ? l->ref[0]
                            : l->ref[var_idx];
            if (vrfa == vrfl &&
                d->comp_var[1] == vrfa)
                return 0;
            if (l_sg && a_sg) {
                if ((vrfa == d->comp_fixed &&
                     vrfl == d->comp_var[0]) ||
                    (vrfl == d->comp_fixed &&
                     vrfa == d->comp_var[0]))
                    return 4;
                if (vrfa == vrfl)
                    return 3;
                return 1;
            }
            if (l_sg || a_sg) {
                int vrfc = l_sg ? vrfa : vrfl;
                int rfs = a_sg ? vrfa : vrfl;
                if (vrfc == d->comp_var[1] &&
                    rfs != d->comp_var[1])
                    return 1;
                if (rfs == d->comp_var[1] &&
                    vrfc != d->comp_var[1])
                    return 2;
                return 4;
            }
            if (vrfa == vrfl)
                return 4;
            return 2;
        }
    }
    if (a || l) {
        struct vp9_mi *e = a ? a : l;
        if (e->intra)
            return 2;
        if (vp9_has_second(e))
            return 4 * (e->ref[var_idx] !=
                        d->comp_var[1]);
        return 3 * (e->ref[0] != d->comp_var[1]);
    }
    return 2;
}

static void vp9_clamp_mv(struct vp9dec *d, int row,
                         int col, int bs, short *mv)
{
    int bw = vp9_bs_mi_w(bs), bh = vp9_bs_mi_h(bs);
    int left = -(col * 8) * 8 - 128;
    int right = ((d->mi_cols - bw - col) * 8) * 8 + 128;
    int top = -(row * 8) * 8 - 128;
    int bottom = ((d->mi_rows - bh - row) * 8) * 8 + 128;
    mv[1] = (short)vp9_clip(mv[1], left, right);
    mv[0] = (short)vp9_clip(mv[0], top, bottom);
}
static void vp9_lower_mv_prec(struct vp9dec *d, short *mv)
{
    int use_hp = d->allow_hp_mv &&
                 mv[0] > -64 && mv[0] < 64 &&
                 mv[1] > -64 && mv[1] < 64;
    if (!use_hp) {
        if (mv[0] & 1)
            mv[0] += mv[0] > 0 ? -1 : 1;
        if (mv[1] & 1)
            mv[1] += mv[1] > 0 ? -1 : 1;
    }
}
static int vp9_mode_ctx(struct vp9dec *d, int row,
                        int col, int bs)
{
    static const vp9_u8 counter_to_ctx[19] = {
        2,3,4,1,3,0,0,0,0,5,5,0,5,0,0,0,0,0,6
    };
    int i, counter = 0;
    for (i = 0; i < 2; i++) {
        int r = row + vp9tab_mv_ref_blocks[bs][i][0];
        int c = col + vp9tab_mv_ref_blocks[bs][i][1];
        struct vp9_mi *m;
        if (c < d->tile_col_start || c >= d->tile_col_end)
            continue;
        m = vp9_mi_at(d, r, c);
        if (!m)
            continue;
        counter += m->intra ? 9
                   : m->mode[3] == VP9_ZERO ? 3
                   : m->mode[3] == VP9_NEW ? 1 : 0;
    }
    return counter_to_ctx[counter];
}
/* find up to 2 MV candidates for ref; returns count
   (list zero-filled). block>=0 = sub-8x8 sub index. */
static int vp9_find_mv_refs(struct vp9dec *d, int mode,
                            int ref, int row, int col,
                            int bs, int block,
                            short list[2][2])
{
    int count = 0, i, diff_found = 0;
    int early = mode != VP9_NEAR;
    list[0][0] = list[0][1] = 0;
    list[1][0] = list[1][1] = 0;
#define VP9_ADD_MV(mvy, mvx)                                     \
    do {                                                         \
        if (count) {                                             \
            if ((mvy) != list[0][0] || (mvx) != list[0][1]) {    \
                list[count][0] = (short)(mvy);                   \
                list[count][1] = (short)(mvx);                   \
                count++;                                         \
                goto vp9_mv_done;                                \
            }                                                    \
        } else {                                                 \
            list[0][0] = (short)(mvy);                           \
            list[0][1] = (short)(mvx);                           \
            count++;                                             \
            if (early)                                           \
                goto vp9_mv_done;                                \
        }                                                        \
    } while (0)
    i = 0;
    if (block >= 0) {
        for (i = 0; i < 2; i++) {
            int r = row + vp9tab_mv_ref_blocks[bs][i][0];
            int c = col + vp9tab_mv_ref_blocks[bs][i][1];
            struct vp9_mi *m;
            if (c < d->tile_col_start ||
                c >= d->tile_col_end)
                continue;
            m = vp9_mi_at(d, r, c);
            if (!m)
                continue;
            diff_found = 1;
            if (!m->intra && m->ref[0] == ref) {
                int sub = vp9_bs_sub(m->bs)
                    ? (block & 1) + ((i == 0) ? 2 : 0)
                    : 3;
                /* above neighbour: bottom subs; left:
                   right subs - approximated by block
                   column parity above */
                if (vp9_bs_sub(m->bs) && i == 1)
                    sub = 1 + (block & 2);
                VP9_ADD_MV(m->mv[sub][0][0],
                           m->mv[sub][0][1]);
            } else if (!m->intra && m->comp &&
                       m->ref[1] == ref) {
                VP9_ADD_MV(m->mv[3][1][0],
                           m->mv[3][1][1]);
            }
        }
    }
    for (; i < 8; i++) {
        int r = row + vp9tab_mv_ref_blocks[bs][i][0];
        int c = col + vp9tab_mv_ref_blocks[bs][i][1];
        struct vp9_mi *m;
        if (c < d->tile_col_start || c >= d->tile_col_end)
            continue;
        m = vp9_mi_at(d, r, c);
        if (!m)
            continue;
        diff_found = 1;
        if (!m->intra && m->ref[0] == ref)
            VP9_ADD_MV(m->mv[3][0][0], m->mv[3][0][1]);
        else if (!m->intra && m->comp &&
                 m->ref[1] == ref)
            VP9_ADD_MV(m->mv[3][1][0], m->mv[3][1][1]);
    }
    if (d->use_prev_mvs) {
        struct vp9_prev_mv *pm =
            &d->prev_mvs[row][col];
        if (pm->ref[0] == ref)
            VP9_ADD_MV(pm->mv[0][0], pm->mv[0][1]);
        else if (pm->ref[1] == ref)
            VP9_ADD_MV(pm->mv[1][0], pm->mv[1][1]);
    }
    if (diff_found) {
        for (i = 0; i < 8; i++) {
            int r = row + vp9tab_mv_ref_blocks[bs][i][0];
            int c = col + vp9tab_mv_ref_blocks[bs][i][1];
            struct vp9_mi *m;
            int k;
            if (c < d->tile_col_start ||
                c >= d->tile_col_end)
                continue;
            m = vp9_mi_at(d, r, c);
            if (!m || m->intra)
                continue;
            for (k = 0; k < 1 + (m->comp ? 1 : 0); k++) {
                int mvy, mvx;
                if (m->ref[k] == ref)
                    continue;
                if (k == 1 && m->mv[3][1][0] ==
                                  m->mv[3][0][0] &&
                    m->mv[3][1][1] == m->mv[3][0][1])
                    continue;
                mvy = m->mv[3][k][0];
                mvx = m->mv[3][k][1];
                if (d->sign_bias[m->ref[k]] !=
                    d->sign_bias[ref]) {
                    mvy = -mvy;
                    mvx = -mvx;
                }
                VP9_ADD_MV(mvy, mvx);
            }
        }
    }
    if (d->use_prev_mvs) {
        struct vp9_prev_mv *pm = &d->prev_mvs[row][col];
        int k;
        for (k = 0; k < 2; k++) {
            int mvy, mvx;
            if (pm->ref[k] <= 0 || pm->ref[k] == ref)
                continue;
            if (k == 1 && pm->mv[1][0] == pm->mv[0][0] &&
                pm->mv[1][1] == pm->mv[0][1])
                continue;
            mvy = pm->mv[k][0];
            mvx = pm->mv[k][1];
            if (d->sign_bias[pm->ref[k]] !=
                d->sign_bias[ref]) {
                mvy = -mvy;
                mvx = -mvx;
            }
            VP9_ADD_MV(mvy, mvx);
        }
    }
vp9_mv_done:
    if (mode == VP9_NEAR)
        count = 2;
    else if (count == 0)
        count = 1;
    for (i = 0; i < count; i++)
        vp9_clamp_mv(d, row, col, bs, list[i]);
    return count;
#undef VP9_ADD_MV
}
static int vp9_read_mv_comp(struct vp9dec *d,
                            struct vp9_bool *b,
                            int comp, int use_hp)
{
    const vp9_u8 *sign_p = &d->probs.mv_comp[comp].sign;
    int sign = vp9_bool_read(b, *sign_p);
    int cls = vp9_bool_tree(
        b, vp9tab_mv_class_tree,
        d->probs.mv_comp[comp].classes);
    int mag, fp, hp, v, dbit;
    if (cls == 0) {
        dbit = vp9_bool_read(
            b, d->probs.mv_comp[comp].class0);
        mag = 0;
        fp = vp9_bool_tree(
            b, vp9tab_mv_fp_tree,
            d->probs.mv_comp[comp].class0_fp[dbit]);
        hp = use_hp ? vp9_bool_read(
                 b, d->probs.mv_comp[comp].class0_hp)
                    : 1;
    } else {
        int i, n = cls;
        dbit = 0;
        for (i = 0; i < n; i++)
            dbit |= vp9_bool_read(
                        b, d->probs.mv_comp[comp].bits[i])
                    << i;
        mag = 2 << (cls + 2);
        fp = vp9_bool_tree(b, vp9tab_mv_fp_tree,
                           d->probs.mv_comp[comp].fp);
        hp = use_hp ? vp9_bool_read(
                 b, d->probs.mv_comp[comp].hp)
                    : 1;
    }
    v = mag + ((dbit << 3) | (fp << 1) | hp) + 1;
    if (VP9_COUNTING(d)) {
        /* inc_mv_component on the diff value */
        int z = v - 1, o, dd, ff, ee, i2;
        d->counts.mv_comp[comp].sign[sign]++;
        d->counts.mv_comp[comp].classes[cls]++;
        if (cls == 0) {
            o = z;
            dd = o >> 3; ff = (o >> 1) & 3; ee = o & 1;
            d->counts.mv_comp[comp].class0[dd]++;
            d->counts.mv_comp[comp].class0_fp[dd][ff]++;
            d->counts.mv_comp[comp]
                .class0_hp[ee]++;
        } else {
            o = z - (2 << (cls + 2));
            dd = o >> 3; ff = (o >> 1) & 3; ee = o & 1;
            for (i2 = 0; i2 < cls; i2++)
                d->counts.mv_comp[comp]
                    .bits[i2][(dd >> i2) & 1]++;
            d->counts.mv_comp[comp].fp[ff]++;
            d->counts.mv_comp[comp].hp[ee]++;
        }
    }
    return sign ? -v : v;
}
static void vp9_read_mv(struct vp9dec *d,
                        struct vp9_bool *b, short *mv,
                        const short *ref_mv)
{
    int joint = vp9_bool_tree(b, vp9tab_mv_joint_tree,
                              d->probs.mv_joint);
    if (VP9_COUNTING(d))
        d->counts.mv_joint[joint]++;
    int use_hp = d->allow_hp_mv &&
                 ref_mv[0] > -64 && ref_mv[0] < 64 &&
                 ref_mv[1] > -64 && ref_mv[1] < 64;
    mv[0] = ref_mv[0];
    mv[1] = ref_mv[1];
    if (joint == 2 || joint == 3) /* V or HV */
        mv[0] += (short)vp9_read_mv_comp(d, b, 0, use_hp);
    if (joint == 1 || joint == 3) /* H or HV */
        mv[1] += (short)vp9_read_mv_comp(d, b, 1, use_hp);
}

static int vp9_qindex(struct vp9dec *d, int seg)
{
    int q = d->base_q;
    if (vp9_seg_feature(d, seg, 0)) {
        if (d->seg_abs_delta)
            q = d->seg_feature[seg][0];
        else
            q += d->seg_feature[seg][0];
    }
    return vp9_clip(q, 0, 255);
}
static void vp9_dq(struct vp9dec *d, int seg, int plane,
                   int *dq_dc, int *dq_ac)
{
    int q = vp9_qindex(d, seg);
    if (plane == 0) {
        *dq_dc = vp9tab_dc_qlookup[0]
            [vp9_clip(q + d->dq_y_dc, 0, 255)];
        *dq_ac = vp9tab_ac_qlookup[0][q];
    } else {
        *dq_dc = vp9tab_dc_qlookup[0]
            [vp9_clip(q + d->dq_uv_dc, 0, 255)];
        *dq_ac = vp9tab_ac_qlookup[0]
            [vp9_clip(q + d->dq_uv_ac, 0, 255)];
    }
}
/* predict + residual for one plane of a block */
static int vp9_recon_plane(struct vp9dec *d,
                           struct vp9_bool *b,
                           struct vp9_mi *mi, int row,
                           int col, int plane)
{
    int bs = mi->bs;
    int bw_mi = vp9_bs_mi_w(bs), bh_mi = vp9_bs_mi_h(bs);
    int tx = mi->tx;
    if (plane > 0) {
        int cw = bw_mi * 4 < 4 ? 4 : bw_mi * 4;
        int ch = bh_mi * 4 < 4 ? 4 : bh_mi * 4;
        int cm = cw < ch ? cw : ch;
        int max_uv = cm >= 32 ? 3 : cm >= 16 ? 2
                     : cm >= 8 ? 1 : 0;
        if (tx > max_uv)
            tx = max_uv;
    }
    int n = 4 << tx;
    int pw = plane == 0 ? bw_mi * 8 : bw_mi * 4;
    int ph = plane == 0 ? bh_mi * 8 : bh_mi * 4;
    int px = plane == 0 ? col * 8 : col * 4;
    int py = plane == 0 ? row * 8 : row * 4;
    vp9_u8 *dst = plane == 0 ? d->cur.y
                  : plane == 1 ? d->cur.u : d->cur.v;
    int ds = plane == 0 ? VP9_YSTRIDE : VP9_UVSTRIDE;
    int dq_dc, dq_ac, by, bx;
    if (pw < 4) pw = 4;
    if (ph < 4) ph = 4;
    {
        /* coded extent is the mi grid, not the render
           size: tx blocks inside the grid but past the
           render edge are still coded */
        int fw = plane == 0 ? d->mi_cols * 8
                            : d->mi_cols * 4;
        int fh = plane == 0 ? d->mi_rows * 8
                            : d->mi_rows * 4;
        if (px + pw > fw) pw = fw - px;
        if (py + ph > fh) ph = fh - py;
        if (pw < 0) pw = 0;
        if (ph < 0) ph = 0;
    }
    vp9_dq(d, mi->seg, plane, &dq_dc, &dq_ac);
    for (by = 0; by < ph; by += n)
        for (bx = 0; bx < pw; bx += n) {
            int sub = 3;
            if (vp9_bs_sub(bs)) {
                int sx = plane == 0 ? (bx >= 4) : 0;
                int sy = plane == 0 ? (by >= 4) : 0;
                sub = sy * 2 + sx;
            }
            /* prediction */
            if (mi->intra) {
                int mode = plane == 0 ? mi->mode[sub]
                                      : mi->uvmode;
                int have_above = py + by > 0;
                int have_left = px + bx >
                    (plane == 0 ? d->tile_col_start * 8
                                : d->tile_col_start * 4);
                if (plane == 0 && vp9_bs_sub(bs)) {
                    /* sub-block edges inside mi are
                       always available */
                    if (by > 0) have_above = 1;
                    if (bx > 0) have_left = 1;
                }
                {
                    int fw = plane == 0 ? d->mi_cols * 8
                             : d->mi_cols * 4;
                    int fh = plane == 0 ? d->mi_rows * 8
                             : d->mi_rows * 4;
                    int full_w = plane == 0 ? bw_mi * 8
                                 : bw_mi * 4;
                    if (full_w < 4) full_w = 4;
                    vp9_intra_pred(mode, n, dst, ds,
                                   px + bx, py + by,
                                   have_above, have_left,
                                   bx + n < full_w,
                                   fw, fh);
                }
            } else {
                int k, nref = mi->comp ? 2 : 1;
                for (k = 0; k < nref; k++) {
                    struct vp9_ref *r =
                        &d->refs[d->ref_idx[mi->ref[k] - 1]];
                    const vp9_u8 *rp = plane == 0 ? r->y
                        : plane == 1 ? r->u : r->v;
                    int rs = plane == 0 ? VP9_YSTRIDE
                                        : VP9_UVSTRIDE;
                    int rw = plane == 0 ? r->w
                             : (r->w + 1) >> 1;
                    int rh = plane == 0 ? r->h
                             : (r->h + 1) >> 1;
                    int mvx = mi->mv[sub][k][1];
                    int mvy = mi->mv[sub][k][0];
                    if (plane > 0) {
                        /* chroma MV: average subs for
                           sub-8x8, then halve */
                        if (vp9_bs_sub(bs)) {
                            int s2, sumx = 0, sumy = 0,
                                cnt = 0;
                            for (s2 = 0; s2 < 4; s2++) {
                                if (bs == VP9_B8X4 &&
                                    s2 >= 2) continue;
                                if (bs == VP9_B4X8 &&
                                    (s2 & 1)) continue;
                                sumx += mi->mv[s2][k][1];
                                sumy += mi->mv[s2][k][0];
                                cnt++;
                            }
                            mvx = sumx / cnt;
                            mvy = sumy / cnt;
                        }
                        mvx = (mvx + (mvx >= 0 ? 1 : -1)) >> 1;
                        mvy = (mvy + (mvy >= 0 ? 1 : -1)) >> 1;
                        /* above rounding is toward
                           nearest with ties away; spec
                           uses (mv + sign) >> 1 form */
                    }
                    vp9_mc(rp, rs, rw, rh, dst, ds,
                           px + bx, py + by, n, n,
                           mvx, mvy, mi->filter, k > 0);
                }
            }
            /* residual */
            if (!mi->skip) {
                short coef[1024];
                int unit_x = plane == 0
                    ? col * 2 + bx / 4
                    : col + bx / 4;
                int unit_y = plane == 0
                    ? row * 2 + by / 4
                    : row + by / 4;
                int units = n / 4, u, actx = 0, lctx = 0;
                int eob, scan_type = 0, txtype;
                for (u = 0; u < units; u++) {
                    if (unit_x + u < VP9_MI_COLS * 2 &&
                        d->above_coef[plane][unit_x + u])
                        actx = 1;
                    if (unit_y + u < VP9_MI_ROWS * 2 &&
                        d->left_coef[plane][unit_y + u])
                        lctx = 1;
                }
                txtype = plane == 0 && mi->intra && tx < 3
                    ? vp9tab_intra_txfm_type[mi->mode[sub]]
                    : 0;
                if (plane == 0 && mi->intra && tx < 3 &&
                    !d->lossless) {
                    scan_type = txtype == 1 ? 2
                                : txtype == 2 ? 1 : 0;
                }
#ifdef VP9_DEBUG
                fprintf(stderr, "coef plane %d bx %d by %d tx %d skip %d actx %d lctx %d\n", plane, bx, by, tx, mi->skip, actx, lctx);
#endif
                eob = vp9_decode_coefs(
                    d, b, tx, plane > 0, !mi->intra,
                    dq_dc, dq_ac, coef, actx, lctx,
                    scan_type);
#ifdef VP9_DEBUG
                fprintf(stderr, "  eob %d coef0 %d %d %d %d\n", eob, coef[0], coef[1], coef[n], coef[n+1]);
#endif
                if (eob < 0)
                    return eob;
                for (u = 0; u < units; u++) {
                    if (unit_x + u < VP9_MI_COLS * 2)
                        d->above_coef[plane][unit_x + u] =
                            eob > 0;
                    if (unit_y + u < VP9_MI_ROWS * 2)
                        d->left_coef[plane][unit_y + u] =
                            eob > 0;
                }
                if (eob > 0) {
                    if (d->lossless)
                        vp9_wht_add(coef,
                            dst + (py + by) * ds + px + bx,
                            ds);
                    else
                        vp9_tx_add(coef, tx, txtype,
                            dst + (py + by) * ds + px + bx,
                            ds);
                }
            } else {
                int unit_x = plane == 0
                    ? col * 2 + bx / 4
                    : col + bx / 4;
                int unit_y = plane == 0
                    ? row * 2 + by / 4
                    : row + by / 4;
                int units = n / 4, u;
                for (u = 0; u < units; u++) {
                    if (unit_x + u < VP9_MI_COLS * 2)
                        d->above_coef[plane][unit_x + u] = 0;
                    if (unit_y + u < VP9_MI_ROWS * 2)
                        d->left_coef[plane][unit_y + u] = 0;
                }
            }
        }
    return 0;
}

static int vp9_size_group(int bs)
{
    int m = vp9_bs_mi_w(bs) < vp9_bs_mi_h(bs)
                ? vp9_bs_mi_w(bs) : vp9_bs_mi_h(bs);
    if (vp9_bs_sub(bs))
        return 0;
    return m >= 4 ? 3 : m >= 2 ? 2 : 1;
}
static void vp9_read_intra_modes(struct vp9dec *d,
                                 struct vp9_bool *b,
                                 struct vp9_mi *mi,
                                 int row, int col)
{
    int bs = mi->bs, i;
    mi->intra = 1;
    mi->comp = 0;
    mi->ref[0] = VP9_INTRA_FRAME;
    mi->ref[1] = 0;
    mi->filter = VP9_FILT_SWITCHABLE;
    if (d->key || d->intra_only) {
        /* kf probs from above/left modes */
        int subs[4] = {0, 0, 0, 0};
        int nsub = bs == VP9_B4X4 ? 4
                   : bs == VP9_B8X4 || bs == VP9_B4X8
                         ? 2 : 1;
        for (i = 0; i < nsub; i++) {
            int above_mode = VP9_DC, left_mode = VP9_DC;
            struct vp9_mi *a = vp9_above_mi(d, row, col);
            struct vp9_mi *l = vp9_left_mi(d, row, col);
            int blk = bs == VP9_B8X4 ? i * 2 : i;
            if (blk < 2) {
                if (a && a->intra)
                    above_mode = a->mode[blk + 2];
            } else {
                above_mode = mi->mode[blk - 2];
            }
            if (!(blk & 1)) {
                if (l && l->intra)
                    left_mode = l->mode[blk + 1];
            } else {
                left_mode = mi->mode[blk - 1];
            }
            subs[i] = vp9_read_intra_mode(
                d, b,
                vp9tab_default_kf_ymode_probs[above_mode]
                                             [left_mode]);
            /* store into mi immediately for context
               of later sub-blocks */
            if (bs == VP9_B4X4)
                mi->mode[i] = (vp9_u8)subs[i];
            else if (bs == VP9_B8X4) {
                mi->mode[i * 2] = (vp9_u8)subs[i];
                mi->mode[i * 2 + 1] = (vp9_u8)subs[i];
            } else if (bs == VP9_B4X8) {
                mi->mode[i] = (vp9_u8)subs[i];
                mi->mode[i + 2] = (vp9_u8)subs[i];
            } else {
                mi->mode[0] = (vp9_u8)subs[i];
            }
        }
        if (bs == VP9_B4X4) {
            for (i = 0; i < 4; i++)
                mi->mode[i] = (vp9_u8)subs[i];
        } else if (bs == VP9_B8X4) {
            mi->mode[0] = mi->mode[1] = (vp9_u8)subs[0];
            mi->mode[2] = mi->mode[3] = (vp9_u8)subs[1];
        } else if (bs == VP9_B4X8) {
            mi->mode[0] = mi->mode[2] = (vp9_u8)subs[0];
            mi->mode[1] = mi->mode[3] = (vp9_u8)subs[1];
        } else {
            for (i = 0; i < 4; i++)
                mi->mode[i] = (vp9_u8)subs[0];
        }
        mi->uvmode = (vp9_u8)vp9_read_intra_mode(
            d, b,
            vp9tab_default_kf_uvmode_probs[mi->mode[3]]);
    } else {
        int group = vp9_size_group(bs);
        int nsub = bs == VP9_B4X4 ? 4
                   : bs == VP9_B8X4 || bs == VP9_B4X8
                         ? 2 : 1;
        int subs[4] = {0, 0, 0, 0};
        for (i = 0; i < nsub; i++) {
            subs[i] = vp9_read_intra_mode(
                d, b, d->probs.y_mode[group]);
            if (VP9_COUNTING(d))
                d->counts.y_mode[group][subs[i]]++;
        }
        if (bs == VP9_B4X4) {
            for (i = 0; i < 4; i++)
                mi->mode[i] = (vp9_u8)subs[i];
        } else if (bs == VP9_B8X4) {
            mi->mode[0] = mi->mode[1] = (vp9_u8)subs[0];
            mi->mode[2] = mi->mode[3] = (vp9_u8)subs[1];
        } else if (bs == VP9_B4X8) {
            mi->mode[0] = mi->mode[2] = (vp9_u8)subs[0];
            mi->mode[1] = mi->mode[3] = (vp9_u8)subs[1];
        } else {
            for (i = 0; i < 4; i++)
                mi->mode[i] = (vp9_u8)subs[0];
        }
        mi->uvmode = (vp9_u8)vp9_read_intra_mode(
            d, b, d->probs.uv_mode[mi->mode[3]]);
        if (VP9_COUNTING(d))
            d->counts.uv_mode[mi->mode[3]]
                [mi->uvmode]++;
    }
}
static int vp9_read_inter_mode(struct vp9dec *d,
                               struct vp9_bool *b,
                               int ctx)
{
    static const signed char tree[3][2] = {
        {-VP9_ZERO, 1},
        {-VP9_NEAREST, 2},
        {-VP9_NEAR, -VP9_NEW}
    };
    {
        int m = vp9_bool_tree(b, tree,
                              d->probs.mv_mode[ctx]);
        if (VP9_COUNTING(d))
            d->counts.inter_mode[ctx][m]++;
        return m;
    }
}
static void vp9_assign_mv(struct vp9dec *d,
                          struct vp9_bool *b, int mode,
                          short mv[2][2],
                          short best[2][2],
                          short near_nearest[2][2],
                          int comp)
{
    int k;
    if (mode == VP9_NEW) {
        for (k = 0; k < 1 + comp; k++)
            vp9_read_mv(d, b, mv[k], best[k]);
    } else if (mode == VP9_NEAR ||
               mode == VP9_NEAREST) {
        for (k = 0; k < 2; k++) {
            mv[k][0] = near_nearest[k][0];
            mv[k][1] = near_nearest[k][1];
        }
    } else {
        mv[0][0] = mv[0][1] = mv[1][0] = mv[1][1] = 0;
    }
}
static void vp9_read_inter_modes(struct vp9dec *d,
                                 struct vp9_bool *b,
                                 struct vp9_mi *mi,
                                 int row, int col)
{
    int bs = mi->bs, k, ge8_mode = VP9_ZERO;
    int ctx = vp9_mode_ctx(d, row, col, bs);
    mi->intra = 0;
    /* reference frames */
    if (vp9_seg_feature(d, mi->seg, 2)) {
        mi->ref[0] = (vp9_u8)d->seg_feature[mi->seg][2];
        mi->ref[1] = 0;
        mi->comp = 0;
        if (mi->ref[0] == VP9_INTRA_FRAME) {
            vp9_read_intra_modes(d, b, mi, row, col);
            return;
        }
    } else if (d->ref_mode == 2) {
        int cctx = vp9_ctx_comp(d, row, col);
        mi->comp = vp9_bool_read(
            b, d->probs.comp[cctx]);
        if (VP9_COUNTING(d))
            d->counts.comp[cctx][mi->comp]++;
        if (mi->comp)
            goto comp_ref;
        goto single_ref;
    } else if (d->ref_mode == 1) {
        mi->comp = 1;
    comp_ref:
        {
            int cctx = vp9_ctx_comp_ref(d, row, col);
            int bit = vp9_bool_read(
                b, d->probs.comp_ref[cctx]);
            if (VP9_COUNTING(d))
                d->counts.comp_ref[cctx][bit]++;
            int idx = d->sign_bias[d->comp_fixed];
            mi->ref[idx] = (vp9_u8)d->comp_fixed;
            mi->ref[!idx] = (vp9_u8)d->comp_var[bit];
        }
    } else {
        mi->comp = 0;
    single_ref:
        {
            int c0 = vp9_ctx_single1(d, row, col);
            int bit0 = vp9_bool_read(
                b, d->probs.single_ref[c0][0]);
            if (VP9_COUNTING(d))
                d->counts.single_ref[c0][0][bit0]++;
            if (bit0) {
            int c1 = vp9_ctx_single2(d, row, col);
            int bit = vp9_bool_read(
                b, d->probs.single_ref[c1][1]);
            if (VP9_COUNTING(d))
                d->counts.single_ref[c1][1][bit]++;
            mi->ref[0] = bit ? VP9_ALTREF : VP9_GOLDEN;
                } else {
            mi->ref[0] = VP9_LAST;
            }
        }
        mi->ref[1] = 0;
    }
    if (!vp9_bs_sub(bs) &&
        !vp9_seg_feature(d, mi->seg, 3))
        ge8_mode = vp9_read_inter_mode(d, b, ctx);
    /* interp filter */
    if (d->interp_filter == VP9_FILT_SWITCHABLE) {
        struct vp9_mi *a = vp9_above_mi(d, row, col);
        struct vp9_mi *l = vp9_left_mi(d, row, col);
        /* ctx space is spec order: regular0 smooth1
           sharp2 none3; our enum swaps sharp/smooth
           to match the subpel table order */
        int lt = !l || l->filter == VP9_FILT_SWITCHABLE
                     ? 3
                     : l->filter == VP9_FILT_SHARP ? 2
                     : l->filter == VP9_FILT_SMOOTH ? 1
                                                    : 0;
        int at = !a || a->filter == VP9_FILT_SWITCHABLE
                     ? 3
                     : a->filter == VP9_FILT_SHARP ? 2
                     : a->filter == VP9_FILT_SMOOTH ? 1
                                                    : 0;
        int fctx = lt == at ? lt
                   : lt == 3 ? at
                   : at == 3 ? lt : 3;
        static const signed char ftree[2][2] = {
            {-VP9_FILT_REGULAR, 1},
            {-VP9_FILT_SMOOTH, -VP9_FILT_SHARP}
        };
        mi->filter = (vp9_u8)vp9_bool_tree(
            b, ftree, d->probs.filter[fctx]);
        if (VP9_COUNTING(d))
            d->counts.filter[fctx][mi->filter]++;
    } else {
        mi->filter = (vp9_u8)d->interp_filter;
    }
    if (vp9_seg_feature(d, mi->seg, 3)) {
        for (k = 0; k < 4; k++)
            mi->mode[k] = VP9_ZERO;
        vp9_memset(mi->mv, 0, sizeof(mi->mv));
        return;
    }
    if (!vp9_bs_sub(bs)) {
        int mode = ge8_mode;
        short best[2][2] = {{0,0},{0,0}};
        short near_nearest[2][2] = {{0,0},{0,0}};
        for (k = 0; k < 4; k++)
            mi->mode[k] = (vp9_u8)mode;
        if (mode != VP9_ZERO) {
            for (k = 0; k < 1 + mi->comp; k++) {
                short list[2][2];
                int cnt = vp9_find_mv_refs(
                    d, mode, mi->ref[k], row, col, bs,
                    -1, list);
                best[k][0] = list[cnt - 1][0];
                best[k][1] = list[cnt - 1][1];
                vp9_lower_mv_prec(d, best[k]);
                near_nearest[k][0] = best[k][0];
                near_nearest[k][1] = best[k][1];
            }
        }
        {
            short mv[2][2];
            vp9_assign_mv(d, b, mode, mv, best,
                          near_nearest, mi->comp);
            for (k = 0; k < 4; k++) {
                mi->mv[k][0][0] = mv[0][0];
                mi->mv[k][0][1] = mv[0][1];
                mi->mv[k][1][0] = mv[1][0];
                mi->mv[k][1][1] = mv[1][1];
            }
        }
    } else {
        int num_w = bs == VP9_B4X8 || bs == VP9_B4X4
                        ? 1 : 2;
        int num_h = bs == VP9_B8X4 || bs == VP9_B4X4
                        ? 1 : 2;
        int idx, idy, got_new = 0;
        short best[2][2] = {{0,0},{0,0}};
        for (idy = 0; idy < 2; idy += num_h)
            for (idx = 0; idx < 2; idx += num_w) {
                int j = idy * 2 + idx;
                int mode = vp9_read_inter_mode(d, b, ctx);
                short near_nearest[2][2] = {{0,0},{0,0}};
                mi->mode[j] = (vp9_u8)mode;
                if (mode == VP9_NEAREST ||
                    mode == VP9_NEAR) {
                    for (k = 0; k < 1 + mi->comp; k++) {
                        if (j == 0) {
                            short list[2][2];
                            int cnt = vp9_find_mv_refs(
                                d, mode, mi->ref[k], row,
                                col, bs, j, list);
                            near_nearest[k][0] =
                                list[cnt - 1][0];
                            near_nearest[k][1] =
                                list[cnt - 1][1];
                        } else if (j == 1 || j == 2) {
                            if (mode == VP9_NEAREST) {
                                near_nearest[k][0] =
                                    mi->mv[0][k][0];
                                near_nearest[k][1] =
                                    mi->mv[0][k][1];
                            } else {
                                short list[2][2];
                                int n;
                                vp9_find_mv_refs(
                                    d, mode, mi->ref[k],
                                    row, col, bs, j, list);
                                near_nearest[k][0] = 0;
                                near_nearest[k][1] = 0;
                                for (n = 0; n < 2; n++)
                                    if (mi->mv[0][k][0] !=
                                            list[n][0] ||
                                        mi->mv[0][k][1] !=
                                            list[n][1]) {
                                        near_nearest[k][0] =
                                            list[n][0];
                                        near_nearest[k][1] =
                                            list[n][1];
                                        break;
                                    }
                            }
                        } else { /* j == 3 */
                            if (mode == VP9_NEAREST) {
                                near_nearest[k][0] =
                                    mi->mv[2][k][0];
                                near_nearest[k][1] =
                                    mi->mv[2][k][1];
                            } else if (mi->mv[2][k][0] !=
                                           mi->mv[1][k][0] ||
                                       mi->mv[2][k][1] !=
                                           mi->mv[1][k][1]) {
                                near_nearest[k][0] =
                                    mi->mv[1][k][0];
                                near_nearest[k][1] =
                                    mi->mv[1][k][1];
                            } else if (mi->mv[2][k][0] !=
                                           mi->mv[0][k][0] ||
                                       mi->mv[2][k][1] !=
                                           mi->mv[0][k][1]) {
                                near_nearest[k][0] =
                                    mi->mv[0][k][0];
                                near_nearest[k][1] =
                                    mi->mv[0][k][1];
                            } else {
                                short list[2][2];
                                int n;
                                vp9_find_mv_refs(
                                    d, mode, mi->ref[k],
                                    row, col, bs, j, list);
                                near_nearest[k][0] = 0;
                                near_nearest[k][1] = 0;
                                for (n = 0; n < 2; n++)
                                    if (mi->mv[2][k][0] !=
                                            list[n][0] ||
                                        mi->mv[2][k][1] !=
                                            list[n][1]) {
                                        near_nearest[k][0] =
                                            list[n][0];
                                        near_nearest[k][1] =
                                            list[n][1];
                                        break;
                                    }
                            }
                        }
                    }
                } else if (mode == VP9_NEW && !got_new) {
                    for (k = 0; k < 1 + mi->comp; k++) {
                        short list[2][2];
                        vp9_find_mv_refs(
                            d, VP9_NEW, mi->ref[k], row,
                            col, bs, -1, list);
                        best[k][0] = list[0][0];
                        best[k][1] = list[0][1];
                        vp9_lower_mv_prec(d, best[k]);
                    }
                    got_new = 1;
                }
                {
                    short mv[2][2];
                    vp9_assign_mv(d, b, mode, mv, best,
                                  near_nearest, mi->comp);
                    mi->mv[j][0][0] = mv[0][0];
                    mi->mv[j][0][1] = mv[0][1];
                    mi->mv[j][1][0] = mv[1][0];
                    mi->mv[j][1][1] = mv[1][1];
                }
                if (num_h == 2) {
                    vp9_memcpy(mi->mv[j + 2], mi->mv[j],
                               sizeof(mi->mv[j]));
                    mi->mode[j + 2] = mi->mode[j];
                }
                if (num_w == 2) {
                    vp9_memcpy(mi->mv[j + 1], mi->mv[j],
                               sizeof(mi->mv[j]));
                    mi->mode[j + 1] = mi->mode[j];
                }
            }
    }
}

static const vp9_u8 vp9_part_lookup[13][2] = {
    {0,0},{0,8},{8,0},{8,8},{8,12},{12,8},{12,12},
    {12,14},{14,12},{14,14},{14,15},{15,14},{15,15}
};
static int vp9_decode_block(struct vp9dec *d,
                            struct vp9_bool *b,
                            int row, int col, int bs)
{
    struct vp9_mi *mi = &d->mi[row][col];
    int i, j, rc;
    vp9_memset(mi, 0, sizeof(*mi));
    mi->bs = (vp9_u8)bs;
    mi->filter = VP9_FILT_SWITCHABLE;
    if (d->key || d->intra_only) {
        mi->seg = (vp9_u8)vp9_read_seg_id(d, b, row, col, 1);
        mi->skip = (vp9_u8)vp9_read_skip(d, b, row, col,
                                         mi->seg);
        mi->tx = (vp9_u8)vp9_read_tx(d, b, row, col, bs, 1);
        vp9_read_intra_modes(d, b, mi, row, col);
    } else {
        int is_inter;
        mi->seg = (vp9_u8)vp9_read_seg_id(d, b, row, col, 0);
        mi->skip = (vp9_u8)vp9_read_skip(d, b, row, col,
                                         mi->seg);
        if (vp9_seg_feature(d, mi->seg, 2))
            is_inter = d->seg_feature[mi->seg][2] !=
                       VP9_INTRA_FRAME;
        else {
            struct vp9_mi *a = vp9_above_mi(d, row, col);
            struct vp9_mi *l = vp9_left_mi(d, row, col);
            int ctx;
            if (a && l)
                ctx = (a->intra && l->intra) ? 3
                      : (a->intra || l->intra);
            else if (a || l)
                ctx = 2 * (a ? a->intra : l->intra);
            else
                ctx = 0;
            is_inter = vp9_bool_read(b, d->probs.intra[ctx]);
            if (VP9_COUNTING(d))
                d->counts.intra[ctx][is_inter]++;
        }
        mi->tx = (vp9_u8)vp9_read_tx(
            d, b, row, col, bs, !mi->skip || !is_inter);
        if (is_inter)
            vp9_read_inter_modes(d, b, mi, row, col);
        else
            vp9_read_intra_modes(d, b, mi, row, col);
    }
#ifdef VP9_DEBUG
    fprintf(stderr, "block r%d c%d bs%d seg%d skip%d tx%d intra%d mode%d/%d/%d/%d uv%d ref%d %d filt%d\n",
            row, col, bs, mi->seg, mi->skip, mi->tx,
            mi->intra, mi->mode[0], mi->mode[1], mi->mode[2], mi->mode[3], mi->uvmode,
            mi->ref[0], mi->ref[1], mi->filter);
    fprintf(stderr, "  mv %d,%d %d,%d %d,%d %d,%d\n",
            mi->mv[0][0][0], mi->mv[0][0][1],
            mi->mv[1][0][0], mi->mv[1][0][1],
            mi->mv[2][0][0], mi->mv[2][0][1],
            mi->mv[3][0][0], mi->mv[3][0][1]);
#endif
    /* replicate mi over block extent (clipped) */
    for (i = 0; i < vp9_bs_mi_h(bs); i++)
        for (j = 0; j < vp9_bs_mi_w(bs); j++) {
            int r = row + i, c = col + j;
            if (r < d->mi_rows && c < d->mi_cols &&
                (i || j))
                d->mi[r][c] = *mi;
            if (r < VP9_MI_ROWS && c < VP9_MI_COLS)
                d->prev_seg[r][c] = mi->seg;
        }
    for (i = 0; i < 3; i++) {
        rc = vp9_recon_plane(d, b, mi, row, col, i);
        if (rc < 0)
            return rc;
    }
    return b->err ? -5 : 0;
}
static int vp9_partition_ctx(struct vp9dec *d, int row,
                             int col, int bs)
{
    int bsl = bs == VP9_B64X64 ? 3 : bs == VP9_B32X32 ? 2
              : bs == VP9_B16X16 ? 1 : 0;
    int above = (d->above_part[col] >> bsl) & 1;
    int left = (d->left_part[row] >> bsl) & 1;
    return above + 2 * left;
}
static void vp9_update_part_ctx(struct vp9dec *d,
                                int row, int col,
                                int bs, int subsize)
{
    int i, bw = vp9_bs_mi_w(bs);
    for (i = 0; i < bw; i++) {
        if (col + i < VP9_MI_COLS)
            d->above_part[col + i] =
                vp9_part_lookup[subsize][0];
        if (row + i < VP9_MI_ROWS)
            d->left_part[row + i] =
                vp9_part_lookup[subsize][1];
    }
}
static int vp9_decode_partition(struct vp9dec *d,
                                struct vp9_bool *b,
                                int row, int col, int bs)
{
    int half_w = vp9_bs_mi_w(bs) >> 1;
    int half_h = vp9_bs_mi_h(bs) >> 1;
    int sub_bs, part;
    static const vp9_u8 sub_tab[13] = {
        VP9_B32X32, 0, 0, VP9_B16X16,
        0, 0, VP9_B8X8, 0,
        0, VP9_B4X4, 0, 0, 0
    };
    if (bs == VP9_B4X4 || bs == VP9_B8X4 ||
        bs == VP9_B4X8)
        return vp9_decode_block(d, b, row, col, bs);
    if (bs == VP9_B8X8) {
        const vp9_u8 *probs = (d->key || d->intra_only)
            ? vp9tab_default_kf_partition_probs[3]
                  [vp9_partition_ctx(d, row, col, bs)]
            : d->probs.partition[3]
                  [vp9_partition_ctx(d, row, col, bs)];
        static const signed char tree[3][2] = {
            {0, 1}, {-1, 2}, {-2, -3}
        };
        int part = vp9_bool_tree(b, tree, probs);
        if (VP9_COUNTING(d))
            d->counts.partition[3]
                [vp9_partition_ctx(d, row, col, bs)]
                [part]++;
        int sub = part == 0 ? VP9_B8X8
                  : part == 1 ? VP9_B8X4
                  : part == 2 ? VP9_B4X8 : VP9_B4X4;
#ifdef VP9_DEBUG
        fprintf(stderr, "part r%d c%d bs%d -> %d\n",
                row, col, bs, part);
#endif
        {
            int rc = vp9_decode_block(d, b, row, col, sub);
            vp9_update_part_ctx(d, row, col, bs, sub);
            return rc;
        }
    }
    sub_bs = sub_tab[bs];
    {
        int has_rows = row + half_h < d->mi_rows;
        int has_cols = col + half_w < d->tile_col_end &&
                       col + half_w < d->mi_cols;
        int level = bs == VP9_B64X64 ? 0
                    : bs == VP9_B32X32 ? 1
                    : bs == VP9_B16X16 ? 2 : 3;
        const vp9_u8 *probs;
        int ctx;
        if (d->key || d->intra_only)
            probs = vp9tab_default_kf_partition_probs
                        [level][vp9_partition_ctx(
                            d, row, col, bs)];
        else
            probs = d->probs.partition[level]
                        [vp9_partition_ctx(d, row, col, bs)];
        ctx = vp9_partition_ctx(d, row, col, bs);
        if (has_rows && has_cols) {
            static const signed char tree[3][2] = {
                {0, 1}, {-1, 2}, {-2, -3}
            };
            /* partition values: 0 none 1 H 2 V 3 split;
               tree leaves negated below */
            int v = vp9_bool_tree(b, tree, probs);
            part = v;
        } else if (has_cols) {
            part = vp9_bool_read(b, probs[1]) ? 3 : 1;
        } else if (has_rows) {
            part = vp9_bool_read(b, probs[2]) ? 3 : 2;
        } else {
            part = 3;
        }
        if (VP9_COUNTING(d))
            d->counts.partition[level][ctx][part]++;
    }
#ifdef VP9_DEBUG
    fprintf(stderr, "part r%d c%d bs%d -> %d\n", row, col, bs, part);
#endif
    if (part == 0) {
        int rc = vp9_decode_block(d, b, row, col, bs);
        vp9_update_part_ctx(d, row, col, bs, bs);
        return rc;
    } else if (part == 1) { /* H: top/bottom halves */
        int sub = bs == VP9_B64X64 ? VP9_B64X32 : bs == VP9_B32X32 ? VP9_B32X16 : VP9_B16X8;
        int rc = vp9_decode_block(d, b, row, col, sub);
        if (rc < 0) return rc;
        if (row + half_h < d->mi_rows)
            rc = vp9_decode_block(d, b, row + half_h,
                                  col, sub);
        vp9_update_part_ctx(d, row, col, bs, sub);
        return rc;
    } else if (part == 2) { /* V */
        int sub = bs == VP9_B64X64 ? VP9_B32X64 : bs == VP9_B32X32 ? VP9_B16X32 : VP9_B8X16;
        int rc = vp9_decode_block(d, b, row, col, sub);
        if (rc < 0) return rc;
        if (col + half_w < d->mi_cols &&
            col + half_w < d->tile_col_end)
            rc = vp9_decode_block(d, b, row,
                                  col + half_w, sub);
        vp9_update_part_ctx(d, row, col, bs, sub);
        return rc;
    } else {
        int rc;
        rc = vp9_decode_partition(d, b, row, col, sub_bs);
        if (rc < 0) return rc;
        if (col + half_w < d->mi_cols &&
            col + half_w < d->tile_col_end) {
            rc = vp9_decode_partition(d, b, row,
                                      col + half_w,
                                      sub_bs);
            if (rc < 0) return rc;
        }
        if (row + half_h < d->mi_rows) {
            rc = vp9_decode_partition(d, b,
                                      row + half_h, col,
                                      sub_bs);
            if (rc < 0) return rc;
            if (col + half_w < d->mi_cols &&
                col + half_w < d->tile_col_end) {
                rc = vp9_decode_partition(
                    d, b, row + half_h, col + half_w,
                    sub_bs);
                if (rc < 0) return rc;
            }
        }
        return 0;
    }
}

static void vp9_loop_filter(struct vp9dec *d);
static void vp9_adapt_probs(struct vp9dec *d);
static int vp9_decode_frame(struct vp9dec *d,
                            const vp9_u8 *data, int len)
{
    int comp_size = 0, hdr, i, j;
    struct vp9_bool b;
    const vp9_u8 *tile_data;
    int tile_len, n_tile_cols, n_tile_rows;
    hdr = vp9_parse_uncompressed(d, data, len,
                                 &comp_size);
    if (hdr < 0)
        return hdr;
    if (comp_size < 0) {
        /* show_existing */
        d->shown = d->cur;
        d->shown_w = d->w;
        d->shown_h = d->h;
        d->shown_valid = 1;
        return 0;
    }
    if (hdr + comp_size > len)
        return -5;
    vp9_memset(&d->counts, 0, sizeof(d->counts));
    /* frame context setup */
    if (d->key || d->intra_only ||
        d->error_resilient) {
        vp9_reset_probs(d);
        if (d->key || d->error_resilient ||
            d->reset_ctx == 3) {
            for (i = 0; i < 4; i++) {
                d->probs_ctx[i] = d->probs;
                vp9_memcpy(d->coef_ctx[i], d->coef,
                           sizeof(d->coef));
                d->ctx_valid[i] = 1;
            }
        } else if (d->reset_ctx == 2) {
            d->probs_ctx[d->ctx_idx] = d->probs;
            vp9_memcpy(d->coef_ctx[d->ctx_idx], d->coef,
                       sizeof(d->coef));
            d->ctx_valid[d->ctx_idx] = 1;
        }
        d->ctx_idx = 0;
    } else if (d->ctx_valid[d->ctx_idx]) {
        d->probs = d->probs_ctx[d->ctx_idx];
        vp9_memcpy(d->coef, d->coef_ctx[d->ctx_idx],
                   sizeof(d->coef));
    } else {
        vp9_reset_probs(d);
    }
    d->comp_allowed =
        d->sign_bias[VP9_GOLDEN] != d->sign_bias[VP9_LAST] ||
        d->sign_bias[VP9_ALTREF] != d->sign_bias[VP9_LAST];
    /* compound reference setup */
    if (d->sign_bias[VP9_LAST] ==
        d->sign_bias[VP9_GOLDEN]) {
        d->comp_fixed = VP9_ALTREF;
        d->comp_var[0] = VP9_LAST;
        d->comp_var[1] = VP9_GOLDEN;
    } else if (d->sign_bias[VP9_LAST] ==
               d->sign_bias[VP9_ALTREF]) {
        d->comp_fixed = VP9_GOLDEN;
        d->comp_var[0] = VP9_LAST;
        d->comp_var[1] = VP9_ALTREF;
    } else {
        d->comp_fixed = VP9_LAST;
        d->comp_var[0] = VP9_GOLDEN;
        d->comp_var[1] = VP9_ALTREF;
    }
    d->use_prev_mvs = !d->error_resilient &&
        d->w == d->last_w && d->h == d->last_h &&
        !d->last_intra_only && d->last_show &&
        !d->last_key;
    vp9_bool_init(&b, data + hdr, comp_size);
    vp9_parse_compressed(d, &b);
#ifdef VP9_DEBUG
    fprintf(stderr, "HDRPROBS mv2 %d %d %d skip %d %d %d intra %d %d %d %d part8 %d %d %d txmode%d refmode%d key%d ctx%d\n",
            d->probs.mv_mode[2][0], d->probs.mv_mode[2][1],
            d->probs.mv_mode[2][2], d->probs.skip[0],
            d->probs.skip[1], d->probs.skip[2],
            d->probs.intra[0], d->probs.intra[1],
            d->probs.intra[2], d->probs.intra[3],
            d->probs.partition[3][0][0],
            d->probs.partition[3][0][1],
            d->probs.partition[3][0][2], d->tx_mode,
            d->ref_mode, d->key, d->ctx_idx);
#endif
    if (b.err)
        return -5;
    tile_data = data + hdr + comp_size;
    tile_len = len - hdr - comp_size;
    n_tile_cols = 1 << d->tile_cols_log2;
    n_tile_rows = 1 << d->tile_rows_log2;
    d->cur.w = d->w;
    d->cur.h = d->h;
    d->cur.valid = 1;
    vp9_memset(d->above_coef, 0, sizeof(d->above_coef));
    vp9_memset(d->above_part, 0, sizeof(d->above_part));
    {
        int tr, tc;
        const vp9_u8 *p = tile_data;
        int remaining = tile_len;
        for (tr = 0; tr < n_tile_rows; tr++) {
            int row_start = (tr * d->sb_rows /
                             n_tile_rows) * 8;
            int row_end = ((tr + 1) * d->sb_rows /
                           n_tile_rows) * 8;
            if (row_end > d->mi_rows)
                row_end = d->mi_rows;
            for (tc = 0; tc < n_tile_cols; tc++) {
                int col_start = (tc * d->sb_cols /
                                 n_tile_cols) * 8;
                int col_end = ((tc + 1) * d->sb_cols /
                               n_tile_cols) * 8;
                int this_len, r, c;
                struct vp9_bool tb;
                if (col_end > d->mi_cols)
                    col_end = d->mi_cols;
                if (tr == n_tile_rows - 1 &&
                    tc == n_tile_cols - 1) {
                    this_len = remaining;
                } else {
                    if (remaining < 4)
                        return -5;
                    this_len = (p[0] << 24) | (p[1] << 16) |
                               (p[2] << 8) | p[3];
                    p += 4;
                    remaining -= 4;
                    if (this_len > remaining)
                        return -5;
                }
                d->tile_col_start = col_start;
                d->tile_col_end = col_end;
                d->tile_row_start = row_start;
                d->tile_row_end = row_end;
                vp9_memset(d->left_coef, 0,
                           sizeof(d->left_coef));
                vp9_memset(d->left_part, 0,
                           sizeof(d->left_part));
                if (tr > 0) {
                    for (i = 0; i < 3; i++)
                        for (j = col_start * 2;
                             j < col_end * 2 &&
                             j < VP9_MI_COLS * 2; j++)
                            d->above_coef[i][j] = 0;
                }
                vp9_bool_init(&tb, p, this_len);
                for (r = row_start; r < row_end; r += 8) {
                    /* left entropy/partition contexts are
                       per-superblock-row state */
                    vp9_memset(d->left_coef, 0,
                               sizeof(d->left_coef));
                    vp9_memset(d->left_part, 0,
                               sizeof(d->left_part));
                    for (c = col_start; c < col_end;
                         c += 8) {
                        int rc = vp9_decode_partition(
                            d, &tb, r, c, VP9_B64X64);
                        if (rc < 0)
                            return rc;
                    }
                }
                p += this_len;
                remaining -= this_len;
            }
        }
    }
    vp9_loop_filter(d);
    if (!d->error_resilient && !d->frame_parallel)
        vp9_adapt_probs(d);
    /* refresh reference slots */
    for (i = 0; i < 8; i++)
        if (d->refresh_flags & (1 << i)) {
            d->refs[i] = d->cur;
            d->refs[i].valid = 1;
        }
    /* save prev mvs / frame context */
    for (i = 0; i < d->mi_rows; i++)
        for (j = 0; j < d->mi_cols; j++) {
            d->prev_mvs[i][j].ref[0] = d->mi[i][j].ref[0];
            d->prev_mvs[i][j].ref[1] =
                d->mi[i][j].comp ? d->mi[i][j].ref[1] : 0;
            d->prev_mvs[i][j].mv[0][0] =
                d->mi[i][j].mv[3][0][0];
            d->prev_mvs[i][j].mv[0][1] =
                d->mi[i][j].mv[3][0][1];
            d->prev_mvs[i][j].mv[1][0] =
                d->mi[i][j].mv[3][1][0];
            d->prev_mvs[i][j].mv[1][1] =
                d->mi[i][j].mv[3][1][1];
        }
    if (d->refresh_ctx && !d->frame_parallel) {
        d->probs_ctx[d->ctx_idx] = d->probs;
        vp9_memcpy(d->coef_ctx[d->ctx_idx], d->coef,
                   sizeof(d->coef));
        d->ctx_valid[d->ctx_idx] = 1;
    } else if (d->refresh_ctx && d->frame_parallel) {
        /* saved context includes the compressed-header
           updates; adapt does not run in parallel mode */
        d->probs_ctx[d->ctx_idx] = d->probs;
        vp9_memcpy(d->coef_ctx[d->ctx_idx], d->coef,
                   sizeof(d->coef));
        d->ctx_valid[d->ctx_idx] = 1;
    }
    d->last_w = d->w;
    d->last_h = d->h;
    d->last_intra_only = d->intra_only;
    d->last_show = d->show_frame;
    d->last_key = d->key;
    if (d->show_frame) {
        d->shown = d->cur;
        d->shown_w = d->w;
        d->shown_h = d->h;
        d->shown_valid = 1;
        return 0;
    }
    return 1;
}
/* ---- loop filter (VIDEO-S3) ----
   Per-edge equivalent of the spec mask rules:
   prediction-block edges always filter (width by
   transform size, capped 16; tx4 on a 32px border
   promoted to 8), transform edges inside a block
   filter unless skip+inter, tx4 internal 4px edges
   likewise. Level per mi from base/seg ALT_LF and
   ref/mode deltas. Order: per superblock, Y then
   U then V, vertical pass then horizontal. */
static int vp9_lf_clamp(int v)
{
    return v < 0 ? 0 : v > 63 ? 63 : v;
}
static int vp9_lf_level(struct vp9dec *d,
                        struct vp9_mi *mi)
{
    int lvl = d->lf_level;
    int scale = 1 << (d->lf_level >> 5);
    if (vp9_seg_feature(d, mi->seg, 1)) {
        int data = d->seg_feature[mi->seg][1];
        lvl = vp9_lf_clamp(d->seg_abs_delta
                               ? data
                               : d->lf_level + data);
    }
    if (!d->lf_delta_enabled)
        return lvl;
    if (mi->intra)
        return vp9_lf_clamp(
            lvl + d->lf_ref_delta[0] * scale);
    {
        int mode_lf = mi->mode[3] == VP9_ZERO ? 0 : 1;
        return vp9_lf_clamp(
            lvl + d->lf_ref_delta[mi->ref[0]] * scale +
            d->lf_mode_delta[mode_lf] * scale);
    }
}
static int vp9_lf_abs(int v) { return v < 0 ? -v : v; }
static int vp9_lf_sclamp(int v)
{
    return v < -128 ? -128 : v > 127 ? 127 : v;
}
static int vp9_lf_rnd(int v, int n)
{
    return (v + (1 << (n - 1))) >> n;
}
/* one 1-D edge: p[7..0] q[0..7] around the edge,
   gathered by caller into a[16] (a[7]=p0, a[8]=q0);
   width 4/8/16; writes back changed samples */
static void vp9_lf_edge(int *a, int width, int lvl,
                        int sharp)
{
    int lim = lvl >> ((sharp > 0) + (sharp > 4));
    int mblim, hev_thr, mask, i;
    if (sharp > 0 && lim > 9 - sharp)
        lim = 9 - sharp;
    if (lim < 1)
        lim = 1;
    mblim = 2 * (lvl + 2) + lim;
    hev_thr = lvl >> 4;
    mask = vp9_lf_abs(a[4] - a[5]) <= lim &&
           vp9_lf_abs(a[5] - a[6]) <= lim &&
           vp9_lf_abs(a[6] - a[7]) <= lim &&
           vp9_lf_abs(a[9] - a[8]) <= lim &&
           vp9_lf_abs(a[10] - a[9]) <= lim &&
           vp9_lf_abs(a[11] - a[10]) <= lim &&
           vp9_lf_abs(a[7] - a[8]) * 2 +
                   vp9_lf_abs(a[6] - a[9]) / 2 <=
               mblim;
    if (!mask)
        return;
    if (width == 16) {
        int flat = 1, flat2 = 1;
        for (i = 0; i < 4; i++) {
            if (vp9_lf_abs(a[6 - i] - a[7]) > 1 ||
                vp9_lf_abs(a[9 + i] - a[8]) > 1)
                flat = 0;
        }
        if (vp9_lf_abs(a[0] - a[7]) > 1 ||
            vp9_lf_abs(a[1] - a[7]) > 1 ||
            vp9_lf_abs(a[2] - a[7]) > 1 ||
            vp9_lf_abs(a[3] - a[7]) > 1 ||
            vp9_lf_abs(a[12] - a[8]) > 1 ||
            vp9_lf_abs(a[13] - a[8]) > 1 ||
            vp9_lf_abs(a[14] - a[8]) > 1 ||
            vp9_lf_abs(a[15] - a[8]) > 1)
            flat2 = 0;
        if (flat && flat2) {
            int o[16];
            for (i = 0; i < 16; i++)
                o[i] = a[i];
            /* 15-tap [1x7,2,1x7] with edge extension */
            for (i = 1; i < 15; i++) {
                int s = 0, k;
                for (k = -7; k <= 7; k++) {
                    int j = i + k;
                    if (j < 0) j = 0;
                    if (j > 15) j = 15;
                    s += o[j] * (k == 0 ? 2 : 1);
                }
                a[i] = vp9_lf_rnd(s, 4);
            }
            return;
        }
        width = 8;
    }
    if (width == 8) {
        int flat = 1;
        for (i = 0; i < 4; i++) {
            if (vp9_lf_abs(a[6 - i] - a[7]) > 1 ||
                vp9_lf_abs(a[9 + i] - a[8]) > 1)
                flat = 0;
        }
        if (flat) {
            int o[16];
            for (i = 0; i < 16; i++)
                o[i] = a[i];
            for (i = 5; i < 11; i++) {
                int s = 0, k;
                for (k = -3; k <= 3; k++)
                    s += o[i + k] * (k == 0 ? 2 : 1);
                a[i] = vp9_lf_rnd(s, 3);
            }
            return;
        }
    }
    /* 4-tap */
    {
        int ps1 = a[6] ^ 0x80, ps0 = a[7] ^ 0x80;
        int qs0 = a[8] ^ 0x80, qs1 = a[9] ^ 0x80;
        int hev = vp9_lf_abs(a[6] - a[7]) > hev_thr ||
                  vp9_lf_abs(a[9] - a[8]) > hev_thr;
        int f, f1, f2;
        /* signed-char arithmetic in spec */
        ps1 = ps1 >= 128 ? ps1 - 256 : ps1;
        ps0 = ps0 >= 128 ? ps0 - 256 : ps0;
        qs0 = qs0 >= 128 ? qs0 - 256 : qs0;
        qs1 = qs1 >= 128 ? qs1 - 256 : qs1;
        f = hev ? vp9_lf_sclamp(ps1 - qs1) : 0;
        f = vp9_lf_sclamp(f + 3 * (qs0 - ps0));
        f1 = vp9_lf_sclamp(f + 4) >> 3;
        f2 = vp9_lf_sclamp(f + 3) >> 3;
        a[8] = vp9_lf_sclamp(qs0 - f1) ^ 0x80;
        a[7] = vp9_lf_sclamp(ps0 + f2) ^ 0x80;
        f = hev ? 0 : vp9_lf_rnd(f1, 1);
        a[9] = vp9_lf_sclamp(qs1 - f) ^ 0x80;
        a[6] = vp9_lf_sclamp(ps1 + f) ^ 0x80;
        a[8] &= 0xff; a[7] &= 0xff;
        a[9] &= 0xff; a[6] &= 0xff;
    }
}
static int vp9_lf_uvtx(struct vp9_mi *mi)
{
    int bw = vp9_bs_mi_w(mi->bs) * 4;
    int bh = vp9_bs_mi_h(mi->bs) * 4;
    int m = bw < bh ? bw : bh;
    int max_uv = m >= 32 ? 3 : m >= 16 ? 2
                 : m >= 8 ? 1 : 0;
    if (bw < 4) bw = 4;
    if (bh < 4) bh = 4;
    m = bw < bh ? bw : bh;
    max_uv = m >= 32 ? 3 : m >= 16 ? 2 : m >= 8 ? 1 : 0;
    return mi->tx < max_uv ? mi->tx : max_uv;
}
/* edge width at mi boundary (vert=1: left edge of
   cell (r,c); vert=0: top edge), plane 0=Y else UV.
   0 = no filter. Also reports internal 4px edge. */
static int vp9_lf_edge_width(struct vp9dec *d, int r,
                             int c, int vert, int plane,
                             int *int4)
{
    struct vp9_mi *mi = &d->mi[r][c];
    int tx = plane ? vp9_lf_uvtx(mi) : mi->tx;
    int bw = vp9_bs_mi_w(mi->bs);
    int bh = vp9_bs_mi_h(mi->bs);
    int skip_inter = mi->skip && !mi->intra;
    int block_edge = vert ? (c % bw == 0)
                          : (r % bh == 0);
    int pos = vert ? c : r;
    *int4 = plane == 0 && tx == 0 && !skip_inter;
    if (block_edge) {
        if (tx >= 2)
            return 16;
        if (tx == 1)
            return 8;
        return pos % 4 == 0 ? 8 : 4;
    }
    if (skip_inter || tx == 0)
        return 0;
    {
        int tx_mi = plane ? (1 << tx)
                          : (1 << (tx - 1));
        if (pos % tx_mi != 0)
            return 0;
        return tx >= 2 ? 16 : 8;
    }
}
static void vp9_lf_plane(struct vp9dec *d, vp9_u8 *buf,
                         int stride, int plane,
                         int sb_r, int sb_c)
{
    int cell = plane ? 4 : 8; /* px per mi */
    int r, c, i, k;
    /* vertical edges */
    for (r = sb_r; r < sb_r + 8 && r < d->mi_rows; r++)
        for (c = sb_c; c < sb_c + 8 && c < d->mi_cols;
             c++) {
            int int4, w, lvl, x, y0;
            if (c == 0)
                continue;
            lvl = vp9_lf_level(d, &d->mi[r][c]);
            if (!lvl)
                continue;
            w = vp9_lf_edge_width(d, r, c, 1, plane,
                                  &int4);
            x = c * cell;
            y0 = r * cell;
            if (plane && c == d->mi_cols - 1 &&
                w == 16)
                w = 8;
            if (w) {
                for (i = 0; i < cell; i++) {
                    int a[16];
                    for (k = 0; k < 16; k++) {
                        int xx = x - 8 + k;
                        if (xx < 0) xx = 0;
                        a[k] = buf[(y0 + i) * stride +
                                   xx];
                    }
                    vp9_lf_edge(a, w, lvl,
                                d->lf_sharpness);
                    for (k = 0; k < 16; k++) {
                        int xx = x - 8 + k;
                        if (xx >= 0)
                            buf[(y0 + i) * stride +
                                xx] = (vp9_u8)a[k];
                    }
                }
            }
            if (int4 && !(plane &&
                          c == d->mi_cols - 1)) {
                int xi = x + cell / 2;
                for (i = 0; i < cell; i++) {
                    int a[16];
                    for (k = 0; k < 16; k++)
                        a[k] = buf[(y0 + i) * stride +
                                   xi - 8 + k];
                    vp9_lf_edge(a, 4, lvl,
                                d->lf_sharpness);
                    for (k = 0; k < 16; k++)
                        buf[(y0 + i) * stride +
                            xi - 8 + k] = (vp9_u8)a[k];
                }
            }
        }
    /* horizontal edges */
    for (r = sb_r; r < sb_r + 8 && r < d->mi_rows; r++)
        for (c = sb_c; c < sb_c + 8 && c < d->mi_cols;
             c++) {
            int int4, w, lvl, x0, y;
            if (r == 0)
                continue;
            lvl = vp9_lf_level(d, &d->mi[r][c]);
            if (!lvl)
                continue;
            w = vp9_lf_edge_width(d, r, c, 0, plane,
                                  &int4);
            x0 = c * cell;
            y = r * cell;
            if (plane && r == d->mi_rows - 1 &&
                w == 16)
                w = 8;
            if (w) {
                for (i = 0; i < cell; i++) {
                    int a[16];
                    for (k = 0; k < 16; k++) {
                        int yy = y - 8 + k;
                        if (yy < 0) yy = 0;
                        a[k] = buf[yy * stride +
                                   x0 + i];
                    }
                    vp9_lf_edge(a, w, lvl,
                                d->lf_sharpness);
                    for (k = 0; k < 16; k++) {
                        int yy = y - 8 + k;
                        if (yy >= 0)
                            buf[yy * stride + x0 + i] =
                                (vp9_u8)a[k];
                    }
                }
            }
            if (int4 && !(plane &&
                          r == d->mi_rows - 1)) {
                int yi = y + cell / 2;
                for (i = 0; i < cell; i++) {
                    int a[16];
                    for (k = 0; k < 16; k++)
                        a[k] = buf[(yi - 8 + k) *
                                       stride +
                                   x0 + i];
                    vp9_lf_edge(a, 4, lvl,
                                d->lf_sharpness);
                    for (k = 0; k < 16; k++)
                        buf[(yi - 8 + k) * stride +
                            x0 + i] = (vp9_u8)a[k];
                }
            }
        }
}
static void vp9_loop_filter(struct vp9dec *d)
{
    int sr, sc;
    if (!d->lf_level) {
        int any = 0, i;
        for (i = 0; i < 8; i++)
            if (vp9_seg_feature(d, i, 1))
                any = 1;
        if (!any)
            return;
    }
    for (sr = 0; sr < d->mi_rows; sr += 8)
        for (sc = 0; sc < d->mi_cols; sc += 8) {
            vp9_lf_plane(d, d->cur.y, VP9_YSTRIDE, 0,
                         sr, sc);
            vp9_lf_plane(d, d->cur.u, VP9_UVSTRIDE, 1,
                         sr, sc);
            vp9_lf_plane(d, d->cur.v, VP9_UVSTRIDE, 1,
                         sr, sc);
        }
}
/* ---- probability adapt (frame_parallel=0) ---- */
static int vp9_get_prob(int num, int den)
{
    int p = (num * 256 + (den >> 1)) / den;
    return p < 1 ? 1 : p > 255 ? 255 : p;
}
static int vp9_weighted_prob(int p1, int p2, int f)
{
    return (p1 * (256 - f) + p2 * f + 128) >> 8;
}
static int vp9_merge_mode(int pre, int c0, int c1)
{
    static const vp9_u8 factor[21] = {
        0, 6, 12, 19, 25, 32, 38, 44, 51, 57, 64,
        70, 76, 83, 89, 96, 102, 108, 115, 121, 128
    };
    int den = c0 + c1, count;
    if (!den)
        return pre;
    count = den > 20 ? 20 : den;
    return vp9_weighted_prob(
        pre, vp9_get_prob(c0, den), factor[count]);
}
static int vp9_tree_merge_rec(
    const signed char tree[][2], const vp9_u8 *pre,
    const int *counts, vp9_u8 *out, int node)
{
    int l = tree[node][0], r = tree[node][1];
    int lc = l <= 0 ? counts[-l]
             : vp9_tree_merge_rec(tree, pre, counts,
                                  out, l);
    int rc = r <= 0 ? counts[-r]
             : vp9_tree_merge_rec(tree, pre, counts,
                                  out, r);
    out[node] = (vp9_u8)vp9_merge_mode(pre[node], lc, rc);
    return lc + rc;
}
static void vp9_adapt_probs(struct vp9dec *d)
{
    struct vp9_probs *pre = &d->probs_ctx[d->ctx_idx];
    struct vp9_counts *ct = &d->counts;
    int i, j, k, l, m;
    /* coef: merge with count_sat 24, factor 112
       (128 after key) */
    {
        int sat = 24;
        int maxf = d->last_key && !d->intra_only
                       ? 128 : 112;
        for (i = 0; i < 4; i++)
            for (j = 0; j < 2; j++)
                for (k = 0; k < 2; k++)
                    for (l = 0; l < 6; l++)
                        for (m = 0; m < 6; m++) {
                            int *cn = ct->coef[i][j][k]
                                          [l][m];
                            int eob = ct->eob_branch[i]
                                          [j][k][l][m];
                            int branch[3][2];
                            int n;
                            if (l == 0 && m >= 3)
                                continue;
                            branch[0][0] = cn[3];
                            branch[0][1] = eob - cn[3];
                            branch[1][0] = cn[0];
                            branch[1][1] = cn[1] + cn[2];
                            branch[2][0] = cn[1];
                            branch[2][1] = cn[2];
                            for (n = 0; n < 3; n++) {
                                int den = branch[n][0] +
                                          branch[n][1];
                                int prob = den
                                    ? vp9_get_prob(
                                          branch[n][0],
                                          den)
                                    : 128;
                                int cnt = den > sat
                                              ? sat : den;
                                int f = maxf * cnt / sat;
                                d->coef[i][j][k][l][m][n] =
                                    (vp9_u8)vp9_weighted_prob(
                                        d->coef_ctx
                                            [d->ctx_idx][i]
                                            [j][k][l][m][n],
                                        prob, f);
                            }
                        }
    }
    if (d->key || d->intra_only)
        return;
    for (i = 0; i < 4; i++)
        d->probs.intra[i] = (vp9_u8)vp9_merge_mode(
            pre->intra[i], ct->intra[i][0],
            ct->intra[i][1]);
    for (i = 0; i < 5; i++) {
        d->probs.comp[i] = (vp9_u8)vp9_merge_mode(
            pre->comp[i], ct->comp[i][0],
            ct->comp[i][1]);
        d->probs.comp_ref[i] = (vp9_u8)vp9_merge_mode(
            pre->comp_ref[i], ct->comp_ref[i][0],
            ct->comp_ref[i][1]);
        for (j = 0; j < 2; j++)
            d->probs.single_ref[i][j] =
                (vp9_u8)vp9_merge_mode(
                    pre->single_ref[i][j],
                    ct->single_ref[i][j][0],
                    ct->single_ref[i][j][1]);
    }
    {
        static const signed char imtree[3][2] = {
            {-VP9_ZERO, 1},
            {-VP9_NEAREST, 2},
            {-VP9_NEAR, -VP9_NEW}
        };
        static const signed char ptree[3][2] = {
            {0, 1}, {-1, 2}, {-2, -3}
        };
        static const signed char ftree[2][2] = {
            {-VP9_FILT_REGULAR, 1},
            {-VP9_FILT_SMOOTH, -VP9_FILT_SHARP}
        };
        for (i = 0; i < 7; i++)
            vp9_tree_merge_rec(imtree, pre->mv_mode[i],
                               ct->inter_mode[i],
                               d->probs.mv_mode[i], 0);
        for (i = 0; i < 4; i++)
            vp9_tree_merge_rec(
                vp9tab_intramode_tree, pre->y_mode[i],
                ct->y_mode[i], d->probs.y_mode[i], 0);
        for (i = 0; i < 10; i++)
            vp9_tree_merge_rec(
                vp9tab_intramode_tree, pre->uv_mode[i],
                ct->uv_mode[i], d->probs.uv_mode[i], 0);
        for (i = 0; i < 4; i++)
            for (j = 0; j < 4; j++)
                vp9_tree_merge_rec(
                    ptree, pre->partition[i][j],
                    ct->partition[i][j],
                    d->probs.partition[i][j], 0);
        if (d->interp_filter == VP9_FILT_SWITCHABLE)
            for (i = 0; i < 4; i++)
                vp9_tree_merge_rec(
                    ftree, pre->filter[i],
                    ct->filter[i], d->probs.filter[i],
                    0);
    }
    if (d->tx_mode == 4) {
        for (i = 0; i < 2; i++) {
            d->probs.tx8p[i] = (vp9_u8)vp9_merge_mode(
                pre->tx8p[i], ct->tx8[i][0],
                ct->tx8[i][1]);
            d->probs.tx16p[i][0] =
                (vp9_u8)vp9_merge_mode(
                    pre->tx16p[i][0], ct->tx16[i][0],
                    ct->tx16[i][1] + ct->tx16[i][2]);
            d->probs.tx16p[i][1] =
                (vp9_u8)vp9_merge_mode(
                    pre->tx16p[i][1], ct->tx16[i][1],
                    ct->tx16[i][2]);
            d->probs.tx32p[i][0] =
                (vp9_u8)vp9_merge_mode(
                    pre->tx32p[i][0], ct->tx32[i][0],
                    ct->tx32[i][1] + ct->tx32[i][2] +
                        ct->tx32[i][3]);
            d->probs.tx32p[i][1] =
                (vp9_u8)vp9_merge_mode(
                    pre->tx32p[i][1], ct->tx32[i][1],
                    ct->tx32[i][2] + ct->tx32[i][3]);
            d->probs.tx32p[i][2] =
                (vp9_u8)vp9_merge_mode(
                    pre->tx32p[i][2], ct->tx32[i][2],
                    ct->tx32[i][3]);
        }
    }
    for (i = 0; i < 3; i++)
        d->probs.skip[i] = (vp9_u8)vp9_merge_mode(
            pre->skip[i], ct->skip[i][0],
            ct->skip[i][1]);
    /* mv */
    vp9_tree_merge_rec(vp9tab_mv_joint_tree,
                       pre->mv_joint, ct->mv_joint,
                       d->probs.mv_joint, 0);
    for (i = 0; i < 2; i++) {
        d->probs.mv_comp[i].sign =
            (vp9_u8)vp9_merge_mode(
                pre->mv_comp[i].sign,
                ct->mv_comp[i].sign[0],
                ct->mv_comp[i].sign[1]);
        vp9_tree_merge_rec(
            vp9tab_mv_class_tree,
            pre->mv_comp[i].classes,
            ct->mv_comp[i].classes,
            d->probs.mv_comp[i].classes, 0);
        d->probs.mv_comp[i].class0 =
            (vp9_u8)vp9_merge_mode(
                pre->mv_comp[i].class0,
                ct->mv_comp[i].class0[0],
                ct->mv_comp[i].class0[1]);
        for (j = 0; j < 10; j++)
            d->probs.mv_comp[i].bits[j] =
                (vp9_u8)vp9_merge_mode(
                    pre->mv_comp[i].bits[j],
                    ct->mv_comp[i].bits[j][0],
                    ct->mv_comp[i].bits[j][1]);
        for (j = 0; j < 2; j++)
            vp9_tree_merge_rec(
                vp9tab_mv_fp_tree,
                pre->mv_comp[i].class0_fp[j],
                ct->mv_comp[i].class0_fp[j],
                d->probs.mv_comp[i].class0_fp[j], 0);
        vp9_tree_merge_rec(vp9tab_mv_fp_tree,
                           pre->mv_comp[i].fp,
                           ct->mv_comp[i].fp,
                           d->probs.mv_comp[i].fp, 0);
        if (d->allow_hp_mv) {
            d->probs.mv_comp[i].class0_hp =
                (vp9_u8)vp9_merge_mode(
                    pre->mv_comp[i].class0_hp,
                    ct->mv_comp[i].class0_hp[0],
                    ct->mv_comp[i].class0_hp[1]);
            d->probs.mv_comp[i].hp =
                (vp9_u8)vp9_merge_mode(
                    pre->mv_comp[i].hp,
                    ct->mv_comp[i].hp[0],
                    ct->mv_comp[i].hp[1]);
        }
    }
}
/* decode one packet (may be a superframe).
   0 = visible frame in shown, 1 = invisible only. */
static int vp9dec_decode(struct vp9dec *d,
                         const vp9_u8 *data, int len,
                         vp9_u16 *rgb, int stride,
                         int *out_w, int *out_h,
                         int *out_key)
{
    int rc = 1, i;
    /* superframe index at end */
    if (len >= 2 && (data[len - 1] & 0xE0) == 0xC0) {
        int nframes = (data[len - 1] & 7) + 1;
        int mag = ((data[len - 1] >> 3) & 3) + 1;
        int idx_len = 2 + nframes * mag;
        if (idx_len <= len &&
            (data[len - idx_len] & 0xE0) == 0xC0 &&
            ((data[len - idx_len] & 7) + 1) == nframes) {
            const vp9_u8 *p = data;
            const vp9_u8 *sizes =
                data + len - idx_len + 1;
            int any_visible = 0;
            for (i = 0; i < nframes; i++) {
                int sz = 0, k;
                for (k = 0; k < mag; k++)
                    sz |= sizes[i * mag + k] << (8 * k);
                if (p + sz > data + len - idx_len)
                    return -5;
                rc = vp9_decode_frame(d, p, sz);
                if (rc < 0)
                    return rc;
                if (rc == 0)
                    any_visible = 1;
                p += sz;
            }
            rc = any_visible ? 0 : 1;
            goto output;
        }
    }
    rc = vp9_decode_frame(d, data, len);
    if (rc < 0)
        return rc;
output:
    if (out_w) *out_w = d->shown_w;
    if (out_h) *out_h = d->shown_h;
    if (out_key) *out_key = d->key;
    if (rc == 0 && rgb && d->shown_valid) {
        int x, y;
        for (y = 0; y < d->shown_h; y++)
            for (x = 0; x < d->shown_w; x++) {
                int yy = d->shown.y[y * VP9_YSTRIDE + x];
                int uu = d->shown.u[(y >> 1) *
                                    VP9_UVSTRIDE +
                                    (x >> 1)] - 128;
                int vv = d->shown.v[(y >> 1) *
                                    VP9_UVSTRIDE +
                                    (x >> 1)] - 128;
                int c = yy - 16;
                int r = (298 * c + 409 * vv + 128) >> 8;
                int g = (298 * c - 100 * uu - 208 * vv +
                         128) >> 8;
                int bl = (298 * c + 516 * uu + 128) >> 8;
                r = vp9_clip(r, 0, 255);
                g = vp9_clip(g, 0, 255);
                bl = vp9_clip(bl, 0, 255);
                rgb[y * stride + x] = (vp9_u16)
                    (((r >> 3) << 11) | ((g >> 2) << 5) |
                     (bl >> 3));
            }
    }
    return rc;
}
#endif
